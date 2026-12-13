# ResourceHandle 核心设施复审（2026-12）

本文记录对 `ResourceHandle` 核心子系统的复审结论，范围限定在 `inc/hgl/core` 与
`inc/hgl/vk` 中的身份、目录、槽表、借用、依赖、持有份额、退休与诊断设施，以及
`src/ecs/tests` 中直接覆盖这些契约的用例。消费端的迁移状态仍以
`doc/resource-handle-inventory.md` 为准，本文不重复。

复审基线：`34f83d31b`。结论只来自当前代码与测试，不引用历史报告。

## 0. 判据

1. **失效必须确定**：旧身份只能解析失败，不得静默命中复用对象。
2. **失败必须可归因**：锁竞争、容量、状态都不得被压平成「资源不存在」。
3. **成功必须闭合**：声明「已注销/已交还」时，对应责任必须真的离开原持有者。
4. **寿命必须可证明**：跨 owner 的调用要么持强引用，要么在寿命门内完成。

---

# 1. 身份、域、活目录、槽表与借用

## 1.1 D1 活目录的有界自旋会把「暂时拿不到锁」伪装成「域不存在」

`ResourceAuthorityDirectory::Register/Find/Unregister`
（`inc/hgl/core/ResourceAuthority.h:98,148,181`）全部使用「自旋 65536 次后放弃」的
锁策略。失败路径与「没有条目」共用同一个返回值：

- `Find` 返回空强引用 ⇒ `ResolveLiveResource`（`ResourceAuthority.h:288`）返回
  `nullptr`，调用方无法区分「域已注销」与「本次没抢到锁」；
- `ClassifyResourceReference`（`ResourceReferenceSnapshot.h:279`）会把这次空结果
  直接归类为 `AuthorityAbsent`，即**把锁竞争报告成悬垂引用**；
- `Unregister` 返回 `false` 同时表示「锁超时」与「查无此项」。

更严重的是调用侧：`GenerationalSlotMap::UnregisterAuthority()`
（`inc/hgl/core/GenerationalSlotMap.h:303`）忽略返回值并无条件清除
`authority_registered`。一次锁超时会让目录条目永久保留（条目持
`ResourceAuthority` 强引用），而槽表已经认为「已注销」。重复发生会消耗 4096 个
目录槽，最终使后续注册失败。届时 `BindDomain` 返回 `false`，但域绑定已经生效
（`ResourceControlStore::BindDomain` 先落域），表处于「有域、不可解析」的半状态。

**结论**：目录的三个入口必须改用阻塞互斥（HGL `Mutex`），消除「竞争即假失败」；
注销必须只在确认条目已移除（或本来就不存在）时才清除本地登记标志。

## 1.2 D2 域注册表把锁竞争报告成「域容量耗尽」

`ResourceDomainRegistry::Allocate`（`inc/hgl/core/ResourceDomain.h:303`）同样以
有界自旋取锁，超时后 `exhausted_count++` 并返回 `kInvalid`。调用方无法区分
「4096 个域全部 Alive」与「本次锁竞争失败」，于是会看到一次资源创建失败，且
`ExhaustedCount()` 被污染（诊断会误报容量不足）。

`ReclaimClosed()`（`ResourceDomain.h:458`）方向相反：`while (!TryLock()) { }`
是无界自旋。它与有界自旋并存，说明这里的锁策略并没有统一语义。

**结论**：与 D1 同源，改用 HGL `Mutex`，让等待时间由调度器决定而不是由魔数决定。

## 1.3 D3 释放上下文目录的注册/注销也会假失败

`ReleaseContextDirectory`（`inc/hgl/core/ResourceReleaseContext.h:454`）是同一模式：
`Register` / `Unregister` 锁超时返回 `false`。该类型的失败**已经**显式可判定
（`ResourceReleaseContext::listed`、`IsUsable()`、`rejected_unregistered` 计数），
所以不会静默丢责任；但「目录登记失败」会让一个本可用的上下文无法承载在途释放，
把锁竞争升级成功能不可用。析构路径（`ResourceReleaseContext.h:649-660`）同样忽略
注销结果，条目会带着已封口的状态块留在目录里。

**结论**：同一修复，改阻塞互斥。失败语义继续保持可判定（空状态块、重复注册、
目录满仍然是真实失败）。

## 1.4 重复关闭不注销目录条目（D5）

`GenerationalSlotMap::CloseDomain()`（`GenerationalSlotMap.h:503`）先
`InvalidateAll()`，再 `BeginClose()`；如果域已经是 `Closed`，`BeginClose` 返回
`false`，函数直接返回而**不**执行 `UnregisterAuthority()`。条目要等到槽表析构
才消失。功能上不会放行旧句柄（`ResolveSlot` 还查域状态），但会长期占用目录槽，
并与 D1 的泄漏叠加。

## 1.5 已核对且成立的契约

- **身份**：`ResourceHandle<Tag>` 恰为 16 字节、uint64 对齐；`Make` 拒绝
  `domain == 0`、越界索引、`generation == 0` 与超过 32 位的代际，不做掩码截断
  （`ResourceHandle.h:318`）；`IsValid()` 只做结构判定，存活必须另行解析。
- **类型防护**：`ResourceKindOf<Tag>` 全覆盖，`IsKindOfTag()` 拒绝跨类型伪造；
  `TextureAssetTag`/`TextureObjectTag`、`SyncResourceTag`/`FenceTag` 采用
  「同类不同域」，互不冒充。
- **文本协议**：`ResourceHandleCodec` 固定 32 字符小写 hex、高字在前，解码拒绝
  大写、长度不符与 kind 不符（`ResourceHandleCodec.h:105`）。
- **释放三态**：`ReleaseSlot` 先预留空闲表容量再改状态，借用中返回
  `DeferredUses`，归还失败会回滚为 Alive；`ReleaseSlotGuaranteed` 的封存策略
  保证「身份失效」这一步不会失败（`ResourceControlStore.h:1188,1244`）。
- **短借用**：`ResourceBorrow` 持控制存储强引用而非槽表指针，移动语义、恰好归还
  一次、失败原因 `BorrowStatus` 均成立（`ResourceBorrow.h`）。

## 1.6 契约缺口（仅记录，不在本轮改代码）

`ResolveLiveResource` 的头注释称其为「安全入口」，但 `GenerationalSlotMap` 的
线程契约是「槽位读写只在拥有者线程」。`BindDomain` 的注释承认「解析读的是槽位」，
两处说法不一致。当前实现依赖调用方保证不与拥有者线程并发，建议后续在该入口
显式写明线程前提（或提供快照式解析）。

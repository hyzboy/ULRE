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

---

# 2. 依赖图、持有份额、退休与诊断

## 2.1 D4 依赖图寿命信标既不原子、也没有在途调用门

`ResourceDependencyGraphCookie`（`inc/hgl/core/ResourceDependencyGraph.h:136`）
只保存一个裸指针 `graph`。图析构（`ResourceDependencyGraph.h:390`）直接写
`beacon->graph = nullptr`，而多个使用方在别的线程读它：

- `ResourceDependencyLease::Release()`（`:2150`）读信标后调用
  `owner->ReturnLease(...)`；
- `ResourceDependencyLease::IsEdgeAlive()`（`:2179`）读信标后调用
  `owner->IsLeaseEdgeAlive(...)`；
- `ResourceUnloadAdmission::GraphProvenAlive()`（`ResourceUnloadAdmission.h:58`）
  判定后立刻调用 `graph->SnapshotDependents(...)`；
- `ResourceLifecycleCore::ResolveGraph()` / `DetachProbe()`
  （`ResourceLifecycleCore.h:258,406`）；
- `ResourceRetirementDrain::DetachProbe()`（`ResourceRetirementDrain.h:269`）。

两个独立问题叠加：

1. **形式化数据竞争**：非原子指针的并发读写在 C++ 内存模型下是 UB，
   即使读者随后看到 `nullptr` 也不例外；
2. **检查—使用窗口**：读到非空指针后、调用图方法前，析构可能已经完成。
   `ResourceUnloadAdmission` 的注释把这一点推给「外部寿命契约」，但同一个
   类型又声称「信标让全部入口拒绝」，两种说法互相矛盾。

`TestLeaseOutlivingGraph`（P17）只覆盖「图析构**完成后**再归还」，不覆盖
交错，因此该缺陷不被现有用例发现。

**结论**（按已确认方案）：信标指针改为原子量，消除形式化竞争；在图寿命门上
串行化「在途调用」与「析构置空」——图析构必须等在途调用退出后才继续销毁，
析构已完成则调用方只得到空结果。租约与卸载准入等核心调用点改用统一的作用域
门，锁序固定为「信标门 → 图 `serial`」。

## 2.2 D5 重复关闭不注销目录条目

见 1.4。该缺陷同时属于生命周期路径：`CloseDomain` 是析构兜底之外的显式关闭
入口，重复调用会留下目录条目。

## 2.3 已核对且成立的契约

- **受理与执行分离**：`ResourceLifecycleCore::RequestRetirement/Request` 只把记录
  置为 closing 并落闭入快照，`Pump` 才按「关闭票据 → 份额 → 依赖者 → 执行器 →
  撤销闭入」推进；执行器返回 `Waiting` 时责任保留（`ResourceLifecycleCore.h:597,948`）。
- **锁序**：`entries_lock → graph.serial`（`ResourceLifecycleCore.h:231`），执行器
  在锁外调用；图自己的各公开入口整体持 `serial`，跨多步路径使用 `Boundary` 且
  只调用 `*UnderBoundary`。
- **租约身份**：租约记住边序号 `serial`，边被撤销后重建不会把陈旧归还记到新边上
  （`ResourceDependencyGraph.h:1600`）；`lease_held` 与 `stale_lease_releases`
  在陈旧归还时仍然减计数。
- **分配安全**：图的边表、反向索引、闭入快照都在 `try/catch` 中预留；反向索引
  重建失败退回线性扫描，查询永不因内存不足而失败。
- **份额与孤儿责任**：`ResourceHolderCookie` 把交接邮箱与存活信标放在一起，
  注册表先析构时责任转入 `ResourceHolderOrphanLedger`，不随注册表消失。
- **诊断不污染观测量**：`ResourceAuthority::IsLiveRaw` 明确不累加
  `unleased_peek`，悬垂审计不会抬高借用逃逸计数。

## 2.4 观察（本轮不改）

- `ResourceLifecycleCore` / `ResourceRetirementDrain` / `ResourceRetireBook` 的
  信标读取仍是「先证明、后调用」，其类注释已声明并发销毁图需要外部串行化。
  本轮把信标指针改为原子量后，这些读取不再是形式化 UB；但「证明后调用」的
  窗口仍受该外部契约约束。租约与卸载准入已完成门化。
- `ResourceControlStore::TakePendingReleased` / `TakeAllAlive` / `VisitAliveHandles`
  通过 `ValueArray::Add` 追加元素且未捕获异常；`TakePendingReleased` 不是
  `noexcept`，异常会直接抛给退休泵的调用方。容量已在别处预留，实际触发概率低，
  但调用点若不能抛出，需要后续补一条失败语义。
- `GenerationalSlotMap::BindDomain` 在 `RegisterAuthority` 失败时已经改写了
  `identity_only_authority`；返回值是 false，但模式标志已变。目录修复后该路径
  只剩「目录满」一种真实失败，语义仍应显式回滚。

## 2.5 修复映射

| 编号 | 问题 | 处理 |
| :--- | :--- | :--- |
| D1 | 活目录有界自旋 + 注销结果被忽略 | 阻塞互斥；注销结果显式判定 |
| D2 | 域注册表假报耗尽 / 回收无界自旋 | 阻塞互斥 |
| D3 | 释放上下文目录假失败 | 阻塞互斥 |
| D4 | 信标非原子 + 无在途调用门 | 原子指针 + 作用域寿命门 |
| D5 | 重复关闭不注销目录条目 | 重复关闭路径同样注销 |
| D6 | 进程级目录参与静态析构顺序 | 目录改为进程生命周期，不参与析构 |

---

# 3. 修复实现与验证

## 3.1 实现要点

- **D4（依赖图）**：`ResourceDependencyGraphCookie` 的图指针改为原子量，新增
  `call_gate`；`ResourceDependencyGraphCallScope` 在作用域内持门并取得图指针，
  析构先释放门再释放信标引用。图析构在门内置空指针，因此：
  - 析构会等待已进入的租约归还/查询、卸载准入、探针撤装退出；
  - 析构先完成时，之后进入的调用只看到空图；
  - 锁序固定 `call_gate → graph.serial`，图内部没有反向获取门的路径。
- **D1（活目录）**：`Register` / `Find` / `Unregister` 改用 HGL `Mutex`。
  `GenerationalSlotMap::UnregisterAuthority()` 以「注销成功或再次查不到」为
  唯一清除条件，避免将来出现新失败态时静默泄漏目录条目。
- **D2（域注册表）**：分配与回收改用 HGL `Mutex`；`kInvalid` 只表示真实的
  容量/序数耗尽。
- **D3（释放上下文目录）**：同一修复；失败计数只保留真实条件。
- **D5**：`CloseDomain` 在「域已经 Closed」的分支同样注销目录条目。
- **D6**（实现时发现）：把活目录、域注册表、释放上下文目录改为进程生命周期
  对象（`static X * = new X(...)`）。若目录参与函数内静态析构顺序，全局注册表
  在进程收尾阶段注销时会落到已销毁的互斥量上 —— `TestFontSourceRetirement`
  正是因此暴露了访问冲突。该模式与 `ResourceHolderOrphanLedger::Instance()`
  一致。

## 3.2 回归用例

| 用例 | 覆盖 |
| :--- | :--- |
| `TestResourceDependencyGraph` P23 | 查询线程持续 `IsEdgeAlive()`，主线程并发 `delete` 图；析构后查询与归还都必须为空操作 |
| `TestResourceDomainResolve` R12 | 首次与重复关闭都必须让目录条目离开，登记数回到原值 |
| `TestResourceDomainResolve` R13 | 三个线程并发创建/查找/注销槽表：在册期间不得假缺失，全部析构后目录不得泄漏，正常路径不得产生拒绝 |

R12 是对 D5 的确定性判据；R13 与 P23 是并发守护用例 —— 旧实现的锁超时与
悬空调用都依赖时序，单次运行不保证触发，因此它们不声称「旧代码必然失败」，
只钉住修复后的语义。

## 3.3 验证记录

以下目标在本机 Debug 配置下编译并运行通过（Visual Studio 18 2026 生成器）：

- 单元测试：`TestResourceHandleCore`、`TestResourceDependencyGraph`、
  `TestResourceDomainResolve`、`TestResourceBorrow`、`TestResourceReleaseContext`、
  `TestResourceDomain`、`TestResourceRetireBook`、`TestResourceHolderRights`、
  `TestResourceRetirementDrain`、`TestDeferredDrainWiring`、`TestGeometryRetirement`、
  `TestFontSourceRetirement`、`TestResourceLifecycleSnapshot`。
- 库目标：`ULRE.SceneGraph`、`ULRE.ECS.Core`、`ULRE.ECS.Render`、`ULRE.Vulkan`、
  `ULRE.WorldAssembly` 重新编译通过。

不在现有构建树中的 `TestDanglingReferenceAudit` 未运行（生成器未包含该目标）；
其 `ResourceReferenceSnapshot` 路径与 R12/R13 使用同一个活目录入口。


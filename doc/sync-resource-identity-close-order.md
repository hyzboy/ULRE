# 同步资源身份与关闭顺序（c17-sync 收口记录）

> 本文件回答一个反复出现的疑问：**`SyncResourceRegistry` 为什么没有「用途证据门」？**
> 结论：它不持有任何 GPU 对象，也不参与用途账本；参与账本的是生产者给出的
> **本体身份**。因此该表的正确性判据是「身份是否可区分 + 是否在规定时机失效」，
> 而不是「在飞用途是否收敛」。

---

## 1. 两种身份，两种权威（不得互相顶替）

`SyncResourceDesc` 里并存两个身份：

| 字段 | 由谁产生 | 回答什么 | 用作 |
|---|---|---|---|
| `identity` | 本表按 `SyncResourceTag` 域铸造 | 「这是哪一次同步登记」 | barrier / trace 关联 |
| `authority_identity` | **生产者**（如 `BufferOwner` 的 `BufferObjectTag` 句柄） | 「这是用途账本里的哪个对象」 | 与 Buffer/Texture/Pipeline 证据门对齐 |

硬规则：

- 未绑定身份域时 `identity` 为空 ⇒ 上层 fail-closed，**不得**退回 `id` 冒充；
- 只有原生 `VkBuffer`/`VkImage` 时 `authority_identity` 为空 ⇒ 记为「覆盖未知」，
  **不得**拿 `identity` 顶替（否则同一资源在账本里出现两种身份）；
- `FramePassScheduler::BufferUseIdentity()` 只交 `authority_identity`，且**只查不建**
  （读取路径必须无副作用，否则登记顺序会影响审计结果的可复现性）。

## 2. 关闭顺序

```
FramePassScheduler::~FramePassScheduler()
    ├─ DetachSyncTraceIdentity()          ← 先撤销按本表解析的 trace 绑定
    └─ sync_registry.ReleaseIdentityDomain()
```

- 先摘 trace 再关域：反过来会让解析器读到已关闭的表；
- 关域把域名录条目推进 `Closed`（可回收）。**不关**会让每次创建/销毁世界的调度器
  稳定消耗一条域名录（共 4096 条），长期运行最终无法再分配任何域；
- 关域后本表不再铸造身份；重新绑定必得**新域**，旧身份不会复活。

## 3. 设备代际

`SetDeviceGeneration()` 让既有 `SyncResourceHandle` 立即失效（`IsValid` 为假、
`Get` 返回空），而 `id` 继续单调递增 —— 失效的 id 永不复用，避免「旧 trace 记录
命中新分配」。

## 4. 固定判据（`TestSyncResourceCloseOrder`，32 项）

| 编号 | 钉住的事实 |
|---|---|
| SO-1 | 未绑定域时登记不带身份；重复绑定同域幂等、异域拒绝 |
| SO-2 | 关域后不再铸造身份；重绑必得新域，旧身份与新身份不相等 |
| SO-3 | 设备代际变化后句柄立即失效，`id` 继续单调 |
| SO-4 | `Destroy` 幂等（第二次返回 false）；同槽重注册得到新身份 |
| SO-5 | 只有原生句柄时 `authority_identity` 为空；生产者身份原样保存、不改写；两份身份恒不相等 |

## 5. 诚实边界

1. 本记录证明的是**表面语义**（身份/代际/关闭顺序），不证明 barrier 规划正确性
   （那由 `TestSyncAutomatic`、`TestSyncHZBDependency` 等承担）。
2. 调度器析构**不逐个 `Destroy`** 仍存活的登记：表本身随调度器销毁，而 `id` 不复用，
   因此不存在「泄漏」，只存在「本表生命周期内的登记」。这一点是有意为之，不是漏做。
3. `authority_identity` 的**取值正确性**依赖各生产者（`BufferManager` / `TextureManager`）
   传入；本表只保证不改写。

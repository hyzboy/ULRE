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

## 5. 原生同步对象（`Fence` / `Semaphore`）：另一条权威，见 `SyncObjectLedger`

`SyncResourceRegistry` 只覆盖**CPU 规划身份**。真实 GPU 同步对象由另一张簿管：
`inc/hgl/vk/SyncObjectLedger.h`（`c17-native-sync-objects`）。

| | `SyncResourceRegistry` | `SyncObjectLedger` |
|---|---|---|
| 标签 | `SyncResourceTag` | `FenceTag` / `SemaphoreTag` |
| 回答 | 这是哪一次同步登记 | 这个 fence/semaphore 是谁 |
| 用途 | barrier / trace 关联 | 退役准入（能不能删） |
| 状态来源 | 本表计数器 | **驱动**（fence 状态 / timeline 计数） |

### 5.1 为什么不能只靠 `TrackObject`

`VKFence.h` / `VKSemaphore.h` 原本只有 `TrackObject`/`UntrackObject`，那是**泄漏可见性**：
它只在销毁时告诉你「少了一个对象」，无法回答「现在能不能销毁」。于是
「在飞提交仍引用它」只能靠调用方记得先等 —— 忘了就是 UAF，而计数器什么也看不见。

### 5.2 判据（fail-closed）

| 对象 | 允许销毁的条件 | 不满足时 |
|---|---|---|
| `Fence` | `vkGetFenceStatus == VK_SUCCESS`（已 signal） | `InFlight`（驱动说仍在飞 / 状态不可判定） |
| timeline `Semaphore` | 驱动计数 ≥ 声明值（未声明则 ≥ 已提交信号值） | `InFlight` |
| 二进制 `Semaphore` | **无查询接口** ⇒ 必须由调用方担保 | `Unproven`（等待不会自动变好） |

外部担保（「已 `WaitIdle`」/「已判设备丢失」）比计数更强，对两类一律放行；
**反向不成立** —— 计数到达不能替代「引用它的批次都没了」。

### 5.3 首个落地：`GpuUploadQueue` 的 upload lane

析构处原本写着「`device_->WaitIdle()` 已执行 ⇒ 无任何批次还引用它」随后
`SAFE_CLEAR(upload_lane_)`。注释不是判据：`Quiesce()` 可能因设备丢失或等待失败
而**没有**真正静默。现在改为：只有 `RetireSemaphore(handle, out, upload_lane_value_,
completion_proven)` 受理才删，否则保留对象并打错误日志（fail-closed 泄漏，而非静默 UAF）。

### 5.4 诚实边界

1. 迁移是**逐持有者**进行的。`DeviceQueue` 的 fence 环已交给 `SubmissionTracker`
   保活至设备销毁（不是本簿承担），其余持有者（`SwapchainModule`、
   `VKSwapchainRenderTarget`、`RenderTargetManager`、staging ring）仍走原路径，
   接入归 `c20-staging-io` / `c33-render-target`。
2. 未登记的同步对象不受本簿约束 —— `Retire*` 只影响登记过身份的对象。
3. `Close()` 只让身份失效，**不销毁载荷**（所有权归调用方）；它报告残留计数，
   不替调用方决定「泄漏还是删除」。
## 6. `SyncResourceRegistry` 自身的三条边界（原文保留）

1. 本记录证明的是**表面语义**（身份/代际/关闭顺序），不证明 barrier 规划正确性
   （那由 `TestSyncAutomatic`、`TestSyncHZBDependency` 等承担）。
2. 调度器析构**不逐个 `Destroy`** 仍存活的登记：表本身随调度器销毁，而 `id` 不复用，
   因此不存在「泄漏」，只存在「本表生命周期内的登记」。这一点是有意为之，不是漏做。
3. `authority_identity` 的**取值正确性**依赖各生产者（`BufferManager` / `TextureManager`）
   传入；本表只保证不改写。

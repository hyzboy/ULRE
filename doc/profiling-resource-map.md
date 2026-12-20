# P4 资源性能观测来源清单

本清单冻结资源观测的读取边界，不修改任何资源生命周期或统计值。未公开或无法证明来源的指标列为待补，绝不以 0 代替。

| 来源 | 可读口径与单位 | 所有者线程与读取方式 | 刷新/重置语义 | 限制与接入方式 |
|---|---|---|---|---|
| `ResourceTelemetryLedger::Row`（`inc/hgl/core/ResourceTelemetryLedger.h`） | `live/peak/capacity`、`total_acquired/total_released`、`estimated_bytes`（估算而非实际 GPU 字节）、`borrowed_slots/pending_releases`（瞬时）、`blocked_release/deferred_released`、`stale_resolve/generation_wrap/rejected`、`registration_rejected` | 写侧发布者属主线程；读侧任意线程通过账本互斥锁取得一次性 `Snapshot` | 行统计由各注册表 `GetStats()` 推送；`Snapshot` 只读不清表；发布/注销按实际生命周期推进 | `estimated_bytes` 在未提供每项字节时为 0，必须保留“未提供”语义；借用/预留是瞬时快照，不跨帧求和；共享资源按发布者归属，不能简单按 `kind` 求和当作独占显存 |
| `ResourceUseIndex::Stats`（`inc/hgl/vk/ResourceUseIndex.h`） | `live_entries/capacity/coverage_entries/unproven_entries`；累计 `registered/deduplicated/unregistered/rejected_capacity`；查询分类 `queries/unindexed_queries/empty_queries/pending_queries/complete_queries/unknown_queries/snapshot_ref_failed_queries/coverage_lost_queries`；闭入 `closed_identities/closed_registrations/closed_overflow` | 索引自身锁；`GetStats()` 返回快照，`GetCapacity()` 只读 | 累计量只在同一索引实例/代次内取后续差值；实例销毁后累计不再延续 | `queries` 是查询调用而非资源使用次数；`live_entries` 不等于唯一资源数；需要在索引锁内一次性复制，禁止在持有索引锁时回调 Profiler |
| `ResourceUseSet`（`inc/hgl/vk/VKResourceUseSet.h`） | `GetUseSnapshot()` 的逐用途槽：`present/frozen/recording/unproven/resubmittable/accepting_submits`、`live_submits`、`usage`；槽数、去重后用途、依赖与 secondary 关联从快照统计 | 集合 `state_lock`；诊断读取复制快照，不保存底层扩容指针 | 录制/提交/完成/丢弃状态随命令单元事务更新；重置或关闭后以新代次重新统计 | 现有公开接口偏结构化快照，通用计数器需在成功/拒绝分支增加不改变行为的观测点；禁止为采集额外调用 Query 或取走租约；锁序为集合锁→事务锁 |
| `BufferManager`（`inc/hgl/scene/module/BufferManager.h`） | 待补：当前公开 API 不以统一 Stats 暴露分配请求、成功、失败、驻留容量、峰值、回池命中与共享归属 | 仅管理侧属主线程 | 待明确：分配/释放与延迟退休各自推进 | 先核对实际创建/销毁/退休路径，再设计只读适配；不要把 `ResourceTelemetryLedger::estimated_bytes` 当作实际 Vulkan 分配；共享缓冲单独归属，不按使用方重复计 |
| `BufferRangePool` / 行池（`inc/hgl/vk/buffer/BufferRangePool.h` 及相关行池） | 待补：容量、占用、空闲、峰值、等待/失败需从池自己的锁内快照取得 | 池属主线程；不得从 Profiler 调用会改变池状态的分配/回收接口 | 待明确：按池代次/重置区分累计与水印 | 需要 owner 提供非破坏性只读快照；不得触碰 pending release 队列，不参与回收判定 |
| 进程与 GPU 内存 | 进程私有内存、GPU 分配器占用属于平台/分配器来源，尚未接入统一 `ProfileSource` | 平台采集器；按固定采样周期读取 | 采样峰值是观测高水位，不等于真实瞬时最大值；采样间隔必须记录 | 不与 `estimated_bytes` 相加；平台不支持时返回 `Unsupported` |

## 采集口径约定

- **请求/成功/占槽**分开：成功的登记才计入实际用途槽；去重命中另计；拒绝与容量不足不能折算成成功。
- **在用/驻留/峰值**分开：在用是当前有效对象数，驻留包含空闲池容量，峰值是观测高水位。`ResourceTelemetryLedger::Row::peak` 是账本已记录的峰值，不重新估计。
- **共享/专属**分开：共享缓冲只由所有者计一次显存/容量；其他使用者只记录使用引用或关联。
- **累计量**：对同一来源、同一实例代次做后值减前值；实例销毁、重置、代次变化时标记新基线，不跨代相减。
- **非侵入**：Profiler 只读 `GetStats/GetSnapshot` 等非消费接口；不得调用 `TakePendingReleased`、不得增加 Query、不得改变锁顺序或持有资源强引用。
- **缺失编码**：返回 `SampleStatus` 的 `Unsupported` 或 `NotExecuted` 及原因，不写数值 0。

## 待补验收项

1. 为 BufferManager 和池补只读 `Stats` 快照及属性测试（已知轨迹手算对照）。
2. 为 `ResourceUseSet` 在成功/拒绝/回滚分支加同线程计数，比较开关前后持有数量、回收次数与快照内容。
3. 对内存来源区分逻辑占用、实际分配与平台私有内存，输出采样间隔和有效性。
4. 验证并发发布者退出、账本重置、池扩容和回池复用时不会把累计值误读为负或跨代相加。

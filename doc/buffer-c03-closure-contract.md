# Buffer C03 闭入、用途证据与关闭契约（第三轮）

本文冻结第三轮修复所依据的契约。历史分析见
`doc/buffer-managed-lifecycle-repair-handoff.md`（不改写）；身份定义见
`doc/resource-identity-contract.md`。

## 1. 权威分工

| 事实 | 唯一权威 | 不承担 |
|---|---|---|
| 托管身份、份额、退休意图、依赖闭入 | `BufferLifecycleBook` + `ResourceDependencyGraph` | 不判 GPU 完成，不销毁载荷 |
| 单个命令单元的用途 | `ResourceUseSet` | 不产生提交序号，不决定物理销毁 |
| 提交与完成证明 | `DeviceQueue::SubmitDetailed` + `SubmissionTracker` + `GpuSubmissionToken` | 不解释资源语义 |
| 物理退休与载荷销毁 | `BufferRetireRing`（`ResourceRetirementRing`） | 不检查份额/依赖/用途，由调用方保证 |
| 按本体身份聚合用途 | `ResourceUseIndex`（只读索引） | 不复制 token、不推进状态、不新增第二权威 |

`FrameSubmission` 仍是帧事务的权威；`ResourceUseEvidence`、`BindTransaction`
**当前不是生产权威**，不得据其宣称闭环。

## 2. 身份

- 托管身份：`BufferHandle`（`BufferTag` 槽表域）。
- 本体身份：`BufferOwner::GetResourceIdentity()`（`BufferObjectTag` 域）。
- 两者只能建立**单向映射**（托管 → 本体），禁止强转、截断或由管理句柄推导本体身份。
- 载荷无本体身份 ⇒ 用途索引判 `Unknown`，不得回退到「没有用途」。

## 3. 闭入（accept = closure）

`BufferLifecycleBook::RequestRetirement()` 的受理语义：

1. 置 `closing`：`CanAcquireShare()` 立刻为假，新份额不可发行。
2. 同一调用内尝试 `ClaimClosing` 领取图关闭票据；成功则记录 serial。
3. 票据失败（容量/权威/图关闭）**不撤销受理**：`Pump()` 后续重试，责任保留。
4. `Bind()` 安装图闭入探针（`ProbeClosing`）：任何 `closing` 身份立刻拒绝新依赖边，
   **不依赖票据是否分配成功**。探针在图的串行化边界内调用，无锁无分配。
5. `BeginClose()` 对所有仍为 Live 的记录执行同样两步。

已有份额可以归还；最后一份归还只推进**已有**退休请求，不自动退休。
`FinishClosing` 失败时记录不得删除（否则准入永久关闭）。

## 4. 用途证据判定

`ResourceUseIndex::Query()` 汇合所有登记集合，取最保守结论：

| 结论 | 条件 | 允许免静默退休 |
|---|---|---|
| `Unindexed` | 无登记项且未声明覆盖完整；或全部集合已不持有 | 否 |
| `Empty` | 无登记项且覆盖已声明完整 | 是（还要求真实 token） |
| `Pending` | 有在飞提交、录制/已录制、**仍可能再次提交**、或未证明用途 | 否 |
| `Complete` | 相关集合都无在飞工作且不再接受新提交 | 是（还要求覆盖完整 + 真实 token） |
| `Unknown` | 冻结、隔离、未证明、**登记漏账**、快照溢出 | 否 |

要点：

- **可重提交**：`ResourceUseSet` 在 `resubmittable` 且未 `BeginClosing()` 时报告
  `accepting_submits=true`，索引判 `Pending`。提交全部完成 ≠ 以后不会再提交。
- **漏账**：`Register()` 失败（容量/分配）会把该身份记入 `unproven`，查询返回
  `Unknown` 且禁止再声明完整覆盖；漏账键表溢出 ⇒ 全局保守。
- **覆盖回收**：退休成功后 `Forget()` 同时摘除登记项与覆盖声明；`Forget()` 是
  覆盖表不随身份换代耗尽的唯一途径。
- 单帧 token **只**用于承载推迟队列，不能证明其他命令单元/队列已完成。

## 5. 退休执行顺序（`BufferManager::ExecuteRetireThunk`）

1. 仍有在世份额 ⇒ 等待。
2. 身份已不可解析 ⇒ 交给退休环按 stale 处理。
3. 无静默证明：要求 `Complete`/`Empty` + 覆盖完整 + 当帧真实 token。
4. 已证明静默：仍拒绝 `Unknown`，以及 `Pending` 中**仍有在飞提交/录制/不可证明**
   的情形；仅剩「可重提交能力」时由关闭期停止生产者与提交准入负责。
5. 退休成功 ⇒ `Forget(本体身份)`。

未接线路径（索引为空、本体身份不可映射）没有登记证据，只能由静默承载；这是
**过渡边界**，必须由关闭报告的滞留计数暴露，不能表述为已闭环。

## 6. 分阶段关闭（`GraphicsContext::Close`）

1. `StopAdmissions`：上下文与各资产树关闭新建；`StopProducers` 停异步生产源。
2. **录制普查**：`UseSetAuditRecording/Recorded` 非零 ⇒ `Blocked`，不进入静默点。
   设备层明确不代持有者确认丢弃，`vkDeviceWaitIdle` 也不能证明以后不再提交。
3. `CloseResolveRecorded` → `CloseDrainSubmitted` → `CloseQuiesce`：逐个检查返回值，
   任一失败即不继续；随后 `SampleRetireVerdict()` 决定是否可退休。
4. 凭据簿逐条经 **`ReleaseIBO/ReleaseVAB/ReleaseDeviceBuffer`** 交接（统一准入），
   `Released` 或 `Accepted` 才摘条；`Failed` 保留并告警。禁止用 `Clear()` 冒充交接。
5. 几何池：仅当 `GeometryAssetRegistry::GetRetainedCount()==0` 时
   `GeometryManager::Release()`；仍有保留项时保留池与协调器并如实阻塞。
6. `BeginClose()` → 有界泵 Buffer 退休 → 对账；残留 ⇒ `Blocked`、可重试。
7. 设备丢失走独立语义，不伪装成静默成功。

## 7. 线程与锁序

- 固定锁序：`ResourceUseSet::state_lock` → `ResourceUseIndex::lock`。
- 不得持有任一锁调用 Vulkan 或驱动。
- 查询在索引锁内对每个快照集合取**查询引用**，释放索引锁后才取集合锁；集合析构
  （`~ResourceUseSet`）先在不持集合锁的状态下 `DetachSetAndWait()`：摘除登记并
  等待引用归零。因此快照不会指向已析构对象，也不会出现「持集合锁等查询」的互等。
- 图闭入探针在 `ResourceDependencyGraph::serial` 内调用，必须无锁、无分配、只读；
  `BufferLifecycleBook` 由拥有者线程写。

## 8. 入口清单

| 入口 | 位置 | 准入/证据 |
|---|---|---|
| `CreateVAB` / `CreateIBO` / `CreateDeviceBuffer` / `RegisterDeviceBuffer` | `src/SceneGraph/module/BufferManager.cpp` | 发布前 `buffer_lifecycle->Reserve/Register`；失败不交付句柄 |
| `AcquireBufferShare` | 同上 | `CanAcquireShare` + 撤销无请求的 pending return |
| `ReleaseIBO/VAB/DeviceBuffer` | 同上 | 域校验 → 载荷类型 → 统一 `RequestBufferRetirement` |
| `RetireIBO/VAB/DeviceBuffer`（带凭据） | 同上 | 受理 → 执行器按 §5 判据 |
| `LegacyRelease` | 同上 | 要求静默 + 生命周期已绑定 + 无依赖 + 索引非 `Unknown` |
| `PumpBufferRetirement` | 同上 | 生命周期簿 → 退休环 |
| `DispatchCredentialRetires` | `src/SceneGraph/render/GraphicsContext.cpp` | 真实 token；`RetirementAccepted` 视为已接管并摘簿 |
| 关闭期凭据簿兑现 | 同上 | 统一 `ReleaseXXX`，非直连退休环 |
| 用途登记 | `ResourceUseSet::AddUse/AddUseWithDeps` | 录制前登记；失败不落部分状态 |
| 提交绑定 | `DeviceQueue::SubmitDetailed` → `UseSetSubmitGroup` | 驱动后按真实三态 Commit/Cancel/Unknown |
| 完成回报 | `ResourceUseSet::ReportCompletion` | 未知/迟到回报不得释放用途 |

## 9. 生产用途接线现状（过渡边界）

已登记用途的路径：

- Buffer 拷贝上传：源 `Read` + 目标 `Write`（含依赖边），`GpuUploadQueue`。
- compute / cull / 间接绘制：`RecordComputeUse` / `RecordIndirectDrawUse` 句柄入口。
- 影子与渲染附件：`RecordShadowAttachmentUse`（纹理身份）。

**未登记**的路径（因此**不得**声明覆盖完整）：

- 几何绘制使用的 IBO/VAB：当前由 `Geometry` 把 `VkBuffer` 设备地址写入绘制参数
  （`src/SceneGraph/geo/VKGeometry.cpp`），没有命令单元级用途登记。
- 仅持原生 `VkBuffer`/设备地址、无法映射本体身份的声明。
- 回读、其他绕过 `RecordResourceUse*` 的辅助命令缓冲。

结论：生产上目前没有任何 Buffer 满足「覆盖完整」，带凭据的免静默退休不可达；
退休只在设备静默点发生。这是保守的正确行为，不是 C03 闭环。

## 10. 已知未闭合项

1. 生产 IBO/VAB/回读用途接线与覆盖声明（G9）。绘制使用 BDA，命令单元级没有
   逐批次的 IBO/VAB 句柄，需先建立几何 → VDM 缓冲句柄的可证明映射。
2. 关闭期录制普查与几何保留门只有 CPU/GPU 现有套件间接覆盖，缺专门的真机
   行为用例（构造“仍有 Recording 单元时 Close”）。
3. 凭据簿 `RetirementAccepted` 摘条只有接口级路径，普通生产可达性未证明。
4. 共享设备上其他上下文继续提交的场景未覆盖。
5. Windows 并行构建曾出现 `ULRE.Vulkan.lib` 损坏；本轮回退为 `/m:1`，根因未归因。

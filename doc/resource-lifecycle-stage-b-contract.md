# 阶段 B01：生命周期基础契约冻结

本文冻结阶段 B 后续任务（B02–B08）必须复用的权威、状态、结果和线程契约，并列出**已存在但尚未生产接线**的部分。依据当前源码核实，非实现完成报告。阶段 A 的清单与依赖图见 [阶段 A 基线](resource-lifecycle-stage-a.md)，总体阶段见 [路线图](resource-lifecycle-residency-roadmap.md)。

## 1. 权威分层

不要把下列任一层当成“资源生命周期的全部”；它们各自只拥有事实的一部分。

| 层 | 拥有的权威 | 明确不拥有 |
|---|---|---|
| `ResourceHandle` / 域 | 域、kind、槽、代际组成的身份与设备代际校验 | 载荷、使用证据 |
| `ResourceControlStore` | 槽状态、代际、借用计数、待交出载荷 | 载荷所有权；它从不析构载荷 |
| `GenerationalSlotMap` | 表级关闭准入、借用/在途任务归因、`TryClose` | 依赖边真相；依赖由 `ResourceDependencyGraph` 提供 |
| `ResourceDependencyGraph` | 依赖边、字段级租约、反查、成环拒绝、关闭准入 | 资源是否归档/销毁；不调度释放 |
| `ResourceRegistryTransaction` | 名字→槽→边的两阶段登记与回滚 | 载荷所有权（准备失败时仍归调用方） |
| `ResourceRetirementRing` / `DeferredRetirementQueue` | 凭据绑定的延迟物理销毁、票据与容量预留 | 依赖准入（环不自行放行 dependents）；完整资源域状态 |
| `FrameSubmission` / `ResourceUseSet` | 命令单元用途、录制/提交/丢弃/不可判定状态、逐 token 完成证明 | 资源域的最终退休裁决 |
| `SubmissionTracker` | 每物理队列的提交记录与完成/水位证明 | “某条提交曾使用过哪些资源” |
| `GraphicsContext` / 设备关闭贡献者 | 退休泵、凭据派发、按阶段关闭的顺序 | 单个资源管理器内部的私有语义 |

推论：生命周期状态只能有一个写入方；机制之间通过身份、显式查询和事务边界协作，不通过复制状态互相猜测。

## 2. 状态模型

`inc\hgl\core\ResourceLifecycle.h` 已定义目标状态机（契约头，纯函数、无分配）：

```
Invalid → Alive
Alive → RetirePrepared → Closing
RetirePrepared → Alive            （唯一允许的撤销）
Closing → WaitingUses → ReadyToDestroy → Destroyed
Alive/Closing/WaitingUses → Quarantined → Destroyed
```

约定：`Destroyed` 为终态；提交之后的退休不允许回到 `Alive`；`Quarantined` 只用于证据不可判定，不得与 `Pending` 混用。**该状态机目前只在测试中消费，生产资源尚未普遍接入**，B02/B03/B08 负责按资源接通，B06 负责补 CPU/GPU 驻留与内容版本维度，不修改本状态机的语义。

驻留维度为**正交**，不得塞进下列枚举互相冒充：

| 维度 | 建议枚举（B06 冻结实现名） | 约束 |
|---|---|---|
| 生命周期 | `ResourceState`（已存在） | 唯一写入方为 owner 线程 |
| CPU 驻留 | `MetaOnly / Loading / Resident / Unloading / Failed` | `MetaOnly` 需保存足够重建信息 |
| GPU 驻留 | `Absent / Uploading / Resident / Evicting / Failed` | 逻辑身份可以存活而 GPU 载荷不存在 |
| 内容版本 | 源版本、CPU 镜像版本、GPU 载荷版本 | 分配存在 ≠ 内容就绪；GPU 写入后 CPU 镜像可能过期 |

## 3. 结果与拒绝契约

现有返回类型必须原样保留语义，不得新增“统一 bool”压平区别。

| 接口 | 取值 | 含义与调用方义务 |
|---|---|---|
| `SlotReleaseResult` | `Released` | 身份已失效，载荷已交出，调用方负责按 owner 规则处置 |
| | `DeferredUses` | 身份已失效，载荷等最后借用归还后交出 |
| | `Failed` | **什么都没变**：资源仍 Alive、所有权不变 |
| `BorrowStatus` | `Ok / StoreUnavailable / InvalidHandle / StaleIdentity / Closing / Released` | `Closing` 与 `StaleIdentity` 必须可区分；归还后不得再报 `Ok` |
| `GenerationalSlotMap::CloseResult` | `Closed / BlockedByUses / BlockedByLeases / AlreadyClosed / Failed` | `BlockedBy*` 时域进入 Closing 但不销毁；`Failed` 不得谎报 Closing |
| `RegistryPrepareResult` | `Ok / InvalidArgument / DuplicateName / NameCapacity / SlotCapacity / EdgeCapacity / NotAdmitted` | Prepare 失败必须逆序回滚，名字/槽/边不留残留 |
| `ResourceRetirementRing::RetireResult` | `Retired / RetiredPendingUses / RejectedStale / RejectedNoToken / RejectedQueue / RejectedDependents` | 只有前两者表示“已受理”；拒绝一律不得改变状态 |
| `SubmissionCompletion` | `Pending / Complete / Unknown` | 仅 `Complete` 允许物理释放 |
| `RetireGateStatus` | `NotClosing / BlockedByUnprovenSubmit / BlockedByPendingCompletion / Ready / Quarantined` | `Ready` 才是全部依赖已证明 |
| `ResourceFailure` | `None / InvalidHandle / WrongKind / WrongDomain / WrongDevice / WrongContext / Stale / Closing / AlreadyRetired / BlockedByDependents / BlockedByUses / PrepareFailed / Quarantined / IllegalTransition` | 以 `IsBlockedFailure` / `IsTransientFailure` / `IsTerminalFailure` 分类，不隐式转 bool |

“已受理”的唯一定义：身份/代际已绑定、记录与责任已可靠保存、关闭新持有者和新依赖准入。`RetiredPendingUses` 与 `Retired` 都属于已受理；`RetiredPendingUses` 表示物理回收仍等待借用或提交证据，**不是失败**。

## 4. 顺序与原子性（已实现，不得回退）

1. **控制块先预留后变更**：`ReleaseSlot` 先预留空闲表；有借用时再预留推迟表。任一预留失败则回滚为 Alive，载荷与借用保持有效（`TestSlotMapCapacity` C6 覆盖三处注入）。
2. **登记两阶段**：`ResourceRegistryTransaction` 按名字→槽→边准备，提交顺序为槽→边→名字；Prepare 失败按逆序回滚；提交期复检失败整批拒绝（`TestRegistryCommit`、`TestUnloadAdmission` A10）。
3. **卸载准入身份级复检**：`ResourceUnloadAdmission::PrepareSet/CommitSet` 比对依赖集合条数与指纹，等量替换也拒绝；`Prepare/Commit` 只比条数，仅为兼容入口，新代码不得据其决定卸载。
4. **退休先准备后失效**：`RetireDetailed` 在身份失效前完成票据、队列预留与等待表容量；任何失败返回拒绝且资源仍 Alive（`TestRetirementTransaction` T2/T10、`TestRetirementReservation` R11）。
5. **票据绑定队列与资源身份**：`RetirementReservation` 绑定 `queue_id` 与槽 index/generation；跨队列/跨资源提交拒绝且不消费票据。
6. **图关闭准入**：仍有边或在世租约时 `TryCloseAdmitted` 拒绝且一字不动；`Clear()` 不能绕过租约判据。
7. **完成证明按队列**：`Complete` 只针对某条已提交 token；多队列、录制未提交、提交失败/丢弃、`Unknown` 各自保留资源。

B02/B03 必须在此之上扩展，而不是另建竞争事实。

## 5. 线程契约

| 组件 | 已实现契约 |
|---|---|
| `ResourceControlStore` / `GenerationalSlotMap` | 拥有者线程分配、释放、借用发起与归还（头文件明示）；控制块独立寿命只保证借用归还可执行 |
| `ResourceDependencyGraph` | 内部 `Mutex` 串行化；只读查询也计诊断并可能重建反向索引，不可假设无锁 |
| `ResourceRetirementRing` / `DeferredRetirementQueue` | 主线程（录制期入队、帧末泵动） |
| `ResourceUseSet` | 自身 `state_lock` → `FrameSubmission::state_lock`；绑定时用途与租约全部转发，禁止两层各自宣称成功 |
| `SubmissionTracker` | 每物理队列同步域；记录与 fence 观察在其锁内 |
| `ResourceLifecycle` | 状态写入仅 owner 线程；跨线程只投递请求；查询可任意线程读取 |

阶段 B **不**引入通用的“任意线程操作资源”能力。跨线程只允许请求投递与有界交接；诊断快照遵循现有各自锁序，不持外部锁回调。

## 6. 已有但未生产接线的能力

| 能力 | 现状 | 归属任务 |
|---|---|---|
| 目标状态机 `ResourceState`/`ResourceFailure` | 契约与测试存在；生产资源基本未消费 | B02/B03/B08 |
| 身份级卸载准入 | 仅 `GeometryAssetRegistry` 使用；其余注册表仍以各自条件判断 | B03/B08 |
| 共享持有权（多使用者份额归还） | **B02 已提供** `ResourceHolderRegistry` / `ResourceHolderShare`：独立份额、最后一份判定、容量显式拒绝、身份作废与 fail-closed；字体路径以既有借用/聚合体表达使用，未额外叠加份额 | B02 完成 |
| 可靠待退休请求（受理后持久重试） | **B03 已提供** `ResourceRetireBook`：受理即 Closing、依赖阻塞保留、自动重试、幂等与显式容量失败；`CredentialRetireBook` 仍是部分资源的凭据派发簿 | B03 完成，接线见 B08 |
| 既有依赖者在退休后取得授权借用 | B03 保留身份与载荷，既有借用/租约可完成工作；新准入由管理器查询 `IsClosing` 拒绝 | B03 完成，接线见 B08 |
| 命令单元用途与逐 token 证明 | `FrameSubmission`/`ResourceUseSet` 已完整实现并有大量 CPU 门禁；**B04 新增** `ResourceUseEvidence` 汇合跨队列证据（全部完成才放行，Unknown/Pending 保留） | B04 完成，接线见 B08 |
| 无后续帧关闭泵 | 设备/上下文关闭贡献者与资产/缓冲泵已存在，关闭期有有界循环；B04 以 `ResourceUseEvidence` 证明“只重复泵动即可随证据推进收敛”，不新增帧驱动 | B04 完成，关闭对账见 B09 |
| staging 终态归因 | **B05 已提供** `StagingHandoffLedger` 与真实直读门禁，分别观测 IO 写入、回调派发、上传接管、GPU 在飞与终态；历史残留根因尚未复现 | B05 完成（门禁），根因定位待真机接线 |
| CPU/GPU 驻留与内容版本 | **B06 已提供** `ResourceResidency`：CPU/GPU 正交状态、重建能力、源/镜像/载荷版本与有损判定；具体资源尚未接入 | B06 完成，接线见 B08 |
| 统一诊断快照 | **B07 已提供** `ResourceLifecycleSnapshotBuilder`：逐资源行、字段掩码、数据源覆盖度、截断与证据统计；完整协议/UI 留阶段 E | B07 完成，接线见 B08 |

### 6.1 B02 共享份额组件

`inc\hgl\core\ResourceHolderRights.h` 新增 `ResourceHolderRegistry<Tag>` 与 `ResourceHolderShare<Tag>`，只登记使用权益，不拥有载荷、不登记依赖、不保护物理存活、不证明 GPU 使用：

- `Acquire` 为同一身份发行独立份额；失败（无效身份、容量、出参仍有效、注册表已失效）不改变计数与序号。
- 份额析构即归还；重复归还报 `AlreadyReleased`；移动是交换，归还义务不会消失。
- 最后一份归还（含析构）在原槽位保留待交接身份，管理器可通过 `VisitPendingReturns` 枚举；此身份的新份额被拒绝，待交接槽也计入容量。退休簿容量不足时记录仍保留。
- `Forget` 仅在权威确认身份失效或域已关闭时作废份额与待交接记录；在世或无法确认时显式拒绝，旧份额归还得 `StaleShare`，不会误减同槽新代际。`BeginClose`（兼容入口 `Clear`）只关闭新份额准入并返回仍在世份额数；既有份额须正常归还，待交接记录保留。
- 待交接记录仍由注册表持有：`HandoffPendingReturn` 要求退休簿绑定管理域，并校验权威存活及重复请求上下文；失败保留记录。管理器仍须保持注册表存活并调度交接和泵动，本组件没有强制依赖图准入。它不是 C02 完整生产闭环。
- 待交接记录占用容量；身份被权威证明失效后，管理器应在泵动中调用 `ReapStalePendingReturns()` 清理，否则长期运行会被历史记录耗尽容量。存活或无法判定的记录一律保留。
- 注册表先于份额析构时，归还经存活信标 fail-closed，不解引用已析构对象。
- 线程契约、容量语义与禁止用途见头文件；门禁为 `TestResourceHolderRights`。

### 6.2 B03 可靠待退休组件

`inc\hgl\core\ResourceRetireBook.h` 新增 `ResourceRetireBook<Tag>`：

- `Request` 成功需同时保存记录并在绑定的依赖图中关闭新边准入；未绑定图、权威不可用、身份失效、其他簿已接管和容量不足均显式拒绝，不留下半条记录。新持有和借用仍须由管理器接线。
- `Pump` 先用 `ResourceUnloadAdmission::PrepareSet` 做身份级依赖判定；仍有依赖者或无法判定依赖（未绑定图）时保留记录并分别归因，`Waiting` 也保留。
- 执行器返回 `Retired / Waiting / RejectedStale`，不允许用 bool 压平；执行器在执行当帧取得真实凭据，本类不保存 token。
- 身份代际保证旧请求不命中同槽新资源；`Clear` 只清理权威证明身份已失效或域已关闭的记录，其他记录及图准入关闭仍保留。
- 强制清图、按被依赖方摘边、或按依赖方摘除仍有租约的边会使相关依赖证据丢失；按依赖方摘除无租约的手动边仍是既有的正常注销路径。图关闭时结论也为未知，不得据此退休；执行器报告终态后须由权威确认身份失效才能清账，核实期间不重复执行。
- 请求前发生上述证据丢失同样拒绝受理相关身份；记录有界，容量或分配失败时保守拒绝图中后续退休请求并通过图统计暴露。权威证明失效的记录仅在容量紧张时回收，尚无在世身份的证据恢复协议。
- `ClaimClosing` 返回受理瞬间的边变更边界序号；并发抖动下，该序号之后不得再有任何依赖登记成功（`TestResourceDependencyGraph` P22 用真实线程证明登记与准入关闭共用同一串行化边界）。
- 簿和图须由管理器保持存活直至请求收敛；簿析构会释放可证明已失效的准入关闭。簿先于仍在世请求消亡属于责任丢失：该身份的准入关闭保持 fail-closed，阻止新依赖与第二个簿接管，管理器须用 `ResourceDependencyGraph::ReclaimProvenDeadRecords()` 在身份失效后回收孤儿记录并据此对账。图统计报告关闭条目及证据丢失数量，仍不等于完整关闭对账。
- 门禁为 `TestResourceRetireBook`；生产接线与关闭报告归入 B08/B09。

### 6.3 B04 跨队列证据组件

`inc\hgl\vk\ResourceUseEvidence.h` 新增 `ResourceUseEvidence`：

- `Add` 只接受有效 token，按 (queue_instance, device_generation, submit_serial) 去重；容量/无效 token 拒绝且不改变已有证据。
- `Query(oracle)` 的优先级为 Empty → Unknown（跨代际或 oracle 判 Unknown）→ Pending → Complete；仅 `Complete` 允许回收。
- 不使用某队列水位代表另一条队列；不组装 token、不等待 GPU、不读回。
- `Remove` 必须用 oracle 证明该条记录完成；`Clear` 和 `PruneProven` 必须证明全部完成（空集合可幂等清空）。Pending、Unknown 和跨代际汇合未知时保留相关记录；`Visit` 供诊断。
- 与 `ResourceRetireBook` 组合即为无帧收敛路径：每轮泵动查询证据，Pending/Unknown 保留记录，Complete 后恰好退休一次。
- 门禁为 `TestResourceUseEvidence`；现有 `FrameSubmission`/`ResourceUseSet` 仍是命令单元级的权威，本组件只做资源级汇合，不复制其状态。

### 6.4 B05 staging 阶段账本与门禁

`CMAssetsManage/inc/hgl/asset/StagingHandoffLedger.h` 新增纯账本 `StagingHandoffLedger`（不分配、不映射、不等待）：

- 阶段：`IoWriting → CallbackDispatched → UploadOwned → GpuInFlight → Released`；取消路径 `IoWriting → CancelPending → Cancelled`。
- `CanReclaim` 只在 `CallbackDispatched / Cancelled / Released` 为真：IO 可能仍在写或取消未确认时禁止回收。
- `CancelPending` 期间的重复取消保持幂等，不能将仍在写入的请求转成 `Cancelled`；只有 IO 终态确认后才能回收。
- `GpuInFlight` 期间 `Cancel` 一律 `Illegal`；重复终态/迟到回调不得覆盖；容量与重复编号显式拒绝。
- `Submit` 保存一次提交凭据，`CompleteGpu` 只在完成预言机证明该凭据完成后进入终态；`Pending/Unknown` 保留在飞状态。该账本仅适用于调用方已证明所有 GPU 使用属于此单次提交的情况，多次提交或未决录制须另行汇合证据。测试中的预言机是模拟，尚未接入实际上传链，不能作为真实 GPU 回收证明。
- `LeakCount/LeakBytes/BytesInPhase` 供关闭报告按未终态条目如实归因；`CompactTerminal` 只压缩已终态条目。

门禁 `TestStagingHandoffContract` 用**真实** `LoadedFileManager::SubmitDirect` + 内存字节源覆盖：

- 直读成功：字节写入调用方缓冲，终态恰好一次，无泄漏；
- 容量不足：失败终态走取消回收，不计正常完成；
- 阶段纪律：IO 未确认不可回收、GPU 在飞不可取消、迟到终态被拒；所有权移交给上传作业后 handler 也不得取消（S9），只有上传作业的完成才让 staging 可回收。
- 在测试字节源的真实直读中阻塞 IO 写入，重复请求取消后确认不能提前回收；解除阻塞并派发取消终态后恰好结算一次。该用例验证账本与测试 handler 的交接，并非 Texture/Geometry 生产链已接入。
- 同一账本的受理编号严格递增，终态压缩不允许编号复用；容量拒绝不推进编号水位。对接生产时须确保同一账本绑定同一单调编号来源，不能混用会重复或乱序的来源。
- 容量/重复编号/泄漏字节的显式归因。

**定位状态（诚实边界）**：本门禁证明阶段契约与真实直读路径的终态唯一性，但**没有复现**历史 staging 残留，也没有确认其根因。复现需要真机下对 Geometry/Model streaming 的 `direct_all`、上传回调与 GPU 完成做同一账本接线；在此之前不得声称已定位或已修复。

### 6.5 B06 驻留与内容版本组件

`inc\hgl\core\ResourceResidency.h` 新增纯契约 `ResourceResidencyDesc` 与迁移函数：

- 维度：`CpuResidency`（MetaOnly/Loading/Resident/Unloading/Failed）、`GpuResidency`（Absent/Uploading/Resident/Evicting/Failed）、`RebuildCapability`（Unknown/NotRebuildable/FromSource/Discardable）。
- 版本：`source_version`、`cpu_mirror_version`、`gpu_payload_version` 均为 0 表示未知/不存在；非零值属于同一内容版本域，相等必须代表内容一致；`mirror_valid` 与版本分开；`gpu_contents_dirty` 表示 GPU 写入后镜像不再代表最新内容。
- CPU 丢弃：必须 `FromSource` 且源版本与有效 CPU 内容版本一致，或显式 `Discardable`；否则 `Irrecoverable` 且状态不变。
- GPU 卸载：GPU 内容未写脏，且有效 CPU 镜像或可重建源与 GPU 载荷版本一致才无损；否则 `WouldLoseData`，只有显式 `allow_lossy` 才放行；卸载后载荷版本归零。CPU 重新加载不会抹除 GPU 写入的脏标记。
- GPU 上传：开始时选择并记录有效 CPU 镜像（优先）或重建源及其版本；镜像上传期间拒绝 CPU 卸载。完成时必须与所选输入和记录版本一致，输入在途失效或变化则拒绝完成，不能以后来出现的其他输入替代。调用方仍须固定真实字节并证明上传内容、版本和操作完成凭据对应；本描述不证明异步操作或 GPU 提交完成。
- 非法迁移一律先判断后修改，测试以描述全字段比对拒绝无副作用。
- 门禁为 `TestResourceResidency`；真实资源的驻留接线与 Buffer 卸载/恢复试点属于阶段 C。

### 6.6 B07 生命周期快照组件

`inc\hgl\core\ResourceLifecycleSnapshot.h` 新增 `ResourceLifecycleSnapshotBuilder`：

- 行内以 `SnapshotField` 位掩码声明“真的观测到”的字段；未观测不得被读成 0 = 没有。
- 每个数据源（生命周期/驻留/持有/借用/依赖/退休/证据/字节）有独立 `SnapshotCoverage`；只有全部 `Complete` 且无截断时 `IsComplete()` 为真。
- 覆盖度**保守汇合**：同一数据源可被多个采集器观测，首次 `SetCoverage` 给出本轮基线，之后**只许降到更差等级**（`Complete > Sampled > Unavailable > Absent`），后到的 `Complete` 不得把已降级的来源抬回。需要新一轮采集请新建 builder。
- 容量固定，超限显式计入 `rows_truncated`；不伪装已采集。
- 退休、证据、持有及依赖聚合仅计对应掩码已观测的字段；声称完整的来源若存在缺失字段或未观测证据，构建时降为 `Sampled`。阻塞行按显式原因计数；`Describe` 输出覆盖度与截断标记。
- 字节保留 `bytes_estimated`，估算不冒充显存实测；不触发 GPU 等待或读回。
- 与 `ResourceTelemetryLedger` 互补（账本按 kind 聚合，快照逐资源记录可行动状态）。
- 门禁为 `TestResourceLifecycleSnapshot`，并与 B02/B03 组件组合验证；DebugBridge 协议与 `ulre-render` 展示属于阶段 E。

### 6.7 B08 最小生产接线：字体数据源缓存

`inc\hgl\graph\font\FontSource.h` + `src\SceneGraph\font\FontDataSourceManage.cpp` 接入新基础组件：

- `RequestReleaseFontSource(handle)`：受理后进入可靠待退休簿；已消亡身份直接 `RejectedInvalid`，不产生无法执行的记录。
- 泵执行器以既有 `ReleaseFontSource` 为**唯一物理销毁权威**：无借用当场释放；借用中由既有推迟表接管；失败保留待重试。
- `PumpFontSourceRetirement()` 先收割已归还借用的推迟载荷，再推进待退休记录；`RequestReleaseFontSource` 受理后立即泵一次。
- Closing 语义：`AcquireFontSourceHandle` 不再把 Closing 身份当作缓存命中（按未命中重建新代际），`FindFontSourceHandle` 不返回它；既有聚合体/借用仍可工作。
- `CloseFontSourceCache` 先泵动，域关闭后清账并如实上报残留请求数。
- 槽表支持「借用归还钩子」（`SetBorrowReturnHook`）：最后一份借用归还且载荷进入推迟表时回调所有者，使推迟载荷无需后续帧即可收割。
- `AppendFontSourceLifecycleSnapshot` 从槽表枚举在世身份，不依赖按名字的缓存索引，因此同名替换不会遗漏仍在等待退休的旧身份。已失效但仍待借用归还或收割的载荷尚未列为行，出现时生命/驻留/借用/依赖/退休覆盖度降为 Sampled；持有/证据/字节仍为 Absent。推迟表里的行（借用已全部归还、等待所有者收割）必须同时声明借用字段且借用数为观测到的 0，否则本采集器声明的 `Borrows=Complete` 会被自己的行推翻。
- 聚合体切换使用源时归还旧借用并立即收割（`DropActiveBorrow`），已受理退休的旧载荷不依赖后续帧或显式泵；选择源时跳过已失效身份，避免切回死句柄。字体缓存安装借用归还钩子，外部借用归还即触发收割。
- `CloseFontSourceCache` 之后缓存可重建：`BindDomainOnce` 检测到域已关闭时重建底层控制存储并绑定新域，旧域身份保持永久失效；重建失败显式报错且缓存不可用。

门禁 `TestFontSourceRetirement`（真实进程级字体缓存）覆盖：受理即关闭新命中、既有聚合体可继续、新代际不复用旧身份、借用归还后收割、已消亡身份拒收、快照覆盖度与字段掩码、切换源自动收割、关闭后重建身份域。`TestFontSourceOwnership` 的推迟销毁用例先于整域关闭用例执行，避免关闭后新建身份失败而被静默跳过；两个门禁在字体不可用时返回 77，由 CTest 记为 SKIP，不冒充通过。

诚实边界：字体的 `RefAcquire/RefRelease` 目前不是阻塞来源；借用归还后的物理收割仍由既有 `DrainFontSourceDestroy`（泵动/关闭时）完成。GPU 证据与持有份额对字体不适用，未伪造。

## 7. 阶段验收记录（B09）

以下为**本次实际执行**的结果，未执行项如实列出。

1. 重建并运行阶段 B 新增门禁与相邻既有门禁共 21 项：`TestResourceHolderRights`、`TestResourceRetireBook`、`TestResourceUseEvidence`、`TestStagingHandoffContract`、`TestResourceResidency`、`TestResourceLifecycleSnapshot`、`TestFontSourceRetirement`，以及 `TestResourceBorrow`、`TestUnloadAdmission`、`TestResourceDependencyGraph`、`TestDeferredRetirementQueue`、`TestGeometryRetirement`、`TestSubmissionEvidenceChain`、`TestFontSourceOwnership`、`TestSlotMapCapacity`、`TestRegistryCommit`、`TestRetirementTransaction`、`TestRetirementReservation`、`TestResourceLifecycle`、`TestManagedResource`、`TestResourceReleaseContext`——**21/21 通过**。
2. 额外运行与字体/文本/上下文相邻的 3 项：`TestTextRectLayout`、`TestBufferHandleLifecycle`、`TestGraphicsContextShutdownCallbacks`——**3/3 通过**。
3. 未运行完整 CTest 套件，也未运行真机 GPU 用例；因此以下结论**不在本次证明范围内**：Vulkan 在飞卸载、多队列真实完成、RT/纹理/几何的生产退休接线、设备关闭全路径。
4. 字体路径验证了“受理 → 关闭新命中 → 既有使用者继续 → 借用归还后收割”的真实行为；但字体 `RefAcquire/RefRelease` 当前并非阻塞来源，借用后的物理收割仍依赖既有 `DrainFontSourceDestroy` 在泵动/关闭时执行。
5. 历史 staging 残留未复现、根因未确认；B05 只证明阶段契约与真实直读路径的终态唯一性。

## 8. 禁止的兼容写法

- 以 `bool`/裸指针为空同时表达“已受理但等待”和“失败”。
- 在 owner 之外 `delete` 托管载荷，或用拥有型智能指针充当第二销毁权威。
- 用 `ResourceRef` 拷贝、句柄拷贝或借用计数冒充共享持有份额。
- 依赖阻塞时丢弃请求而不保留，或依赖解除后要求业务方手工重试。
- 用固定帧数、最后渲染 token、单次 `WaitIdle` 或某队列水位代表全部用途完成。
- 把 `MetaOnly`、GPU `Absent` 与生命周期 `Destroyed` 混为同一状态。
- 把同步身份表（`SyncResourceRegistry`）当同步对象或底层资源 owner。
- 将协议/诊断快照变成隐式 GPU 等待或强制读回。

## 9. B01 验收

- 以源码核对冻结了权威、状态、结果、顺序和线程契约；未修改引擎行为。
- 明确区分“契约已存在”和“生产已接入”，后续任务据此复用或补齐。
- 阶段 A 的未知项不因本文而变成已知；依赖真实性仍由各迁移任务逐路径核实。

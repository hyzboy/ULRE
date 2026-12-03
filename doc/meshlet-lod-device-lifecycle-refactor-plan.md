# Meshlet LOD：设备生命周期架构重构计划（方案 A）

## 1. 目标与范围

以设备为所有权边界，分批建立可靠的提交完成证明、帧录制事务、共享 Geometry
退休和关闭仲裁；再将 C4 生产选择流程接入这些能力。每批可单独验证，不把探针
通过当作生产放行，也不以一次大规模切换替代渐进迁移。

**首版目标**：单设备、单世界、主视图、单条主渲染提交；Meshlet LOD 生产路径
默认关闭，保持旧 leaf Meshlet 路径和既有 RT 行为。多世界、多队列和单资产卸载
必须有正确的安全边界和拒绝策略；不要求本计划首次交付全部功能或性能优化。
Meshlet 数据仍由 GLTFConvert 离线构建，运行时不做实时切分。

**不在范围内**：更换 Vulkan 同步后端、全面重写渲染图、实时重建 Meshlet、
多 GPU、完善所有资源的热重载，以及在 C4 完成之前开放 selected 绘制。
Timeline semaphore 可作为后续优化，不能代替当前验收。

本文件是待实施的架构方案，不代表现有代码已经满足这些契约。实现时先复核当前
工作树和其他会话的进展，不覆盖未提交改动；原 Meshlet 设计与构建契约仍需在
各阶段完成后同步更新。

## 2. 已确认的现状与风险

| 位置 | 现状 | 后果 |
|---|---|---|
| `inc/hgl/vk/VKSubmissionToken.h`、`src/Vulkan/VKQueue.cpp` | 成功提交返回含 queue instance、device generation、serial、fence index 的值凭据；查询仍需原 `DeviceQueue`，结果为 bool | token 不能单独恢复完成查询；队列销毁可能带走证明；pending、非法和错误无法区分 |
| `src/Vulkan/VKDevice.cpp` | 多个 `DeviceQueue` wrapper 可能包装同一实际 `VkQueue`，transfer 也可能回退到 graphics | wrapper 身份不等于 Vulkan 外部同步域 |
| `src/Vulkan/VKSwapchainRenderTarget.cpp`、`inc/hgl/vk/VKOffscreenRenderTarget.h` | RT 记录最近一次 queue submit token；swapchain 提交后可能 present 失败并推进槽位 | 提交事实与 present 必须分离；稍后重采样当前槽或覆盖的 last 值不安全 |
| `src/ecs/support/render/WorldRenderRunner.cpp`、`src/ecs/systems/render/frame/SwapchainSubmitSystem.cpp` | 提交发生在 RenderSubmit 阶段或 fallback；目前向上主要返回 bool 和 queue 状态 | 成功提交与资源引用绑定之间需要可靠、不可丢失的交接 |
| `src/ecs/support/render/FramePassScheduler.cpp` | 已有 compute pass、资源屏障及帧状态事务；abort 作废布局状态不等于自动丢弃已录制命令 | 可复用调度器，但资源生命周期事务不能被误认为已经存在 |
| `src/SceneGraph/asset/GeometryAsset.cpp` | `OnUnloadPayload()` 和析构可直接销毁 Geometry，引用归零策略允许卸载 payload | 仅声称 registry 只支持整表 Clear 不能防止运行时释放 |
| `src/SceneGraph/geo/VKGeometry.cpp` | 析构归还多种池区间和 ID；`ReleaseClusterTables()` 先归还区间、后刷新 base row，且该调用未检查刷新结果 | 不能证明在途 GPU 安全；部分失败时无法作为可靠退休事务 |
| `src/SceneGraph/render/GraphicsContext.cpp`、`src/Work/AppFramework.cpp` | 两处等待设备；局部失败路径保留 module manager，但 context 和 device 外层仍继续析构 | `GeometryAssetRegistry` 为 context 成员，其析构仍会 Clear；失败保护不能跨对象析构形成闭环 |
| `src/Vulkan/VKTextureReadback.cpp`、`src/Vulkan/VKBufferReadback.cpp` | 存在直接 `vkQueueSubmit` / `vkQueueWaitIdle` | 只追踪 `DeviceQueue::Submit` 不能证明全设备或全资源已安全 |

`ClusterSelectionSlot` 目前是状态/容量契约层，不是生产选择器。已修复的边界包括：
只在 Complete 后 CPU finalize、在途 Invalid 保留 token、实际 work item 数可小于
容量及安全的向上取整。GPU 计数与 Ready 发布、生产录制和提交接线仍未完成。

**撤销之前方案 B 的两条建议**：等待固定 N 帧不能证明 GPU 完成；timeout 或普通
错误不能伪装成 `VK_ERROR_DEVICE_LOST`，也不能据此无序释放。它们均不可作为本方案
或任何回退方案的安全前提。

## 3. 全局不变量

1. **证明而非推测**：时间、帧号、逻辑 frame slot、present 结果和另一条 queue
   的完成均不能单独证明某次提交完成。wait timeout 只能是 Pending。
2. **身份和生命周期**：token 包含设备代际和提交域身份；原 wrapper 或 RT 消失
   后，只要 token 仍被持有，完成证据必须可查询，不能悬挂裸指针。
3. **提交交接**：所有引用及提交记录在调用 Vulkan 前预留；成功提交后，以无分配、
   不可失败的方式关联该次 token；present 失败、resize、回调失败不能撤销提交事实。
4. **录制也是引用**：CPU 快照、正在录制和已录制未提交的命令均可能持有资源。
   只有发布为实际提交依赖，或由 command buffer 所有者证明命令已丢弃，才能解除。
5. **封锁后收集**：退休必须先阻止新引用并处理并发中的录制，才能确定依赖集合；
   未追踪的潜在消费者存在时，不得声称依赖集合完整。
6. **隔离直至安全**：Geometry ID、所有相关 pool ranges、base row、直接 GPU buffer、
   descriptor/BDA 及其宿主所有者按实际引用统一保护；generation 不能保护已解出的 BDA。
7. **关闭所有权完整**：未证明 quiesce 时不能销毁 GPU 依赖对象或设备。局部跳过
   `Clear()` 不能阻止成员析构；必须由拥有完整依赖树的上层决定继续存活或终止策略。
8. **失败不伪装成功**：提交失败、device lost、无效 token、未知消费者、OOM、
   发布失败与普通 pending 分别报告；不得以空结果或旧状态冒充成功。
9. **GPU 内存同步独立于完成证明**：token 解决提交完成与复用，不自动提供 pass
   间、跨队列的执行顺序、内存可见性、队列族 ownership 或 host cache invalidate。
10. **先守门再启用**：只有相关提交和资源引用覆盖完整、失败路径可验证，才可开启
    对应生产能力；迁移期间保留旧路径，不能混用两个所有权模型释放同一资源。

## 4. 目标架构与所有权

```text
AppFramework / 其他设备所有者
  └─ 设备生命周期域（逻辑组件，具体类名以实现为准）
       ├─ 真实 VkQueue 同步域：submit / present / queue-idle 的外部同步
       ├─ SubmissionTracker：身份、完成证据、token 生命周期与状态查询
       ├─ FrameSubmission：录制引用 → 已提交引用的不可失败交接
       └─ ResourceRetirement：封锁新引用、等待证明、退休资源

WorldRenderRunner / FramePassScheduler
  └─ 生产选择批次：只拥有批次缓冲和状态；向现有命令缓冲录制
```

不要求预先新增四个独立类：优先复用现有模块，按职责和生命周期划分接口。
追踪服务必须早于受追踪 queue 创建并晚于最后的证明释放；实际封装位置由 R0
盘点确认。`GraphicsContext` 不拥有设备，不能作为最终设备销毁仲裁者。

### 4.1 完成证明与 queue 同步

`GpuSubmissionToken` 仍是不可变值，原则上保留当前 ABI；配套持有的**完成证明
租约**（可为设备追踪记录的引用，不要求 token 裸值携带指针）保证记录和 fence
活到查询结束。API 形态示意：

```text
AcquireEvidence(token) -> evidence / error
Query(evidence) -> Pending | Complete | Invalid | DeviceLost | Error
Wait(evidence, finite_timeout) -> 同上
ReleaseEvidence(evidence)
```

- 已签发 token 的记录在 wrapper 注销或 swapchain 重建后仍可使用；首版可拒绝
  注销未完成记录并保留 fence，也可迁移到设备管理的独立记录，但不得引用已析构对象。
- 必须定义谁持有租约、复制/释放规则和 tracker 关闭顺序；使用过期或错误代际
  的 token 明确返回 Invalid。已完成记录也不能在仍有合法持有者时被静默回收。
- fence 复用前确认旧信号；旧 serial 的完成证明在复用后仍成立。将提交、fence
  状态和追踪记录的并发访问纳入同步设计，禁止查询与 reset 竞态。
- 实际 `VkQueue` 的 submit、present 和 queue wait 必须遵守 Vulkan 外部同步。
  wrapper 共享同一物理队列时共享同步域；graphics/transfer 句柄相同时也合并。
  raw Vulkan queue 调用迁入同一域或在覆盖证明中显式隔离。
- 互斥锁不应跨可能等待外部线程提交/发信号才能完成的无界等待持有；定义锁顺序，
  防止 wait、submit、注销、回调死锁。Vulkan host synchronization 与 tracker
  状态锁各自保护的对象应写入实现文档。
- 可保留现有 bool API 作为过渡适配，但新退休和关闭路径不得使用 bool 混淆状态。

### 4.2 帧录制与提交事务

沿用现有 `FramePassScheduler` 的 pass/资源声明，在提交边界扩展**资源引用事务**；
它与现有布局状态事务协作，但不是同一事实。

```text
Open → Recording → Recorded → SubmitPrepared
  → Submitted(token, evidence) → Retired
  ↘ DiscardPending → DiscardConfirmed
```

- 在 CPU 收集或录制首次可能接触资源前取得引用/快照租约，覆盖构建候选、
  命令录制、提交准备与等待。资源封锁和获取租约必须同一同步域下线性化；
  先取得者计入依赖，后取得者拒绝。
- 预留提交记录和引用转移所需空间；预留失败时不调用 `vkQueueSubmit*`。
  批次提交由 RT/queue 保持原有所有权，选择器不得自行 submit/reset。
- 成功 submit 后立即无分配绑定真实 token，并同步交付本次结果；即便 present
  失败、RT 替换或 resize，也保留 Submitted。不得依赖随后读取 `GetQueue()` 或
  一份可能被下一次调用清空的 last-token。兼容旧 bool 的适配保持原语义。
- 录制错误或确定未提交时，先阻止该命令缓冲提交，再由其所有者 reset/free 或
  其他有证明的丢弃路径确认，最后释放录制引用。已提交绝不能 Cancel。
- 对 `vkQueueSubmit*` 返回 device lost 等无法按普通未提交安全处理的结果，冻结
  事务及资源并转设备终态协议，不臆测执行与否。
- 一次录制若由多个实际提交消费，逐一绑定；多队列共享资源必须记录所有消费者，
  后续 token 只有在明确同步依赖可证明覆盖之前 token 时才能合并。
- 跨队列传输另行声明 semaphore、stage/access、必要的队列族 ownership transfer；
  fence 完成仅用于 host 侧退休。WSI presentation 也需按其独立生命周期处理。

### 4.3 共享资源退休协议

将 Geometry 的可销毁载荷和所有 GPU 依赖转交给设备域持有的退休记录；几何资产
句柄失效与 GPU 数据真正回收分离。`Geometry::~Geometry()` 不得在未知状态下直接
归还已发布资源；未发布、无引用的构建失败回滚仍可走明确的即时清理路径。

```text
Active → ClosingToNewReferences → AwaitRecorded → AwaitSubmitted
       → ClearBaseRow → PublishClear → ReleaseRanges → ReleaseID → Retired
                                                ↘ Quarantined / retry
```

- 封锁新候选、模型模板、旧 leaf 绘制、异步提交及其他读者；不仅覆盖 Cluster cut。
  已构建的候选/CPU 快照和可重复提交的 command buffer 必须被追踪或失效。
- 引用集合采用实际资源租约及事务提交证据。若首版无法完整枚举 BDA 或间接引用，
  则在选择开启期间强制设备/上下文级 pin，禁止对应 unload、replace 和资源回收；
  不以单个“最近 token”代表全体读者。
- base row 清零的 CPU 写入、dirty commit、GPU 上传与后续消费者可见性是不同事实：
  R0 必须查明池的实际提交机制。清零及其上传/屏障完成、或通过明确的队列依赖保证
  后续消费者观察清零，才能满足复用前的发布条件；仅 `Write()` 返回 true 不等于
  GPU 已看见。若无法证明可见性，隔离 ID 和 ranges，不执行复用。
- 记录每个范围和 ID 的释放进度；清零/提交/释放失败不得再次释放已释放部分，
  不得提前复用尚受保护部分。若现有 pool 接口不能支持失败可恢复的分步提交，
  先增加预检/保留或隔离机制，不能宣称事务具备原子回滚。
- `GeometryAsset::OnUnloadPayload`、引用归零、替换、注册失败、`Clear()`、直接
  `Geometry` 所有者和 shutdown 都要盘点；不允许一个入口绕开退休协议。
- 生命周期范围包含 `GeometryData` 引用的顶点/索引等实际 GPU 载荷；不可仅搬走
  SSBO 行号后立刻析构仍被命令使用的 buffer。

### 4.4 设备关闭仲裁

由设备所有者暴露显式、幂等、可重试的关闭接口；析构是最后步骤，不是首次尝试：

```text
Running → StopAdmissions → StopProducers → ResolveRecorded
        → DrainSubmitted → QuiesceDeviceAndWSI
        → RetireResources → DestroyDependents → DestroyDevice → Closed
                                      ↘ Blocked / DeviceLost
```

- 先阻止所有新录制、新提交和资产发布，再停异步生产者；处理未提交录制，之后
  有限等待已追踪 fence/信号。确认 raw submit、上传、readback、离屏、present
  等设备活动的覆盖；部分追踪不能替代整个设备的 quiesce。
- `vkDeviceWaitIdle` / `vkQueueWaitIdle` 没有 timeout 参数；不能声称有限 fence
  等待自动覆盖 WSI 或未追踪工作。明确哪些最终 quiesce 调用可能阻塞及宿主的
  退出策略；不要把线程超时当作调用已结束或安全销毁。
- `Pending/timeout` 与普通 `Error`：返回可观察的 Blocked，整棵依赖对象树继续
  存活，允许重新查询或恢复；不得先销毁 context 的成员再保留孤立 manager。
- `VK_ERROR_DEVICE_LOST`：进入独立终态、禁止新提交和资源复用；逐项核对 Vulkan
  与具体资源/WSI 的合法销毁条件后清理，不通过伪造成功 token 放行。设备重建
  使用新 generation，旧凭据不可证明新设备状态。
- 强制退出策略需由宿主明确选择，并与可持久保活的进程/资源所有权相匹配；
  若无法安全保活或证明可清理，必须报告致命错误，不能自动降级成“正常关闭”。
- 覆盖初始化中途失败、重复关闭、析构前未显式关闭、直接构造 `GraphicsContext`
  的测试与其他宿主；不要只改 `AppFramework` 一条路径。

### 4.5 三种租约与状态不可混用

实现时用不同类型或清晰的接口区分以下概念；一个 `bool in_flight`、一个 token
或一个引用计数不能同时代表它们：

| 保护对象 | 存活区间 | 如何结束 |
|---|---|---|
| 资源/快照租约 | CPU 正在构建候选、录制可能读写该资源，或持有可重复提交命令 | 丢弃由命令所有者确认；提交后转成 GPU submission 引用 |
| 完成证明租约 | 提交凭据可能被任何事务、退休项或关闭流程查询 | 查询方释放；tracker 才可回收相应历史记录和 fence 元数据 |
| GPU 资源引用 | GPU 有一条或多条已提交命令可能访问该资源 | 所有依赖提交均被证明 Complete，或进入被策略覆盖的 DeviceLost 终态 |

- 引用增减和 retire gate 有共同的线性化点。拿到 `Closing` 的资源不得再开始
  新录制；先拿到租约的操作必须完整进入事务，不能只增加计数却漏记 token。
- 一次资源可同时被多 world、多 RT 和多 queue 引用。退休项存拥有者/代际和
  明确依赖集合，不能用全局“最近提交”或每帧一个 `last_token` 覆盖旧依赖。
- token 作为值可复制不代表其 fence/历史记录可以释放。API 必须明确值凭据、
  完成证明租约和资源租约各自的复制、转移和释放语义。
- `Complete` 只说明某提交的工作完成；还要确认 host readback 的 cache invalidate、
  base row 发布、跨队列依赖、GPU barrier 和其他消费者状态，才能推导资源可复用。

### 4.6 首版接口边界建议（不是预设类名）

实现者可以按现有代码风格调整命名，但必须维持以下接口语义，避免调用方自己拼接
状态或绕过 owner：

```text
DeviceSubmissionService:
  Submit(queue-domain, command-batch, waits, signals, pre-reserved-record)
    -> SubmitResult {status, token/evidence}
  Query/Wait(evidence, timeout) -> SubmissionStatus

FrameSubmission:
  AcquireResource(resource, usage) -> ResourceLease / error
  MarkRecorded(command-owner)     -> status
  PrepareSubmit()                 -> reservation / error
  CommitSubmitted(reservation, evidence) -> void, cannot fail
  ConfirmDiscard(command-owner)   -> status

ResourceRetirement:
  BeginRetire(resource-generation) -> accepted / already-closing / error
  CollectDependencies()            -> pending / complete / blocked
  AdvanceRetirement()              -> progress / retryable error / quarantined

DeviceOwner:
  Close(explicit policy) -> Closed / Blocked / DeviceLostFinalized / Error
```

- 示例表达语义，不要求一一照抄类型。若调用方需同时读 token 和 evidence，二者
  必须由同一次成功提交产生，不能分两次采样。
- `CommitSubmitted` 不进行堆分配、容器增长、可失败回调或不受控锁等待。提交前
  reservation 已证明具有足够容量；若无法满足，不得调用 Vulkan submit。
- `ConfirmDiscard` 只能由拥有 command buffer/recording transaction 的组件调用；
  Scheduler 把布局状态标为 Aborted 不等于命令已 reset、丢弃或不再会被提交。
- `BeginRetire` 必须能阻止和新 lease 获取的竞态；对象销毁、asset handle 从 registry
  移除和 GPU payload 物理释放是不同时间点，应分别命名和观测。
- API 状态返回需包含可审计的原因/关联身份；不要通过 `nullptr`、空集合、默认
  token 或日志后返回成功编码错误。

## 5. 分批实施与验收

每批开始前保存基线：分支、HEAD、工作树状态、相关测试与探针日志。每批完成后记录
改动范围、执行命令、结果、未覆盖项和阻塞；失败保持旧路径或停止推进，不以跳过
测试标记完成。计划中的文件是候选落点，R0 盘点后可调整，不要求为每个概念新建类。

### 执行协作规则（尤其适用于另一台电脑/新会话）

1. **重新发现当前仓库，不继承本文生成时的工作树假设。** 记录 repo、分支、HEAD、
   build directory、Vulkan SDK/驱动和未提交状态；确认计划文档版本及其它会话是否
   已实施其中某批。本文列的源码位置是盘点时的路径，不是对目标分支当前状态的断言。
2. **一次只执行一个 R 批次。** 不把 R1–R4 合并为一个大型改动；在前置批次门禁
   未满足前，不预先接线下游代码。一个批次内的小提交/变更必须可独立构建、测试、
   审阅；批次失败时停止推进并报告，不悄悄改写验收标准。
3. **先给批次计划，再编辑。** 列出目标文件、所有权调用链、测试目标、计划中的
   新接口和兼容层。发现需要扩大范围、改变本节锁定契约、引入新的同步后端、
   假设固定帧数延迟或强制销毁策略时，先停止并请用户/项目 owner 决策。
4. **检查而不覆盖用户工作。** `git status` 和 diff 后逐个确认受影响文件；不
   reset、clean、stash、checkout 或覆盖并发改动；不提交或 push，除非用户另行要求。
   新会话环境不包含旧会话内存时，以仓库和本文件为准，不假定测试产物可复用。
5. **遵守仓库规范。** 动代码前按 `.ai/skills/SKILL_INDEX.md` 阅读对应指南；
   引擎代码使用 HGL 类型、日志和锁，禁止引入 STL/CRT（`src/Tools/TexConv`
   例外规则仅适用于该子树）。沿用既有风格与 Vulkan 坐标约定；不为本任务改动
   shader ABI、Meshlet 资产格式或无关工具链。
6. **先跑最小相关检查，再扩大。** 按当前 CMake presets/configuration 找到实际
   target；至少编译被修改模块及其测试、运行相关纯状态测试、最后跑有界 GPU probe。
   路径和 target 以当前检出树为准，不能照抄另一电脑的绝对路径。记录完整命令、
   configuration、exit code、必要的 PASS 行及失败时最后日志。
7. **测试必须对准失败模式。** 用测试 seam/mock 注入 timeout、allocation fail、
   submit fail 和 close retry；不要真实触发 device lost。真实 Vulkan probe 必须有
   帧上限与外部进程超时；进程超时不是 GPU 完成证明，不允许因此释放资源。
8. **阶段交付须含证据。** 回复/交接注明：完成的 R 批次、具体改动和未改动项、
   测试命令与结果、剩余 blocker、下一批是否满足前置条件。不能只说“通过”或把
   设计文档状态改成完成；CI/硬件/driver 不可用要写明未验证，而不是跳过。

### 各批次修改范围与不应顺手扩大的边界

| 批次 | 允许的主要落点 | 本批禁止提前做 |
|---|---|---|
| R0 | 代码只读盘点、测试/日志、所有权矩阵；必要时写实现交接，不改生产行为 | 新 API、偷偷修复无关问题、声称追踪已覆盖 |
| R1 | `VKQueue`、`VulkanDevice`/设备属性、submission 记录与调用 wrapper；必要的 raw-submit 收口 | Geometry 释放策略和 Meshlet 生产开关 |
| R2 | 真实设备所有者、`AppFramework`、`GraphicsContext` 关闭协作及测试 seam | 让某个组件通过泄漏/`Discard()` 回避未解决的关闭状态 |
| R3 | `WorldRenderRunner`、提交系统、RenderTarget、FramePassScheduler 的资源事务边界 | Meshlet GPU 算法、Geometry 细粒度回收或 `WaitIdle` 每帧化 |
| R4 | Geometry/GeometryAsset/Registry/GlobalSSBO 池 retire path | 在依赖集合不完整时用 N 帧延迟或单个 token 释放 |
| R5 | ClusterSelectionSlot、生产 compute pass、相关参数/计数 shader 和有限集成探针 | Early/Late、Shadow、多世界、BVH、默认开启或 selected 绘制扩展 |

该表是范围护栏而非文件清单。若 R0 发现功能实际上位于别的文件，先补充调用链证据
并调整目标清单，不要为了匹配表格而制造空抽象。

### R0：覆盖盘点与失败复现（只观察，不切换生产）

**工作**

- 枚举设备创建/所有者/析构、所有 `DeviceQueue` 与 raw `vkQueueSubmit*`、
  `vkQueuePresentKHR`、`vkQueueWaitIdle` / `vkDeviceWaitIdle` 调用，包括上传、
  readback、profiling、debug、swapchain 重建及独立 probe；记录其队列句柄、线程、
  命令和资源所有权。区分运行时路径与工具/测试。
- 追踪 Geometry 所有发布、CPU 引用、候选生成、leaf 和 cluster 读取、直接析构、
  `OnUnloadPayload`、引用归零、替换、registry Clear 和 shutdown 入口。
- 核实 `GlobalSSBOBufferRegistry::Write` → `CommitRow` → dirty/upload → GPU 可见
  的时序、每帧副本和失败语义；核实 RT resize 时旧队列/fence/command 生命周期。
- 盘点宿主是否可在显式关闭失败时保持完整所有权树；标注不可恢复的析构入口。
- 固化当前 ABI 与 C4 probe 基线；必要时通过受控测试注入 pending/错误，不使用真实
  设备故障制造未定义行为。

**通过条件**：输出可核对的调用/所有权清单和覆盖边界；未能证明或禁止的入口
列为 blocker。**回退**：无生产行为更改。

**必须留下的盘点结果**（交接即可，不强制新增仓库文档）：每个活动的
`VkQueue`/queue family 与 wrapper ID；每个 submit 调用点的调用方、线程、命令
所有者、fence/token 去向；每个 render target 创建/销毁/resize 顺序；每条 Geometry
GPU 读路径和所有卸载触发器；每个共享池如何分配、dirty/flush、device upload、
销毁；每个宿主如何创建和销毁 device。对“找不到调用方/不确定”明确标 unknown，
不能推断不存在。

### R1：提交服务与真实队列同步域

**工作**：在 `VKQueue`、`VulkanDevice` / `VulkanDevAttr` 附近实现设备级记录、
证据租约和结构化结果；统一共享实际 `VkQueue` 的外部同步。将 R0 确认的 raw
提交/等待迁入相同同步域或显式隔离；先保留旧接口适配。明确 queue 销毁、设备
generation 和 RT 重建时的证据保留规则；所有资源分配在 submit 前完成。

**验收**：单/双 fence 环复用、错误设备/queue/fence/serial、未来 token、未完成、
有限 wait 超时、底层错误、device lost；wrapper 销毁与 RT 重建后持有 token；
两个 wrapper 共用真实 queue 的并发 submit/present/wait；注入提交失败和预分配失败。
在真实 Vulkan 设备以有限帧验证，不以 `WaitIdle` 冒充 token 验收。

**门禁/回退**：证据服务未覆盖特定入口时该入口禁止依赖新退休机制；保留旧 API
不等于旧 API 已安全。不得同时由旧 wrapper 和 tracker 双重销毁 fence。

**实施顺序**：

1. 先为 submission 状态和设备代际定义数据模型、溢出处理、并发锁序、记录回收条件；
   `submit_serial` 回绕必须 fail closed，不能静默回到 1。
2. 实现纯 CPU fake/backend seam 测试，覆盖记录预留、提交成功交接、fence reset/
   recycle 与并发查询，再挂接 `DeviceQueue::Submit`。
3. 处理所有真实队列 wrapper 的映射，按物理 `VkQueue` 建共享外部同步。`Present`
   和 `WaitQueue` 也参加相同同步规则；不能只保护 submit。
4. 迁移 raw queue 调用。若有意暂不迁移某条路径，记录该路径的 device/queue 及
   资源覆盖，R2/R4 不得把它视为已追踪。
5. 最后再调整 RT 的提交结果回传和 wrapper 注销；成功 submit 后的记录交接不可失败。

**新增并发验收**：两个 wrapper 共享同一 `VkQueue` 并发 Submit/Present/Wait；
queue wrapper 提前释放但 token lease 尚存；同一 token 并发 Query 与 fence reset；
记录被持有期间关闭 tracker 必须拒绝/Blocked。使用测试 seam 验证锁序和分配失败，
真实设备测试只验证实际 Vulkan 路径。

### R2：关闭仲裁与紧急保守门禁

**前置**：R0 确认所有宿主所有权路径；R1 查询能力可用。即使 C4 默认关闭，
关闭修复也不可依赖后续 C4 接线。

**工作**：先增加可注入的关闭状态机及宿主显式 Close；将 stop、drain、quiesce、
资源释放和设备销毁顺序上收到实际所有者。解决 `GraphicsContext` 成员析构绕过
局部保活的问题；必要时重构所有权，使失败时完整依赖树可持续存活。封锁未覆盖的
Geometry unload/replace；不能实施安全门禁的宿主必须报告并阻止进入受保护功能。

**验收**：正常、在途、录制未提交、重复 Close、部分初始化、timeout、普通错误、
device lost、重试成功及多个 context/独立宿主；验证失败时 Geometry、registry、
queue、device 的实际析构都未发生，成功时无双重销毁。检查 WSI 与 raw 路径覆盖，
而非仅 mock 局部函数。

**回退**：不允许恢复为“局部泄漏后继续销毁设备”或“超时当 device lost”。
若所有权树无法保活，停止该批并保持生产功能关闭，先解决宿主退出协议。

**关闭策略默认建议**：明确要求宿主在释放 DeviceOwner 前调用 `Close()`；`Close`
返回 Blocked 时宿主保留对象树并可稍后重试。析构只允许处理 Closed 或明确定义的
DeviceLostFinalized。不得在 C++ 析构中尝试返回一个调用方无法处理的失败。若具体
宿主不能保留对象树，必须在实施前向 owner 提出并解决其进程退出策略，不能由执行者
擅自选用强制 teardown、永久泄漏或 `std::terminate`。

**状态逐步迁移**：先让 `AppFramework` 使用显式 Close 并加测试，不立即删去
`GraphicsContext::Shutdown()`；随后其他创建 `VulkanDevice` 或独立 `GraphicsContext`
的宿主逐个接入；确认无旧宿主后，再移除重复/局部 quiesce 路径。析构可暂时保留
调试断言以发现漏调 Close，但不以断言替代生产 API 的安全结果。

### R3：资源引用与帧提交事务

**前置**：R1 与 R2 通过；盘点确认提交和丢弃边界。与现有 scheduler 布局事务并存，
不以新事务替代 pass barrier。

**工作**：在 `WorldRenderRunner`、`SwapchainSubmitSystem`、swapchain/offscreen RT
接入记录引用、预留、提交结果和确认丢弃；给同一提交的每个资源使用不可失败的绑定。
处理 present 成功/失败、swapchain 替换、提交系统 fallback、录制失败及 command
buffer 复用；先接入可控测试资源，不立即放行真实 Geometry 的细粒度退休。

**验收**：预留 OOM 不发提交；submit 成功后注入后续失败仍持有原 token；present
失败和槽推进后仍可退役；录制完成但未提交时不可释放；取消必须确认命令已丢弃；
重复提交及跨队列消费者分别计入依赖。真实 swapchain 和 offscreen 均覆盖，
Vulkan validation 无新增生命周期/同步错误。

**回退**：保留旧行为的适配层；若某路径无法可靠交接，禁止启用新路径，且资源
继续由保守 pin 或 quiesce 保护。

**逐帧交接约定**：一个 RenderTarget submit 包含的 pass 可能同时引用多种资源；
在 begin-record 前建立事务，将 pass 使用的租约并入该事务。`Submit()` 的兼容
bool 仍可表达历史“submit+present 综合结果”，但事务必须读独立 `SubmitResult`：
queue submit 已成功时，无论综合 bool 为何都进入 Submitted。submit 未发生时必须
拿到由 owner 给出的 NotSubmitted 证明才能进入 DiscardPending。结果 Unknown 或
异常错误进入 Blocked/Quarantined，不猜测是否已提交。

**旧 API 过渡**：先新增结果/回调通道并保持调用方兼容，再逐个迁移内建 RT 和提交
fallback；迁移期间对还不支持资源租约的提交路径维持设备级 pin/quiesce。不要同时
保留两个会各自递增的 submit serial 来源。

### R4：Geometry 退休与释放隔离

**前置**：R0 所有消费者及 unload 入口明确；R1–R3 完成；base row 的上传可见性
已被证明。先实现未发布构建回滚与已发布退休的区分。

**工作**：改造 `GeometryAsset`、`GeometryAssetRegistry`、`VKGeometry` 与
`GlobalSSBOBufferRegistry`：封锁新引用，等待 CPU/录制租约和全部提交凭据；
记录包含 ID、所有 ranges 和直接 GPU 资源的退休载荷；分步清零、发布、归还、
隔离失败项。覆盖引用归零、Clear、直接所有者、异常和 shutdown。只能在全覆盖后
解除 R2 的卸载门禁。

**验收**：两个世界/多个提交使用同一 Geometry；一个提交仍 pending 时禁止清行、
释放 range 和复用 ID；录制未提交时不得提前收集依赖；写入、上传、range/ID
释放各步骤失败与重试幂等；旧 candidate、旧 BDA、重建后代际及引用归零。
关闭时先排空退休记录再销毁 pool；device lost 走独立测试。

**回退**：在覆盖不全或发布失败时 pin/quarantine，拒绝热卸载；不能恢复即时
析构并继续启用可能使用该 Geometry 的生产路径。

**分阶段连接 Geometry API**：

1. 给 Geometry 明确区分 `Unpublished/Active/Closing/Retired` 及 owner generation；
   只在完整上传、base row 发布成功后从 Unpublished 到 Active。
2. 将公开卸载请求改为先 `BeginRetire`、从新 lookup 隐藏 handle、封锁新租约；
   对外 handle 失效不意味着 GPU payload 立即 delete。
3. 将实际 `Geometry`/GPU buffer 和 range 转交 retire record；资产表只保留 retirement
   handle/状态，避免异步 Tick 依赖已经析构的 `GeometryAsset*`。
4. 让退休工作分阶段、可重试。base row 清零发布失败时不释放任何相关 range/ID；
   某一 range 已成功释放后记录进度，重试不重复 release。
5. 最后迁移 `Geometry::~Geometry()`：仅允许析构已退休或从未发布的对象；错误状态
   报告并 fail closed。不要让析构阻塞等待 GPU，也不要让其静默假设已完成。

**安全的首版 pin 模式**：若帧事务暂时不能追踪所有 Meshlet leaf 和其他 geometry
访问，则一个 Geometry 一旦可能进入受保护的生产渲染，就 pin 到 DeviceOwner
关闭；该模式不允许单资产 unload/replace，也必须覆盖 `OnUnloadPayload()` 和
引用归零的入口。仅屏蔽 registry 的 `Clear()` 不满足条件。

### R5：C4 生产选择流

**前置**：R1–R4 安全门禁通过；若仍禁用单资产卸载，必须证明所有入口严格 pin。
沿用现有 `ClusterSelectionSlot`，接入事务而不是扩大其 queue 所有权。

**工作**

- 单世界主视图、默认关闭：取得同帧候选、相机和 L2W 快照，并持有必要租约；
  sparse 候选按真实索引或先压紧，不能假设连续。
- 通过 `FramePassScheduler` 在 dynamic rendering 外录制 gen → NF → closure → cut；
  声明各 buffer 读写、阶段/access 与依赖，包含计数、header、diag、selected、
  params 和几何 BDA 的真实使用；不 submit/reset 外部命令。
- GPU 发布实际 emitted count、overflow/rejected、诊断和 Ready，并由 GPU 消费者
  正确门控；CPU `ApplyFinalize` 仅作完成后的诊断，不当作 GPU 同步。
- 根据实际提交 token 管理选择缓冲复用。空候选、提交失败、present 失败、Invalid、
  resize 和设备终态均有明确路径；禁用时保持原 leaf 行为。

**验收**：真实 swapchain/offscreen 渲染提交、两槽交错、空/稀疏/满载/溢出、
diag 和失败注入；选择集合与 CPU reference 逐 ID 一致；关闭开关前后旧路径图像
与行为回归；validation 和同步 trace 检查 barrier，不能仅以无报错判定。
完成后才更新 C4-B/C 状态；C5 和 selected 绘制仍按各自门禁推进。

**逐 pass 录制顺序**：在同一帧快照与 lease 下记录生成核；barrier 使 emitted rows/
计数对 NF 与后续核可见；NF 完成后 barrier 使 NF 输出对 closure 可见；closure 完成
后 barrier 使其结果/diag 对 cut 可见；cut 完成后 barrier 使 selected/header 对
同提交中的 draw 消费者可见。具体 stage/access/layout 必须按 shader 实际读写审查，
不得从 pass 名字推测。若生成核的结果计数异步产生，不能用 host 未知的实际 count
配置 dispatch 上界之外的网格。

**GPU 结果语义需明确**：Prepare 的 `work_item_capacity` 是上界；GPU gen 产出的
实际 work item 数可小于该值。所有核的 dispatch 和 buffer indexing 必须分别明确
“容量上界”与“有效 count”；consumer 要么以 GPU count gate，要么消费一个已证明
无效的哨兵槽，不能按 capacity 将未初始化行当有效行。overflow、rejected、
invalid diag、未到 Ready 统一使本批无效，不暴露部分 selected。host 只有在 token
Complete 后才可读回并 invalidate 非 coherent memory；正常 GPU draw 不等待 CPU
回读。

**接线迁移顺序**：先加入仅记录 pass、仍被 GPU 结果丢弃的 shadow path；核实
shader ABI、barrier、trace 和取消路径后，再加入有限对拍；通过后加显式运行时
feature gate（默认关闭）；只在目标分支单批影像/对拍通过后允许用户选择开启。
在 separate 的后续评估中再决定是否进入 Early/Late 或 selected draw，禁止本批顺便扩大。

## 6. 统一验收与故障定位手册

每批使用同一验收记录格式：

```text
Batch:
Repository / branch / HEAD:
Worktree baseline and files changed:
Build command + configuration + exit code:
Unit/integration test commands + exit codes:
GPU hardware / driver / runtime configuration:
Probe frame cap / external timeout / PID handling:
Required PASS evidence:
Failure-injection cases:
Known untested paths:
Rollback point:
Next-batch gate: PASS | BLOCKED (reason)
```

- 建议顺序：格式/静态检查 → 最小 CMake target 编译 → 纯 CPU 测试 → 控制故障注入
  → 真实 Vulkan finite probe → 旧 leaf 路径回归。target 名、构建目录及 shader
  编译目标从当前配置发现，不在跨机计划中写死。
- 构建成功不能替代运行测试；状态机测试成功不能替代 GPU 同步测试；probe 成功不能
  替代真实 RT/WorldRenderRunner 生产路径测试。
- 看到 validation 报错时，按第一次相关错误定位，不以帧画面正常、进程退出码为 0
  或 `vkDeviceWaitIdle` 成功掩盖更早的生命周期错误。
- 多批改动造成回归时，使用当前批次 diff 和基线逐批隔离；不通过 `git reset`、
  `clean`、checkout 整文件来“快速回退”。只回退本批明确拥有且未含他人并发改动的
  精确补丁；无法安全隔离则停下交由 owner 处理。

## 7. 测试与停止条件

| 层级 | 必需覆盖 |
|---|---|
| 纯状态与故障注入 | 状态迁移、非法身份、证据引用计数、OOM、并发封锁、每个退休步骤失败和重复调用 |
| 提交与生命周期 | 物理 queue 共用、fence 轮转、RT 重建、present 失败、command 丢弃、token 存活、shutdown 重试 |
| Geometry | 实际 CPU/录制/GPU 多消费者、base row 上传可见、所有 range/ID 的延迟复用与失败隔离 |
| Vulkan 集成 | 有限帧 swapchain/offscreen、未完成的 timeline gate、同步 validation、关闭和旧 leaf 回归 |
| Meshlet 选择 | CPU/GPU 逐 ID 对拍、计数/溢出/diag/Ready、默认关闭、稀疏候选 |

所有示例、Vulkan 探针预先设置有限帧和外部进程超时；超时后检查指定 PID 并及时
终止。进程超时只是测试控制，不是 GPU 完成证明。对比记录实际硬件、配置、命令、
退出码和 PASS/FAIL 输出；故障注入应明确区分模拟结果和真实设备现象。

**任一情况立即停止生产推进**：

- 有 raw queue、RT、资产卸载或 CPU 缓存引用未纳入追踪，也未被硬性禁止；
- submit 成功后仍有可能丢失 token/资源引用，或命令未确认丢弃就解除引用；
- 未证明 base row 对新消费者可见便复用 ID/range；
- 超时或未知错误被当作 GPU 完成/device lost；关闭失败后仍析构依赖对象；
- 未声明跨 queue 同步或误把 CPU 诊断回读当作 GPU finalize；
- 验收只覆盖私有 probe queue，或旧 leaf 路径回归失败。

## 8. 本计划与现有 C4 的关系

- **C4-A**：保留当前 token 与探针证据，R1 补足可持续完成证明和 queue 同步域。
- **C4-B**：保留选择槽契约；R3 建立生产提交交接，R5 实现实际录制和 GPU 发布。
- **C4-C**：R2 修复关闭所有权，R4 实现有完整消费者覆盖的退休协议。
- 现有文档里“生产期间禁止热替换”“仅整表 Clear”的表述是目标/简化假设，不是
  当前已验证门禁；尤其 `OnUnloadPayload()` 仍是实际卸载入口。逐批落地时应同步
  修正文档状态和证据，而不是提前将这些阶段标为完成。

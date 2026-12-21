# ULRE 统一性能剖析与基准测试

## 目标与边界

从现有 CPU/GPU Profiler 演进，不为 DynamicMesh 新建查询池，也不为每个元素扩充主帧固定槽。基建记录事实，渲染层赋予事实业务含义，上层负责报告、实验和判定。采样不改变渲染、资源释放条件或版本模式。

| 层 | 职责 | 依赖边界 |
|---|---|---|
| L0 公共基建 | 采样身份、指标注册、CPU 区间、计数、帧存储、快照 | 不依赖 ECS、Vulkan、JSON 或具体场景 |
| L1 后端采集 | 扩展 `GpuQueryProfiler`，复用 `SubmissionTracker`；接入平台内存数据 | 使用公共身份，不理解元素或 A/B |
| L2 引擎归因 | 帧、系统、视图、Pass、元素及共享资源；沿用真实调用边界 | 组合 L0/L1，不定义收益判据 |
| L3 消费层 | Overlay、DebugBridge/MCP、基准驱动、原始采样与报告 | 读取公开快照，不直接操作查询池 |

## P0：现状与口径审计

| 入口 | 现状 | 实施约束 |
|---|---|---|
| `FrameProfiler.h` / `.cpp` | CPU 墙钟、固定阶段与计数、可读窗口快照；`SumUs()` 排除收集/合批子槽，包含 AppTick 与 SampleReadback | 保持旧接口；顶层归因之和不是独立测得的帧墙钟，Acquire、等待、提交与采样读回不能当成 GPU 时间 |
| `SystemProfiler::Snapshot` | 系统窗口读取后清表 | 独立消费逐帧快照，不从旧窗口做差或抢清表 |
| `VKQueryProfiler.cpp` | 8 帧槽、32 Pass/帧、16 帧历史；真实提交 token、availability、逻辑部分发布与物理退休分离；现有 `frame_id` 来自本地提交计数 | 复用查询后端；禁止据回收超时复用物理槽，禁止将 `total_gpu_ms`（Pass 求和）称为整帧 GPU 墙钟 |
| `VKCommandBufferRender.cpp` / `VKSwapchainRenderTarget.cpp` / `VKQueue.cpp` | 外层渲染 Pass 埋点、Swapchain 封帧、队列绑定真实提交 | 补显式逻辑帧（包括离屏和计算）、命令缓冲录制代次及明确区间句柄 |
| `WorldRenderRunner.cpp` / `FramePassScheduler.cpp` / `GPUCullSystem.cpp` | 世界和帧序号、计算 Pass、ShadowCull/HZB 已有接入 | 在第一个受测阶段前建立上下文；公共外层只记一次，内部按真实阶段归因 |
| `ResourceTelemetryLedger` / `DebugBridgeServer.cpp` | 资源快照；Bridge 分别读取 CPU 窗口和最新可用 GPU 帧 | 支持按原始帧键查询；不拼接两个无关联的“最新”结果 |

### 后端与采样设计

- CPU 根区间独立测墙钟；独占时间只扣同线程直接子区间的覆盖并集。多线程工作量另列，不替代帧墙钟。
- GPU 查询在合法的渲染作用域外预留及复位。内部区间仅写时间戳；不为了统计拆 Pass，也不嵌套同类管线统计查询。按实际队列族校验支持和 `timestampValidBits`，处理回绕及单位转换。仅在可证明边界时报告队列跨度，不把未校准的跨队列区间拼成整帧。
- GPU 记录按命令缓冲录制代次绑定真实 token。取消、重录、提交失败和不能唯一归属的重放单独处理。逻辑封帧不表示 GPU 完成；结果按原帧键异步回填，不逐帧等待 GPU。
- 逐帧不可变快照允许异步修订；读取方各持游标。近期历史供交互诊断，连续采样流供基准，不从小历史环倒推样本。缺失、未执行和真实零分开。容量不足有明确计数和原因。
- 保留 `ULRE_ENABLE_PROFILING`、`channels.perf` 与现有窗口。编译关闭时不取时、不建池；运行关闭时停止新采样，继续安全退休。默认按元素类型、阶段和 Pass 聚合，禁止热路径拼字符串、序列化和每条记录分配；对象级细采仅按需开启。

## P1：公共数据契约

- `SessionID + FrameID` 是身份；世界、世界帧序号、设备代次是归因，不参与身份查找。帧 ID 由同一会话统一分配，不能按世界或队列从 1 重计；0 保留为无效。视图、Pass 实例、元素、线程/队列均是区间或记录的可选维度。
- `SpanID`、父区间和关联 ID 在帧内解释；0 表示没有引用。CPU 录制与 GPU 执行可以一对多，只按关联 ID 对应，不在不同时间域间相减。
- 指标名称是注册契约；指标 ID 只在本次注册表内有效。持续流或文件必须同时携带指标定义，否则不可解释。注册在冷路径完成，重复同定义返回原 ID，同名不同定义失败。冻结后禁止加入新定义，空名与非法类型、单位、聚合组合拒绝。
- 耗时采用纳秒作为交换单位；不宣称原始时钟具有纳秒精度。累积事件/字节用增量，存量用帧末值，高水位取最大值；比率来自原始分子与分母。
- 每帧记录、每采样器在飞帧、历史窗口各自受预算约束。P1 定义记录预算和结果状态，不分配查询槽、不实现帧存储或承诺掉帧阈值。结果分别记录 `Pending`、`Complete`、`Partial`、`Unsupported`、`Dropped`、`Error`、`NotExecuted`；不以数值 0 编码缺失。

公共接口位于 `inc\hgl\core\ProfileContract.h`，仅依赖 HGL Core。`FrameKeySequence` 由采样协调器持有并串行发号；采样文件之间仍用各自运行元数据隔离。`ProfileRegistry` 由单一所有者冷路径注册，冻结并发布后才允许并发只读。`TestProfileContract` 独立于 ECS 与设备验证身份隔离和注册语义；嵌套区间计算、丢样和跨队列回填分别由后续实际实现验证。

P2 策略入口位于 `inc\hgl\core\ProfilePolicy.h`：由显式策略或调试 Perf 通道产生默认值，帧首冻结为值快照。编译关闭时拒绝安装和采样；零记录预算显式关闭，记录数或帧窗口超限拒绝且保留上一版策略。模块、元素、阶段以稳定位掩码选择，帧范围为首尾包含，CPU/GPU/资源可独立开关；关闭采样仍不改变资源回收。

指标字典支持冻结后按 ID 描述、冷路径按名解析和容量查询；ID 与定义只能属于同一注册表，导出流时必须携带同一版本的字典。

旧 `FrameProfiler`/`SystemProfiler` 的写入边界可绑定线程级 `ProfileThreadSink` 观察者（`inc\hgl\core\ProfileSink.h`）：旧窗口继续累加并按原口径读取、清空，观察者收到另一份独立事件，清空旧窗口不会清掉观察者数据。同一旧写入只通知一次；关闭采样时不取时也不通知；回调在旧窗口锁外执行。

P2 纯 CPU 验收覆盖：可控时钟下的嵌套/重叠独占时间、真实零值、过滤/拒绝/预算/迟到分离、未封存与非匹配帧拒绝、计数求和溢出饱和、峰值与确定性末值、部分贡献和错误传播、预算截断、失败后复用，以及旧窗口与观察者互不清表。

P3 能力核对入口为 `inc\hgl\vk\VKQueryCapabilities.h`：`GpuQueryProfiler` 记录物理设备队列族的 `timestampValidBits`、`timestampPeriod`、host reset 与管线统计特性；不支持有效时间戳的队列不写入查询，时间差换算显式处理有限位回绕、零长度和单位溢出。实际启用的特性以 `VKDeviceCreator.cpp` 为准。

P3 查询分区入口为 `VKQueryBudget.h`：Pass 与子范围使用独立帧槽分区，复位范围与时间戳索引经静态容量校验。`BeginScopeRecording` 在合法渲染作用域外一次性复位分区；`BeginGpuScope/EndGpuScope` 返回绑定槽位与录制代次的句柄，拒绝跨命令缓冲、重复结束和过期句柄；内部只写时间戳，不创建嵌套统计查询。提交钩子按命令缓冲绑定真实 `GpuSubmissionToken`；同一缓冲出现不同 token 时保留首个并标记冲突，阻止完成假证明。`CancelUnsubmittedRecording` 仅在没有任何已绑定 token 时回收录制范围；停采后已录制提交仍进入回收队列，未证明完成的槽继续隔离待退休。

P6 主帧入口：`WorldRenderRunner::BeginManagedRenderFrame` 在首个被测阶段 `ScenePrePass` 之前为最外层托管帧分配独立逻辑键，贯穿预通道、主帧与提交；任何提前返回由局部守卫 Abort，正常结束时由 `EndManagedRenderFrame` 的最外层守卫 Seal，嵌套 `RenderTo`/CSM 帧不重复发号或提前封存。独立离屏/计算驱动复用同一 `ProfileFrameCoordinator` 协议。

P6 统一分派归因由 `RenderProfileRuntime` 提供：最外层逻辑帧创建线程绑定的有界 CPU 写入器，系统更新/渲染、Pass 执行及各元素提供者共用同一栈与关联号。`RunSystemUpdate`、`RunRenderSystemsInRange` 与 `FramePassScheduler::ExecutePass` 记录真实调用边界，保留系统指针/视图/Pass 实例/元素类型和实例字段；未启用采样时不取时、不写跨度。

P6 元素接入首批：`SkeletalAnimationSystem` 在实际 Update 调用边界记录 `Element.Update` 跨度及 `Work.Instances`、`Work.Bones` 工作量计数；暂停/空组件仍真实执行但计数为零，未启用采样时无写入。

`JoltPhysicsSystem` 在实际 Update 边界记录 `Element.Update`，对 Jolt 模拟步骤单独记录 `Element.Execute` 嵌套跨度，并输出同步刚体数与执行子步数工作量计数。

GUI/Text 管线在 `RunCollect`、`RunBuild`、`RenderLayer` 的真实阶段边界分别记录收集、布局构建与绘制录制跨度，绘制阶段输出字体批次数与字符数工作量；空文本/跳过的批次不虚增计数。

P5 逻辑帧入口为 `ProfileFrameCoordinator`（显式 Begin/Seal/Abort、单会话串行发号、世界/设备仅作归因）。`ProfileFrameStore` 分离 pending 与 history 预算、逐源保存状态与不可变值快照；最新修订拒绝重复和过期回填，缺失/未执行不以零值编码。读取方持有的是独立快照副本，历史淘汰不会使已有副本失效。

P4 资源来源清单见[资源性能观测来源清单](profiling-resource-map.md)：已确认 `ResourceTelemetryLedger`、`ResourceUseIndex` 与用途集合的可读口径；BufferManager、池和平台内存的公共只读统计仍标为待补，禁止用估算值或零值替代。

## 扩展与交付

| 接入对象 | CPU 归因 | GPU 与业务计数 |
|---|---|---|
| DynamicMesh | 构建、覆盖声明、用途登记、事务检查、退休泵动 | Draw、版本数、用途槽、事务/索引操作、回池命中；共享缓冲单列 |
| Cull/HZB | 输入、派发录制、结果消费 | Cull/HZB/ShadowCull、候选、可见数、派发 |
| Buffer/Texture 上传 | 分配、暂存、录制、等待 | Copy/Blit/Mip、上传字节、暂存峰值 |
| Instance、静态网格、Billboard、Particle、GUI | 收集、更新、组批、录制 | 按真实绘制或计算范围；对象、实例、绘制、批次 |
| 阴影与多视图 | 视图准备、级联收集 | 每个 Pass 实例；投射者、级联、分辨率 |
| ResourceUseIndex / 资源池 | 登记、查询、闭入、Forget、退休 | 无执行命令不报 GPU；驻留、峰值、复用、错误 |

P0 审计 → P1 公共契约；P1 之后分别推进 P2 CPU、P3 GPU、P4 资源适配与 P5 帧存储。四者汇合后做 P6 跨元素接入；P7 基准驱动依赖 P5，P8 Overlay/Bridge 依赖 P6。P9 联合验收先覆盖绘制、计算、上传三条真实路径，再跑 F7。普通诊断展示不是 F7 的前置条件。

F7 保持[已冻结的试点方法](resource-handle-r6-version-groups.md#8-试点性能对照方法f7-method冻结)：同 Release/设备、ABBA、四负载、每轮 30 帧预热、30 轮 × 300 帧。先锁定主指标及起止点；轮次作为置信区间统计单位，报告原始样本、分位、95% 区间、工作量和丢样原因。必需 GPU 样本缺失即阻塞，不用 CPU 微基准替代。F8 的收益条件仍为中位数与 P95 改善至少 2%、P99 回退不超过 1%、均值 95% 置信区间不重叠。共享缓冲关闭及终态证明权限仍须独立复核；性能结果不会自动开启生产 Composite。

## F8 交付决策

2026-12-21 用户批准双通道协议 `f7-approved-v2` 后已重新完成四负载 15-block ABBA 主性能采集（1920x1080，每负载 18,000 条 v2 原始样本；Profile Off、遥测关闭、validation 关闭、采样帧无人工 GPU wait、仅计自然槽回压），四负载中位/P95 改善均低于 2%（stable 0.982/0.564%、rebuild 0.122/-0.391%、reuse 0.758/0.238%、flight 0.548/0.546%）、P99 回退均在 1% 内但均值 95% CI 全部重叠，结论全部 **Fail**。同分辨率 15-block 等价/验证通道四负载全部 match=true（60 段/负载，颜色深度与工作量逐块一致，validation 0 错误，故障注入可使段失效）。生产仍默认 PerItem，不开放 Composite；详见 `doc/profiling-f7-measure.md`。v1 历史样本仅保留为诊断，不混算。

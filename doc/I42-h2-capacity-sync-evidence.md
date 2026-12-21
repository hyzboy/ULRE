# I42-H2 容量、同步与诊断证据

本文件记录 I42-H2 在本机 Windows x64 Release / AMD Radeon RX 6700 XT（Vulkan 1.4）上的实测与未覆盖项；未测量项单列，不视为通过证据。

## 容量边界（TestCullOutputStreamContract，退出码 0）

`PlanModelBatchOutput` 与 `GPUCullSystem` 契约测试覆盖并实测：

| 场景 | 结果 |
|---|---|
| 0 实例 | `CapacityExceeded`，不修改 usage |
| 1 实例 | `Ok`，1 行 |
| 典型森林 1024 实例 × 4 part | `Ok`，4096 行 |
| 65535 实例 × 1 part | `Ok`，`segment_count=1`，`rows_per_segment=65535` |
| 65536 实例 × 1 part | `Ok`，`segment_count=2`，`rows_per_segment=65535` |
| 65537 实例 × 1 part | `CapacityExceeded`（超过 `kModelExpansionBatchMatrixCapacity=65536`），usage 不变 |
| 多部件 1024×40 | `Ok`，40960 行 |
| 多部件 1024×41 | `CapacityExceeded`（超过默认 `ULRE_MAX_VISIBLE_ENTITIES=40960`），usage 不变 |
| 多批累计 40960 + 40960 | 第二批 `CapacityExceeded`，已用行数不回退 |
| 多批累计 40960 + 9040 | 合计 50000 行，`Ok` |
| 单批 65536 = 设备单命令边界 + 1 | 拆为 2 个间接段，不截断 |

相关固定布局：`kModelExpansionBatchMatrixCapacity=65536`、`kModelBatchGpuDecisionCapacity=ULRE_MAX_VISIBLE_ENTITIES`、`kModelBatchGpuProxyRowCapacity=ULRE_MAX_VISIBLE_ENTITIES`、`kModelBatchGpuMaxSegments=4096`、`kModelBatchGpuMaxClassifyBatches=1024`。

## 真实 GPU 默认容量边界（TestImpostorGpuBatchGPU，退出码 0）

保留默认 `ULRE_MAX_VISIBLE_ENTITIES=40960`（行、decision 与 proxy 默认上限相同）；`65535/65536/65537`、多批累计与多部件边界仍仅由上表自定义 envelope 的规划器契约测试覆盖，不将其表述为默认 GPU 支持。

使用同一真实 GPU 外部矩阵 batch fixture，在 `CB_FRAMES=4`、外部 180 秒超时下运行 `TestImpostorGpuBatchGPU`，日志 `I42-H2-GpuCapacity-2.out.log`：

| GPU 实例数 | 状态 | usage rows / decision / proxy / segments | reservation | GPU 画面 | 说明 |
|---|---|---|---|---|---|
| 0 | `Empty` | 0 / 0 / 0 / 0 | 无 | `lit=0 depth=0` | 不绘制、不预留 |
| 1 | `BorrowedExternal` | 1 / 1 / 1 / 1 | `Ok`，1 行 | `lit=900 depth=900` | 支持 |
| 1024（典型森林批次规模） | `BorrowedExternal` | 1024 / 1024 / 1024 / 1 | `Ok`，1024 行 | `lit=900 depth=900` | 支持 |
| 40960（默认上限） | `BorrowedExternal` | 40960 / 40960 / 40960 / 1 | `Ok`，40960 行 | `lit=900 depth=900` | 真实支持，未截断 |
| 40961（默认上限 + 1） | `CapacityExceeded` | 0 / 0 / 0 / 0 | 无 | `lit=0 depth=0` | `models=0`、`fallback=40961`，无部分预留 |

- 在 40960 实跑中发现并修复了 `RenderBatchPipeline` 的容量守卫偏差：原公式 `桶数 + Σcapacity` 会在单桶 40960 行时多算一行并误拒，同时对非 4 行对齐容量可能低估实际游标；现按 `WriteBucketLayout` 的 4 行对齐累计实际需要行数。40960 恰好填满一个 pass 扇区，40961 整批被拒绝且不写入部分输出。
- 40961 的拒绝同时覆盖 `ReserveModelBatchOutput` 的 `CapacityExceeded` 路径与 `RenderBatchPipeline` 的 fail-fast 路径；测试断言 `GetModelBatchOutputUsage` 无新增、无 reservation、扩展无效、画面为空且回退计数记录为 40961。

## GPU 批次运行实测（TestImpostorGpuBatchGPU，退出码 0）

- 展开竞技场实测地址 `pass0=0x317380000 pass1=0x317df0090`，每槽位 `stride=10944656` 字节（约 10.44 MiB/pass；来源测试日志）。
- G3 冷启动需求包：`req=4/4 ticket=1 domain=4 topo=1 bind=3 seq=2 words0=0x183`；反馈环 `polled=1 slot=0 count=1 seq=1 req=4`。
- C6b 忙环：跳过反馈复制的 1 帧仍保持 `demand=1`，4 个环槽全部可轮转回收。
- R7 按需冷启动：`first_model=1 shared=1 job=1 ready=1 impostor=1 upload=3 input_ok=1 input_status=0 spec_valid=1 job_info=1 ready_views=4/25 req=0 adv=0`。
- R11 双上下文共享：`shared_g=8/8/0 shared_used=0/16/16`（单位 packet），单上下文宿主帧预算 16 packet × 320 B = 5120 B；跨世界同源共享 source/job，ticket 隔离；同宿主 token 只 pump 一次。
- 需求反馈帧上限：`kImpostorDemandFrameBytes=5120`；15-block 旧测试与 R6 账本实测 `g1=8 g2=8 used=16 bytes=5120`，重复 unregister 不回退已授予额度。

## 模型/代理/回退数量与深度（TestImpostorPbrForwardGPU，退出码 0）

- 严格 PBR 混合低权重：`footprint=1444 model=1144(0.792) imp=300(0.208) holes=0 overlap=0`。
- 严格 PBR 混合高权重：`footprint=400 model=117(0.292) imp=283(0.707) holes=0 overlap=0`。
- 混合批次：`model=6084 impostor=506`；旋转批次：`model=1 impostor=1`。
- 批次阴影深度：`mixed=904 models=968 impostors=840 f1_adv=12->13`（阴影先行+颜色复用每帧仅推进一次观察历史）。

## GPU 时间戳与提交探针（TestImpostorGpuBatchGPU，退出码 0）

- 根因修复：`GpuQueryProfiler::SetEnabled()` 只开关 GPU 时间戳查询；原探针没有安装启用的 `ProfilePolicy`，默认 Off 使 `WorldRenderRunner` 不建立/封存 GPU 逻辑帧，因而 `history_count=0`、`pending_logical_frame=0`。探针现在在进入时保存并安装统一的 `ProfileLevel::Benchmark` 策略（CPU spans=256、GPU spans=64、values=256、pending=4、history=8），退出时恢复原策略与 profiler 开关。
- 普通非探针测试帧与 `ProfilePolicy::Off` 一起保持 `GpuQueryProfiler` 关闭，防止未封存帧污染查询槽；容量探针也临时关闭查询并在结束后恢复。
- 4 帧无纹理回读窗口实测（日志 `I42-H2-DiagAB-3.out.log`）：
  - 查询关闭：`gpu_queries=0 profile_policy=1 submit_delta=4 snapshot=empty pass_count=0 history_count=4`。
  - 查询开启：`gpu_queries=1 profile_policy=1 submit_delta=4 snapshot=available pass_count=3 total_gpu_ms=0.043 partial=0 dropped_passes=0 history_count=8`；逐 pass：`ShadowCull=0.008ms`、`MainCull=0.027ms`、`ForwardPass=0.008ms`。
- `submit_delta` 是窗口前后成功提交计数差值，仅作提交通量证据；GPU 时间只取自 `GpuQueryProfiler` 的真实 timestamp 结果，不以提交计数或 CPU 墙钟时间冒充 GPU 时间。

## 诊断开关交错 A/B（TestImpostorGpuBatchGPU，退出码 0）

- 相同构建、场景、帧数、统一 `Benchmark` policy 下，运行 2 轮 ABBA（off/on/on/off 重复两次），每段 2 帧暖机后测量 4 帧（每臂共 16 个测量帧）；暖机排空、查询 Collect 与窗口后排空均在测量窗口之外，测量窗口内不插入 `WaitIdle`/readback（日志 `I42-H2-DiagAB-3.out.log`）。
- `diagnostics_off`（`gpu_queries=0`）：`cpu_ms_avg=2.590`、`cpu_ms_min=2.421`、`cpu_ms_max=2.943`、`submit_delta=16`、`gpu_pass_frames=0`（无 GPU pass 样本）。
- `diagnostics_on`（`gpu_queries=1`）：`cpu_ms_avg=2.695`、`cpu_ms_min=2.557`、`cpu_ms_max=3.042`、`submit_delta=16`、`gpu_metric_frames=16`、`gpu_pass_frames=16`、`gpu_ms_avg=0.0926`。
- 该结果是受控诊断/查询开关 overhead 观测，不是生产墙钟性能回归门禁；一次独立复跑 `I42-H2-NormalAudit.out.log` 的 off/on CPU 均值为 2.985/2.993ms、GPU 均值为 0.0603ms，数量级一致但存在运行间噪声。

## 正常路径回读与同步审计（TestImpostorGpuBatchGPU，退出码 0）

详见 `doc/I42-h2-normal-path-audit.md`；静态与运行时分开记录：

- 静态调用路径：`ReadbackModelBatchDecision/Observation/Row/CustomColor/IndirectCommand/Counter/DemandPacket` 仅声明/实现于 `GPUCullSystem`，非测试/诊断调用点不存在；正常路径只经 `PollModelBatchDemandRequests` 读取 host-visible 反馈环（4 槽×16 包，单帧 5120 B 上限），并在循环内校验协议头。
- GPU 权威外部批次（`device_source`/`device_matrices`）走 `ReserveModelBatchOutput`/`BindModelBatchGpuOutput`/`SetModelBatchClassifyParams` 后直接继续，不进入 CPU `EvaluateObserverLod` 的 `model_matrices` 构造或 `SetModelBatchMatrices`；CPU 权威批次保留其既有 CPU 矩阵暂存语义。
- 正常 `WorldRenderRunner::RenderTo`/GPU 批次/Impostor 提交链没有新增全设备 `WaitIdle` 或 fence 阻塞点；`CollectCullDiagnostics` 的完整计数回读受 `ULRE_DEBUG_ON(DebugBridge)` 与两阶段 HZB 运行时条件约束。
- 运行时窗口（`profile_policy=0`、`gpu_queries=0`，2 帧暖机 + 4 帧测量，日志 `I42-H2-NormalAudit.out.log`）：`submit_delta=4 vram_readback_sum=16 vram_readback_max=4 readback_retire=0 demand_selected=0 full_row_readback_api_called=0`。`vram_readback_sum=16` 为既有 `TemplateFactCache` 每帧 1 模板行 + 3 部件行元数据读取，并非逐实例矩阵/decision/proxy row/command/counter 全量回读；`readback_retire=0` 表示无新增纹理读回退休。未增加全局 `WaitIdle` 调用计数器，因此“无新增常态全设备等待”由静态调用链与代码路径核对支持，而非该运行时计数单独证明。

## 诊断与同步边界

- 需求回传失败（无效头/版本/位图/队列）在 GPUCull 端被拒绝而不写入需求；失败初始化、捕获失败和完成转换均消耗有界工作预算。
- 同步回退显式可查：`ImpostorJobInfo::sync_conversion_fallbacks` 与 `ImpostorJobManager::GetSyncConversionFallbackCount()` 记录每次 GPU 转换/纹理队列同步发布；G6/G7 测试验证完成后计数递增、空闲重复帧不增长。
- 固定/已测容量字节：展开竞技场单 pass 分配 stride 为 `10944656` 字节（约 10.44 MiB/pass）；需求反馈环单帧上限为 `5120` 字节（16 packet×320 B）。

## 未覆盖/未量化项（不得视为通过）

- `65535/65536/65537`、单命令多间接段、多批累计和多部件超限只有自定义 envelope 的规划器契约证据；按已确认策略默认 GPU 上限保持 40960，不做默认容量下的 `65535/65536` 真实 GPU 渲染压测，也不声称这些数值可由默认 GPU 路径渲染。
- 未采集驱动/进程级峰值显存遥测；本文件只报告固定 arena stride、反馈字节上限与真实 40960 GPU 运行状态。
- 诊断 A/B 只切换 `GpuQueryProfiler` 查询开关且两侧保持相同 `Benchmark` policy，不等同于关闭所有调试桥/诊断采集；独立复跑存在 CPU 墙钟噪声。
- 正常路径审计未为 `VkDevice::WaitIdle` 增加全局计数器；该结论包含静态调用路径证据，不能替代对所有第三方/诊断路径的穷尽动态验证。

## H2 结论

`impostor-i42-h2-gpu-profile`、`impostor-i42-h2-capacity-gpu`、`impostor-i42-h2-diagnostics-ab`、`impostor-i42-h2-normal-path-audit` 已完成并有 Release 实跑证据（`TestImpostorGpuBatchGPU`、`TestCullOutputStreamContract`、`TestImpostorPbrForwardGPU` 退出码均为 0）；`impostor-i42-h2-evidence-close` 完成本证据归档。H2 可按上述边界解除 blocked，未覆盖项保持单列，不以契约证据或 CPU 时间冒充未测 GPU 结果。

# 资源同步管理与 DebugBridge 诊断改造计划

本文面向另一会话的实施者。目标是在保留现有行为的前提下，逐步把主渲染路径的资源同步从分散的硬编码迁移到可声明、可推导、可追踪的机制，并通过 DebugBridge 和 `ulre-render` 暴露证据。本文是实施计划，不表示功能已经实现。

## 1. 决策、范围和边界

- **决策**：在现有 `FramePassScheduler` 上增量建设，不引入 AMD RPS，不另建第二个与之竞争的主帧调度器。先覆盖主帧单队列、同步2（Synchronization2）路径，再按实际需求扩展。
- **首批范围**：主帧 color/depth、HZB buffer、cull/indirect buffer；人工屏障保留并纳入观测；提供有限、可分页的同步快照和审计。阴影、Debug View、上传、readback、离屏路径先登记边界，再单独迁移。
- **不在本计划首批实现**：多队列调度及 queue-family ownership 转移、transient aliasing、自动内存分配、自动 pass 重排、shader 反射推断所有访问。不能因这些功能未实现而声称全引擎已自动同步。
- **基本原则**：只在声明完整、状态来源明确、录制顺序和提交依赖已证明的区域启用自动屏障；其他区域保留原同步。不存在安全依据时显式拒绝接管或报告 UNKNOWN，不静默猜测、删除屏障或改变运行结果。
- **术语**：Pass 是当前调度器里的一个有序录制单元；Pass 内多次 dispatch 之间的依赖是 *intra-pass*，不是 pass 间屏障能够自动替代的。旧 `RenderGraph` 主要是执行相位列表，不是完整的资源依赖图。

### 1.1 对此前结论的更正

1. RPS 确实提供资源屏障、调度及可选瞬态内存管理，并有可视化工具；但此前“总能生成最精确且无冗余的 `vkCmdPipelineBarrier2`”“容易导出全部决策”“只需剥离纯 C 核心”都没有经过版本和接口验证，不应作为事实。参见 [AMD RPS](https://gpuopen.com/rps/) 和 [RPS SDK](https://github.com/GPUOpen-LibrariesAndSDKs/RenderPipelineShaders)。本计划选择自研是架构取舍，不意味着它必然更便宜，尤其不能预估为“几百行”。
2. 已观察到 HZB 统计查询 `VK_NOT_READY` 与 Forward 后仍有计算工作；**不能仅凭现象证明 present 布局转换导致 AMD 驱动查询无法退休**。命令缓冲中 present 转换后继续录制不相关计算本身不是已证实的错误。未提交的延后转换是待验证实验，不作为修复前提或本计划成功证明。
3. D7 target 消失和 shader varying 问题与本计划相关但独立：保留错误与对照证据，分别验证；屏障观测不能代替修复 Debug View 状态机或材质能力。

## 2. 已核对的现状和风险

基线：当前工作树的 HEAD 为 `203fbad86`；工作树已有未提交调试改动。实施前重新核对 HEAD、子模块、工作树和其他会话成果，不重置、不覆盖这些变动。以下是定位起点，不以行号作为稳定 API。

| 位置 | 当前事实 | 迁移要点 |
|---|---|---|
| `inc\hgl\ecs\support\render\FramePassScheduler.h`、`src\ecs\support\render\FramePassScheduler.cpp` | 已有 `TrackTexture`、`TrackBufferGroup`、`UseTexture`、`UseBufferGroup`、`BuildTextureBarrier`、`BuildBufferBarrier` 与同步2提交；`ResetFrame` 不清跟踪资源 | 扩展已有机制，而非重新发明；先定义状态生命周期和准确覆盖 |
| 同上 | 图片状态按 `Texture2D*` 跟踪，范围固定全部 mip、单 layer；buffer 状态按原始 `VkBuffer` 跟踪、使用整个 buffer；初始图片 stage/access 从 layout 反推；每次使用覆盖前一状态 | layout 本身不足以还原上次访问；资源复用、mip/layer、buffer 子区间和多个读者均需建模。不能把当前单状态实现当完整 hazard tracker |
| `src\ecs\support\render\WorldRenderRunner.cpp` | `SetupScheduledTarget` 声明附件；`MainCull`、`MainEarlyCull`、`MainLateCull` 当前 setup 为 null；Single 和 TwoPhase 均有明确调用顺序 | 先补资源契约与可观测覆盖，不得假定 cull 全部依赖已纳管 |
| `src\ecs\support\cull\GPUCullSystem.cpp` | HZB scheduled setup 声明 depth 读、HZB buffer 写；`RecordHZBReduction` 仍在内部录制 buffer 前置、逐 mip dispatch 间和后置 barrier；cull 内另有多处 memory/buffer barrier | 逐 mip 是 SSBO 中的区域，不是 image mip；逐 dispatch 依赖必须保留，直到有等价显式子步骤 |
| `src\Vulkan\VKCommandBufferRender.cpp` | `BeginRendering` 与 `EndRenderingPresent` 存在硬编码附件转换；`resources_prepared` 控制前者；Swapchain 和 offscreen 分支语义不同 | 确立单一同步所有者；处理 depth/stencil 格式、load/store、present、捕获和原路径兼容 |
| `src\Vulkan\VKCommandBuffer.cpp` | `PipelineBarrier2` 和三个便利包装器分别直接调用设备函数；`src\Vulkan\VKBufferReadback.cpp` 等还可直接调用 Vulkan | 若只拦截 `PipelineBarrier2` 会遗漏包装器和原生调用；覆盖范围必须明确统计，未知不算已观测 |
| `src\Vulkan\VKSwapchainRenderTarget.cpp` | acquire、slot fence、image owner、submit/present 与 readback 窗口有既有约定 | 图片布局转换不能替代 semaphore/fence；需按具体 image 和 swapchain generation 跟踪 |
| `src\Vulkan\FrameDebugger.cpp`、`src\Vulkan\DebugBridgeServer.cpp` | 已有按 world/frame 的有限历史快照及互斥保护；Bridge 解析 JSON-RPC 并在服务线程响应 | 复用已有快照发布习惯，避免服务线程持有 GPU/渲染对象指针 |
| `tools\ulre-mcp-server\mcp_server.py` | MCP 包装 Windows named pipe；请求上限 4095 bytes、响应上限 1 MiB、调用超时 3 秒 | 快照必须有界、可分页、可识别过期；不可返回无限日志或阻塞 GPU |
| `src\ecs\tests\TestFramePassScheduler.cpp` | 已测试单次 RAW/WAR/WAW、布局转换和两阶段链的 barrier 字段 | 新增多读者、状态寿命、范围和提交失败等序列测试；不能只测单个函数 |

特别注意：`RenderGraph.h` 和旧文档中存在历史实现或过时描述；新的 C++ 代码遵守 HGL 库约束，不把现存 STL 用法当作新增代码的范例。

## 3. 目标架构与责任

```text
资源创建/导入 + generation + 已知初态
          ↓
有序 Pass / 子步骤的 ResourceUse 声明
          ↓
Sync planner: 范围交集 → 依赖前沿 → 同步2计划
          ↓
录制阶段: 自动 barrier 或明确标注的人工 barrier
          ↓
提交成功后发布状态；诊断模式发布不可变、有界快照
          ↓
DebugBridge JSON-RPC → ulre-render MCP 检索/审计
```

职责分离：

1. **资源注册表**：定义身份、寿命、导入/销毁/重建及范围边界；不持有已销毁资源对象。
2. **声明/规划器**：计算依赖，不直接执行 GPU 命令；按确定顺序输出 barrier、依赖原因和覆盖状态。
3. **执行器**：在合法录制点提交 `VkDependencyInfo`，维护录制事务；不从未提交状态推断 GPU 已执行。
4. **诊断存储**：复制结构化 CPU 证据，按提交状态发布；读取不触碰活跃 Vulkan 对象。
5. **Bridge/MCP**：传输和分析证据，不声称观察到了未登记的 shader 访问，也不把 barrier 数量当成 GPU 停顿时间。

### 3.1 身份、范围和有效性契约

- 每个注册资源分配进程内单调 `resource_id` 和 `generation`，区分 device、资源种类与对象重建；回收后不复用同一 `(id,generation)`。Vulkan handle 可重用，不能把它当唯一身份；不向 MCP 暴露裸指针或假定地址稳定。调试名仅用于展示，不用于匹配。
- image 范围用 aspect/mip/layer，buffer 使用 `[offset, offset+size)`；校验溢出、越界、空范围、format/aspect 与 feature 约束。使用 WHOLE_SIZE/REMAINING 常量时在登记时归一化。depth+stencil 分离受设备 feature 约束。
- 同一物理内存的不同资源 alias 暂不自动识别：注册为 `alias_unknown` 或显式 external/manual，保留外部同步。不能将其视为相互独立而给出 PASS。
- 资源声明使用真实 stage、access、layout 和读/写意图，且检查 Vulkan 同步2 stage/access 兼容；不应从 layout 单独猜出完整历史。首次导入需显式 `known` 初始状态及来源，或声明 `unknown/external`。`UNDEFINED` 仅用于允许丢弃内容的转换，不能代表未知但要保留的内容。
- pass 中对同一范围可合并兼容读写意图；冲突 layout 或未声明的内部顺序应失败并标记 unsupported；不自动将一个 pass 的所有读写当作有序子步骤。
- 面向 `DeviceQueue`/提交先从既有**单 graphics queue、受控有序提交**开始；资源跨 command buffer/submit 必须有实际 queue order 及相应屏障、semaphore/host 依赖依据。Host 写、readback、外部上传和跨队列未证明者是外部边界，不能使用空初态当作完成同步。

### 3.2 状态与依赖规则

- 根据**重叠范围**构造 RAW、WAR、WAW 与 layout 转换；不重叠且无共享全局依赖时不相互阻塞。RAR 不因相同布局而无条件产生 barrier，但必须保留所有尚需约束的 reader stages：例如 compute read → fragment read → transfer write，最终写必须等待两个读者。不能用“最后一次读”覆盖前一次读。
- 对先前 writer 的可见性按消费者 stage/access 及同步边记录；例如 compute write → fragment read → compute read，不能因第一个读取发过一次屏障便假定所有后续消费者均已可见。先使用可证明的保守实现；性能优化和合并需要独立证明。
- RAW/WAW 需正确的 execution + memory availability/visibility；纯 WAR 一般需要 execution dependency，layout transition 另按 Vulkan 规则处理。按真实 use 派生 mask，不承诺全局最小化；`ALL_COMMANDS` 可用于有依据的保守边界，记录为 conservative 而非错误。
- `VkMemoryBarrier2` 全局屏障不能无条件等价替换为某个 buffer barrier；device address、间接访问、别名和未枚举资源先查清。不能简单扫描并删掉所有旧屏障。
- planner 在录制前生成临时计划；状态变更分为 `recorded`、`submitted`、`completed`，只有明确的 queue 提交成功才将记录状态作为该队列后续提交的有序前提。录制失败、命令缓冲 reset/丢弃、提交失败须丢弃或标记 unknown，不将记录状态伪装成已提交；GPU 完成与提交成功是不同事实。多个 in-flight frame、资源删除及设备丢失需保持历史有效且不读取悬空指针。
- 对动态渲染附件转换在 `vkCmdBeginRendering` 之前或 `vkCmdEndRendering` 之后进行；不要把通常不允许的 barrier 插进活动 rendering scope。实际合法性以设备特性和 Vulkan 规范为准。

### 3.3 Swapchain 和外部边界

- 跟踪实际 acquired image index 和 swapchain generation，不以 frame slot 替代 image identity；首用保留/丢弃内容须匹配 load 操作及实际 oldLayout。resize/out-of-date/recreate 后旧 generation 失效。
- 结合现有 `SemaphoreSubmit::SwapchainAcquireStage`、acquire wait、render-finished signal、present wait 与实际 first/last use 验证顺序；barrier 只管理 image 依赖与 layout，不能替代这些 WSI 依赖。
- 主帧最后一次真实 image 使用后到 present 前完成转换；但不要求所有无关计算必须在转换前结束。readback hook 如果在提交后、present 前另行使用图像，必须完整纳入其窗口及同步契约，不能仅按最后一个 graphics pass 猜测。
- 非受控外部操作必须显式 `import`/`export`：记录资源、范围、实际结束状态、queue 与同步凭据；缺失时禁止自动接管或返回 unknown。记录与提交失败、acquire 失败、present 失败、设备丢失都不能冒充成功。

## 4. 诊断和协议设计

### 4.1 事件记录

诊断默认关闭；仅在现有 `debugbridge` 通道启用且明确启用同步采样时采集。新增统一记录点覆盖自动屏障和经适配的手工屏障；原生 Vulkan 绕过路径需盘点并单独标注未覆盖，不能伪称完整拦截。不要为遥测增加 `WaitIdle`、fence wait 或读回。

每帧记录以下逻辑对象（允许实现时调整内部布局，外部字段语义保持稳定）：

- `frame`: `schema_version=1`、`capture_id`、`world_id`、`frame_serial`、`device_generation`、`queue_id`、`command_buffer_id`、`submission_id`、`record_status`（recording/recorded/aborted）、`submit_status`（not_submitted/submitted/failed/unknown）、`gpu_completion`（unknown/complete）、`coverage`、`dropped_event_count`。
- `use`: `event_id`、`pass_id`、`pass_name`、`order`、`resource_id`、`generation`、`resource_kind`、`range`、`stage_mask`、`access_mask`、`layout`（buffer 为 null）、`read_write`、`declaration_source`（declared/external/unknown）。
- `barrier`: `event_id`、`order`、`pass_id`、`resource_id`/`generation`（global memory barrier 为 null）、`range`、`src`/`dst` stage/access、image old/new layout、queue family、`origin`（automatic/manual/external）、`dependency_reasons`（RAW/WAR/WAW/layout/external）、关联 producer/consumer use ID、`recorded`。人工屏障如无因果数据必须标 `reason_unknown`，禁止虚构依赖。
- `boundary`: acquire/submit/present/import/export/command reset 等已实际观测事件，标识成功、失败或 unknown；不以 CPU timestamp 代替 GPU 时间。
- stage/access mask 用十六进制字符串序列化，保留完整 64 位，不能依赖 JSON number 的 JavaScript 精度；保留可读名称数组用于展示。ID 如可能超过安全整数也用十进制字符串；字段类型在 schema 中固定。

每个 capture 固定容量，建议初始上限 4096 事件、8 帧历史；达到上限后不覆盖本帧前面的记录，累计 drop 并标记 `coverage=partial`。配置必须有硬上限；关闭时热路径不分配、不持锁。history 满后整体淘汰最旧快照，避免分页读取混入下一帧；复制快照时在短锁中取得有界副本，锁外序列化。

### 4.2 DebugBridge JSON-RPC

新增 `get_sync_trace`，只读，形状如下；沿用现有 JSON-RPC envelope 和非法参数处理。仅传 `world_id`/`frame_serial` 两者或都省略（都省略选择最新）；分页时必须同时传首次响应的 `capture_id` 和 `cursor`，拒绝与其他选择器组合的歧义。建议 `limit` 默认 128、上限 256，字节数上限 256 KiB；按实际编码字节数提前截断一页，若单条无法容纳返回明确错误，确保小于 MCP 的 1 MiB 上限。

```json
{"jsonrpc":"2.0","id":1,"method":"get_sync_trace",
 "params":{"world_id":1,"frame_serial":100,"limit":128}}
```

```json
{"jsonrpc":"2.0","id":1,"result":{"valid":true,"schema_version":3,
 "capture_id":"42","world_id":"1","frame_serial":100,
 "record_status":"recorded","submit_status":"submitted",
 "gpu_completion":"unknown","coverage":"partial","dropped_event_count":0,
 "events":[],"next_cursor":null}}
```

实施现状（与上文提案的差异）：引擎实际发布 `schema_version=3`（`kSyncTraceSchemaVersion`，VKSyncTrace.h）。
版本演进：v2 增加 use 事件与四态 `submit_status`（提交/失败/not_submitted/unknown）；
v3 让 barrier 事件携带登记的稳定资源身份（`resource_id`/`generation`），使 MCP 审计能把 use 声明与
实际 barrier 如实关联，旧 schema 无此关联。MCP 端 `SYNC_TRACE_SUPPORTED_SCHEMAS=(1,2,3)` 对三者均可
解码，跨版本混页立即 `unsupported_schema`。
`capture_id`/`world_id` 等超过安全整数的 ID 一律十进制字符串（见 R6 修复：Python 侧禁止零填充/数字形态回写）。

- `next_cursor` 是对不可变 capture 的不透明游标；不接受负数、浮点、超范围、非法 UTF-8/嵌入 NUL 等无效输入。后续页使用 `capture_id` + `cursor`；被淘汰返回 `capture_expired`，不能静默切换最新帧。
- 未启用、无快照、部分捕获、录制中止、未提交、提交失败及查询不匹配均提供稳定 `valid/status/reason`，不使用空数组冒充完整捕获。用已有协议约定区分参数错误和合法但 unavailable 的查询。
- `coverage` 至少分别报告资源声明、自动 barrier、手工 wrapper、原生调用、queue/WSI 边界；不支持的区域列出原因。不要将 bounded capture 的“零丢失”误写成“全引擎覆盖”。
- `world_id` 的现有 Bridge 校验不统一：`DebugBridgeServer.cpp` 接受 uint64，frame 序列限制为 uint32；新协议必须在 C++、Python 与工具 schema 中对齐，避免截断或精度损失。

### 4.3 MCP 工具

在 `tools\ulre-mcp-server\mcp_server.py` 的 `TOOLS` 和 `tools/call` 中添加：

1. `inspect_sync_trace`：对应上述 selector、cursor、limit，逐页透传并保留 capture/coverage/status；不在工具内部无界聚合。
2. `audit_sync_trace`：对指定 capture 的有界完整页集执行离线审计；设置最多 4096 事件及分页轮数上限，超限或 capture 过期立即 `UNKNOWN`。只检查已声明且受支持范围内的依赖、layout 连续性、同一 generation、已观测的 acquire/present 顺序和状态事务；每个 finding 包含 rule、status、event IDs 和依据。
3. 规则使用 PASS/FAIL/UNKNOWN：仅当相关覆盖完整且证据足够才 PASS；存在明确冲突才 FAIL；缺失声明、手工屏障原因未知、raw Vulkan 未覆盖、丢事件、外部同步未观察、旧版 Bridge 或非单队列均 UNKNOWN。不同步到 GPU 的已录制快照不能证明 GPU 已执行。性能工具只提供数量与 mask 分布，不能推断每条屏障耗时。

兼容旧 Bridge：遇到 method-not-found 返回 `UNKNOWN: bridge_method_unavailable`；不同 schema version 返回 `UNKNOWN: unsupported_schema`。保留现有 MCP 工具行为。

## 5. 分阶段执行清单

每阶段先独立实现与验证，形成可回滚边界；只有在用户明确授权提交时才独立提交。每一步保留变更文件清单、命令、输出、失败和未覆盖项；不通过门禁不进入下一步。

### S0：冻结基线与盘点（不改变生产同步）

1. 保存 `git status --short`、`git diff`、子模块状态、HEAD、设备/驱动、构建配置和现存诊断设置；绝不重置或覆盖已有未提交改动。
2. 全仓搜索 `PipelineBarrier2`、`MemoryBarrier2`、`BufferMemoryBarrier2`、`ImageMemoryBarrier2`、`vkCmdPipelineBarrier*`，按生产/测试/第三方、资源、调用时机、队列和所有者登记。包括 `GpuUploadQueue.cpp`、`Texture\GenMipmaps.cpp`、`VKTextureReadback.cpp`、`VKBufferReadback.cpp`、`DebugViewPass.cpp`、`PartHistoryVisibilityBuffer.cpp`、`GPUCullSystem.cpp`；明确直接 Vulkan 调用及第三方边界。
3. 对 off/single/two_phase、shadow、offscreen、Debug View、readback 记录调用序、frame slot、queue/submit 与实际同步来源；绘出资源 use 与 manual barrier 表。对 cull、HZB 每个 buffer 标注写入者、读取者、区间及生命周期。
4. 把当前未提交的 present 顺序实验标记 `experimental/unverified`；对照实验仅改变一个变量，保留 query `VK_NOT_READY`、实际提交和设备证据。不可将该现象定性为 AMD 驱动 bug；不允许无限 WAIT 或无限运行。
5. 固化可复现的基线：现有测试和有限帧模式运行；D7 的 `UNKNOWN` 及 HZB bench 的 `no_gpu_history` 原样记录，不改成 PASS。验证配置与实际命令写入执行记录。

**门禁**：有完整盘点及未知项；能区分当前程序既有问题、未提交实验与后续改造引入的问题。

### S1：无行为改变的跟踪骨架

1. 在 Vulkan 层引入可选、无锁快路径的事件接收接口和有界帧缓存，避免 Vulkan 层依赖 ECS；ECS 侧通过回调或明确的当前录制上下文注入 world/frame/pass 身份。
2. 使 `VulkanCmdBuffer::PipelineBarrier2` 和三个便利 wrapper 走同一实际提交函数，确保每条 barrier **只提交一次**；复制 dependency 内各元素，保留 batch id 与元素顺序。处理 `pNext`/未知扩展为 `unsupported`，不解引用到记录生命周期之外。
3. 逐个接入受控 direct `vkCmdPipelineBarrier*` 调用，或显式标注不覆盖；第三方和未迁移路径不强改。事件至少区分手工与自动来源，缺因果时 `reason_unknown`。
4. 在命令录制、结束、提交成功/失败处传递事务状态；按生命周期注销/代际化资源；不访问已释放对象。先覆盖命令缓冲包装器可见范围，不推断所有实际 shader 访问。
5. 新增关闭/开启不改变 Vulkan 调用数量、顺序及参数的 mock 测试；验证上限、溢出、并发读取、资源重建、录制丢弃及失败状态。

**门禁**：关/开诊断，生产命令和输出等价；无新增强等待；快照覆盖如实呈现局限。

### S2：资源身份、范围及纯 CPU 规划器

1. 将现有 tracker 依赖拆为资源标识/登记、声明、范围状态和 barrier 计划，仍由 `FramePassScheduler` 协调。公共数据使用 HGL 类型，避免不必要的跨层循环依赖。
2. 支持 image aspect/mip/layer、buffer interval 的交集与分割；先实现精确不重叠分段，超过硬上限时拒绝接管并保留人工路径，不做静默粗化。校验 format、generation 和 pass 使用合法性。
3. 建立 writer/readers 前沿和可见性记录，按 §3.2 计算所有依赖；初态显式提供，未知不能自动接管。先输出计划但不发新增 barrier。
4. 增加单元测试：RAW/WAR/WAW/RAR，write→两个不同 stage 的 read、两个 read→write、部分交叠与不交叠、多个 layer/mip、同 pass 不兼容、不同 generation 同句柄、初态未知、非 coherent host/外部边界、discard 与 load、溢出及状态清理。
5. 针对顺序确定性构造可重复输入，断言实际 barrier masks、范围及 producer/consumer 关联；对错误输入断言显式失败而非跳过。

**门禁**：纯 CPU 规划测试通过，现有执行路径无行为变更。

### S3：主帧 shadow planning 与事务性提交

1. 给 `SetupScheduledTarget` 的附件、`GPUCullSystem::SetupScheduledHZBReduction` 及 `MainCull`/`MainEarlyCull`/`MainLateCull` 补齐实际 use；读取 `GPUCullSystem` 录制代码、shader 地址和 indirect draw 消费点后逐项登记，不以 pass 名推断。
2. 增加 `legacy`（默认）和 `shadow`：shadow 只计算建议并记录与现有实际屏障的可解释对照，不发额外屏障、不删旧屏障；一处资源只能有一个实际所有者。为不受控的 dispatch 内同步记录 `intra_pass_manual`。
3. 引入记录/提交事务及 queue 有序状态，处理 `ResetFrame`、命令缓冲丢弃、失败和多帧在途；给外部导入/导出提供显式状态及依赖来源，缺失即拒绝覆盖。
4. 对 Single/TwoPhase 的全部 use 与建议结果输出完整覆盖表；校验 HZB 按 dispatch 的内层 barrier 仍存在，且不与 pass 间重复责任混淆。

**门禁**：shadow 与 legacy 产生相同实际 Vulkan 命令；已声明主帧资源的输入/输出和缺口都能从记录中解释。发现缺口应先补齐，不能先切自动模式。

### S4：受控启用自动屏障——附件和 HZB

1. 以配置开关为独立试点，仅接管完整声明且有已知初态的目标/范围；`legacy` 保持可回退。迁移附件和 HZB 的顺序由 S0 数据决定，不将多个路径一次性切换。
2. 每迁移一条边同时验证自动屏障与旧路径等价后，才移除该边对应旧屏障；在同一 owned scope 避免双发。`resources_prepared`、`BeginRendering`、`EndRenderingPresent`、现有 `SetImageLayout` 更新要统一所有者。
3. 逐 mip dispatch 间屏障、readback 和未接管的外部屏障保持原样。offscreen final sampled layout、depth/stencil aspect、load/store、descriptor layout 均独立测试。
4. Swapchain 依 §3.3 建模 acquire/present，测试无关后置 compute、capture hook、失败/resize 等路径；不把“所有 Pass 之后才转换”设为普遍正确性规则。
5. 比较 legacy/shadow/automatic 相同场景的 validation、资源状态、画面/深度及帧结果；已知不可判定项保留 UNKNOWN。

**门禁**：被接管范围没有同步 validation 错误、重复所有者或状态漂移；录制失败/submit 失败回退安全；未接管路径行为不变。

### S5：Cull/indirect 与内部子步骤扩展

1. 分批覆盖 draw count、batch counter、indirect command、work item、custom data、part history 等，按真实 buffer offset/size 和读取阶段推导；为 device-address 或全局内存访问给出明确覆盖声明。
2. 将必要的多 dispatch 阶段表达成显式有序子步骤或保留具名 manual barrier；对 HZB SSBO 的每次前一 mip 写→后一 mip 读进行序列测试。不可因为外层 pass 已写 buffer 而删除内部屏障。
3. 对每次迁移运行 zero-cull/fault-injection、indirect read、历史跨帧及 validation 回归。D7 本身若继续因 Debug View 失败，记录 UNKNOWN 和独立缺陷，不能将其变成同步修复的证明。

**门禁**：已迁移边有逐一对照、单一所有者及可追踪证据；仍未覆盖的外部/全局依赖保留旧 barrier。

### S6：Bridge、MCP 和文档

1. 在 `FrameDebugger` 相邻模块提供有界历史；按 `WorldRenderRunner::EndManagedRenderFrame` 的录制/提交实际结果发布，确保失败快照仍可查询但不得标记 submitted。Bridge 服务线程只读副本。
2. 扩展 `DebugBridgeProtocol.h` 与 `DebugBridgeServer.cpp` 的参数校验和 `get_sync_trace` 路由；严格实现 §4.2 的分页、错误、限制与版本。
3. 添加 §4.3 的 MCP 工具、离线分析和针对旧服务器的兼容；更新 `.ai\skills\SKILL_RENDER_DIAGNOSTICS.md` 和相关现有文档的操作说明。
4. 覆盖：JSON-RPC 无效参数、整数范围、空数据、分页、过期、溢出、错误状态、并发发布/读取、旧 schema、PASS/FAIL/UNKNOWN、响应大小，以及不阻塞帧线程。

**门禁**：通过 Bridge 单测、Python MCP 单测和有限帧端到端查询；用户可用 `capture_id` 精确追踪一次真实 barrier，但无法推断的内容始终标 UNKNOWN。

### S7：逐域扩大覆盖与收尾

1. 为 shadow/offscreen、Debug View、上传、纹理 mip 与 readback 逐项评估是否属于同一 queue/事务模型；每一项先补用例与边界，再迁移；保留无法证明安全的手工同步。
2. 更新盘点表，分别标记 `auto`、`manual-observed`、`manual-unobserved`、`external` 和原因；实现覆盖率只按已盘点调用点统计，不代表所有 shader 行为已被发现。
3. 保留 `legacy` 作为明确回退直到连续回归完成；回退前后状态必须隔离，切换仅允许安全帧边界或重建，不能复用不兼容状态。

**门禁**：所有纳入范围的路径均有所有者和状态来源，未覆盖项目有明确清单；不得承诺全仓零硬编码 barrier。

## 6. 验证矩阵与证据标准

先构建对应目标；测试名称以本机 `ctest --test-dir build -C Release -N` 实际发现结果为准。建议最小集合：

```powershell
cmake --build build --config Release --target TestFramePassScheduler TestFrameDebugger TestDebugBridgeLifecycle
ctest --test-dir build -C Release --output-on-failure -R "^(TestFramePassScheduler|TestFrameDebugger|TestDebugBridgeLifecycle)$"
python tools\ulre-mcp-server\test_mcp_review_fixes.py
```

新增测试目标并纳入现有 CMake/CTest；以实际代码新增的 Python 测试入口运行。每个测试明确断言资源范围、stage/access/layout 与事件关联，不仅检查数量。

实机时明确启用 Vulkan validation 和 synchronization validation，记录 GPU/驱动、validation 开关、应用退出码与完整日志；用独立工作目录或临时配置，避免覆盖用户配置。运行 `GPUModelChessboard`、`CullAcceptanceFixture` 或 GPU 探针必须设置有限帧、外部超时与退出清理；超时核实并只终止本次启动的具体 PID。对照至少包括：

| 用例 | 证据与通过条件 |
|---|---|
| off/single/two_phase × legacy/shadow | 有限帧退出；shadow 不改变实际屏障/输出；validation 无新增同步错误 |
| automatic 试点 × 同模式 | 与 legacy 同输入对照；已接管范围 barrier 字段正确，画面、depth、cull 输出在已有验收语义下等价 |
| HZB dispatch | 每级写→下一次读依赖存在；统计 query ready 与否单独报告；不可用保持 unavailable |
| RAR 多读者/WAW/WAR | 纯 CPU 测试验证前沿和 mask；validation GPU 测试只作为补充，不能证明所有 shader 使用已声明 |
| 多帧在途、资源重建、submit failure | generation 区分、无悬空指针、失败状态不可成为已提交状态 |
| WSI 和 capture | acquire、提交、readback、present 顺序有证据；resize/recreate 后状态重建，未观测为 UNKNOWN |
| DebugBridge/MCP | 同一 capture 的分页完整、cursor 过期可识别、上限生效；开关不会增加 GPU 等待 |

### 5.1 R10 实机回归矩阵（W6 证据）

`tools/hzb-acceptance/run_r10.py`（前置 `channels.vksync=true`，跑完还原；有限帧
`CullAcceptanceFixture` two_phase / E1 / `CAF_STATIC=1`，自然节流负载，不加诊断强制
同步）。三项独立证据，缺一即 UNKNOWN。本机 Vulkan 实机一轮结果（`out/r10.json`，
本地证据不入库）：

| 项 | 通过条件 | 实机观测 | 判定 |
|---|---|---|---|
| A 分页一致性 | 按 `capture_id` 直取首页→小 `limit` 翻页→末页，逐页 ID/schema/帧状态恒定、cursor 单调、无混帧 | capture 22、schema 3、frame_serial 22；`limit=8` ⇒ **10 页 74 事件**；首页 8 事件 cursor `22:8`、末页 2 事件 cursor `null`；每页 `capture_id/schema_version/record_status=recorded/submit_status=submitted/frame_serial` 全恒定 | PASS |
| B 8 槽回绕 | 旧 capture 被自然负载淘汰后按旧 ID 取必须 `capture_expired`，绝不静默换帧；`capture_id` 单调 | 旧 ID 22 → ~1.5 s 自然发布后最新 ID 70（>8 帧）；按 22 取 ⇒ `capture_expired`；70 > 22 单调 | PASS |
| C 旧协议降级 | 旧 schema/不支持 schema 一律 UNKNOWN，不读成"同步没问题" | schema 2 barrier 无稳定身份 ⇒ 审计 `dependency_direction=UNKNOWN`；schema 99 ⇒ fetch 首页即 `UNKNOWN: unsupported_schema`（离线合成/存档数据，无需旧二进制） | PASS |

矩阵 gate = **PASS**（exit 0）。边界与口径：

- **writing-first 长 lease 让位**（写方占槽见 `readers!=0` ⇒ 本帧放弃记录、`publish_skipped++`，
  不阻塞帧线程）由 CPU 测试 `TestSyncTrace` / `TestDebugBridgeLifecycle` 覆盖；bridge 的
  read lease 每请求即释放，实机侧以"淘汰保护 + 按旧 ID 不混帧"佐证，不声称在实机持有了跨帧长 lease。
- 本矩阵证明的是**协议行为**（分页绑定、淘汰识别、降级口径），不是 GPU 因果。`submit_state`
  仍恒为 UNKNOWN（无 fence/读回）；Release 会话无 validation layer（见基线清单表 5.1），
  真 validation + sync2 覆盖需 Debug 构建，不在本矩阵范围。
- `capture_id` 等 ID 为十进制字符串，按 ID 精确取页时客户端须归一化为整数再传
  （字符串形态会破坏 bridge 参数解析）；`frame_serial` 保持数值。

`python tools\hzb-acceptance\bench.py --frames 60` 的退出码 2 还可能表示性能收益未达要求，不等价于同步失败；需要读取 JSON 中 `evidence_complete`、各 mode `valid/error` 和性能项分别解释。`python tools\hzb-acceptance\run_d7.py --frames 400` 的退出码 2 是证据不足，不是 PASS。执行之前确认运行环境、支持的参数和超时；不将运行 benchmark 本身作为性能改进承诺。

## 7. 完成定义与交接

交接时提供：各阶段完成/阻塞列表、改动文件、真实启用范围与遗留人工屏障清单、功能开关和安全回退方式、编译/单测/有限帧与 validation 结果、Bridge/MCP schema 示例、实机证据位置及 UNKNOWN 原因。只有已迁移范围满足各自门禁，才称该范围自动同步可用；未证明的驱动因果、GPU 性能收益及未观测路径不得升级为结论。

## 8. E2 分域迁移决定（W9）

承 §S7 与表 5.2（W8 盘点），对首批范围外的六个域逐项给出**迁移前提**与**结论**。
总原则（§1）：**多队列调度与 queue-family ownership 转移不在本计划实现**；凡需跨队列
ownership 的域、以及无法证明安全的手工同步，**一律保留屏障**，不因外层 pass 已接管而删除。
四态口径同基线清单表 9：`auto` / `manual-observed` / `manual-unobserved` / `external`。

| 域 | 调用点/来源 | 迁移前提（是否同队列/事务模型 + 证据） | 跨队列 ownership | 结论 | 四态 |
|----|------------|-----------------------------------|-----------------|------|------|
| shadow（阴影 cull） | `GPUCullSystem::Update`(:2522)，`TwoPhaseEarly`+`Shadow`，`RenderFrameSync` 阶段(:146) | 同 graphics queue，但阴影视图**不经过主帧 scheduler 事务**（W8 U5）；与主视图 `RecordInlineMainCull` 是不同视图而非重复 | 否（同队列） | **不迁移**：保留手动屏障；两条 cull 路径须都迁移才算全覆盖，单改一条不宣称覆盖 | manual-observed |
| offscreen（离屏） | `VKCommandBufferRender.cpp` offscreen 分支；final sampled layout / depth-stencil aspect / load-store | 同队列可建模，但 final layout 转换、捕获窗口与 swapchain 分支语义不同（§2），**未独立证明** | 否 | **保留屏障**：边界已登记，final sampled layout 等未证明项不接管 | manual-unobserved |
| DebugView | `DebugViewPass.cpp` 手动屏障 | 诊断 pass，独立于主帧事务；含诊断捕获读回窗口 | 否 | **保留屏障**：诊断路径未纳入调度器事务，不迁移 | manual-observed |
| upload（上传） | `GpuUploadQueue.cpp`；host 写 / 外部上传 | 外部上传与 host 写是**外部边界**（§3.1），可能走独立 transfer 队列；空初态不能当作完成同步 | **是（未支持）** | **保留屏障**：跨队列 ownership 转移未实现 ⇒ 不迁移 | external |
| mip（纹理 GenMipmaps） | `Texture/GenMipmaps.cpp` 逐层 blit 链 | 与 HZB SSBO 逐 mip 同类结构（基线清单 §9.5 / U3）：每层读上一层写；image mip blit 依赖 | 否 | **保留逐层屏障**：未证明等价显式子步骤前不删（同 HZB 判断） | manual-observed |
| readback | `VKTextureReadback.cpp` / `VKBufferReadback.cpp`；HZB 后置 `ALL_COMMANDS` 屏障(`GPUCullSystem.cpp:1178`) | transfer 命令读回**计划器不覆盖**（W8 U3 实证：HZB 后置屏障专为 transfer 读保留）；提交后/present 前窗口须完整纳入契约（§3.3） | **是（transfer 读，未支持）** | **保留屏障**：transfer 读未纳入计划，`ALL_COMMANDS` 屏障表达；`VKBufferReadback` 已归唯一提交点（U7）但读回窗口同步仍保留 | external / manual-observed |

**决定汇总**：本批六域**全部保留屏障，无一迁移**。理由分两类：
1. **跨队列 ownership 未支持**（upload、readback 的 transfer 读）——§1 明确不实现 queue-family
   ownership 转移，故保留外部边界屏障。
2. **未证明安全**（shadow 不经 scheduler、offscreen final layout、DebugView 诊断窗口、
   mip 逐层依赖）——按"未证明可删即保留"处置。

**不得**据此宣称"全引擎已自动同步"或"零硬编码 barrier"。已接管范围仍仅限首批
（主帧 color/depth、HZB buffer 写侧、cull/indirect 写侧，见基线清单表 9）；本表六域是
**显式保留清单**，后续若迁移须先补各自用例与边界、再经同队列事务模型证明，逐域单独门禁。

> W10 E3 统一收口台账（四态：已提交 / 特定场景通过 / 未证明 / 不在范围）见
> `resource-sync-range-model.md` §11；本表六域归"不在范围（显式保留）"。

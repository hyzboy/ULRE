# 按 Pass 边界的 GPU Buffer 快照：技术设计与开发计划

> 状态：设计稿，尚未实现。本文供独立会话按阶段实施；示例协议均为拟新增接口，不代表当前版本已支持。

## 1. 背景与目标

CascadeShadowMap 示例出现物体闪烁、疑似几何与变换错配及地面不可见，需要比较 Shadow、主视图 Early/Late 等步骤的 GPU 数据。当前 `DebugCaptureQueue::ProcessBuffer` 使用独立读回命令，不能提供任意指定 Pass 边界的快照；`GPUCullSystem::PublishDiagnosticCaptures()` 还在 `RecordInlineMainCull()` 的命令录制过程中被调用，此时主帧尚未提交。因此给已有读回结果附上当前帧号或 Phase 名，不能证明数据来自该边界。

本方案目标：

- 在指定 GPU Pass 边界按需复制 Buffer，得到可追溯、不可变的字节快照。
- 能够在一次有限的诊断请求中捕获多个边界、多个 Buffer 和多帧，并明确哪些成员成功、缺失或失败。
- 证明每份数据的实际录制边界、提交及 GPU 完成，不把 CPU 录制成功、查询可用或另一个队列的 fence 误当完成证据。
- 为后续比较命令、实例、几何及变换提供原始数据、范围和身份；支持按偏移和类型在工具侧读取。
- 未启用或无匹配请求时不增加 GPU 命令、等待、资源扩容或改变渲染行为。

**不在本期范围**：GPU/CPU 计时及 QueryProfiler 修复；任意 ECS Phase 内部自动拆分 Vulkan rendering；纹理和附件的逐 Pass 复制；自动证明视觉正确或自动修复 Cull；默认全帧、全资源 dump。现有 `capture_frame`、`capture_buffer` 不被新接口替换。

## 2. 已有代码与关键事实

以下为实施前需重新核对的代码入口，工作区可能继续演进：

| 位置 | 当前事实及设计影响 |
|---|---|
| `inc\hgl\ecs\core\render\PhaseGraph.h`、`src\ecs\core\render\PhaseGraph.cpp` | `PhaseSlice` 是 ECS 执行区间，不是物理 Vulkan Pass。多个 slice 可能被录进同一个动态渲染实例。不能承诺任意 slice 后可执行 `vkCmdCopyBuffer`。 |
| `src\ecs\support\render\FramePassScheduler.cpp` 的 `ExecutePass` | compute 由回调录制；graphics 在 `BeginRendering` 与 `EndRendering` / `EndRenderingPresent` 之间录制。缓冲复制必须放在合法的 rendering scope 外。 |
| `src\ecs\support\cull\GPUCullSystem.cpp` 的 `Update` | ShadowCull 在自己的命令缓冲录制并独立提交，不一定经过上述 scheduler，必须独立接入及追踪其提交。 |
| 同文件的 `RecordInlineMainCull`、`PublishDiagnosticCaptures` | 主剔除在主命令中录制；其中调用 `ProcessBuffer` 时不能声称主命令已经提交或已完成。 |
| `inc\hgl\vk\DebugCaptureQueue.h`、`src\Vulkan\DebugCaptureQueue.cpp` | 已有 Buffer 注册、bounded 请求、资源代次、状态与文件发布，可复用，但目前单 Buffer 抓取不是 Pass 快照。已有单次 Buffer 限制 4 MiB。 |
| `src\Vulkan\VKBufferReadback.cpp` | `ReadbackBuffer` 对图形队列执行 `vkQueueWaitIdle`，然后另起命令、提交并等待 fence。它可以读某次提交后的状态，但不能还原早已过去的边界；不用于本方案的边界复制。 |
| `src\ecs\support\render\WorldRenderRunner.cpp` 的 `BeginManagedRenderFrame` | `ExecuteScenePrePassWorkflow` 在主帧后续 `SetFrameSource` 之前发生；CSM 离屏流程还会进入 `RenderTo`。Shadow 与 Main 的帧关联不能靠默认的全局“当前帧”猜测。 |
| `src\Vulkan\VKSwapchainRenderTarget.cpp`、`src\Vulkan\VKQueue.cpp` | 提交队列包装和 fence 有各自生命周期；不同包装可能共享底层 `VkQueue`。必须绑定复制命令的实际提交、queue 身份及可证明的 fence/timeline 代次。 |
| `src\Vulkan\DebugBridgeServer.cpp`、`tools\ulre-mcp-server\mcp_server.py` | Bridge 分发与 MCP 工具需要共同扩展；已有 capture status/release 和工具测试可作为兼容及测试参考。 |

现有抓取中 MainEarly 与 Shadow 曾引用同一展开矩阵段；当前工作区已尝试分离。**这只是已发现的风险及修复尝试，并非 CSM 闪烁或模型错位根因已经得到证明。** InfiniteGround 保持 Static。

## 3. 边界、帧和数据语义

### 3.1 捕获边界

首期支持以下明确的 GPU 边界：

| 边界类型 | `before` | `after` |
|---|---|---|
| scheduler compute | 在该 Pass 资源准备/前置屏障之后、compute 录制回调之前 | 回调成功之后，后续 Pass 操作之前 |
| scheduler graphics | `BeginRendering` 之前、该 Pass 资源准备之后 | 渲染实例已结束、后续 Pass 操作之前；遵守目标收尾及 present 顺序 |
| 独立 ShadowCull | 在该命令缓冲中，明确标记的 **dispatch 前**，可能已经执行本次清零和准备操作 | 同次 dispatch 及其必要写入依赖之后、结束/提交该命令缓冲之前 |

ShadowCull 的 `before` 特指 dispatch 前，不等于“清零前”；manifest 必须记录 `boundary_detail`。如需清零前状态，未来增加独立命名点，不得改变已有语义。

实现应在现有 Pass 身份仍然有效时捕获，不依赖 Profiler 的 PassBegin/PassEnd。Pass 回调失败时不得将 `after` 标成成功；已录制复制若所在命令最终未提交，也不能发布成功数据。graphics 路径必须核实 `EndRenderingPresent` 和 swapchain 延迟 present 的实际顺序，避免将 buffer copy 插入 rendering scope 内或错误改变附件状态。

首批公开的候选 Pass：`ShadowCull`、`MainCull`、`MainEarlyCull`、`MainLateCull`，以及 scheduler 实际运行的 depth、HZB 和 forward/opaque Pass。**可选择点以运行时能力列表为准，不保证每种模式均存在所有名称。** 名称可能重复，必须同时暴露执行序号和范围身份。

对于未接入的独立提交、任意 ECS slice、未知边界及 rendering scope 内无法安全复制的位置，返回 `boundary_unsupported`，不得映射到邻近 Pass 假装成功。

### 3.2 捕获身份

每个成员至少记录：

- `request_id`、`capture_epoch_id`、`world_id`、世界自身的 `world_frame_serial`、`frame_slot`。
- `pass_name`、Pass 类型、scheduler/独立来源、`pass_ordinal`、`boundary` 和 `boundary_detail`。
- 有来源时的 render target、shadow cascade、mobility filter、camera row、输出流；来源未知填 `null` 并给出原因，禁止从名称推断。
- `resource_id`、资源名称、注册代次、真实 buffer 大小、usage、原始 offset/size；注明 layout/元素类型的 schema 与版本。地址和行索引不要混为一谈。
- 录制所属命令缓冲的内部身份、实际 queue 身份、提交序号和可证明完成的 fence/timeline 代次。可公开稳定 token，不暴露原生句柄作为协议身份。

`capture_epoch_id` 是**新增的诊断关联 token**，而不是现有 `frame_serial` 的别名。针对 `next` 请求，在最外层主帧开始、`ExecuteScenePrePassWorkflow` 之前冻结捕获计划并分配 epoch，并显式将其传递给该帧派生的 CSM `RenderTo`、ShadowCull 和主帧。嵌套/递归的离屏渲染必须保存和恢复作用域；其他 world 或无父关联的独立渲染不得继承它。需要在实现时先验证各调用入口的父子关系和生命周期，再确定 token 携带位置。

多个世界各自递增的 `world_frame_serial` 可以相同但不是同一帧；多个离屏提交和主帧即使同属一个 epoch，也不构成单一原子 GPU 提交。记录父子关联和每个提交的完成事实，缺失关联时返回 `frame_correlation_unavailable`；不要使用可被另一个 world 覆盖的全局 `SetFrameSource` 推断归属。

### 3.3 一致性承诺

- **同一边界组**：所有请求成员及大范围的所有分块，在同一实际边界、同一个命令缓冲中连续录制；完成后发布为同一边界快照。分块不得跨帧或跨边界补齐。
- **跨边界组**：一个 epoch 下的多个边界分别属于各自的时间点和提交；分别记录执行顺序与完成。只有明确的同步/提交关系才可推断顺序，不称为跨队列原子快照。
- **结果是边界字节**，不自动证明原资源之前没有数据竞争、生产结果正确或 GPU 绘制消费正确；未写入的字节可能是旧数据。只解释有版本和范围证据的数据。
- 捕获插入的同步与额外复制可能掩盖原本的数据竞争或改变帧时序；诊断结果必须标注 `instrumented: true`，与不抓取运行对照。
- 若源数据由 CPU 映射写入，仍须遵守资源原有的 host 写入、flush、生命周期及 GPU 提交同步；不能因调用发生在 CPU 某处而声称已捕获 GPU 可见的那一版。

## 4. 请求与工具协议

新增独立的 Bridge/MCP 方法，建议名称如下；避免改动现有 `capture_buffer` 的请求/返回语义：

- `list_snapshot_points`：按 world/目标查询当前已接入的边界、`before`/`after`、来源、是否支持、限制及不可用原因。列表不是对未来帧一定执行的承诺。
- `request_buffer_snapshots`：提交一次有界捕获计划，返回 `request_id`；请求被接收不表示已录制或提交。
- `get_snapshot_status`：按请求读取状态、各帧/边界/资源成员的状态和错误，成功后给出 manifest 路径。
- `release_snapshot`：释放终态结果与内存配额；取消在途请求的语义见第 6 节。不可访问或已过期的 ID 明确报错，不能回退到最新结果。

建议请求形状（字段名为设计契约，均应校验）：

```json
{
  \"world_id\": \"42\",
  \"frames\": {\"selector\": \"next\", \"count\": 2},
  \"points\": [
    {\"pass\": \"ShadowCull\", \"boundary\": \"after\", \"occurrence\": \"all\"},
    {\"pass\": \"MainEarlyCull\", \"boundary\": \"after\", \"occurrence\": \"all\"},
    {\"pass\": \"MainLateCull\", \"boundary\": \"after\", \"occurrence\": \"all\"}
  ],
  \"buffers\": [
    {\"resource_id\": \"18\", \"generation\": \"13\", \"offset\": 0, \"size\": 491520},
    {\"resource_id\": \"13\", \"generation\": \"8\", \"offset\": 0, \"size\": 24600}
  ]
}
```

选择和限制：

- `world_id` 必填；首期只支持请求接收后的下一个可冻结捕获的主帧及连续有限帧。过去帧不能追溯；一次未完成不得自动转移到其他 world 或未来帧。
- `occurrence` 可为 `all` 或明确的非负序号；重复名称、CSM cascade 多次执行不得覆盖。可另加明确的 cascade/filter 条件，未提供时不臆测。
- 首期 `points × buffers` 为笛卡尔积；资源在某边界不可用时作为成员级失败，不伪装成空 Buffer。请求资源 ID 和代次一起冻结；资源重建后不能静默切换至新代次。使用 `list_capture_buffers` 获得真实 ID、代次和大小，不假设示例 ID 恒定。
- 64 位标识与序号在新增 JSON 协议中统一使用十进制字符串，避免 JavaScript 精度损失；offset/size 可用受限安全整数。明确 schema/version 和不兼容版本错误。
- 校验非空数组、边界/选择器、去重、世界、范围溢出、`offset + size <= buffer_size`、4 字节对齐及 usage；提交非法请求时同步拒绝，不能静默截断。
- 状态读取必须区分 `queued`、`recorded`、`submitted`、`gpu_complete`、`publishing` 和终态 `succeeded` / `partial` / `failed` / `cancelled`；同时报告 `submitted`、`completed`，不能用一个布尔值代表所有阶段。

manifest 建议 schema：`ulre.buffer_snapshot_group.v1`。顶层包含请求、epoch、版本、帧与总体状态；每个成员包含第 3.2 节身份、字节文件和成员状态。成员成功前无文件路径；所有成员终态且成功文件已落盘后，原子发布 manifest，最后才将组设为终态。`partial` 必须带完整成员清单和缺失原因；禁止将不存在的成员标记成功。

`frame_serial`、`dispatch_serial`、`submission_serial` 各属不同序列域，不得互相替代。同一帧序号也不证明各成员数据在同一时间点。

## 5. GPU 复制、同步与所有权

### 5.1 资源登记

- 扩展现有注册信息，暴露所有者 world、资源代次、大小、usage、捕获支持和可读范围。注册名可能跨 world 重复，以 ID + generation 定位。
- 仅登记 `VK_BUFFER_USAGE_TRANSFER_SRC_BIT` 且真实具备复制能力的资源；未满足时返回 `transfer_src_missing`。不因启用捕获在运行中偷偷重建正在使用的资源，也不要求所有 SSBO 全局增加 usage；按资源创建契约或诊断构建显式 opt-in。
- 除常见 `GPUCullSystem.CmdsOut`、`BatchCounter`、`BatchInfo`、`BatchTag`、`L2WOut`、`MtlOut`、`DrawCount`、`ModelExpansionArena`、meshlet 数据和 `ECS.LocalToWorld` 外，几何与实例关联诊断还需要 **indirect command buffer、实体/模板/部件表、相关 world/global 地址表**。逐项核实其现有 owner、实际类型、范围、usage 及代次，能安全注册的才列为支持；不满足条件的能力列表必须写原因。
- 每帧 slot、输出流、arena header 和表体有不同偏移；必须由 owner 按当帧实际布局提供范围或由请求明确指定字节范围。不要将整个大 Buffer 的偏移误当局部行，也不要依据旧样本硬编码基址。
- 资源销毁/重建时取消尚未录制的旧代次请求；已录制或已提交的源 Buffer 按正常资源生命周期保持至相应 GPU 工作完成。不能持有裸指针越过 owner 生命周期。

### 5.2 命令录制

1. 在请求冻结时校验、按预算预留 staging 和成员元数据；在对应边界复核资源 ID、generation、范围、可用性和源对象寿命。
2. 获取该范围最近的已知生产者及后续消费者：利用 scheduler 的 `BufferUse` / 同步计划，独立 ShadowCull 使用其明确的命令与资源契约。对于未声明、BDA 间接访问或跨提交的依赖不能假设为无访问；无法证明安全时使用经验证的保守同步，仍无法证明则拒绝捕获并说明原因。
3. 录制源写入可见到 `TRANSFER_READ` 的内存依赖，再在同一命令缓冲录制 `vkCmdCopyBuffer` 到专属 staging 范围；复制之后建立到下一次潜在写入的执行依赖，防止后续写入越过复制。保留并正确衔接 scheduler 原有状态/后续 barrier，不通过替换或跳过既有边来“修好”生产同步。
4. 对 staging 的 transfer 写入与 host 读取建立所需可见性；跟随实际 Vulkan 内存类型和平台语义，在 GPU 完成后 map，非 coherent 内存按 `nonCoherentAtomSize` 对齐 invalidate。任何 map/invalidate 失败均为失败，不发布旧字节。
5. 一个边界组所有成员/分块均在该边界录制；连续复制期间禁止同一命令流内插入该边界之后的生产者。其他队列若可写入同一资源，必须有现存可验证的同步与所有权；不满足时拒绝，不能仅按 CPU 录制顺序假定安全。

具体 stage/access 以真实生产者与消费者为准；覆盖 compute、transfer clear、indirect、mesh/graphics 读写和 host 来源。必要的调试 barrier 须出现在 SyncTrace，区分诊断注入与生产 barrier。新增 barrier 可能序列化竞争，因此测试要分别运行无捕获和有捕获。

### 5.3 提交完成与队列生命周期

- 录制时只创建 pending 成员；与其实际被提交的命令缓冲绑定。`End` 失败、调度事务中止、命令缓冲 reset/丢弃或 submit 失败，均不能把 pending 当提交成功。
- 在对应队列 **submit 成功之后**绑定该提交的实际完成 token；若 fence 可复用，必须保存可靠代次或在复用前保留完成证明。不能靠“当前 fence index”、`queue_submitted == false`、别的 `DeviceQueue` 包装或 Profiler query availability 单独猜测完成。
- 每个提交单独管理状态；主帧提交完成不自动证明未建立依赖的 Shadow/其他队列提交完成。只有实际复制所在提交完成后才读 staging。
- 轮询非阻塞；排队/结果的客户端超时不等于 GPU 停止。对已提交成员，超时或取消仅改变可见请求状态，staging、源引用及完成 token 仍保留到真实退休；不得提早释放或复用。
- 队列销毁、swapchain 重建、device lost、引擎关闭分别定义处理：若能证明设备已 idle，先退休；否则标记对应请求失败并按设备生命周期安全销毁。禁止留下悬空队列指针或永久占满配额；无法证明的成员不能发布成功。

## 6. 资源预算、状态机和持久化

首版建议有明确的编译期硬上限，并从能力列表返回实际数值：每次请求最多 4 帧、16 个边界选择、16 个资源、单分块不超过现有 4 MiB、同一请求总 staging 上限 64 MiB，同时在途请求最多 4 个。具体值实施时可依实际内存条件调整，但必须有界、可测试，且超限返回 `budget_exceeded` 而非截断。请求从提交到结果终态都计入配额；为碎片、对齐和元数据做溢出检查。大于预算（例如完整 `ECS.LocalToWorld`）要求调用方选择范围或分多次**独立**请求；多次请求不能声称同一快照。

状态机：

```text
queued -> armed -> recorded -> submitted -> gpu_complete -> publishing -> succeeded
  |        |          |           |              |               |
  +--------+----------+-----------+--------------+---------------+--> failed / partial
```

`partial` 仅用于至少一个成员成功且至少一个成员失败/缺失；没有成功成员是 `failed`。`occurrence=all` 的成员数在目标帧作用域关闭时冻结；目标未出现时生成明确的 `pass_not_executed`。帧根本未开始可按队列超时；帧已经结束而缺失目标立即记失败，不一直等待未来帧。捕获计划中的所有帧关闭且各提交完成/失败后才汇总终态。提供按成员查询与取消；客户端取消在途组后，不发布新成功结果，但内部仍须退休 GPU 资源。

关键错误码至少覆盖：`unknown_world`、`unknown_resource`、`resource_generation_changed`、`range_invalid`、`transfer_src_missing`、`boundary_unsupported`、`pass_not_executed`、`frame_correlation_unavailable`、`budget_exceeded`、`queue_timeout`、`record_aborted`、`submission_failed`、`device_lost`、`readback_failed`、`write_failed`、`capture_expired`。错误稳定、可定位到成员；已有 API 错误不改名。

使用既有 `.ulre-captures` 输出约定和 HGL IO：成员先写同目录临时文件，检查完整写入后原子重命名；manifest 最后发布。`release_snapshot` 只清理该请求明确拥有的文件/元数据；明确失败或被取消时的临时文件及进程中断残留策略，禁止通配清理目录。路径由引擎生成，MCP 不接受任意文件写入路径。结果存活期、最大 retained bytes 和过期回收必须有界；过期后返回 `capture_expired`。

## 7. 面向 CSM 的诊断流程

1. 限帧启动示例，使用同一固定场景和相机；启用 DebugBridge，列出 world、Pass 边界、资源 ID、代次和支持的范围。
2. 请求一个 epoch 中各次 ShadowCull、MainEarlyCull、MainLateCull 的 `after`；各自指定/核对 output stream、cascade、frame slot 和目标。对于 HZB off，明确使用实际存在的 `MainCull`，缺失的 Early/Late 应报 `pass_not_executed`。
3. 在同一边界同时捕获 indirect commands、`CmdsOut`、对应 `L2WOut`、`MtlOut`、计数器和必要的实体、几何/模板及矩阵行。使用 owner 导出的真实范围和 schema 对照 `geometry_id`、`first_instance`、实例行、L2W 索引与矩阵；并记录每个资源的实际代次。大矩阵池只抓可证明的关联区间，范围超预算需明确报告。
4. 利用 Pass 前/后和连续有限帧结果，定位首次不符合契约的边界；分别比较同一个 stream 内的前后值，以及不同 stream 的地址/资源范围是否冲突。不能将不同 Pass 在同一 epoch 下的字节称为同一时刻，也不能只比较非零数据。
5. 在不启用捕获和启用捕获两种情况下分别观察有限帧动画；冻结场景只用于可比性，不足以证明动态闪烁已消失。保持 InfiniteGround Static。QueryProfiler 与计时不参与快照完成判定。

离线分析工具建议先提供原始 Buffer 的有界十六进制、uint32、float32、mat4 读取及同 schema/范围差异；输入必须检查文件长度、对齐、字节序、layout 版本和来源。无可靠 schema 时只呈现 raw，不猜测实体或几何身份。图像对拍沿用现有 `capture_frame`，与 Buffer 的关联只有在身份和时间边界均可证明时才声明。

## 8. 分阶段开发计划

每阶段结束应记录修改范围、运行命令、结果及阻塞；不得依赖计时功能。

### P0：核实契约与建立最小测试

- 追踪主帧开始、CSM 预处理、每级 `RenderTo`、ShadowCull 提交及主帧提交，绘制实际父子和 queue/fence 生命周期；确认可能的资源重建和线程归属。
- 清点上述诊断资源的 owner、usage、代次、实际 slot 范围和读写者；列出能接入与明确不支持的资源。
- 确认现有单 Buffer 捕获行为与调用点，形成兼容测试；识别录制期错误调用，不提前声称其具有提交后语义。
- 交付：身份与生命周期映射、资源能力表及可重复的有限帧场景。若不能建立 Shadow/Main 父子关系，先报告阻塞，不猜帧号。

### P1：请求模型与结果协议

- 定义有界请求、epoch、成员与状态机；新增 Bridge 和 MCP 列点、请求、状态、释放接口及 schema；旧接口保持兼容。
- 实现参数、代次、范围、对齐、预算、重复 selector、请求/结果过期、取消、成员 partial 和原子 manifest 的 CPU 单测及 MCP 协议测试。
- 此阶段不提供伪造的 GPU 成功结果；无实现的边界明确 `boundary_unsupported`。

### P2：单边界、单提交 GPU 复制

- 使用独立 staging 与同命令缓冲复制，接入 scheduler compute `after`，绑定实际提交完成证据和退休；覆盖提交失败、abort、重建、device lost、取消和 fence 复用。
- 实现对应 SyncTrace 注入标识，加入资源同步声明及 GPU 可用性检查；完成后读取、invalidate、写文件和 manifest。
- 以可控 GPU 生产者写入 A、边界复制、之后覆盖 B：快照必须为 A、最终 Buffer 为 B，证明不是提交后读取“最新值”。分别验证未请求路径无新增命令、无等待。

### P3：分组、多边界与 ShadowCull

- 接入 graphics rendering 之外的安全边界、compute `before`、独立 ShadowCull 的 dispatch 前/后及实际独立提交；实现帧前冻结的 epoch 传播及嵌套作用域恢复。
- 支持多资源、同边界分块、多 occurrence、有限连续帧与不同提交的分成员完成；缺失 Pass、帧中止、部分成功不可跨帧补齐。
- 测试两个 world 序号相同、多个 cascade、多个队列包装、队列销毁/slot 复用、多边界写入不同标记值以及资源 generation 改变。

### P4：Cull 资源与诊断工具

- 按 P0 表接入真实可安全注册的诊断资源和范围；不可支持资源清楚列在能力表。检查修改前已存在的 `TRANSFER_SRC` 扩展是否可收敛到诊断需要的资源，避免无关全局扩张。
- 修正 `PublishDiagnosticCaptures` 的调用/语义：不能继续把录制期调用标成已提交的当前帧数据；旧 API 若保留其他读回路径，必须满足自身提交与资源生命周期契约。
- 增加原始数据有界解析和比较，扩展 `.ai\\skills\\SKILL_RENDER_DIAGNOSTICS.md` 和相关工具文档，说明 Phase/Pass 差异、同步扰动及失败语义。

### P5：端到端验收与交接

- 运行现有 capture、sync、scheduler 和 MCP 相关测试及新增针对性测试；修复本改动引入的失败。构建示例。
- `CSM_FRAMES` 等设置有限帧，并加外部超时；对关闭和双阶段 HZB 分别捕获多边界。任何外部超时须检查并终止对应具体进程。
- 检查 Vulkan validation、资源/内存泄漏、实际 GPU 完成、manifest 身份及每成员范围；与无捕获运行比较，不将捕获产生的序列化当作生产修复。
- 报告已支持和不支持的 Pass/资源、每个失败项、对比证据以及仍未解决的 CSM/Profiler 问题；不自行提交或推送。

## 9. 验收矩阵

| 场景 | 必须满足 |
|---|---|
| A 写入 → 快照 → B 覆盖 | A 快照精确等于 A，后续生产读取及最终 Buffer 为 B；无 validation 错误 |
| 两个 Pass 写不同标记 | 两份结果包含各自边界值、正确 ordinal；不能读成最后一次写入 |
| Shadow 多 cascade + Main | 同 epoch 仅在显式父子关联被证明时成立；cascade/提交身份独立；每次提交分别有完成证据 |
| 帧中止 / submit 失败 | 没有成功 manifest；已提交的独立成员按自身事实处理，不冒充整帧成功 |
| 未执行 Pass / 资源代次变化 | 返回具体成员错误，不等待下一帧或回退到新资源 |
| 多 world / 同 frame_serial | 不串 world、队列、Pass 或文件；无法关联时显式 unavailable |
| in-flight 取消、超时、队列重建、device lost | 无提前释放、无悬空指针；资源按实际完成安全退休，状态和配额可恢复 |
| 大 Buffer / 分块 / 超预算 | 同一快照所有块都处于同一边界；超限明确失败，无静默截断或跨帧拼接 |
| 非 coherent staging | 完成后对齐 invalidate，正确读回；失败不发布旧数据 |
| 无请求、关闭诊断 | 不新增复制、诊断 barrier、等待或 staging 分配；旧接口与既有渲染行为不回归 |
| HZB off / two_phase 的 CSM | Pass 和资源能力与实际运行一致，缺失项有原因；不能仅凭冻结截图或捕获后结果断言闪烁修复 |

## 10. 实施约束

- 本仓库除 `src\\Tools\\TexConv` 例外外遵循 HGL 基础库与日志规范；不要为此功能引入 STL 容器/线程/内存管理。沿用现有 Buffer/队列所有权与同步封装，必要时先补充可安全表达生命周期的接口。
- 文档里的接口、容量、资源清单与边界均为实现目标；以代码和设备能力验证为准。若某目标无法安全满足，保留明确失败状态并在交接中列出，不以静默降级代替。
- 不覆盖或回滚当前工作区原有未提交修改；此设计不授权切换分支、提交或推送。

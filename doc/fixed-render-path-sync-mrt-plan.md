# 固定渲染路径、受控自动同步与多附件捕获：设计与改造计划

## 0. 文档性质

本文是交给另一会话实施的设计方案和任务清单，**不是已实现功能或通过的验收报告**。当前参考基线为 `6c25ceac8`；开始实施时须重新读取 HEAD、工作树、子模块状态及最新代码。仓库中已有用户和其他会话的改动，不能清理、覆盖、提交或把它们算作本计划成果。

用户已确认：

1. 首期建设固定流程配置、受控自动同步、多附件捕获和最小测试 Pass，不交付完整横版或 RTS 游戏预设。
2. 固定流程先提供引擎内**类型化 C++ API**，不新增 TOML 格式或编辑器。
3. 自动同步无法安全接管时，只有同一配置存在**已证明可信的手动同步路径**，才可在录制前整帧回退；否则拒绝执行并报告。
4. 不引入 AMD RPS，不实施 RPS PoC；仅记录未来复评条件。

此前“第一步”的重点是为未来的独立 GBuffer 输出、Impostor、地形及 DebugView 建设基础。**这里的多附件不意味着实现 GBuffer 延迟渲染**；VisibilityBuffer、完整材质 GBuffer、完整后处理框架也不在首期。

关联资料：[资源同步与 DebugBridge 迁移计划](resource-sync-debugbridge-migration-plan.md)、[资源同步范围模型](resource-sync-range-model.md)、[同步与 Hi-Z 修复清单](resource-sync-hiz-repair-checklist.md)、[渲染自省与调试视图](debug-analysis-and-view-modes.md)。这些文档包含不同时间点的历史描述；实施者必须按当前代码和新实测核实，不能将旧报告直接当成当前状态。

## 1. 设计原则与范围

### 1.1 固定顺序，可配置，不自适应重排

流程是预先定义的有序步骤；配置选择受支持的路径和开关，执行顺序仍由引擎契约决定。游戏逻辑提供世界、相机、场景状态和配置，不直接操作 Vulkan 屏障。横版、RTS 等是未来可能的预设方向，不在本次实现。

```text
游戏选择类型化配置
    ↓ 帧开始冻结快照、验证组合
固定顺序的已启用步骤 + 具体资源绑定
    ↓ 按真实顺序声明访问；录制前决定同步所有者
已有 FramePassScheduler / SyncPlanBuilder
    ↓ 主流程与受控捕获按事务提交
同步证据 + 同源多附件捕获 → Bridge / MCP
```

配置只启用实现者明确注册并验证过的步骤组合，不接受运行时任意回调、任意排序或按场景内容自主重排。这里的 Pass 是命令录制与资源访问单元；透明排序和 UI 排序由实际渲染阶段保证，不能由 barrier 代替。

### 1.2 范围边界

首期受控范围为同一 graphics queue、受引擎管理、可核对初态/生命周期的资源，以及测试流程需要的 color/depth 写、采样读、必要的后续写和受管 readback。外部队列、未登记的 BDA/别名、复杂历史资源、MSAA、任意 mip/layer、通用动态拓扑和 transient aliasing **不自动接管**。

单队列提交顺序、frame slot 轮换和 CPU 布尔状态均不单独证明 GPU 内存依赖或资源退休。未知访问和未知初态不得用 `discard`/`UNDEFINED` 冒充新资源。已有手动屏障未证明等价之前保留。

## 2. 当前实现定位与须先核验的事实

| 位置 | 当前观察 | 实施时要核验 |
|---|---|---|
| `inc\hgl\ecs\core\render\PhaseGraph.h` | 主要是执行相位区间；历史 RT 字段已移除 | 不把它当资源图，也不恢复失效字段 |
| `src\ecs\support\render\WorldRenderRunner.cpp` | `ExecuteScheduledGraphicsPass` 组装 Single 路径；`ExecuteScheduledTwoPhaseMainFrame` 显式组装两阶段；`SetupScheduledTarget` 遍历颜色/深度 | 配置与既有 Single、TwoPhase、shadow、`RenderTo` 的唯一映射；不可引入第二个竞争调度器 |
| `inc\hgl\ecs\support\render\FramePassScheduler.h` / `.cpp` | 有 `Add*Pass`、`Use*`、shadow、auto、pending/committed；`Execute` 在 auto 失败时回退 legacy | legacy 回退目前不等于已证明安全；`UseTexture`、`DeclareShadow*` 的声明和真正执行覆盖不能混同 |
| `src\Vulkan\VKCommandBufferRender.cpp` | `resources_prepared` 控制 begin 侧屏障；offscreen end 和 swapchain present 转换有各自路径 | 每条资源边必须有唯一同步所有者；实际最后一次使用不能仅由“最后 graphics pass”猜测 |
| `src\ecs\support\render\WorldRenderRunner.cpp` | `BeginManagedRenderFrame` 写全局 `SetFrameSource`，`EndManagedRenderFrame` 根据 queue submit 发布状态 | 新捕获按目标/Pass/提交绑定不可变来源；`submitted`、`present`、`completed` 不混淆 |
| `inc\hgl\vk\VKOffscreenRenderTarget.h` | capture 需 opt-in，当前 `GetColorCount()<=1` 才可用；提交后检查 queue/layout 再处理 | 扩展后每个附件的能力、状态和生命周期必须单独校验；不可只取消数量检查 |
| `src\Vulkan\DebugCaptureQueue.cpp` | 当前 16 目标、16 请求，单 capture 256 MiB；颜色读固定 index 0；color/depth 结果分次抓取 | 新组需要总额、真实批次和身份；旧接口不能改变返回形态 |
| `src\Vulkan\VKTextureReadback.cpp` | 当前根据 layout 选择前驱，调用 `vkQueueWaitIdle` 和无界 fence 等待 | 新批次不能直接复用这条同步等待路径或从 layout 推断真实前驱 |
| `src\Vulkan\DebugBridgeServer.cpp`、`tools\ulre-mcp-server\mcp_server.py` | `capture_frame` 接受 `color`/`depth`/`color_depth`，状态按 request ID 查询 | 沿用旧契约，新增版本化能力与 selector；确认 `ulre-render` 实际提供方和发布边界 |

上表是定位提示，不证明所有路径可安全自动接管；实施首批应逐项记录现状、执行条件及证据。

## 3. 固定流程配置契约

### 3.1 表达方式

首期采用与现有代码风格一致的类型化结构，**以下为语义示例，不是现成 API**：

```cpp
enum class FixedPathKind : uint8_t { ExistingDefault, TestMrt };

struct FixedPathOptions
{
    FixedPathKind path = FixedPathKind::ExistingDefault;
    bool test_optional_sample = false;
};
```

实际名称、放置位置和选项应按已有上下文 API 调整。`TestMrt` 是验收用受控路径，不是面向游戏发布的通用 Pass 注册器。引擎内部为每条受支持路径维护稳定的步骤顺序和输入输出规则，调用方不手写 Pass 数组。

- 未设置选项等价于当前默认路径；不能改变现有 Single/TwoPhase 默认策略、相机、绘制顺序或最终图像。
- 在受控帧开始时复制配置快照，整个帧录制和提交只使用该快照；新配置仅用于后续帧。明确其线程所有权：优先要求调用方在渲染线程的帧边界设置；若已有跨线程入口，必须复用其同步和生命周期契约。
- 对每个启用步骤校验 target、格式、所需 capability、生产者、消费顺序、clear/load、尺寸和角色约束。可选步骤关闭时，明确选择上游替代输入或拒绝该组合，不能隐式引用上一帧残留。
- 不设置虚构的用户可选“任意 postprocess”：首期通过测试步骤证明配置和资源链，未来再按业务需求增加经验证的步骤。

### 3.2 测试流程

```text
ProducerMRT → [可选 Sample/Transform] → Consumer/Output
                   ↑ 关闭时 Consumer 显式读取 Producer 的合法替代输出
```

Producer 对两个颜色附件和深度写可区分的确定性值；启用可选步骤时输出可验证变换，关闭时输出必须来自已声明的上游。可选步骤与消费者可采用独立测试 shader/离屏目标；不得假定现有产品后处理链已经提供这些能力。捕获选定 Producer 的多个附件，另行核对 Consumer 的结果。

## 4. 自动同步与事务

### 4.1 声明和规划

1. 帧快照通过校验后，以固定顺序组装**实际启用**的 Pass，在现有 `FramePassScheduler` 注册其使用；声明实际 image/buffer、generation、精确范围、stage/access/layout、读写意图和初始状态依据。
2. 资源声明发生在实际录制前；被禁用的步骤不产生虚假读写。生成计划时将相邻真实访问连接，尤其是关闭中间步骤后重新建立 producer → consumer 依赖。
3. 校验写→读 RAW、读→写 WAR、写→写 WAW、多个 reader、范围交集、layout 及 stage/access 兼容；对仅有 layout 而缺访问历史的资源不宣称前驱已知。
4. frame 间的 pending/committed 状态与受控 queue 顺序共同构成前提；确认前驱 submission、必要 barrier/lane 及资源复用，不能只因上一帧 queue submit 成功就认定 GPU 已完成。
5. HZB 内部多 dispatch、BDA 间接访问、跨提交 part-history/indirect、第三方或外部队列仍保持原手动依赖；声明不足时标记 external/UNKNOWN，不扩大自动范围。

### 4.2 接管与回退决策

| 条件 | 行为 |
|---|---|
| 全部受控边界计划有效，所有权唯一 | 按已启用的 automatic 路径录制 |
| automatic 失败，但该**配置和资源状态**的 legacy 路径有完整可靠依据 | 在首条相关 GPU 命令录制之前整帧选 legacy，输出原因 |
| automatic 和 legacy 均无法证明安全 | 拒绝此帧/流程，返回结构化原因并记录错误 |
| 录制中途、EndFrame 或 queue submit 失败 | 中止或丢弃该事务、作废不可信状态；不得在已经部分录制的 command buffer 中切到另一条路径 |
| submit 成功、present 失败 | committed 依据实际 queue submit；present 错误另报，不能把提交说成失败 |

这里“整帧”指**一次受控提交/流程的完整同步所有权**，并不声称跨多个独立 queue/RT submission 可以原子回滚。若某条实际主路径已在本流程之前提交其他工作，要显式划分事务边界和回退范围。

`SyncTrace` 记录实际选择、原因、声明和已录屏障；观测不到的 native/外部访问保持 UNKNOWN。当前进程级 trace 状态不支持并行多世界录制；不因解析器互斥而宣称支持并行录制。

### 4.3 Rendering 与 present 边界

- 规划出来的 image/buffer barrier 在合法 recording 点执行；通常在 dynamic rendering begin 之前或 end 之后，不在未支持的 rendering scope 内插入。
- 核对 `BeginRendering(resources_prepared)`、`EndRenderingPresent`、`TransitionSwapchainToPresent` 及 texture layout CPU 镜像，确保同一边界不会被自动路径和 legacy 双重管理或遗漏。
- 如测试或后续主路径涉及 swapchain，跟踪真实 acquired image index 和 generation、acquire wait、最后实际图像使用、present transition 和 present wait；不得用 frame slot 代替 image identity。首期无需扩展 swapchain 多附件捕获。
- 改变计划、模式切换、录制失败和 resize 后，不能使用过期或未提交的 `Texture2D` layout / registry handle；无法恢复已知状态时明确 unknown。

## 5. 多附件同帧捕获设计

### 5.1 支持集与身份

首期只对已 opt-in 的受管离屏目标，支持完整目标、单采样、单 mip、单 layer、一个或多个颜色附件及可选深度。逐附件检查目标数量、image usage 的 `TRANSFER_SRC`、格式读回支持、aspect、extent、device capability 和实际有效 image；不支持即报原因，不隐式转换精度。

一个新组请求绑定：

- 捕获组 ID、请求 ID、target ID 和 target generation；
- 实际 world ID、frame serial、Pass 标识、该 Pass/目标的 submission ID、采集点、相机快照或其 unavailable 原因；
- 每附件的 kind、color index、resource ID/generation、format、aspect、extent、row pitch、像素大小、文件大小与编码。

绑定发生在受控目标的实际录制/提交事务中。不得从全局最近帧、debug view 最近世界、帧槽或异步查询时间补猜来源。目标销毁、resize、附件重建、取消、帧录制/提交失败须保持原绑定不变或使该组失败；资源代际来源需追踪真实创建/销毁，不能依赖可复用的裸 Vulkan handle。

相机缺失或含歧义时可记录为 unavailable，但 world/frame、目标代际或提交来源缺失时该组不得声称同帧成功。此能力只证明**同一采集点的附件**同源，不能证明 D7 两个不同执行模式对应相同世界状态；D7 对照需另行设计冻结输入和可比性。

### 5.2 请求、约束与状态

建议新增明确版本化的多附件参数或方法；最终字段名须在 Bridge、Python schema、客户端和 `ulre-render` 一致落地，不破坏旧请求。示意：

```json
{
  "target_id": 42,
  "attachments": [
    {"kind": "color", "index": 0},
    {"kind": "color", "index": 1},
    {"kind": "depth"}
  ]
}
```

- 拒绝空列表、重复附件、非法类型/索引、超出实际颜色数量和目标不支持；请求时校验一次，录制前再次核验绑定及 generation。
- 既有 `attachment: color|depth|color_depth`、旧状态与旧结果字段原样兼容；新旧 selector 同时出现时明确报歧义。沿用现有 request ID 的输入语义，新版需要序列化超过 JSON 安全整数的 ID 时必须在全部消费者协调类型并测试，不静默截断。
- 设附件数、每组及全局 staging 字节数、在途组数和响应字节硬上限；可参考现有 8 个颜色格式描述和单图 256 MiB 上限，但它们不是自动授权的多图总预算。选择具体常量时记录依据并测试 `width × height × stride`、对齐和累计加法溢出。
- 公开状态继续遵守旧客户端语义；新组内部至少区分 `queued → recording → submitted/in_flight → readback → publishing → succeeded`，以及 failed/cancelled。上层可将非终态映射为旧式 capturing，但不得把提交当作完成。
- queued 超时可取消；已提交后取消/超时仅停止发布、进入待退休，不得立即销毁 staging、command buffer、fence 或仍被引用的图像。`release_capture` 只释放用户可见结果；在途 GPU 所有权由独立退休记录持有。限制退休队列容量，容量耗尽时拒绝新请求。

### 5.3 同一批次与同步所有权

1. 在实际生产 Pass 结束后、目标被后续写入或释放之前，从事务快照和真实声明确定最后写者、layout、范围和提交队列。
2. 明确资源所有者及拷贝录制位置：可以在同一受控 command buffer 末尾录制，也可在同 graphics queue 的后续受控 submission 录制；无论哪种，必须先建立完整执行/内存依赖，并能阻止拷贝与后续复用竞争。不能依靠多个独立请求碰巧取到相同 frame ID。
3. 在合法 rendering scope 外，对每张图从真实前驱建立到 transfer-read 的依赖，复制选中范围到 staging；根据后续消费者恢复所需状态。与调度器及 legacy 路径约定唯一屏障和状态发布所有者，禁止复制后 CPU layout 镜像与 GPU 状态分叉。
4. 所有附件在一个明确的捕获批次中提交。通过 fence 或等价 GPU 完成凭据**非阻塞轮询或有界等待**，完成后 invalidate 非 coherent 映射内存，并以真实 row pitch/格式保存；轮询或等待失败分别报告。
5. 不引入诊断专用 `vkQueueWaitIdle`/`vkDeviceWaitIdle` 或 `UINT64_MAX` 等无界等待。resize、设备丢失和进程关闭复用经证明的设备生命周期；若无法安全退休，保持资源所有权并显式报告，不通过销毁未完成对象“解决”超时。

该设计不改变现有单附件 API 的行为承诺；如其底层仍同步等待，单独记录为遗留限制，不把新路径验证扩大为旧路径已异步。

### 5.4 组发布与落盘

- 每张附件先写本组唯一临时文件与临时元数据；全部验证、写入和必要重命名完成后，最后以组清单作为**唯一可发现的发布点**。只有此时返回 `succeeded` 和可用路径。
- 无法对多个文件进行文件系统级原子事务：约束客户端只通过已发布组清单发现完整结果；失败时仅删除本请求确定拥有的临时/部分文件，日志记录清理失败。进程异常退出后残留文件不等同成功结果。
- 新组清单列所有成员及一致的身份；不同附件应允许不同格式和 row pitch。文件实际大小必须与元数据一致；颜色空间、法线空间和深度清屏值未知时标 unknown，不能默认当作 sRGB、线性深度或某种坐标空间。
- 捕获图片与 GPU buffer 的跨资源同帧原子快照不在本期；不要声称可以直接与 HZB buffer 捕获拼成同一原子组。

## 6. Bridge、MCP 和分析契约

1. `list_capture_targets` 保留现有字段，增补每颜色索引及深度的可用性、format、usage/capability 和稳定不可用原因；能力由真实目标与设备得出，不以数量推断。
2. 新请求携带 target 与附件列表，异步返回 request ID；`get_capture_status` 新版返回 group 状态、提交/完成事实和仅在成功时可用的成员清单；错误包含稳定 reason。维持协议大小上限，不向命名管道传输原始像素。
3. `cancel_capture`、`release_capture` 保持既有请求行为，新增组的 queued/提交后语义明确区分。输入边界覆盖负数、溢出、无效 UTF-8/嵌入 NUL、重复、长度与资源过期。
4. `tools\\ulre-mcp-server` schema 与客户端处理跟引擎协议同步；确认当前 `ulre-render` MCP 的实际实现位置、注册和部署方式。若不属于本仓，记录确切外部依赖和阻塞，不宣称它已升级。
5. 分析器先检查组 ID、world/frame、target generation、成员完整性、格式及文件长度；任何缺失为显式错误或 UNKNOWN。分别按真实 float、unorm、integer/depth 解释；整数身份附件不按颜色解码。

## 7. 实施批次

### A. 基线与证明边界

- 记录工作区、选定构建、相关 commit；核实 Single/TwoPhase/离屏各自顺序、真实 submission、manual/auto 的首末状态、已有静态资源生命周期及 capture 调用点。
- 形成受支持配置/资源矩阵，记录每条边 `automatic / legacy / external / unknown`、录制点和证据；无法证明 legacy 的项不得加入回退白名单。
- 明确测试 fixture 的目标创建、shader 入口、最小 pipeline 和受控 capture 所有者；先核实可复用组件，再决定必要文件。

### B. 固定配置与实际执行序列

- 实现类型化 API、不可变帧快照、固定步骤及组合校验，复用 `WorldRenderRunner` 和 `FramePassScheduler`。
- 保持现有默认渲染未变；为测试路径实现 producer、可选处理和 consumer。记录可选开/关的实际资源选择。
- 验收：两个配置的固定顺序与实际调用一致；配置在帧中改变不影响该帧；错误组合、资源缺失和无替代生产者明确失败；既有 Single/TwoPhase 与 RenderTo 回归。

### C. 受控同步与回退

- 覆盖测试步骤的真实 resource uses；先 shadow 观察，再依现有开关在证明范围内使用 automatic。修正直接影响所选范围的状态/事务缺口，不删除未证明的屏障。
- 测试未提交/提交失败、submit 成功 present 失败、模式切换和配置切换；按同一事务验证 GPU 状态与 CPU layout，不只测 getter。
- 验收自动失败时，有可信 legacy 才在任何相关命令前回退；无可信 legacy 返回错误；录制中途失败不得半帧切换。SyncTrace 缺证据维持 UNKNOWN。

### D. 多附件抓取核心

- 实现 target/attachment generation、Pass 来源快照、选择器校验、同批次 GPU copy、完成凭据、有限资源退休和组发布。
- 验收两个不同颜色附件加深度、非零颜色索引、尺寸/格式差异、单附件组、unsupported、目标销毁/recreate、两个世界交替、帧中配置变化、capture 失败和上限。
- 注入提交、fence、invalidate、文件写入及清理失败；核对外部状态、资源仍在途时不被释放、重试不会读旧帧。

### E. 协议和工具

- 新增版本化组请求/结果和逐附件能力，扩展 Python MCP schema/分析器；保留旧请求、旧清单及返回兼容。
- 验收旧客户端仍正常；新客户端可捕获、查询、取消、释放；成员不一致、字节长度错误、协议版本不支持和响应超限不伪造成功。

### F. 有限帧端到端验收与交接

- 使用最小 MRT fixture：附件像素值可区分、可选处理开/关均有独立预期；同一批捕获 color 0、color 1、depth 并检查组身份、格式、像素、深度及 consumer 输出。
- 覆盖连续帧、多个在途帧、resize/recreate、负例、手动与自动模式，启用 Vulkan synchronization validation；比较有/无 capture 的生产输出，检查无新增相关 validation 错误。
- 记录构建、执行命令、有限帧数、设备/驱动、日志/产物路径、状态和未覆盖项；图像不可用、GPU 不可用或无同源证明为 UNKNOWN，不得记 PASS。
- 更新相关用户文档、测试说明、同步范围和限制。每批单独可审阅；是否提交由用户授权，不能清理其他会话的工作。

## 8. 重点测试矩阵

| 类别 | 必需正例 | 必需负例 |
|---|---|---|
| 固定流程 | 启用/跳过可选步骤时顺序稳定，真实输入来源正确 | 禁用唯一生产者、重复或非法组合、帧中途修改 |
| planner | RAW/WAR/WAW、多读者、范围交叠、ping-pong、跨帧受控状态 | 不支持的访问、未知初态、无可信回退、模式切换/提交失败 |
| MRT | 两颜色+深度、不同值、非零索引、单附件 | 越界/重复、缺 usage、unsupported format、超预算、溢出 |
| 身份 | 同批同 world/frame/target generation；多世界交替 | resize、目标重建、来源缺失、帧错配，不能静默换帧 |
| 生命周期 | fence 完成后读回、invalidate、组清单发布 | timeout/cancel 后仍在途、submit/fence/写盘失败、设备丢失 |
| 协议 | 旧 color/depth/color_depth；新版逐附件状态 | 旧新 selector 混用、无效 ID、缺字段、不一致组、过大响应 |
| GPU | 有界实机、validation、配置开/关输出对照 | capture 开关影响主画面、漏边、资源提前复用、缺数据伪 PASS |

## 9. 验证和限制

- 重新构建并运行实际受影响的 C++ 测试，至少考虑 `TestFramePassScheduler`、`TestSyncPlan`、`TestSyncAutomatic`、`TestSyncTrace`、`TestDebugBridgeLifecycle` 和新增焦点测试；同时运行相关 `tools\\ulre-mcp-server` Python 测试。测试目标名称、可用性和命令以实际 build 配置为准。
- GPU fixture 和 MCP 实机运行必须预先设有限帧、自退出及外部超时，并检查脚本启动的子进程也有界。超时先查询状态，只停止本次启动的具体 PID；不禁用 validation，不将未完成验收报告为通过。
- 保持 Vulkan、右手、Z-up、ZO 和现有正高度 viewport 的投影约定；若测试涉及深度反投影，必须使用同帧相机及真实深度语义。
- 本计划不改变默认 HZB 模式、不删除已存在的保守屏障，也不宣布 U8、D4/D7 或全引擎同步问题已解决。失败、未观察和不支持按 FAIL/UNKNOWN 明确区分。

## 10. AMD RPS 决策

首期不引入。固定顺序和有限受控资源不需要动态调度；当前首要工作是把真实访问、生命周期、跨帧提交及捕获身份说清楚。RPS 无法从未声明的 BDA、外部提交或资源销毁中自动推断正确依赖，也无法替代以上捕获事务。

未来若有明确的动态流程、多队列、瞬态 aliasing 等需求，且现有方案维护或性能成本有实测证据，再提隔离 PoC：固定版本，检查许可证及第三方依赖，核实 Vulkan Synchronization2/dynamic rendering、构建工具链、资源导入和 SyncTrace 覆盖；对同一受控场景比较正确性、CPU 构图开销和 GPU 时间。不能以历史 release 日期单独判断是否停止维护，也不能让 RPS 和现有调度器同时拥有同一资源边界。

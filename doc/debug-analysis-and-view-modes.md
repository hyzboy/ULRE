# 渲染自省：调试视图与图像分析

跨机器继续工作的阶段记录、已知问题和恢复步骤见
[渲染自省工作交接](render-introspection-handoff.md)。
MCP 客户端配置、工具参考与故障排查见
[ULRE MCP Server 对接文档](ulre-mcp-server-integration.md)。

## 当前状态

引擎提供 GPU 时间戳、管线统计、健康账本、C++ 抓取接口和 Windows 命名管道；
`tools/ulre-mcp-server` 提供桥接与图像分析。当前实现仍是诊断原型，不能视为完整、
可靠的端到端抓帧系统：

## GPU 剔除诊断与故障注入

`start_cull_diagnostic` 支持 `fault` 命名参数：

- `none`
- `wrong_z_comparison`
- `shrink_bounds`
- `reverse_cone`
- `force_hzb_miss`
- `force_mip0`
- `wrong_identity`
- `wrong_world_transform`

裸 `fault_mask` 仍保留为兼容/底层接口；未知掩码不会启动诊断。故障只作用于
隔离诊断运行，不改变正常生产剔除。世界、帧和诊断记录必须来自同一个快照；
`header.capacity`、`header.overflow`、记录数量和身份覆盖不完整时不允许 PASS。

实机验证结果（GLTF_FlightHelmet，AMD Radeon RX 6700 XT）：

- wrong-Z：帧 516，诊断记录 20 条，拒绝 6 条、通过 14 条，无溢出。
- `compare_cull_diagnostic` 返回 `pass=false`、`status="mis_cull"`、
  `misculled_count=6`、`same_snapshot=true`、`identity_coverage_complete=true`。
- wrong-world-transform 和单纯世界变换偏移并未在该场景触发拒绝，因此不能把它
  视为通用正例；只有实际返回拒绝记录且参考可见身份包含该对象时才构成误剔除证据。

诊断捕获已使用真实二进制 4 MiB 缓冲读回；`capture_cull_diagnostic` 后续仍需
外部 MCP wrapper 将原始记录解码为身份数组并调用 `compare_cull_diagnostic`。

## 主场景 primitive 管线自省

`inspect_render_pipeline` 返回 schema v2 的主场景 primitive 帧快照。可选
`world_id`/`frame_serial` 用于从最近 8 个快照中选取具体世界和帧；不传时取最近发布项。
快照带 `snapshot_sequence`/`snapshot_age_ms`，并为 collect、batch、GPU cull 和 GPU
execution 分别报告 coverage。`world_id` 在当前引擎进程内唯一，重启后会重置。

漏斗计数的单位不相同：`scene_primitives`、`passed_can_render`、
`collect_candidates` 是 primitive；`collected_items`、`batched_items` 是 render item；
`batch_count` 是 CPU material batch。`passed_can_render` 表示 strategy 的 renderable
事实；`collect_candidates` 表示符合当前 pass collect strategy；`collected_items`
来自实际 RenderFrameCache；`batched_items`/`batch_count` 来自最终 CPU 批次。
`gpu_draw_count` 在还没有帧级 GPU 指标合并机制时为 null，不能从 CPU batch 或 DrawCount
buffer 推算实际 draw/invocation。

快路径回放的 collect coverage `complete:false`，只有被缓存的计数，不表示本帧重跑了每个判定。
`trace_entity_render_state` 可选同一组 world/frame selector；返回最多 64 条
generation-aware 实体观察，展示 collect、pending-resource observation 和 batch 状态。
16 条 drop 样本是单独的摘要。`entity_trace.complete:false` 或 `sample_truncated:true`
时，未命中实体为 `Unknown`；重复名称为 `Ambiguous`。仅覆盖主场景 primitive，
不覆盖 2D、线条、overlay 或 shadow pass。

`audit_cache_invariants` 对指定快照逐规则返回 `PASS`、`FAIL` 或 `UNKNOWN`。没有快照、
缺字段、错误类型、未就绪拓扑或 collect 快路径回放均不能推导出全局 PASS。

- `list_capture_targets` 列出交换链、Debug View 和管理器创建的普通离屏目标；`capture_frame` 接受 target ID 和
  `color`/`depth`/`color_depth`，返回请求 ID，随后可通过 `get_capture_status` 查询。
  同一目标还可用 `attachments`（1…9 项、去重、`color[0-7]?`/`depth`）发起**捕获组**事务，
  在同一次提交里读回多个 MRT 附件，见下文「捕获组：同帧多附件（MRT）」。
  `color_depth` 在同一个提交帧内读取两个附件，返回各自的清单与文件。抓取只在该
  交换链提交后、present 前执行；普通离屏目标在该目标提交成功后执行。`cancel_capture` 可取消排队请求；终态需调用
  `release_capture` 释放状态槽，文件不会自动删除。排队超时为 30 秒。
  深度模板格式仅读回深度 aspect，返回的 `pixel_size`/`row_pitch` 描述副本，
  不等于深度模板联合像素布局。独立请求可能属于不同帧，必须检查 `frame_id`。
- 普通离屏目标的资源所有者必须在渲染线程显式调用 `EnableManagedDebugCapture()`，
  保证附件只由托管渲染路径写入，且所有访问均由图形队列执行并遵守资源生命周期。
  未 opt-in 的目标显示 `availability: unavailable`、无可抓取附件。当前只支持零或一个颜色附件，
  且只在完整清屏、非 scissor 的托管 pass 成功结束并提交到图形队列后读回；
  load、scissor、其他队列和不符合契约的帧返回 `frame_unavailable`。
  多颜色附件、缺少 transfer-source usage、未知格式不可抓取。
  `attachment_details` 描述至多前 8 个颜色附件的索引、格式和可用性，以及深度附件；
  `color_attachment_count` 始终报告实际数量。
  普通离屏 `frame_id` 是该目标的成功托管提交序号，不是交换链全局帧号；相机、viewport
  标记为 unavailable/null；符合条件的 pass 将实际清屏值写入深度清单，
  深度分析需要明确提供投影深度约定。
- `list_capture_buffers` 和 `capture_buffer` 是独立的 SSBO 请求接口，不接受客户端 GPU
  指针或输出路径。资源所有者须在渲染线程登记 `DeviceBuffer`，保证资源存活、无并发修改，
  所有 GPU 访问均在图形队列并按提交顺序同步；每次生产者成功提交后在同一线程调用
  `ProcessBuffer`，传入实际图形队列和该资源单调递增的非零提交序号。销毁在同一线程执行，
  `DeviceBuffer` 析构时自动注销并取消排队请求，也可提前注销。
  没有这一契约的资源不得登记为可用；处理失败或队列不匹配不会返回旧数据。
  只允许包含 `STORAGE_BUFFER` 和 `TRANSFER_SRC` 的真实 device buffer，offset 与 size
  必须四字节对齐、位于实际 VkBuffer 大小内，单次最多 4 MiB。拷贝从 device buffer
  到 staging，非从 CPU 上传镜像读取；清单 `ulre.buffer_capture.v1` 记录 resource ID、
  request ID、提交序号、字节范围和真实 usage。注册但不满足 usage 的资源标记不可用。
  生产路径目前仅登记 `GPUCullSystem.DrawCount`：它在图形队列上每次先清零，再由
  GPU 剔除 compute shader 原子累加，并在派发成功提交后处理请求。必须在该系统初始化前
  启用 DebugBridge；没有后续派发的请求会以 `queue_timeout` 结束。其 `frame_id`
  是该资源的成功派发序号，不是交换链帧号；清单和状态另有 `source_world_id` 与
  `source_frame_serial` 关联来源主帧。该计数表示 GPU cull survivors，不代表实际
  mesh-task/draw 执行数；其他生产 SSBO 尚未接入，不会被发现或抓取。
- Pass 边界缓冲快照（`ulre.buffer_snapshot_group.v1`）是独立于上述读回的新接口：
  `list_snapshot_points`/`request_buffer_snapshots`/`get_snapshot_status`/`release_snapshot`。
  它在指定 Vulkan **Pass** 边界于**同一命令缓冲**内录制 `vkCmdCopyBuffer` 到专属 staging，
  绑定该次提交的完成证据后才发布不可变字节与组清单。ECS `PhaseSlice` 是执行区间而非物理
  Pass，多个 slice 可能录进同一动态渲染实例，故只承诺已接线的 Pass 边界（能力表列出
  pass 名、before/after、compute/graphics、scheduler/independent）。`request` 仅同步校验，
  返回 `request_id` 表示已排队而非已录制/提交；非法计划整体拒绝、不静默截断。成员失败原因
  显式：`resource_generation_changed`/`transfer_src_missing`/`buffer_unavailable`/`range_invalid`；
  跨边界组不是跨队列原子快照。捕获插入的同步与额外复制可能掩盖数据竞争或改变帧时序，
  结果须标注 `instrumented: true` 并与不抓取运行对照，不能当作生产性能数据。仅登记真实具备
  `TRANSFER_SRC` 的资源，不在运行中偷偷重建资源或全局扩张 SSBO usage。
- 快照原始字节的离线有界解析/比较（不依赖运行中引擎，只读已发布清单与成员文件）：
  `decode_buffer_snapshot` 提供 hex/uint32/float32/mat4 通用原始视图（mat4 每矩阵 16 个 float，
  列主序原始排列），单次读取上限 256 KiB，超出用 offset/count 分页（`truncated` 标记）；
  校验视图对齐、字节序（little/big）与范围；无识别 schema 时只呈现 raw hex
  （`no_schema_raw_only`），不做语义推断。`compare_buffer_snapshots` 要求同 schema、同来源
  `resource_id`、同布局版本 `resource_generation`、同范围 offset/size 与同长度；pass/boundary/
  frame/epoch 可不同（正是比较轴，如 A 写入对 B 覆盖、两个 Pass 写不同标记）。hex/uint32 逐元素
  精确比较，float32/mat4 按绝对 `tolerance` 比较；返回 `equal`/`diff_count`/至多 256 条差异及双方
  身份。不可比较输入显式报错（`source_mismatch`/`layout_version_mismatch`/`range_mismatch`/
  `length_mismatch`/`schema_mismatch`），绝不伪造相等。
- `dump_render_target` 和 `dump_buffer` 已标记弃用：保留仅为兼容，不创建请求、
  不按名称选择结果，并返回 `deprecated_dump_api`。应使用捕获队列的
  `list_capture_targets/list_capture_buffers` 与 `capture_frame/capture_buffer`。
- 纹理和缓冲 staging 读回在等待提交完成、映射后显式 invalidate 映射内存，
  invalidate 失败时不发布数据。旧 `FrameDebugger` 缓冲接口仍可能读到上传镜像，
  不能作为 GPU 写入的 SSBO 的可靠抓取接口。
- 新交换链抓帧同时发布 `ulre.capture.v1` JSON 清单：记录请求、目标、帧、
  原始文件、格式、布局和同帧 primitive-collect 相机快照；不同相机混用时标记
  `ambiguous`。颜色和深度清单还记录该目标实际 Vulkan 物理设备的 vendor/device ID、
  设备类型、API 和原始驱动版本及设备名称；Vulkan 1.2 驱动属性可用时记录 driver ID、
  名称和信息，否则标为 null。旧清单可能没有该字段；旧 C++ 抓取接口仍没有此清单。
- Debug View 全部功能（`Alt+数字` 热键、`DebugViewController`、`DebugViewPass`、
  `ViewModeSystem`、`DebugViewState`、`DebugViewRecipe`）由独立 CMake 选项
  `ULRE_ENABLE_DEBUG_VIEW` 控制（默认 `ON`，宏默认值见 `inc/hgl/common/BuildFeatures.h`），
  与 `ULRE_ENABLE_DEBUG_BRIDGE` 解耦：Bridge 关闭时调试视图仍可用（blit 直显主目标，
  无捕获排队）；Debug View 关闭而 Bridge 开启时，`set_debug_view` / `get_debug_view` /
  `set_offscreen_debug_view` 返回 `{"valid":false,"error":"debug_view_disabled"}`。
  开关口径详见[日志分类与 DEBUG 通道开关](debug-log-channels.md)。
- `set_debug_view` 现在按需请求独立离屏 Pass，复用主帧 GPU 剔除结果，
  不覆盖作者配方或主目标。`get_debug_view` 返回最近提交的模式、`target_id`、
  `policy`（`partial` 默认 / `strict`）、`complete`、`skipped_batches`、
  `skipped_items` 与 `skipped_reasons`；失败时返回稳定错误码 `error` 与具体
  `error_detail`（`last_error`/`last_error_detail` 保留最近失败证据）。开启请求
  并不意味着本帧已成功。状态还包含 `wire_raster_available` 与 `wire_raster_reason`，
  反映最近处理的主设备是否满足 `Wireframe` 的真实光栅能力。关闭后注销目标并释放资源。
  开关是进程级，状态只反映最近处理的世界，不是世界选择接口；各世界的目标分别注册，
  多世界不能把全局状态当成指定世界的状态。环境变量 `ULRE_DEBUG_VIEW_POLICY=strict|partial`
  可设置初始策略；JSON-RPC `set_debug_view`/`set_offscreen_debug_view` 也接受可选
  `policy` 字段。
  启用期间每帧等待设备空闲后复用离屏附件，适合诊断而非性能测量；关闭会释放目标和附件，
  已创建的 shader、pipeline 和 render pass 由现有管理器缓存至其生命周期结束。
- 支持范围是带 PBRSurface 行、Normal 和 TexCoord 的 GPU-driven `StandardOpaque`
  场景批次及标准或 reversed-Z 活动相机；Position RT 还要求设备支持 RGBA32F
  颜色附件与 transfer-source 用途，否则状态明确报告 `position_format_unavailable`
  或目标创建错误，不会降级为量化颜色。标准材质的 alpha test 复用主场景的
  PBRSurface 行 alpha、opacity_mask、顶点/实例颜色 alpha、阈值及采样路径。
  不支持的 Scene 内容（dither、混合、非标准 domain、非三角形、自定义顶点配置/
  表面模块/采样器/宏等）按策略处理：
  - **Partial（默认）**：跳过不支持的 Scene 批次并继续绘制可用批次，状态
    `complete=false`，累计 `skipped_batches`、`skipped_items` 和按原因聚合的
    `skipped_reasons`；不改写作者配方。跳过的不透明几何不提供深度遮挡，结果
    不得当作完整属性图。
  - **Strict**：任意不支持的 Scene 批次使整次视图失败，返回
    `error=unsupported_scene_batch` 与 `error_detail=<原因>`，不执行 blit。
  - 视图级/内部错误（相机、目标创建、设备等待、管线/程序构建失败等）两种策略下
    都整帧失败；若没有任何可支持批次，返回 `no_supported_scene_batches`，不绘制、
    不清空主画面。
  非 Scene 层不会被绘制进 Debug View 离屏目标，纯 `Sky` 域批次会被有意排除。
  2D/UI2D、Text、Line、Gizmo 与 Overlay 不进入 `DebugAttribute`；当非 `CullIdentity`
  调试视图成功 blit 时，引擎会在显示后重放这些原有辅助层到主交换链，使屏上仍保留
  原有 2D/Text/Line，而 Debug View 离屏目标与抓帧仍只包含 Scene 调试内容。
  因此 Debug View 目标/抓帧的 mask 不代表天空、UI 或所有场景内容；主交换链最终
  颜色则包含保留的辅助层。`CullIdentity` 不 blit，主帧保持原样。
  `world_normal` 是变换并插值后的顶点
  世界法线（不含法线贴图，并非必然等于三角形面法线）；`shading_normal` 使用
  StandardOpaque 主着色器相同的 normal 纹理、normal_scale、UV 导数切线基与解码，
  无法线贴图时等于未扰动法线。它仅支持三角形。两者以 RGB 的 [0,1] 编码 [-1,1]，
  捕获清单 `normal.source` 分别为 `interpolated_vertex` 和 `standard_opaque_shading`。
  顶点色流仅支持已绑定的 `VF_V4F`；其他格式或缺失缓冲的声明会被拒绝。
  `meshlet`（`DebugViewMode::MeshletID`）按网格阶段的 Meshlet descriptor row 对
  256 色调色板取模着色；ID 是跨几何体的 descriptor row，而非模型局部编号。
  此模式要求模型已由 `GLTFConvert --meshlet` 离线烘焙，不会在运行时生成 Meshlet。
  非 Meshlet 的直发几何无法提供 descriptor row，改用「同几何体同色 + 1px 棋盘格」
  标记，因此该模式一眼可辨「这块几何没走 Meshlet」。
  `geometry_id`（`DebugViewMode::GeometryID`）按 `MeshDrawParams` 行号（即几何体
  身份）着色，Meshlet 与直发两条路径使用同一 ID 空间 ⇒ 同一块几何在两条路径上
  颜色一致，且没有棋盘格标记。要回答「这是哪块几何」用它，要回答「它有没有走
  Meshlet」用 `meshlet`。
  `wireframe`（`DebugViewMode::Wireframe`）是独立的真实光栅线框模式：在调试管线
  配置副本上设置 `wireframe=true`、`line_width=1.0`，通过 `VK_POLYGON_MODE_LINE`
  光栅化三角形边线，片元输出固定白色 `vec4(1,1,1,1)`（RGBA8 目标）。它不做实体
  深度预通道：沿用原批次 cull/depth 状态，三角形内部不写深度，因此是透视（x-ray）
  边线，不保证隐藏线剔除，共享边可能被相邻三角形各光栅化一次；深度抓帧只代表被
  画出的线片元/清屏，不能当作完整表面深度。第一版固定 1px，不依赖 `wideLines`。
  该模式依赖逻辑设备已启用 `fillModeNonSolid` 且取得动态 `vkCmdSetPolygonModeEXT`
  入口；不可用时视图失败为 `error=wireframe_raster_unavailable`，`error_detail` 为
  `fill_mode_non_solid_unavailable` 或 `polygon_mode_dynamic_unavailable`，不绘制、
  不 blit、不破坏主帧。  `wireframe` 仍只接受既有支持的 Scene 批次范围，输入批次的 alpha test 覆盖判定
  沿用主场景 alpha 语义；不支持的 Scene 批次继续按
  Partial/Strict 处理，2D/Text/Line 等辅助层不进入调试目标，成功 blit 后仍保留在
  主交换链上。
  GPU 模型模板的每个 Shading Group 复用其材质运行行和顶点格式参与调试绘制；
  该视图仍是独立离屏目标，不替换主场景颜色。
  `Alt+1` 请求关闭调试视图，`Alt+2` 请求 `geometry_id`；其余模式同样绑在
  `Alt+数字` 上（主键盘与小键盘等价），全部按组合键上升沿触发：

  | 键 | 模式 | 显示内容 |
  |---|---|---|
  | `Alt+1` | `off` | 关闭调试视图，正常渲染 |
  | `Alt+2` | `geometry_id` | 每块几何一种颜色，Meshlet 与直发路径同 ID 同色 |
  | `Alt+3` | `meshlet` | Meshlet descriptor row 调色板；直发几何加 1px 棋盘格 |
  | `Alt+4` | `world_normal` | 变换后的插值顶点世界法线（不含法线贴图） |
  | `Alt+5` | `shading_normal` | 与主着色器一致、含法线贴图扰动的法线 |
  | `Alt+6` | `base_color` | 材质基础色（含顶点色/实例色调制） |
  | `Alt+7` | `surface` | 生效的 PBR 参数 `vec3(roughness, metallic, ao)` |
  | `Alt+8` | `uv0` | 第一套 UV |
  | `Alt+9` | `world_position` | 世界坐标（RGBA32F 目标） |
  | `Alt+0` | `cull_identity` | 剔除身份图（track / 实例编号打包，RGBA32_UINT） |

  `emissive` 有意**不**占快捷键：它只有 `tex_emissive` 一个数据来源，而仓库里仅
  DamagedHelmet 绑定了这张贴图，按下去在绝大多数示例中是全黑。需要时走 MCP
  `set_debug_view emissive` 或环境变量 `ULRE_DEBUG_VIEW=emissive`。
  `wireframe` 同样**不**占 `Alt+数字` 槽位（10 个槽位已全部占用），通过 MCP
  `set_debug_view wireframe`、环境变量 `ULRE_DEBUG_VIEW=wireframe` 或
  `DebugViewController::RequestMode(DebugViewMode::Wireframe)` 请求。其支持矩阵与
  普通属性模式相同（仅 `StandardOpaque` Scene 批次），另外要求设备光栅能力，详见
  上述 Wireframe 条目与 `wire_raster_available`/`wire_raster_reason` 状态字段。

  键位表在 `src/ecs/support/debug/ViewModeSystem.cpp::kAltBindings`，未绑键清单是
  `ViewModeSystem::kUnboundModeMask`，两者由 `static_assert` 要求「恰好覆盖全部
  `DebugViewMode` 且互不重叠」⇒ 新增模式若不表态（补键位或登记不绑）就编译不过，
  一个模式也不会被绑到两个槽位。同一帧按住多个数字键时只认表中靠前的那个。
  查看离屏结果仍需通过 DebugBridge 的抓帧接口；
  Bridge 关闭（`ULRE_ENABLE_DEBUG_BRIDGE=OFF`）时视图改为 blit 直显主目标，可屏幕观察。
  dither 不使用时间或随机帧种子，主帧和调试帧复用同一批次、相机及帧槽。
  Intel Arc 140T（驱动 101.9175）的同帧探针发现 519 个深度像素不同；
  2364 个双方共同覆盖像素的量化 alpha 全部相同，其中 261 个量化阈值不同。
  即使源码公式相同，独立 shader 上下文也不能保证阈值相同；尚不能确定差异是
  `dot`、`sin`、融合运算还是驱动优化的哪一环。实验性 `precise` 在该设备消除了
  观察到的差异，却改变了主帧 473 个深度像素，不满足保持主帧不变的要求，也不能
  证明跨设备一致。因此在有不改变主帧的可靠复用途径前保持拒绝。
  定位探针在临时构建中移除 dither 的两处拒绝，在同帧读取主/调试深度，再分别输出
  量化的 `EvalAlpha` 与 `HGLDitherThreshold`；主路径保留两次 alpha 判定。
  仅输出这些值而移除原材质计算时阈值相同，保留各自的材质计算时出现上述差异，
  因此不能把这个问题简化为帧槽、时序或材质 alpha 不同。探针未纳入正式构建。
  复用最终深度也不足以恢复覆盖归属：两个重叠片元 A、B 深度相等，A 通过 dither、
  B 被丢弃时，深度只保留 A 的值；调试 pass 用 `EQUAL` 且不重算 dither 会让 B
  也通过，并可能输出 B 的属性。这个反例同样适用于同一实例桶内的重叠图元；
  最终颜色或二值 mask 也不包含获胜图元/实例的身份。一般场景中，方案必须能确定
  每个样本最终获胜片元及其属性，并保持主帧深度/遮罩写入的可见性和顺序。
  例如在主绘制中额外输出调试属性可以共享实际片元结果，但当前主 shader 只有一个
  颜色输出；增加输出会改变 shader/管线的编译上下文，尚不能保证主帧不变。复用同一
  主管线只能得到原颜色，不能读取其内部的 dither 判定或法线；仅共享源码或 SPIR-V
  片段、重新编译管线也不能证明驱动生成的运算与主管线相同。
  当前图像和管线为单采样且关闭 alpha-to-coverage；这些结论不构成 MSAA 支持。
  若以后支持 MSAA，必须逐样本保留覆盖及获胜身份，匹配样本位置、sample mask、
  shading/alpha-to-coverage 和 resolve 语义，不能仅比较 resolve 后的像素深度。
  主深度当前只具备深度附件用途，`TRANSFER_SRC` 仅在 DebugBridge 开启且格式支持时
  添加，并未声明采样用途。复用或复制它还需在同一提交中正确屏障主 pass 的
  early/late depth writes 到后续 transfer 或 depth read、匹配图像布局与 depth/stencil
  aspect，并在后续捕获及帧槽重用前恢复依赖；录制时的 `WaitIdle` 不会同步尚未提交的
  当前命令。现有 `BeginRendering(load_depth)` 的源依赖按 shader read 设置，不能直接
  作为主深度写入后的同步证明。以上条件尚未实现或证明，因此继续 fail closed。
  `base_color` 为材质行乘基础色贴图，不包含顶点色；
  `surface` 为 roughness/metallic/AO，`emissive` 为自发光贴图，`uv0` 为 UV 小数部分。
  这些属性通道仍为 RGBA8，会量化并截断到 [0,1]，不是 HDR 或原始浮点数据。
  `world_position` 使用 RGBA32F，RGB 是 shader 的世界位置，alpha 为 0/1 有效像素 mask；
  元数据声明 IEEE-754 binary32、绝对世界坐标、Z-up 与零原点。当前变换路径没有启用
  camera-relative L2W 偏移；Position RT 与深度反投影均使用同帧矩阵和坐标语义。
  Float32 格式不代表固定物理误差，结果必须依据实际距离和交叉验证误差解读。
- `analyze_capture` 可读取 v1 清单进行亮度、R32F 深度及采样位置反投影；颜色空间未知时必须
  显式指定，深度统计使用清单中的实际清屏值；分析器按清单行跨度处理行填充。数值分析结果
  附带 `ulre.analysis.v1` 算法、参数、输入 capture ID、样本范围及限制信息。
  当前分析器限制单图最多 2,097,152 像素和 64 MiB，超限返回错误。
  Debug View 的颜色 alpha 为二值有效像素 mask；普通交换链没有 mask，
  统计包含背景，因此不能直接作为完整回归基线。
  交换链深度清单的 `clear_depth` 来自该帧实际的完整附件清屏；若最后一次 pass 加载
  现有深度或无法确定完整清屏，记录 null，分析器不会从 reversed-Z 猜测清屏值。
  清单反投影要求同帧绝对世界相机；由于相机快照只覆盖 primitive collect、
  未证明所有深度写入者使用同一相机，普通深度必须显式设置 `allow_unverified_depth_producers`。
  对 Debug View 使用一次 `color_depth` 请求，以返回的深度清单作为 `metadata_path`，
  颜色清单作为 `mask_metadata_path`；分析器验证 group、目标、帧、相机和 viewport，
  用同帧 alpha 排除背景，且不以清屏深度排除有效几何。
  手动反投影工具仍要求调用方传入同帧 inverse VP，不隐式获取最新相机。
  `world_position_rt` 分析直接 RT 的有效坐标范围；`position_crosscheck` 使用同一
  `color_depth` 请求的两个清单，逐样本比较 RGBA32F 坐标与反投影坐标，报告绝对误差
  及按采样相机距离三等分的 near/middle/far 误差分布。分组按本次样本等量划分，不是
  固定距离或 pass/fail 容差；一次最多比较 262,144 个采样点，超限需增大 sample_step。
- `analyze_shadow_semantics` 将显式标记为 shadow-map depth 的非清屏比例命名为
  投射物投影覆盖；它不是屏幕受影比例。只有真实同帧 receiver shadow factor/mask
  才能计算屏幕受影比例，目前没有这类生产附件，所以返回 unavailable。级联、PCF、
  bias 和 receiver mask 前提若未记录会保持未知。
- `compare_captures` 检查颜色附件的格式、尺寸、viewport 和相机矩阵，并在编码通道
  空间比较；它尚不验证清单设备身份，也缺少场景身份，必须显式允许未验证上下文。Debug View 的颜色误差、
  MAE/RMSE/PSNR、SSIM 和差异连通区域只使用两个有效 mask 的交集；mask 对称差异另行
  统计，不会被并入像素差。交换链比较包含整帧；均不能替代黄金基线。

`ULRE_DEBUG.toml` 中的 `debugbridge` 控制命名管道；诊断功能应显式启用。
SSIM 仅按下文固定窗口算法解释；当前没有可用的屏幕阴影受影比例。不要将其他未实现接口
描述为已支持。Position RT 是按需能力，
须遵守上述格式、相机、材质与 mask 前提。
管道按单次写入的一条消息接收请求，当前请求上限为 4095 字节；方法和参数按
JSON 字段匹配，响应保留请求 ID。桥接线程的连接与 I/O 可在停机时取消。

## 补强目标

引擎渲染线程负责资源注册、抓取时序和数据回读；桥线程解析请求并投递命令，
不直接持有跨线程的 Vulkan 资源。MCP 接收结构化元数据及文件引用，再在本地分析。
默认禁用诊断，不分配额外目标、不增加调试绘制或回读。

### 请求与生命周期

目标协议通过稳定资源 ID 发起抓取并返回唯一 request ID，状态为 `queued`、
`capturing`、`succeeded`、`failed` 或 `cancelled`。每个结果与请求和帧绑定，
失败需保留原因，禁止用旧结果代替新结果。队列容量、超时、资源失效与关闭行为
须明确。交换链颜色仅可在 acquire 后、present 前的合法窗口读取。

现有读取最近结果的旧接口在迁移期间保留，但必须明确标注其不会触发抓帧。
命名管道仅面向本机、显式启用，限制消息大小，正确解析 JSON-RPC 字段、转义与 ID。

### Capture v1 元数据

当前 Windows 交换链抓取先写临时原始数据与 JSON，再依次发布原始文件和清单，
只有两者均完成后请求才进入 `succeeded`；状态返回绝对路径。清单中的 `data_file`
相对于清单目录，原始数据不包含行头。清单目前包括请求、目标、帧、尺寸、VkFormat、
编码、行跨度、字节数、aspect、viewport 和 primitive-collect 相机；颜色空间未知时
明确标为 `unknown`，mask 不可用时标为 `unavailable`。

例如：`capture_frame({"target_id":1,"attachment":"depth"})` 返回 request ID；
随后 `get_capture_status({"request_id":1})` 在成功时提供 `dump_path` 和
`metadata_path`；`analyze_capture({"metadata_path":"<绝对路径>","operation":"depth"})`
读取清单和数据。不同请求即使连续发出也可能捕获不同帧。

目标契约还需包括 schema 版本、capture/request/frame ID、目标及 pass、相机标识、
附件类型、尺寸、VkFormat、像素布局和数值类型、颜色空间、行跨度、字节序、实际
字节数、采样数、mip/层、编码和有效像素 mask。深度附件还需声明清屏值、深度范围、
viewport、reversed-Z、矩阵布局和同帧 VP/inverse VP；相机相对坐标还需明确原点。
未知格式、损坏文件及缺失必需字段必须显式拒绝，不能猜测布局。

### 捕获组：同帧多附件（MRT）

一次组请求是一个事务：`capture_frame({"target_id":N,"attachments":[...]})` 只用一个
request ID、绑定一个 frame ID，产出至多 9 个成员文件和**一份组清单**
（`ulre.capture_group.v1`，文件名 `group_<微秒时间戳>_<request_id>.json`）。
组身份 `capture_group_id` 取不含扩展名的 `group_<微秒时间戳>_<request_id>`，在成员清单、
组清单与 `get_capture_status` 结果三处逐字相等；同帧关系只由组清单发布，成员清单不自行声明。

附件能力是**按目标逐附件声明的真值**，不是格式表推断。`DebugViewPass::CreateTarget` 在创建
调试视图目标时声明该模式实际存在的附件（例如仅 `world_position` 模式拥有 `color1`），
因此对调试视图请求真实存在的多附件可以成功；交换链目标刻意不做逐附件声明，对其发起组请求
得到 `attachment_capability_undeclared`，避免把未验证的 MRT 组合当成受支持能力。
校验顺序为 `invalid_timeout` → `invalid_attachment_list` → `empty_group` →
`too_many_attachments` → `unknown_target` → `attachment_capability_undeclared` →
`attachment_out_of_range` → `duplicate_attachment` → `capture_size_limit`；
`attachments` 与 `attachment` 互斥，同时给出报 `ambiguous_attachment_selector`。

任一成员失败则整组进入 `failed`（all-or-nothing 判定），已落盘文件保留用于诊断；
`cancel_capture` 只在组进入帧内发布前有效，之后返回 `request_not_queued_or_unknown`
且事务按原状态收敛，仍须 `release_capture` 释放状态槽。设置调试视图后目标在下一个渲染帧
才注册且 target ID 会递增，消费方应轮询 `list_capture_targets` 而不是假定即时可见。

`get_capture_group({"request_id":N})` 按 request ID 读取组清单；旧的 `color_depth`
是双附件配对而非组事务，对它回报 `unknown_group`。离线分析用
`analyze_capture_group({"metadata_path":"<组清单路径>"})`：逐成员分析并交叉校验尺寸、
frame ID、world 上下文与组身份一致，成员序号唯一，且至少一个 color 与一个 depth；
深度统计与 color/depth 交叉校验只在同组成员之间进行。两条路径（组与 `color_depth`）
在同一帧的产物字节级等价，已被端到端验收互验。

### 独立 Debug Override Pass

按需插入独立离屏 Pass，复用主场景的几何、实例、变换和剔除结果，不修改作者配方。
当前支持范围和限制如上；dither 覆盖尚未实现。
不支持的场景批次不会被静默当成有效结果。关闭后不改变主帧或作者状态。

#### 两阶段主帧与 CullIdentity 隔离

`DebugViewPass::Record` 在 `RenderSystemCore::EndFrame` 中、主 Pass 之后于同一
命令缓冲内录制：它使用独立的离屏颜色/深度附件，`BlitToSwapchain` 只覆盖颜色，
**不写主深度**，因此不会破坏两阶段主帧的 Early/Late 深度链。

部件历史（`PartHistoryVisibilityBuffer`）只由**真正执行了两阶段剔除链路的
主交换链帧**发布。`CullIdentity` 是唯一例外：它在主帧 GPU gather 阶段打开
`kModelExpansionFlagCullBypass`，此时部件集合是"全可见"，不是剔除产物；
该帧只失效历史（`GPUCullSystem::ShouldPublishPartHistory` 返回 false），
避免污染下一帧的历史门控与零世代/饥饿审计。

| 模式 | 主帧时机 | 离屏目标 | 发布部件历史 | 说明 |
|---|---|---|---|---|
| `Off` | 不插入 | — | 是 | 正常两阶段主帧 |
| `WorldNormal` / `ShadingNormal` / `BaseColor` / `Surface` / `Emissive` / `UV0` / `WorldPosition` | 主 Pass 后 | 自有离屏 RT | 是 | 复用主帧 GPU 剔除结果；Position RT 为 RGBA32F |
| `MeshletID` | 主 Pass 后 | 自有离屏 RT | 是 | 需 `GLTFConvert --meshlet` 离线资产 |
| `CullIdentity` | 主帧 gather 旁路 | RGBA32U 离屏 RT | **否（只失效）** | 仅未剔除的 Opaque Meshlet；alpha-test/透明不支持 |

有限帧自动验收：示例支持 `CB_DEBUG_VIEW=<mode>`，配合 `CB_FRAMES=N` 和
`ULRE_HZB_MODE=two_phase` 可在无人值守下请求一次离屏视图；非法模式名直接
报错退出。验收入口只覆盖支持矩阵内的模式，缺失 GPU 能力或批次不支持时
必须报告原因，不得作为通过。

### 世界坐标与阴影

默认通过同帧深度和 inverse VP 反投影；可按需输出 RGBA32F Position RT 并交叉验证。
像素中心依据捕获中的 viewport 原点、尺寸与深度范围转换为 Vulkan ZO NDC：

`u=(px+0.5-vx)/vw; v=(py+0.5-vy)/vh; ndc=(2u-1, 2v-1, (depth-min_depth)/(max_depth-min_depth), 1)`

正高度 viewport 的 Y 方向按 Vulkan framebuffer 映射处理；inverse VP 按列主序计算，
并执行齐次除法。清屏深度、viewport 外、非有限深度和不可除的齐次坐标会被过滤；
使用同帧有效像素 mask 时，深度恰好等于清屏值仍可代表有效几何。标准 Z/reversed-Z
依赖同帧 VP/inverse VP 与已记录 clear depth。当前坐标为绝对世界、RH、Z-up，camera-relative
原点偏移没有启用；未来启用时必须写入实际原点后才能恢复绝对坐标。误差只报告实测值，
受 float 表示、着色器插值、深度格式、距离和投影共同影响，不设固定物理阈值。

阴影贴图的非清屏比例只表示**投射物在光源投影中的覆盖**，不是屏幕上的受影比例。
后者需要真实的同帧接收者 shadow factor/mask，并注明级联、PCF 和 bias；当前生产路径
没有该附件，`analyze_shadow_semantics` 因此将 screen shadow ratio 报为 unavailable。

### 量化分析与比较

只解码明确支持且验证过的格式，考虑通道顺序、行跨度及颜色传递函数。亮度在声明的
线性颜色空间计算，sRGB 输入先线性化；NaN/Inf 单独计数并从有限值统计中排除。法线
统计仅覆盖有效像素；RGBA32F 的 XYZ 按有符号法线读取，RGBA8/10-bit 则按 UNORM
映射到 [-1,1]。Z 分布只是轴分布，不是朝向或正反面判断；缺少逐像素视线向量时不会
作正反面结论。粗糙度或金属度为 0 或 1 可能是正常材质值，端点占比仅是描述统计。
深度结果分别列出有效范围、NaN/Inf、超范围、清屏和非清屏比例；比例附有 mask/full-frame
分母说明，mask 支持时清屏值仍可属于有效几何。

帧对比以兼容的尺寸、格式、颜色空间、viewport 和相机为前提；场景/设备身份未验证时必须
显式 opt-in，结果标记 `opted_in_unverified`。MAE/RMSE 按有效交集中的 RGB 全通道样本
计算，并同时列出各通道值；PSNR 峰值为声明的 `signal_peak`（元数据色彩图像为 1）。
阈值比较的是编码通道的归一化值，严格使用任一 RGB 通道误差大于阈值的像素判定。
完全相等时 `psnr: null` 且 `psnr_infinite: true`，确保 JSON 合法。

SSIM 定义为 8×8 不重叠方窗；边缘窗口可小于 8×8，mask 交集外像素排除；每个窗口使用
总体方差/协方差及 `C1=(0.01×peak)^2`、`C2=(0.03×peak)^2`，逐 RGB 通道算 SSIM 后
等权平均，并按窗口内有效像素数加权为全图值。该 SSIM 在编码通道空间，不是感知色差指标。
差异区域只对交集 mask 内、超过阈值的像素做 4 邻接连通分析，图像最多 262,144 像素，
最多返回面积最大的 64 个区域，其余以 `regions_truncated` 标记；超过组件分析像素上限时
该项明确标记 unavailable，不影响其他差异指标。覆盖变化单独报告为 mask 对称差及 IoU。
热图采用唯一临时文件，覆盖变化用 255、通道差异用 1–254。分析输入单个文件上限为
64 MiB、图像上限为 2,097,152 像素；SSIM 和组件分析无需额外第三方库。

## 回归与验收目标

固定场景应包含已知相机、几何、法线、材质、遮罩与阴影，并固定时间、随机种子、
分辨率、预热与捕获帧。基线绑定场景版本、设备和驱动类别、格式及算法版本：
同环境可严格比较；跨环境使用显式容差；不存在匹配基线时返回 `not_covered`。
基线只能显式创建或更新，比较不得自动覆盖。

`RenderDiagnosticsFixture` 固定 640×360、未动画的几何和材质、相机、1/60 秒时间步、
主光与单级联 CSM；首次预热 120 帧，选择 Debug View 后再预热 120 帧，在第 241 帧
响应抓取。夹具冻结在预热点直到请求到达；该常规场景不包含 alpha test，屏幕受影因子
不可用。该夹具没有引入随机场景输入。

Windows 上先构建 `RenderDiagnosticsFixture`，然后用以下命令显式建基线并比较：

```powershell
python tools\ulre-mcp-server\render_regression.py create --baseline C:\runs\normal.json --output-dir C:\runs\create --exe D:\ULRE\build\out\Windows_64_Debug\RenderDiagnosticsFixture.exe --mode world_normal
python tools\ulre-mcp-server\render_regression.py compare --baseline C:\runs\normal.json --output-dir C:\runs\compare --exe D:\ULRE\build\out\Windows_64_Debug\RenderDiagnosticsFixture.exe --mode world_normal
python tools\ulre-mcp-server\render_regression.py create --baseline C:\runs\shadow.json --output-dir C:\runs\shadow-create --exe D:\ULRE\build\out\Windows_64_Debug\RenderDiagnosticsFixture.exe --mode shadow_caster
python tools\ulre-mcp-server\render_regression.py compare --baseline C:\runs\shadow.json --output-dir C:\runs\shadow-fault --exe D:\ULRE\build\out\Windows_64_Debug\RenderDiagnosticsFixture.exe --mode shadow_caster --inject-fault shadow_caster
```

使用 `update` 明确更新已有基线；`create` 拒绝覆盖，`compare` 不修改基线。
输出 JSON 的状态为 `PASS`、`FAIL` 或 `NOT_COVERED`，进程退出码分别为 0、1、2。
结果包含捕获清单和热图路径；新基线清单绑定场景版本、固定帧配置及输入内容哈希、
实际设备/驱动、捕获格式与颜色空间、capture schema 和分析算法。相同设备及驱动
严格逐字节比较；跨设备/驱动默认 `NOT_COVERED`，仅同厂商、设备类型和 driver ID
且显式指定 `--cross-device-tolerance` 时按声明的编码通道容差比较，mask 差异仍失败。
容差须由使用者依据目标设备实测选定，不代表已认证的跨设备范围。
`--inject-fault camera|normal|material|coverage|shadow_caster` 仅用于 compare 负向运行；
normal 需 `world_normal` 模式，material 需 `surface` 模式。
夹具对有效法线的非零和长度、固定平面与立方体顶面中心投影像素的已知 +Z 法线方向、
surface 的 metallic 均值执行数值检查；
`world_position` 输出同帧反投影数值（夹具采样最大误差限 0.002 世界单位），
并支持 RGBA32F 位置基线比较：同设备逐字节严格
比较，跨设备显式容差的单位是世界坐标单位，mask 不一致始终失败。
`shadow_caster` 模式显式托管第 0 级 CSM 深度目标，在第 121 次该目标提交抓取
1024×1024 深度；`shadow_caster` 故障把唯一动态投射物改为静态，检查非清屏投射覆盖变化。
阴影比较输出的覆盖只是投射物在贴图中的覆盖，不是屏幕受影比例；此离屏清单不记录光相机，
深度约定依据固定夹具的 reversed-Z 契约，不适用于任意离屏目标。
原始 `compare_captures` 仍是显式接受未验证上下文的图像比较，不能替代基线工具。
完整 BasicLitMeshes MCP 调用顺序见 `.ai/skills/SKILL_RENDER_DIAGNOSTICS.md`。

同帧覆盖测试使用单独的临时场景和成对请求，逐像素比较主深度、调试深度及
颜色/Position alpha，检查 alpha-test 镂空、确认同桶多实例、非白顶点和实例 alpha、
法线贴图、有无贴图、缺顶点法线、
dither 拒绝、主颜色和关闭行为。它不更改基线，必须在管道未被其他引擎占用时运行：

```powershell
$env:ULRE_COVERAGE_FIXTURE_EXE = "D:\ULRE\build\out\Windows_64_Debug\RenderDiagnosticsFixture.exe"
$env:ULRE_COVERAGE_ARTIFACT_DIR = "C:\runs"
python -m unittest discover -s tools\ulre-mcp-server -p test_debug_coverage.py -v
```

验收需覆盖已知像素的合成单元测试、协议错误和并发、实际 Vulkan 抓帧及 validation、
模式切换和资源生命周期、固定场景端到端与故障注入。GPU 不可用或某项能力未支持
应报告原因，不得作为通过。

坐标约定始终为 Vulkan、右手、Z-up、ZO；正高度 viewport 下投影 X 不翻转、Y 翻转。
引擎新增代码遵循 HGL 类型、内存及日志规范。

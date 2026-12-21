# MRT 边台账与测试夹具设计（A3 / A4）

批次 A 第 3、4 项。基线 `6c25ceac8`。
本档把 `doc/resource-sync-range-model.md` §11 的四态台账**下沉到边粒度**，
并按设计文档 §4 的要求补上两项此前没有登记的信息：**谁发 barrier**、**谁读完成态**。

四态（沿用 §11 定义，不跨态升级）：

| 态 | 含义 |
|---|---|
| `automatic` | barrier 由 `SyncPlanBuilder` 产出，布局事实由 `PublishCommittedState` 回写 |
| `legacy` | barrier 由人工路径（`ApplyPassResources` / `VKCommandBufferRender`）发出 |
| `external` | 同步发生在引擎命令流之外（独立 submit / `vkQueueWaitIdle` / 宿主 API） |
| `unknown` | 无证据。**不得**当作 `legacy`，也不得当作"已覆盖" |

---

## 1. 主帧边台账

| ID | 边（源 → 汇） | 态 | 发 barrier 的位置 | 完成态读者 | 证据 |
|---|---|---|---|---|---|
| M-01 | acquire swapchain → 首 pass 写颜色 | `legacy` | `VKCommandBufferRender::BeginRenderPass` 前置转换 | 无（下一 pass 靠 barrier） | `WorldRenderRunner.cpp:475-485` |
| M-02 | 颜色附件 UNDEFINED→COLOR_ATTACHMENT | `automatic`（`VkSyncAuto` 开时）/ `legacy`（默认） | `ApplyAutomaticBarriers` 或 `ApplyPassResources` | `attachment_states`（committed 层） | `FramePassScheduler.cpp:1336-1339,1704-1714` |
| M-03 | 颜色附件 COLOR→SHADER_READ（跨 pass 采样） | 同 M-02 | 同上 | 同上 | `WorldRenderRunner.cpp:58-115` |
| M-04 | 深度附件 ATTACH↔READ_ONLY（two-phase 4 次） | 同 M-02 | 同上 | 同上 | `WorldRenderRunner.cpp:933-960` |
| M-05 | cull compute 写 → draw 读（indirect buffer） | `legacy` | `ApplyPassResources` buffer 分支（auto 不接管非 HZB buffer） | 无跨帧（每帧 discard） | `FramePassScheduler.cpp:1400-1403` 注释 |
| M-06 | HZBEarly 写 → MainLateCull 读（同帧） | `automatic` | `DeclareShadowBufferRead` + 计划 | `buffer_frame_states` | `WorldRenderRunner.cpp:856-877` |
| M-07 | HZBFinal 写(N) → HZBEarly 读(N+1)（跨帧） | `automatic` | 同上 + `NoteBufferFinalLayout` | committed/pending 双层 | `FramePassScheduler.h` `BufferFrameState`；range-model §10.2 |
| M-08 | 末 pass → PRESENT_SRC | `legacy` | `cmd->TransitionSwapchainToPresent` | `SubmitFrameToRenderTarget` 结果 | `FramePassScheduler.cpp:1716-1735` |
| M-09 | 提交 → 下一帧 `WaitFence` | `external` | fence（`vkQueueSubmit2` 携带） | CPU | `VKQueue.cpp:335`；`VKRenderTarget.h:121-122` |
| M-10 | shader 采样器隐式读（纹理/bindless） | `unknown` | 无人声明 | 无人 | range-model §7.5 |

## 2. 离屏 / 子 pass 边台账

| ID | 边 | 态 | 说明 | 证据 |
|---|---|---|---|---|
| O-01 | 主帧在途 → 子 pass 写同一资源 | `external`（车道） | `SetSubmitWaits(main_lane, main_value)` | `WorldRenderRunner.cpp:1037-1062` |
| O-02 | 子 pass CPU 侧 `WaitFence` | `external` | 阻塞 CPU，不产生 GPU 依赖 | `:1065-1067` |
| O-03 | 子 pass 内附件布局 | `automatic`/`legacy` | 与 M-02 同机制（`initial_layout` 取 `texture->GetImageLayout()`） | `:58-115` |
| O-04 | 子 pass 结束 → 目标收尾布局 | `legacy` | offscreen 收尾 `SHADER_READ_ONLY` | `VKOffscreenRenderTarget.h` |
| O-05 | CSM 级联之间的同资源复用 | `legacy` | 每个级联独立 `RenderTo`，靠 target 隔离 | `MainLightShadowSystem.cpp:328,360` |

## 3. 捕获边台账（批次 D 的主战场）

| ID | 边 | 态 | 问题 | 证据 |
|---|---|---|---|---|
| C-01 | 附件终态 → readback cmd | `legacy` | 由布局**反推**前态（`MakeBarrierStage`），不是声明 | `VKTextureReadback.cpp:29,149` |
| C-02 | readback submit → CPU 取数据 | `external` | `vkQueueWaitIdle`（全队列）+ `vkWaitForFences(UINT64_MAX)` | `:154,234` |
| C-03 | 捕获时机门 | `legacy` | submitted ∧ opt-in ∧ managed_pass ∧ 同队列 ∧ SHADER_READ_ONLY ∧ frame≠UINT64_MAX | `DebugCaptureQueue.cpp:1103+` |
| C-04 | 帧身份归属 | `unknown` | `SetFrameSource` 进程全局，跨世界/跨目标共享，可能错配 | `:50-56,1137-1143`；`WorldRenderRunner.cpp:521` |
| C-05 | 多附件同帧成组 | `unknown` | 无任何机制；`GetColorCount()<=1` 直接拒绝注册 | `VKOffscreenRenderTarget.h:52-76` |
| C-06 | 捕获容量背压 | `legacy` | `kMaxTargets=16 / kMaxRequests=16 / kMaxCaptureBytes=256MiB` | `DebugCaptureQueue.cpp:24-28` |
| C-07 | 请求生命周期 | `legacy` | 六态 `Empty/Queued/Capturing/Succeeded/Failed/Cancelled` | `inc/hgl/vk/DebugCaptureQueue.h` |

**批次 D/E/F 后的变化**（上表是批次 A 的基线快照，按四态口径不回溯改写）：

| ID | 现况 | 落点 |
|---|---|---|
| C-04 | 帧身份改为**逐目标快照**：注册目标在帧边界记录自己的 `frame_source`，请求结果与清单落 `source_world_id` / `source_frame_serial`；`SetFrameSource` 仍是队列级入口（值为最后设置者），因此跨目标错配已消除，但入口本身未收紧 | `DebugCaptureQueue.cpp:933-945,1565-1566,2085-2088`（批次 D） |
| C-05 | **闭合**：附件能力由所有者逐附件声明，`GetColorCount()<=1` 不再是"能否捕获"的判据；多附件同帧由捕获组事务承载 | `VKOffscreenRenderTarget.h::DeclareDebugCaptureAttachments`、`DebugViewPass.cpp::CreateTarget`、`DebugCaptureQueue.cpp::RequestGroup/ProcessGroup`（批次 D/F） |
| C-06 | 容量上限分两层：成员数 ≤ 9（MCP 与引擎一致），单成员读回 ≤ `kMaxCaptureBytes` 256 MiB；组事务不放宽后者 | `mcp_server.py:CAPTURE_GROUP_MEMBER_LIMIT`、`DebugCaptureQueue.cpp:27,1362` |
| C-06b（新增） | 注册表容量按真实负载重定：`kMaxTargets` 16 → **64**。渲染目标（swapchain/离屏/调试视图）与 `DeviceBuffer` **共用同一张表**，一个示例即可占用 20+ 槽（约 12 个 cull/HZB/诊断缓冲 + 若干离屏目标 + swapchain），旧值启动即耗尽并使缓冲捕获整体不可用。耗尽属容量状态而非用法错误：每进程**首次告警一次**并给出占用构成（目标/缓冲分列），后续注册静默返回 0；`kMaxRequests=16` 与字节预算不变 | `DebugCaptureQueue.cpp:24-27,105-127,1061,1101`、`TestCaptureGroup.cpp` §11 |
| M-09（补充） | `WaitFenceAt(time_out=0)` 明确为**非阻塞轮询**：`VK_TIMEOUT`/`VK_NOT_READY` 是"尚未完成"的正常答复，返回 false 且不告警（旧实现在 `profui`/`perf` 开启时由 `GpuQueryProfiler::IsSubmissionComplete` 每帧刷屏 `[FENCE] WaitFenceAt FAILED res=2 … timeout_ns=0`，掩盖真实硬错误）；带真实超时的等待路径口径不变 | `VKQueue.cpp:133`、`inc/hgl/vk/VKQueue.h:95`、`VKQueryProfiler.cpp:89` |
| C-07 | 六态不变。新增竞态口径：组进入帧内发布后 `cancel_capture` 返回 `request_not_queued_or_unknown`，事务按原状态收敛，槽位仍需 `release_capture` | `doc/ulre-mcp-server-integration.md` §6.6（批次 E/F） |
| C-08（新增） | 同帧关系**唯一发布点**是组清单 `ulre.capture_group.v1`（`group_<us>_<rid>.json`）；成员清单不自行声明同帧。身份 `capture_group_id` 在成员清单、组清单、状态结果三处逐字相等 | `DebugCaptureQueue.cpp::MakeGroupManifest`、`capture_manifest.py::load_group_manifest`（批次 D/E/F） |

---

## 4. 回退白名单（批次 C 的唯一入口）

设计文档要求"回退白名单来自已证明的 legacy 边"。据此，**只有下列边允许在 `VkSyncAuto` 开启时保持 legacy**：

```text
M-01  swapchain acquire 前置转换        （external 语义，无声明可依据）
M-05  非 HZB 的 cull/indirect buffer    （每帧 discard，跨帧无事实）
M-08  末 pass → PRESENT_SRC             （present 语义固定）
M-09  fence / 队列完成                  （external，不由计划器负责）
O-01  子 pass 车道等待                  （external）
O-02  子 pass CPU WaitF                 （external，非 GPU 边）
O-05  CSM 级联目标隔离                  （由 target 隔离，不需计划）
C-01..C-03  捕获读回                     （批次 D 自行接管，不进主帧计划）
```

**禁止**进入白名单（必须证明或保持 `unknown` 并显式报错）：

- `M-02/M-03/M-04`：一旦 auto 生效就必须由计划器独占，不允许与 legacy 混发（半接管）。
- `M-10`：采样器隐式读属 `unknown`，**不得**用白名单把它当成"已覆盖"；auto 模式下依赖它的边只能保持整帧回退。

> 白名单不是新增开关，而是把 `BuildAutomaticPlan` 的**输入集合**限制在上面这些之外的资源；
> 任何不在表内、又未被计划器接管的边，都在 `Execute` 阶段判为计划不完整 ⇒ 整帧回退（已有行为，`FramePassScheduler.cpp:1701-1709`）。

---

## 5. 已知缺口（本任务要闭合的）

| 缺口 | 现状 | 批次 |
|---|---|---|
| G1 `ExecutePass` 中途失败无补偿 | 仅 `return false`，未定义"本帧已发出的 barrier 怎么办" | C4 |
| G2 帧内布局读取 | `SetupScheduledTarget` 读 `texture->GetImageLayout()` 当对象事实，非帧快照 | C5 |
| G3 捕获身份无代际 | 只有 `debug_capture_target/frame` | D1 |
| G4 多附件无法成组 | C-05 | D3/D4 |
| G5 帧身份进程全局 | C-04 | D1 |
| G6 `request_id` 为 `uint64`，JSON 超 `2^53` | E1/E3 需类型协调 | E1 |

---

## 6. A4：MRT 测试夹具设计

目标：**用真实提交**证明「多附件捕获 + 同步 + 回退」，而不是新增后处理特性。

### 6.1 拓扑

```mermaid
graph LR
  P["Producer MRT pass<br/>2 color + depth<br/>确定性值写入"] --> S["Optional Sample/Transform<br/>(test_optional_sample)"]
  S --> K["Consumer pass<br/>读 color0/color1/depth"]
  P --> CAP["Capture group<br/>att0 att1 depth"]
  K --> CAP
```

### 6.2 落点

| 部件 | 落点 | 理由 |
|---|---|---|
| 目标创建 | `RenderTargetManager` / `VKOffscreenRenderTarget`（已有 `VkFormat colors[8]`） | 复用既有 RT 创建路径，不新造资源 |
| pass 驱动 | `WorldRenderRunner::RenderTo(TargetPassRequest)` | §4：目标切换/作用域还原已在 guard 收口 |
| 步骤顺序 | 新增 `ExecuteScheduledTestMRTPath`，形态照搬 `ExecuteScheduledTwoPhaseMainFrame` | 与现有受控序列同构，回归面最小 |
| use 声明 | `SetupScheduledTarget` 逐附件 `TrackTexture/UseTexture`；consumer 侧 `SyncAccessIntent::Read` + 精确 `SyncImageSubresource` | 满足"真实 uses"，非事后补账 |
| 着色器 | 新增 example 侧测试 domain shader（producer 写 `vec4(附件序号, 帧序号低 8 位, x, y)`；consumer 简单混合） | 确定性、可判等、无需光照链 |
| 宿主 | `example/Diagnostics/RenderDiagnosticsFixture.cpp` 模式（已含 `RegisterDebugCapture` + `EnableManagedDebugCapture`） | 现成的有界 GPU 宿主，`tools/hzb-acceptance` 同款驱动 |

### 6.3 确定性生产者取值

| 附件 | 格式 | 写入值（像素 (x,y)，帧 f） |
|---|---|---|
| color0 | `R8G8B8A8_UNORM` | `(id=1, f&0xFF, x/W, y/H)` |
| color1 | `R32G32B32A32_SFLOAT` | `(id=2, f, x, y)` |
| depth | `D32_FLOAT` | `linear01(x,y)`（已知渐变，便于 §深度校验） |

理由：三个附件值互不相同且都含附件序号 ⇒ 任何"附件错位/漏抓/串帧"都能在数值上被抓到，
不依赖视觉比对。consumer 输出 `color0.x + color1.x`，期望值恒为 `3`（1+2），一个数即可判链路通。

### 6.4 验收判据（批次 F 引用）

1. `producer_only`（关闭 optional）与 `full_chain` 两种组合各跑 ≥ N 帧，捕获组内三个附件帧号一致。
2. 同帧双模式（auto 开/关）产物可比对，像素哈希一致 ⇒ 证明 auto 未改语义。
3. 故意注入一次 `ExecutePass` 失败 ⇒ 该帧**不得**出现任何捕获记录，且 `SyncTrace` 有明确 `Aborted` 分类（G1 闭合）。
4. Vulkan synchronization validation 层零 hazard（对照 §10.3 已知 legacy hazard 基线 20）。
5. `unknown` 边（M-10）不得被写成 PASS；只能作为受控场景内的事实说明。

### 6.4.1 批次 F 实测落地与覆盖缺口

真实 GPU 端到端结果记在 `doc/resource-sync-mrt-workspace-baseline-2026-12.md` §7
（22 PASS / 0 FAIL / 5 UNKNOWN，连续三轮稳定），驱动脚本
`tools/ulre-mcp-server/gpu_capture_acceptance.py`，离线口径测试
`tools/ulre-mcp-server/test_gpu_acceptance_report.py`。逐条对应 §6.4：

| 判据 | 实机落点 | 态 |
|---|---|---|
| 1 组内帧号一致 | `group_identity_canonical`、`group_pixel_semantics`（`world_position` 调试视图的 `color`/`color1`/`depth` 三附件真实 MRT，数值可判等） | 特定场景通过 |
| 2 同帧双模式可比对 | 以 `group_vs_legacy_parity` 实现：同帧的**组路径**与 **legacy `color_depth`** 产物字节级一致（跨会话复现） | 特定场景通过 |
| 3 注入 `ExecutePass` 失败 | 实机侧覆盖为 `negative_matrix`（选择器/能力/序号/去重等错误口径）与 `cancel_then_release`（终态与槽位收口）；真实失败注入仍需引擎内钩子 | 部分覆盖，其余未证明 |
| 4 synchronization validation 零 hazard | `sync_validation_clean`：`SYNCHRONIZATION` 命中 0；唯一发现为既有 `VUID-vkResetQueryPool-firstQuery-02741`×8（`GPUCullSystem.Cmd[1]`），非本批次引入 | 特定场景通过 |
| 5 `unknown` 边不写成 PASS | 5 项覆盖缺口显式保持 UNKNOWN（下表），未升级 | 遵守 |

**保持 UNKNOWN 的覆盖缺口**（不得当作 PASS，也不得当作"无问题"）：

| 场景 | 原因 |
|---|---|
| `manual_sync_mode_matrix` | §6.4-2 的「auto 开/关双模式」需要**手工同步模式**驱动入口：fixture 只跑自动同步的固定管线，桥接侧没有模式切换/手工屏障注入入口，缺少可判等的确定性场景。按判据 5 保持 UNKNOWN，而非以组捕获通过替代 |
| `scene_pipeline_test_mrt` | `ScenePipelineMode::TestMRT` / `ExecuteScheduledTestMRTPath` 已实现，但没有场景/夹具/环境消费该模式（§6.2 的宿主入口未接线） |
| `color1_and_more_than_two_members` | `AddColor` 只在 `DebugViewPass.cpp:121` 的 `world_position` 分支调用，生产离屏路径暂无 >2 颜色附件的真实生产者 |
| `resize_recreate` | 桥接无 resize 入口，无法在受控会话内触发目标重建后的捕获一致性 |
| `external_ulre_render_provider` | 外部 `ulre-render` 提供方未暴露 `get_capture_group` / `analyze_capture_group`，组工具不可经该入口使用 |

**harness 时序注记**（属判定口径，不是引擎缺陷）：调试视图目标在 `set_debug_view` 之后的
下一个渲染帧才注册且 `target_id` 递增，脚本以有界轮询 `list_capture_targets` 与有界重试处理；
cancel 与帧边界的竞态按「`cancelled` 或已终态」双口径接受并留痕 `path`。

### 6.5 不做

- 不做后处理特性、不做 AMD RPS（设计文档 §10）、不引入 `PhaseSlice::renderTarget`（已删除的历史字段）。
- 不在夹具里改 `example/` 既有行为；新增文件为主，改既有 example 仅限追加受控入口。

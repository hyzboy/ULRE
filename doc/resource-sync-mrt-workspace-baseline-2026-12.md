# MRT 同步与捕获验收：工作区基线（2026-12）

本档是 `doc/fixed-render-path-sync-mrt-plan.md` 批次 A 的第 1 项（A1）产出，
作用是**固定起点**：HEAD、分支、外部脏文件、构建配置、可用测试目标、本会话允许触碰的文件范围。
后续批次的任何"回归通过"结论都以本档描述的基线为前提。

配套文档：`doc/resource-sync-range-model.md`（S2–S7 契约与证据台账）、
`doc/fixed-path-execution-sequence-inventory.md`（A2）、
`doc/resource-sync-mrt-edge-ledger.md`（A3/A4）。

---

## 1. 基线标识

| 项 | 值 |
|---|---|
| 主仓 HEAD | `6c25ceac8`（Two-phase HZB scheduler） |
| 分支 | `feat/two-phase-hiz-pass-scheduler` |
| 默认分支 | `main` |
| 设计基线（spec 声明） | 与本会话 HEAD 一致，无需 rebase |
| 生成器 | Visual Studio 18 2026 |
| 构建目录 | `build/`（Debug 与 Release 均已配置，增量可用） |
| 既有测试产物 | `build/out/Windows_64_Debug/TestSyncPlan.exe` 等（2026-12-01 构建） |

子模块（相关项，均停在各自分支 HEAD，本会话**不改动**）：

```text
CM2d            05b030116  (master)
CMCore          5e1ce7c69  (master)
CMCoreType      1173a0c1b  (feature/cmhash-extract)
CMHash          c5be5c241  (feature/cmhash-extract)
CMMath          03b6623df  (master)
CMScript        待提交状态（见 §2，外部改动）
res             待提交状态（见 §2，外部改动）
```

---

## 2. 外部脏状态（不属于本任务，禁止纳入提交）

`git status --porcelain` 在本会话开始时已包含下列改动。它们来自其他会话/其他作者，
本会话的任何提交都**不得**包含它们，也不得 `git add -A`、`stash`、`reset`。

| 类型 | 路径 | 处置 |
|---|---|---|
| M | `CMakeLists.txt` | 外部改动（Script 模块相关）。本会话不修改、不提交 |
| M | `CMScript` | 子模块指针，外部改动 |
| M | `res` | 子模块指针，外部改动 |
| M | `src/Tools/GLTFConvert` | 子模块指针，外部改动 |
| M | `src/Tools/TexConv` | 子模块指针，外部改动 |
| ?? | `src/Tools/ShaderTooling/golden/domain-backend/*.actual`（18 个） | 着色器 golden 比对产物，外部运行残留 |
| ?? | `doc/fixed-render-path-sync-mrt-plan.md` | 本任务的需求文档，属用户所有；仅在批次 F 追加实现状态注记，不重写 |

**本会话产生的改动在提交时必须逐文件 `git add <path>` 显式列出。**

---

## 3. 提交策略

按用户决定：**每个批次一个提交**，提交信息前缀 `MRT同步批次<字母>: <摘要>`，
末尾附 `Co-authored-by: Copilot App <223556219+Copilot@users.noreply.github.com>`。
批次内若有验证不通过，不提交。

---

## 4. 构建与测试基线

现存的、与本任务直接相关的测试目标（`src/ecs/CMakeLists.txt` 注册，
自定义 main 自校验，无 gtest 依赖）：

| 目标 | 类型 | 覆盖 |
|---|---|---|
| `TestFramePassScheduler` | CPU | 调度器 pass/use 基本行为 |
| `TestSyncPlan` | CPU | S2 范围模型契约（22 例） |
| `TestSyncAutomatic` | CPU | S4 附件接管边级断言 |
| `TestSyncShadowContrast` | CPU | S3 计划 vs 实际对照 |
| `TestSyncTrace` | CPU | 同步事件轨迹 schema |
| `TestDebugBridgeLifecycle` | CPU | Bridge 生命周期与协议 |
| `TestHZBPassDependency` | CPU | Two-phase HZB 依赖 |

推荐验证命令（只跑与改动相关的子集）：

```powershell
cmake --build build --config Debug --target TestSyncPlan TestSyncAutomatic TestFramePassScheduler TestSyncTrace TestDebugBridgeLifecycle
ctest --test-dir build -C Debug -R "^(TestSyncPlan|TestSyncAutomatic|TestFramePassScheduler|TestSyncTrace|TestDebugBridgeLifecycle)$" --output-on-failure
```

Python 侧（批次 E）：

```powershell
python -m unittest discover -s tools/ulre-mcp-server -p "test_*.py"
```

有界 GPU 验收（批次 F）复用 `tools/hzb-acceptance` 的既有模式：
一次会话、限定帧数、限定目标集合、产物 JSON 落盘后由脚本判定，不做全量矩阵。

### 4.1 基线已知红（与本任务无关，批次 B 实测记录）

| 目标 | 失败点 | 证据 | 处置 |
|---|---|---|---|
| `TestCSMIncrementalPass` | Test 22「两世界同帧隔离契约」 | 锚点 `context->RenderData().CameraRows()` 在 `src/ecs/systems/tick/CameraSystem.cpp:677` 已被改名为 `world->RenderData().CameraRows()`；`git grep -c` 在 HEAD 即无命中 | 文本锚点过期，属他人重构遗留；该文件不在本会话白名单内，**不改**。批次 B 只取该目标 Test 1–21 的结论（含 Test 9 的 `ScenePipelineMode` 立即回读契约，实测通过） |

因此后续批次提到「CSM 回归绿」时，口径一律为：**Test 22 之外的用例全绿**，
且 Test 22 的失败签名与本表一致（若变成别的失败点，说明是本任务引入的回归）。

---

## 5. 本会话允许触碰的文件（白名单）

新增：

- `doc/resource-sync-mrt-workspace-baseline-2026-12.md`（本档）
- `doc/fixed-path-execution-sequence-inventory.md`
- `doc/resource-sync-mrt-edge-ledger.md`
- `inc/hgl/ecs/core/render/FixedPathConfig.h`
- `src/ecs/tests/TestFixedPathConfig.cpp`
- `src/ecs/tests/TestSyncFallback.cpp`

修改：

- `inc/hgl/ecs/core/render/ScenePipelineMode.h`
- `inc/hgl/ecs/support/render/WorldRenderRunner.h` / `src/ecs/support/render/WorldRenderRunner.cpp`
- `inc/hgl/ecs/support/render/FramePassScheduler.h` / `src/ecs/support/render/FramePassScheduler.cpp`
- `inc/hgl/vk/VKOffscreenRenderTarget.h`
- `inc/hgl/vk/DebugCaptureQueue.h` / `src/Vulkan/DebugCaptureQueue.cpp`
- `src/Vulkan/DebugBridgeServer.cpp`
- `inc/hgl/vk/SyncPlan.h` / `src/ecs/support/render/SyncPlan.cpp`（仅在需要失败分类时）
- `tools/ulre-mcp-server/*.py`、`src/ecs/CMakeLists.txt`（新测试注册）、`src/ecs/support/render/CMakeLists.txt`（新源文件注册）
- `doc/resource-sync-range-model.md`（批次 F 追加 MRT 章节索引）

白名单外的文件若确需改动，先在此表登记理由再改。

### 5.1 批次 D 追加登记（改动前登记）

| 文件 | 追加理由 |
|---|---|
| `inc/hgl/vk/VKTextureReadback.h` | 多附件同帧读回需要"一次 staging + 一次 submit + 有界超时"的批量入口；单纹理 `ReadbackTexture()` 每图一次 `vkQueueWaitIdle`+`vkWaitForFences(UINT64_MAX)`，9 附件即 9 次全队列排空，且无法保证同一提交序内读到同一帧内容 |
| `src/Vulkan/VKTextureReadback.cpp` | 上述批量入口的实现，并与单纹理路径共用同一份几何/格式推导（`DescribeReadback`），避免两套口径产生不一致的 `row_pitch` |
| `src/ecs/tests/TestCaptureGroup.cpp` | 批次 D 的 CPU 侧验证（无设备：不进入 `Process()`/读回），覆盖 target generation、同帧身份、组请求校验矩阵 |
| `doc/resource-sync-mrt-workspace-baseline-2026-12.md` | 本登记（白名单是唯一权威，须留痕） |

`inc/hgl/vk/VKOffscreenRenderTarget.h` 是 header-only（无同名 `.cpp`），逐附件能力声明只改该头文件即可。

批次 D 落地时确立的两条口径（后续批次须沿用）：

- **兼容缝是 `details_set`**：从未调用 `SetOffscreenDetails`/`SetAttachments` 的目标（交换链、调试视图、旧测试桩）
  仍走旧的"整体可用性位"判定并保留历史原因串 `attachment_unavailable`；只有声明了逐附件真值的 MRT 目标才会
  拿到逐附件原因串（`capture_not_opt_in`/`transfer_src_unavailable`/`readback_unsupported`/…）。
- **`ResetAllTargets()` 彻底回收槽位**：目标全部销毁后，排队中的事务不可能再被 GPU 侧执行；只标记 `Cancelled`
  会让不再轮询的客户端把槽位永久占住（`kMaxRequests=16` 用尽后整个捕获队列卡死），因此复位即清空 `Result`/`GroupResult`。
  唯一的调用点是 `AppFramework::~AppFramework()`（进程收尾），不存在被观测的中间态。

### 5.2 批次 E 追加登记（改动前登记）

| 文件 | 追加理由 |
|---|---|
| `src/ecs/tests/TestDebugBridgeLifecycle.cpp` | 批次 E 的协议回归必须在**真实命名管道**上做（JSON 解析上限、重复键、容器深度、`GetParamUInt64` 的类型严格性都只在 `Request::Parse` 路径上生效）。该文件是库内唯一的"进程内 Bridge + 真管道"harness，新增用例只扩展现有场景，不改既有断言语义 |
| `Tools/ulre-mcp-server/capture_manifest.py` | §5 已允许 `tools/ulre-mcp-server/*.py`（目录实际为 `Tools/`，Windows 大小写不敏感）。需要 `ulre.capture_group.v1` 的加载器与同帧身份核对，成员清单仍复用 `ulre.capture.v1` 严格校验 |
| `Tools/ulre-mcp-server/mcp_server.py` | 同上：注册 `get_capture_group`/`analyze_capture_group`、扩展 `capture_frame` 输入 schema，并在本地拦截结果确定的畸形组请求 |
| `Tools/ulre-mcp-server/test_capture_group.py` | 新增离线回归：组清单结构/身份核对、PASS-FAIL-UNKNOWN 三态、`capture_frame` 预检与兼容路径（不启动引擎进程） |

批次 E 落地时确立的三条口径（后续批次须沿用）：

- **`submitted` 与 `completed` 是两个独立事实**：`submitted` 只在确实发生 GPU 提交时为真；`completed` 表示事务已终结
  （成功、失败或取消），因此 `state:"queued"` 一定 `completed:false`。任何"排队即完成"的读法都被视为缺陷。
- **组清单是唯一发布点**：`ulre.capture_group.v1` 由 `DebugCaptureQueue` 在全部成员落盘后单次写入，成员清单不会自行
  声明同帧关系；组身份（`target_generation` / `source_world_id` / `source_frame_serial` / `submission_serial` / `frame_id`）
  只在请求时冻结一次，之后目标重建也不会改写已排队的事务。
- **参数校验分两层，口径不同**：`DebugBridgeProtocol.h::Request::Validate()` 先按 `unsigned_keys`/`string_keys` 做类型
  检查，类型不符时整个请求在派发前就被 JSON-RPC `-32600 Invalid request` 拒绝；只有类型合法而**键缺失**才会进入处理器
  回报 `missing_request_id`。因此 `invalid_request_id` 只是处理器的防御分支，命名管道上不可观测，测试与文档一律按
  「类型错→`-32600`、缺失→`missing_request_id`」为准。校验层文件在批次 E 未被修改；批次 F 因「错误响应无法关联」
的实测缺陷修改了该文件，理由与口径见 §5.3。

### 5.3 批次 F 追加登记（真实 GPU 端到端验收所触文件）

| 文件 | 追加理由 |
|---|---|
| `inc/hgl/vk/VKOffscreenRenderTarget.h` | header-only。新增 `DeclareDebugCaptureAttachments(target_id, opt_in)`，把「目标身份 + 逐附件真值」合成一次声明，供生产创建点调用；`FillDebugAttachment` 增加 `opt_in` 形参以复用同一份几何/格式推导 |
| `src/ecs/support/debug/DebugViewPass.cpp` | `CreateTarget` 是库内唯一真实产出多附件（color+depth）目标的入口。未声明逐附件真值的目标只能走兼容缝，组请求无从按下标裁定，`get_capture_group` 也无法离线校验，故在此声明 `opt_in=true` |
| `src/Vulkan/DebugCaptureQueue.cpp` | 三处：(a) `GetTargetsJSON` 的 details 展示门槛放宽为 `details_set \|\| source==Offscreen`，否则新声明的真值在「可发现性」上不可见；(b) 组身份规范化，清单、成员元数据、请求结果使用同一个无扩展名的 `group_<us>_<rid>`；(c) `GetResultJSON` 在 `grouped && group_id` 时输出 `capture_group_id`，使 `get_capture_status` 也能定址组 |
| `src/Vulkan/DebugBridgeProtocol.h` | 实测缺陷：`Validate()` 直到函数末尾才记录 `request_id`，于是所有协议级错误（`-32600`）都只能以 `id:null` 回包，客户端无法把错误关联到请求，文档承诺的错误口径在链路上不可观测。改为「id 类型合法即记录」 |
| `src/Vulkan/DebugBridgeServer.cpp` | 配套：协议级错误的响应发送点始终回显 `parsed.GetId()`，不再按 `valid` 丢弃 id |
| `src/ecs/tests/TestDebugBridgeLifecycle.cpp` | 两个 `-32600` 用例补断言「错误响应必须回显请求 id」，把上述口径钉在真管道上 |
| `Tools/ulre-mcp-server/capture_manifest.py` | 掩码配对口径缺陷：`_paired_depth_mask` 只接受「深度成员的 `capture_group_id` 等于颜色成员的 `capture_id`」这一**旧双附件派生**规则，同帧组事务永远无法满足，导致组内 depth 的掩码核验被判为不配对 |
| `Tools/ulre-mcp-server/gpu_capture_acceptance.py` | 批次 F 交付物：真实 GPU 上的有界端到端矩阵（27 行结论），逐场景落盘原始工件并输出 `ulre.gpu_capture_acceptance.v1` 报告 |
| `Tools/ulre-mcp-server/test_gpu_acceptance_report.py` | 报告层离线回归：schema/计数稳定、`record_unknowns()` 只能产出 UNKNOWN、负例标签唯一且期望错误串全部在实测词汇表内 |
| `doc/resource-sync-mrt-workspace-baseline-2026-12.md`（本档）、`doc/ulre-mcp-server-integration.md`、`doc/debug-analysis-and-view-modes.md`、`doc/resource-sync-range-model.md`、`doc/resource-sync-mrt-edge-ledger.md` | 白名单是唯一权威，登记与口径必须留痕；组捕获协议与错误口径已属对外契约，必须写入 MCP 集成文档 |

批次 F 落地时确立的口径（后续须沿用）：

- **组身份只有一个值，且不含扩展名**：`group_<GetTimeUs() 微秒戳>_<request_id>`。它同时出现在成员元数据
  `capture_group_id`、`ulre.capture_group.v1` 清单 `capture_group_id`、以及请求/`get_capture_status` 结果的
  `capture_group_id`，三处必须逐字相等。历史上清单曾写成 manifest 文件名（带 `.json`），属缺陷。
- **旧的 `color_depth` 双附件不是组事务**：它的 `capture_group_id` 由颜色侧 `.raw` 文件名派生，只在双附件配对里
  有意义；`get_capture_group` 对它按合同回报 `unknown_group`，验收据此判定，不得为「看起来能用」而放宽。
- **调试视图交换链目标有意不声明逐附件真值**：present 图像逐次轮换，声明会让 `generation` 伪涨，把已排队事务
  打成 `target_rebuilt`。因此组捕获只覆盖 offscreen / debug_view 目标，交换链实测回报
  `attachment_capability_undeclared`（作为限制记录，不作为通过）。
- **JSON-RPC 错误响应必须可关联**：`-32600` 携带原始请求 id。客户端（`mcp_server.py`）在
  `envelope["id"] != 期望值` 时直接判「Invalid ULRE bridge response ID」并丢弃业务错误，因此不回显 id 等价于
  错误口径不可观测。
- **单选择器不存在独立的「缺失」错误串**：`attachment` 缺省与取值非法共用 `unsupported_attachment`；
  `ambiguous_attachment_selector` 只在 `attachment` 与 `attachments` 同时出现时给出；`empty_group` 只出现在组路径；
  库内没有 `missing_attachment_selector` 这个字符串。
- **桥没有 `timeout` 参数**：`capture_frame` 的超时由队列内部默认决定，未知参数被忽略、请求正常受理。
- **同帧掩码配对有两种合法口径**（见 `capture_manifest.py`）：同组成员按
  `depth.capture_group_id == color.capture_group_id` 绑定；旧 `color_depth` 保留派生绑定
  `depth.capture_group_id == color.capture_id`。两种都要求同源、同目录、同帧身份，且不得削弱既有反例测试。
- **验收判定不得掩盖竞态**：取消与帧边界、目标重建后的 id 抖动都是真实竞态。harness 允许有界重试并要求
  `attempts` 留痕，判定不变量是「事务终结 + `completed:true` + 槽位可复用 + 重复释放被拒」，而不是「一次必须成功」。

---

## 6. 基线结论

1. 同步自动化（S0–S7）与捕获链路（四态台账、Bridge、MCP）**已在库**，本任务是**续做**而非新建。
2. spec 中"回退白名单"在代码里**尚无对应实体**——它是本任务批次 C 要落地的东西，不是既有事实。
3. 多附件捕获被 `GetColorCount()<=1` 单点卡住，且 `Submit()` 内联 `Process()`，这两点是批次 D 的硬约束。
4. 外部脏文件已隔离，本任务提交范围可审计。

---

## 7. 批次 F 验收证据（真实 GPU）

### 7.1 命令与结果

```powershell
# 构建（具名目标；整仓仍有与本任务无关的既有断裂）
cmake --build build --config Debug --target ULRE.Vulkan RenderDiagnosticsFixture `
    TestDebugBridgeLifecycle TestCaptureGroup TestSyncPlan TestSyncAutomatic `
    TestFramePassScheduler TestSyncTrace TestSyncShadowContrast TestSyncHZBDependency `
    TestFixedPathConfig TestSyncFallback TestFrameDebugger

# CPU 闸门：11/11
ctest --test-dir build -C Debug -R "^(TestSyncPlan|TestSyncAutomatic|TestFramePassScheduler|TestSyncTrace|
    TestDebugBridgeLifecycle|TestSyncShadowContrast|TestSyncHZBDependency|TestFixedPathConfig|
    TestSyncFallback|TestCaptureGroup|TestFrameDebugger)$"
# → 100% tests passed out of 11

# MCP python 侧（含批次 F 新增的 6 个报告层离线用例）
python -m unittest discover -s Tools/ulre-mcp-server -p "test_*.py"
# → Ran 205 tests ... OK (skipped=11)

# 真实 GPU 端到端（矩阵 + 同帧跨会话对照）
python Tools/ulre-mcp-server/gpu_capture_acceptance.py --artifacts <dir> --report <dir>/report.json
# → {"summary": {"PASS": 22, "FAIL": 0, "LIMITED": 0, "UNKNOWN": 5}}，exit 0
```

CPU 侧基线已知红 `TestCSMIncrementalPass` 不在闸门名单内（见 §4.1）。

### 7.2 运行环境

| 项 | 值 |
|---|---|
| GPU | AMD Radeon RX 6700 XT（vendor 4098 / device 29663 / type 2） |
| 驱动 | AMD proprietary driver 26.11.2（`driver_version` 8388961） |
| Vulkan | `api_version` 4211003（1.4.363.0 SDK） |
| 被测可执行 | `build/out/Windows_64_Debug/RenderDiagnosticsFixture.exe`<br>`sha256 ab65114f093a9b33a9f4b08db4f3083bcebf64e4bfe447b33f34ea432c877d37` |
| 校验层 | `validate_sync=true`，`report_flags=error,warn`（每个场景私有临时目录 + 剥离 `ULRE_*` 环境） |
| 首个可捕获帧 | 调试视图目标 `target_id=13`、640×360、`target_generation:1`，`frame>=241` 起可捕获 |
| 相机口径 | `reversed_z:true`、`projection_convention:vulkan_rh_zo`、`world_up:z_up` |

### 7.3 通过的 22 项（逐场景）

`undeclared_targets_unchanged`、`group_capability_discoverable`、`group_identity_canonical`、
`group_color_depth`、`group_pixel_semantics`、`consecutive_frame_groups`、`two_inflight_groups`、
`single_member_group`、`legacy_color_depth_parity`、`negative_matrix`、`empty_group_rejected`、
`malformed_attachment_list_rejected`、`scalar_type_rejected_32600`、`missing_request_id_rejected`、
`unknown_param_ignored`、`swapchain_group_limitation`、`request_id_contract`、`cancel_then_release`、
`target_recreate_identity`、`recreated_target_group`、`sync_validation_clean`、`group_vs_legacy_parity`。

其中 `group_vs_legacy_parity` 为**同帧跨会话对照**：组事务路径与旧单附件路径产出的生产工件逐字节一致。

### 7.4 明确未覆盖（记为 UNKNOWN，不得当作通过）

| 场景 | 原因 |
|---|---|
| `manual_sync_mode_matrix` | 计划 §8（`doc/fixed-render-path-sync-mrt-plan.md`）的手工同步模式矩阵未覆盖：fixture 只驱动自动同步的固定管线（口径见 `doc/resource-sync-mrt-edge-ledger.md`） |
| `scene_pipeline_test_mrt` | `ScenePipelineMode::TestMRT`（`WorldRenderRunner::ExecuteScheduledTestMRTPath`）在库内无任何场景/示例/env 消费者，真实 GPU 上无法驱动；多附件证据只在 CPU 侧（`TestCaptureGroup` 的 3 color + depth） |
| `color1_and_more_than_two_members` | 生产目标没有第 2 个颜色附件（`AddColor` 只出现在 `DebugViewPass.cpp` 的 `world_position` 分支），`color1`/≥3 成员的真实 GPU 维度未验证 |
| `resize_recreate` | Bridge 未提供窗口 resize/目标重建入口；本轮只覆盖「模式切换导致的重建」（`target_recreate_identity`） |
| `external_ulre_render_provider` | 外部 `ulre-render` MCP provider 未暴露 `get_capture_group`/`analyze_capture_group`，本轮直接经引擎命名管道驱动；提供方跟进为依赖项 |

### 7.5 迭代与稳定性

真实 GPU 首轮为 10 PASS / 7 FAIL，逐项定位后依次修掉：可发现性门槛、组身份未规范化、`-32600` 不回显 id、
`get_capture_status` 缺 `capture_group_id`、掩码配对口径、两处 harness 判定过窄（取消竞态、重建后 id 抖动）。
最终连续 3 次全量运行均为 **22 PASS / 0 FAIL / 0 LIMITED / 5 UNKNOWN**（exit 0）。

既有问题（非本批次引入，仅记录不修）：`VUID-vkResetQueryPool-firstQuery-02741` ×8，来自
`GPUCullSystem.Cmd[1]`，不在捕获/读回链路；开启 `validate_sync` 后同步类别与捕获链路命中数均为 0。

证据目录（会话工件区，非仓库）：`files/gpu/acceptance8`、`acceptance9`、`acceptance10`（各含 `report.json`、
`console/run.log`、`matrix_stdout.log`、以及每个场景的 `ulre.capture_group.v1` 清单与成员 `.raw` 原始转储）。

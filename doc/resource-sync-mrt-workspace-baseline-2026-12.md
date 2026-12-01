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
  「类型错→`-32600`、缺失→`missing_request_id`」为准。校验层文件不在批次 E 白名单内，未被修改。

---

## 6. 基线结论

1. 同步自动化（S0–S7）与捕获链路（四态台账、Bridge、MCP）**已在库**，本任务是**续做**而非新建。
2. spec 中"回退白名单"在代码里**尚无对应实体**——它是本任务批次 C 要落地的东西，不是既有事实。
3. 多附件捕获被 `GetColorCount()<=1` 单点卡住，且 `Submit()` 内联 `Process()`，这两点是批次 D 的硬约束。
4. 外部脏文件已隔离，本任务提交范围可审计。

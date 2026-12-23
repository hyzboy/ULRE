# 架构交付后的验收收尾（V01–V10）

本页记录 `refactor/asset-world-render-boundaries` 在 `a3123bd7e` 之后的针对性修复与复验结果。没有改变公开模块契约、持久化资产格式或渲染特性；`res`、`src/Tools/TexConv` 的既有状态未触碰。

## 提交与关闭内容

| 任务 | 提交 | 根因与处理 |
|---|---|---|
| V01 | `a31040131` | 边界测试夹具漏写 World 与 CullDiagnostics 的 6 个 manifest 列表，检查器在验证反例规则之前退出。补齐后 20 个夹具用例全部通过，真实仓库边界与示例依赖门禁仍通过。 |
| V04 | `4e499cb45` | `VerifyMeshletPipeline.py` 把 GLTFConvert 的作者态输出误当作运行时 `.model`。验收目标改为在临时目录经 AssetBakeTool 烘焙，再断言唯一运行模型；不改动源资产。 |
| V05 | `26c801e93` | LoadModel 探针误用 ActiveRowPool 的 `GetTypedRow` 读取已改为 ArenaRangePool 的 Cluster 池，并把局部偏移当作全局行号；同时脚本把运行时模型放在无挂载上下文。改为区间池读口、按 `ClusterGeometryBaseRow` 解析偏移、在临时挂载目录启动加载器，且按当前 Geometry v5 Cluster 段布局比对。 |
| V07 | `cd7c37f1f` | RetroCamera 机身被改成了 `(1.0, 1.0, 2.0)*s`，与测试和文档的压扁横向机身不符。恢复为 `(1.4, 0.65, 1.0)*s`，并同步文档中的镜片半径为实际的 `0.20/0.30*s`。 |
| V06 | `8897d69d5` | 对齐 CSM 源码契约到抽取后的真实位置与拼写：设备无关 SamplerPreset 解析、共享 `SelectMaterialFallbackDecision` 策略、示例扫描改为禁止组件级相机访问、AABB 枚举实际清单、LF 换行以及 ulre_example_project。未放宽运行行为检查。 |
| V09 | `9289118fd` | GPUInstanceStaticParticles 启用了自检却没有填写 expected_digest，默认全零必失败。按 B02 已有基线补齐 1600x800、distinct>=50、Debug 摘要 0x765F9A1624C04555。 |
| V02/V03 | `37f72c861` | 源码对照 `b67845372` 确认测试夹具既有路径只做 `BeginRender/EndRender` 空录制；未提交任何渲染通道，交换链图像没有线程范围转换到呈现布局。测试的正常呈现、重建恢复和 Present 注入帧现在录制最小动态渲染通道并转入 `PRESENT_SRC_KHR`。生产 WSI 代码未改。 |
| V08 | `ed9d3c6a0` | RTT 离屏检查无视构建配置硬钉旧的 Debug 摘要，且旧基线本来就是失败状态。调试主场景摘要更新为当前稳定值；离屏检查与共用 FrameDigest 口径对齐：Debug 钉 512x512 A2BGR10UN distinct>=50 和摘要 0xAB6388C96B69F3C6，Release 只钉尺寸/格式/distinct，不再要求跨优化等级相等的摘要。 |

V02 没有重建 `b67845372` 可执行文件；结论来自对该基线的源码/diff 对照（同一空录制路径已存在于 `b67845372:src/ecs/tests/TestShadowUsesGPU.cpp`），不是运行时基线回归证明。

## 复验证据

- 模块边界：`python -B scripts/tests/test_module_boundaries.py` 20/20；`check_module_boundaries.py` 和 `check_example_dependencies.py` 通过。
- CSM：`ctest -R '^TestCSMIncrementalPass$'` 1/1 通过（不再停在源码契约检查）。
- 线条：`TestLineShapeGenerator.exe` 152 项通过。
- Meshlet：CMake 目标 `LoadModelMeshletPipelineCheck` 通过，输出 `Meshlet pipeline passed: 2 geometries`；转换、烘焙、挂载加载、Cluster 行比对均执行。
- WSI：`TestShadowUsesGPU.exe` 真实设备 110 项全部通过，无 `VUID-VkPresentInfoKHR-pImageIndices-01430`，设备关闭成功。
- RTT：Debug 与 Release 各连续运行两次 `RTT_FRAMES=12 RTT_SELFCHECK=1`，`[RTTORT] PASS` 和 `[RTTSELF] PASS`，退出 0，关闭日志 `status=Closed`。Debug 离屏摘要 `0xAB6388C96B69F3C6`、主场景摘要 `0x2FE508B8C8EF5568` 两次一致；Release 摘要仅作记录（离屏 `0x8296906E28E44FD6`）。主场景原始读回的非背景像素为 37,921，包围盒 `(513,248)-(766,496)`（1280x720），确认不是空清屏帧；摘要重定以该结构检查、基线既有失败证据和重复稳定性为依据，不是仅因一次新截图改常量。
- 粒子：Debug 与 Release 各运行 `GSP_FRAMES=48 GSP_SELFCHECK=1`，自检 PASS，退出 0，完整关闭。

日志位于本地 `build/wsi-v03-test.out.log`、`build/rtt-v08-dbg*.out.log`、`build/rtt-v08-rel*.out.log`、`build/gsp-v09-dbg2.out.log`、`build/gsp-v09-rel2.out.log` 等，属于本地验收产物，不提交仓库。

## 边界与未扩大范围

- 本次只关闭已列出的验收缺口；没有运行全量 CTest/GPU 套件，也没有重新处理 `CascadeShadowMap` 自检、`ImpostorShowcase` 等其他既有示例信号。
- RTT 旧 Debug 摘要已是迁移前既有失败；当前更新不声称建立了独立渲染参考图，只建立了可重复的结构守卫与配置感知判据。
- 不引入物理/渲染插件化、DLL 或通用 RHI；模块边界和依赖方向保持交付时状态。

## 后续复核：双世界阴影关闭顺序

在 V10 之后，DWS 的 32 帧 Debug 自检能够完成全部四次采样并打印 `[DWS] PASS`，但进程仍在退出时访问冲突。CDB 栈落在 `MainLightShadowSystem::~MainLightShadowSystem()` → `DisableMainLightShadow()` → 已关闭子世界的 `WorldRenderPipelineRegistry::Get()`。根因是应用额外持有的 `child_csm` 引用跨过了 `OffscreenWorld::DestroyDependents()`；RenderSystem 的 `context` 是非拥有回指，子世界关闭后该系统再析构会访问悬垂上下文。

`DualWorldShadowsApp::ReleaseOwnedTrees()` 现在先归还 `child_csm`，再关闭子世界；子世界成功关闭后才释放 `main_csm`，确保两个系统的最终析构均发生在所属上下文存活期间。兜底析构也先放掉额外系统引用。若子世界关闭阻塞，`OffscreenWorld` 仍保留其依赖树以供既有重试策略使用。

有界验证：Debug 32 帧普通运行退出 0、设备 `Closed`；Debug 32 帧自检四样本 `[DWS] PASS`、退出 0、设备 `Closed`；Release 32 帧自检四样本 `[DWS] PASS`、退出 0、设备 `Closed`。另复跑 `TestMultiWorldCloseGPU`、`TestAppFrameworkClose`、`TestWorldAssemblyOffscreenConsumer`，3/3 通过；DWS 可执行文件的真机自检是本问题的直接回归验证。该范围不代表全量 CTest 或全量构建矩阵通过。

## 后续复核：静态粒子纹理早退关闭

`GSP_TEXTURE=1 GSP_FRAMES=12` 的既有 Debug/Release 复现分别以 `0xC0000005`（访问冲突）和 `0xC0000374`（堆损坏）退出；Debug 关闭纹理的 12 帧路径和纹理完整加载的 120 帧路径可正常结束。既有调试栈指向应用私有 `LoadedFileManager` 清理 `ReadGroup` 的析构路径。触发调用路径是示例只在析构函数中调用 `Stop(Drain)`：IO 已停止，但完成的请求仍需显式 `Pump()` 派发，析构前没有清空请求/读组。

示例现在为每个纹理 handler 保存请求 ID，并在 `ReleaseOwnedTrees()`（WorkObject 析构前、关闭宿主依赖树时）取消未完成请求、以 `CancelPending` 停止 IO、在 handler 仍存活时 Pump 到所有请求都获得终态，再调用 `Collect()`。关闭期间到达的成功结果不会再提交纹理 GPU 上传；停止失败或仍有未派发请求时返回失败，让框架保留宿主和对象，而不是继续析构。未修改 `CMAssetsManage`。

有界验证：Debug 与 Release 的纹理开启 12 帧早退均退出 0，关闭日志为 `status=Closed` 且无未关闭设备；Debug 无纹理 12 帧退出 0；Debug 纹理加载 120 帧成功加载 50/50 层、自检 `[GSPSELF] PASS`、退出 0。定向 `TestLoadedFileManager` 与 `LoadedFileManagerTest` 为 2/2 通过。验证只覆盖上述配置和本机真实设备，不代表全量 CTest 或全量构建矩阵通过。

## 后续复核：CSM AlphaTest 深度预通道程序借用

CSM 退出时材质程序 `CascadeShadowMap.AlphaTest` / `purpose=2` 曾留下 8 份借用。根因是 `AcquireDepthPrepassProgram()` 为 AlphaTest 深度预通道独立取得一份 `ShaderProgramManager` 借用，而 `MaterialRuntimePipelineTable` 只保存裸指针；条目替换、实体清理和世界清理都没有归还这份借用。

运行期管线表现在只对独立取得并成功转入表的深度预通道程序记录管理器所有权，在条目替换、`Clear(EntityID)` 和 `ClearAll()` 时归还；解析失败或程序未转入表时由收集调用点立即归还。`WorldRenderData::Clear()` 显式清空运行期管线表，且仍保留由材质变体表管理的 forward program 别名所有权。

有界验证：Debug `TestPipelineRetireGPU`、`TestPipelineHandleLifecycle`、`TestCSMIncrementalPass` 3/3 通过；Debug `CSM_FRAMES=12` 运行退出 0，`ECSContext::Close` 与 `GraphicsContext::Close` 均到达 `Closed`，目标程序句柄最终以 `borrow=0` 删除，管理器关闭时 `borrowed_slots=0`。渲染调试桥本轮不可用，证据来自本机生命周期日志；未运行 CSM 像素自检或改动其基线，摘要差异仍由 L07 单独处理。以上仅覆盖定向测试与该本机配置，不代表全量 CTest 或全量构建矩阵通过。

## 后续复核：退出失败码锁存

`WorkObject::RequestExit()` 原先每次都覆盖进程退出码；例如自检先请求失败、稍后的通用清理再请求成功时，最终返回码会被清零。现在明确采用“首个非零码优先”：正常退出码 `0` 不覆盖已锁存的失败码；后续不同非零码也不替换先发生的失败原因，且首次非零请求可提升此前的 `0`。

`TestAppFrameworkClose` 在任何设备初始化前执行纯逻辑回归，覆盖 `0 → 非零 → 0 → 另一非零` 与 `非零 → 0` 两条序列；Debug 定向 CTest 通过（1/1）。其余宿主关闭测试仍在同一 CTest 中通过；未改变 `RunFramework` 的关闭顺序或进程退出入口。

## 后续复核：示例自检未执行不得通过

`ExampleRunBase` 原先只按帧号安装摘要钩子并依赖帧预算 `RequestExit(0)`；启用自检但帧上限早于检查帧时（如 RTT 4 帧自检），检查从未执行却以 0 退出。现在自检启用即登记必需检查，摘要钩子只在真正得出 PASS/FAIL（或读回失败）时上报一次终态；同一帧的本地检查通过 `RequireExampleSelfCheck()` / `NotifyExampleSelfCheckResult()` 计入。`IsDestroy()` 退出边界要求全部必需检查实际完成且通过，否则锁存失败退出码并记录缺失项；未开启自检的普通定帧运行不产生检查要求。RTT 的离屏读回与固定帧主摘要现为同帧两项必需检查，MultiWindowRT 禁用基类固定摘要时由本地 `CheckWindows()` 上报结果。

有界验证（Debug）：新增 `TestExampleSelfCheckGate` 纯逻辑回归 26 项断言全部通过，覆盖 4 帧预算早于检查帧失败、12 帧检查完成通过、帧上限与检查帧同帧、同帧多检查全部通过/一项失败、仅部分完成失败，以及失败后 `RequestExit(0)` 不清零退出码；`RTT_FRAMES=4 RTT_SELFCHECK=1` 退出 1（日志记录 `已完成 0/2`）且设备关闭为 `status=Closed`；`RTT_FRAMES=12 RTT_SELFCHECK=1` 两项检查均 PASS、退出 0，摘要与既有基线一致；`RTT_FRAMES=4`（无自检）退出 0；`MWR_FRAMES=8 MWR_SELFCHECK=1` 退出 1，`MWR_FRAMES=20 MWR_SELFCHECK=1` 本地自检通过、退出 0。Release 亦验证 RTT 4 帧自检退出 1、12 帧两项检查 PASS 并退出 0，门禁单测通过。以上仅为该配置下的定向验证，不代表全量 CTest 或完整构建矩阵。

## 后续复核：Impostor 按就绪条件采样

`ImpostorShowcase` 原先在第 8 帧固定读取摘要，而默认 50 层实时生成实际约在第 13 帧才发布完整快照并建立 Billboard 批次；同时期望摘要为零，Debug 必然失败而 Release 只按 `distinct>=2` 可能在不完整/回退画面下通过。

现在自检不再使用基类固定帧钩子，而是逐帧验证目标条件：原模型流送就绪；实时生成任务 `Ready`、`total/completed/ready_views` 与目标布局一致且为 50 层，快照有效、层数一致、所需视图全部就绪（预烘焙模式则等待加载器 `Ready`）；Billboard 批次有效、绑定最新快照、实例行存在且当前方向 `draw_billboard=1`、选中与混合层均已就绪（Live 另要求 LOD 选择 Impostor）。条件满足后记录就绪帧，再等待 `IMP_SETTLE_FRAMES`（默认 2）帧才安装帧摘要钩子；`IMP_READY_FRAMES`（默认 240）内未就绪则超时失败，生成/加载失败或仅部分完成立即失败并输出具体原因。森林模式尚无目标就绪判据，自检明确失败而不假通过。Debug 摘要锚更新为就绪后 frame 15 两次连跑一致的 `0x6434A2C2873366A6`（1280x720、distinct>=200），不是固定第 8 帧或零摘要。

有界验证：Debug/Release 各连续两次 `IMP_FRAMES=80 IMP_SELFCHECK=1` 均在 frame 13 就绪（layers=50 ready_views=50 batch=0 instance=0 layer=28 draw_billboard=1）、frame 15 采样，`[IMPSELF] PASS` 且退出 0、关闭为 `status=Closed`；Debug 摘要 `0x6434A2C2873366A6`（distinct=256、mean_luma=0.0872、max_luma=1.0），Release 按既有配置口径不钉像素、实测摘要 `0xC8938910B6809A44` 稳定且结构判据通过。Debug/Release 的 `IMP_READY_FRAMES=5 IMP_FRAMES=80 IMP_SELFCHECK=1` 均退出 1，日志明确报告 `就绪超时（期限 5 帧）：实时生成尚未完成 status=capturing ready=20/50` 并完成设备关闭。以上仅为该配置下的定向验证，不代表全量 CTest 或完整构建矩阵。

## 后续复核：CSM 摘要差异诊断（只取证，不改基线/算法）

现状：Debug `CSM_FRAMES=12 CSM_SELFCHECK=1`（L03/L05 后重建）在 frame 8 得到 `1600x900 A2BGR10UN distinct=256 mean_luma=0.0983 max_luma=1.0 fnv1a64=0x17111E9DEB24EC73`，与 [`example-runtime-baseline.md`](example-runtime-baseline.md) 记录的迁移前 `b67845372` 基线失败摘要完全相同，仍因期望 `0xE3F90B49348EE047` 不同而退出 1；关闭时程序管理器 `borrowed_slots=0 blocked_borrows=0`、设备 `status=Closed`。受控逐帧读回 `CSM_FRAMES=40 CSM_SELFCHECK=1 FRAMEDIGEST_PERFRAME=30` 覆盖 frame 8..37，30 帧摘要全部为 `0x17111E9DEB24EC73`、luma 0.0983 不变，排除固定第 8 帧采样到收敛瞬态或帧间闪烁；日志无 Vulkan 校验/VUID 错误，主光 4 级联启用、Lit/AlphaTest 配方与 shadow-purpose 程序均被请求。

证据对照：

- 期望常量 `0xE3F90B49348EE047` 来自提交 `e54670268`（2026-10-29，帧守卫修复 `bd8779c89` 后重录），并非迁移前可复现的当前画面；`e54670268..b67845372` 期间有 5587 个提交，其中 2026-12-17 的 shadow-proxy 系列改变了 CSM 的卡代理/遮挡层/PCF 接收路径（如 `d91486240`、`0dc528cde`、`2c1ec6e8d`、`eaf98d913`），2026-12-22 又有按用途推导法线需求与采样/材质重构（`d0eba5526`、`3b0bb6b3d`）。
- 当前 Debug 实测摘要与迁移前 `b67845372` 二进制记录逐字节哈希一致，说明本次生命周期/边界改造（L01–L06）未改变该画面；差异在迁移前已存在，属于 **baseline 过期（后基线渲染/阴影行为变更）**，不是本轮迁移引入的渲染回归，也不足以判定为当前渲染缺陷。
- 当前 Release `CSM_FRAMES=12 CSM_SELFCHECK=1` 实测 `distinct=256 mean_luma=0.0983 fnv1a64=0xB6B35CD39439E86F`，因 Release 配置口径不钉像素而退出 0；与 Debug 的 luma 一致而摘要不同，符合既有跨优化等级差异，不能把该 PASS 当作画面与旧基线相同的证据。

结论与后续条件：`0xE3F90B49348EE047` 不应仅凭当前一次读回或迁移前已知失败就刷新；本轮不修改 CSM 哈希、不改变阴影算法、不放宽 fail-closed。Debug 自检在更新独立、可复现的预期画面依据前保持失败；只有先取得迁移前/当前均认可的参考画面或明确视觉变更评审结论，才另立修复包决定是否重录基线或修复视觉差异。本轮取证未覆盖独立图像参考对比（仓库无该图），渲染调试桥未用于本结论。

## 后续复核：AssetResidencyBoard 价值与接线复审（只决策，不改实现）

静态调用核查确认 `AssetResidencyBoard` 在生产代码中只有 `GraphicsContext::Close()` 的无条件 `Clear()`，`Subscribe/Cancel/BeginUpload/CompleteUpload/ConfirmRetirement/GetSlot` 仅被 `TestAssetResidencyBoard` 调用；`GetAssetResidencyBoard` / `GetDeviceCloseAccess().residency` 仅被 `GraphicsContextConsumer` 取成员函数地址，没有生产消费者；`GetAssetDeviceDomain` 也没有被几何/纹理/材质管理器作为驻留键使用。几何、纹理、材质分别由 `GeometryAssetRegistry`/`GeometryManager`、`TextureManager`、`MaterialRecipeRegistry`/`MaterialDataBlockRegistry` 及其份额、上传队列、凭据退休路径持权威；板在关闭前段清空但不裁决、不保留、不出证据，不能代表真实驻留终态。

决策记录见 [`asset-residency-board-review.md`](asset-residency-board-review.md)：当前判定为未接线/重复状态，推荐降级或移除，不在本包接线或删除既有实现；方向确认后再另包实施。验证：`TestAssetResidencyBoard` 退出 0（板自身协议）、`TestSceneVulkanContextConsumer` 退出 0（仅编译消费者），不将二者表述为生产接线证明；本轮未运行全量 CTest。

## 集成验收汇总（L09）

范围：L01–L08 之后对定向边界、Debug 定向 CTest、主要示例的有界运行做复验；不是全量 CTest、不是全量构建矩阵、不是完整 GPU 套件。

### 边界/依赖门禁

- `python -B scripts/tests/test_module_boundaries.py`：20/20 通过。
- `python -B scripts/check_module_boundaries.py`：通过（各模块计数契约检查成功）。
- `python -B scripts/check_example_dependencies.py`：通过。
- `python -B scripts/tests/test_example_dependencies.py`：10/10 通过。

### Debug 定向 CTest

`ctest --test-dir build -C Debug -R "^(TestAppFrameworkClose|TestExampleSelfCheckGate|TestPipelineRetireGPU|TestPipelineHandleLifecycle|TestCSMIncrementalPass|TestMultiWorldCloseGPU|TestWorldAssemblyOffscreenConsumer|TestLoadedFileManager|LoadedFileManagerTest|TestAssetResidencyBoard|TestSceneVulkanContextConsumer|TestMultiWindowOffscreenGPU)$"`：12/12 通过。其中 GPU/真实设备用例（`TestAppFrameworkClose`、`TestMultiWindowOffscreenGPU`、`TestPipelineRetireGPU`、`TestMultiWorldCloseGPU`、`TestCSMIncrementalPass` 等）在本机实际运行通过；未运行其余 CTest。

### 有界示例复验（均在工作目录 `E:\ULRE`，预设帧/超时，结束后核对无残留进程）

| 示例/配置 | Debug | Release | 结论与证据 |
|---|---|---|---|
| DWS `DWS_FRAMES=32 DWS_SELFCHECK=1` | 退出 0 | 退出 0 | 四次采样完成，`[DWS] PASS`；关闭 `status=Closed`，无未关闭设备。 |
| GSP `GSP_FRAMES=48 GSP_SELFCHECK=1` | 退出 0 | 退出 0 | 50/50 纹理加载，`[GSPSELF] PASS` 摘要 `0x765F9A1624C04555`；关闭 `status=Closed`（Debug 另有 `borrowed_slots=0 blocked_borrows=0`）。 |
| GSP `GSP_FRAMES=12 GSP_TEXTURE=1`（Debug 早退） | 退出 0 | 未重跑 | 未完成纹理请求全部记为关闭取消；`borrowed_slots=0`、`status=Closed`。 |
| CSM `CSM_FRAMES=12 CSM_SELFCHECK=1` | **退出 1** | 退出 0（仅结构判据） | Debug 摘要 `0x17111E9DEB24EC73` 仍不等于期望 `0xE3F90B49348EE047`，属 L07 已记录的过期基线（与迁移前失败基线一致）；普通程序借用归零（`borrowed_slots=0 blocked_borrows=0`）、`status=Closed`。Release 只钉尺寸/distinct（实测摘要 `0xB6B35CD39439E86F`），不代表像素与旧基线相同。 |
| CSM `CSM_FRAMES=12`（无自检 Debug） | 退出 0 | 未重跑 | `borrowed_slots=0`、`status=Closed`。 |
| RTT `RTT_FRAMES=12 RTT_SELFCHECK=1` | 退出 0 | 退出 0 | `[RTTORT] PASS` 与 `[RTTSELF] PASS`（Debug `0xAB6388C96B69F3C6`/`0x2FE508B8C8EF5568`）；`status=Closed`。 |
| Impostor `IMP_FRAMES=80 IMP_SELFCHECK=1` | 退出 0 | 退出 0 | frame 13 就绪（50 层、ready 50/50、batch/instance 建立且 `draw_billboard=1`），frame 15 采样；Debug `0x6434A2C2873366A6`，Release 结构通过（实测 `0xC8938910B6809A44`）；`status=Closed`。 |

### 未覆盖/需区分的事项

- `CSM` Debug 自检仍为已知失败（L07）：缺少独立视觉参考前不刷新基线、不宣称通过；Release 的 PASS 仅为尺寸/distinct 判据。
- 未运行全量 CTest、未重跑干净构建四组合/完整 Release 矩阵、未重跑所有示例；未使用渲染调试桥做像素/资源账本取证。
- L08 的实现方向（降级或移除 `AssetResidencyBoard`）尚待确认，本轮只提交决策记录，未删除或接线；`res`、`src/Tools/TexConv` 的既有状态保持未触碰。
- 本轮调试与边界检查均在当前主机真机 GPU 上执行；未把无设备跳过项计为通过。

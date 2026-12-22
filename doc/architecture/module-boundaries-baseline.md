# Render/Scene/ECS 模块边界与 Windows 收口矩阵

## 范围与修订

- **最终 Windows 功能/测试修订**：`066e8c0f124ed31a51ebdeb649bf7275dcc5fbbe`（Windows x64，MSVC/Vulkan Debug/Release 生成。本 G3 文档提交仅同步文档，不改变代码、CMake 或运行行为）。
- **平台边界**：本文档只陈述 Windows 结果，不代表跨平台完成。真实非 Windows 的 P1（基线）与 P2（分支验收）按用户决定保持 `blocked`/暂缓，`final-review` 未关闭；Windows 可选 FreeType 支线已完成，不替代非 Windows 验证。
- **默认开关**：`BUILD_TESTING=ON`（测试树）、`ULRE_ENABLE_SHADER_PROGRAM_BUILD=ON`、`ULRE_ENABLE_DEBUG_BRIDGE=ON`、`ULRE_ENABLE_DEBUG_VIEW=ON`、`ULRE_WIN32_FREETYPE=OFF`（Windows 默认 Win32 GDI）。
- **证据位置**：`out\m8-build-evidence\`（`c2-04/`、`c3/`、`c3-02/`、`c3-03/`、`g3-rules/`、`g3/`）；已验收历史修订与最终修订分别列出，不把旧 SHA 证据冒充最终修订。

## 最终目标依赖矩阵（Windows，`066e8c0f1`）

`PUBLIC/PRIVATE` 为 CMake 声明；静态库私有依赖会以 `LINK_ONLY` 进入最终消费者链接闭包。下表省略无条件的基础 CM 传递细节，关键边界如下：

| 目标 | 职责/源 | 公开依赖 | 私有/条件依赖 |
|---|---|---|---|
| `ULRE.Render.Contracts` | `inc/hgl/render/contracts`，中立契约（INTERFACE） | 无 | 无 |
| `ULRE.Render.Vulkan.UseEvidenceCore` | Vulkan 提交/资源用途状态机 | `ULRE.Debug` | — |
| `ULRE.Render.Vulkan` | `inc/hgl/render/vulkan`、`src/Render/Vulkan`，纯 Vulkan 后端 | Vulkan、`ULRE.Debug`、`ULRE.Render.Contracts`、`ULRE.Render.Vulkan.UseEvidenceCore`、`ULRE.ShaderRuntimeContract` | DebugBridge 开启时 `nlohmann_json`、`CMUtil` |
| `ULRE.Render.DebugBridge` | `inc/hgl/render/diagnostics`、`src/Render/DebugBridge`，可选诊断桥 | 无（实现目标） | `ULRE.Render.Vulkan`、`ULRE.ECS.Core`、`ULRE.Debug`、`ULRE.Render.Contracts`、`CMUtil`、`nlohmann_json`；受 `ULRE_ENABLE_DEBUG_BRIDGE` 控制 |
| `ULRE.ShaderRuntimeContract` | 运行时/产物/设备契约 | 无 | 无 GLSL/IO/外部编译器插件 |
| `ULRE.ShaderMaterialData` | 材质/Shader 数据面（配方、采样器预设、产物清单、中立数据） | `ULRE.ShaderRuntimeContract`、`ULRE.Debug`、`ULRE.Render.Contracts` | `CMAssetsManage`、`toml11` |
| `ULRE.ShaderCompiler` | GLSL→SPV/反射插件桥（不依赖 Scene.Vulkan/ECS） | `ULRE.ShaderRuntimeContract`、`ULRE.Scene.Assets`、`ULRE.Debug` | 插件工具路径（经 PUBLIC include 传播） |
| `ULRE.ShaderProgramBuild` | 材质程序构建侧（仅 `ULRE_ENABLE_SHADER_PROGRAM_BUILD=ON`） | `ULRE.ShaderRuntimeContract`、`ULRE.ShaderMaterialData`、`ULRE.Scene.Assets`、`ULRE.ShaderCompiler`、`ULRE.Debug` | 无（发行形态不定义此目标） |
| `ULRE.Scene.Core` | `inc/hgl/scene` 后端无关基础 | `ULRE.Render.Contracts`、`ULRE.ShaderMaterialData`、`CMCore`、`CMMath`、`ULRE.Debug` | `ULRE.MeshOptimizer`、`toml11` |
| `ULRE.Scene.Assets` | `inc/hgl/scene/assets`、`src/Scene/assets` 描述/注册/加载计划 | `ULRE.Scene.Core`、`ULRE.Render.Contracts`、`ULRE.ShaderMaterialData` | `CMAssetsManage`、`CMUtil`、`ULRE.Debug` |
| `ULRE.Scene.Vulkan` | Scene GPU/资源管理与 Vulkan 适配（含 GraphicsContext） | `ULRE.Scene.Core`、`ULRE.Scene.Assets`、`ULRE.Render.Contracts`、`ULRE.Render.Vulkan`、`ULRE.ShaderMaterialData` | `ULRE.MeshOptimizer`、`CMAssetsManage`、`CMUtil`、`CMCore`、`CMMath`、`ULRE.Debug`、`ULRE.ShaderCompiler`、`ULRE.InlineGeometry`、`toml11`、条件 `ULRE.ShaderProgramBuild`（目标存在时）、Windows FreeType 开启时 `Freetype::Freetype`（非 Windows `${FREETYPE_LIBRARIES}`） |
| `ULRE.ECS.Core` | ECS 内核（实体/组件/存储/tick/物理） | `Jolt::Jolt`、`CMCore`、`CMMath`、`ULRE.Debug`、`ULRE.Render.Contracts` | — |
| `ULRE.ECS.Render` | ECS 后端无关渲染准备/描述 | `ULRE.ECS.Core`、`ULRE.Scene.Core`、`ULRE.Scene.Assets`、`ULRE.Render.Contracts`、`ULRE.ShaderMaterialData`、`CMCore`、`CMMath`、`ULRE.Debug` | — |
| `ULRE.ECS.Render.Vulkan` | ECS Vulkan 收集/批处理/管线/GPU 表 | `ULRE.ECS.Render`、`ULRE.ECS.Core`、`ULRE.Scene.Vulkan`、`ULRE.Render.Vulkan`、`ULRE.ShaderMaterialData` | — |
| `ULRE.InlineGeometry` | 内置几何生成器 | 基础 CM 依赖 | 被 `ULRE.Scene.Vulkan` 私有直接链接 |
| `ULRE.WorldAssembly` | OffscreenWorld / LevelLoader / Gizmo 组装接口 | `ULRE.ECS.Core`、`ULRE.ECS.Render`、`ULRE.ECS.Render.Vulkan`、`ULRE.Render.Vulkan` | `ULRE.Scene.Core`、`ULRE.Scene.Assets`、`ULRE.Scene.Vulkan`（静态 PRIVATE 以 LINK_ONLY 传播；公开头不再把 Scene 作为公开使用要求） |
| `ULRE.Work` | `WorkObject` / `WorkManager` / `AppFramework` 宿主运行框架 | 基础/组装目标由消费方声明（`ULRE::Runtime`/`ULRE::Engine` 聚合） | 不参与下层边界回流 |

### 组装与聚合

- `ULRE::Runtime`（`ULRE_Runtime` INTERFACE）：运行时聚合，含 `ULRE.Work`、ECS/Scene/Render/WorldAssembly、`ULRE.ShaderRuntimeContract`、`ULRE.ShaderMaterialData`、`ULRE.ShaderCompiler`、`ULRE.InlineGeometry` 等，**不含** `ULRE.ShaderProgramBuild`。发行形态（`ULRE_ENABLE_SHADER_PROGRAM_BUILD=OFF`）不生成该目标。
- `ULRE::Engine`（`ULRE_Engine` INTERFACE）：开发/工具聚合，等价包含 `ULRE` 与开发形态程序构建目标；示例仍可使用它，但本轮新增的独立窄消费者不加 `ULRE::Engine`。
- 旧聚合 `ULRE.GraphicsContracts`、`ULRE.Vulkan`、`ULRE.SceneGraph`、`ULRE.ECS` 已移除；配置期禁止重新出现。

### 依赖方向（`A ──> B` 表示 A 依赖 B）

```text
Render.Contracts ──> Render.Vulkan ──> Scene.Vulkan ──> ECS.Render.Vulkan ──> WorldAssembly
Render.Contracts ──> Scene.Core ──> Scene.Assets ──> Scene.Vulkan
Render.Contracts ──> ECS.Core ──> ECS.Render ──> ECS.Render.Vulkan
ShaderRuntimeContract ──> Render.Vulkan / ShaderMaterialData / ShaderCompiler
ShaderMaterialData ──> Scene.Core / Scene.Assets / Scene.Vulkan / ECS.Render / ECS.Render.Vulkan
ShaderCompiler ──> Scene.Assets（仅来源路由，不反向进入 Scene.Vulkan）
ShaderProgramBuild ──> ShaderCompiler / ShaderMaterialData / Scene.Assets（仅 ON；Scene.Vulkan 私有条件链接）
Scene.Vulkan ──> ShaderCompiler / InlineGeometry / [ShaderProgramBuild] / [Freetype::Freetype on Windows when ON]
WorldAssembly PUBLIC ──> ECS.Core / ECS.Render / ECS.Render.Vulkan / Render.Vulkan
WorldAssembly PRIVATE ──> Scene.Core / Scene.Assets / Scene.Vulkan
```

### 公开头收窄结果（C3）

| 公开头 | 收窄后仓库头包含闭包 | 公开边界/所有权结论 |
|---|---:|---|
| `inc/hgl/world/assembly/OffscreenWorld.h` | 296 → 18 | 移除 WorldIncludes/管理器/系统/ECS Context 完整头；`struct Impl` 持有 RT 租约 `RenderTargetOwnership`、子世界与系统；公开方法签名不变，返回仍为非拥有借用 |
| `inc/hgl/world/assembly/LevelLoader.h` | 117 → 4 | 移除 Mtl/WorldIncludes/Geometry/Primitive/GlobalSSBO/LevelSpec 等实现头；`RuntimeMaterial/RuntimeNode` 移入 cpp `AutoDelete<Impl>`；`GetNode/GetMaterial` 移除，新增 `GetNodeName/GetNodeEntityID/GetNodePrimitive/GetNodeRecipe` 只读借用访问器；三个 `LevelLoader::Instantiate` 重载不变 |
| `inc/hgl/world/assembly/gizmo/GizmoTypes.h` | 2 → 1 | 移除未用 `VkFwd.h`，枚举/回调/结构不变 |
| `inc/hgl/world/assembly/gizmo/TransformGizmoSystem.h` | 26 → 6 | 仅保留 GizmoTypes/RenderSystem 完整类型；Entity/TransformAccessor 前向声明；不引入万能上下文 |
| `inc/hgl/world/assembly/gizmo/SunDirectionControlSystem.h` | 26 → 12 | 保留 VectorTypes/RenderSystem/TransformAccessor（值成员需要完整类型）；GizmoECS 前向声明；公开接口/资源路径不变 |
| `inc/hgl/scene/vulkan/GraphicsContext.h` | 168（未改头） | 仅 `ULRE.Scene.Vulkan` 公开边保留：Scene.Core/Scene.Assets/ShaderMaterialData/Render.Contracts/Render.Vulkan 均被公开完整类型或公开声明直接需要；实现侧私有依赖补齐 ShaderCompiler/InlineGeometry/条件 ShaderProgramBuild |

### 真实生成链接证据（Windows）

- `out\m8-build-evidence\g3\narrow-consumer-links.txt`：`TestWorldAssemblyOffscreenConsumer`/`LevelConsumer`/`GizmoConsumer` 仅链 `ULRE.WorldAssembly` 的生成闭包（无 `ULRE::Engine`），`TestSceneVulkanContextConsumer` 仅链 `ULRE.Scene.Vulkan` 的生成闭包。两者闭包均含真实静态实现依赖（Scene.Vulkan、ECS.Render.Vulkan、ShaderProgramBuild、ShaderCompiler、InlineGeometry 等），不靠 Engine 或全局 include 补齐。
- `ULRE.WorldAssembly.vcxproj` 对 `Consumer.cpp` 引用数为 0；测试源不被编入库。
- `Freetype::Freetype` 开启时，`TestFontSourceFreeType.vcxproj` 的 Debug `AdditionalDependencies` 含 `E:\vcpkg\installed\x64-windows\debug\lib\freetyped.lib`，Release/其他配置含 `freetype.lib`；默认关闭时 `ULRE.Scene.Vulkan.vcxproj` 无任何 freetype 链接项（`out\m8-build-evidence\g3\freetype-on-link.txt`、`freetype-on-generated-project.txt`、`default-generated-project.txt`）。
- `cmake --build build --config Debug --target ULRE.ModuleBoundaryCheck` 配置期执行全部 CMake 反向链接断言并运行 include/声明检查，exit 0。

## 构建开关矩阵与 Windows FreeType 支线

| 开关/配置 | 默认 | 最终 SHA/支线证据 | 结论/注意 |
|---|---|---|---|
| `ULRE_WIN32_FREETYPE=OFF`（Windows 默认 Win32 GDI） | OFF | 最终 SHA：Scene.Vulkan 工程仅 `FontDataSourceWin.cpp`，freetype 引用 0；`TestFontSourceRegistry` 69 通过/0 失败，`TestFontSourceOwnership`、`TestFontSourceRetirement`、`TestTextRectLayout`、`TestMonoBitmapFontSource` 全 exit 0（`out\m8-build-evidence\g3\*-default.log`） | 默认 Windows 字体路径通过 |
| `ULRE_WIN32_FREETYPE=ON`（Windows 可选 FreeType） | OFF | 最终 SHA：仅 `FontDataSourceFreeType.cpp` 编入；链接 vcpkg `freetyped.lib`/`freetype.lib`；`TestFontSourceFreeType` 32 项断言 exit 0，`TestFontSourceOwnership`/`Retirement`/`TextRectLayout` exit 0 | **已知失败**：`TestFontSourceRegistry` exit 9（38 通过/4 失败）：该测试用点阵资源 `res/font/VGA8.F16` 作为 `RequestFontSource` 探针，FreeType 后端不接受原始点阵文件为 face；非 C3 修改引入，G3 文档任务不改代码。默认 OFF 路径该测试 69/69 通过 |
| FreeType 缺失（`CMAKE_DISABLE_FIND_PACKAGE_Freetype=ON` + `ULRE_WIN32_FREETYPE=ON`） | — | 功能支线提交 `f821972da` 证据（session `files\win-font-ft-negative-config.log`）：`find_package(Freetype REQUIRED)` 配置失败并给出 REQUIRED 不能禁用的明确错误 | 明确失败而非静默降级；最终 SHA 未重复运行负配置（字体 CMake 段未改） |
| `ULRE_ENABLE_SHADER_PROGRAM_BUILD=ON` | ON | 最终 SHA 默认测试树/Release 生成；独立消费者闭包含 `ULRE.ShaderProgramBuild` 与 Scene.Vulkan 私有条件链接；C3-02/C3-03 GPU/关闭套件通过 | 开发形态路径通过 |
| `ULRE_ENABLE_SHADER_PROGRAM_BUILD=OFF` | OFF 切换 | 最终 SHA 在 `out\m8-build-noprog` 重配置并构建 `ULRE.WorldAssembly` exit 0（`out\m8-build-evidence\g3\noprog-final-build.log`）；Scene.Vulkan 的 ShaderProgramManager 编译期宏剥离 ShaderProgramBuild 符号，仅 link 始终构建的 ShaderCompiler/InlineGeometry | 发行形态缺 `ULRE.ShaderProgramBuild` 目标仍可构建/链接；全量运行矩阵未在最终 SHA 重跑 |
| `ULRE_ENABLE_DEBUG_BRIDGE` / `ULRE_ENABLE_DEBUG_VIEW` | 均 ON | 主测试树最终 SHA 两者 ON；`out\m8-build-bridgeonly`（Bridge ON/View OFF）为 M8 既有同修订矩阵树（`3a17ed1b4`），并非最终 SHA 重新全量验证 | 开关存在且配置边界受控；最终 SHA 未重跑 bridgeonly 全量矩阵 |

## Windows 回归汇总

| 范围 | 修订 | 结果 | 证据 |
|---|---|---|---|
| C2 无设备准备/CPU/离屏/GPU/GMM 三轮矩阵 | `ae9d674f3` | 18 项相关 CPU 17 exit 0（`TestCSMIncrementalPass` 既有无关断言失败，`TestTemplateLinkFallback` 既有编译缺失）；正式 GMM 全新冷缓存三轮 exit 0，hits=0/77/77，每轮 51 FRAME/9 SHADOW/4 LIFETIME，唯一 CHECKS_COMPLETE、严格门禁通过、AppFramework Closed/lost=0；`MaterialErrorFallback`/实例阴影/纹理等 GPU 回归 exit 0 | `out\m8-build-evidence\c2-04\summary.md`、`matrix\` |
| C3 组装接口/窄消费者/关卡/关闭/多世界/Gizmo | `b0adcb89f`（验收基线；c3-03 纯验收） | 四个无 Engine 窄目标构建/运行 exit 0；`TestGraphicsContextShutdownCallbacks`、`TestAppFrameworkClose`、`TestGeometryPoolCloseGPU`、`TestOffscreenColorOnlyGPU`、`TestMultiframeOffscreenGPU`、`TestMultiviewIsolationGPU`、`TestMultiWindowOffscreenGPU`（42 checks）、`TestTextureMipStreamRenderGPU`（180 项）、`TestMultiWorldCloseGPU`（76 项、跳过 0）、`TestLevelLoadGPU`、`TestLevelFile`、`TestLevelRefs`、`TestTargetConsumers` 全 exit 0；正常关闭 Closed/lost=0/rt_live=0；`GizmoUsage` 40 帧 GPU 自检 exit 0（buckets=6/authored=4/visible=4，隐藏改变 4234 像素，目标跟随） | `out\m8-build-evidence\c3\summary.md`、`c3-02\summary.md`、`c3-03\summary.md` |
| 边界规则/入口与独立消费者 | `066e8c0f1` | CI 脚本 exit 0（manifest 4 / include+声明 20 / link 13 测试 OK）；实际违规探针 exit 1 后合法 exit 0；`ULRE.ModuleBoundaryCheck` 配置/目标 exit 0；`ctest -L architecture` 6/6 通过（module_boundary_check、材质独立消费者、四个 WorldAssembly/Scene.Vulkan 窄消费者）；`git diff --check` exit 0 | `out\m8-build-evidence\g3-rules\summary.md` |
| Windows 字体开关回归 | `066e8c0f1` | 默认 OFF：5 个字体测试全 exit 0（Registry 69/0）；ON：`TestFontSourceFreeType` 32 项断言、Ownership/Retirement/TextRectLayout exit 0，生成工程仅 FreeType 源且真实链接 vcpkg freetype；ON 的 Registry exit 9 已单列为已知失败；恢复 OFF 后 Registry 再验 69/0 exit 0 | `out\m8-build-evidence\g3\` 全部 `*-default.log`/`*-freetype.log`/`*-restore.log` 与生成工程提取 |

## 跳过 / 已知失败 / 未归因 / 缺证据（单列）

### 跳过与暂缓

- **非 Windows P1/P2**：按用户决定 `blocked`/暂缓；未在真实 Linux/其他非 Windows 环境编译、链接、运行 FreeType/字体或无设备用例；`final-review` 不关闭。Windows 结果不代替跨平台验证。
- `TestCSMIncrementalPass` 等既有失败未重开修复；FreeType ON 只跑指定字体目标，未跑全量 ECS/GPU 套件；`ULRE_WIN32_FREETYPE=ON` 下 `TestMonoBitmapFontSource` 未单独复跑。
- 示例 `BasicLitMeshes` 运行时几何退休 pin 门禁失败（见下）不作为通过证据；关卡成功装载使用 `TestLevelLoadGPU`。

### 已知失败

- `TestCSMIncrementalPass` exit 11：既有无关源码断言（Test 11 `SamplerPreset.cpp` 禁复活 `ClampToEdge`；文件在 `3a17ed1b4..HEAD` 无差异）。
- `TestTemplateLinkFallback` 已由 `50cda39df` 修复包含顺序（`VkFwd.h` 在 `using namespace hgl::render` 之前引入），当前修订编译并运行 exit 0（`out\m8-build-evidence\build-fix-remaining-examples\TestTemplateLinkFallback.log`）。
- 完整 ShaderTooling 门禁在 `93eb85f66` 已知失败：I 模块计数 expected 115/got 123；MV particlequad_4 缺 Stage2/Stage3；DH fwd SPV golden 96312/actual 97028；完整门禁保持红，未删断言/重录 golden。
- `BasicLitMeshes` 有限帧运行 exit -6：关闭阶段 runtime geometry 退休被既有 pin 门禁拒绝（c3-level 已记录）；未改门禁，不作为通过证据。
- Windows FreeType ON 的 `TestFontSourceRegistry` exit 9（最终 `066e8c0f1` 记录）：38 通过/4 失败，探针点阵文件 `VGA8.F16` 被 FreeType 后端拒绝；默认 Win32 GDI 同测试 69/0 通过。此为已知后端/测试输入不匹配，未修改代码。

### 未归因差异

- 替代示例 `PBRGrid` 初始化失败（`[RenderableBuilder] WithPrimitiveAsset failed`）、`CoverageVariants`/`AlphaModes` 像素自检失败；历史日志中的二进制/输入未证明与基线修订对应，保持未归因，不作为基线或通过证据，未放宽阈值或重录。

### 缺证据 / 未在最终修订重跑

- 正式 GMM 三轮矩阵/阴影与纹理全矩阵的最后完整证据在 `ae9d674f3`（C2-04），C3 后的 `b0adcb89f` 做了 C3-03 GPU/关闭套件，但最终功能/测试修订 `066e8c0f1` 未重跑 GMM 三轮矩阵或完整 ShaderTooling 门禁。
- `out\m8-build-bridgeonly`（DebugView OFF/Bridge ON）为 M8 历史同修订证据（`3a17ed1b4`），未在最终 SHA 全量重跑；最终 SHA 只重跑默认 ON 与 noprog 的定向构建/边界/回归。
- FreeType 缺包负配置在功能提交 `f821972da` 验证，未在最终 SHA 重复；`ULRE_ENABLE_SHADER_PROGRAM_BUILD=OFF` 最终 SHA 只验证 `ULRE.WorldAssembly` 构建，未重跑全量 OFF 测试矩阵；非 Windows 无任何运行证据。

## 边界守卫与所有权结论

- `cmake/module_manifests.cmake` 是 Scene/ECS/Shader 归属唯一真源，CMake 配置与 `scripts/check_module_boundaries.py` 共用；未登记/重复/缺失文件直接失败；功能开关与平台只从完整归属派生编译集合。
- `scripts/check_module_boundaries.py` 对 `Render.Contracts`、`ShaderRuntimeContract`、`ShaderMaterialData`、`ShaderCompiler`、`ShaderProgramBuild`、`Render.Vulkan`、`Scene.Core/Assets/Vulkan`、`ECS.Core/Render/Render.Vulkan` 做直接/传递 include 检查，输出完整链；`cmake/module_boundaries_baseline.json` 保持空 exceptions（`Render.Vulkan` 到 Scene/ECS 为 0）。
- 声明/SDK 规则 `cmake/module_declaration_rules.json` 覆盖 ECS.Core、ShaderRuntimeContract、ShaderMaterialData、MaterialPublicHeaders、ShaderCompiler、ShaderProgramBuild，以及 `ULRE.WorldAssembly.PublicHeaders`（禁止公开头传递引入 Scene/材质/WorldIncludes/ECS 后端实现头，允许前向声明）。
- `cmake/module_boundaries.cmake` + `module_link_checks.cmake` 在配置期禁止旧聚合目标、基础模块反向回流、`ULRE.WorldAssembly` 向上链接 Runtime/Engine/Work；检查别名、`LINK_ONLY`、嵌套生成器表达式与静态 PRIVATE 链；无法验证的条件表达式显式失败。`ULRE.ModuleBoundaryCheck`、CTest `module_boundary_check`、CTest `architecture`（含四个窄消费者与材质消费者）和 CI `scripts/ci/check-module-boundaries.ps1` 使用同一 Python 检查入口；workflow 触发路径覆盖全部清单/规则/受检目录。
- 所有权/绕层审计：OffscreenWorld 的 `RenderTargetOwnership`/子世界、LevelLoader 的 `RuntimeMaterial/RuntimeNode` 均在实现侧（`Impl`）持有；公开返回均为非拥有借用；Gizmo 未引入万能上下文或替换资源管理路径；`GraphicsContext.h` 未改且仍由宿主拥有；无新增跨帧借用、提交时序或所有权转移。

## 本地验证入口

```text
python -B scripts\check_module_boundaries.py --repo-root .
python -B scripts\tests\test_module_manifests.py
python -B scripts\tests\test_module_boundaries.py
python -B scripts\tests\test_module_links.py
pwsh -File scripts\ci\check-module-boundaries.ps1
cmake -S . -B build -DULRE_WIN32_FREETYPE=OFF
cmake --build build --config Debug --target ULRE.ModuleBoundaryCheck
ctest --test-dir build -C Debug -L architecture --output-on-failure
```
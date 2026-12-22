# 示例编译依赖治理结果（P15）

## 结果概述

- `example/` 的 114 个示例目标全部改用 `ulre_example_project(...)`，显式声明 `SOURCES`、`LIBS` 与可选 `CAPABILITIES`；不再链接 `ULRE::Engine` 聚合目标。
- 旧 `CreateProject` 入口已移除。目标名字、IDE 分组、MSVC 工作目录/DPI 设置与原行为保持一致。
- `ULRE.Work` 显式声明公共依赖：`CMCoreType`、`CMMath`、`CMCore`、`ULRE.Render.Contracts`、`ULRE.Render.Vulkan`、`ULRE.Scene.Vulkan`、`ULRE.ECS.Render.Vulkan`；私有依赖：`ULRE.Debug`、`CMAssetsManage`、`ULRE.ShaderCompiler`，并按目标是否存在接入 `ULRE.Render.DebugBridge` 与 `ULRE.ShaderProgramBuild`。
- `WorkObject.h`、`AppFramework.h`、`WorkManager.h` 已收敛为前向声明 + 实现细节；公共头不再依赖 ECS/Scene 完整类型。`MaterialRecipe.h` 不再包含 `VertexNodeConfigResolver.h`；`VertexShaderNodeConfig.h` 与 `ShaderSemanticRegistry.h` 归入 `ULRE.ShaderMaterialData` 的清单。
- 新增 `hgl::world::SimpleScene`（`inc/hgl/world/assembly/SimpleScene.h`），普通入门示例 `DrawTriangle`、`SimpleCube` 改用该高层入口；仍通过既有 `GeometryCreater` / `PrimitiveAsset` / ECS 实现，没有新增平行渲染路径。原有 `DrawTriangle` / `SimpleCube` 程序内容、格式、材质与相机配置保留，并补充可选有界运行控制。
- 共享辅助：`FrameDigestData.h` 分离纯数据结构，`ExampleRunBase.h` 承担有界生命周期，`ExampleAppBase.h` 作为保留 GPU 自检/回读钩子的兼容入口；`ExampleBoundedRun.h` 去除 Vulkan/引擎命名空间依赖。

## 能力门控

`ulre_example_project` 支持 `SHADER_PROGRAM_BUILD`、`DEBUG_BRIDGE`、`DEBUG_VIEW`、`PROFILING`。
`example/` 改为始终配置；当前通过 OFF 验证并允许无 shader 构建形态生成/运行的目标：

- `StaticBVHQuery`
- `LoadedFileManagerTest`
- `VerifyAssetPipeline`
- `TextureFormat`
- `SkinAnimExample`
- `MorphTargetExample`
- `PhysicsCollisionExample`

其余需要运行时材质/程序构建能力的示例声明 `SHADER_PROGRAM_BUILD`，在 OFF 形态跳过；
`CullAcceptanceFixture`、`RenderDiagnosticsFixture` 同时声明 `DEBUG_BRIDGE DEBUG_VIEW`。
现有 CTest 注册对目标缺失的情况增加了 `TARGET`/自定义目标依赖保护。

## 回归保护

- `cmake/example_dependency_checks.cmake` 在配置期遍历已声明示例目标，使用
  `ulre_assert_no_link` 禁止通向 `ULRE::Engine` / `ULRE::Runtime` / `ULRE_Engine` /
  `ULRE_Runtime` 的依赖；OFF 形态禁止存在 `ULRE.ShaderProgramBuild` 目标或进入示例链接闭包。
- `scripts/check_example_dependencies.py` 校验显式声明（SOURCES/LIBS/能力）、禁止旧
  `CreateProject`、未知能力、聚合目标与未声明能力的 `ULRE.ShaderProgramBuild` 链接。
- `scripts/tests/test_example_dependencies.py` 覆盖正例及反例：聚合依赖、缺失 LIBS、未知能力、
  旧宏调用、ShaderProgramBuild 缺少能力、CMake 链接检查夹具与 OFF 泄漏夹具。
- `scripts/ci/check-module-boundaries.ps1` 已加入上述脚本与测试调用。

## 验证记录（2026-12-22，Windows / Debug / VS 18 / x64）

- ON 开发树：`cmake -S . -B build-example-cleanup`（`ULRE_ENABLE_SHADER_PROGRAM_BUILD=ON`）配置通过；
  114 个示例目标全部构建成功。
- OFF 发行树：`cmake -S . -B build-example-cleanup-off`（`ULRE_ENABLE_SHADER_PROGRAM_BUILD=OFF`）
  配置通过；上述 7 个无 shader 构建目标构建并运行退出码均为 0，且未生成
  `ULRE.ShaderProgramBuild` 产物。
- `verify-release-form.ps1`（使用开发树现有 `ShaderResourceSchemaRegressionGate` 烘焙夹具、
  OFF 树 `RuntimeFormProbe`）`[PASS]`。
- CTest：`module_boundary_check`、`example_dependency_check`、`LoadedFileManagerTest` 全部通过。
- 有界冒烟：`DrawTriangle`、`SimpleCube`、`GPUDrivenCull`（`GC_SELFCHECK=1`）、
  `PBRMatrix`（`PBRM_SELFCHECK=1`）、`TextureQuad`、`LoadGeometry`、`LoadModel`、
  `Physics01BoxStacking`、`LargeSceneBaselineExample` 退出码均为 0。
- 基线已知行为（原有 `build` 树二进制与新树结果一致，不是本次引入）：`CascadeShadowMap`
  与 `RenderToTexture` 自检退出 1、`DualWorldShadows` 访问冲突、`GPUInstanceStaticParticles`
  访问冲突、`ImpostorShowcase` 自检退出 1；这些既有失败未在本治理任务中修复。
- `LoadModelMeshletPipelineCheck` 为可选自定义目标；显式构建时因当前树缺少生成的模型夹具
  （脚本报告未找到 `.model`）未通过，未将其计入示例构建验收。

## 未覆盖项

其余 107 个 UI/GPU 示例仍需在具备完整运行时 shader cache 的条件下单独验证后才能放入
OFF 形态；未修改 `CM*` 子仓库、`ShaderLibrary`、`res`，未执行 Linux/其他平台或完整人工
GPU 交互验收。

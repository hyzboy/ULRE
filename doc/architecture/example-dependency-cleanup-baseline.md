# 示例编译依赖治理基线（P00）

记录日期：2026-12-22。基线提交为 `refactor/example-dependency-cleanup`，从
`cd0e54667 docs(architecture): record template fallback test fix` 切出。治理期间保留工作树中
原有未跟踪的 `res`、`src/Tools/TexConv`，不对这两个目录做修改。

## 构建配置

现有构建树均使用 Visual Studio 18 2026、x64、`E:/vcpkg/scripts/buildsystems/vcpkg.cmake`，
`ULRE_ENABLE_QT=OFF`、`ULRE_ENABLE_TEXCONV=ON`。`build`、`build-bridge`、`build-off` 的
ShaderProgramBuild、DebugBridge、DebugView、Profiling 均为 ON；`build-profile` 的
DebugBridge 为 OFF，其余上述开关为 ON。后续验收使用独立目录，避免改写已有构建配置。

## 示例目标清单

`example/CMakeLists.txt` 的旧 `CreateProject` 入口无条件链接 `ULRE::Engine`。根
`CMakeLists.txt` 仅在 `ULRE_ENABLE_SHADER_PROGRAM_BUILD=ON` 时进入 `example/`；因此全部
示例目标在开发形态出现，在 OFF 发行形态都不出现。静态清点共 114 个目标，其中
`CullAcceptanceFixture` 和 `RenderDiagnosticsFixture` 另有
`ULRE_ENABLE_DEBUG_BRIDGE AND ULRE_ENABLE_DEBUG_VIEW` 门控。具体配置以实际生成结果为准。

| 目录 | 目标 |
|---|---|
| 2D | Hierarchy2DShowcase、Sprite2DShowcase |
| Animation | SkinRenderExample、SkinAnimExample、MorphTargetExample |
| ApiValidation | StaticBVHQuery、ComputeDispatch、ComputeTransformHierarchy、ComputeIndirectCount |
| Assets | VerifyAssetPipeline、LoadedFileManagerTest、LoadGeometry、LoadModel |
| Benchmark | ChessboardStress、MultiframeSubmissionBench、LargeSceneBaselineExample |
| Billboard | BillboardShowcase、BillboardSpiralShowcase |
| Culling | GPUDrivenCull、CullAcceptanceFixture（Bridge/View 门控） |
| DebugDraw | RenderBoundBox、RenderBoundBoxLineList、RenderDebugLineShapes、RenderSceneCurves、SimplestAxis、PlaneGrid3D |
| Diagnostics | TextureFormat、RenderDiagnosticsFixture（Bridge/View 门控） |
| Environment | AtmosphereSkyMinimal、AtmosphereSkySunGizmo、AtmosphereSkyAmbient、BasicLitSunDirection、IBLEnvironment、IBLEnvironmentMipStream、SkyEnvironmentShowcase、SkyCubeSphere、SkyCubeSphereOct、SkyLambertDome |
| Geometry | MixedBufferMeshes、LineRender、SimpleLineRender、DynamicMeshShowcase、SplineMeshShowcase、SplineCurveEditor、ClusterCutProbe |
| GettingStarted | DrawTriangle、SimpleCube、SimpleSphere |
| Impostor | ImpostorShowcase |
| Instancing | AutoInstance、AutoMergeMaterialInstance、GPUModelChessboard、GPUModelMultiMaterial、GPUInstancedDataRows、GPUInstancedMultiMesh、GPUInstanceBatch、GPUInstanceTextureArray |
| Interaction | GizmoUsage、RayPicking |
| Material | MaterialRecipeEntry、PBRMeshTextureArrayGrid、PBRMatrix、PBRAdvanced、SingleSphereMaterialSwitch、BasicLitMeshes、FullPrecisionLitMeshes、CoverageVariants、AlphaModes、MaterialErrorFallback、GLTF_DamagedHelmet、GLTF_FlightHelmet |
| Offscreen | RenderToTexture、RenderToTextureColorDepth、MultiWindowRT、MultiframeTargets、MultiviewSharedWorld |
| Particles | GPUInstanceStaticParticles、GPUInstanceDynamicParticles、GPUParticleSimulation |
| Physics | Physics01BoxStacking、Physics02CapsuleCompound、Physics03KinematicPlatform、Physics04RaycastSensor、PhysicsCollisionExample |
| Shadow | CascadeShadowMap、AlphaTestShadow、DualWorldShadows、CardShadowSelfExclusion、InstanceShadowShowcase |
| Text | TextDraw、DrawMultiLineText、SDFTextEffects、MultiFontSource、TextVertical、TextRectLayout、TextDrawMonoBitmap、TextLiveEditShowcase |
| Texture | TextureQuad、TextureRect、TextureRectArray、TextureArrayStreaming、TextureMipLevels、AsyncTextureUpload、TextureAsync2D、TextureMipStream2D、TextureMipStreamCube、TextureMipStreamOcta、TextureMipStreamAuto、TextureMipStreamArray、TextureAsyncCube、TextureAsyncOcta、TextureAsyncArray |
| Transform | ClockUse、RecursiveCube |

Physics 的 01–04 目标额外编译 `../../src/ecs/tests/PhysicsScenarios.cpp`；`LoadModel` 在
`TARGET GLTFConvert` 且找到 Python 解释器时注册 `LoadModelMeshletPipelineCheck` 自定义目标。
现有 CTest（`BUILD_TESTING=ON`）包含 `LoadedFileManagerTest`；GPU 压测、剔除同步、包围盒
和实例化集成测试另有各自选项门控。

## 直接包含基线

以下统计来自 `example/**/*.cpp` 的全部 114 个入口文件，只表示直接 include，不能代替
符号级链接需求：

- 包含 Vulkan 后端相关头文件（排除仅前向声明的 `VkFwd.h`，也排除共享的
  `InlineGeometry.h`）的目标为 105 个；包含 `WorldAssembly` 头的 16 个目标全部命中。
- 直接使用 `hgl/app` 头的目标为 107 个；`hgl/ecs/render/vulkan` 相关头被 105 个目标包含，
  `hgl/scene/vulkan` 相关头被 99 个目标包含。
- 共享辅助头：`Shared/FrameDigest.h` 被 53 个入口引用，`Shared/ExampleAppBase.h` 被 50 个，
  `Shared/ExampleBoundedRun.h` 被 23 个，`Shared/AssetProbe.h` 被 5 个，
  `Physics/PhysicsAppCommon.h` 被 4 个，`Shared/InstancingReadback.h` 被 2 个。
- `ExampleAppBase.h` 直接包含 `WorkObject.h` 和 `FrameDigest.h`；后者又包含 Vulkan 读回、
  格式、交换链渲染目标、哈希和文件系统头。`WorkObject.h` 则直接包含 ECS、Scene 和 Vulkan
  头文件。

代表目标分类：

| 类型 | 代表 | 已知直接包含 / 实际含义 |
|---|---|---|
| 轻量 CPU | StaticBVHQuery、LoadedFileManagerTest、VerifyAssetPipeline | 无图形宿主入口；StaticBVHQuery 用数学/核心和日志，LoadedFileManagerTest 用资产和文件/IO，VerifyAssetPipeline 经 AssetProbe 使用核心/Util/文件系统 |
| 入门 | DrawTriangle、SimpleCube | 直接使用 Work、Render.Vulkan、Scene.Vulkan、ECS 和材质数据；不是仅靠单个高层入口即可编译 |
| 场景组合 | CascadeShadowMap、RenderToTexture、DualWorldShadows | 直接使用高度分散的 Scene/ECS/渲染模块；CascadeShadowMap 也通过 `MaterialRecipe.h` 间接带入 `ShaderProgramBuild` 拥有的头文件 |
| 底层诊断 | TextureFormat、GPUDrivenCull、GPUModelMultiMaterial | 需要 Vulkan 枚举/设备、GPU 剔除/缓冲读回或实例化内部数据，应保留底层访问并按真实模块声明链接 |
| 专用能力 | RenderDiagnosticsFixture、CullAcceptanceFixture | 受 DebugBridge 与 DebugView 同时开启的条件约束；不能为了统一入口移除能力门控 |

## 基线运行

使用现有 `build/out/Windows_64_Debug` 产物，外部超时 30 秒、无界示例通过
`ULRE_EXAMPLE_FRAMES=4` 定帧退出：

- `StaticBVHQuery`、`LoadedFileManagerTest`、`VerifyAssetPipeline`、`DrawTriangle` 均退出 0。
- 本轮不修改或覆盖现有构建目录；后续每个工作包重新配置独立构建目录并记录实际验证结果。
- 未在 P00 执行 GPU 压力、多窗口、物理或诊断交互示例的完整人工验收；这些作为后续迁移
  包的对应验收条件保留，不将未运行项记为通过。

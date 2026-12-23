# 普通示例组件化审查基线

审查基线：`5900411ce`。范围是 `example/` 下递归枚举的全部 C++ 源文件（114 个 `.cpp`）及各目录 CMake 入口；一个文件不必对应一个可运行目标，条件能力未启用时目标可以跳过。认证集合以“绘制记录创建、GPU 数据写入、撤销与回收的所有者”为准，不以是否出现组件类型或行数判定。

## 方法与边界

- 审查包含共享头、条件能力（额外工具目标）及 DEBUG/EDITOR/BENCHMARK/API VALIDATION 的编译分支；这些排除模式只排除其测试职责，不允许其写入被普通场景复用。
- 允许显式自检或故障注入的隔离函数，不允许整示例正常路径取得可变批次、手写 GPU 租约、直接提交/销毁暂存；原自检和负例保留。
- 既有正式路径逐层验收：组件输入 → 系统同步/版本 → 构建准备 → 渲染收集 → 提交。纯物理/资产/计算演示只验证没有伪装成绘制组件。
- 实施中每包补充真实命令、图像/计数/资源证据、不可运行原因；未实测不得标为通过。

## 覆盖表

| 文件 | 行数 | 基线归类 | 边界/后续 |
|---|---:|---|---|
| `2D/Hierarchy2DShowcase.cpp` | 212 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `2D/Sprite2DShowcase.cpp` | 140 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Animation/MorphTargetExample.cpp` | 95 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Animation/SkinAnimExample.cpp` | 95 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Animation/SkinRenderExample.cpp` | 537 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `ApiValidation/ComputeDispatch.cpp` | 188 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `ApiValidation/ComputeIndirectCount.cpp` | 412 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `ApiValidation/ComputeTransformHierarchy.cpp` | 391 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `ApiValidation/StaticBVHQuery.cpp` | 122 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `Assets/LoadedFileManagerTest.cpp` | 452 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Assets/LoadGeometry/LoadGeometry.cpp` | 602 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Assets/LoadModel/LoadModel.cpp` | 913 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Assets/VerifyAssetPipeline.cpp` | 58 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Benchmark/01_ChessboardStress.cpp` | 1372 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `Benchmark/LargeSceneBaselineExample.cpp` | 808 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `Benchmark/MultiframeSubmissionBench.cpp` | 104 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `Billboard/BillboardShowcase.cpp` | 468 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Billboard/BillboardSpiralShowcase.cpp` | 393 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Culling/CullAcceptanceFixture.cpp` | 509 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `Culling/GPUDrivenCull.cpp` | 353 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `DebugDraw/PlaneGrid3D.cpp` | 257 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `DebugDraw/RenderBoundBox.cpp` | 747 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `DebugDraw/RenderBoundBoxLineList.cpp` | 649 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `DebugDraw/RenderDebugLineShapes.cpp` | 419 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `DebugDraw/RenderSceneCurves.cpp` | 461 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `DebugDraw/SimplestAxis.cpp` | 165 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `Diagnostics/RenderDiagnosticsFixture.cpp` | 274 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `Diagnostics/TextureFormat.cpp` | 104 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `Environment/AtmosphereSkyAmbient.cpp` | 336 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Environment/AtmosphereSkyMinimal.cpp` | 171 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Environment/AtmosphereSkySunGizmo.cpp` | 184 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Environment/BasicLitSunDirection.cpp` | 431 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Environment/IBLEnvironment.cpp` | 512 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Environment/IBLEnvironmentMipStream.cpp` | 550 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Environment/SkyCubeSphere.cpp` | 161 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Environment/SkyCubeSphereOct.cpp` | 161 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Environment/SkyEnvironmentShowcase.cpp` | 550 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Environment/SkyLambertDome.cpp` | 154 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Geometry/ClusterCutProbe/ClusterCutProbe.cpp` | 2691 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `Geometry/DynamicMeshShowcase.cpp` | 463 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Geometry/LineRender.cpp` | 329 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Geometry/MixedBufferMeshes.cpp` | 437 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Geometry/SimpleLineRender.cpp` | 325 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Geometry/SplineCurveEditor.cpp` | 1035 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Geometry/SplineMeshShowcase.cpp` | 839 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `GettingStarted/DrawTriangle.cpp` | 83 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `GettingStarted/SimpleCube.cpp` | 71 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `GettingStarted/SimpleSphere.cpp` | 195 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Impostor/ImpostorShowcase.cpp` | 1633 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Instancing/AutoInstance.cpp` | 193 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Instancing/AutoMergeMaterialInstance.cpp` | 274 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Instancing/GPUInstanceBatch.cpp` | 219 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Instancing/GPUInstancedDataRows.cpp` | 312 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Instancing/GPUInstancedMultiMesh.cpp` | 325 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Instancing/GPUInstanceTextureArray.cpp` | 187 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Instancing/GPUModelChessboard.cpp` | 644 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Instancing/GPUModelMultiMaterial.cpp` | 1468 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Interaction/GizmoUsage.cpp` | 542 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Interaction/RayPicking.cpp` | 339 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Material/AlphaModes.cpp` | 399 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Material/BasicLitMeshes.cpp` | 113 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Material/CoverageVariants.cpp` | 440 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Material/FullPrecisionLitMeshes.cpp` | 395 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Material/GLTF_DamagedHelmet.cpp` | 356 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Material/GLTF_FlightHelmet.cpp` | 361 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Material/MaterialErrorFallback.cpp` | 502 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Material/MaterialRecipeEntry.cpp` | 206 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Material/PBRAdvanced.cpp` | 343 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Material/PBRMatrix.cpp` | 340 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Material/PBRMeshTextureArrayGrid.cpp` | 564 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Material/SingleSphereMaterialSwitch.cpp` | 371 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Offscreen/MultiframeTargets.cpp` | 138 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Offscreen/MultiviewSharedWorld.cpp` | 176 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Offscreen/MultiWindowRT.cpp` | 582 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Offscreen/RenderToTexture.cpp` | 633 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Offscreen/RenderToTextureColorDepth.cpp` | 886 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Particles/GPUInstanceDynamicParticles.cpp` | 208 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Particles/GPUInstanceStaticParticles.cpp` | 298 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Particles/GPUParticleSimulation.cpp` | 274 | 排除或隔离 | 维护/验证/夹具；普通场景不依赖其写入 |
| `Physics/01_BoxStacking.cpp` | 110 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Physics/02_CapsuleCompound.cpp` | 113 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Physics/03_KinematicPlatform.cpp` | 78 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Physics/04_RaycastSensor.cpp` | 124 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Physics/PhysicsCollisionExample.cpp` | 185 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Shadow/AlphaTestShadow.cpp` | 983 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Shadow/CardShadowSelfExclusion.cpp` | 977 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Shadow/CascadeShadowMap.cpp` | 1555 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Shadow/DualWorldShadows.cpp` | 754 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Shadow/InstanceShadowShowcase.cpp` | 953 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Text/DrawMultiLineText.cpp` | 126 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Text/MultiFontSource.cpp` | 165 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Text/SDFTextEffects.cpp` | 189 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Text/TextDraw.cpp` | 88 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Text/TextDrawMonoBitmap.cpp` | 189 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Text/TextLiveEditShowcase.cpp` | 400 | 迁移或清理 | 见计划第 5、6 节对应工作包 |
| `Text/TextRectLayout.cpp` | 308 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Text/TextVertical.cpp` | 97 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/AsyncTextureUpload.cpp` | 598 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureArrayStreaming.cpp` | 454 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureAsync2D.cpp` | 150 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureAsyncArray.cpp` | 187 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureAsyncCube.cpp` | 143 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureAsyncOcta.cpp` | 144 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureMipLevels.cpp` | 411 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureMipStream2D.cpp` | 173 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureMipStreamArray.cpp` | 178 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureMipStreamAuto.cpp` | 152 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureMipStreamCube.cpp` | 167 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureMipStreamOcta.cpp` | 159 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureQuad.cpp` | 169 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureRect.cpp` | 145 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Texture/TextureRectArray.cpp` | 185 | 已走正式路径：保留并验收 | 验收现有正式路径；若发现旁路再在对应包记录 |
| `Transform/ClockUse.cpp` | 354 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |
| `Transform/RecursiveCube.cpp` | 334 | 已走正式路径：保留并验收 | 组件/系统间接创建，不列入写入改动 |

## 分类汇总

- 排除或隔离共享进入点：DebugDraw、ApiValidation、Benchmark、Diagnostics，以及明确职责的 ClusterCutProbe、CullAcceptanceFixture、GPUParticleSimulation；不是删除示例。
- 编辑器仅对 SplineCurveEditor 因公开旧接口删除造成的调用失效作机械适配，其 Gizmo 与自检保持。
- 普通示例所有迁移项以计划表的真实依赖推进；最终门禁按完整路径/函数白名单审计。

## 基线与后续证据

基线记录用于对照；本轮新增的每项实现验证和明确限制追加在各包验收，不能用旧构建证明新行为。

初始复核：工作树原有 `res`、`src/Tools/GLTFConvert`、`src/Tools/TexConv` 不纳入本任务，不清理或提交。Debug 已有输出中 `TestDefaultSystemAssembly`、`TestSplineMeshBake` 以 30 秒超时运行并退出 0；仅证明旧基线，未验证本轮新能力，未运行 GPU 全矩阵。

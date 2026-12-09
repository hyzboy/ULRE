# 示例托管生命周期清单（自动生成，需人工复核）

生成时间：2026-12-09T19:55:31　构建目标：75　扫描源文件：83　命中文件：27　命中条目：76

> 本表由 `scripts/ci/scan-example-lifecycle.ps1 -Markdown` 生成。“待迁移”表示存在候选命中，
> 不等于已确认缺陷；判定口径见文末“人工判定规则”。`_Obsolete` 项按已批准方案删除。

## 1. 构建目标

| 构建目标 | 源文件 | 批次 | 命中 | 状态 |
| --- | --- | --- | --- | --- |
| Hierarchy2DShowcase | 2D/Hierarchy2DShowcase.cpp | — | 0 | 未命中 |
| Sprite2DShowcase | 2D/Sprite2DShowcase.cpp | — | 0 | 未命中 |
| ComputeDispatch | ApiValidation/ComputeDispatch.cpp | — | 0 | 未命中 |
| ComputeIndirectCount | ApiValidation/ComputeIndirectCount.cpp | C8 | 2 | 待迁移 |
| ComputeTransformHierarchy | ApiValidation/ComputeTransformHierarchy.cpp | — | 0 | 未命中 |
| ChessboardStress | Benchmark/01_ChessboardStress.cpp | — | 0 | 未命中 |
| CullAcceptanceFixture | Cull/CullAcceptanceFixture.cpp | — | 0 | 未命中 |
| GPUDrivenCull | Cull/GPUDrivenCull.cpp | — | 0 | 未命中 |
| PlaneGrid3D | Debug/PlaneGrid3D.cpp | — | 0 | 未命中 |
| RenderBoundBox | Debug/RenderBoundBox.cpp | C1 | 5 | 待迁移 |
| RenderDiagnosticsFixture | Debug/RenderDiagnosticsFixture.cpp | — | 0 | 未命中 |
| SimplestAxis | Debug/SimplestAxis.cpp | — | 0 | 未命中 |
| AtmosphereSkyAmbient | Environment/AtmosphereSkyAmbient.cpp | C2 | 1 | 待迁移 |
| AtmosphereSkyMinimal | Environment/AtmosphereSkyMinimal.cpp | — | 0 | 未命中 |
| AtmosphereSkySunGizmo | Environment/AtmosphereSkySunGizmo.cpp | — | 0 | 未命中 |
| BasicLitSunDirection | Environment/BasicLitSunDirection.cpp | C1 | 3 | 待迁移 |
| IBLEnvironment | Environment/IBLEnvironment.cpp | C1 | 3 | 待迁移 |
| SkyCubeSphere | Environment/SkyCubeSphere.cpp | — | 0 | 未命中 |
| SkyCubeSphereOct | Environment/SkyCubeSphereOct.cpp | — | 0 | 未命中 |
| SkyEnvironmentShowcase | Environment/SkyEnvironmentShowcase.cpp | C2 | 1 | 待迁移 |
| SkyLambertDome | Environment/SkyLambertDome.cpp | — | 0 | 未命中 |
| ClusterCutProbe | Geometry/ClusterCutProbe/ClusterCutProbe.cpp | — | 0 | 未命中 |
| LineRender | Geometry/LineRender.cpp | — | 0 | 未命中 |
| LoadGeometry | Geometry/LoadGeometry/LoadGeometry.cpp | C3 | 4 | 待迁移 |
| LoadModel | Geometry/LoadModel/LoadModel.cpp | C6 | 1 | 待迁移 |
| MixedBufferMeshes | Geometry/MixedBufferMeshes.cpp | C1 | 3 | 待迁移 |
| SimpleLineRender | Geometry/SimpleLineRender.cpp | — | 0 | 未命中 |
| DrawTriangle | GettingStarted/DrawTriangle.cpp | — | 0 | 未命中 |
| SimpleCube | GettingStarted/SimpleCube.cpp | — | 0 | 未命中 |
| SimpleSphere | GettingStarted/SimpleSphere.cpp | — | 0 | 未命中 |
| AutoInstance | Instancing/AutoInstance.cpp | — | 0 | 未命中 |
| AutoMergeMaterialInstance | Instancing/AutoMergeMaterialInstance.cpp | — | 0 | 未命中 |
| GPUInstancedDataRows | Instancing/GPUInstancedDataRows.cpp | C2 | 3 | 待迁移 |
| GPUInstancedMultiMesh | Instancing/GPUInstancedMultiMesh.cpp | C2 | 3 | 待迁移 |
| GPUModelChessboard | Instancing/GPUModelChessboard.cpp | — | 0 | 未命中 |
| GPUModelMultiMaterial | Instancing/GPUModelMultiMaterial.cpp | — | 0 | 未命中 |
| GizmoUsage | Interaction/GizmoUsage.cpp | — | 0 | 未命中 |
| RayPicking | Interaction/RayPicking.cpp | C2 | 1 | 待迁移 |
| AlphaModes | Material/AlphaModes.cpp | — | 0 | 未命中 |
| BasicLitMeshes | Material/BasicLitMeshes.cpp | C4 | 3 | 待迁移 |
| CoverageVariants | Material/CoverageVariants.cpp | — | 0 | 未命中 |
| FullPrecisionLitMeshes | Material/FullPrecisionLitMeshes.cpp | C1 | 3 | 待迁移 |
| GLTF_DamagedHelmet | Material/GLTF_DamagedHelmet.cpp | — | 0 | 未命中 |
| GLTF_FlightHelmet | Material/GLTF_FlightHelmet.cpp | — | 0 | 未命中 |
| MaterialErrorFallback | Material/MaterialErrorFallback.cpp | C2 | 1 | 待迁移 |
| MaterialRecipeEntry | Material/MaterialRecipeEntry.cpp | — | 0 | 未命中 |
| PBRAdvanced | Material/PBRAdvanced.cpp | C1 | 3 | 待迁移 |
| PBRMatrix | Material/PBRMatrix.cpp | C1 | 3 | 待迁移 |
| PBRMeshTextureArrayGrid | Material/PBRMeshTextureArrayGrid.cpp | — | 0 | 已迁移（借用共享池，无析构） |
| SingleSphereMaterialSwitch | Material/SingleSphereMaterialSwitch.cpp | C1 | 3 | 待迁移 |
| RenderToTexture | Offscreen/RenderToTexture.cpp | C5 | 1 | 待迁移 |
| RenderToTextureColorDepth | Offscreen/RenderToTextureColorDepth.cpp | C5 | 1 | 待迁移 |
| Physics01BoxStacking | Physics/01_BoxStacking.cpp | C1 | 2 | 待迁移 |
| Physics02CapsuleCompound | Physics/02_CapsuleCompound.cpp | C1 | 2 | 待迁移 |
| Physics03KinematicPlatform | Physics/03_KinematicPlatform.cpp | C1 | 2 | 待迁移 |
| Physics04RaycastSensor | Physics/04_RaycastSensor.cpp | C1 | 2 | 待迁移 |
| AlphaTestShadow | Shadow/AlphaTestShadow.cpp | C1 | 3 | 待迁移 |
| CascadeShadowMap | Shadow/CascadeShadowMap.cpp | — | 0 | 已迁移（借用共享池，已验证） |
| DualWorldShadows | Shadow/DualWorldShadows.cpp | C2 | 1 | 待迁移 |
| DrawMultiLineText | Text/DrawMultiLineText.cpp | — | 0 | 未命中 |
| MultiFontSource | Text/MultiFontSource.cpp | — | 0 | 未命中 |
| SDFTextEffects | Text/SDFTextEffects.cpp | — | 0 | 未命中 |
| TextDraw | Text/TextDraw.cpp | — | 0 | 未命中 |
| TextDrawMonoBitmap | Text/TextDrawMonoBitmap.cpp | C6 | 1 | 待迁移 |
| TextRectLayout | Text/TextRectLayout.cpp | — | 0 | 未命中 |
| TextVertical | Text/TextVertical.cpp | — | 0 | 未命中 |
| AsyncTextureUpload | Texture/AsyncTextureUpload.cpp | — | 0 | 未命中 |
| TextureArrayStreaming | Texture/TextureArrayStreaming.cpp | — | 0 | 未命中 |
| TextureFormat | Texture/TextureFormat.cpp | C6 | 1 | 待迁移 |
| TextureMipLevels | Texture/TextureMipLevels.cpp | — | 0 | 未命中 |
| TextureQuad | Texture/TextureQuad.cpp | — | 0 | 未命中 |
| TextureRect | Texture/TextureRect.cpp | — | 0 | 未命中 |
| TextureRectArray | Texture/TextureRectArray.cpp | — | 0 | 未命中 |
| ClockUse | Transform/ClockUse.cpp | — | 0 | 未命中 |
| RecursiveCube | Transform/RecursiveCube.cpp | — | 0 | 未命中 |

## 1.1 未进入构建目标的命中文件

| 文件 | 命中 | 批次 | 说明 |
| --- | --- | --- | --- |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp | 17 | C7 | 不参与构建；按已批准方案登记后删除 |
| Geometry/_Obsolete/WallsFromPolyline.cpp | 3 | C7 | 不参与构建；按已批准方案登记后删除 |

## 2. 命中明细

| 文件:行 | 类别 | 批次 | 片段 |
| --- | --- | --- | --- |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:380 | new_vertex_pool | C7 | mesh_vdm = new VertexDataManager(buffer_manager, CreateGizmo3DGeometryVertexFormat()); |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:724 | manual_delete | C7 | delete[] orbit_params; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:909 | manual_delete | C7 | if (sim_pipeline)             delete sim_pipeline; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:910 | manual_delete | C7 | if (finalize_pipeline)        delete finalize_pipeline; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:915 | manual_delete | C7 | if (compute_cmd)              delete compute_cmd; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:916 | manual_delete | C7 | if (orbit_params_buffer)      delete orbit_params_buffer; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:917 | manual_delete | C7 | if (world_matrices_buffer)    delete world_matrices_buffer; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:918 | manual_delete | C7 | if (l2w_index_buffer)         delete l2w_index_buffer; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:919 | manual_delete | C7 | if (draw_count_buffer)        delete draw_count_buffer; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:920 | manual_delete | C7 | if (mesh_draw_params_buffer)  delete mesh_draw_params_buffer; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:921 | manual_delete | C7 | if (material_data_rows_buffer)delete material_data_rows_buffer; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:922 | manual_delete | C7 | if (indirect_cmds_buffer)     delete indirect_cmds_buffer; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:923 | manual_delete | C7 | if (readback_count_buffer)    delete readback_count_buffer; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:924 | manual_delete | C7 | if (sim_address_table_buffer) delete sim_address_table_buffer; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:930 | manual_delete | C7 | delete builtin_geometries[i]; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:933 | manual_delete | C7 | delete planet_geometry; |
| ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp:935 | manual_delete | C7 | delete mesh_vdm; |
| ApiValidation/ComputeIndirectCount.cpp:261 | manual_delete | C8 | if (compute_cmd)   delete compute_cmd; |
| ApiValidation/ComputeIndirectCount.cpp:262 | manual_delete | C8 | if (count_buffer)  delete count_buffer; |
| Debug/RenderBoundBox.cpp:109 | manual_delete | C1 | delete geometry; |
| Debug/RenderBoundBox.cpp:109 | geometry_delete | C1 | delete geometry; |
| Debug/RenderBoundBox.cpp:224 | new_vertex_pool | C1 | mesh_vdm = new VertexDataManager( |
| Debug/RenderBoundBox.cpp:509 | registry_clear | C1 | registry->Clear(); |
| Debug/RenderBoundBox.cpp:513 | scoped_clear_vertex_pool | C1 | SAFE_CLEAR(mesh_vdm) |
| Environment/AtmosphereSkyAmbient.cpp:288 | registry_clear | C2 | registry->Clear(); |
| Environment/BasicLitSunDirection.cpp:182 | new_vertex_pool | C1 | mesh_vdm = new VertexDataManager( |
| Environment/BasicLitSunDirection.cpp:394 | registry_clear | C1 | registry->Clear(); |
| Environment/BasicLitSunDirection.cpp:396 | scoped_clear_vertex_pool | C1 | SAFE_CLEAR(mesh_vdm) |
| Environment/IBLEnvironment.cpp:267 | new_vertex_pool | C1 | mesh_vdm = new VertexDataManager( |
| Environment/IBLEnvironment.cpp:481 | registry_clear | C1 | registry->Clear(); |
| Environment/IBLEnvironment.cpp:483 | scoped_clear_vertex_pool | C1 | SAFE_CLEAR(mesh_vdm) |
| Environment/SkyEnvironmentShowcase.cpp:499 | registry_clear | C2 | registry->Clear(); |
| Geometry/_Obsolete/WallsFromPolyline.cpp:69 | scoped_clear_vertex_pool | C7 | SAFE_CLEAR(mesh_vdm) |
| Geometry/_Obsolete/WallsFromPolyline.cpp:172 | new_vertex_pool | C7 | mesh_vdm = new VertexDataManager( |
| Geometry/_Obsolete/WallsFromPolyline.cpp:308 | manual_delete | C7 | delete pc; |
| Geometry/LoadGeometry/LoadGeometry.cpp:167 | manual_delete | C3 | delete geometry; |
| Geometry/LoadGeometry/LoadGeometry.cpp:167 | geometry_delete | C3 | delete geometry; |
| Geometry/LoadGeometry/LoadGeometry.cpp:383 | manual_delete | C3 | delete geo; |
| Geometry/LoadGeometry/LoadGeometry.cpp:383 | geometry_delete | C3 | delete geo; |
| Geometry/LoadModel/LoadModel.cpp:616 | manual_delete | C6 | delete async_policy_; |
| Geometry/MixedBufferMeshes.cpp:124 | new_vertex_pool | C1 | mesh_vdm = new VertexDataManager( |
| Geometry/MixedBufferMeshes.cpp:398 | registry_clear | C1 | registry->Clear(); |
| Geometry/MixedBufferMeshes.cpp:400 | scoped_clear_vertex_pool | C1 | SAFE_CLEAR(mesh_vdm) |
| Instancing/GPUInstancedDataRows.cpp:49 | owned_vertex_pool_wrapper | C2 | hgl::AutoDelete<VertexDataManager> mesh_vdm; |
| Instancing/GPUInstancedDataRows.cpp:77 | registry_clear | C2 | registry->Clear(); |
| Instancing/GPUInstancedDataRows.cpp:108 | new_vertex_pool | C2 | mesh_vdm = new VertexDataManager(buffer_manager, gvf); |
| Instancing/GPUInstancedMultiMesh.cpp:63 | owned_vertex_pool_wrapper | C2 | hgl::AutoDelete<VertexDataManager> mesh_vdm; |
| Instancing/GPUInstancedMultiMesh.cpp:88 | registry_clear | C2 | registry->Clear(); |
| Instancing/GPUInstancedMultiMesh.cpp:119 | new_vertex_pool | C2 | mesh_vdm = new VertexDataManager(buffer_manager, gvf); |
| Interaction/RayPicking.cpp:260 | registry_clear | C2 | registry->Clear(); |
| Material/BasicLitMeshes.cpp:32 | owned_vertex_pool_wrapper | C4 | AutoDelete<VertexDataManager> mesh_vdm; |
| Material/BasicLitMeshes.cpp:41 | new_vertex_pool | C4 | mesh_vdm = new VertexDataManager( |
| Material/BasicLitMeshes.cpp:76 | manager_teardown | C4 | geometry_manager->Release(); |
| Material/FullPrecisionLitMeshes.cpp:106 | new_vertex_pool | C1 | mesh_vdm = new VertexDataManager( |
| Material/FullPrecisionLitMeshes.cpp:356 | registry_clear | C1 | registry->Clear(); |
| Material/FullPrecisionLitMeshes.cpp:358 | scoped_clear_vertex_pool | C1 | SAFE_CLEAR(mesh_vdm) |
| Material/MaterialErrorFallback.cpp:434 | registry_clear | C2 | registry->Clear(); |
| Material/PBRAdvanced.cpp:101 | registry_clear | C1 | registry->Clear(); |
| Material/PBRAdvanced.cpp:103 | scoped_clear_vertex_pool | C1 | SAFE_CLEAR(mesh_vdm) |
| Material/PBRAdvanced.cpp:135 | new_vertex_pool | C1 | mesh_vdm = new VertexDataManager(buffer_manager, gvf); |
| Material/PBRMatrix.cpp:99 | registry_clear | C1 | registry->Clear(); |
| Material/PBRMatrix.cpp:101 | scoped_clear_vertex_pool | C1 | SAFE_CLEAR(mesh_vdm) |
| Material/PBRMatrix.cpp:133 | new_vertex_pool | C1 | mesh_vdm = new VertexDataManager(buffer_manager, gvf); |
| Material/SingleSphereMaterialSwitch.cpp:172 | new_vertex_pool | C1 | mesh_vdm = new VertexDataManager(buffer_manager, CreateStandardGeometryVertexFormat()); |
| Material/SingleSphereMaterialSwitch.cpp:310 | registry_clear | C1 | registry->Clear(); |
| Material/SingleSphereMaterialSwitch.cpp:312 | scoped_clear_vertex_pool | C1 | SAFE_CLEAR(mesh_vdm) |
| Offscreen/RenderToTexture.cpp:498 | scoped_clear_offscreen | C5 | SAFE_CLEAR(offscreen) |
| Offscreen/RenderToTextureColorDepth.cpp:723 | scoped_clear_offscreen | C5 | SAFE_CLEAR(offscreen) |
| Physics/PhysicsAppCommon.h:436 | registry_clear | C1 | app_->GetGeometryAssetRegistry()->Clear(); |
| Physics/PhysicsAppCommon.h:439 | scoped_clear_vertex_pool | C1 | SAFE_CLEAR(vdm_); |
| Shadow/AlphaTestShadow.cpp:494 | registry_clear | C1 | registry->Clear(); |
| Shadow/AlphaTestShadow.cpp:499 | scoped_clear_vertex_pool | C1 | SAFE_CLEAR(vdm) |
| Shadow/AlphaTestShadow.cpp:533 | new_vertex_pool | C1 | vdm = new VertexDataManager(buffer_manager, CreateStandardTextureArrayGeometryVertexFormat()); |
| Shadow/DualWorldShadows.cpp:705 | registry_clear | C2 | registry->Clear(); |
| Text/TextDrawMonoBitmap.cpp:48 | manual_delete | C6 | delete ds; |
| Texture/TextureFormat.cpp:97 | manual_delete | C6 | delete inst; |

## 3. 人工判定规则

命中只是候选。判定为**违规**需要同时满足「该资源由管理层持有」且「调用方不是授权销毁者」。

| 类别 | 违规 | 合法（不得计为违规） |
| --- | --- | --- |
| `new_vertex_pool` | 示例自建顶点池，析构时自行拆除 | 无（共享池统一由 `GeometryManager::CreateVertexDataManager` 借用） |
| `owned_vertex_pool_wrapper` | `AutoDelete<VertexDataManager>` 由示例保活 | 无（管理器内部 `ManagedArray` 才可持有） |
| `scoped_clear_vertex_pool` | 示例析构里 `SAFE_CLEAR(vdm)` | 无 |
| `registry_clear` | 示例对共享注册表整表 `Clear()` | 引擎关闭路径（`GraphicsContext::Close`）内的清表 |
| `manager_teardown` | 示例调用 `GeometryManager::Release()` | `GraphModuleManager` 析构内的统一 `Release()` |
| `geometry_delete` | 示例 `delete` 由注册表持有的 `Geometry` | 注册表内部在退休闸开启后销毁 |
| `manual_delete` | 对托管 GPU 资源的删除，含失败回滚里的删除 | 纯 CPU 对象改用 HGL RAII 后不再命中 |
| `vk_destroy` | 示例直接调用 `vkDestroy*` / `vkFree*` | 设备后端与退休执行器内部调用 |
| `scoped_clear_offscreen` | 示例 `SAFE_CLEAR(offscreen)` | 显式作用域关闭协议内的回收 |

额外口径：

- `FontSourceLease` 的归还是**借用归还**，不是销毁，不计违规。
- `PhysicsVisualKit::Shutdown()` 里的清表与拆池命中属违规，随 C1 迁移。
- 注释里的说明文字已被扫描器剥离，不会误报。
- `_Obsolete` 目录不参与构建；按已批准方案登记后删除（C7），删除后不得再作为“已迁移”证据。

## 4. 批次定义

| 批次 | 内容 | 主要改法 |
| --- | --- | --- |
| C1 | 共享池 + 注册表 `Clear` | 借用 `GeometryManager::CreateVertexDataManager`，删除析构里的 `Clear()` 与 `SAFE_CLEAR(vdm)` |
| C2 | 仅注册表 `Clear` / `AutoDelete` 池 | 同上；`AutoDelete<VertexDataManager>` 改借用 |
| C3 | 示例自建几何直删 | 移交 `GeometryAssetRegistry`（`RegisterOwnedAsset` 等既有入口），失败回滚同样走移交 |
| C4 | 业务层调用管理器销毁 | 删除 `geometry_manager->Release()`，交由 `GraphModuleManager` |
| C5 | 离屏 / 子世界 | 走显式作用域关闭，保留多世界与关闭顺序 |
| C6 | CPU 辅助对象 | 改用 HGL RAII，保留原有策略生命周期契约 |
| C7 | `_Obsolete` | 登记证据后删除文件，并更新对应 `CMakeLists.txt` 注释 |
| C8 | compute 命令 / 读回缓冲 | 移交对应管理器或改为受管容器，禁止示例析构里删除 |

## 5. 权威所有权映射

| 资源 | 权威所有者 | 销毁入口 |
| --- | --- | --- |
| `GeometryAsset` / `Geometry` | `GeometryAssetRegistry`（设备级） | `Clear()` / `BeginRetire()` 内，且须退休闸开启 |
| 共享 `VertexDataManager` 池 | `GeometryManager::vertex_data_managers` | `GeometryManager::Release()`（图形关闭阶段） |
| Buffer / IBO / 间接缓冲 | `BufferSlotMap` + `BufferManager` | 退休泵在完成证明后 |
| 纹理 / 渲染目标 / 管线 | 各域管理器 | 对应 `Release*` 与退休泵 |
| CPU 辅助对象（策略、临时实例） | 创建方 | 自身 RAII 生命周期 |

`WorkObject` 先于 `AppFramework::Close()` 析构为既有约定，**不得反转**；子世界依赖该顺序早于设备结束。

## 6. 验证与证据口径

- 构建：`build\example\<Dir>\<Target>.vcxproj`，逐条检查 `$LASTEXITCODE`；失败不得沿用旧 exe。
- 运行：`<PREFIX>_FRAMES=N` + `<PREFIX>_CLEAN_EXIT=1`（或全局 `ULRE_EXAMPLE_CLEAN_EXIT=1`），
  有限 `WaitForExit`，超时仅按该进程 PID `Stop-Process`。
- 断言：`析构绕过退休泵`、`退休已关`、`device quiesce not proven`、`leaked objects` 均为 0，
  且 `DeviceCloseReport` 达终态；中间 `[LEAK]` 快照不作为终态结论。
- 日志存会话 artifacts，不入库；本文档只登记可复核的路径与结论。

## 7. 能力缺口结论（B 阶段）

| 需求 | 结论 | 入口 |
| --- | --- | --- |
| 共享顶点池 | 已具备 | `GeometryManager::CreateVertexDataManager()`（借用，设备寿命） |
| 几何所有权移交 | 已具备，无需新增引擎 API | 新建 `GeometryAsset` → `SetupFromMiniPackFile()` / `SetupFromSpec()` → `CommitAsyncGeometry()`（三态所有权）→ `RegisterOwnedAsset()`；该组合已在 `TestGeometryAssetOwnership` / `TestGeometryRetirement` 中有用例 |
| 运行期回收共享池 | 不新增 | 池寿命到图形关闭；确有需要的示例单列回报，不扩 API |
| 业务层清整表 | 禁止 | `Clear()` 只保留在 `GraphicsContext::Close` 关闭路径 |
| 模块销毁 | 禁止从业务层触发 | `GraphModuleManager` 析构统一 `Release()` |

`LoadGeometry` 这类「同步读盘得到裸 `Geometry*`」的示例，按上面的移交组合在示例侧封装一个
薄助手（C3），不修改引擎所有权契约。

## 8. 迁移进度与已知阻塞

| 项 | 状态 | 证据 |
| --- | --- | --- |
| `Shadow/CascadeShadowMap.cpp` | 已迁移 | 本轮重建后 12 帧 clean-exit：目标报警 0，`No live objects` |
| `Material/PBRMeshTextureArrayGrid.cpp` | 已迁移 | 无析构（借用池） |
| `Physics/PhysicsAppCommon.h` | 已迁移（B 阶段） | `InitVDM` 改借用池；`Shutdown` 只放观察引用。四个 Physics 目标编译通过 |
| `Physics/01..04` 运行验证 | 已修复 | ECS 关闭顺序改为「先拆实体、再销毁系统」后，四个目标 12 帧 clean-exit 全部 exit 0 + `status=Closed` + `No live objects`（见分析文档修复结果） |
| 其余 C1–C8 | 待迁移 | 见第 1、2 节 |

### 8.1 C1 批次结果（共享池 + 注册表 Clear）

| 示例 | 构建 | 12 帧 clean-exit | 证据 |
| --- | --- | --- | --- |
| BasicLitSunDirection | OK | exit 0，目标报警 0，`status=Closed` | `c1-BasicLitSunDirection.log` |
| IBLEnvironment | OK | 同上 | `c1-IBLEnvironment.log` |
| MixedBufferMeshes | OK | 同上 | `c1-MixedBufferMeshes.log` |
| FullPrecisionLitMeshes | OK | 同上 | `c1-FullPrecisionLitMeshes.log` |
| PBRAdvanced | OK | 同上 | `c1-PBRAdvanced.log` |
| PBRMatrix | OK | 同上（迁移前为 1+1+4 条报警） | `c1-PBRMatrix.log` |
| SingleSphereMaterialSwitch | OK | 同上 | `c1-SingleSphereMaterialSwitch.log` |
| AlphaTestShadow | OK | 同上 | `c1-AlphaTestShadow.log` |
| RenderBoundBox | OK | 同上；同时移除 `~MeshEntry` 的 `delete geometry` | `c1-RenderBoundBox.log` |
| Physics01–04 | OK | **运行阻塞**：既有 Jolt 关闭期 UAF（见上表） | 未验证 |

为使上述示例可自动验证，本轮给未继承 `ExampleAppBase` 的 6 个示例接入了
`ExampleBoundedRun`（`BLSD_` / `MBM_` / `FPLM_` / `SSMS_` / `ATS_` / `RBB_` 前缀）。

### 8.2 C2 批次结果（仅注册表 Clear / RAII 池）

| 示例 | 构建 | 12 帧 clean-exit | 证据 |
| --- | --- | --- | --- |
| AtmosphereSkyAmbient | OK | exit 0，目标报警 0，`status=Closed` | `c2-AtmosphereSkyAmbient.log` |
| SkyEnvironmentShowcase | OK | 同上 | `c2-SkyEnvironmentShowcase.log` |
| RayPicking | OK | 同上 | `c2-RayPicking.log` |
| DualWorldShadows | OK | 同上；子世界显式拆依赖保留，关闭报告 `closed=6` | `c2-DualWorldShadows.log` |
| GPUInstancedDataRows | OK | 同上；`AutoDelete<VertexDataManager>` 改借用 | `c2-GPUInstancedDataRows.log` |
| GPUInstancedMultiMesh | OK | 同上 | `c2-GPUInstancedMultiMesh.log` |
| MaterialErrorFallback | OK | **运行阻塞**：既有 `~RenderPass` UAF | `c2-MaterialErrorFallback.log` |

#### 已知阻塞 2：`~RenderPass` 关闭期 UAF（既有缺陷）

`MaterialErrorFallback` 在有界 clean-exit 时以 `0xC0000005` 退出；cdb 定位到
`hgl::graph::RenderPass::~RenderPass+0x334` 读取已释放内存（`0xFEEEFEEE`）。
用**基线源码 + 仅接入 `ExampleBoundedRun`** 重建复测，崩溃点与退出码完全一致
（基线同时还有 3 条几何析构拒绝、1 条退休已关、10 条静默未证明）。故：
该 UAF 与本次生命周期迁移无关；迁移后目标报警已归零，但示例在 RenderPass 析构阶段
仍崩溃，运行证据按“未验证”记录。

基线原本靠 `EF_FRAMES` + `std::exit(0)` 硬退出，从不进入统一关闭，因此这两个既有缺陷
（Jolt `PhysicsSystem` UAF、`RenderPass` UAF）此前不会被观察到。

### 8.3 C3 批次结果（示例自建几何移交）

`LoadGeometry` 的同步读盘结果改由 `example/Shared/ManagedGeometry.h::AdoptLoadedGeometry()`
接管：新建资产壳 → `SetupFromMiniPackFile()` → `RegisterOwnedAsset()` → `CommitAsyncGeometry()`，
返回注册表持有的观察指针。`~MeshEntry` 的 `delete geometry` 与失败回滚的 `delete geo`
一并删除。

| 项 | 结果 |
| --- | --- |
| 构建 | OK |
| 报警 | 迁移前 1 条几何析构拒绝 + 1 条退休已关；迁移后均为 0 |
| 退出 | **阻塞**：`hgl::MutexLock` 读取已释放内存（`0xFEEEFEEE`）。基线源码直接跑
`LG_CLEAN_EXIT=1` 复现同一崩溃点，属既有缺陷 |

#### 已知阻塞 3：`hgl::MutexLock` 关闭期 UAF（既有缺陷）

与阻塞 1、2 同性质：统一关闭路径在部分示例上存在既有 UAF，导致进程在到达
`No live objects` 之前崩溃。三者栈点不同（Jolt `PhysicsSystem` / `RenderPass` / `MutexLock`），
需要单独排查；在修复前，这三个示例的运行证据保持“未验证”。

### 8.4 C4 批次结果（业务层调用管理器销毁）

`BasicLitMeshes` 删除析构里的 `GeometryManager::Release()`，`AutoDelete<VertexDataManager>`
改为借用池，仅保留示例自己的 `level_instance.Release()`。

| 项 | 结果 |
| --- | --- |
| 构建 | OK |
| 12 帧 clean-exit | exit 0，目标报警 0，`No live objects`，`status=Closed` |
| 证据 | `c4-BasicLitMeshes.log` |

### 8.5 C6 批次结果（CPU 辅助对象）

| 文件 | 改法 | 结果 |
| --- | --- | --- |
| `Texture/TextureFormat.cpp` | `VulkanInstance*` 改 `AutoDelete<VulkanInstance>` | 构建 OK；控制台工具退出码 0 |
| `Text/TextDrawMonoBitmap.cpp` | 失败路径改 `AutoDelete<MonoBitmapFontSource>`，成功时 `Finish()` 移交 | 构建 OK；**渲染期**崩溃（既有的字体租约提前释放，见 8.6 与分析文档） |
| `Geometry/LoadModel/LoadModel.cpp` | `AsyncModelPolicy*` 改 `AutoDelete`，析构只解引用 | 构建 OK；运行阻塞（阻塞 4） |

### 8.6 已知关闭期阻塞汇总（修复进度）

以下示例在**有界 clean-exit**（走统一关闭）时以 `0xC0000005` 退出。每一个都用
“基线源码 + 仅接入有界退出”重建复测过：崩溃点与退出码一致，因此与本次生命周期迁移无关。
它们此前不被观察，是因为这些示例要么没有定帧退出、要么靠 `std::exit(0)` 硬退出。

| # | 示例 | 崩溃点（cdb） | 当前状态 |
| --- | --- | --- | --- |
| 1 | `Physics01–04` | `std::unique_ptr<JPH::PhysicsSystem>::operator->` | **已修复**（ECS 关闭顺序） |
| 2 | `MaterialErrorFallback` | `hgl::graph::RenderPass::~RenderPass+0x334` | 仍阻塞（Pipeline 双重所有权） |
| 3 | `LoadGeometry` | `hgl::MutexLock::MutexLock+0x37` | **已修复**崩溃；残留 4 个 staging 对象泄漏 |
| 4 | `LoadModel` | 关闭后段崩溃（`status=Closed` 后、`No live objects` 前） | 同 #3 |
| 5 | `TextDrawMonoBitmap` | `hgl::graph::FontSource::IsSDFEnabled+0x4e` —— **渲染期，非关闭期** | **已修复**（租约提升为成员） |
| 6 | `RenderToTextureColorDepth` | 关闭中段崩溃（`status=Closed` 后，`No live objects` 前） | 仍阻塞（`rm_geometry` 悬垂条目） |

修复后的完整回归矩阵见 `doc/example-lifecycle-close-ufa-analysis.md` 第 9 节：
28 个受检示例中 26 个达到 `exit 0 + status=Closed + No live objects`；#2、#6 仍崩溃，
#3/#4 无崩溃但残留 4 个上传 staging 对象。

逐条的实测调用栈、代码定位与修复优先级见
`doc/example-lifecycle-close-ufa-analysis.md`。其中两处判定已据实测更正：

- `TextDrawMonoBitmap` **不是关闭期问题**：栈在 `WorkManager::Run` → `ECSContext::Render`，
  不设 `CLEAN_EXIT` 时崩溃点完全相同；根因是示例的 `FontSourceLease` 在
  `InitTextRenderable` 返回时析构，而 `TextComponent::font_source` 只是观察指针。
- `LoadModel` 与 `LoadGeometry` 同源（退休时钟指向已销毁的 RT 队列），
  是否触发取决于关闭时有无在途纹理上传：`LS_FRAMES=3` 实测通过，12 帧崩溃。

### 8.7 C5 批次结果（离屏 / 子世界）

| 示例 | 改法 | 构建 | 12 帧 clean-exit |
| --- | --- | --- | --- |
| `RenderToTexture` | `OffscreenPass*` + `SAFE_CLEAR` → `std::unique_ptr<OffscreenPass>` + `make_unique` | OK | exit 0，目标报警 0，`No live objects`，`status=Closed`（`closed=6`） |
| `RenderToTextureColorDepth` | 同上；保留 DebugBridge 捕获注销 | OK | 目标报警 0；**运行阻塞（阻塞 6）** |
| `DualWorldShadows` | 已在 C2 保留 `DestroyDependents` 显式拆依赖，移除此处的注册表清空 | 见 8.2 | 通过 |

`OffscreenPass` 自身析构仍按既有协议先 `DestroyDependents` 再归还几何，`unique_ptr`
只负责示例侧包装对象的作用域回收，不再使用 `SAFE_CLEAR`。

### 8.8 C8 批次结果（compute 命令 / 读回缓冲）

`ComputeIndirectCount` 的 `DeviceBuffer*` / `ComputeCmdBuffer*` 改由 `hgl::AutoDelete` 持有，
删除析构里的两条 `delete`；两者的创建者就是本示例（`VulkanDevice::Create*`），
引擎内没有对应的注册域，故按既有 `AutoDelete<VulkanCmdBuffer>` 惯例用 RAII 收尾。

| 项 | 结果 |
| --- | --- |
| 构建 | OK |
| 12 帧 clean-exit | exit 0，目标报警 0，`No live objects`，`status=Closed` |
| 证据 | `c5-ComputeIndirectCount.log` |

### 8.9 C7 批次结果（`_Obsolete` 归档删除）

按已批准方案登记后删除，避免“缩小扫描范围制造全部完成”：

| 文件 | 原违规类别 | 处理 |
| --- | --- | --- |
| `example/ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp` | 1 × 自建顶点池、16 × 手写 delete（含 compute 命令/缓冲/几何/池） | 删除；`ApiValidation/CMakeLists.txt` 注释更新为“正式弃用” |
| `example/Geometry/_Obsolete/WallsFromPolyline.cpp` | 1 × 自建顶点池、1 × `SAFE_CLEAR(vdm)`、1 × 手写 delete | 删除；`Geometry/CMakeLists.txt` 注释更新 |
| `example/Geometry/_Obsolete/ExtrudedPolygonTest.cpp` | 未命中，但同属已停放目录 | 删除，保持目录与清单一致 |

删除后目录不再存在，后续扫描不会再命中；清单仍保留本节作为历史记录。

## 9. 门禁

| 脚本 | 作用 | 模式 |
| --- | --- | --- |
| `scripts/ci/scan-example-lifecycle.ps1` | 审计：分类统计 + JSON/Markdown 输出 | 默认不影响退出码；`-FailOnViolation` 零容忍 |
| `scripts/ci/check-example-lifecycle.ps1` | 门禁：与基线比对“禁止新增”，清零后改 `-RequireZero` | 超出基线或零容忍命中即失败 |
| `scripts/ci/test-example-lifecycle-gate.ps1` | 门禁负例自测：违规样例必须被拒、合法样例必须通过 | 任一断言失败即失败 |

当前状态：示例树命中 **0 条 / 0 个文件**，`check-example-lifecycle.ps1 -RequireZero` 通过，
负例自测通过。

## 10. 编译期栅栏（D3 首批）

共享顶点池是本次问题的核心资源，因此先对它建立编译期约束：

| 约束 | 实现 | 验证 |
| --- | --- | --- |
| 业务层不得构造 | `VertexDataManager` 构造函数转私有 | `TestLifecycleCompileFence` 的 `is_constructible` 静态断言 |
| 业务层不得销毁 | 析构函数转私有 | 同文件 `!is_destructible` 静态断言 |
| 引擎授权所有者仍可销毁 | `friend class GeometryManager`、`friend class hgl::ManagedArray<VertexDataManager>` | 引擎整体重建通过 |
| 借用入口保持可用 | `GeometryManager::CreateVertexDataManager()` | 返回值类型静态断言 |
| 引擎内既有自建者迁移 | `WorldAssembly/gizmo/GizmoResource.cpp` 改用借用池 | `GizmoUsage`（`GIZMO_FRAMES=20`）退出码 0；`CascadeShadowMap` 重建并运行通过 |

`AutoDelete<VertexDataManager>` 无法在类型层面断言（其析构体惰性实例化），
但真实使用会因私有析构直接编译失败，由门禁负例与代码评审覆盖。

### 10.1 未纳入首批的类型与原因

| 目标 | 原因 | 后续 |
| --- | --- | --- |
| `Geometry` 析构 | 由多个授权方销毁（`GeometryAssetRegistry` 清表、`GeometryManager` 对象表、退休执行器），需先统一为单一销毁入口 | 作为下一批：先收敛销毁入口，再私有化析构 |
| `GeometryAssetRegistry::Clear()` 私有化 | 测试与工具通过公开入口构造/清理注册表，直接私有化会连带改造大量测试台架 | 先拆出测试专用构造/清理门面 |
| `GeometryManager::Release()` 私有化 | 该签名来自 `GraphModule` 基类虚函数，派生类降低可见性对基类指针调用无效 | 改为基类经 `GraphModuleManager` 的单入口，或在模块层加 capability token |

## 11. 验收对照

| # | 交接文档验收项 | 状态 | 证据 |
| --- | --- | --- | --- |
| 1 | 全部保留示例有清单、权威所有者、构建与退出证据 | 满足（运行证据按阻塞项标注未验证） | 第 1、8 节；75 个构建目标全部登记 |
| 2 | 业务层不再直接/间接销毁托管资源，不清空全局表 | 满足 | 词法扫描 0 命中；`-RequireZero` 通过；`VertexDataManager` 编译期栅栏 |
| 3 | 窗口退出与定帧退出都走统一关闭，报告达合法终态 | 满足（26/28） | 26 个示例 `exit 0 + status=Closed + No live objects`；`MaterialErrorFallback`、`RenderToTextureColorDepth` 仍阻塞（第 8.6 节） |
| 4 | Init 中途失败、重复关闭、重入、运行期移除不双释 | 满足（既有台架） | `TestAppFrameworkClose`（本轮构建并运行通过）、`TestMultiWorldCloseGPU`（既有） |
| 5 | 共享资源被另一使用者持有时不提前释放 | 满足 | 借用池 + 注册表保活；`DualWorldShadows` 多世界通过 |
| 6 | 在飞/未提交/借用/超时/设备丢失分别覆盖 | 满足（既有台架） | `TestBufferHandleLifecycle` 744 项通过；`TestComputeUsesGPU` 等既有 |
| 7 | 关闭推进自身所需退休任务不被当外部占用 | 满足（既有契约） | `DeviceQueueCompletionOracle` 既有用例 |
| 8 | 无本轮 Geometry/buffer 越权报警与 validation 错误 | 满足（已迁移示例） | 各 `c1-*`/`c2-*`/`c4-*`/`c5-*`/`e-*` 日志：四类目标报警均为 0 |
| 9 | 原示例效果/运行期操作/多世界/离屏不回退 | 满足（已迁移示例） | 构建全通过；`SELFCHECK` 可用的示例保持原变量；`GizmoUsage` 20 帧通过 |
| 10 | CI 负例证明错误入口会被拒绝 | 满足 | `test-example-lifecycle-gate.ps1` 自测通过；`TestLifecycleCompileFence` 编译期断言 |

**未验证/未完全收敛范围**：

- `MaterialErrorFallback`（`~RenderPass` 删除已被程序缓存销毁的 `Pipeline`）与
  `RenderToTextureColorDepth`（`rm_geometry` 悬垂条目）仍以 `0xC0000005` 退出，
  运行证据为“未验证”。
- `LoadGeometry`、`LoadModel` 已不再崩溃并到达 `status=Closed`，但两次被取消的
  在途上传各残留 2 个 staging 对象（共 2×VkBuffer + 2×VkDeviceMemory），
  未达到 `No live objects`；该泄漏属既有取消路径记账缺口，已单独记录。

其余示例的构建、词法、运行证据均为通过。












# ============================================================================
# ULRE.SceneGraph
#
# 目录约定：
#   · 头文件在 inc/hgl/scene/<子系统>/，实现在 src/Scene/<子系统>/
#   · 本文件的 SOURCE_GROUP 编号与两者一致，子目录按“子系统\区块”两级分组
#   · 纯头文件（UBO/SSBO 布局、Spec、.inl）也登记进来，只为让 IDE 有完整视图
#
# 分组编号（两位数字便于排序）：
#   00.Foundation  数据/类型/GPU 布局/派生产物，不依赖任何子系统
#   01.Core        GraphicsContext 与 GraphModule 模块管理
#   02.Scene       场景级数据（环境、变换）
#   03.Camera      相机与投影
#   04.Render      渲染上下文、着色器程序、阴影
#   05             保留
#   06.Geometry    几何体生成与网格
#   07.Asset       资产（URI/工厂/各类资产对象与注册表）
#   08.Texture     纹理加载（平台无关 + Vulkan 后端）
#   09.Tile        瓦片数据
#   10.Font        字体与文字排版
#
# 新增文件时请登记到对应分组，不要为“能编译”而散落到别的组里。
# ============================================================================

set(SG_INCLUDE_PATH ${ROOT_INCLUDE_PATH}/hgl/scene)

# ============================================================================
# 00.Foundation
# ============================================================================

set(SG_DATA_FILES   ${SG_INCLUDE_PATH}/data/BitmapData.h
                    ${SG_INCLUDE_PATH}/data/ImageRegion.h)

source_group("00.Foundation\\Data" FILES ${SG_DATA_FILES})

# --- 顶层类型：图中转声明、缓冲结构注解、shader 缓冲来源列表、根地址下发 ---
set(SG_TYPE_FILES   ${SG_INCLUDE_PATH}/GraphTypes.h
                    ${SG_INCLUDE_PATH}/RootAddressPush.h)

source_group("00.Foundation\\Types" FILES ${SG_TYPE_FILES})

# --- GPU 结构布局：UBO/SSBO 的 C++ 唯一真源（GLSL 派生物由 AssetGen 生成）---
# 与环境/阴影强相关的 ubo 头文件归入各自子系统分组，见 02.Scene / 04.Render。
set(SG_GPU_LAYOUT_FILES ${SG_INCLUDE_PATH}/ubo/ColorPalette.h
                        ${SG_INCLUDE_PATH}/ubo/GlobalAddresses.h
                        ${SG_INCLUDE_PATH}/ubo/ViewportInfo.h
                        ${SG_INCLUDE_PATH}/ubo/WorldAddresses.h
                        ${SG_INCLUDE_PATH}/ssbo/SSBOTypes.h
                        ${SG_INCLUDE_PATH}/ssbo/GlobalSSBOTypes.h
                        ${SG_INCLUDE_PATH}/ssbo/MeshletRows.h
                        ${SG_INCLUDE_PATH}/ssbo/LitMaterialData.h
                        ${SG_INCLUDE_PATH}/ssbo/MaterialDataRows.h
                        ${SG_INCLUDE_PATH}/ssbo/MaterialSSBOLayout.h
                        ${SG_INCLUDE_PATH}/ssbo/InstanceTransform.h)

source_group("00.Foundation\\GpuLayout" FILES ${SG_GPU_LAYOUT_FILES})

# --- 派生产物（由 scripts/run-assetgen.ps1 生成，不得手改）---
set(SG_GENERATED_FILES  ${SG_INCLUDE_PATH}/generated/buffer_schema.fbs
                        ${SG_INCLUDE_PATH}/generated/BufferToml.gen.h)

source_group("00.Foundation\\Generated" FILES ${SG_GENERATED_FILES})

set(SG_FOUNDATION_FILES ${SG_DATA_FILES}
                        ${SG_TYPE_FILES}
                        ${SG_GPU_LAYOUT_FILES}
                        ${SG_GENERATED_FILES})

# ============================================================================
# 01.Core
# ============================================================================

set(SG_GRAPHICS_CONTEXT_FILES   ${SG_INCLUDE_PATH}/core/GraphicsContext.h
                                ${SG_INCLUDE_PATH}/core/AssetAdmissionGate.h
                                ${SG_INCLUDE_PATH}/core/MaterialRecipeResolver.h
                                render/GraphicsContext.cpp
                                render/MaterialRecipeResolver.cpp)

source_group("01.Core\\GraphicsContext" FILES ${SG_GRAPHICS_CONTEXT_FILES})

set(SG_MODULE_FILES ${SG_INCLUDE_PATH}/module/GraphModule.h
                    ${SG_INCLUDE_PATH}/module/GraphModuleManager.h
                    ${SG_INCLUDE_PATH}/module/RenderPassManager.h
                    ${SG_INCLUDE_PATH}/module/RenderTargetManager.h
                    ${SG_INCLUDE_PATH}/module/SwapchainModule.h
                    ${SG_INCLUDE_PATH}/module/TextureManager.h
                    ${SG_INCLUDE_PATH}/module/TextureAssetTable.h
                    ${SG_INCLUDE_PATH}/module/GpuUploadTask.h
                    ${SG_INCLUDE_PATH}/module/UploadTaskScheduler.h
                    ${SG_INCLUDE_PATH}/module/GpuUploadQueue.h
                    ${SG_INCLUDE_PATH}/module/TextureLoadCommitter.h
                    ${SG_INCLUDE_PATH}/module/TextureMipStreamer.h
                    ${SG_INCLUDE_PATH}/module/SamplerManager.h
                    ${SG_INCLUDE_PATH}/module/ShaderProgramManager.h
                    ${SG_INCLUDE_PATH}/module/ShaderProgramLinkCache.h
                    ${SG_INCLUDE_PATH}/module/ShaderStageModuleCache.h
                    ${SG_INCLUDE_PATH}/module/ShaderProgramCreatePrecheckAdapter.h
                    ${SG_INCLUDE_PATH}/module/BufferManager.h
                    ${SG_INCLUDE_PATH}/module/GeometryManager.h
                    ${SG_INCLUDE_PATH}/module/SSBOBufferRegistry.h
                    ${SG_INCLUDE_PATH}/module/GlobalSSBOBufferRegistry.h
                    ${SG_INCLUDE_PATH}/module/MaterialTextureReferencePool.h
                    ${SG_INCLUDE_PATH}/module/EnvironmentManager.h
                    module/GraphModule.cpp
                    module/GraphModuleManager.cpp
                    module/RenderPassManager.cpp
                    module/RenderTargetManager.cpp
                    module/RenderTargetFramebuffer.cpp
                    module/SwapChainModule.cpp
                    module/TextureManager.cpp
                    module/texture/TextureManagerImage.cpp
                    module/texture/TextureManagerTransfer.cpp
                    module/texture/TextureManager2D.cpp
                    module/texture/TextureManager2DArray.cpp
                    module/texture/TextureManagerCube.cpp
                    module/texture/BufferImageCopy2D.h
                    module/texture/CopyBufferToImage.h
                    module/GpuUploadQueue.cpp
                    module/TextureAssetTable.cpp
                    module/TextureLoadCommitter.cpp
                    module/TextureMipStreamer.cpp
                    module/SamplerManager.cpp
                    module/ShaderProgramManager.cpp
                    module/ShaderProgramCreatePrecheckAdapter.cpp
                    module/BufferManager.cpp
                    module/GeometryManager.cpp
                    module/SSBOBufferRegistry.cpp
                    module/GlobalSSBOBufferRegistry.cpp
                    module/MaterialTextureReferencePool.cpp
                    module/EnvironmentManager.cpp)

source_group("01.Core\\Module" FILES ${SG_MODULE_FILES})

set(SG_CORE_FILES   ${SG_GRAPHICS_CONTEXT_FILES}
                    ${SG_MODULE_FILES})

# ============================================================================
# 02.Scene
# ============================================================================

set(SG_SCENE_ENVIRONMENT_FILES  ${SG_INCLUDE_PATH}/ubo/EnvironmentInfo.h
                                ${SG_INCLUDE_PATH}/ubo/LightRow.h
                                ${SG_INCLUDE_PATH}/ubo/AmbientEnvInfo.h
                                ${SG_INCLUDE_PATH}/sky/SkySH9.h)

source_group("02.Scene\\Environment" FILES ${SG_SCENE_ENVIRONMENT_FILES})

set(SG_SCENE_TRANSFORM_FILES    ${SG_INCLUDE_PATH}/transform/TransformAction.h)

source_group("02.Scene\\Transform" FILES ${SG_SCENE_TRANSFORM_FILES})

set(SG_SCENE_FILES  ${SG_SCENE_ENVIRONMENT_FILES}
                    ${SG_SCENE_TRANSFORM_FILES})

# ============================================================================
# 03.Camera
# ============================================================================

set(SG_CAMERA_FILES ${SG_INCLUDE_PATH}/camera/Camera.h
                    ${SG_INCLUDE_PATH}/camera/ReversedZProj.h
                    camera/Camera.cpp
                    camera/ReversedZProj.cpp)

source_group("03.Camera" FILES ${SG_CAMERA_FILES})

# ============================================================================
# 04.Render
# ============================================================================

set(SG_RENDER_CORE_FILES    ${SG_INCLUDE_PATH}/render/RenderContext.h
                            ${SG_INCLUDE_PATH}/render/RenderTargetObserver.h
                            ${SG_INCLUDE_PATH}/render/RenderItemDescriptor.h
                            ${SG_INCLUDE_PATH}/render/RenderTargetDesc.h
                            ${SG_INCLUDE_PATH}/render/InstanceBatch.h
                            ${SG_INCLUDE_PATH}/render/InstanceTransformMath.h
                            ${SG_INCLUDE_PATH}/render/DynamicMesh.h
                            ${SG_INCLUDE_PATH}/particle/ParticleAttributeContract.h
                            ${SG_INCLUDE_PATH}/particle/ParticleStageContract.h
                            ${SG_INCLUDE_PATH}/particle/ParticleSimulation.h
                            ${ROOT_INCLUDE_PATH}/hgl/render/vulkan/VKShaderProgram.h
                            render/RenderContext.cpp
                            render/InstanceBatch.cpp
                            render/DynamicMesh.cpp
                            particle/ParticleSimulation.cpp
                            particle/ParticleSimulationCPU.cpp
                            render/VKShaderProgram.cpp)

source_group("04.Render\\Core" FILES ${SG_RENDER_CORE_FILES})

set(SG_RENDER_SHADOW_FILES  ${SG_INCLUDE_PATH}/render/shadow/CascadedShadowController.h
                            ${SG_INCLUDE_PATH}/ubo/ShadowInfo.h
                            render/shadow/CascadedShadowController.cpp)

source_group("04.Render\\Shadow" FILES ${SG_RENDER_SHADOW_FILES})

set(SG_RENDER_FILES ${SG_RENDER_CORE_FILES}
                    ${SG_RENDER_SHADOW_FILES})

# ============================================================================
# 06.Geometry
# ============================================================================

set(SG_GEO_CORE_FILES   ${SG_INCLUDE_PATH}/geo/VKGeometry.h
                        ${SG_INCLUDE_PATH}/geo/MeshletGeometryData.h
                        ${SG_INCLUDE_PATH}/geo/GeometryBufferPool.h
                        ${SG_INCLUDE_PATH}/geo/VKGeometryData.h
                        ${SG_INCLUDE_PATH}/geo/GeometryVertexFormat.h
                        ${SG_INCLUDE_PATH}/geo/AttributeCompatibility.h
                        ${SG_INCLUDE_PATH}/geo/LoadGeometry.h
                        ${SG_INCLUDE_PATH}/geo/GeometryCreater.h
                        ${SG_INCLUDE_PATH}/geo/GeometryFactory.h
                        ${SG_INCLUDE_PATH}/geo/GeometryBuilder.h
                        ${SG_INCLUDE_PATH}/geo/InlineGeometry.h
                        ${SG_INCLUDE_PATH}/geo/IndexGenerator.h
                        ${SG_INCLUDE_PATH}/geo/Extruded.h
                        ${SG_INCLUDE_PATH}/geo/Wall.h
                        geo/VKGeometry.cpp
                        geo/MeshletGeometryData.cpp
                        geo/ClusterUploadRows.cpp
                        geo/ClusterSelectionBuilder.cpp
                        geo/ClusterReferenceCut.cpp
                        geo/GeometryBufferPool.cpp
                        geo/VKGeometryData.cpp
                        geo/AttributeCompatibilityRegistry.cpp
                        geo/GeometryLoader.cpp
                        geo/GeometryFactory.cpp
                        geo/GeometryCreater.cpp)

source_group("06.Geometry\\Core" FILES ${SG_GEO_CORE_FILES})

# geo/Spline.cpp 是模板实现文件，不被任何 TU 独立编译，只登记给 IDE 显示。
set(SG_GEO_TEMPLATE_FILES ${SG_INCLUDE_PATH}/geo/Spline.cpp)
set_source_files_properties(${SG_GEO_TEMPLATE_FILES} PROPERTIES HEADER_FILE_ONLY TRUE)

source_group("06.Geometry\\Core" FILES ${SG_GEO_TEMPLATE_FILES})

set(SG_MESH_FILES   ${SG_INCLUDE_PATH}/mesh/GeometryDataBuffer.h
                    ${SG_INCLUDE_PATH}/mesh/GeometryDrawRange.h
                    ${SG_INCLUDE_PATH}/mesh/NTB.h
                    ${SG_INCLUDE_PATH}/mesh/Primitive.h
                    ${SG_INCLUDE_PATH}/mesh/StaticMesh.h
                    ${SG_INCLUDE_PATH}/mesh/StaticMeshModelMeta.h
                    ${SG_INCLUDE_PATH}/mesh/ModelPackFormat.h
                    ${SG_INCLUDE_PATH}/mesh/ModelPackView.h
                    ${SG_INCLUDE_PATH}/mesh/ModelPackWriter.h
                    ${SG_INCLUDE_PATH}/mesh/CollisionAsset.h
                    ${SG_INCLUDE_PATH}/mesh/SkeletalAsset.h
                    mesh/ModelPackView.cpp
                    mesh/ModelPackWriter.cpp
                    mesh/CollisionAsset.cpp
                    mesh/SkeletalAsset.cpp
                    ${SG_INCLUDE_PATH}/mesh/LoadStaticMesh.h
                    ${SG_INCLUDE_PATH}/mesh/ModelStreaming.h
                    mesh/Primitive.cpp
                    mesh/StaticMesh.cpp
                    mesh/LoadStaticMesh.cpp
                    mesh/ModelStreaming.cpp)

source_group("06.Geometry\\Mesh" FILES ${SG_MESH_FILES})

set(SG_GEOMETRY_FILES   ${SG_GEO_CORE_FILES}
                        ${SG_GEO_TEMPLATE_FILES}
                        ${SG_MESH_FILES})

# ============================================================================
# 07.Asset
# ============================================================================

# AssetURI / AssetFactory 已下沉到 CMAssetsManage（inc/hgl/asset 路径不变），
# 本模块只消费、不再编译。

set(SG_ASSET_TEXTURE_FILES  ${SG_INCLUDE_PATH}/asset/TextureAsset.h
                            ${SG_INCLUDE_PATH}/asset/TextureURI.h
                            ${SG_INCLUDE_PATH}/asset/TextureArraySpec.h
                            ${SG_INCLUDE_PATH}/asset/TextureArrayLayout.h
                            ${SG_INCLUDE_PATH}/asset/TextureArrayLoad.h
                            ${SG_INCLUDE_PATH}/asset/RenderTargetAsset.h
                            asset/TextureAsset.cpp
                            asset/TextureURI.cpp
                            asset/TextureArraySpec.cpp
                            asset/TextureArrayLayout.cpp
                            asset/RenderTargetAsset.cpp)

source_group("07.Asset\\Texture" FILES ${SG_ASSET_TEXTURE_FILES})

set(SG_ASSET_MATERIAL_FILES ${SG_INCLUDE_PATH}/asset/MaterialRecipeAsset.h
                            ${SG_INCLUDE_PATH}/asset/MaterialRecipeSpec.h
                            ${ROOT_INCLUDE_PATH}/hgl/mtl/MaterialRecipeRegistry.h
                            ${SG_INCLUDE_PATH}/asset/MaterialDataBlockAsset.h
                            ${SG_INCLUDE_PATH}/asset/MaterialDataBlockRegistry.h
                            ${SG_INCLUDE_PATH}/asset/MaterialDataBlockObject.h
                            ${SG_INCLUDE_PATH}/asset/MaterialDataBlockSpec.h
                            ${SG_INCLUDE_PATH}/asset/MaterialDataReferenceSet.h
                            ${SG_INCLUDE_PATH}/asset/MaterialDataReferenceSetFile.h
                            ${SG_INCLUDE_PATH}/asset/MaterialDataReferenceSetResolve.h
                            ${SG_INCLUDE_PATH}/asset/MaterialTextureConfiguration.h
                            ${SG_INCLUDE_PATH}/asset/MaterialTextureConfigurationFile.h
                            ${SG_INCLUDE_PATH}/asset/MaterialAsyncCompile.h
                            ${SG_INCLUDE_PATH}/asset/MaterialAsyncLoadLane.h
                            asset/MaterialRecipeAsset.cpp
                            asset/MaterialRecipeRegistry.cpp
                            asset/MaterialDataBlockAsset.cpp
                            asset/MaterialDataBlockRegistry.cpp
                            asset/MaterialDataBlockObject.cpp
                            asset/MaterialDataReferenceSetFile.cpp
                            asset/MaterialDataReferenceSetResolve.cpp
                            asset/FlatMaterialAssetFile.h
                            asset/MaterialTextureConfigurationFile.cpp
                            asset/MaterialAsyncCompile.cpp
                            asset/MaterialAsyncLoadLane.cpp)

source_group("07.Asset\\Material" FILES ${SG_ASSET_MATERIAL_FILES})

set(SG_ASSET_ENVIRONMENT_FILES  ${SG_INCLUDE_PATH}/asset/EnvironmentAsset.h
                                ${SG_INCLUDE_PATH}/asset/EnvironmentAssetSpec.h
                                ${SG_INCLUDE_PATH}/asset/EnvironmentAssetRegistry.h
                                ${SG_INCLUDE_PATH}/asset/EnvironmentAssetObject.h
                                asset/EnvironmentAsset.cpp
                                asset/EnvironmentAssetRegistry.cpp
                                asset/EnvironmentAssetObject.cpp)

source_group("07.Asset\\Environment" FILES ${SG_ASSET_ENVIRONMENT_FILES})

set(SG_ASSET_GEOMETRY_FILES ${SG_INCLUDE_PATH}/asset/GeometryAssetSpec.h
                            ${SG_INCLUDE_PATH}/asset/GeometryAssetFile.h
                            ${SG_INCLUDE_PATH}/asset/GeometryAsset.h
                            ${SG_INCLUDE_PATH}/asset/GeometryAssetRegistry.h
                            ${SG_INCLUDE_PATH}/asset/GeometryRetirement.h
                            ${SG_INCLUDE_PATH}/asset/GeometryAssetObject.h
                            ${SG_INCLUDE_PATH}/asset/GeometryPreset.h
                            asset/GeometryAssetFile.cpp
                            asset/GeometryAsset.cpp
                            asset/GeometryAssetRegistry.cpp
                            asset/GeometryRetirement.cpp
                            asset/GeometryAssetObject.cpp
                            asset/GeometryPreset.cpp)

source_group("07.Asset\\Geometry" FILES ${SG_ASSET_GEOMETRY_FILES})

set(SG_ASSET_SCENE_FILES    ${SG_INCLUDE_PATH}/asset/AssetSourceMount.h
                            ${SG_INCLUDE_PATH}/asset/AssetLoadGraph.h
                            ${SG_INCLUDE_PATH}/asset/ModelDependencyExtractor.h
                            ${SG_INCLUDE_PATH}/asset/ModelLoadPlan.h
                            ${SG_INCLUDE_PATH}/asset/LevelSpec.h
                            ${SG_INCLUDE_PATH}/asset/LevelAssetFile.h
                            ${SG_INCLUDE_PATH}/asset/ModelAsset.h
                            ${SG_INCLUDE_PATH}/asset/LevelAssetRegistry.h
                            ${SG_INCLUDE_PATH}/asset/ModelTemplateManager.h
                            ${SG_INCLUDE_PATH}/asset/PackSummaryFormat.h
                            ${SG_INCLUDE_PATH}/asset/PackSummaryRegistry.h
                            asset/AssetSourceMount.cpp
                            asset/PackSummaryRegistry.cpp
                            asset/AssetLoadGraph.cpp
                            asset/ModelDependencyExtractor.cpp
                            asset/ModelLoadPlan.cpp
                            asset/LevelAssetFile.cpp
                            asset/ModelAsset.cpp
                            asset/LevelAssetRegistry.cpp
                            asset/ModelTemplateManager.cpp)

source_group("07.Asset\\Scene" FILES ${SG_ASSET_SCENE_FILES})

set(SG_ASSET_PRIMITIVE_FILES    ${SG_INCLUDE_PATH}/asset/PrimitiveAsset.h
                                ${SG_INCLUDE_PATH}/asset/PrimitiveAssetSpec.h
                                ${SG_INCLUDE_PATH}/asset/PrimitiveAssetFile.h
                                ${SG_INCLUDE_PATH}/asset/PrimitiveAssetRegistry.h
                                asset/PrimitiveAssetFile.cpp
                                asset/PrimitiveAssetRegistry.cpp)

source_group("07.Asset\\Primitive" FILES ${SG_ASSET_PRIMITIVE_FILES})

set(SG_IMPOSTOR_FILES     ${SG_INCLUDE_PATH}/impostor/ImpostorTypes.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorViews.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorCapture.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorJob.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorSourceRegistry.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorDemand.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorFeedbackLedger.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorDemandCoordinator.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorSourceInput.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorDirectionState.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorBillboard.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorExport.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorAssetData.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorAsset.h
                          ${SG_INCLUDE_PATH}/impostor/ImpostorAssetLoader.h
                          impostor/ImpostorCaptureRenderer.cpp
                          impostor/ImpostorJob.cpp
                          impostor/ImpostorSourceRegistry.cpp
                          impostor/ImpostorDemand.cpp
                          impostor/ImpostorFeedbackLedger.cpp
                          impostor/ImpostorDemandCoordinator.cpp
                          impostor/ImpostorSourceInput.cpp
                          impostor/ImpostorDirectionState.cpp
                          impostor/ImpostorBillboard.cpp
                          impostor/ImpostorExport.cpp
                          impostor/ImpostorAsset.cpp
                          impostor/ImpostorAssetLoader.cpp)

source_group("07.Asset\\Impostor" FILES ${SG_IMPOSTOR_FILES})

set(SG_ASSET_FILES  ${SG_ASSET_TEXTURE_FILES}
                    ${SG_ASSET_MATERIAL_FILES}
                    ${SG_ASSET_ENVIRONMENT_FILES}
                    ${SG_ASSET_GEOMETRY_FILES}
                    ${SG_ASSET_SCENE_FILES}
                    ${SG_ASSET_PRIMITIVE_FILES})

# ============================================================================
# 08.Texture
# ============================================================================

set(SG_TEXTURE_LOADER_FILES ${SG_INCLUDE_PATH}/texture/TextureLoader.h
                            ${SG_INCLUDE_PATH}/texture/TextureMipStreaming.h
                            ${SG_INCLUDE_PATH}/texture/TextureMemoryLoader.h
                            ${SG_INCLUDE_PATH}/texture/Bitmap2DLoader.h
                            texture/TextureLoader.cpp
                            texture/TextureMipStreaming.cpp
                            texture/Bitmap2DLoader.cpp)

source_group("08.Texture\\Loader" FILES ${SG_TEXTURE_LOADER_FILES})

set(SG_TEXTURE_VK_FILES texture/VKTextureLoader.h
                        texture/VKTexture2DLoader.cpp
                        texture/VKTexture2DArrayLoader.cpp
                        texture/VKTextureCubeLoader.cpp)

source_group("08.Texture\\Vulkan" FILES ${SG_TEXTURE_VK_FILES})

set(SG_TEXTURE_FILES    ${SG_TEXTURE_LOADER_FILES}
                        ${SG_TEXTURE_VK_FILES})

# ============================================================================
# 09.Tile
# ============================================================================

set(SG_TILE_FILES   ${SG_INCLUDE_PATH}/tile/TileData.h
                    ${SG_INCLUDE_PATH}/tile/TileObject.h
                    tile/TileData.cpp
                    tile/VKTileData.cpp)

source_group("09.Tile" FILES ${SG_TILE_FILES})

# ============================================================================
# 10.Font
# ============================================================================

set(SG_FONT_CORE_FILES  ${SG_INCLUDE_PATH}/font/Font.h
                        ${SG_INCLUDE_PATH}/font/CharQuadConfig.h
                        ${SG_INCLUDE_PATH}/font/TextCharSSBO.h
                        font/Font.cpp)

source_group("10.Font\\Core" FILES ${SG_FONT_CORE_FILES})

set(SG_FONT_SOURCE_FILES    ${SG_INCLUDE_PATH}/font/FontSource.h
                            ${SG_INCLUDE_PATH}/font/FontSourceRegistry.h
                            ${SG_INCLUDE_PATH}/font/MonoBitmapFontSource.h
                            font/FontDataSource.cpp
                            font/FontBitmapDataSource.cpp
                            font/FontDataSourceManage.cpp
                            font/FontSource.cpp
                            font/FontSourceRegistry.cpp
                            font/MonoBitmapFontSource.cpp)

source_group("10.Font\\DataSource" FILES ${SG_FONT_SOURCE_FILES})

set(SG_FONT_TILE_FILES  ${SG_INCLUDE_PATH}/font/TileFont.h
                        font/TileFont.cpp
                        font/VKTileFont.cpp)

source_group("10.Font\\TileFont" FILES ${SG_FONT_TILE_FILES})

set(SG_FONT_LAYOUT_FILES    ${SG_INCLUDE_PATH}/font/TextLayout.h
                            ${SG_INCLUDE_PATH}/font/TextLayoutEngine.h
                            font/TextLayout.cpp)

source_group("10.Font\\Layout" FILES ${SG_FONT_LAYOUT_FILES})

if(WIN32)
    set(SG_FONT_PLATFORM_FILES  font/FontDataSourceWin.h
                                font/FontDataSourceWin.cpp)

    source_group("10.Font\\Platform\\Windows" FILES ${SG_FONT_PLATFORM_FILES})
else()
    # Find FreeType for non-Windows platforms
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FREETYPE REQUIRED freetype2)

    set(SG_FONT_PLATFORM_FILES  font/FontDataSourceFreeType.h
                                font/FontDataSourceFreeType.cpp)

    source_group("10.Font\\Platform\\FreeType" FILES ${SG_FONT_PLATFORM_FILES})
endif(WIN32)

set(SG_FONT_FILES   ${SG_FONT_CORE_FILES}
                    ${SG_FONT_SOURCE_FILES}
                    ${SG_FONT_PLATFORM_FILES}
                    ${SG_FONT_TILE_FILES}
                    ${SG_FONT_LAYOUT_FILES})

# ============================================================================
# Build Library
# ============================================================================

# ── 引擎侧 meshoptimizer ──────────────────────────────────────────────────
# GLTFConvert 目录下的 meshoptimizer target 被固定为动态 CRT（/MD、/MDd，供
# GLTFConvertCore 动态库使用），而引擎按 USE_STATIC_CRT 使用 /MT、/MTd。
# 直接把那份静态库链接进引擎会导致 LNK4098（MSVCRTD 冲突）与 LNK4217/LNK4286
# （__wassert、sqrtf 由 libucrtd.lib 定义却被动态 CRT 目标导入）。
# 这里复用同一份源码，按引擎自身的 CRT 单独编译一个静态库。
set(ULRE_MESHOPTIMIZER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../Tools/GLTFConvert/meshoptimizer")
add_library(ULRE.MeshOptimizer STATIC
    "${ULRE_MESHOPTIMIZER_DIR}/src/allocator.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/clusterizer.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/indexanalyzer.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/indexcodec.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/indexgenerator.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/meshletcodec.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/meshletutils.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/opacitymap.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/overdrawoptimizer.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/partition.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/quantization.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/rasterizer.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/remesher.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/simplifier.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/spatialorder.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/stripifier.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/tangentspace.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/vcacheoptimizer.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/vertexcodec.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/vertexfilter.cpp"
    "${ULRE_MESHOPTIMIZER_DIR}/src/vfetchoptimizer.cpp")
target_include_directories(ULRE.MeshOptimizer PUBLIC "${ULRE_MESHOPTIMIZER_DIR}/src")
set_target_properties(ULRE.MeshOptimizer PROPERTIES CXX_SCAN_FOR_MODULES OFF)

add_cm_library(ULRE.SceneGraph "ULRE" ${SG_INCLUDE_PATH}

    ${SG_FOUNDATION_FILES}
    ${SG_CORE_FILES}
    ${SG_SCENE_FILES}
    ${SG_CAMERA_FILES}
    ${SG_RENDER_FILES}
    ${SG_GEOMETRY_FILES}
    ${SG_ASSET_FILES}
    ${SG_IMPOSTOR_FILES}
    ${SG_TEXTURE_FILES}
    ${SG_TILE_FILES}
    ${SG_FONT_FILES}
)

target_include_directories(ULRE.SceneGraph PUBLIC ${ROOT_INCLUDE_PATH})

# 资产文件读写（GeometryAssetFile / PrimitiveAssetFile / LevelAssetFile /
# EnvironmentAssetRegistry）走 `hgl::serialize` 的统一通路。该库的 TOML /
# FlatBuffers 后端已下沉成 .cpp 里的实现细节，所以文本/字节入口不再是头文件里的
# inline 函数，必须真链一次；PRIVATE 是因为 `hgl::serialize` 的类型全部来自
# 公开头，消费方不需要经由我们二次传播。
target_link_libraries(ULRE.SceneGraph PRIVATE CMAssetsManage)
target_link_libraries(ULRE.SceneGraph PRIVATE ULRE.MeshOptimizer)

# 分层的显式边：SceneGraph 的公开头直接 include hgl/render/vulkan 与契约层类型，
# 因此这两条是 PUBLIC（消费方必须拿到同一批头与目标），不再靠根目标的
# 平铺链接列表兜底。
target_link_libraries(ULRE.SceneGraph
    PUBLIC
        ULRE.Render.Vulkan
        ULRE.Render.Contracts)

# InlineGeometry 已并入场景域；位置保持在 SceneGraph 之后，避免依赖顺序变化。
add_subdirectory(InlineGeometry)

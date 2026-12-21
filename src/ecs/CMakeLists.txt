SET(ECS_INCLUDE_PATH ${ROOT_INCLUDE_PATH}/hgl/ecs)

# ECS 调试/校验面（对拍器 + 诊断打印）。**开关与默认值的唯一台帐 = inc/hgl/common/RenderOptions.h §2**：
# 本 option 只表达「在所有构建配置里**强制打开**」；默认 OFF = 不下发宏 ⇒ 由台帐按配置决定（Debug 开 / Release 关）。
# 想「全配置强制关」：配置时另加 `-DCMAKE_CXX_FLAGS=-DULRE_ECS_DEBUG_API=0`（罕见）。
option(ULRE_ECS_DEBUG_API "在所有构建配置里强制打开 ECS 调试/校验面（OFF = 交给 RenderOptions.h 台帐：Debug 开 / Release 关）" OFF)
option(ULRE_ENABLE_CPU_CULL_PARITY_TEST "注册 CPU 剔除参考台架（每 60 帧 GPU 读回对拍）；默认关，生产管线不付那笔 stall" OFF)

# ── 源文件收集：按架构层递归扫描 ──────────────────────────────────────────────
# 实现文件进入 ULRE.ECS；公开头文件同样登记到目标，只为 IDE 提供完整视图。
# 物理目录即架构层：components / core / systems/{tick,render} / support/<职能>。
# CONFIGURE_DEPENDS 使增删文件后自动重新 configure。
file(GLOB_RECURSE ECS_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/components/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/core/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/systems/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/support/*.cpp")
file(GLOB_RECURSE ECS_HEADERS CONFIGURE_DEPENDS
    "${ECS_INCLUDE_PATH}/components/*.h"
    "${ECS_INCLUDE_PATH}/core/*.h"
    "${ECS_INCLUDE_PATH}/systems/*.h"
    "${ECS_INCLUDE_PATH}/support/*.h")

# Tests 是可执行目标（见文件后半），此处只收集其源文件用于 IDE 分组。
file(GLOB_RECURSE ECS_TEST_FILES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/*.h")

# ── IDE 分组：物理目录 → 可读组名 ────────────────────────────────────────────
# 头文件与实现文件按同一目录落到同一组，不再分 `ECS` / `ECS\include` 两棵树。
# 每条只管辖本层目录（不递归）：子目录自己登记一条。漏登记的文件落到
# `ECS\Ungrouped` 并告警，不会从构建里消失。
set(ECS_GROUP_DIRS
    "components:Components"
    "core:Core"
    "core/system:Core\\System"
    "core/entity:Core\\Entity"
    "core/render:Core\\Render"
    "systems/tick:Systems\\Tick"
    "systems/render:Systems\\Render"
    "systems/render/frame:Systems\\Render\\Frame"
    "systems/render/collect:Systems\\Render\\Collect"
    "systems/render/buffer:Systems\\Render\\Buffer"
    "systems/render/light_shadow:Systems\\Render\\LightShadow"
    "systems/render/streaming:Systems\\Render\\Streaming"
    "support/cull:Support\\Culling"
    "support/spatial:Support\\Spatial"
    "support/transform:Support\\Transform"
    "support/assembly:Support\\Assembly"
    "support/camera:Support\\Camera"
    "support/storage:Support\\Storage"
    "support/material:Support\\Material"
    "support/render:Support\\Render"
    "support/pipeline:Support\\Pipeline"
    "support/lifecycle:Support\\Lifecycle"
    "support/line:Support\\Line"
    "support/instance:Support\\Instance"
    "support/impostor:Support\\Impostor"
    "support/dynamic:Support\\Dynamic"
    "support/particle:Support\\Particle"
    "support/spline:Support\\Spline"
    "support/primitive:Support\\Primitive"
    "support/text:Support\\Text"
    "support/hierarchy2d:Support\\Hierarchy2D"
    "support/debug:Support\\Debug")

set(ECS_GROUPED_FILES)
foreach(entry IN LISTS ECS_GROUP_DIRS)
    string(FIND "${entry}" ":" sep)
    string(SUBSTRING "${entry}" 0 ${sep} rel_dir)
    math(EXPR sep "${sep} + 1")
    string(SUBSTRING "${entry}" ${sep} -1 group_name)

    file(GLOB _ecs_group_src CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/${rel_dir}/*.cpp")
    file(GLOB _ecs_group_hdr CONFIGURE_DEPENDS
        "${ECS_INCLUDE_PATH}/${rel_dir}/*.h")

    if(_ecs_group_src)
        source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}/${rel_dir}"
            PREFIX "ECS\\${group_name}" FILES ${_ecs_group_src})
        list(APPEND ECS_GROUPED_FILES ${_ecs_group_src})
    endif()
    if(_ecs_group_hdr)
        source_group(TREE "${ECS_INCLUDE_PATH}/${rel_dir}"
            PREFIX "ECS\\${group_name}" FILES ${_ecs_group_hdr})
        list(APPEND ECS_GROUPED_FILES ${_ecs_group_hdr})
    endif()
endforeach()

# 兜底：未登记目录里的文件照样编译，只在 IDE 里落到 Ungrouped 并给出告警。
set(ECS_UNGROUPED_FILES)
foreach(_ecs_file IN LISTS ECS_SOURCES ECS_HEADERS)
    list(FIND ECS_GROUPED_FILES "${_ecs_file}" _ecs_idx)
    if(_ecs_idx EQUAL -1)
        list(APPEND ECS_UNGROUPED_FILES "${_ecs_file}")
    endif()
endforeach()
if(ECS_UNGROUPED_FILES)
    list(LENGTH ECS_UNGROUPED_FILES _ecs_ungrouped_count)
    message(WARNING
        "ULRE.ECS: ${_ecs_ungrouped_count} 个文件所在目录未登记到 ECS_GROUP_DIRS，"
        "已归入 IDE 分组 ECS\\Ungrouped：${ECS_UNGROUPED_FILES}")
    source_group("ECS\\Ungrouped" FILES ${ECS_UNGROUPED_FILES})
endif()

source_group("ECS\\Tests" FILES ${ECS_TEST_FILES})

# ============================================================================
# ── 分层：ULRE.ECS.Core / ULRE.ECS.Render / ULRE.ECS（umbrella）───────────────
#
# 判定口径（可机械复核）：**文件的 include 闭包内是否出现 hgl/scene/、hgl/render/vulkan/
# 或 vulkan/ 头**（hgl/graph/CameraInfo.h 除外——它由 CMMath 提供，是基础库类型）。
#   · 闭包干净 ⇒ Core：ECS 内核（实体/组件池/系统调度/存储/基础 tick），
#     不允许任何图形后端或场景图语义渗入。
#   · 其余 ⇒ Render：需要 SceneGraph/Vulkan 的收集、批处理、管线、GPU 表。
#
# 为什么是显式清单而不是 glob 分流：新增文件若两边都没登记，configure 直接报错
# （见下方 fail-fast），逼迫作者做出分层判断；glob 会把新文件静默吞进 Render，
# 分层就会随时间腐化。
# ============================================================================
set(ECS_CORE_SOURCES
    "components/Layer2DComponent.cpp"
    "components/ModelCollisionProxyComponent.cpp"
    "components/RigidBodyComponent.cpp"
    "components/Transform2DComponent.cpp"
    "core/ECSCoreContext.cpp"
    "core/GameplayContext.cpp"
    "core/entity/ComponentRow.cpp"
    "core/entity/Entity.cpp"
    "core/entity/EntityManager.cpp"
    "core/entity/Object.cpp"
    "core/system/System.cpp"
    "core/system/SystemGroup.cpp"
    "core/system/SystemOrderPlanner.cpp"
    "core/system/SystemRegistry.cpp"
    "support/cull/BatchLayoutStaging.cpp"
    "support/cull/CullAcceptanceRunner.cpp"
    "support/cull/CullDiagnosticController.cpp"
    "support/cull/CullDiagnosticIdentityMap.cpp"
    "support/cull/HZBDiagnosticOracle.cpp"
    "support/cull/CullDiagnosticPartition.cpp"
    "support/cull/CullDiagnosticMeshletLane.cpp"
    "support/cull/CullDiagnosticComparator.cpp"
    "support/cull/HZBDiagnosticHistoryGate.cpp"
        "support/cull/ClusterCutProbe.cpp"
    "support/cull/ClusterWorkItemGen.cpp"
    "support/cull/VisibilityDataStorage.cpp"
    "support/material/MaterialVariantTable.cpp"
    "support/pipeline/RenderStrategyParity.cpp"
    "support/spatial/WorldSpatialState.cpp"
    "support/storage/FrameProfiler.cpp"
    "support/transform/TransformAccessor.cpp"
    "systems/tick/CameraInputMapping.cpp"
    "systems/tick/InputSystem.cpp"
    "systems/tick/JoltPhysicsSystem.cpp"
    "systems/tick/SpatialTransformSystem.cpp"
)

set(ECS_CORE_HEADERS
    "components/CameraControlMode.h"
    "components/GPUInstancedModelBatchComponent.h"
    "components/Layer2DComponent.h"
    "components/LinesComponent.h"
    "components/ModelCollisionProxyComponent.h"
    "components/RigidBodyComponent.h"
    "components/ShadowProxy.h"
    "components/SimpleLinesComponent.h"
    "components/Sprite2DComponent.h"
    "components/Transform2DComponent.h"
    "core/AdaptivePhaseGraphCache.h"
    "core/DefaultSystems.h"
    "core/ECSCoreContext.h"
    "core/GameplayContext.h"
    "core/MainFrameTopologyState.h"
    "core/RenderPassScopeState.h"
    "core/entity/ComponentRow.h"
    "core/entity/Entity.h"
    "core/entity/EntityGPU.h"
    "core/entity/EntityHandle.h"
    "core/entity/EntityManager.h"
    "core/entity/Object.h"
    "core/render/FixedPathConfig.h"
    "core/render/FixedSyncEdgeLedger.h"
    "core/render/PhaseGraph.h"
    "core/render/ScenePipelineMode.h"
    "core/system/System.h"
    "core/system/SystemGroup.h"
    "core/system/SystemGroupActivity.h"
    "core/system/SystemOrderPlanner.h"
    "core/system/SystemRegistry.h"
    "core/system/SystemScheduleState.h"
    "support/cull/BatchLayoutStaging.h"
    "support/cull/CullDiagnosticController.h"
    "support/cull/BoundingBoxAccessor.h"
    "support/cull/BoundingBoxDataStorage.h"
    "support/cull/BoundingVolumeCull.h"
    "support/cull/VisibilityDataStorage.h"
    "support/debug/ProfOverlaySystem.h"
    "support/hierarchy2d/CullAndSort2DSystem.h"
    "support/line/LineBufferCommon.h"
    "support/line/LineBuildSystem.h"
    "support/line/LineCollectSystem.h"
    "support/line/LineRenderSystem.h"
    "support/line/SimpleLineBuildSystem.h"
    "support/line/SimpleLineCollectSystem.h"
    "support/line/SimpleLineRenderSystem.h"
    "support/line/LineShapeTypes.h"
    "support/line/LineShapeGenerator.h"
    "support/line/DebugLineShapeManager.h"
    "support/line/DebugLineShapeSystems.h"
    "support/curve/SceneCurveManager.h"
    "support/curve/SceneCurveSystems.h"
    "support/spline/SplineMeshComponent.h"
    "support/spline/SplineCollisionSystem.h"
    "support/spline/SplineMeshRenderPipeline.h"
    "support/spline/SplineMeshRenderSystem.h"
    "support/material/MaterialVariantTable.h"
    "support/pipeline/RenderPassSlot.h"
    "support/pipeline/RenderPipelineBase.h"
    "support/pipeline/RenderPipelineSystem.h"
    "support/pipeline/RenderResource.h"
    "support/pipeline/RenderStrategyParity.h"
    "support/pipeline/RenderStrategyTable.h"
    "support/pipeline/TemplateFactCache.h"
    "support/primitive/PrimitiveBuildSystem.h"
    "support/spatial/WorldSpatialState.h"
    "support/primitive/PrimitiveCullSystem.h"
    "support/primitive/PrimitiveOverlayRenderSystem.h"
    "support/primitive/PrimitiveRenderSystem.h"
    "support/primitive/PrimitiveSortSystem.h"
    "support/primitive/PrimitiveUI2DRenderSystem.h"
    "support/storage/CollectCacheState.h"
    "support/storage/ComponentPool.h"
    "support/storage/ComponentPoolRegistry.h"
    "support/storage/ComponentTypeTable.h"
    "support/storage/DirtyRowSet.h"
    "support/storage/EntityGPUTable.h"
    "support/storage/FrameProfiler.h"
    "support/storage/MainFrameTopologySnapshot.h"
    "support/storage/PerfTimer.h"
    "support/storage/PrimitiveTopologyLedger.h"
    "support/text/TextBuildSystem.h"
    "support/text/TextCollectSystem.h"
    "support/text/TextOverlayRenderSystem.h"
    "support/text/TextRenderSystem.h"
    "support/text/TextSyncSystem.h"
    "support/transform/TransformAccessor.h"
    "support/transform/TransformDataStorage.h"
    "support/transform/TransformID.h"
    "support/transform/TransformSlotTable.h"
    "systems/render/buffer/RenderBufferUploadSystem.h"
    "systems/render/buffer/RenderSceneUBOSystem.h"
    "systems/render/buffer/ViewUBOCommitSystem.h"
    "systems/render/collect/LineStatsSystem.h"
    "systems/render/collect/SimpleLineStatsSystem.h"
    "systems/render/frame/RenderTargetSystem.h"
    "systems/render/frame/SwapchainNextImageSystem.h"
    "systems/tick/JoltPhysicsSystem.h"
    "systems/tick/SpatialTransformSystem.h"
    "systems/render/frame/SwapchainSubmitSystem.h"
    "systems/render/streaming/GeometryStreamingSystem.h"
    "systems/render/streaming/ModelLoadPolicy.h"
    "systems/tick/CameraInputMapping.h"
    "systems/tick/InputSystem.h"
    "systems/tick/LineBoundsUpdateSystem.h"
    "systems/tick/SimpleLineBoundsUpdateSystem.h"
    "systems/tick/Transform2DSystem.h"
)

set(ECS_RENDER_SOURCES
    "components/CameraComponent.cpp"
    "components/GPUModelRefComponent.cpp"
    "components/GeometryData.cpp"
    "components/MaterialData.cpp"
    "components/ModelCollisionProxyComponent.cpp"
    "components/RigidBodyComponent.cpp"
    "components/ShadowProxy.cpp"
    "components/SkeletonAnimationComponent.cpp"
    "core/Context.cpp"
    "core/ContextGPU.cpp"
    "core/ContextRender.cpp"
    "core/ContextSystems.cpp"
    "core/DefaultSystems.cpp"
    "core/FrameLaneWaitSet.cpp"
    "core/render/MaterialBatch.cpp"
    "core/render/PrimitiveRenderItem.cpp"
    "core/render/RenderFrameCache.cpp"
    "core/render/PhaseGraph.cpp"
    "support/assembly/ModelAssemblyStage.cpp"
    "support/assembly/StaticMeshModelInstance.cpp"
    "support/cull/CPUCullReferenceSystem.cpp"
    "support/cull/GPUCullSystem.cpp"
    "support/cull/HistoryVisibilityBuffer.cpp"
    "support/cull/PartHistoryVisibilityBuffer.cpp"
    "support/cull/ModelGroupRoutingTables.cpp"
    "support/cull/VisibilityDataStorage.cpp"
    "support/debug/DebugViewController.cpp"
    "support/debug/DebugViewPass.cpp"
    "support/debug/ProfOverlaySystem.cpp"
    "support/debug/ViewModeSystem.cpp"
    "support/hierarchy2d/CullAndSort2DSystem.cpp"
    "support/hierarchy2d/Sprite2DSyncSystem.cpp"
    "support/line/LineBufferCommon.cpp"
    "support/line/LineBuildSystem.cpp"
    "support/line/LineCollectSystem.cpp"
    "support/line/LineRenderPipeline.cpp"
    "support/line/LineRenderSystem.cpp"
    "support/line/SimpleLineBuildSystem.cpp"
    "support/line/SimpleLineCollectSystem.cpp"
    "support/line/SimpleLineRenderPipeline.cpp"
    "support/line/SimpleLineRenderSystem.cpp"
    "support/line/LineShapeGenerator.cpp"
    "support/line/DebugLineShapeManager.cpp"
    "support/line/DebugLineShapeSystems.cpp"
    "support/curve/SceneCurveManager.cpp"
    "support/curve/SceneCurveSystems.cpp"
    "support/spline/SplineCollisionSystem.cpp"
    "support/spline/SplineMeshRenderPipeline.cpp"
    "support/spline/SplineMeshRenderSystem.cpp"
    "support/instance/InstanceRenderPipeline.cpp"
    "support/instance/InstanceRenderSystem.cpp"
    "support/instance/ModelBatchSystem.cpp"
    "support/impostor/ImpostorBillboardBatch.cpp"
    "support/impostor/ImpostorComponentSystem.cpp"
    "support/impostor/ImpostorLod.cpp"
    "support/material/MaterialRuntimeTable.cpp"
    "support/material/ModelTemplateBuilder.cpp"
    "support/material/ModelTemplateMaterialTable.cpp"
    "support/pipeline/MaterialBatchPlanCache.cpp"
    "support/pipeline/PipelineMaterialRenderer.cpp"
    "support/pipeline/PrimitiveState.cpp"
    "support/pipeline/RenderBatchPipeline.cpp"
    "support/pipeline/RenderPipelineSystem.cpp"
    "support/pipeline/RenderResource.cpp"
    "support/pipeline/RenderableBuilder.cpp"
    "support/pipeline/TemplateFactCache.cpp"
    "support/render/WorldRenderData.cpp"
    "support/render/WorldEntityRenderState.cpp"
    "support/render/WorldGPUResources.cpp"
    "support/render/WorldRenderRunner.cpp"
    "support/render/FramePassScheduler.cpp"
    "support/render/WorldRenderPipelineRegistry.cpp"
    "support/render/WorldRenderEnvironment.cpp"
    "support/primitive/PrimitiveBuildSystem.cpp"
    "support/primitive/PrimitiveCullSystem.cpp"
    "support/primitive/PrimitiveOverlayRenderSystem.cpp"
    "support/primitive/PrimitiveRenderPipeline.cpp"
    "support/primitive/PrimitiveRenderSystem.cpp"
    "support/primitive/PrimitiveSortSystem.cpp"
    "support/primitive/PrimitiveUI2DRenderSystem.cpp"
    "support/storage/CameraInfoStorage.cpp"
    "support/storage/CameraSlotGuard.cpp"
    "support/storage/MainFrameTopologySnapshot.cpp"
    "support/storage/PrimitiveTopologyLedger.cpp"
    "support/text/TextBuildSystem.cpp"
    "support/text/TextCollectSystem.cpp"
    "support/text/TextOverlayRenderSystem.cpp"
    "support/text/TextRenderPipeline.cpp"
    "support/text/TextRenderSystem.cpp"
    "support/text/TextSyncSystem.cpp"
    "support/transform/TransformAccessor.cpp"
    "support/transform/TransformAssignmentBuffer.cpp"
    "systems/render/buffer/RenderBufferUploadSystem.cpp"
    "systems/render/buffer/RenderSceneUBOSystem.cpp"
    "systems/render/buffer/ViewUBOCommitSystem.cpp"
    "systems/render/collect/LineStatsSystem.cpp"
    "systems/render/collect/RenderCollectInternal.cpp"
    "systems/render/collect/RenderCollectSystem.cpp"
    "systems/render/collect/RenderCollect_TemplateCarrier.cpp"
    "systems/render/collect/RenderCollect_Materialize.cpp"
    "systems/render/collect/RenderCollect_Program.cpp"
    "systems/render/collect/RenderCollect_CacheReplay.cpp"
    "systems/render/collect/RenderCollect_FactPublish.cpp"
    "systems/render/collect/RenderCollect_PrimitiveNormalize.cpp"
    "systems/render/collect/SimpleLineStatsSystem.cpp"
    "systems/render/frame/RenderSystemCore.cpp"
    "systems/render/frame/RenderTargetSystem.cpp"
    "systems/render/frame/SwapchainNextImageSystem.cpp"
    "systems/render/frame/SwapchainSubmitSystem.cpp"
    "systems/render/light_shadow/ColorPaletteSystem.cpp"
    "systems/render/light_shadow/EnvironmentSystem.cpp"
    "systems/render/light_shadow/LightSystem.cpp"
    "systems/render/light_shadow/MainLightShadowSystem.cpp"
    "systems/render/light_shadow/SkyEnvironmentConfig.cpp"
    "systems/render/streaming/GeometryStreamingSystem.cpp"
    "systems/render/streaming/ModelStreamingSystem.cpp"
    "systems/render/streaming/TextureStreamingSystem.cpp"
    "systems/tick/CameraSystem.cpp"
    "systems/tick/JoltPhysicsSystem.cpp"
    "systems/tick/LineBoundsUpdateSystem.cpp"
    "systems/tick/SimpleLineBoundsUpdateSystem.cpp"
    "systems/tick/SkeletalAnimationSystem.cpp"
    "systems/tick/Transform2DSystem.cpp"
    "systems/tick/TransformSystem.cpp"
)

set(ECS_RENDER_HEADERS
    "components/CameraComponent.h"
    "components/GPUModelRefComponent.h"
    "components/GeometryData.h"
    "components/ModelRefComponent.h"
    "components/SkeletonAnimationComponent.h"
    "components/TextComponent.h"
    "core/Context.h"
    "core/FrameLaneWaitSet.h"
    "core/render/MaterialBatch.h"
    "core/render/ModelTemplateRenderItem.h"
    "core/render/PrimitiveRenderItem.h"
    "core/render/RenderFrameCache.h"
    "core/render/RenderItem.h"
    "core/render/TargetPassRequest.h"
    "core/render/ShaderProgramPipelineKey.h"
    "support/assembly/ModelAssemblyStage.h"
    "support/assembly/StaticMeshModelInstance.h"
    "support/cull/CPUCullReferenceSystem.h"
    "support/cull/CullAcceptanceRunner.h"
    "support/cull/CullDiagnosticContract.h"
    "support/cull/CullDiagnosticController.h"
    "support/cull/CullDiagnosticIdentityMap.h"
    "support/cull/HZBDiagnosticOracle.h"
    "support/cull/CullDiagnosticPartition.h"
    "support/cull/CullDiagnosticMeshletLane.h"
    "support/cull/CullDiagnosticComparator.h"
    "support/cull/HistoryVisibilityBuffer.h"
    "support/cull/HZBDiagnosticHistoryGate.h"
    "support/cull/GPUCullSystem.h"
    "support/cull/ModelGroupRoutingTables.h"
    "support/debug/DebugViewController.h"
    "support/debug/DebugViewPass.h"
    "support/debug/ViewModeSystem.h"
    "support/hierarchy2d/Sprite2DSyncSystem.h"
    "support/line/LineRenderPipeline.h"
    "support/line/SimpleLineRenderPipeline.h"
    "support/instance/InstanceRenderPipeline.h"
    "support/instance/InstanceRenderSystem.h"
    "support/instance/ModelBatchSystem.h"
    "support/impostor/ImpostorBillboardBatch.h"
    "support/impostor/ImpostorLod.h"
    "support/dynamic/DynamicMeshRenderPipeline.h"
    "support/dynamic/DynamicMeshRenderSystem.h"
    "support/particle/ParticleRenderPipeline.h"
    "support/particle/ParticleRenderSystem.h"
    "support/material/MaterialAuthoringSideTable.h"
    "support/material/MaterialRuntimePipelineTable.h"
    "support/material/MaterialRuntimeTable.h"
    "support/material/MaterializationEpochState.h"
    "support/material/ModelTemplateBuilder.h"
    "support/material/ModelTemplateMaterialTable.h"
    "support/pipeline/MaterialBatchPlanCache.h"
    "support/pipeline/PipelineMaterialRenderer.h"
    "support/pipeline/PrimitiveState.h"
    "support/pipeline/RenderBatchPipeline.h"
    "support/pipeline/RenderableBuilder.h"
    "support/primitive/PrimitiveRenderPipeline.h"
    "support/render/WorldRenderData.h"
    "support/render/WorldEntityRenderState.h"
    "support/render/WorldGPUResources.h"
    "support/render/WorldRenderRunner.h"
    "support/render/FramePassScheduler.h"
    "support/render/WorldRenderPipelineRegistry.h"
    "support/render/WorldRenderEnvironment.h"
    "support/storage/CameraInfoStorage.h"
    "support/storage/CameraSlotGuard.h"
    "support/storage/EntityRenderIDTable.h"
    "support/storage/LightRowTable.h"
    "support/text/TextRenderPipeline.h"
    "support/transform/TransformAssignmentBuffer.h"
    "systems/render/RenderSystem.h"
    "systems/render/collect/RenderCollectSystem.h"
    "systems/render/frame/RenderSystemCore.h"
    "systems/render/light_shadow/ColorPaletteSystem.h"
    "systems/render/light_shadow/EnvironmentSystem.h"
    "systems/render/light_shadow/LightSystem.h"
    "systems/render/light_shadow/MainLightShadowSystem.h"
    "systems/render/light_shadow/SkyEnvironmentConfig.h"
    "systems/render/streaming/ModelStreamingSystem.h"
    "systems/render/streaming/TextureStreamingSystem.h"
    "systems/tick/CameraSystem.h"
    "systems/tick/SkeletalAnimationSystem.h"
    "systems/tick/TransformSystem.h"
)


# Explicit Vulkan-dependent render partition; remaining render files are backend-neutral.
set(ECS_RENDER_VULKAN_SOURCES
    "components/CameraComponent.cpp"
    "components/GPUModelRefComponent.cpp"
    "components/GeometryData.cpp"
    "components/MaterialData.cpp"
    "components/ShadowProxy.cpp"
    "components/SkeletonAnimationComponent.cpp"
    "core/Context.cpp"
    "core/ContextGPU.cpp"
    "core/ContextRender.cpp"
    "core/ContextSystems.cpp"
    "core/DefaultSystems.cpp"
    "core/FrameLaneWaitSet.cpp"
    "core/render/MaterialBatch.cpp"
    "core/render/PhaseGraph.cpp"
    "core/render/PrimitiveRenderItem.cpp"
    "core/render/RenderFrameCache.cpp"
    "support/assembly/ModelAssemblyStage.cpp"
    "support/assembly/StaticMeshModelInstance.cpp"
    "support/cull/CPUCullReferenceSystem.cpp"
    "support/cull/ClusterLodSelection.cpp"
    "support/cull/ClusterSelectionSlot.cpp"
    "support/cull/CullComputeUse.cpp"
    "support/cull/GPUCullSystem.cpp"
    "support/cull/PartHistoryVisibilityBuffer.cpp"
    "support/curve/SceneCurveManager.cpp"
    "support/curve/SceneCurveSystems.cpp"
    "support/debug/DebugViewController.cpp"
    "support/debug/DebugViewPass.cpp"
    "support/debug/ProfOverlaySystem.cpp"
    "support/debug/ViewModeSystem.cpp"
    "support/dynamic/DynamicMeshRenderPipeline.cpp"
    "support/dynamic/DynamicMeshRenderSystem.cpp"
    "support/hierarchy2d/CullAndSort2DSystem.cpp"
    "support/hierarchy2d/Sprite2DSyncSystem.cpp"
    "support/impostor/ImpostorBillboardBatch.cpp"
    "support/impostor/ImpostorComponentSystem.cpp"
    "support/impostor/ImpostorLod.cpp"
    "support/instance/InstanceRenderPipeline.cpp"
    "support/instance/InstanceRenderSystem.cpp"
    "support/instance/ModelBatchSystem.cpp"
    "support/line/DebugLineShapeManager.cpp"
    "support/line/DebugLineShapeSystems.cpp"
    "support/line/LineBufferCommon.cpp"
    "support/line/LineBuildSystem.cpp"
    "support/line/LineCollectSystem.cpp"
    "support/line/LineRenderPipeline.cpp"
    "support/line/LineRenderSystem.cpp"
    "support/line/SimpleLineBuildSystem.cpp"
    "support/line/SimpleLineCollectSystem.cpp"
    "support/line/SimpleLineRenderPipeline.cpp"
    "support/line/SimpleLineRenderSystem.cpp"
    "support/material/MaterialRuntimeTable.cpp"
    "support/material/ModelTemplateBuilder.cpp"
    "support/material/ModelTemplateMaterialTable.cpp"
    "support/particle/ParticleRenderPipeline.cpp"
    "support/particle/ParticleRenderSystem.cpp"
    "support/pipeline/MaterialBatchPlanCache.cpp"
    "support/pipeline/PipelineMaterialRenderer.cpp"
    "support/pipeline/PrimitiveState.cpp"
    "support/pipeline/RenderBatchPipeline.cpp"
    "support/pipeline/RenderPipelineSystem.cpp"
    "support/pipeline/RenderResource.cpp"
    "support/pipeline/RenderableBuilder.cpp"
    "support/pipeline/TemplateFactCache.cpp"
    "support/primitive/PrimitiveBuildSystem.cpp"
    "support/primitive/PrimitiveCullSystem.cpp"
    "support/primitive/PrimitiveOverlayRenderSystem.cpp"
    "support/primitive/PrimitiveRenderPipeline.cpp"
    "support/primitive/PrimitiveRenderSystem.cpp"
    "support/primitive/PrimitiveSortSystem.cpp"
    "support/primitive/PrimitiveUI2DRenderSystem.cpp"
    "support/render/FramePassScheduler.cpp"
    "support/render/ShadowPassUse.cpp"
    "support/render/WorldEntityRenderState.cpp"
    "support/render/WorldGPUResources.cpp"
    "support/render/WorldRenderData.cpp"
    "support/render/WorldRenderEnvironment.cpp"
    "support/render/WorldRenderPipelineRegistry.cpp"
    "support/render/WorldRenderRunner.cpp"
    "support/spline/SplineCollisionSystem.cpp"
    "support/spline/SplineMeshRenderPipeline.cpp"
    "support/spline/SplineMeshRenderSystem.cpp"
    "support/storage/CameraInfoStorage.cpp"
    "support/storage/CameraSlotGuard.cpp"
    "support/storage/MainFrameTopologySnapshot.cpp"
    "support/storage/PrimitiveTopologyLedger.cpp"
    "support/text/TextBuildSystem.cpp"
    "support/text/TextCollectSystem.cpp"
    "support/text/TextOverlayRenderSystem.cpp"
    "support/text/TextRenderPipeline.cpp"
    "support/text/TextRenderSystem.cpp"
    "support/text/TextSyncSystem.cpp"
    "support/transform/TransformAssignmentBuffer.cpp"
    "systems/render/buffer/RenderBufferUploadSystem.cpp"
    "systems/render/buffer/RenderSceneUBOSystem.cpp"
    "systems/render/buffer/ViewUBOCommitSystem.cpp"
    "systems/render/collect/LineStatsSystem.cpp"
    "systems/render/collect/RenderCollectInternal.cpp"
    "systems/render/collect/RenderCollectSystem.cpp"
    "systems/render/collect/RenderCollect_CacheReplay.cpp"
    "systems/render/collect/RenderCollect_FactPublish.cpp"
    "systems/render/collect/RenderCollect_Materialize.cpp"
    "systems/render/collect/RenderCollect_PrimitiveNormalize.cpp"
    "systems/render/collect/RenderCollect_Program.cpp"
    "systems/render/collect/RenderCollect_TemplateCarrier.cpp"
    "systems/render/collect/SimpleLineStatsSystem.cpp"
    "systems/render/frame/RenderSystemCore.cpp"
    "systems/render/frame/RenderTargetSystem.cpp"
    "systems/render/frame/SwapchainNextImageSystem.cpp"
    "systems/render/frame/SwapchainSubmitSystem.cpp"
    "systems/render/light_shadow/ColorPaletteSystem.cpp"
    "systems/render/light_shadow/EnvironmentSystem.cpp"
    "systems/render/light_shadow/LightSystem.cpp"
    "systems/render/light_shadow/MainLightShadowSystem.cpp"
    "systems/render/streaming/GeometryStreamingSystem.cpp"
    "systems/render/streaming/ModelStreamingSystem.cpp"
    "systems/render/streaming/TextureStreamingSystem.cpp"
    "systems/tick/CameraSystem.cpp"
    "systems/tick/LineBoundsUpdateSystem.cpp"
    "systems/tick/SimpleLineBoundsUpdateSystem.cpp"
    "systems/tick/SkeletalAnimationSystem.cpp"
    "systems/tick/Transform2DSystem.cpp"
    "systems/tick/TransformSystem.cpp"
)
set(ECS_RENDER_VULKAN_HEADERS
    "components/CameraComponent.h"
    "components/GPUModelRefComponent.h"
    "components/GeometryData.h"
    "components/ImpostorComponent.h"
    "components/ModelRefComponent.h"
    "components/SkeletonAnimationComponent.h"
    "components/TextComponent.h"
    "core/Context.h"
    "core/FrameLaneWaitSet.h"
    "core/render/MaterialBatch.h"
    "core/render/ModelTemplateRenderItem.h"
    "core/render/PrimitiveRenderItem.h"
    "core/render/RenderFrameCache.h"
    "core/render/RenderItem.h"
    "core/render/ShaderProgramPipelineKey.h"
    "core/render/TargetPassRequest.h"
    "support/assembly/ModelAssemblyStage.h"
    "support/assembly/StaticMeshModelInstance.h"
    "support/camera/CameraFraming.h"
    "support/cull/CPUCullReferenceSystem.h"
    "support/cull/ClusterCutProbe.h"
    "support/cull/ClusterLodSelection.h"
    "support/cull/ClusterSelectionSlot.h"
    "support/cull/ClusterWorkItemGen.h"
    "support/cull/CullComputeUse.h"
    "support/cull/GPUCullSystem.h"
    "support/cull/PartHistoryVisibilityBuffer.h"
    "support/debug/DebugViewController.h"
    "support/debug/DebugViewPass.h"
    "support/debug/ViewModeSystem.h"
    "support/dynamic/DynamicMeshRenderPipeline.h"
    "support/dynamic/DynamicMeshRenderSystem.h"
    "support/hierarchy2d/Sprite2DSyncSystem.h"
    "support/impostor/ImpostorBillboardBatch.h"
    "support/impostor/ImpostorComponentSystem.h"
    "support/impostor/ImpostorLod.h"
    "support/instance/InstanceRenderPipeline.h"
    "support/instance/InstanceRenderSystem.h"
    "support/instance/ModelBatchSystem.h"
    "support/lifecycle/PipelineUseGate.h"
    "support/line/LineRenderPipeline.h"
    "support/line/SimpleLineRenderPipeline.h"
    "support/material/MaterialAuthoringSideTable.h"
    "support/material/MaterialRuntimePipelineTable.h"
    "support/material/MaterialRuntimeTable.h"
    "support/material/MaterializationEpochState.h"
    "support/material/ModelTemplateBuilder.h"
    "support/material/ModelTemplateMaterialTable.h"
    "support/particle/ParticleRenderPipeline.h"
    "support/particle/ParticleRenderSystem.h"
    "support/pipeline/MaterialBatchPlanCache.h"
    "support/pipeline/PipelineMaterialRenderer.h"
    "support/pipeline/PrimitiveState.h"
    "support/pipeline/RenderBatchPipeline.h"
    "support/pipeline/RenderableBuilder.h"
    "support/primitive/PrimitiveRenderPipeline.h"
    "support/render/FramePassScheduler.h"
    "support/render/RenderProfileRuntime.h"
    "support/render/ShadowPassUse.h"
    "support/render/WorldEntityRenderState.h"
    "support/render/WorldGPUResources.h"
    "support/render/WorldRenderData.h"
    "support/render/WorldRenderEnvironment.h"
    "support/render/WorldRenderRunner.h"
    "support/storage/CameraInfoStorage.h"
    "support/storage/CameraSlotGuard.h"
    "support/storage/EntityRenderIDTable.h"
    "support/storage/InstanceCustomDataRowTable.h"
    "support/text/TextRenderPipeline.h"
    "support/transform/TransformAssignmentBuffer.h"
    "systems/render/RenderSystem.h"
    "systems/render/collect/RenderCollectSystem.h"
    "systems/render/frame/RenderSystemCore.h"
    "systems/render/light_shadow/ColorPaletteSystem.h"
    "systems/render/light_shadow/EnvironmentSystem.h"
    "systems/render/light_shadow/LightSystem.h"
    "systems/render/light_shadow/MainLightShadowSystem.h"
    "systems/render/streaming/ModelStreamingSystem.h"
    "systems/render/streaming/TextureStreamingSystem.h"
    "systems/tick/CameraSystem.h"
    "systems/tick/SkeletalAnimationSystem.h"
    "systems/tick/TransformSystem.h"
)

# ── 按清单把 glob 结果分流（保持既有 IDE 分组/测试收集逻辑不变）──
set(ECS_CORE_SOURCES_ABS)
set(ECS_RENDER_SOURCES_ABS)
set(ECS_RENDER_VULKAN_SOURCES_ABS)
foreach(_f IN LISTS ECS_SOURCES)
    file(RELATIVE_PATH _rel "${CMAKE_CURRENT_SOURCE_DIR}" "${_f}")
    if(_rel IN_LIST ECS_CORE_SOURCES)
        list(APPEND ECS_CORE_SOURCES_ABS "${_f}")
    elseif(_rel IN_LIST ECS_RENDER_VULKAN_SOURCES)
        list(APPEND ECS_RENDER_VULKAN_SOURCES_ABS "${_f}")
    else()
        list(APPEND ECS_RENDER_SOURCES_ABS "${_f}")
    endif()
endforeach()

set(ECS_CORE_HEADERS_ABS)
set(ECS_RENDER_HEADERS_ABS)
set(ECS_RENDER_VULKAN_HEADERS_ABS)
foreach(_f IN LISTS ECS_HEADERS)
    file(RELATIVE_PATH _rel "${ECS_INCLUDE_PATH}" "${_f}")
    if(_rel IN_LIST ECS_CORE_HEADERS)
        list(APPEND ECS_CORE_HEADERS_ABS "${_f}")
    elseif(_rel IN_LIST ECS_RENDER_VULKAN_HEADERS)
        list(APPEND ECS_RENDER_VULKAN_HEADERS_ABS "${_f}")
    else()
        list(APPEND ECS_RENDER_HEADERS_ABS "${_f}")
    endif()
endforeach()

# fail-fast：清单里登记了但磁盘上不存在的条目（改名/删除后忘记同步）直接报错。
foreach(_rel IN LISTS ECS_CORE_SOURCES)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_rel}")
        message(FATAL_ERROR "ULRE.ECS: ECS_CORE_SOURCES 登记的源文件不存在：${_rel}（改名后请同步清单）")
    endif()
endforeach()
foreach(_rel IN LISTS ECS_CORE_HEADERS)
    if(NOT EXISTS "${ECS_INCLUDE_PATH}/${_rel}")
        message(FATAL_ERROR "ULRE.ECS: ECS_CORE_HEADERS 登记的头文件不存在：${_rel}（改名后请同步清单）")
    endif()
endforeach()

foreach(_rel IN LISTS ECS_RENDER_VULKAN_SOURCES)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_rel}")
        message(FATAL_ERROR "ULRE.ECS: ECS_RENDER_VULKAN_SOURCES 登记的源文件不存在：${_rel}（改名后请同步清单）")
    endif()
endforeach()
foreach(_rel IN LISTS ECS_RENDER_VULKAN_HEADERS)
    if(NOT EXISTS "${ECS_INCLUDE_PATH}/${_rel}")
        message(FATAL_ERROR "ULRE.ECS: ECS_RENDER_VULKAN_HEADERS 登记的头文件不存在：${_rel}（改名后请同步清单）")
    endif()
endforeach()

list(LENGTH ECS_CORE_SOURCES _core_src_count)
list(LENGTH ECS_CORE_SOURCES_ABS _core_src_found)
if(NOT _core_src_count EQUAL _core_src_found)
    message(FATAL_ERROR
        "ULRE.ECS: ECS_CORE_SOURCES 有 ${_core_src_count} 项登记，但只分流到 ${_core_src_found} 个文件"
        "（清单路径必须相对于 src/ecs 且与实际文件一致）")
endif()

# Optional diagnostic implementations are removed only after the exhaustive
# source-manifest check, so the inventory remains authoritative in every build.
if(NOT ULRE_ENABLE_PROFILING)
    list(REMOVE_ITEM ECS_CORE_SOURCES_ABS
        "${CMAKE_CURRENT_SOURCE_DIR}/support/storage/FrameProfiler.cpp")
    list(REMOVE_ITEM ECS_RENDER_SOURCES_ABS ECS_RENDER_VULKAN_SOURCES_ABS
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/ProfOverlaySystem.cpp")
endif()

# DebugView 是独立功能开关：与 DebugBridge 解耦，OFF 时整套调试视图
# （pass/controller/热键系统）不参与编译，ON 时即使 BRIDGE=OFF 也可用。
if(NOT ULRE_ENABLE_DEBUG_VIEW)
    list(REMOVE_ITEM ECS_CORE_SOURCES_ABS
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/DebugViewController.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/DebugViewPass.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/ViewModeSystem.cpp")
    list(REMOVE_ITEM ECS_RENDER_SOURCES_ABS ECS_RENDER_VULKAN_SOURCES_ABS
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/DebugViewController.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/DebugViewPass.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/support/debug/ViewModeSystem.cpp")
endif()

# Core：零图形依赖的内核。
add_cm_library(ULRE.ECS.Core "ULRE" ${ECS_INCLUDE_PATH}
    ${ECS_CORE_SOURCES_ABS} ${ECS_CORE_HEADERS_ABS})

# Render：ECS 后端无关的渲染准备与描述数据。
add_cm_library(ULRE.ECS.Render "ULRE" ${ECS_INCLUDE_PATH}
    ${ECS_RENDER_SOURCES_ABS} ${ECS_RENDER_HEADERS_ABS})

# Render.Vulkan：ECS 的 Vulkan 执行适配（收集/批处理/管线/GPU 表/相机 GPU 行）。
add_cm_library(ULRE.ECS.Render.Vulkan "ULRE" ${ECS_INCLUDE_PATH}
    ${ECS_RENDER_VULKAN_SOURCES_ABS} ${ECS_RENDER_VULKAN_HEADERS_ABS})

# Transitional umbrella; removed after consumers migrate to the split targets.
add_library(ULRE.ECS INTERFACE)
target_link_libraries(ULRE.ECS INTERFACE ULRE.ECS.Core ULRE.ECS.Render ULRE.ECS.Render.Vulkan)

find_package(Jolt CONFIG REQUIRED)
# CMCore 是 PUBLIC：Core 的公开头直接用 AnsiString/ValueArray，且实现用 hgl::logger。
# 独立链接 ULRE.ECS.Core 的消费方（如 TestECSCoreBoundary）不应再自己猜这些依赖。
target_link_libraries(ULRE.ECS.Core PUBLIC Jolt::Jolt CMCore CMMath ULRE.Debug)
# Render 的图形集成依赖显式声明：ECS 不再是「靠根目标平铺链接才编得过」的库。
target_link_libraries(ULRE.ECS.Render
    PUBLIC
        ULRE.ECS.Core
        ULRE.Scene.Core
        ULRE.Scene.Assets
        ULRE.Render.Contracts
        ULRE.ShaderMaterialData
        CMCore
        CMMath
        ULRE.Debug)

target_link_libraries(ULRE.ECS.Render.Vulkan
    PUBLIC
        ULRE.ECS.Render
        ULRE.ECS.Core
        ULRE.Scene.Vulkan
        ULRE.Render.Vulkan
        ULRE.ShaderMaterialData)

# 只在「强制打开」时下发；不下发时由 `inc/hgl/common/RenderOptions.h` §2 按 NDEBUG 决定（Debug 1 / Release 0）。
# ⚠ 不要在这里下发 `=0`：那会压过台帐的 Debug 默认值，让 Debug 也丢掉校验面（2026-10-13 统一时删掉的分支）。
if(ULRE_ECS_DEBUG_API)
    target_compile_definitions(ULRE.ECS.Core           PUBLIC ULRE_ECS_DEBUG_API=1)
    target_compile_definitions(ULRE.ECS.Render         PUBLIC ULRE_ECS_DEBUG_API=1)
    target_compile_definitions(ULRE.ECS.Render.Vulkan  PUBLIC ULRE_ECS_DEBUG_API=1)
endif()

# CPU 剔除参考台架（每 60 帧 GPU 读回对拍；读回 stall ⇒ 默认关，生产不付这笔钱）。
# 台帐默认值见 `inc/hgl/common/RenderOptions.h` §2（`ULRE_ENABLE_CPU_CULL_PARITY_TEST`，默认 0）。
# 判定一律写 `#if ULRE_ENABLE_CPU_CULL_PARITY_TEST` —— 禁 `defined()`（值为 0 时它同样为真）。
if(ULRE_ENABLE_CPU_CULL_PARITY_TEST)
    target_compile_definitions(ULRE.ECS.Core          PRIVATE ULRE_ENABLE_CPU_CULL_PARITY_TEST=1)
    target_compile_definitions(ULRE.ECS.Render        PRIVATE ULRE_ENABLE_CPU_CULL_PARITY_TEST=1)
    target_compile_definitions(ULRE.ECS.Render.Vulkan PRIVATE ULRE_ENABLE_CPU_CULL_PARITY_TEST=1)
endif()

# ── ECS 测试可执行目标开关 ────────────────────────────────────────────────────
# 历史上 `add_executable` **无条件**执行（只有 `add_test` 包在 BUILD_TESTING 里）⇒
# 即便 `-DBUILD_TESTING=OFF`，本目录仍会生成 60+ 个测试 exe 并进入 ALL_BUILD，
# 是「日常构建/增量链接慢」的主要来源之一。
#
# 默认 ON（与既有行为一致，ctest 直接可用）；日常只编引擎时用
#   cmake -S . -B build -DULRE_BUILD_ECS_TEST_TARGETS=OFF
# 即可让这些目标彻底不出现在解决方案与 ALL_BUILD 里。
option(ULRE_BUILD_ECS_TEST_TARGETS "构建 ECS 测试可执行目标（关闭 = 不参与 ALL_BUILD，可显著缩短日常构建）" ON)

# ── ECS 测试台架 ──────────────────────────────────────────────────────────────
# 统一收口：链接 ULRE::Engine、调试工作目录指向运行期目录、解决方案归入 ULRE/Tests/ECS，
# 避免每个测试目标重复三行样板。
#   EXTRA_SOURCES：额外参与编译的源文件；LIBS：额外链接的库。
function(add_ecs_test target_name source_file)
    cmake_parse_arguments(ECS_TEST "" "" "EXTRA_SOURCES;LIBS" ${ARGN})
    add_executable(${target_name} ${source_file} ${ECS_TEST_EXTRA_SOURCES})
    target_link_libraries(${target_name} PRIVATE ULRE::Engine ${ECS_TEST_LIBS})
    set_target_properties(${target_name} PROPERTIES FOLDER "ULRE/Tests/ECS")
    if(MSVC)
        set_target_properties(${target_name} PROPERTIES
            VS_DEBUGGER_WORKING_DIRECTORY ${ULRE_RUNTIME_PATH})
    endif()
endfunction()

# 纯 CPU/数据结构单测：不链接 ULRE::Engine，只链接 CMCore 与被测源。
function(add_ulre_unit_test target_name)
    cmake_parse_arguments(UNIT_TEST "" "" "EXTRA_SOURCES;LIBS" ${ARGN})
    add_executable(${target_name} ${UNIT_TEST_UNPARSED_ARGUMENTS} ${UNIT_TEST_EXTRA_SOURCES})
    target_link_libraries(${target_name} PRIVATE CMCore ${UNIT_TEST_LIBS})
    set_target_properties(${target_name} PROPERTIES FOLDER "ULRE/Tests/ECS/Unit")
endfunction()

if(BUILD_TESTING AND ULRE_BUILD_ECS_TEST_TARGETS)
add_ulre_unit_test(TestInstanceTransformContract tests/TestInstanceTransformContract.cpp)
add_ulre_unit_test(TestImpostorViews tests/TestImpostorViews.cpp)
add_ulre_unit_test(TestCardShadowExclusionContract tests/TestCardShadowExclusionContract.cpp)
add_ulre_unit_test(TestCardShadowProxyContract tests/TestCardShadowProxyContract.cpp)
add_ulre_unit_test(TestMathBounds ../../../CMMath/tests/test_math_bounds.cpp)
add_ulre_unit_test(TestStaticBVH ../../../CMMath/tests/test_static_bvh.cpp)
add_ulre_unit_test(TestSpaceTransformContract tests/TestSpaceTransformContract.cpp)
add_ulre_unit_test(TestParticleContract tests/TestParticleContract.cpp)
add_ulre_unit_test(TestParticleSimulation tests/TestParticleSimulation.cpp
                   EXTRA_SOURCES ../Scene/particle/ParticleSimulationCPU.cpp)
add_ulre_unit_test(TestBindlessSlotAllocator tests/TestBindlessSlotAllocator.cpp)

# rh5-material-runtime：bindless 句柄归属唯一化（占位→真实重注册不得让旧主人退休在飞句柄）。
# 归属类纯 CPU 可测；manager 接线以源码契约钉死。
add_ulre_unit_test(TestBindlessHandleOwnership tests/TestBindlessHandleOwnership.cpp)

# 统一代际句柄基建（P1-3）：ResourceHandle / GenerationalSlotMap 的失效语义。
# 纯 CPU，只依赖 CMCore（ValueArray + CoreType）与日志。
add_ulre_unit_test(TestResourceHandleCore tests/TestResourceHandleCore.cpp)
add_ulre_unit_test(TestCurveEvaluator ../../../CMMath/tests/TestCurveEvaluator.cpp LIBS CMMath)
add_ulre_unit_test(TestCurvePath ../../../CMMath/tests/TestCurvePath.cpp LIBS CMMath)
add_ulre_unit_test(TestCurveDocument ../../../CMMath/tests/TestCurveDocument.cpp LIBS CMMath)
add_ulre_unit_test(TestCurveExchange ../../../CMMath/tests/TestCurveExchange.cpp LIBS CMMath)
add_ulre_unit_test(TestColorCore ../../../CMCoreType/tests/TestColorCore.cpp LIBS CMCoreType)
add_ulre_unit_test(TestColorProcessing ../../../CMMath/tests/TestColorProcessing.cpp LIBS CMMath)

# 弱引用改绑/清空的计数语义（R4 前置修复 rh4-weakptr-fix 的回归用例）。
# 纯 CPU，只依赖 CMCore 的 Smart.h 与日志；钉住 _Smart::inc_ref_weak 释放旧目标的
# 方式，防止 ArrayView::Bind / BufferView::MoveFrom / BindReleaseContext(nullptr) 回归。
add_ulre_unit_test(TestSmartWeakRebind tests/TestSmartWeakRebind.cpp)

# 注册域身份（R1-1）：跨表/跨上下文身份必须可区分，id 永不复用，耗尽 fail-closed。
# 纯 CPU，只依赖 CMCore 与日志。
add_ulre_unit_test(TestResourceDomain tests/TestResourceDomain.cpp)

# 域权威解析（R1-3）：owner 消失/域关闭/设备重建后旧句柄必须确定失败。
add_ulre_unit_test(TestResourceDomainResolve tests/TestResourceDomainResolve.cpp)

# 槽位耗尽与扩容稳定（R1-4）：耗尽必须显式拒绝，扩容不得让句柄失效。
add_ulre_unit_test(TestSlotMapCapacity tests/TestSlotMapCapacity.cpp)
add_ulre_unit_test(TestArenaRangePool tests/TestArenaRangePool.cpp LIBS ULRE.Render.Vulkan)
add_ulre_unit_test(TestRangeAllocator tests/TestRangeAllocator.cpp LIBS ULRE.Render.Vulkan)
add_ulre_unit_test(TestRangeCore tests/TestRangeCore.cpp)

# 强类型位掩码模板（Phase F）：Flags<BitType> 位运算与 Vulkan 核心掩码注册。
add_ulre_unit_test(TestFlags tests/TestFlags.cpp)

# 句柄文本编码（R1-5）：32 位小写 hex，长度/字符/类型全部严格。
add_ulre_unit_test(TestResourceHandleCodec tests/TestResourceHandleCodec.cpp)
add_ulre_unit_test(TestResourceLifecycle tests/TestResourceLifecycle.cpp)

# CPU 短借用（R2-1）：借用期内载荷不得交还，且必须恰好归还一次。
add_ulre_unit_test(TestResourceBorrow tests/TestResourceBorrow.cpp)

# 共享持有份额（阶段 B02）：独立归还、最后一份判定、容量与身份作废。
add_ulre_unit_test(TestResourceHolderRights tests/TestResourceHolderRights.cpp LIBS ULRE.Debug)

# 可靠待退休（阶段 B03）：受理即关闭新准入、依赖阻塞保留、自动重试。
add_ulre_unit_test(TestResourceRetireBook tests/TestResourceRetireBook.cpp LIBS ULRE.Debug)
# 管理器侧泵动（阶段 C02）：待交接身份 → 图准入 → 依赖/证据驱动的退休。
add_ulre_unit_test(TestResourceRetirementDrain tests/TestResourceRetirementDrain.cpp LIBS ULRE.Debug)

# R4-LC 生命周期核心动态容量：双表预配、动态闭入、事务回滚与规模压力。
add_ulre_unit_test(TestResourceLifecycleCoreDynamic tests/TestResourceLifecycleCoreDynamic.cpp LIBS ULRE.Debug)

# 跨队列使用证据（阶段 B04）：全部队列完成才放行，Unknown/Pending 保留。
add_ulre_unit_test(TestResourceUseEvidence tests/TestResourceUseEvidence.cpp LIBS ULRE.Debug)

# 用途证据核心（设备无关，快速回路）：闭入/登记失败/容量组合与回滚。
# 只链 ULRE.Render.Vulkan.UseEvidenceCore + CMCore：改核心状态机时无需重建引擎链。
add_ulre_unit_test(TestUseEvidenceCore tests/TestUseEvidenceCore.cpp
                   LIBS ULRE.Render.Vulkan.UseEvidenceCore)
add_ulre_unit_test(TestProfileSafeTerminal tests/TestProfileSafeTerminal.cpp
                   LIBS ULRE.Render.Vulkan.UseEvidenceCore)

# R6 版本组合组持有契约与收益（纯 CPU，链同一份证据核心）。
add_ulre_unit_test(TestResourceVersionGroup tests/TestResourceVersionGroup.cpp
                   LIBS ULRE.Render.Vulkan.UseEvidenceCore)

# c06-fault-injection：跨资源的确定性故障门禁（槽表分配/释放失败、闭入容量耗尽、
# 多消费者份额、类间隔离）。设备无关，链同一份 UseEvidenceCore。
add_ulre_unit_test(TestCrossResourceFaultInjection tests/TestCrossResourceFaultInjection.cpp
                   LIBS ULRE.Render.Vulkan.UseEvidenceCore)

# R3 动态用途索引性能基线（手动运行；每个进程只测一个规模）。
add_ulre_unit_test(TestResourceUseIndexBenchmark tests/TestResourceUseIndexBenchmark.cpp
                   LIBS ULRE.Render.Vulkan.UseEvidenceCore)

# 测试线程收尾语义（设备无关，快速回路）：等待自然结束 vs 请求停止必须可区分。
# 只依赖 CMCore/Thread：钉住 StopThreadOrExit 不得截断有界一次任务。
add_ulre_unit_test(TestThreadTeardown tests/TestThreadTeardown.cpp)

# staging 阶段门禁（阶段 B05）：真实直读 IO + 阶段迁移纪律 + 泄漏归因。
add_ecs_test(TestStagingHandoffContract tests/TestStagingHandoffContract.cpp)

# 驻留与内容版本（阶段 B06）：CPU/GPU 正交状态、可重建与有损卸载判定。
add_ulre_unit_test(TestResourceResidency tests/TestResourceResidency.cpp)

# 生命周期快照（阶段 B07）：字段掩码、覆盖度、截断与证据统计。
add_ulre_unit_test(TestResourceLifecycleSnapshot tests/TestResourceLifecycleSnapshot.cpp LIBS ULRE.Debug)

# 字体缓存生产接线（阶段 B08）：可靠退休、关闭准入、自动收割与快照。
add_ecs_test(TestFontSourceRetirement tests/TestFontSourceRetirement.cpp)

# 唯一销毁授权（R2-2）：受管载荷在创建失败/替换/Clear/析构每条路径恰好销毁一次。
add_ecs_test(TestManagedResource tests/TestManagedResource.cpp)

# 释放上下文（R2-3）：稳定身份、有界任务、取消≠完成、迟到结果拒绝。
add_ulre_unit_test(TestResourceReleaseContext tests/TestResourceReleaseContext.cpp)

# 登记事务（R2-4）：准备失败不留名字/槽/边，提交不分配、不失败。
add_ulre_unit_test(TestRegistryCommit tests/TestRegistryCommit.cpp)

# 卸载准入（R2-5）：依赖阻塞、解除重试、准备/提交间重验、关闭顺序。
add_ulre_unit_test(TestUnloadAdmission tests/TestUnloadAdmission.cpp)

# 持久依赖图（R2-2）：反向索引、成环拒绝、已消亡 owner 拒绝。
add_ulre_unit_test(TestResourceDependencyGraph tests/TestResourceDependencyGraph.cpp)

# 退役事务（R2-4）：拒绝不得产生半截状态，句柄必须保持有效。
add_ecs_test(TestRetirementTransaction tests/TestRetirementTransaction.cpp)

# 退休票据（R2-4）：不可复制、只能消费一次、取消无泄漏。
add_ecs_test(TestRetirementReservation tests/TestRetirementReservation.cpp)

# 退役队列来源归属（R2-6）：共享队列按来源统计，重入与泵动中 Drain 受控。
add_ecs_test(TestRetirementQueueSource tests/TestRetirementQueueSource.cpp)

# 纹理资产句柄化（P2-1）：结构契约 + 空表解析必须失败。需要 ULRE::Engine
# 才能拿到 TextureAssetTable 的真实实现。
add_ecs_test(TestTextureHandleLifecycle tests/TestTextureHandleLifecycle.cpp)

# 图元资产句柄化（P2-2）：内联资产语义不变 + 无注册表时必须 fail-closed。
add_ecs_test(TestPrimitiveHandleLifecycle tests/TestPrimitiveHandleLifecycle.cpp)

# Buffer 句柄化（rhp-buffer-owner）：IBO 唯一所有权 + 失败不留半登记 + 借用阻塞准入关闭。
add_ecs_test(TestBufferHandleLifecycle tests/TestBufferHandleLifecycle.cpp)

# Buffer 托管生命周期专项（B1–B7）：比较身份、统一退休准入、最后归还责任交接与关闭收敛。
add_ecs_test(TestBufferLifecycleRepair tests/TestBufferLifecycleRepair.cpp)

# Buffer 本体用途证据门（C03）：录制/提交/多队列/隔离/覆盖与索引缺失的保守结论。
add_ecs_test(TestBufferC03Evidence tests/TestBufferC03Evidence.cpp)

# 退休受理准入/返回契约/域身份：受理后闭入、已受理的返回码、外域句柄与未绑定域。
add_ecs_test(TestBufferLifecycleAdmission tests/TestBufferLifecycleAdmission.cpp)

# R7 全链路验收（纯 CPU）：规模 128/129/4096/16384、3 CB×400、33 集合同资源、
# 跨 1024 并发覆盖/关闭/换代、失败回滚与退休反例（可重提交完成仍不退休）。
add_ecs_test(TestResourceAcceptanceR7 tests/TestResourceAcceptanceR7.cpp)

# R7 性能证据（纯 CPU）：CPU 分位、锁竞争等待代理、分配峰值、逻辑清零量 JSON。
add_ulre_unit_test(TestResourceAcceptancePerf tests/TestResourceAcceptancePerf.cpp
                   LIBS ULRE.Render.Vulkan.UseEvidenceCore)

# R7 独立 GPU 计时：真实 VkQueryPool timestamp 测量生产 IndexBuffer 填充提交。
add_ecs_test(TestResourceAcceptanceGpuR7 tests/TestResourceAcceptanceGpuR7.cpp)

# 关闭闸门（C03 关闭侧）：仍有录制/已录制命令单元时关闭必须 Blocked 且可重试。
add_ecs_test(TestBufferCloseGate tests/TestBufferCloseGate.cpp)

# 生命周期编译期栅栏：共享顶点池不可被业务层构造/销毁，借用入口仍可用。
add_ecs_test(TestLifecycleCompileFence tests/TestLifecycleCompileFence.cpp)

# 生命周期顺序不变量（源码级门禁）：ECS 先拆实体后销系统、退休时钟先解绑再清队列。
add_ecs_test(TestLifecycleOrderInvariants tests/TestLifecycleOrderInvariants.cpp)

# 遥测发布者/来源生命周期（纯 CPU）：表销毁顺序、重复注销、Reset 后重登记都必须安全。
add_ecs_test(TestTelemetryPublisherLifetime tests/TestTelemetryPublisherLifetime.cpp)

# 通道析构与管线移交（真机）：MaterialErrorFallback 关闭期二次删除的最小路线。
add_ecs_test(TestPipelinePassTeardownGPU tests/TestPipelinePassTeardownGPU.cpp)

# 模型模板行号句柄化（P2-3）：ABA 防护 + 旧语义行号路径不变。
add_ecs_test(TestModelTemplateHandleLifecycle tests/TestModelTemplateHandleLifecycle.cpp)

# 材质配方句柄化（P2-4）：配方身份 + 变体等值性纳入 handle。
add_ecs_test(TestMaterialRecipeHandleLifecycle tests/TestMaterialRecipeHandleLifecycle.cpp)

# 管线缓存值代际校验（P2-5）：缓存带句柄，无通道登记时语义不变。
add_ecs_test(TestPipelineHandleLifecycle tests/TestPipelineHandleLifecycle.cpp)

# rh4-shader-program：program 级缓存的身份与释放语义（纯 CPU，无需 GPU）。
add_ecs_test(TestShaderProgramOwnership tests/TestShaderProgramOwnership.cpp)

# rh4-render-pass：渲染通道缓存的准入与释放语义（纯 CPU，源码契约）。
add_ecs_test(TestRenderPassOwnership tests/TestRenderPassOwnership.cpp)

# rh4-batches-keys：批键的管线身份与批计划重放校验（纯 CPU，源码契约）。
add_ecs_test(TestBatchPlanKeys tests/TestBatchPlanKeys.cpp)

# rh4-environment-refs：环境侧只持纹理身份，不跨帧持裸指针（纯 CPU，源码契约）。
add_ecs_test(TestEnvironmentRefs tests/TestEnvironmentRefs.cpp)

# rh4-sampler-refs：采样器注册表归还与预设语义（纯 CPU，源码契约）。
add_ecs_test(TestSamplerOwnership tests/TestSamplerOwnership.cpp)
# c21-images：图像视图身份/借用，以及「视图借用清零后才销毁图像本体」的接线与顺序。
add_ecs_test(TestImageViewLifecycle tests/TestImageViewLifecycle.cpp)
# c23-descriptors：bindless 描述符资源的关闭准入、台账对称与关闭顺序。
add_ecs_test(TestBindlessDescriptorLifecycle tests/TestBindlessDescriptorLifecycle.cpp)

# rh4-font-owner：字体数据源身份、借用与缓存关闭（纯 CPU）。
add_ecs_test(TestFontSourceOwnership tests/TestFontSourceOwnership.cpp)

# b4a：字体**聚合体**注册表的身份、借用与释放语义（纯 CPU）。
add_ecs_test(TestFontSourceRegistry tests/TestFontSourceRegistry.cpp)

# rh-deferred-drain-wiring：借用归还后推迟载荷的收割语义与帧边界/关闭前接线（纯 CPU）。
add_ecs_test(TestDeferredDrainWiring tests/TestDeferredDrainWiring.cpp)

# rh4-compute-pipeline：compute 管线身份、借用与管理器所有权（纯 CPU）。
add_ecs_test(TestComputePipelineOwnership tests/TestComputePipelineOwnership.cpp)

# c03-pipeline-use-registration：每个 BindPipeline 之前必须有管线本体用途登记（纯 CPU，读源码）。
add_ecs_test(TestPipelineUseRegistrationContract tests/TestPipelineUseRegistrationContract.cpp)

# c03-key-mapping：Buffer/Texture/Pipeline 必须遵守同一套证据闭环（纯 CPU，读源码）。
add_ecs_test(TestC03CrossCategoryIdentityContract tests/TestC03CrossCategoryIdentityContract.cpp)

# rh4-material-textures：材质纹理只存句柄、指针现场借用（纯 CPU，无需设备）。
add_ecs_test(TestMaterialTextureHandles tests/TestMaterialTextureHandles.cpp)

# rh4-target-consumers：目标消费者的身份/借用形式（纯 CPU，无需设备）。
add_ecs_test(TestTargetConsumers tests/TestTargetConsumers.cpp)

# rh4-recipe-consumers：配方消费者改用借用、清理不得绕过借用（纯 CPU）。
add_ecs_test(TestRecipeConsumers tests/TestRecipeConsumers.cpp)

# rh8-source-ledger：资源来源账本（纯 CPU，运行期语义）。
add_ecs_test(TestResourceSourceLedger tests/TestResourceSourceLedger.cpp)

# 延迟退役队列（P3-1）：三态纪律（只有 Complete 允许释放）。纯 CPU，判据可判定。
add_ecs_test(TestDeferredRetirementQueue tests/TestDeferredRetirementQueue.cpp)

# 纯 CPU 同步规划：只链接 CMCore + ULRE.Render.Vulkan（无设备、无 Engine）。
add_ulre_unit_test(TestSyncPlan tests/TestSyncPlan.cpp LIBS ULRE.Render.Vulkan)
# rh5-wire-contract / WC-C：SyncResourceHandle↔统一句柄显式映射。纯 CPU 契约测试。
add_ulre_unit_test(TestSyncResourceHandleMapping tests/TestSyncResourceHandleMapping.cpp LIBS ULRE.Render.Vulkan)

# 资源身份统一：跨来源/跨登记实例不得互相冒充，未登记身份 fail-closed。
# 纯 CPU（链接 ULRE.Render.Vulkan 取账本与同步注册表实现，无设备）。
add_ulre_unit_test(TestResourceIdentityUnification tests/TestResourceIdentityUnification.cpp LIBS ULRE.Render.Vulkan)
# 方案 A / R1-A：提交追踪器（证据租约 + 物理队列同步域）纯 CPU 台架。
# 语义不依赖 ULRE_ENABLE_DEBUG_BRIDGE，故不加门控。
add_ulre_unit_test(TestSubmissionTracker tests/TestSubmissionTracker.cpp LIBS ULRE.Render.Vulkan)
# 方案 A / R3-A：帧提交事务 + 资源引用租约（§4.2/§4.5）纯 CPU 台架。
# 与追踪器解耦：不依赖 VkDevice/VkQueue/Fence，全部语义可判定。
add_ulre_unit_test(TestFrameSubmission tests/TestFrameSubmission.cpp LIBS ULRE.Render.Vulkan)
# TestSyncShadowContrast 依赖 hgl::render::BuildSyncContrast，而 SyncShadowContrast.cpp
# 只在 ULRE_ENABLE_DEBUG_BRIDGE=ON 时才编入 ULRE.Render.Vulkan
# （src/Render/Vulkan/CMakeLists.txt 的 18.0.1 组在选项关闭时 REMOVE_ITEM）。
# 与 TestFramePassScheduler / TestSyncTrace 同一口径：选项关闭时不注册目标，
# 否则基线构建报 LNK2019（配置门控缺口，非代码缺陷）。
if(ULRE_ENABLE_DEBUG_BRIDGE)
    add_ulre_unit_test(TestSyncShadowContrast tests/TestSyncShadowContrast.cpp LIBS ULRE.Render.Vulkan)
endif()
add_ulre_unit_test(TestSyncAutomatic tests/TestSyncAutomatic.cpp LIBS ULRE.Render.Vulkan)
# c17-sync：同步登记表的身份/代际/关闭顺序（纯 CPU，无设备）。
add_ulre_unit_test(TestSyncResourceCloseOrder tests/TestSyncResourceCloseOrder.cpp LIBS ULRE.Render.Vulkan)
add_ulre_unit_test(TestSyncHZBDependency tests/TestSyncHZBDependency.cpp LIBS ULRE.Render.Vulkan)

# 固定渲染路径配置合同（批次 B4）：组合校验、冻结语义、步骤顺序规划，全部纯 CPU。
add_ulre_unit_test(TestFixedPathConfig tests/TestFixedPathConfig.cpp)

# 同步回退与使用声明合同（批次 C6）：边台账表、步骤使用校验、事务归因、影子零注入。
# 影子对比同样调用 hgl::render::BuildSyncContrast ⇒ 与 TestSyncShadowContrast 同门控。
if(ULRE_ENABLE_DEBUG_BRIDGE)
    add_ecs_test(TestSyncFallback tests/TestSyncFallback.cpp)
endif()

# Core 层边界闸门：**只**链接 ULRE.ECS.Core（不链接 ULRE::Engine）。
# Core 头一旦重新引入 hgl/graph、hgl/render/vulkan 或 vulkan 头，本目标编不过；
# Core 实现若把符号落在 Render 侧，本目标链接失败。
add_executable(TestECSCoreBoundary tests/TestECSCoreBoundary.cpp)
target_link_libraries(TestECSCoreBoundary PRIVATE ULRE.ECS.Core)
set_target_properties(TestECSCoreBoundary PROPERTIES FOLDER "ULRE/Tests/ECS")

add_executable(TestHeadlessGameplayWorld tests/TestHeadlessGameplayWorld.cpp)
target_link_libraries(TestHeadlessGameplayWorld PRIVATE ULRE.ECS.Core)
set_target_properties(TestHeadlessGameplayWorld PROPERTIES FOLDER "ULRE/Tests/ECS")

add_ecs_test(TestTransformFlatStorage tests/TestTransformFlatStorage.cpp)

if(ULRE_ENABLE_DEBUG_BRIDGE)
    add_ecs_test(TestFrameDebugger tests/TestFrameDebugger.cpp)
    # 多附件同帧捕获（组事务）与 DebugBridge 生命周期合同。
    add_ecs_test(TestCaptureGroup tests/TestCaptureGroup.cpp)
    add_ecs_test(TestDebugBridgeLifecycle tests/TestDebugBridgeLifecycle.cpp)
    target_link_libraries(TestDebugBridgeLifecycle PRIVATE nlohmann_json::nlohmann_json)
    add_ecs_test(TestBufferSnapshotQueue tests/TestBufferSnapshotQueue.cpp)
    add_ecs_test(TestBufferSnapshotGPU tests/TestBufferSnapshotGPU.cpp)
endif()

if(ULRE_ENABLE_DEBUG_VIEW)
    add_ecs_test(TestDebugViewLifecycle tests/TestDebugViewLifecycle.cpp)
endif()

add_ecs_test(TestCSMIncrementalPass tests/TestCSMIncrementalPass.cpp)
if(ULRE_ENABLE_DEBUG_BRIDGE)
    add_ecs_test(TestFramePassScheduler tests/TestFramePassScheduler.cpp)
endif()
if(ULRE_ENABLE_DEBUG_BRIDGE AND ULRE_ENABLE_PROFILING)
    add_ecs_test(TestSyncTrace tests/TestSyncTrace.cpp)
endif()
add_ecs_test(TestCullOutputStreamContract tests/TestCullOutputStreamContract.cpp)
add_ecs_test(TestGraphicsContextShutdownCallbacks tests/TestGraphicsContextShutdownCallbacks.cpp)

# 方案 A / R2-D：ECSContext 关闭状态机契约（阶段状态、幂等回放、重入 Blocked、适配器语义）
add_ecs_test(TestEcsCloseStateMachine tests/TestEcsCloseStateMachine.cpp)

# 方案 A / R2-E：AppFramework::Close 宿主仲裁契约（真实窗口+设备：次序、唯一静默点、
# 重入 Blocked、幂等回放、析构兜底、全局态可重建）
add_ecs_test(TestAppFrameworkClose tests/TestAppFrameworkClose.cpp)

# 包围盒 SoA 存储 + 值类型句柄（组件 → BoundingBoxDataStorage/BoundingBoxAccessor 改造）
add_ecs_test(TestBoundingBoxStorage tests/TestBoundingBoxStorage.cpp)

# 渲染策略判定表（A1；A7a 起为收集/阴影能力的**唯一判据**）
add_ecs_test(TestRenderStrategyTable tests/TestRenderStrategyTable.cpp
    EXTRA_SOURCES support/pipeline/RenderStrategyParity.cpp)
# 测试目标强制开对拍（默认值 / 打开方式见 inc/hgl/common/RenderOptions.h §2）
target_compile_definitions(TestRenderStrategyTable PRIVATE ULRE_STRATEGY_PARITY_ENABLED=1)

# A3 材质变体表（静态键去重 + 预算制 fail-fast）
add_ecs_test(TestMaterialVariantTable tests/TestMaterialVariantTable.cpp)

# A4 材质运行期表（共享行 interned + CoW + refcount + 世代 + 每实例 slot）
add_ecs_test(TestMaterialRuntimeTable tests/TestMaterialRuntimeTable.cpp)

# TOML MaterialRecipe parser schema and diagnostics.
add_ecs_test(TestMaterialRecipeFile tests/TestMaterialRecipeFile.cpp)

# 材质数据块：授权行 → 物理行摊平、MDB1 二进制往返、坏输入拒绝。
add_ecs_test(TestMaterialDataBlockCodec tests/TestMaterialDataBlockCodec.cpp)
add_ecs_test(TestMaterialDataReferenceSet tests/TestMaterialDataReferenceSet.cpp)
add_ecs_test(TestMaterialTextureConfiguration tests/TestMaterialTextureConfiguration.cpp)

# 全局 SSBO 连续行区间与数据块整段上传（块→视图零拷贝、未就绪时 fail-closed、分配策略契约）。
add_ecs_test(TestGlobalSSBORowRange tests/TestGlobalSSBORowRange.cpp)

# 行退休/回收凭据时钟契约（R3-G）：成功提交数口径、静默门控、帧计数禁用（源码契约）。
add_ecs_test(TestRetirementCredentialClock tests/TestRetirementCredentialClock.cpp)

# S3-A：提交凭据链端到端契约（token 产生 → tracker 判定 → 事务绑定 → 选择槽退役）。
# 纯源码契约：无设备环境下钉住「只在真实成功提交产生、只在能证明完成时消费」。
add_ecs_test(TestSubmissionEvidenceChain tests/TestSubmissionEvidenceChain.cpp)

# rh7-production-token-contract：生产侧用途/提交/退休凭据契约普查（源码契约）。
# 录制期声明用途 → 提交 token 绑定 → 未提交撤销 / 未知隔离，外加 15 个退休入口的凭据形状。
add_ecs_test(TestProductionTokenContract tests/TestProductionTokenContract.cpp)

# rh7-production-retire-wiring：零生产调用者的带凭据退休入口接线验收。
# 请求簿纯 CPU 行为 + 生产端 park / 帧边界派发 / 关闭收敛的源码契约。
add_ecs_test(TestProductionRetireWiring tests/TestProductionRetireWiring.cpp)

# rh7-open-geometry-gate：几何域凭据 scoped 退休开闸（S3）。
# 凭据字段/裁决真值表/请求簿几何列/scoped 准入与四步收敛/证明单调性 + 接线源码契约。
add_ecs_test(TestGeometryGateCredential tests/TestGeometryGateCredential.cpp)

# rh7-unpin-gate：退休阈值统一 fail-closed + 材质数据块行解除永久 pin。
# 阈值换算/凭据序号簿真值 + 六个生产站点与 Clear 有界退休的接线源码契约。
add_ecs_test(TestUnpinGateContract tests/TestUnpinGateContract.cpp)

# S3-A 真机行为验收：同一凭据链在真实设备上的产生/判定/失败分支。
# 无 GPU 环境时自行跳过（与 TestBufferSnapshotGPU 同口径）。
add_ecs_test(TestSubmissionEvidenceGPU tests/TestSubmissionEvidenceGPU.cpp)
# P3-2：延迟退役的真机验收（多帧 + fence 环复用 + 伪造凭据隔离）
add_ecs_test(TestDeferredRetirementGPU tests/TestDeferredRetirementGPU.cpp)
# P3-3：运行期单资产热卸载的真机压力验收
add_ecs_test(TestHotUnloadStressGPU tests/TestHotUnloadStressGPU.cpp)
# rhp-buffer-transfer-cap：IBO 双向 transfer 能力位的真机验收（四条 policy 各走一次
# 以 IBO 为源的真实 vkCmdCopyBuffer + 生产提交 + 证明完成 + 内容比对）。
add_ecs_test(TestBufferTransferCapGPU tests/TestBufferTransferCapGPU.cpp)
# rhp-buffer-uses：生产上传队列的真机证据交接（用途登记 / 三态提交 / 凭据式完成 /
# CB 重用收敛 / 未提交 discard / 不可判定保守保活，故障分支用生产注入点确定性触发）。
add_ecs_test(TestBufferUploadUsesGPU tests/TestBufferUploadUsesGPU.cpp)
# rhp-buffer-retire：IBO 生产退休路径的真机验收（GPU 在飞时退休 / 借用与完成两种次序 /
# 拒绝可重试 / 无证明保守保留 / 关闭 Blocked 后收敛，全部走生产退休环与完成预言机）。
add_ecs_test(TestBufferRetireGPU tests/TestBufferRetireGPU.cpp)
# Phase M2：DeviceMemoryPool 真机验收（Chunk 共享/热复用/持久映射/直通独占/分桶隔离）。
add_ecs_test(TestDeviceMemoryPoolGPU tests/TestDeviceMemoryPoolGPU.cpp)
# rh11-gpu-geometry：几何资产凭据 scoped 退休的真机验收（在飞受理不销毁 / 证明后归还行资源
# 并清零基址行 / 有限水位回收后清零绘制参数行 / 无凭据被拒后可经派发簿补救）。
add_ecs_test(TestGeometryRetireGPU tests/TestGeometryRetireGPU.cpp)
# rh11-geometry-buffer-pool：共享顶点池子范围退休的真机验收（时钟继承 / 无完成证明不复用 /
# 队列身份缺失不放行 / 水位覆盖后才交回 allocator）。
add_ecs_test(TestGeometryBufferPoolLifecycleGPU tests/TestGeometryBufferPoolLifecycleGPU.cpp)
# rh11-geometry-pool-close：共享顶点池在设备丢失关闭路径上的寿命验收
# （推迟状态必须被兑现，不得留到模块析构后才交给已亡的分配器）。
add_ecs_test(TestGeometryPoolCloseGPU tests/TestGeometryPoolCloseGPU.cpp)
# rh11-line-usegate：线条绘制用途闸门的真机行为验收
# （L1 空命令单元 / L2 身份不可用 / L3 Read 登记 / L4 幂等 / L5 收口后拒绝）。
add_ecs_test(TestLineUseGateGPU tests/TestLineUseGateGPU.cpp)# c17-native-sync-objects：Fence/Semaphore 身份与退役前置的真机验收
# l3-line-contract：SimpleLine 派发上限/就绪门禁/64 线程组与示例自检契约（纯 CPU）。
add_ecs_test(TestSimpleLineContract tests/TestSimpleLineContract.cpp)
# dls-generators：Editor/Debug 线框形状生成器纯 CPU 单测。
add_ecs_test(TestLineShapeGenerator tests/TestLineShapeGenerator.cpp)
# dls-contract：DebugLineShape 句柄/无 Entity/Component/LineList 复用/就绪门禁契约（纯 CPU）。
add_ecs_test(TestDebugLineShapeContract tests/TestDebugLineShapeContract.cpp)
add_ecs_test(TestSceneCurveContract tests/TestSceneCurveContract.cpp)
# （未 signal 拒绝且零状态变化、指针复用旧身份不复活、二进制须外部担保、timeline 按计数）。
add_ecs_test(TestNativeSyncObjectRetireGPU tests/TestNativeSyncObjectRetireGPU.cpp)
# l3-line-growth-gpu：线条缓冲在飞扩容、容量不回退、在飞关闭收敛的真机验收。
add_ecs_test(TestLineGrowthGPU tests/TestLineGrowthGPU.cpp)
add_ecs_test(TestDynamicMeshContract tests/TestDynamicMeshContract.cpp)
add_ecs_test(TestDynamicMeshGPU tests/TestDynamicMeshGPU.cpp)
add_ecs_test(TestSplineMeshContract tests/TestSplineMeshContract.cpp)
add_ecs_test(TestSplineMeshGPU tests/TestSplineMeshGPU.cpp)
add_ecs_test(TestParticleRenderGPU tests/TestParticleRenderGPU.cpp)
add_ecs_test(TestOffscreenColorOnlyGPU tests/TestOffscreenColorOnlyGPU.cpp)
add_ecs_test(TestImpostorMrtGPU tests/TestImpostorMrtGPU.cpp)
add_ecs_test(TestImpostorFixedColorGPU tests/TestImpostorFixedColorGPU.cpp)
add_ecs_test(TestImpostorPbrCaptureGPU tests/TestImpostorPbrCaptureGPU.cpp)
add_ecs_test(TestImpostorJobGPU tests/TestImpostorJobGPU.cpp)
add_ecs_test(TestImpostorGpuConvertGPU tests/TestImpostorGpuConvertGPU.cpp)
add_ecs_test(TestImpostorBillboardGPU tests/TestImpostorBillboardGPU.cpp)
add_ecs_test(TestImpostorPbrForwardGPU tests/TestImpostorPbrForwardGPU.cpp)
add_ecs_test(TestImpostorGpuBatchGPU tests/TestImpostorGpuBatchGPU.cpp)
add_ecs_test(TestImpostorLifecycleGPU tests/TestImpostorLifecycleGPU.cpp)
add_ecs_test(TestImpostorExport tests/TestImpostorExport.cpp)
add_ecs_test(TestImpostorAsset tests/TestImpostorAsset.cpp)
if(TARGET AssetBakeTool)
    add_dependencies(TestImpostorAsset AssetBakeTool)
endif()
add_ecs_test(TestImpostorAssetLoadGPU tests/TestImpostorAssetLoadGPU.cpp)
add_ecs_test(TestImpostorLod tests/TestImpostorLod.cpp)
add_ecs_test(TestImpostorLodGPU tests/TestImpostorLodGPU.cpp)
add_ecs_test(TestImpostorShadowGPU tests/TestImpostorShadowGPU.cpp)
add_ecs_test(TestImpostorEndToEndGPU tests/TestImpostorEndToEndGPU.cpp)
add_dependencies(TestImpostorEndToEndGPU AssetBakeTool)
add_ecs_test(TestMultiWindowOffscreenGPU tests/TestMultiWindowOffscreenGPU.cpp)
add_ecs_test(TestMultiviewIsolationGPU tests/TestMultiviewIsolationGPU.cpp)
add_ecs_test(TestInstanceTransformGPU tests/TestInstanceTransformGPU.cpp)
add_ecs_test(TestInstanceAlphaBlendGPU tests/TestInstanceAlphaBlendGPU.cpp)
add_ecs_test(TestMultiframeOffscreenGPU tests/TestMultiframeOffscreenGPU.cpp)
add_ecs_test(TestInstanceShadowGPU tests/TestInstanceShadowGPU.cpp)
add_ecs_test(TestBillboardReferenceShadowGPU tests/TestBillboardReferenceShadowGPU.cpp)
add_ecs_test(TestCardShadowGPU tests/TestCardShadowGPU.cpp)
add_ecs_test(TestCardShadowLayersGPU tests/TestCardShadowLayersGPU.cpp)
add_ecs_test(TestCardShadowRasterGPU tests/TestCardShadowRasterGPU.cpp)
add_ecs_test(TestCardShadowGpuPcf tests/TestCardShadowGpuPcf.cpp)
add_ecs_test(TestCardShadowProductionPcf tests/TestCardShadowProductionPcf.cpp)
add_ecs_test(TestInstanceVisibilityGPU tests/TestInstanceVisibilityGPU.cpp)
  add_ecs_test(TestInstanceShadowReceiveGPU tests/TestInstanceShadowReceiveGPU.cpp)
  add_ecs_test(TestCardShadowLayerRasterProductionGPU tests/TestCardShadowLayerRasterProductionGPU.cpp)
add_ecs_test(TestCardShadowCsmPartitionGPU tests/TestCardShadowCsmPartitionGPU.cpp)
add_ecs_test(TestCardShadowProductionGpuGate tests/TestCardShadowProductionGpuGate.cpp)
add_ecs_test(TestCardShadowCsmCacheLifeGPU tests/TestCardShadowCsmCacheLifeGPU.cpp)
add_ecs_test(TestCardShadowCsmRetirementGPU tests/TestCardShadowCsmRetirementGPU.cpp)
add_ecs_test(TestCardShadowPublicExclusionGPU tests/TestCardShadowPublicExclusionGPU.cpp)
# c06-bare-render-path：裸 world->Render（交换链主帧）驱动 N 帧后关闭必须收敛。
# 归因依赖 ResourceUseIndex::DescribeHolders（集合 label + 状态）。
add_ecs_test(TestBareRenderCloseGPU tests/TestBareRenderCloseGPU.cpp)
# rh11-text-teardown：文本拆除闸门（空资源表行为 + 完成证明门控契约）。
add_ecs_test(TestTextTeardown tests/TestTextTeardown.cpp)

# c24b-texture-gate-tighten：bindless 纹理句柄消费者清单（每个站点必须声明退休证据来源；
# 新增站点未登记即失败；仍存在「仅所有权寿命」站点 ⇒ Unindexed 必须继续放行）。
add_ecs_test(TestTextureUseCoverageAudit tests/TestTextureUseCoverageAudit.cpp)

# c24c-texture-shares：纹理资产消费者份额（最后归还钩子真行为 + 退休门/接线源码契约）。
add_ecs_test(TestTextureAssetShares tests/TestTextureAssetShares.cpp)

# c41-material-recipe：配方身份级退休 + 消费者份额（份额挡退休、泵动退休、Clear 作废份额）。
add_ecs_test(TestMaterialRecipeLifecycle tests/TestMaterialRecipeLifecycle.cpp)
# c42-material-data：数据块身份级退休 + 消费者份额（句柄往返、借用推迟载荷、两阶段登记回滚）。
add_ecs_test(TestMaterialDataBlockLifecycle tests/TestMaterialDataBlockLifecycle.cpp)
# c52-environment：环境资产身份级退休 + 消费者份额（域边界：与 EnvironmentManager 无份额关系）。
add_ecs_test(TestEnvironmentLifecycle tests/TestEnvironmentLifecycle.cpp)
# c44-model-template：模型模板消费者份额（份额挡退休、失效身份拒发行、绑定取份额）。
add_ecs_test(TestModelTemplateShares tests/TestModelTemplateShares.cpp)
# c43a-primitive-ibo-window：IBO 裸指针借用窗口收口 + 站点审计门禁。
add_ecs_test(TestGeometryIBOWindow tests/TestGeometryIBOWindow.cpp)
# p5-test-text-buffers：文本 SSBO 三表在飞扩容、旧表保活、逐帧写入与关闭收敛真机验收。
add_ecs_test(TestTextBufferCoverageGPU tests/TestTextBufferCoverageGPU.cpp)
add_ecs_test(TestBufferRangePoolGPU tests/TestBufferRangePoolGPU.cpp)
# p8-enforce-boundary：生产接线下的可执行线程边界（守卫启用 + 异线程 fail-closed）真机验收。
add_ecs_test(TestProductionBoundaryGuardGPU tests/TestProductionBoundaryGuardGPU.cpp)
# rh11-geometry-holds：几何经 BufferManager 路径装配时的 BDA 保活份额真机验收。
add_ecs_test(TestGeometryHoldsGPU tests/TestGeometryHoldsGPU.cpp)

# c01-real-upload：IO→上传→GPU 生产链的完成证据真机验收（Direct-to-Staging 真实 DMA /
# 终态恰好一次 / 目标字节逐字节落位 / 提交失败与不可判定的一次性收敛与保守保活）。
add_ecs_test(TestGeometryStagingUploadGPU tests/TestGeometryStagingUploadGPU.cpp)

# rh11-gpu-pipeline：图形管线凭据 scoped 退休的真机验收（生产材质链建真 VkPipeline +
# 真实在飞提交；fail-closed 负例、通道/管理器/帧三级泵、关闭期收敛、零泄漏）。
add_ecs_test(TestPipelineRetireGPU tests/TestPipelineRetireGPU.cpp)

# rh11-gpu-texture：纹理资产凭据 scoped 退休的真机验收（句柄/凭据/在途三类 fail-closed
# 负例、在飞受理不销毁、管理器泵与帧级合泵、Destory→凭据簿→派发的生产链、关闭期收敛）。
add_ecs_test(TestTextureRetireGPU tests/TestTextureRetireGPU.cpp)
add_ecs_test(TestTextureMipUploadGPU tests/TestTextureMipUploadGPU.cpp)
add_ecs_test(TestTextureMipStreamRenderGPU tests/TestTextureMipStreamRenderGPU.cpp)
add_ecs_test(TestTextureArrayProductionGPU tests/TestTextureArrayProductionGPU.cpp)
add_ecs_test(TestTextureArrayReleasePackageGPU tests/TestTextureArrayReleasePackageGPU.cpp)

# rh11-multiworld-close：多世界关闭期收敛的真机验收（三世界同设备、逆序/正序关闭、
# 关闭后宿主借用解除 fail-closed、宿主 Blocked 保留依赖树后重试、关闭后析构零 AV）。
add_ecs_test(TestMultiWorldCloseGPU tests/TestMultiWorldCloseGPU.cpp)

# rh11-performance：资源凭据退休链的真机性能回归（每轮生命周期闭合、待证明深度有界、
# 累计入队等于累计归还、p95 与后半程均值不退化、对象数回到基准、零验证层错误）。
add_ecs_test(TestResourceRetirePerfGPU tests/TestResourceRetirePerfGPU.cpp)
# rh7-texture-row-retire：纹理配置行的凭据退休（记账取 max / 无凭据 fail-closed /
# 阈值取触碰序号 / 到期才归还行号并推进分配代 / 陈旧与跨池分配拒绝）。
add_ecs_test(TestTextureRowEvidenceRetire tests/TestTextureRowEvidenceRetire.cpp)
# rh6-main-draw：主 Draw 的 ICB 读用途登记真机验收（参数/状态门 + Recording 登记去重 +
# GPU 侧真实读取（fill→barrier→copy→读回比对）+ 真实提交绑定与完成证明逐轮收敛）。
add_ecs_test(TestMainDrawUsesGPU tests/TestMainDrawUsesGPU.cpp)

# rh6-compute：compute dispatch 的资源用途登记与提交完成收敛真机验收（参数/状态门 +
# 读写用途去重 + GPU 侧真实读写（fill→barrier→copy→读回比对）+ 在飞保活与身份拒绝 +
# 一次性单元自动收敛 + 多队列 wrapper 凭据不得互相背书）。
add_ecs_test(TestComputeUsesGPU tests/TestComputeUsesGPU.cpp)

# rh6-model-indirect：模型间接绘制的数据缓冲读用途登记真机验收（参数/状态门 +
# 批级聚合登记与同键去重 + 缺省跳过 + GPU 侧真实读取（fill→barrier→copy→读回比对）+
# 提交绑定与完成证明逐轮收敛 + 在飞拒绝 + 一次性单元自动退休）。
add_ecs_test(TestModelIndirectUsesGPU tests/TestModelIndirectUsesGPU.cpp)

# rh6-shadow：阴影 pass 附件写用途登记真机验收（参数/状态门 + 真实离屏目标聚合登记 +
# 两入口共用同一附件身份 + 空槽容忍与容量门 + 真实提交绑定与完成证明收敛 + 多 strip 全新集合）。
add_ecs_test(TestShadowUsesGPU tests/TestShadowUsesGPU.cpp)

# rh6-offscreen：离屏提交的完成回报与用途收敛真机验收（无手动收敛的多轮槽复用 +
# 未提交槽丢弃协议 + 幂等回报 + 未知凭据/零队列 fail-closed + 带未回报提交的关闭收敛）。
add_ecs_test(TestOffscreenUsesGPU tests/TestOffscreenUsesGPU.cpp)

# rh6-upload：纹理上传端到端与三态回收的真机证据（完成/Queued 取消/InFlight 撤销/
# 派发失败注入+清障重试，内容读回逐字节比对，宽限泵回收后追踪对象回基线）。
add_ecs_test(TestTextureUploadRetireGPU tests/TestTextureUploadRetireGPU.cpp)

# rh6-readback：帧外读回托管化的真机证据（源码契约禁旁路 + 同步/buffer/批量读回内容
# 逐字节一致 + 失败注入残局挂账 + 清障恢复 + Close 后挂账与追踪对象清零）。
add_ecs_test(TestReadbackTrackedGPU tests/TestReadbackTrackedGPU.cpp)

# rh5-range-allocations：连续行区间在真实设备上的分配/复用/全有或全无语义。
add_ecs_test(TestRowRangeAllocationGPU tests/TestRowRangeAllocationGPU.cpp)

# r5-wire-contract：GPU 线契约（ABA 双代数 + PollDeviceRowPools 折算 + R5-b 时钟 +
# 连续区间 marker 回读 + shader/字段契约钉），全部走真实 VulkanDevice 与内容读回。
add_ecs_test(TestWireContractGPU tests/TestWireContractGPU.cpp)

# 资源遥测账本（P4-1）：纯 CPU 聚合语义。
add_ulre_unit_test(TestResourceTelemetryLedger tests/TestResourceTelemetryLedger.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileContract tests/TestProfileContract.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileRecorder tests/TestProfileRecorder.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileMerge tests/TestProfileMerge.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestQueryCapabilities tests/TestQueryCapabilities.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestQueryBudget tests/TestQueryBudget.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileFrame tests/TestProfileFrame.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileStore tests/TestProfileStore.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileReader tests/TestProfileReader.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileStream tests/TestProfileStream.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfilePipeline tests/TestProfilePipeline.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileResourceLedger tests/TestProfileResourceLedger.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileMemory tests/TestProfileMemory.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileResourceObservability tests/TestProfileResourceObservability.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileBenchmarkDriver tests/TestProfileBenchmarkDriver.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileBenchmarkRaw tests/TestProfileBenchmarkRaw.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileBenchmarkStats tests/TestProfileBenchmarkStats.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileCostLocal tests/TestProfileCostLocal.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileF7Protocol tests/TestProfileF7Protocol.cpp LIBS ULRE.Debug)
add_ecs_test(TestProfileF7Fixture tests/TestProfileF7Fixture.cpp)
add_ecs_test(TestProfileF7Measure tests/TestProfileF7Measure.cpp)
add_ulre_unit_test(TestProfileBenchmarkCompare tests/TestProfileBenchmarkCompare.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestProfileBenchmarkReport tests/TestProfileBenchmarkReport.cpp LIBS ULRE.Debug)
add_ulre_unit_test(TestRenderProfileDispatch tests/TestRenderProfileDispatch.cpp LIBS ULRE.Debug)
if(ULRE_ENABLE_PROFILING)
    add_ulre_unit_test(TestProfileResourceUse tests/TestProfileResourceUse.cpp LIBS ULRE.Render.Vulkan)
endif()
if(ULRE_ENABLE_PROFILING)
    add_ulre_unit_test(TestProfileCompat tests/TestProfileCompat.cpp LIBS ULRE.ECS.Core)
    add_ulre_unit_test(TestQueryScope tests/TestQueryScope.cpp LIBS ULRE.Render.Vulkan)
    add_ulre_unit_test(TestQueryStateMachine tests/TestQueryStateMachine.cpp LIBS ULRE.Render.Vulkan)
endif()

# 资源遥测协议（P4-3）：字段契约。实现编在 ULRE_ENABLE_DEBUG_BRIDGE 门控内，
# 关闭时不注册目标（与 TestSyncShadowContrast 同一口径，避免基线构建 LNK2019）。
if(ULRE_ENABLE_DEBUG_BRIDGE)
    add_ulre_unit_test(TestResourceTelemetryJson tests/TestResourceTelemetryJson.cpp LIBS ULRE.Render.Vulkan)

    # 实体级悬垂引用审计（rh8-dangling-audit）：引用簿语义 + 世界帧边界重读 + 协议字段契约。
    # 要建真实 ECSContext 并挂真实组件，故走 add_ecs_test（链 ULRE::Engine）；
    # 审计实现编在 DebugBridge 门控内，因此与上一条同口径只在开启时注册。
    add_ecs_test(TestDanglingReferenceAudit tests/TestDanglingReferenceAudit.cpp LIBS ULRE.Render.Vulkan)
endif()

# 资源遥测生产注销点（交接评审④）：真实销毁/跨上下文/地址复用，纯 CPU。
add_ecs_test(TestResourceTelemetryProductionLifetime tests/TestResourceTelemetryProductionLifetime.cpp)

# 材质数据块资产层：三种文件形态 → 同一句柄、坏输入留在表里、无设备上传软失败。
add_ecs_test(TestMaterialDataBlockAsset tests/TestMaterialDataBlockAsset.cpp)

# 批量材质的行绑定入口：数据块行 → 池行号 → GlobalSSBOBinding 的组合契约，
# 以及 builder 源码里「先上传再判越界」的顺序契约。
add_ecs_test(TestRenderableBuilderDataRow tests/TestRenderableBuilderDataRow.cpp)

# 矩形(RECT)文本排版：折行 / 单词边界 / 省略号 / 高度裁剪 / 纯测量 / 组件接口。
add_ecs_test(TestTextRectLayout tests/TestTextRectLayout.cpp)

# 单色点阵字体源（VGA8.F16 8x16、FM-T-437.F08 8x8 等）：参数化宽高加载与度量。
add_ecs_test(TestMonoBitmapFontSource tests/TestMonoBitmapFontSource.cpp)

# 环境资产规约（`*.env.toml`）：五组字段往返 + `Presence` 三态 + 枚举拼写别名
# + `[[sh9.bands]]` 顺序 + 元数据 struct_meta/elem_kind 接线。
add_ecs_test(TestEnvironmentCodec tests/TestEnvironmentCodec.cpp)

# 环境资产表（`env:` URI）：身份 / 按名查询 / 缓存 / 扩展名与类型门禁
# + `ApplyEnvironmentSpec` 的 `Presence` 局部覆盖语义。
add_ecs_test(TestEnvironmentAssetURI tests/TestEnvironmentAssetURI.cpp)

# 配方差量继承（`parent`）：合并口径 + 注册表两阶段加载。
add_ecs_test(TestMaterialRecipeInheritance tests/TestMaterialRecipeInheritance.cpp)

# 材质异步解析落地层（Tier 2 工作线程解析 → Tier 3 主线程提交）：
# 挂接/摘除契约 + 跨任务父子继承推进 + 坏输入留诊断不崩。
add_ecs_test(TestMaterialAsyncCompiler tests/TestMaterialAsyncCompiler.cpp)

# 材质装载车道（池 + 编译器 + 泵送节奏封装）：懒启动幂等 / 整目录投递 /
# 门禁语义 / 收尾 Drain 不丢成品 / 无注册表收尾 / 收尾后重启。
add_ecs_test(TestMaterialAsyncLoadLane tests/TestMaterialAsyncLoadLane.cpp)

# 示例用数据块文件（`pbr_10x10_grid.material_data.toml`）：形状 + 逐行数值与生成公式
# 一致 + 演示源码不再逐行硬编码。
add_ecs_test(TestPbrGridDataBlock tests/TestPbrGridDataBlock.cpp)

# 示例用纹理数组规约（`*.texarray.toml`）：六个文件按台账解析 + 缺省层名带父目录
# + 坏输入整张拒绝 + `texarray:` URI 映射 + 示例不再手工装配 2D 数组。
add_ecs_test(TestTextureArraySpec tests/TestTextureArraySpec.cpp)
add_ecs_test(TestTextureMipStreaming tests/TestTextureMipStreaming.cpp)

# 手工建实体示例的行绑定入口：`GetRowBinding` / `GetGlobalSSBOBindingAt` /
# `WorkObject::GetMaterialDataBinding` 三层契约（失败不写 out、先上传再取行号）。
add_ecs_test(TestMaterialDataRowBinding tests/TestMaterialDataRowBinding.cpp)

# 阶段 A 台账门禁：示例的材质数据块文件集合 / 块名 / 行类型 / 行数 / 抽样行值。
add_ecs_test(TestExampleMaterialDataBlocks tests/TestExampleMaterialDataBlocks.cpp)

# TOML GeometryAsset parser schema and diagnostics.
add_ecs_test(TestGeometryAssetFile tests/TestGeometryAssetFile.cpp)

# GeometryAsset 提交路径的所有权契约（R4-pre-a，无需 GPU）。
add_ecs_test(TestGeometryAssetOwnership tests/TestGeometryAssetOwnership.cpp)

# Geometry 生命周期状态机（R4-a，无需 GPU）：状态只能由显式转换改变。
add_ecs_test(TestGeometryRetirement tests/TestGeometryRetirement.cpp)

# TOML PrimitiveAsset parser (geometry + recipe binding).
add_ecs_test(TestPrimitiveAssetFile tests/TestPrimitiveAssetFile.cpp)

# Asset factory: self-registering type -> loader table + unregistered-type fallback.
add_ecs_test(TestAssetFactory tests/TestAssetFactory.cpp)

# Geometry preset library: every shape name used by examples must resolve to a TOML.
add_ecs_test(TestGeometryPreset tests/TestGeometryPreset.cpp)

# TOML LevelSpec parser: schema, references, type-specific keys, and parent cycles.
add_ecs_test(TestLevelFile tests/TestLevelFile.cpp)

# rh4-level-refs：关卡实例只持几何身份、不跨帧持裸资产指针（行为 + 源码契约）
add_ecs_test(TestLevelRefs tests/TestLevelRefs.cpp)

# rh5-template-owner：模板绑定按身份核对（行号会被复用）——行为 + 源码契约
add_ecs_test(TestTemplateBindingIdentity tests/TestTemplateBindingIdentity.cpp)

# rh5-template-links：旧语义行号不得在注册表就绪后继续生效（行为 + 源码契约）
add_ecs_test(TestTemplateLinkFallback tests/TestTemplateLinkFallback.cpp)

# 阶段二：多材质场景装载的资产级材质下标透传 + 实例化行选择逻辑（纯数据用例）。
add_ecs_test(TestStaticMeshMultiMaterial tests/TestStaticMeshMultiMaterial.cpp)

# 统一序列化框架（TestSerializeArchive）、资产 URI（TestAssetURI）、MetaObject 生命周期
# （MetaObjectTest）三个用例已随实现一起下沉到 CMAssetsManage/test/，由
# use_cm_module(CMAssetsManage) 带进构建；ctest 名称与 LABELS 不变，本文件不再登记。

# Asset reflection codegen: TOML round-trip, metadata table, FlatBuffers round-trip.
# 纯数据往返，不需要设备/窗口，因此在 CI 里也能跑，用来挡住
# 「改了 C++ 结构但忘记重新生成」与「生成器改坏了语义」。
find_package(flatbuffers CONFIG QUIET)
if(flatbuffers_FOUND)
    add_ecs_test(TestAssetReflection tests/TestAssetReflection.cpp
        LIBS flatbuffers::flatbuffers)
else()
    message(STATUS "flatbuffers 未找到：跳过 TestAssetReflection（含 FlatBuffers 往返用例）")
endif()

# 材质配方规约（`*.recipe.toml`）的字段契约：`Presence<T>` 三态、枚举拼写、
# 字符串数组 presence、局部覆盖往返与 FlatBuffers 往返。
# 与 TestAssetReflection 一样是纯数据用例，用来挡住「改了 Spec 但忘记重新生成」
# 与「生成器改坏了 Presence 语义」。
if(flatbuffers_FOUND)
    add_ecs_test(TestMaterialRecipeCodec tests/TestMaterialRecipeCodec.cpp
        LIBS flatbuffers::flatbuffers)
else()
    message(STATUS "flatbuffers 未找到：跳过 TestMaterialRecipeCodec（含 FlatBuffers 往返用例）")
endif()

add_ecs_test(TestComponentRows tests/TestComponentRows.cpp)

# EntityID 世代宽度判据：同槽位跨 2^16 复用后旧句柄必须失效（uint32 世代，结构体仍 8 字节）
add_ecs_test(TestEntityHandleGeneration tests/TestEntityHandleGeneration.cpp)

add_ecs_test(TestVisibilityStorage tests/TestVisibilityStorage.cpp)

add_ecs_test(TestBoundingVolumeCull tests/TestBoundingVolumeCull.cpp)

# 诊断探针（T0 量化基线 + T4 旋转提取证据）：只打印数值，不做通过/失败判定
add_ecs_test(ProbeTransformDiagnostics tests/ProbeTransformDiagnostics.cpp)

# 批 1.3 C5 判据探针：一次性告警闩必须**每实例**（进程级 static ⇒ 第二个世界静默）。
# 判据（外部）：跑完 grep -c "切片起点未 4 行对齐" ⇒ 期望 2（两个实例各 1）。
add_ecs_test(ProbeWarnLatchPerWorld tests/ProbeWarnLatchPerWorld.cpp)

# S1/S2 判据：同类型系统替换必须摘旧实例；裸行池 Row() 必须验活跃（+ 两个池语义对齐 + 析构顺序钉）
add_ecs_test(TestSystemReplaceAndPoolLiveness tests/TestSystemReplaceAndPoolLiveness.cpp)

# §2 #11 判据：PrepareFrame 必须是每帧一次的真守卫（同帧三次调用只做一次准备）
add_ecs_test(TestFramePrepareOncePerFrame tests/TestFramePrepareOncePerFrame.cpp)

# 步骤4 判据：帧提交等待列表（车道累积/提升/取走清空/主帧收尾/超限截断）
add_ecs_test(TestFrameLaneWaitSet tests/TestFrameLaneWaitSet.cpp)

# 步骤7 判据：模型展开路由表（一级/二级索引规则、pass 分区隔离、容量边界、越界丢弃）
add_ecs_test(TestModelGroupRoutingTables tests/TestModelGroupRoutingTables.cpp)

# 步骤7 判据：批分区暂存（pass 隔离、行字段、容量边界、批号越界丢弃）
add_ecs_test(TestBatchLayoutStaging tests/TestBatchLayoutStaging.cpp)

# 步骤9 判据：上传任务调度（id 分配、撤销三态、完成提取、staging 背压、队列/在飞/注销）
add_ecs_test(TestUploadTaskScheduler tests/TestUploadTaskScheduler.cpp)

# §3-②/⑥ 判据：相机纯读（Resolve）与认领（Ensure）分离（+ 实体级相机模板编译期禁死）
add_ecs_test(TestCameraResolveAndClaim tests/TestCameraResolveAndClaim.cpp)

# 相机取景/交互换算：包围球取景距离、每像素世界尺寸、缩放范围与聚焦记录
add_ecs_test(TestCameraFramingAndViewModel tests/TestCameraFramingAndViewModel.cpp)

# 阶段三判据：资产装载顺序图（后缀规范化 / 引用计数 / 拓扑闭包 / 有环终止）
add_ecs_test(TestAssetLoadGraph tests/TestAssetLoadGraph.cpp)

# 阶段三判据：不装载也能抽出场景/配方依赖（内存内合成 MDL2 包与配方文本）
add_ecs_test(TestModelDependencyExtractor tests/TestModelDependencyExtractor.cpp)

# 包级二进制摘要索引（.asset_summary.bin）契约：写入/解析/二分/损坏拒绝
add_ecs_test(TestPackSummary tests/TestPackSummary.cpp)

# 阶段三判据：模型包 + 配方 → 任务单（去重 / 拓扑序 / 配方缺失降级 / 坏包拒绝）
add_ecs_test(TestModelLoadPlan tests/TestModelLoadPlan.cpp)

# MDL3 显式材质绑定解析与分类错误回退（无需 GPU）
add_ecs_test(TestModelMaterialBinding tests/TestModelMaterialBinding.cpp)

# 阶段四判据：异步场景句柄的状态机与句柄表去重（不碰设备）
add_ecs_test(TestModelAsset tests/TestModelAsset.cpp)

# rh4-model-owner：场景句柄表代际身份层的所有权契约（无需 GPU）。
add_ecs_test(TestModelAssetOwnership tests/TestModelAssetOwnership.cpp)

# 阶段四判据：流送系统在无设备时的守卫与外部设定（不碰设备）
add_ecs_test(TestModelStreamingSystem tests/TestModelStreamingSystem.cpp)

# 落地A判据：ModelRefComponent 自动装配的请求段守卫与终态（策略拦截/防悬垂/不重试；不碰设备）
add_ecs_test(TestModelAutoInstantiate tests/TestModelAutoInstantiate.cpp)

# rh4-model-streaming：流送跨帧只持身份、按借用解析（行为 + 源码契约）
add_ecs_test(TestModelStreamingRefs tests/TestModelStreamingRefs.cpp)

# 阶段五判据：三段渐进激活（骨架 → 几何 → 材质）的顺序守约与骨架包围盒
add_ecs_test(TestStaticMeshModelProgressive tests/TestStaticMeshModelProgressive.cpp)

# 阶段五 Step 5.2 判据：必需纹理的「在途 / 永久失败 / 就绪」三值结论（占位保底的门禁规则）
add_ecs_test(TestMaterialTextureFallback tests/TestMaterialTextureFallback.cpp)

# 阶段四判据：包裹取流统一进 LoadedFileManager（索引优先解析、挂载根查询、字节源取流、失败与合并语义）
add_ecs_test(TestAssetURIByteSource tests/TestAssetURIByteSource.cpp)

# 落地T2判据：GPU 模型引用/批次组件语义 + 动静 TRS 接入约定（不碰设备）
add_ecs_test(TestGPUModelComponents tests/TestGPUModelComponents.cpp)

# 落地T5.1判据：模板/部件行布局、常量口径、GLSL 镜像逐字段对拍（不碰设备）
add_ecs_test(TestGPUModelTemplate tests/TestGPUModelTemplate.cpp)

# 双层 Hi-Z 诊断契约：阶段/捕获点枚举、稳定候选身份、模式与状态的纯数据口径。
add_ecs_test(TestCullDiagnosticContract tests/TestCullDiagnosticContract.cpp)

# 双层 Hi-Z 冻结运行器：单次快照、状态机、Early/Late 集合闭合与记录上限。
add_ecs_test(TestCullDiagnosticController tests/TestCullDiagnosticController.cpp)

# 双层 Hi-Z 稳定整数候选身份映射与去重。
add_ecs_test(TestCullDiagnosticIdentityMap tests/TestCullDiagnosticIdentityMap.cpp)

# HZB mip CPU 对拍器：odd 尺寸、offset、普通/反转 Z 极值与非有限深度。
add_ecs_test(TestHZBDiagnosticOracle tests/TestHZBDiagnosticOracle.cpp)

# D4 双时机 HZB 真实深度对拍：读回 GPU 整条 Mip 链，复用 oracle 逐位对拍 + 合成负例自检。
add_ecs_test(HZBOracleCompare tests/HZBOracleCompare.cpp)

# Early/Late 与剩余集合闭合、累积阶段单调性。
add_ecs_test(TestCullDiagnosticPartition tests/TestCullDiagnosticPartition.cpp)

# Meshlet lane、父级拒绝与 Task payload 容量。
add_ecs_test(TestCullDiagnosticMeshletLane tests/TestCullDiagnosticMeshletLane.cpp)

# C1：Cluster DAG 全量描述符上传行（纯变换：池基址重映射 + bounds_index 自证 + 区间自证）。
add_ecs_test(TestClusterUploadRows tests/TestClusterUploadRows.cpp)

# C2：WorkItem / Selected / Visible 冻结 ABI（布局 + 映射不变量 + 追加/溢出语义）。
add_ecs_test(TestClusterSelectionAbi tests/TestClusterSelectionAbi.cpp)

# AMD DGF：硬件能力快照（扩展 + 特性双条件，与真实设备解耦的纯数据单测）。
add_ecs_test(TestDgfCapability tests/TestDgfCapability.cpp)

# C3a：参考 cut（CPU）——单条判据、按 ID 升序、容量全有或全无、阈值单调性。
add_ecs_test(TestClusterReferenceCut tests/TestClusterReferenceCut.cpp)

# 基准可见身份与拒绝集合对拍、故障注入证据门。
add_ecs_test(TestCullDiagnosticComparator tests/TestCullDiagnosticComparator.cpp)

# D7 零误剔除门禁：两阶段联合判定的三态（UNKNOWN 绝不等于 PASS）。
add_ecs_test(TestCullAcceptanceRunner tests/TestCullAcceptanceRunner.cpp)

# D9a history seeds require a complete, adjacent-frame candidate snapshot and exact residual partition.
add_ecs_test(TestHistoryVisibilityBuffer tests/TestHistoryVisibilityBuffer.cpp)
add_ecs_test(TestPartHistoryVisibilityBuffer tests/TestPartHistoryVisibilityBuffer.cpp)

# HZB 两阶段历史发布闸门：仅已完成且集合闭合的相邻帧可作下一帧历史。
add_ecs_test(TestHZBDiagnosticHistoryGate tests/TestHZBDiagnosticHistoryGate.cpp)

# 落地T5.2判据：逐部件展开的 CPU 参考实现 vs 着色器口径（矩阵顺序/LOD 选级/阴影代理，不碰设备）
add_ecs_test(TestGPUModelExpansionParity tests/TestGPUModelExpansionParity.cpp)

# 落地T5.3判据：模板实例化的聚合账与 ICB 命令语义（50 实例共享桶组，不碰设备）
add_ecs_test(TestGPUModelExpansionAggregation tests/TestGPUModelExpansionAggregation.cpp)

# 阶段八判据：10,000 实例复合模型压力测试基准（内存对比/CPU更新加速/ICB命令聚合/GPU展开段吞吐仿真）
add_ecs_test(TestGPUModelStress tests/TestGPUModelStress.cpp)

# Stage 1 多材质模型模板（Step 1.4）：材质表生命周期、载体项与源码契约
add_ecs_test(TestMultiMaterialModelTemplate tests/TestMultiMaterialModelTemplate.cpp)

# JoltPhysics 物理引擎对接与 ModelCollisionProxyComponent 集成测试
add_ecs_test(TestJoltPhysicsIntegration tests/TestJoltPhysicsIntegration.cpp
    LIBS Jolt::Jolt)

# 范例 1~4 场景层（PhysicsScenarios）的无头数值验证：堆叠/斜坡滑滚/运动学平台/射线与传感器
add_ecs_test(TestPhysicsScenarios tests/TestPhysicsScenarios.cpp
    EXTRA_SOURCES tests/PhysicsScenarios.cpp
    LIBS Jolt::Jolt)

if(BUILD_TESTING)
    add_test(
        NAME TestCullDiagnosticContract
        COMMAND TestCullDiagnosticContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCullDiagnosticContract
        PROPERTIES LABELS "ecs;cull;diagnostic" TIMEOUT 60)
    add_test(
        NAME TestCullDiagnosticController
        COMMAND TestCullDiagnosticController
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCullDiagnosticController
        PROPERTIES LABELS "ecs;cull;diagnostic" TIMEOUT 60)
    add_test(
        NAME TestCullDiagnosticIdentityMap
        COMMAND TestCullDiagnosticIdentityMap
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCullDiagnosticIdentityMap
        PROPERTIES LABELS "ecs;cull;diagnostic" TIMEOUT 60)
    add_test(
        NAME TestHZBDiagnosticOracle
        COMMAND TestHZBDiagnosticOracle
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestHZBDiagnosticOracle
        PROPERTIES LABELS "ecs;cull;diagnostic" TIMEOUT 60)
    add_test(
        NAME TestCullDiagnosticPartition
        COMMAND TestCullDiagnosticPartition
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCullDiagnosticPartition
        PROPERTIES LABELS "ecs;cull;diagnostic" TIMEOUT 60)
    add_test(
        NAME TestCullDiagnosticMeshletLane
        COMMAND TestCullDiagnosticMeshletLane
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCullDiagnosticMeshletLane
        PROPERTIES LABELS "ecs;cull;diagnostic" TIMEOUT 60)
    add_test(
        NAME TestClusterUploadRows
        COMMAND TestClusterUploadRows
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestClusterUploadRows
        PROPERTIES LABELS "ecs;meshlet;cluster" TIMEOUT 60)
    add_test(
        NAME TestClusterSelectionAbi
        COMMAND TestClusterSelectionAbi
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestClusterSelectionAbi
        PROPERTIES LABELS "ecs;meshlet;cluster" TIMEOUT 60)
    add_test(
        NAME TestDgfCapability
        COMMAND TestDgfCapability
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestDgfCapability
        PROPERTIES LABELS "ecs;meshlet;dgf" TIMEOUT 60)
    add_test(
        NAME TestClusterReferenceCut
        COMMAND TestClusterReferenceCut
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestClusterReferenceCut
        PROPERTIES LABELS "ecs;meshlet;cluster" TIMEOUT 60)
    add_test(
        NAME TestCullDiagnosticComparator
        COMMAND TestCullDiagnosticComparator
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCullDiagnosticComparator
        PROPERTIES LABELS "ecs;cull;diagnostic" TIMEOUT 60)
    add_test(
        NAME TestCullAcceptanceRunner
        COMMAND TestCullAcceptanceRunner
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCullAcceptanceRunner
        PROPERTIES LABELS "ecs;cull;diagnostic" TIMEOUT 60)
    add_test(
        NAME TestHistoryVisibilityBuffer
        COMMAND TestHistoryVisibilityBuffer
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestHistoryVisibilityBuffer
        PROPERTIES LABELS "ecs;cull;diagnostic" TIMEOUT 60)
    add_test(
        NAME TestPartHistoryVisibilityBuffer
        COMMAND TestPartHistoryVisibilityBuffer
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestPartHistoryVisibilityBuffer
        PROPERTIES LABELS "ecs;cull;history" TIMEOUT 60)
    add_test(
        NAME TestHZBDiagnosticHistoryGate
        COMMAND TestHZBDiagnosticHistoryGate
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestHZBDiagnosticHistoryGate
        PROPERTIES LABELS "ecs;cull;diagnostic" TIMEOUT 60)

    if(ULRE_ENABLE_DEBUG_BRIDGE)
        add_test(NAME TestFrameDebugger COMMAND TestFrameDebugger
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(TestFrameDebugger PROPERTIES LABELS "debug;capture")
        add_test(NAME TestCaptureGroup COMMAND TestCaptureGroup
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(TestCaptureGroup PROPERTIES LABELS "debug;capture" TIMEOUT 60)
        add_test(NAME TestBufferSnapshotQueue COMMAND TestBufferSnapshotQueue
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(TestBufferSnapshotQueue PROPERTIES LABELS "debug;capture;snapshot" TIMEOUT 60)
        add_test(NAME TestBufferSnapshotGPU COMMAND TestBufferSnapshotGPU
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(TestBufferSnapshotGPU PROPERTIES LABELS "debug;capture;snapshot;gpu" TIMEOUT 120 SKIP_RETURN_CODE 77)
        add_test(NAME TestDebugBridgeLifecycle COMMAND TestDebugBridgeLifecycle
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(TestDebugBridgeLifecycle PROPERTIES LABELS "debug;bridge" TIMEOUT 20)
    endif()

    if(ULRE_ENABLE_DEBUG_VIEW)
        add_test(NAME TestDebugViewLifecycle COMMAND TestDebugViewLifecycle
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(TestDebugViewLifecycle PROPERTIES LABELS "debug;view")
    endif()

    add_test(
        NAME TestTransformFlatStorage
        COMMAND TestTransformFlatStorage
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    # TIMEOUT：B2 的父环回归一旦复发就是**挂死**（死循环），加超时把挂死变成测试失败
    set_tests_properties(
        TestTransformFlatStorage
        PROPERTIES LABELS "ecs;transform" TIMEOUT 120)

    add_test(
        NAME TestImpostorViews
        COMMAND TestImpostorViews
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorViews
        PROPERTIES LABELS "ecs;impostor;render" TIMEOUT 60)

    add_test(
        NAME TestCSMIncrementalPass
        COMMAND TestCSMIncrementalPass
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCSMIncrementalPass
        PROPERTIES LABELS "csm;pass")

    if(ULRE_ENABLE_DEBUG_BRIDGE)
        add_test(
            NAME TestFramePassScheduler
            COMMAND TestFramePassScheduler
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(
            TestFramePassScheduler
            PROPERTIES LABELS "ecs;render;synchronization" TIMEOUT 30)
    endif()

    if(ULRE_ENABLE_DEBUG_BRIDGE AND ULRE_ENABLE_PROFILING)
        add_test(
            NAME TestSyncTrace
            COMMAND TestSyncTrace
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(
            TestSyncTrace
            PROPERTIES LABELS "ecs;render;synchronization;diagnostic" TIMEOUT 60)
    endif()

    add_test(
        NAME TestSyncPlan
        COMMAND TestSyncPlan
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSyncPlan
        PROPERTIES LABELS "render;synchronization;plan" TIMEOUT 60)

    add_test(
        NAME TestSubmissionTracker
        COMMAND TestSubmissionTracker
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSubmissionTracker
        PROPERTIES LABELS "ecs;render;synchronization;tracker" TIMEOUT 120)

    add_test(
        NAME TestFrameSubmission
        COMMAND TestFrameSubmission
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestFrameSubmission
        PROPERTIES LABELS "ecs;render;synchronization;submission" TIMEOUT 120)

    if(ULRE_ENABLE_DEBUG_BRIDGE)
        add_test(
            NAME TestSyncShadowContrast
            COMMAND TestSyncShadowContrast
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(
            TestSyncShadowContrast
            PROPERTIES LABELS "render;synchronization;plan;diagnostic" TIMEOUT 60)
    endif()

    add_test(
        NAME TestSyncAutomatic
        COMMAND TestSyncAutomatic
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSyncAutomatic
        PROPERTIES LABELS "render;synchronization;plan" TIMEOUT 60)

    # c17-sync：同步登记表的身份/代际/关闭顺序（纯 CPU）
    add_test(
        NAME TestSyncResourceCloseOrder
        COMMAND TestSyncResourceCloseOrder
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSyncResourceCloseOrder
        PROPERTIES LABELS "render;synchronization;lifecycle" TIMEOUT 60)

    add_test(
        NAME TestSyncHZBDependency
        COMMAND TestSyncHZBDependency
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSyncHZBDependency
        PROPERTIES LABELS "render;synchronization;plan" TIMEOUT 60)

    add_test(
        NAME TestFixedPathConfig
        COMMAND TestFixedPathConfig
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestFixedPathConfig
        PROPERTIES LABELS "render;synchronization;fixed-path" TIMEOUT 60)

    if(ULRE_ENABLE_DEBUG_BRIDGE)
        add_test(
            NAME TestSyncFallback
            COMMAND TestSyncFallback
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(
            TestSyncFallback
            PROPERTIES LABELS "render;synchronization;fallback" TIMEOUT 60)
    endif()

    add_test(
        NAME TestCullOutputStreamContract
        COMMAND TestCullOutputStreamContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCullOutputStreamContract
        PROPERTIES LABELS "ecs;cull;contract" TIMEOUT 30)

    add_test(
        NAME TestGraphicsContextShutdownCallbacks
        COMMAND TestGraphicsContextShutdownCallbacks)
    set_tests_properties(
        TestGraphicsContextShutdownCallbacks
        PROPERTIES LABELS "ecs;graphics")

    add_test(
        NAME TestEcsCloseStateMachine
        COMMAND TestEcsCloseStateMachine
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestEcsCloseStateMachine
        PROPERTIES LABELS "ecs;lifecycle;contract" TIMEOUT 30)

    # R2-E：宿主关闭合同（会开窗口与真实设备，超时放宽）
    add_test(
        NAME TestAppFrameworkClose
        COMMAND TestAppFrameworkClose
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestAppFrameworkClose
        PROPERTIES LABELS "ecs;lifecycle;contract" TIMEOUT 180)

    add_test(
        NAME TestBoundingVolumeCull
        COMMAND TestBoundingVolumeCull)
    set_tests_properties(
        TestBoundingVolumeCull
        PROPERTIES LABELS "ecs;cull")

    add_test(
        NAME TestMaterialVariantTable
        COMMAND TestMaterialVariantTable)
    set_tests_properties(
        TestMaterialVariantTable
        PROPERTIES LABELS "ecs;material_variant")

    add_test(
        NAME TestMaterialDataBlockCodec
        COMMAND TestMaterialDataBlockCodec
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMaterialDataBlockCodec
        PROPERTIES LABELS "ecs;material_data" TIMEOUT 120)

    add_test(NAME TestMaterialDataReferenceSet COMMAND TestMaterialDataReferenceSet)
    set_tests_properties(TestMaterialDataReferenceSet PROPERTIES LABELS "ecs;material_data;asset" TIMEOUT 120)
    add_test(NAME TestMaterialTextureConfiguration COMMAND TestMaterialTextureConfiguration)
    set_tests_properties(TestMaterialTextureConfiguration PROPERTIES LABELS "ecs;material;asset" TIMEOUT 120)

    add_test(
        NAME TestGlobalSSBORowRange
        COMMAND TestGlobalSSBORowRange
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGlobalSSBORowRange
        PROPERTIES LABELS "ecs;material_data" TIMEOUT 120)

    add_test(
        NAME TestRetirementCredentialClock
        COMMAND TestRetirementCredentialClock
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestRetirementCredentialClock
        PROPERTIES LABELS "ecs;lifecycle;contract;fast" TIMEOUT 120)

    add_test(
        NAME TestSubmissionEvidenceChain
        COMMAND TestSubmissionEvidenceChain
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSubmissionEvidenceChain
        PROPERTIES LABELS "ecs;render;synchronization;contract" TIMEOUT 120)

    add_test(
        NAME TestProductionTokenContract
        COMMAND TestProductionTokenContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestProductionTokenContract
        PROPERTIES LABELS "ecs;resource_handle;contract;fast" TIMEOUT 120)

    add_test(
        NAME TestProductionRetireWiring
        COMMAND TestProductionRetireWiring
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestProductionRetireWiring
        PROPERTIES LABELS "ecs;resource_handle;contract;fast" TIMEOUT 120)

    add_test(
        NAME TestGeometryGateCredential
        COMMAND TestGeometryGateCredential
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGeometryGateCredential
        PROPERTIES LABELS "ecs;resource_handle;contract" TIMEOUT 120)

    add_test(
        NAME TestUnpinGateContract
        COMMAND TestUnpinGateContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestUnpinGateContract
        PROPERTIES LABELS "ecs;resource_handle;contract" TIMEOUT 120)

    # 真机用例：同一时间只允许一个进程持有窗口/设备，避免与其它 GPU 用例交错。
    add_test(
        NAME TestSubmissionEvidenceGPU
        COMMAND TestSubmissionEvidenceGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSubmissionEvidenceGPU
        PROPERTIES LABELS "ecs;render;synchronization;gpu" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # P3-2：延迟退役真机用例（与其它 GPU 用例串行，避免设备/窗口交错）
    add_test(
        NAME TestDeferredRetirementGPU
        COMMAND TestDeferredRetirementGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestDeferredRetirementGPU
        PROPERTIES LABELS "ecs;render;synchronization;gpu;retirement" TIMEOUT 300 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # P3-3：热卸载真机压力用例（同样串行）
    add_test(
        NAME TestHotUnloadStressGPU
        COMMAND TestHotUnloadStressGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestHotUnloadStressGPU
        PROPERTIES LABELS "ecs;render;synchronization;gpu;retirement" TIMEOUT 600 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # Phase M2：DeviceMemoryPool 真机用例（同样串行）
    add_test(
        NAME TestDeviceMemoryPoolGPU
        COMMAND TestDeviceMemoryPoolGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestDeviceMemoryPoolGPU
        PROPERTIES LABELS "ecs;render;gpu;buffer;memory" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rhp-buffer-transfer-cap：IBO transfer 能力真机用例（同样串行）
    add_test(
        NAME TestBufferTransferCapGPU
        COMMAND TestBufferTransferCapGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBufferTransferCapGPU
        PROPERTIES LABELS "ecs;render;gpu;buffer;transfer" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rhp-buffer-uses：生产上传队列证据交接真机用例（同样串行）
    add_test(
        NAME TestBufferUploadUsesGPU
        COMMAND TestBufferUploadUsesGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBufferUploadUsesGPU
        PROPERTIES LABELS "ecs;render;gpu;buffer;upload" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rhp-buffer-retire：IBO 退休路径真机用例（同样串行）
    add_test(
        NAME TestBufferRetireGPU
        COMMAND TestBufferRetireGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBufferRetireGPU
        PROPERTIES LABELS "ecs;render;gpu;buffer;retire" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh11-gpu-geometry：几何资产凭据退休真机用例（同样串行）
    add_test(
        NAME TestGeometryRetireGPU
        COMMAND TestGeometryRetireGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGeometryRetireGPU
        PROPERTIES LABELS "ecs;render;gpu;geometry;retire" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh11-geometry-buffer-pool：共享顶点池子范围退休真机用例（同样串行）
    add_test(
        NAME TestGeometryBufferPoolLifecycleGPU
        COMMAND TestGeometryBufferPoolLifecycleGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGeometryBufferPoolLifecycleGPU
        PROPERTIES LABELS "ecs;render;gpu;geometry;retire" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh11-geometry-pool-close：共享顶点池设备丢失关闭真机用例（同样串行）
    add_test(
        NAME TestGeometryPoolCloseGPU
        COMMAND TestGeometryPoolCloseGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGeometryPoolCloseGPU
        PROPERTIES LABELS "ecs;render;gpu;geometry;close" TIMEOUT 240 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh11-line-usegate：线条用途闸门真机用例（同样串行）
    add_test(
        NAME TestLineUseGateGPU
        COMMAND TestLineUseGateGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestLineUseGateGPU
        PROPERTIES LABELS "ecs;render;gpu;line;uses" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # c17-native-sync-objects：原生同步对象身份/退役前置（同样串行）
    add_test(
        NAME TestNativeSyncObjectRetireGPU
        COMMAND TestNativeSyncObjectRetireGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestNativeSyncObjectRetireGPU
        PROPERTIES LABELS "ecs;gpu;sync;lifecycle" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # l3-line-growth-gpu：线条扩容与在飞关闭（同样串行）
    add_test(
        NAME TestLineGrowthGPU
        COMMAND TestLineGrowthGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestLineGrowthGPU
        PROPERTIES LABELS "ecs;render;gpu;line;lifecycle" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # l3-line-contract：SimpleLine 派发上限/就绪门禁/64 线程组与示例自检契约（纯 CPU）
    add_test(
        NAME TestSimpleLineContract
        COMMAND TestSimpleLineContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSimpleLineContract
        PROPERTIES LABELS "ecs;render;line;fast" TIMEOUT 60)

    # dls-generators：Editor/Debug 线框形状生成器纯 CPU 单测
    add_test(
        NAME TestLineShapeGenerator
        COMMAND TestLineShapeGenerator
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestLineShapeGenerator
        PROPERTIES LABELS "ecs;render;line;fast" TIMEOUT 60)

    # dls-contract：DebugLineShape 管理器/系统契约测试
    add_test(
        NAME TestDebugLineShapeContract
        COMMAND TestDebugLineShapeContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestDebugLineShapeContract
        PROPERTIES LABELS "ecs;render;line;fast" TIMEOUT 60)

    # sc-curve：CPU 曲线求值/路径/文档/交换与 SceneCurve 渲染契约（纯 CPU）
    foreach(_curve_test TestCurveEvaluator TestCurvePath TestCurveDocument TestCurveExchange TestSceneCurveContract)
        add_test(
            NAME ${_curve_test}
            COMMAND ${_curve_test}
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(${_curve_test} PROPERTIES LABELS "ecs;curve;fast" TIMEOUT 60)
    endforeach()

    # color：核心颜色类型、颜色空间转换、量化与抖动（纯 CPU）
    foreach(_color_test TestColorCore TestColorProcessing)
        add_test(
            NAME ${_color_test}
            COMMAND ${_color_test}
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(${_color_test} PROPERTIES LABELS "ecs;color;fast" TIMEOUT 60)
    endforeach()

    add_test(
        NAME TestDynamicMeshContract
        COMMAND TestDynamicMeshContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestDynamicMeshContract
        PROPERTIES LABELS "ecs;render;dynamic_mesh;contract;fast" TIMEOUT 120)

    add_test(
        NAME TestDynamicMeshGPU
        COMMAND TestDynamicMeshGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestDynamicMeshGPU
        PROPERTIES LABELS "ecs;render;dynamic_mesh;gpu;lifecycle" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestSplineMeshContract
        COMMAND TestSplineMeshContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSplineMeshContract
        PROPERTIES LABELS "ecs;render;spline_mesh;contract;fast" TIMEOUT 120)

    add_test(
        NAME TestSplineMeshGPU
        COMMAND TestSplineMeshGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSplineMeshGPU
        PROPERTIES LABELS "ecs;render;spline_mesh;gpu;lifecycle" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestParticleRenderGPU
        COMMAND TestParticleRenderGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestParticleRenderGPU
        PROPERTIES LABELS "ecs;render;particle;gpu;lifecycle" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestOffscreenColorOnlyGPU
        COMMAND TestOffscreenColorOnlyGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestOffscreenColorOnlyGPU
        PROPERTIES LABELS "ecs;render;gpu;offscreen" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorMrtGPU
        COMMAND TestImpostorMrtGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorMrtGPU
        PROPERTIES LABELS "ecs;render;impostor;gpu;offscreen" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorFixedColorGPU
        COMMAND TestImpostorFixedColorGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorFixedColorGPU
        PROPERTIES LABELS "ecs;render;impostor;gpu;capture" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorPbrCaptureGPU
        COMMAND TestImpostorPbrCaptureGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorPbrCaptureGPU
        PROPERTIES LABELS "ecs;render;impostor;gpu;capture" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorJobGPU
        COMMAND TestImpostorJobGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorJobGPU
        PROPERTIES LABELS "ecs;render;impostor;gpu;job" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorBillboardGPU
        COMMAND TestImpostorBillboardGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorBillboardGPU
        PROPERTIES LABELS "ecs;render;impostor;gpu;billboard" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorPbrForwardGPU
        COMMAND TestImpostorPbrForwardGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorPbrForwardGPU
        PROPERTIES LABELS "ecs;render;impostor;gpu;pbr" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorGpuBatchGPU
        COMMAND TestImpostorGpuBatchGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorGpuBatchGPU
        PROPERTIES LABELS "ecs;render;impostor;gpu;batch" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorLifecycleGPU
        COMMAND TestImpostorLifecycleGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorLifecycleGPU
        PROPERTIES LABELS "ecs;render;impostor;gpu;lifecycle" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorGpuConvertGPU
        COMMAND TestImpostorGpuConvertGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorGpuConvertGPU
        PROPERTIES LABELS "ecs;render;impostor;gpu;convert" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorExport
        COMMAND TestImpostorExport
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorExport
        PROPERTIES LABELS "ecs;impostor;export;cpu" TIMEOUT 120 RUN_SERIAL TRUE)

    add_test(
        NAME TestImpostorAsset
        COMMAND TestImpostorAsset
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorAsset
        PROPERTIES LABELS "ecs;impostor;asset;cpu" TIMEOUT 180 RUN_SERIAL TRUE)

    add_test(
        NAME TestImpostorAssetLoadGPU
        COMMAND TestImpostorAssetLoadGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorAssetLoadGPU
        PROPERTIES LABELS "ecs;impostor;asset;gpu" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorLod
        COMMAND TestImpostorLod
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorLod
        PROPERTIES LABELS "ecs;impostor;lod;cpu" TIMEOUT 60)

    add_test(
        NAME TestImpostorLodGPU
        COMMAND TestImpostorLodGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorLodGPU
        PROPERTIES LABELS "ecs;impostor;lod;gpu" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorShadowGPU
        COMMAND TestImpostorShadowGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorShadowGPU
        PROPERTIES LABELS "ecs;impostor;shadow;gpu" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestImpostorEndToEndGPU
        COMMAND TestImpostorEndToEndGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImpostorEndToEndGPU
        PROPERTIES LABELS "ecs;impostor;e2e;gpu" TIMEOUT 300 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestMultiWindowOffscreenGPU
        COMMAND TestMultiWindowOffscreenGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMultiWindowOffscreenGPU
        PROPERTIES LABELS "ecs;render;gpu;offscreen;multiwindow" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestMultiviewIsolationGPU
        COMMAND TestMultiviewIsolationGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMultiviewIsolationGPU
        PROPERTIES LABELS "ecs;render;gpu;offscreen;multiview" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestInstanceTransformGPU
        COMMAND TestInstanceTransformGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestInstanceTransformGPU
        PROPERTIES LABELS "ecs;render;gpu;instance;transform" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestInstanceAlphaBlendGPU
        COMMAND TestInstanceAlphaBlendGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestInstanceAlphaBlendGPU
        PROPERTIES LABELS "ecs;render;gpu;instance;alpha-blend" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(NAME TestMultiframeOffscreenGPU COMMAND TestMultiframeOffscreenGPU WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(TestMultiframeOffscreenGPU
        PROPERTIES LABELS "ecs;render;gpu;offscreen;multiframe" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestCardShadowGPU
        COMMAND TestCardShadowGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowGPU
        PROPERTIES LABELS "ecs;render;gpu;instance;shadow;card" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestCardShadowLayersGPU
        COMMAND TestCardShadowLayersGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowLayersGPU
        PROPERTIES LABELS "ecs;render;gpu;shadow;card;prototype" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestCardShadowRasterGPU
        COMMAND TestCardShadowRasterGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowRasterGPU
        PROPERTIES LABELS "ecs;render;gpu;shadow;card;prototype" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestCardShadowGpuPcf
        COMMAND TestCardShadowGpuPcf
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowGpuPcf
        PROPERTIES LABELS "ecs;render;gpu;shadow;card;pcf" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestCardShadowProductionPcf
        COMMAND TestCardShadowProductionPcf
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowProductionPcf
        PROPERTIES LABELS "ecs;render;gpu;shadow;card;pcf;production" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestInstanceShadowGPU
        COMMAND TestInstanceShadowGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestInstanceShadowGPU
        PROPERTIES LABELS "ecs;render;gpu;instance;shadow" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestBillboardReferenceShadowGPU
        COMMAND TestBillboardReferenceShadowGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBillboardReferenceShadowGPU
        PROPERTIES LABELS "ecs;render;gpu;instance;shadow" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestInstanceVisibilityGPU
        COMMAND TestInstanceVisibilityGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestInstanceVisibilityGPU
        PROPERTIES LABELS "ecs;render;gpu;instance;visibility" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestInstanceShadowReceiveGPU
        COMMAND TestInstanceShadowReceiveGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestInstanceShadowReceiveGPU
        PROPERTIES LABELS "ecs;render;gpu;instance;shadow;receiver" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestCardShadowLayerRasterProductionGPU
        COMMAND TestCardShadowLayerRasterProductionGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowLayerRasterProductionGPU
        PROPERTIES LABELS "ecs;render;gpu;shadow;card;layer;production" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestCardShadowCsmPartitionGPU
        COMMAND TestCardShadowCsmPartitionGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowCsmPartitionGPU
        PROPERTIES LABELS "ecs;render;gpu;shadow;card;csm;partition" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestCardShadowProductionGpuGate
        COMMAND TestCardShadowProductionGpuGate
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowProductionGpuGate
        PROPERTIES LABELS "ecs;render;gpu;shadow;card;production;gate" TIMEOUT 240 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestCardShadowCsmCacheLifeGPU
        COMMAND TestCardShadowCsmCacheLifeGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowCsmCacheLifeGPU
        PROPERTIES LABELS "ecs;render;gpu;shadow;card;csm;cache" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
    add_test(
        NAME TestCardShadowCsmRetirementGPU
        COMMAND TestCardShadowCsmRetirementGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowCsmRetirementGPU
        PROPERTIES LABELS "ecs;render;gpu;shadow;card;csm;retirement" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
    add_test(
        NAME TestCardShadowPublicExclusionGPU
        COMMAND TestCardShadowPublicExclusionGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowPublicExclusionGPU
        PROPERTIES LABELS "ecs;render;gpu;shadow;card;csm;public" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # c06-bare-render-path：裸主帧驱动后关闭收敛（主帧命令单元由所有者收回用途）
    add_test(
        NAME TestBareRenderCloseGPU
        COMMAND TestBareRenderCloseGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBareRenderCloseGPU
        PROPERTIES LABELS "ecs;render;gpu;lifecycle;bare-render" TIMEOUT 180 RUN_SERIAL TRUE
                   SKIP_RETURN_CODE 77)

    # rh11-text-teardown：文本拆除闸门（无 GPU，快速）
    add_test(
        NAME TestTextTeardown
        COMMAND TestTextTeardown
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextTeardown
        PROPERTIES LABELS "ecs;render;text;lifecycle;fast" TIMEOUT 60)

    # c24b-texture-gate-tighten：bindless 消费者清单门禁（纯源码审计，无设备）
    add_test(
        NAME TestTextureUseCoverageAudit
        COMMAND TestTextureUseCoverageAudit
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextureUseCoverageAudit
        PROPERTIES LABELS "ecs;render;texture;contract;fast" TIMEOUT 120)

    # c24c-texture-shares：纹理资产份额（纯 CPU，无设备）
    add_test(
        NAME TestTextureAssetShares
        COMMAND TestTextureAssetShares
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextureAssetShares
        PROPERTIES LABELS "ecs;render;texture;contract;fast" TIMEOUT 120)

    # c41-material-recipe：配方身份级退休与消费者份额（纯 CPU，无设备）
    add_test(
        NAME TestMaterialRecipeLifecycle
        COMMAND TestMaterialRecipeLifecycle
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMaterialRecipeLifecycle
        PROPERTIES LABELS "ecs;material;contract;fast" TIMEOUT 120)

    # c42-material-data：数据块身份级退休与消费者份额（纯 CPU，无设备）
    add_test(
        NAME TestMaterialDataBlockLifecycle
        COMMAND TestMaterialDataBlockLifecycle
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMaterialDataBlockLifecycle
        PROPERTIES LABELS "ecs;material_data;contract;fast" TIMEOUT 120)

    # c52-environment：环境资产身份级退休与消费者份额（纯 CPU，无设备）
    add_test(
        NAME TestEnvironmentLifecycle
        COMMAND TestEnvironmentLifecycle
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestEnvironmentLifecycle
        PROPERTIES LABELS "ecs;environment;contract;fast" TIMEOUT 120)

    # c44-model-template：模型模板消费者份额（host-backed 注册表，无设备）
    add_test(
        NAME TestModelTemplateShares
        COMMAND TestModelTemplateShares
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestModelTemplateShares
        PROPERTIES LABELS "ecs;template;resource_handle;contract;fast" TIMEOUT 120)

    # c43a-primitive-ibo-window：IBO 裸指针借用窗口收口与站点审计（纯 CPU，无设备）
    add_test(
        NAME TestGeometryIBOWindow
        COMMAND TestGeometryIBOWindow
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGeometryIBOWindow
        PROPERTIES LABELS "ecs;geometry;buffer;contract;fast" TIMEOUT 120)

    # p5-test-text-buffers：文本 SSBO 三表在飞扩容与关闭收敛真机用例（串行）
    add_test(
        NAME TestTextBufferCoverageGPU
        COMMAND TestTextBufferCoverageGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextBufferCoverageGPU
        PROPERTIES LABELS "ecs;render;text;gpu;lifecycle" TIMEOUT 120 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    add_test(
        NAME TestBufferRangePoolGPU
        COMMAND TestBufferRangePoolGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBufferRangePoolGPU
        PROPERTIES LABELS "ecs;buffer;gpu;lifecycle" TIMEOUT 120 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # p8-enforce-boundary：生产接线下的可执行线程边界（守卫启用 + 异线程 fail-closed）
    add_test(
        NAME TestProductionBoundaryGuardGPU
        COMMAND TestProductionBoundaryGuardGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestProductionBoundaryGuardGPU
        PROPERTIES LABELS "ecs;resource_handle;buffer;gpu;boundary" TIMEOUT 120 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh11-geometry-holds：几何 BDA 保活份额真机用例（同样串行）
    add_test(
        NAME TestGeometryHoldsGPU
        COMMAND TestGeometryHoldsGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGeometryHoldsGPU
        PROPERTIES LABELS "ecs;render;gpu;geometry;holders" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # c01-real-upload：Direct-to-Staging 完成证据真机用例（同样串行）
    add_test(
        NAME TestGeometryStagingUploadGPU
        COMMAND TestGeometryStagingUploadGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGeometryStagingUploadGPU
        PROPERTIES LABELS "ecs;render;gpu;geometry;upload" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh11-gpu-pipeline：图形管线凭据退休真机用例（同样串行）
    add_test(
        NAME TestPipelineRetireGPU
        COMMAND TestPipelineRetireGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestPipelineRetireGPU
        PROPERTIES LABELS "ecs;render;gpu;pipeline;retire" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh11-gpu-texture：纹理资产凭据退休真机用例（同样串行）
    add_test(
        NAME TestTextureRetireGPU
        COMMAND TestTextureRetireGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextureRetireGPU
        PROPERTIES LABELS "ecs;render;gpu;texture;retire" TIMEOUT 180 RUN_SERIAL TRUE)

    # 纹理流送上传读回：多级/分块/BC7/2D/Cube/Array 的图形与传输队列真机验收
    add_test(
        NAME TestTextureMipUploadGPU
        COMMAND TestTextureMipUploadGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextureMipUploadGPU
        PROPERTIES LABELS "ecs;render;gpu;texture;streaming;upload" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # 纹理流送最终采样：渐进发布与常驻参考逐像素对照（逐步发布后真实渲染读回）
    add_test(
        NAME TestTextureMipStreamRenderGPU
        COMMAND TestTextureMipStreamRenderGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextureMipStreamRenderGPU
        PROPERTIES LABELS "ecs;render;gpu;texture;streaming;render" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # 数组生产路径：共享目标、失败/取消/晚到回调与真实 IO 线程收敛
    add_test(
        NAME TestTextureArrayProductionGPU
        COMMAND TestTextureArrayProductionGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextureArrayProductionGPU
        PROPERTIES LABELS "ecs;render;gpu;texture;array;lifecycle" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    if(WIN32)
        # 隔离发布包验收：临时烘焙最终配方/数组，去除作者 TOML 与层文件名，验证 50 层就绪及失败负例
        add_test(
            NAME TestTextureArrayReleasePackageGate
            COMMAND powershell -NoProfile -ExecutionPolicy Bypass
                    -File "${CMAKE_SOURCE_DIR}/scripts/ci/verify_texture_array_release_package.ps1"
                    -Config "$<CONFIG>"
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(
            TestTextureArrayReleasePackageGate
            PROPERTIES LABELS "ecs;render;gpu;texture;array;release" TIMEOUT 300 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)
    endif()

    # rh11-multiworld-close：多世界关闭期收敛真机用例（同样串行）
    add_test(
        NAME TestMultiWorldCloseGPU
        COMMAND TestMultiWorldCloseGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMultiWorldCloseGPU
        PROPERTIES LABELS "ecs;render;gpu;world;close" TIMEOUT 240 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh11-performance：资源凭据退休链性能回归真机用例（同样串行）
    add_test(
        NAME TestResourceRetirePerfGPU
        COMMAND TestResourceRetirePerfGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestResourceRetirePerfGPU
        PROPERTIES LABELS "ecs;render;gpu;performance;retire" TIMEOUT 600 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # R7 独立 GPU 计时：真实 VkQueryPool timestamp 测量生产缓冲填充提交（同样串行）
    add_test(
        NAME TestResourceAcceptanceGpuR7
        COMMAND TestResourceAcceptanceGpuR7
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestResourceAcceptanceGpuR7
        PROPERTIES LABELS "ecs;render;gpu;r7;performance;timing" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh7-texture-row-retire：纹理配置行凭据退休真机用例（同样串行）
    add_test(
        NAME TestTextureRowEvidenceRetire
        COMMAND TestTextureRowEvidenceRetire
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextureRowEvidenceRetire
        PROPERTIES LABELS "ecs;render;gpu;texture;retire" TIMEOUT 180 RUN_SERIAL TRUE)

    # rh6-upload：纹理上传端到端真机用例（同样串行）
    add_test(
        NAME TestTextureUploadRetireGPU
        COMMAND TestTextureUploadRetireGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextureUploadRetireGPU
        PROPERTIES LABELS "ecs;render;gpu;texture;upload" TIMEOUT 300 RUN_SERIAL TRUE)

    # rh6-readback：帧外读回托管化真机用例（同样串行）
    add_test(
        NAME TestReadbackTrackedGPU
        COMMAND TestReadbackTrackedGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestReadbackTrackedGPU
        PROPERTIES LABELS "ecs;render;gpu;texture;readback" TIMEOUT 300 RUN_SERIAL TRUE)

    # rh5-range-allocations：连续行区间真机分配语义
    add_test(
        NAME TestRowRangeAllocationGPU
        COMMAND TestRowRangeAllocationGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestRowRangeAllocationGPU
        PROPERTIES LABELS "ecs;render;gpu;rows;range" TIMEOUT 180 RUN_SERIAL TRUE)

    # r5-wire-contract：GPU 线契约真机用例（源码钉需要仓库根作工作目录；会建真实设备
    # 与全量全局 SSBO 行池，故串行执行）
    add_test(
        NAME TestWireContractGPU
        COMMAND TestWireContractGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestWireContractGPU
        PROPERTIES LABELS "ecs;render;gpu;handle" TIMEOUT 180 RUN_SERIAL TRUE)

    # rh6-main-draw：ICB 读用途登记真机用例（建真实设备并提交，故串行执行）
    add_test(
        NAME TestMainDrawUsesGPU
        COMMAND TestMainDrawUsesGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMainDrawUsesGPU
        PROPERTIES LABELS "ecs;render;gpu;buffer;indirect" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh6-compute：compute 用途登记真机用例（建真实设备并提交，故串行执行）
    add_test(
        NAME TestComputeUsesGPU
        COMMAND TestComputeUsesGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestComputeUsesGPU
        PROPERTIES LABELS "ecs;render;gpu;buffer;compute" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh6-model-indirect：模型数据缓冲读用途登记真机用例（建真实设备并提交，故串行执行）
    add_test(
        NAME TestModelIndirectUsesGPU
        COMMAND TestModelIndirectUsesGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestModelIndirectUsesGPU
        PROPERTIES LABELS "ecs;render;gpu;buffer;indirect" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh6-shadow：阴影附件写用途登记真机用例（建真实设备与离屏目标并提交，故串行执行）
    add_test(
        NAME TestShadowUsesGPU
        COMMAND TestShadowUsesGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestShadowUsesGPU
        PROPERTIES LABELS "ecs;render;gpu;shadow;target" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # rh6-offscreen：离屏完成回报与用途收敛真机用例（真实设备与离屏提交，故串行执行）
    add_test(
        NAME TestOffscreenUsesGPU
        COMMAND TestOffscreenUsesGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestOffscreenUsesGPU
        PROPERTIES LABELS "ecs;render;gpu;target;offscreen" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # 资源遥测账本（P4-1）
    add_test(
        NAME TestResourceTelemetryLedger
        COMMAND TestResourceTelemetryLedger)
    set_tests_properties(
        TestResourceTelemetryLedger
        PROPERTIES LABELS "ecs;resource_handle;telemetry" TIMEOUT 60)

    add_test(NAME TestProfileContract COMMAND TestProfileContract)
    set_tests_properties(TestProfileContract PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileRecorder COMMAND TestProfileRecorder)
    set_tests_properties(TestProfileRecorder PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileMerge COMMAND TestProfileMerge)
    set_tests_properties(TestProfileMerge PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestQueryCapabilities COMMAND TestQueryCapabilities)
    set_tests_properties(TestQueryCapabilities PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestQueryBudget COMMAND TestQueryBudget)
    set_tests_properties(TestQueryBudget PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileFrame COMMAND TestProfileFrame)
    set_tests_properties(TestProfileFrame PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileStore COMMAND TestProfileStore)
    set_tests_properties(TestProfileStore PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileReader COMMAND TestProfileReader)
    set_tests_properties(TestProfileReader PROPERTIES LABELS "profiling;fast" TIMEOUT 60)
    add_test(NAME TestProfileSafeTerminal COMMAND TestProfileSafeTerminal)
    set_tests_properties(TestProfileSafeTerminal PROPERTIES LABELS "profiling;fast" TIMEOUT 60)
    add_test(NAME TestProfileCostLocal COMMAND TestProfileCostLocal)
    set_tests_properties(TestProfileCostLocal PROPERTIES LABELS "profiling;benchmark" TIMEOUT 120)
    add_test(NAME TestProfileF7Protocol COMMAND TestProfileF7Protocol)
    set_tests_properties(TestProfileF7Protocol PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileStream COMMAND TestProfileStream)
    set_tests_properties(TestProfileStream PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfilePipeline COMMAND TestProfilePipeline)
    set_tests_properties(TestProfilePipeline PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileResourceLedger COMMAND TestProfileResourceLedger)
    set_tests_properties(TestProfileResourceLedger PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileMemory COMMAND TestProfileMemory)
    set_tests_properties(TestProfileMemory PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileResourceObservability COMMAND TestProfileResourceObservability)
    set_tests_properties(TestProfileResourceObservability PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileBenchmarkDriver COMMAND TestProfileBenchmarkDriver)
    set_tests_properties(TestProfileBenchmarkDriver PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileBenchmarkRaw COMMAND TestProfileBenchmarkRaw)
    set_tests_properties(TestProfileBenchmarkRaw PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileBenchmarkStats COMMAND TestProfileBenchmarkStats)
    set_tests_properties(TestProfileBenchmarkStats PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileBenchmarkCompare COMMAND TestProfileBenchmarkCompare)
    set_tests_properties(TestProfileBenchmarkCompare PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestProfileBenchmarkReport COMMAND TestProfileBenchmarkReport)
    set_tests_properties(TestProfileBenchmarkReport PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    add_test(NAME TestRenderProfileDispatch COMMAND TestRenderProfileDispatch)
    set_tests_properties(TestRenderProfileDispatch PROPERTIES LABELS "profiling;fast" TIMEOUT 60)

    if(ULRE_ENABLE_PROFILING)
        add_test(NAME TestProfileResourceUse COMMAND TestProfileResourceUse)
        set_tests_properties(TestProfileResourceUse PROPERTIES LABELS "profiling;fast" TIMEOUT 60)
    endif()

    if(ULRE_ENABLE_PROFILING)
        add_test(NAME TestProfileCompat COMMAND TestProfileCompat)
        set_tests_properties(TestProfileCompat PROPERTIES LABELS "profiling;fast" TIMEOUT 60)
        add_test(NAME TestQueryScope COMMAND TestQueryScope)
        set_tests_properties(TestQueryScope PROPERTIES LABELS "profiling;fast" TIMEOUT 60)
        add_test(NAME TestQueryStateMachine COMMAND TestQueryStateMachine)
        set_tests_properties(TestQueryStateMachine PROPERTIES LABELS "profiling;fast" TIMEOUT 60)
    endif()

    # 资源遥测协议（P4-3）：仅在开启 DebugBridge 时存在
    if(ULRE_ENABLE_DEBUG_BRIDGE)
        add_test(
            NAME TestResourceTelemetryJson
            COMMAND TestResourceTelemetryJson)
        set_tests_properties(
            TestResourceTelemetryJson
            PROPERTIES LABELS "ecs;resource_handle;telemetry;debug_bridge" TIMEOUT 60)

        add_test(
            NAME TestDanglingReferenceAudit
            COMMAND TestDanglingReferenceAudit)
        set_tests_properties(
            TestDanglingReferenceAudit
            PROPERTIES LABELS "ecs;resource_handle;telemetry;debug_bridge" TIMEOUT 60)
    endif()

    # 资源遥测生产注销点（交接评审④）：builtin 预设与源码契约需要仓库根作为工作目录；
    # PL8 会建真实 Vulkan 设备与全量全局 SSBO 行池，故串行执行并放宽超时。
    add_test(
        NAME TestResourceTelemetryProductionLifetime
        COMMAND TestResourceTelemetryProductionLifetime
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestResourceTelemetryProductionLifetime
        PROPERTIES LABELS "ecs;resource_handle;telemetry;lifecycle;gpu"
                   RUN_SERIAL TRUE TIMEOUT 300)

    add_test(
        NAME TestMaterialDataBlockAsset
        COMMAND TestMaterialDataBlockAsset
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMaterialDataBlockAsset
        PROPERTIES LABELS "ecs;material_data;asset" TIMEOUT 120)

    add_test(
        NAME TestRenderableBuilderDataRow
        COMMAND TestRenderableBuilderDataRow
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestRenderableBuilderDataRow
        PROPERTIES LABELS "ecs;material_data;asset" TIMEOUT 120)

    add_test(
        NAME TestMaterialDataRowBinding
        COMMAND TestMaterialDataRowBinding
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMaterialDataRowBinding
        PROPERTIES LABELS "ecs;material_data;example" TIMEOUT 120)

    add_test(
        NAME TestExampleMaterialDataBlocks
        COMMAND TestExampleMaterialDataBlocks
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestExampleMaterialDataBlocks
        PROPERTIES LABELS "ecs;material_data;example" TIMEOUT 120)

    add_test(
        NAME TestPbrGridDataBlock
        COMMAND TestPbrGridDataBlock
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestPbrGridDataBlock
        PROPERTIES LABELS "ecs;material_data;example" TIMEOUT 120)

    add_test(
        NAME TestTextureArraySpec
        COMMAND TestTextureArraySpec
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextureArraySpec
        PROPERTIES LABELS "ecs;texture;example" TIMEOUT 120)

    add_test(
        NAME TestTextureMipStreaming
        COMMAND TestTextureMipStreaming
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextureMipStreaming
        PROPERTIES LABELS "ecs;texture;streaming" TIMEOUT 120)

    add_test(
        NAME TestMaterialRuntimeTable
        COMMAND TestMaterialRuntimeTable)
    set_tests_properties(
        TestMaterialRuntimeTable
        PROPERTIES LABELS "ecs;material_runtime")

    add_test(
        NAME TestMaterialRecipeFile
        COMMAND TestMaterialRecipeFile
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMaterialRecipeFile
        PROPERTIES LABELS "material;recipe")

    add_test(
        NAME TestMaterialRecipeInheritance
        COMMAND TestMaterialRecipeInheritance
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMaterialRecipeInheritance
        PROPERTIES LABELS "material;recipe")

    add_test(
        NAME TestMaterialAsyncCompiler
        COMMAND TestMaterialAsyncCompiler
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMaterialAsyncCompiler
        PROPERTIES LABELS "material;recipe;async" TIMEOUT 120)

    add_test(
        NAME TestMaterialAsyncLoadLane
        COMMAND TestMaterialAsyncLoadLane
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMaterialAsyncLoadLane
        PROPERTIES LABELS "material;recipe;asset;async" TIMEOUT 120)

    add_test(
        NAME TestEnvironmentCodec
        COMMAND TestEnvironmentCodec
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestEnvironmentCodec
        PROPERTIES LABELS "environment;asset")

    add_test(
        NAME TestEnvironmentAssetURI
        COMMAND TestEnvironmentAssetURI
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestEnvironmentAssetURI
        PROPERTIES LABELS "environment;asset")

    add_test(
        NAME TestGeometryAssetFile
        COMMAND TestGeometryAssetFile
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGeometryAssetFile
        PROPERTIES LABELS "geometry;asset")

    add_test(
        NAME TestGeometryAssetOwnership
        COMMAND TestGeometryAssetOwnership
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGeometryAssetOwnership
        PROPERTIES LABELS "ecs;lifecycle;asset")

    add_test(
        NAME TestGeometryRetirement
        COMMAND TestGeometryRetirement
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGeometryRetirement
        PROPERTIES LABELS "ecs;lifecycle;geometry" TIMEOUT 60)

    add_test(
        NAME TestPrimitiveAssetFile
        COMMAND TestPrimitiveAssetFile
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestPrimitiveAssetFile
        PROPERTIES LABELS "geometry;primitive;asset")

    add_test(
        NAME TestAssetFactory
        COMMAND TestAssetFactory
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestAssetFactory
        PROPERTIES LABELS "asset;factory")

    add_test(
        NAME TestGeometryPreset
        COMMAND TestGeometryPreset
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGeometryPreset
        PROPERTIES LABELS "geometry;preset;asset")

    add_test(
        NAME TestLevelFile
        COMMAND TestLevelFile
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestLevelFile
        PROPERTIES LABELS "scene;asset")

    add_test(
        NAME TestLevelRefs
        COMMAND TestLevelRefs
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestLevelRefs
        PROPERTIES LABELS "ecs;resource_handle;scene" TIMEOUT 60)

    add_test(
        NAME TestTemplateBindingIdentity
        COMMAND TestTemplateBindingIdentity
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTemplateBindingIdentity
        PROPERTIES LABELS "ecs;resource_handle;template" TIMEOUT 60)

    add_test(
        NAME TestTemplateBlockedDestructor
        COMMAND ${CMAKE_COMMAND}
            "-DTEST_EXECUTABLE=$<TARGET_FILE:TestTemplateBindingIdentity>"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/ExpectBlockedDestructor.cmake")
    set_tests_properties(
        TestTemplateBlockedDestructor
        PROPERTIES LABELS "ecs;resource_handle;template;lifecycle" TIMEOUT 20)

    add_test(
        NAME TestTemplateLinkFallback
        COMMAND TestTemplateLinkFallback
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTemplateLinkFallback
        PROPERTIES LABELS "ecs;resource_handle;template" TIMEOUT 60)

    add_test(
        NAME TestStaticMeshMultiMaterial
        COMMAND TestStaticMeshMultiMaterial
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestStaticMeshMultiMaterial
        PROPERTIES LABELS "scene;asset;material")

    add_test(
        NAME TestAssetReflection
        COMMAND TestAssetReflection
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestAssetReflection
        PROPERTIES LABELS "asset;reflection;codegen")

    if(flatbuffers_FOUND)
        add_test(
            NAME TestMaterialRecipeCodec
            COMMAND TestMaterialRecipeCodec
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
        set_tests_properties(
            TestMaterialRecipeCodec
            PROPERTIES LABELS "asset;recipe;codegen")
    endif()

    add_test(
        NAME TestBoundingBoxStorage
        COMMAND TestBoundingBoxStorage)
    set_tests_properties(
        TestBoundingBoxStorage
        PROPERTIES LABELS "ecs;bounding_box")

    add_test(
        NAME TestRenderStrategyTable
        COMMAND TestRenderStrategyTable)
    set_tests_properties(
        TestRenderStrategyTable
        PROPERTIES LABELS "ecs;render_strategy")

    add_test(
        NAME TestComponentRows
        COMMAND TestComponentRows)
    set_tests_properties(
        TestComponentRows
        PROPERTIES LABELS "ecs;component_rows")

    add_test(
        NAME TestEntityHandleGeneration
        COMMAND TestEntityHandleGeneration)
    set_tests_properties(
        TestEntityHandleGeneration
        PROPERTIES LABELS "ecs;entity" TIMEOUT 120)

    # 统一代际句柄基建（P1-3）：失效必须确定，回绕必须可观测。
    add_test(
        NAME TestResourceHandleCore
        COMMAND TestResourceHandleCore)
    set_tests_properties(
        TestResourceHandleCore
        PROPERTIES LABELS "ecs;resource_handle" TIMEOUT 300)

    # 注册域身份（R1-1）：跨表/跨上下文可区分，id 永不复用，容量耗尽 fail-closed。
    add_test(
        NAME TestResourceDomain
        COMMAND TestResourceDomain)
    set_tests_properties(
        TestResourceDomain
        PROPERTIES LABELS "ecs;resource_handle;domain" TIMEOUT 120)

    # 域权威解析（R1-3）：owner 消失/域关闭/设备重建后旧句柄必须确定失败。
    add_test(
        NAME TestResourceDomainResolve
        COMMAND TestResourceDomainResolve)
    set_tests_properties(
        TestResourceDomainResolve
        PROPERTIES LABELS "ecs;resource_handle;domain" TIMEOUT 120)

    # 槽位耗尽与扩容稳定（R1-4）
    add_test(
        NAME TestSlotMapCapacity
        COMMAND TestSlotMapCapacity)
    set_tests_properties(
        TestSlotMapCapacity
        PROPERTIES LABELS "ecs;resource_handle;domain" TIMEOUT 120)

    add_test(
        NAME TestArenaRangePool
        COMMAND TestArenaRangePool)
    set_tests_properties(
        TestArenaRangePool
        PROPERTIES LABELS "ecs;resource_handle;buffer" TIMEOUT 120)

    add_test(
        NAME TestRangeAllocator
        COMMAND TestRangeAllocator)
    set_tests_properties(
        TestRangeAllocator
        PROPERTIES LABELS "ecs;resource_handle;buffer" TIMEOUT 120)

    add_test(
        NAME TestRangeCore
        COMMAND TestRangeCore)
    set_tests_properties(
        TestRangeCore
        PROPERTIES LABELS "ecs;core;range" TIMEOUT 120)

    # 强类型位掩码模板（Phase F）
    add_test(
        NAME TestFlags
        COMMAND TestFlags)
    set_tests_properties(
        TestFlags
        PROPERTIES LABELS "ecs;flags" TIMEOUT 120)

    # 句柄文本编码（R1-5）
    add_test(
        NAME TestResourceHandleCodec
        COMMAND TestResourceHandleCodec)
    set_tests_properties(
        TestResourceHandleCodec
        PROPERTIES LABELS "ecs;resource_handle;domain" TIMEOUT 120)

    # 生命周期契约（rh1-result-contract）
    add_test(
        NAME TestResourceLifecycle
        COMMAND TestResourceLifecycle)
    set_tests_properties(
        TestResourceLifecycle
        PROPERTIES LABELS "ecs;resource_handle;lifecycle" TIMEOUT 120)

    # 唯一销毁授权（rh2-single-owner）
    add_test(
        NAME TestManagedResource
        COMMAND TestManagedResource)
    set_tests_properties(
        TestManagedResource
        PROPERTIES LABELS "ecs;resource_handle;lifecycle" TIMEOUT 120)

    # 释放上下文（rh2-release-context）
    add_test(
        NAME TestResourceReleaseContext
        COMMAND TestResourceReleaseContext)
    set_tests_properties(
        TestResourceReleaseContext
        PROPERTIES LABELS "ecs;resource_handle;lifecycle" TIMEOUT 120)

    # 登记事务（rh2-registry-commit）
    add_test(
        NAME TestRegistryCommit
        COMMAND TestRegistryCommit)
    set_tests_properties(
        TestRegistryCommit
        PROPERTIES LABELS "ecs;resource_handle;lifecycle" TIMEOUT 120)

    # 卸载准入（rh2-dependency-admission）
    add_test(
        NAME TestUnloadAdmission
        COMMAND TestUnloadAdmission)
    set_tests_properties(
        TestUnloadAdmission
        PROPERTIES LABELS "ecs;resource_handle;dependency" TIMEOUT 120)

    # CPU 短借用（R2-1）
    add_test(
        NAME TestResourceBorrow
        COMMAND TestResourceBorrow)
    set_tests_properties(
        TestResourceBorrow
        PROPERTIES LABELS "ecs;resource_handle;borrow" TIMEOUT 120)

    # 共享持有份额（阶段 B02）
    add_test(
        NAME TestResourceHolderRights
        COMMAND TestResourceHolderRights)
    set_tests_properties(
        TestResourceHolderRights
        PROPERTIES LABELS "ecs;resource_handle;ownership;fast" TIMEOUT 120)

    # 可靠待退休（阶段 B03）
    add_test(
        NAME TestResourceRetireBook
        COMMAND TestResourceRetireBook)
    set_tests_properties(
        TestResourceRetireBook
        PROPERTIES LABELS "ecs;resource_handle;retirement" TIMEOUT 120)

    # 管理器侧泵动（阶段 C02）
    add_test(
        NAME TestResourceRetirementDrain
        COMMAND TestResourceRetirementDrain)
    set_tests_properties(
        TestResourceRetirementDrain
        PROPERTIES LABELS "ecs;resource_handle;retirement" TIMEOUT 120)

    # R4-LC 生命周期核心动态容量
    add_test(
        NAME TestResourceLifecycleCoreDynamic
        COMMAND TestResourceLifecycleCoreDynamic)
    set_tests_properties(
        TestResourceLifecycleCoreDynamic
        PROPERTIES LABELS "ecs;resource_handle;retirement;fast" TIMEOUT 180)

    # 跨队列使用证据（阶段 B04）
    add_test(
        NAME TestResourceUseEvidence
        COMMAND TestResourceUseEvidence)
    set_tests_properties(
        TestResourceUseEvidence
        PROPERTIES LABELS "ecs;resource_handle;evidence" TIMEOUT 120)

    # staging 阶段门禁（阶段 B05）
    add_test(
        NAME TestStagingHandoffContract
        COMMAND TestStagingHandoffContract)
    set_tests_properties(
        TestStagingHandoffContract
        PROPERTIES LABELS "ecs;resource_handle;staging" TIMEOUT 180)

    # 驻留与内容版本（阶段 B06）
    add_test(
        NAME TestResourceResidency
        COMMAND TestResourceResidency)
    set_tests_properties(
        TestResourceResidency
        PROPERTIES LABELS "ecs;resource_handle;residency" TIMEOUT 120)

    # 生命周期快照（阶段 B07）
    add_test(
        NAME TestResourceLifecycleSnapshot
        COMMAND TestResourceLifecycleSnapshot)
    set_tests_properties(
        TestResourceLifecycleSnapshot
        PROPERTIES LABELS "ecs;resource_handle;snapshot" TIMEOUT 120)

    # 字体缓存生产接线（阶段 B08）
    add_test(
        NAME TestFontSourceRetirement
        COMMAND TestFontSourceRetirement)
    set_tests_properties(
        TestFontSourceRetirement
        PROPERTIES LABELS "ecs;resource_handle;production" TIMEOUT 120 SKIP_RETURN_CODE 77)

    # 持久依赖图（R2-2）
    add_test(
        NAME TestResourceDependencyGraph
        COMMAND TestResourceDependencyGraph)
    set_tests_properties(
        TestResourceDependencyGraph
        PROPERTIES LABELS "ecs;resource_handle;dependency" TIMEOUT 120)

    # 退役事务（R2-4）
    add_test(
        NAME TestRetirementTransaction
        COMMAND TestRetirementTransaction)
    set_tests_properties(
        TestRetirementTransaction
        PROPERTIES LABELS "ecs;resource_handle;retirement" TIMEOUT 120)

    # 退休票据（rh2-retire-reserve）
    add_test(
        NAME TestRetirementReservation
        COMMAND TestRetirementReservation)
    set_tests_properties(
        TestRetirementReservation
        PROPERTIES LABELS "ecs;resource_handle;retirement;fast" TIMEOUT 120)

    # 退役队列来源归属（R2-6）
    add_test(
        NAME TestRetirementQueueSource
        COMMAND TestRetirementQueueSource)
    set_tests_properties(
        TestRetirementQueueSource
        PROPERTIES LABELS "ecs;resource_handle;retirement;fast" TIMEOUT 120)

    # 纹理资产句柄化（P2-1）
    # T1 起含源码顺序契约，需要仓库根作为工作目录（与 TestGeometryAssetOwnership 一致）。
    add_test(
        NAME TestTextureHandleLifecycle
        COMMAND TestTextureHandleLifecycle
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextureHandleLifecycle
        PROPERTIES LABELS "ecs;resource_handle;texture" TIMEOUT 60)

    # 图元资产句柄化（P2-2）
    add_test(
        NAME TestPrimitiveHandleLifecycle
        COMMAND TestPrimitiveHandleLifecycle
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestPrimitiveHandleLifecycle
        PROPERTIES LABELS "ecs;resource_handle;primitive" TIMEOUT 60)

    # Buffer 句柄化（rhp-buffer-owner）
    add_test(
        NAME TestBufferHandleLifecycle
        COMMAND TestBufferHandleLifecycle
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

    # Buffer 托管生命周期专项（B1–B7）
    add_test(
        NAME TestBufferLifecycleRepair
        COMMAND TestBufferLifecycleRepair
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBufferLifecycleRepair
        PROPERTIES LABELS "ecs;resource_handle;buffer;fast" TIMEOUT 120)

    # Buffer 本体用途证据门（C03，纯 CPU）
    add_test(
        NAME TestBufferC03Evidence
        COMMAND TestBufferC03Evidence
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBufferC03Evidence
        PROPERTIES LABELS "ecs;resource_handle;buffer;c03;fast" TIMEOUT 120)

    # 退休受理准入/返回契约/域身份（纯 CPU）
    add_test(
        NAME TestBufferLifecycleAdmission
        COMMAND TestBufferLifecycleAdmission
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBufferLifecycleAdmission
        PROPERTIES LABELS "ecs;resource_handle;buffer;admission;fast" TIMEOUT 120)

    # 用途证据核心（设备无关快速回路）
    add_test(
        NAME TestUseEvidenceCore
        COMMAND TestUseEvidenceCore
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestUseEvidenceCore
        PROPERTIES LABELS "ecs;resource_handle;buffer;fast" TIMEOUT 60)

    # R6 版本组合组持有契约与收益（设备无关快速回路）
    add_test(
        NAME TestResourceVersionGroup
        COMMAND TestResourceVersionGroup
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestResourceVersionGroup
        PROPERTIES LABELS "ecs;resource_handle;buffer;version_group;fast" TIMEOUT 120)

    # R7 全链路验收（规模 / 原子性 / 退休反例，纯 CPU）
    add_test(
        NAME TestResourceAcceptanceR7
        COMMAND TestResourceAcceptanceR7
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestResourceAcceptanceR7
        PROPERTIES LABELS "ecs;resource_handle;r7;scale;atomicity;retirement;fast" TIMEOUT 180)

    # R7 性能证据（纯 CPU，输出固定字段 JSON）
    add_test(
        NAME TestResourceAcceptancePerf
        COMMAND TestResourceAcceptancePerf
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestResourceAcceptancePerf
        PROPERTIES LABELS "ecs;resource_handle;r7;performance;fast" TIMEOUT 180)

    # c06-fault-injection：跨资源确定性故障门禁（设备无关快速回路）
    add_test(
        NAME TestCrossResourceFaultInjection
        COMMAND TestCrossResourceFaultInjection
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCrossResourceFaultInjection
        PROPERTIES LABELS "ecs;resource_handle;fault;fast" TIMEOUT 60)

    # 测试线程收尾语义（设备无关快速回路）
    add_test(
        NAME TestThreadTeardown
        COMMAND TestThreadTeardown
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestThreadTeardown
        PROPERTIES LABELS "ecs;resource_handle;buffer;fast" TIMEOUT 120)

    # 关闭闸门（C03 关闭侧，纯 CPU）
    add_test(
        NAME TestBufferCloseGate
        COMMAND TestBufferCloseGate
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBufferCloseGate
        PROPERTIES LABELS "ecs;resource_handle;buffer;close;fast" TIMEOUT 120)
    set_tests_properties(
        TestBufferHandleLifecycle
        PROPERTIES LABELS "ecs;resource_handle;buffer;fast" TIMEOUT 60)

    # 生命周期顺序不变量（源码级门禁，无设备）
    add_test(
        NAME TestLifecycleOrderInvariants
        COMMAND TestLifecycleOrderInvariants
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestLifecycleOrderInvariants
        PROPERTIES LABELS "ecs;lifecycle;order;fast" TIMEOUT 60)

    # 遥测发布者/来源生命周期（纯 CPU）
    add_test(
        NAME TestTelemetryPublisherLifetime
        COMMAND TestTelemetryPublisherLifetime
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTelemetryPublisherLifetime
        PROPERTIES LABELS "ecs;lifecycle;telemetry" TIMEOUT 60)

    # 通道析构与管线移交（真机、串行）
    add_test(
        NAME TestPipelinePassTeardownGPU
        COMMAND TestPipelinePassTeardownGPU
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestPipelinePassTeardownGPU
        PROPERTIES LABELS "ecs;render;gpu;pipeline;close" TIMEOUT 180 RUN_SERIAL TRUE SKIP_RETURN_CODE 77)

    # 模型模板行号句柄化（P2-3）
    add_test(
        NAME TestModelTemplateHandleLifecycle
        COMMAND TestModelTemplateHandleLifecycle)
    set_tests_properties(
        TestModelTemplateHandleLifecycle
        PROPERTIES LABELS "ecs;resource_handle;gpu-model" TIMEOUT 60)

    # 材质配方句柄化（P2-4）
    add_test(
        NAME TestMaterialRecipeHandleLifecycle
        COMMAND TestMaterialRecipeHandleLifecycle)
    set_tests_properties(
        TestMaterialRecipeHandleLifecycle
        PROPERTIES LABELS "ecs;resource_handle;material" TIMEOUT 60)

    # 管线缓存值代际校验（P2-5）
    add_test(
        NAME TestPipelineHandleLifecycle
        COMMAND TestPipelineHandleLifecycle)
    set_tests_properties(
        TestPipelineHandleLifecycle
        PROPERTIES LABELS "ecs;resource_handle;pipeline" TIMEOUT 60)

    # rh4-shader-program：program 级缓存身份与释放语义（读源码做契约校验，需源码根）
    add_test(
        NAME TestShaderProgramOwnership
        COMMAND TestShaderProgramOwnership
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestShaderProgramOwnership
        PROPERTIES LABELS "ecs;resource_handle;program" TIMEOUT 60)

    # rh4-render-pass：通道缓存准入与释放语义（读源码做契约校验，需源码根）
    add_test(
        NAME TestRenderPassOwnership
        COMMAND TestRenderPassOwnership
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestRenderPassOwnership
        PROPERTIES LABELS "ecs;resource_handle;pass" TIMEOUT 60)

    # rh4-font-owner：字体数据源身份与缓存关闭（读源码做契约校验，需源码根）
    add_test(
        NAME TestFontSourceOwnership
        COMMAND TestFontSourceOwnership
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestFontSourceOwnership
        PROPERTIES LABELS "ecs;resource_handle;font" TIMEOUT 60 SKIP_RETURN_CODE 77)

    # b4a：字体聚合体注册表（身份/借用/释放/关闭仲裁，纯 CPU）
    add_test(
        NAME TestFontSourceRegistry
        COMMAND TestFontSourceRegistry
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestFontSourceRegistry
        PROPERTIES LABELS "ecs;resource_handle;font;lifecycle" TIMEOUT 60 SKIP_RETURN_CODE 77)

    # rh4-sampler-refs：采样器归还与预设语义（读源码做契约校验，需源码根）
    add_test(
        NAME TestSamplerOwnership
        COMMAND TestSamplerOwnership
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSamplerOwnership
        PROPERTIES LABELS "ecs;resource_handle;sampler" TIMEOUT 60)

    # c21-images：图像视图身份/借用与图像本体销毁前置（读源码做契约校验）
    add_test(
        NAME TestImageViewLifecycle
        COMMAND TestImageViewLifecycle
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestImageViewLifecycle
        PROPERTIES LABELS "ecs;resource_handle;texture;lifecycle" TIMEOUT 60)

    # c23-descriptors：bindless 描述符资源的关闭准入与台账对称（读源码做契约校验）
    add_test(
        NAME TestBindlessDescriptorLifecycle
        COMMAND TestBindlessDescriptorLifecycle
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBindlessDescriptorLifecycle
        PROPERTIES LABELS "ecs;resource_handle;texture;lifecycle" TIMEOUT 60)

    # rh8-source-ledger：资源来源账本（纯 CPU）
    add_test(
        NAME TestResourceSourceLedger
        COMMAND TestResourceSourceLedger)
    set_tests_properties(
        TestResourceSourceLedger
        PROPERTIES LABELS "ecs;resource_handle;telemetry" TIMEOUT 60)

    # rh-deferred-drain-wiring：借用归还后的推迟载荷收割与帧边界/关闭前接线（读源码）
    add_test(
        NAME TestDeferredDrainWiring
        COMMAND TestDeferredDrainWiring
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestDeferredDrainWiring
        PROPERTIES LABELS "ecs;resource_handle;lifecycle" TIMEOUT 60)

    # rh4-compute-pipeline：compute 管线身份/借用/管理器所有权（读源码做契约校验）
    add_test(
        NAME TestComputePipelineOwnership
        COMMAND TestComputePipelineOwnership
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestComputePipelineOwnership
        PROPERTIES LABELS "ecs;resource_handle;compute" TIMEOUT 60)

    # c03-pipeline-use-registration：绑定调用点的用途登记覆盖（读源码做契约校验）
    add_test(
        NAME TestPipelineUseRegistrationContract
        COMMAND TestPipelineUseRegistrationContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestPipelineUseRegistrationContract
        PROPERTIES LABELS "ecs;resource_handle;pipeline;usage" TIMEOUT 60)

    # c03-key-mapping：跨类别证据闭环（读源码做契约校验）
    add_test(
        NAME TestC03CrossCategoryIdentityContract
        COMMAND TestC03CrossCategoryIdentityContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestC03CrossCategoryIdentityContract
        PROPERTIES LABELS "ecs;resource_handle;usage;contract" TIMEOUT 60)

    # rh4-text-font：字体聚合体的借用保活与租约所有权（读源码做契约校验 + 真实字体行为）
    add_test(
        NAME TestTextRectLayout
        COMMAND TestTextRectLayout
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTextRectLayout
        PROPERTIES LABELS "ecs;resource_handle;font" TIMEOUT 120)

    # rh4-material-textures：材质纹理只存句柄（读源码做契约校验 + 无设备行为）
    add_test(
        NAME TestMaterialTextureHandles
        COMMAND TestMaterialTextureHandles
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMaterialTextureHandles
        PROPERTIES LABELS "ecs;resource_handle;material" TIMEOUT 60)

    # 延迟退役队列（P3-1）
    add_test(
        NAME TestDeferredRetirementQueue
        COMMAND TestDeferredRetirementQueue)
    set_tests_properties(
        TestDeferredRetirementQueue
        PROPERTIES LABELS "ecs;resource_handle;retirement;fast" TIMEOUT 60)

    # rh4-target-consumers：目标消费者的身份/借用形式（读源码做契约校验）
    add_test(
        NAME TestTargetConsumers
        COMMAND TestTargetConsumers
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestTargetConsumers
        PROPERTIES LABELS "ecs;resource_handle;target" TIMEOUT 60)

    # rh5-bindless-slots：绑定槽分配器状态机（Reserved→Live→Retiring→Empty）
    add_test(
        NAME TestBindlessSlotAllocator
        COMMAND TestBindlessSlotAllocator
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBindlessSlotAllocator
        PROPERTIES LABELS "ecs;resource_handle;bindless" TIMEOUT 60)

    # rh5-material-runtime：句柄归属表行为 + manager/上传完成路径源码契约
    add_test(
        NAME TestBindlessHandleOwnership
        COMMAND TestBindlessHandleOwnership
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBindlessHandleOwnership
        PROPERTIES LABELS "ecs;resource_handle;bindless" TIMEOUT 60)

    # rh4-batches-keys：批键管线身份 + 批计划重放校验（行为 + 源码契约）
    add_test(
        NAME TestBatchPlanKeys
        COMMAND TestBatchPlanKeys
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestBatchPlanKeys
        PROPERTIES LABELS "ecs;resource_handle;batching" TIMEOUT 60)

    # rh4-environment-refs：环境侧纹理引用形态（行为 + 源码契约）
    add_test(
        NAME TestEnvironmentRefs
        COMMAND TestEnvironmentRefs
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestEnvironmentRefs
        PROPERTIES LABELS "ecs;resource_handle;environment" TIMEOUT 60)

    # rh4-recipe-consumers：配方消费者借用与清理语义（读源码做契约校验）
    add_test(
        NAME TestRecipeConsumers
        COMMAND TestRecipeConsumers
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestRecipeConsumers
        PROPERTIES LABELS "ecs;resource_handle;recipe" TIMEOUT 60)

    add_test(
        NAME TestVisibilityStorage
        COMMAND TestVisibilityStorage)
    set_tests_properties(
        TestVisibilityStorage
        PROPERTIES LABELS "ecs;visibility")

    add_test(
        NAME TestSystemReplaceAndPoolLiveness
        COMMAND TestSystemReplaceAndPoolLiveness
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSystemReplaceAndPoolLiveness
        PROPERTIES LABELS "ecs;registry" TIMEOUT 60)

    add_test(
        NAME TestFramePrepareOncePerFrame
        COMMAND TestFramePrepareOncePerFrame)
    set_tests_properties(
        TestFramePrepareOncePerFrame
        PROPERTIES LABELS "ecs;render" TIMEOUT 60)

    add_test(
        NAME TestFrameLaneWaitSet
        COMMAND TestFrameLaneWaitSet)
    set_tests_properties(
        TestFrameLaneWaitSet
        PROPERTIES LABELS "ecs;render" TIMEOUT 60)

    add_test(
        NAME TestModelGroupRoutingTables
        COMMAND TestModelGroupRoutingTables)
    set_tests_properties(
        TestModelGroupRoutingTables
        PROPERTIES LABELS "ecs;render;cull" TIMEOUT 60)

    add_test(
        NAME TestBatchLayoutStaging
        COMMAND TestBatchLayoutStaging)
    set_tests_properties(
        TestBatchLayoutStaging
        PROPERTIES LABELS "ecs;render;cull" TIMEOUT 60)

    add_test(
        NAME TestUploadTaskScheduler
        COMMAND TestUploadTaskScheduler)
    set_tests_properties(
        TestUploadTaskScheduler
        PROPERTIES LABELS "graphics;upload" TIMEOUT 60)

    add_test(
        NAME TestCameraResolveAndClaim
        COMMAND TestCameraResolveAndClaim)
    set_tests_properties(
        TestCameraResolveAndClaim
        PROPERTIES LABELS "ecs;camera" TIMEOUT 60)

    add_test(
        NAME TestCameraFramingAndViewModel
        COMMAND TestCameraFramingAndViewModel)
    set_tests_properties(
        TestCameraFramingAndViewModel
        PROPERTIES LABELS "ecs;camera" TIMEOUT 60)

    add_test(
        NAME TestAssetLoadGraph
        COMMAND TestAssetLoadGraph)
    set_tests_properties(
        TestAssetLoadGraph
        PROPERTIES LABELS "ecs;asset" TIMEOUT 60)

    add_test(
        NAME TestModelDependencyExtractor
        COMMAND TestModelDependencyExtractor)
    set_tests_properties(
        TestModelDependencyExtractor
        PROPERTIES LABELS "ecs;asset" TIMEOUT 60)

    add_test(
        NAME TestPackSummary
        COMMAND TestPackSummary)
    set_tests_properties(
        TestPackSummary
        PROPERTIES LABELS "ecs;asset" TIMEOUT 60)

    add_test(
        NAME TestModelLoadPlan
        COMMAND TestModelLoadPlan)
    set_tests_properties(
        TestModelLoadPlan
        PROPERTIES LABELS "ecs;asset" TIMEOUT 60)

    add_test(
        NAME TestModelMaterialBinding
        COMMAND TestModelMaterialBinding)
    set_tests_properties(
        TestModelMaterialBinding
        PROPERTIES LABELS "ecs;asset" TIMEOUT 60)

    add_test(
        NAME TestModelAsset
        COMMAND TestModelAsset)
    set_tests_properties(
        TestModelAsset
        PROPERTIES LABELS "ecs;asset" TIMEOUT 60)

    add_test(
        NAME TestModelAssetOwnership
        COMMAND TestModelAssetOwnership
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestModelAssetOwnership
        PROPERTIES LABELS "ecs;lifecycle;asset")

    add_test(
        NAME TestModelStreamingSystem
        COMMAND TestModelStreamingSystem)
    set_tests_properties(
        TestModelStreamingSystem
        PROPERTIES LABELS "ecs;asset;streaming" TIMEOUT 60)

    add_test(
        NAME TestModelStreamingRefs
        COMMAND TestModelStreamingRefs
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestModelStreamingRefs
        PROPERTIES LABELS "ecs;resource_handle;streaming" TIMEOUT 60)

    # 落地A判据：此前只有可执行目标、没有 add_test（ctest -R 匹配 0 项）
    add_test(
        NAME TestModelAutoInstantiate
        COMMAND TestModelAutoInstantiate
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestModelAutoInstantiate
        PROPERTIES LABELS "ecs;asset;streaming" TIMEOUT 60)

    add_test(
        NAME TestStaticMeshModelProgressive
        COMMAND TestStaticMeshModelProgressive)
    set_tests_properties(
        TestStaticMeshModelProgressive
        PROPERTIES LABELS "ecs;scene;streaming" TIMEOUT 60)

    add_test(
        NAME TestMaterialTextureFallback
        COMMAND TestMaterialTextureFallback)
    set_tests_properties(
        TestMaterialTextureFallback
        PROPERTIES LABELS "ecs;material;streaming" TIMEOUT 60)

    add_test(
        NAME TestAssetURIByteSource
        COMMAND TestAssetURIByteSource
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestAssetURIByteSource
        PROPERTIES LABELS "asset;pack;async" TIMEOUT 120)

    add_test(
        NAME TestGPUModelComponents
        COMMAND TestGPUModelComponents
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGPUModelComponents
        PROPERTIES LABELS "ecs;gpu-model" TIMEOUT 60)

    add_test(
        NAME TestGPUModelTemplate
        COMMAND TestGPUModelTemplate
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGPUModelTemplate
        PROPERTIES LABELS "ecs;gpu-model" TIMEOUT 60)

    add_test(
        NAME TestGPUModelExpansionParity
        COMMAND TestGPUModelExpansionParity
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGPUModelExpansionParity
        PROPERTIES LABELS "ecs;gpu-model" TIMEOUT 60)

    add_test(
        NAME TestGPUModelExpansionAggregation
        COMMAND TestGPUModelExpansionAggregation
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGPUModelExpansionAggregation
        PROPERTIES LABELS "ecs;gpu-model" TIMEOUT 60)

    add_test(
        NAME TestGPUModelStress
        COMMAND TestGPUModelStress
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestGPUModelStress
        PROPERTIES LABELS "ecs;gpu-model" TIMEOUT 120)

    add_test(
        NAME TestMultiMaterialModelTemplate
        COMMAND TestMultiMaterialModelTemplate
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestMultiMaterialModelTemplate
        PROPERTIES LABELS "ecs;gpu-model" TIMEOUT 60)

    add_test(
        NAME TestJoltPhysicsIntegration
        COMMAND TestJoltPhysicsIntegration
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestJoltPhysicsIntegration
        PROPERTIES LABELS "ecs;physics;jolt" TIMEOUT 60)

    add_test(
        NAME TestPhysicsScenarios
        COMMAND TestPhysicsScenarios
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestPhysicsScenarios
        PROPERTIES LABELS "ecs;physics;jolt" TIMEOUT 120)

    # 追加在末尾：不改动既有用例的 ctest 编号（历史证据里引用过具体编号）。
    add_test(
        NAME TestSmartWeakRebind
        COMMAND TestSmartWeakRebind
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSmartWeakRebind
        PROPERTIES LABELS "ecs;resource_handle;smart" TIMEOUT 120)

    add_test(
        NAME TestSyncResourceHandleMapping
        COMMAND TestSyncResourceHandleMapping
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestSyncResourceHandleMapping
        PROPERTIES LABELS "ecs;render;synchronization;handle" TIMEOUT 60)

    add_test(
        NAME TestResourceIdentityUnification
        COMMAND TestResourceIdentityUnification
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestResourceIdentityUnification
        PROPERTIES LABELS "ecs;render;synchronization;handle;identity" TIMEOUT 60)

    add_test(
        NAME TestCardShadowExclusionContract
        COMMAND TestCardShadowExclusionContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowExclusionContract
        PROPERTIES LABELS "ecs;render;shadow;card;contract;fast" TIMEOUT 60)

    add_test(
        NAME TestCardShadowProxyContract
        COMMAND TestCardShadowProxyContract
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(
        TestCardShadowProxyContract
        PROPERTIES LABELS "ecs;render;shadow;card;contract;fast" TIMEOUT 60)
endif()

endif()  # BUILD_TESTING AND ULRE_BUILD_ECS_TEST_TARGETS




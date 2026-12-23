set(VK_INCLUDE_PATH     ${ROOT_INCLUDE_PATH}/hgl/render/vulkan)
set(COMMON_INCLUDE_PATH ${ROOT_INCLUDE_PATH}/hgl/render/contracts)
# ============================================================================
# Vulkan Backend - 纯 Vulkan API 层实现
# ============================================================================

# --- 0. Core ---
SET(VK_CORE_FILES               ${VK_INCLUDE_PATH}/VK.h
                                ${VK_INCLUDE_PATH}/VkEnumText.h
                                ${VK_INCLUDE_PATH}/Flags.h
                                ${VK_INCLUDE_PATH}/Format.h
                                ${VK_INCLUDE_PATH}/VKStruct.h
                                ${VK_INCLUDE_PATH}/VKObjectName.h
                                ${VK_INCLUDE_PATH}/VKUUID.h
                                VKFormat.cpp)

SOURCE_GROUP("Core" FILES ${VK_CORE_FILES})

# --- 1. Device & Instance ---
SET(VK_DEVICE_INSTANCE_FILES    ${VK_INCLUDE_PATH}/Instance.h
                                VKInstance.cpp)

SOURCE_GROUP("Device\\Instance" FILES ${VK_DEVICE_INSTANCE_FILES})

SET(VK_DEVICE_PHYSICAL_FILES    ${VK_INCLUDE_PATH}/PhysicalDevice.h
                                ${VK_INCLUDE_PATH}/ShaderGenPhysicalDeviceProfileAdapter.h
                                ${VK_INCLUDE_PATH}/VKDgfCapability.h
                                ${VK_INCLUDE_PATH}/Surface.h
                                ${VK_INCLUDE_PATH}/VKSurfaceExtensionName.h
                                VKPhysicalDevice.cpp
                                ShaderGenPhysicalDeviceProfileAdapter.cpp
                                VKProperties.cpp
                                DebugOutProperties.h
                                Debug/VKPhysicalDeviceCapsOutput.cpp
                                VKSurface.cpp)

SOURCE_GROUP("Device\\PhysicalDevice" FILES ${VK_DEVICE_PHYSICAL_FILES})

SET(VK_DEVICE_LOGICAL_FILES     ${VK_INCLUDE_PATH}/Device.h
                                ${VK_INCLUDE_PATH}/DeviceRuntimeState.h
                                ${VK_INCLUDE_PATH}/DeviceCreator.h
                                VKDeviceRuntimeState.cpp
                                VKDeviceCreator.cpp
                                VKDevice.cpp)

SOURCE_GROUP("Device\\Logical" FILES ${VK_DEVICE_LOGICAL_FILES})

SET(VK_DEVICE_DEBUG_FILES       ${VK_INCLUDE_PATH}/VKDebugOut.h
                                ${VK_INCLUDE_PATH}/VKDebugUtils.h
                                Debug/VKDebugOut.cpp
                                Debug/VKDebugUtils.cpp)

SOURCE_GROUP("Device\\Debug" FILES ${VK_DEVICE_DEBUG_FILES})

IF(WIN32)
    # 注：原选项名拼作 FORCE_DISCETE_GPU（少一个 R），2026-10-16 更正为 FORCE_DISCRETE_GPU。
    # 该选项只影响本文件下方的 ForceDiscreteGPU.c 是否参与编译。
    OPTION(FORCE_DISCRETE_GPU   "Force Discrete GPU" OFF)

    IF(FORCE_DISCRETE_GPU)
        SET(VULKAN_RENDER_DEVICE_SOURCE ForceDiscreteGPU.c)
    ENDIF()

    SET(VK_DEVICE_PLATFORM_FILES   platform/WinVulkan.cpp)
ENDIF(WIN32)

IF(UNIX)

    IF(ANDROID)
        SET(VK_DEVICE_PLATFORM_FILES   platform/AndroidVulkan.cpp)
    ELSE()
        IF(APPLE)
            if(CMAKE_SYSTEM_NAME STREQUAL "iOS" OR CMAKE_OSX_SYSROOT MATCHES ".*iPhone.*")
                message(STATUS "Targeting iOS")
                set(VK_DEVICE_PLATFORM_FILES platform/iOSVulkan.cpp)
            elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin" OR CMAKE_OSX_SYSROOT MATCHES ".*MacOSX.*")
                message(STATUS "Targeting macOS")
                set(VK_DEVICE_PLATFORM_FILES platform/MacVulkan.cpp)
            else()
                message(FATAL_ERROR "Unknown Apple platform")
            endif()
        ELSE()
            find_package(PkgConfig REQUIRED)
            pkg_check_modules(WAYLAND_CLIENT wayland-client)
            if(WAYLAND_CLIENT_FOUND)
                message(STATUS "Targeting Wayland")
                set(VK_DEVICE_PLATFORM_FILES platform/WaylandVulkan.cpp)
            else()
                message(STATUS "Targeting XCB")
                set(VK_DEVICE_PLATFORM_FILES platform/XCBVulkan.cpp)
            endif()
        ENDIF()
    ENDIF()

ENDIF(UNIX)

SOURCE_GROUP("Device\\Platform" FILES ${VK_DEVICE_PLATFORM_FILES})

# --- 2. Buffer（L1 数据源 / L2 能力 / L3 视图；见 doc/vk-buffer-three-layer-plan-2026-09.md）---
# 全部缓冲相关文件集中到 inc/hgl/render/vulkan/buffer/ 与 src/Render/Vulkan/buffer/
SET(BUFFER_HEADER_PATH  ${VK_INCLUDE_PATH}/buffer)
SET(BUFFER_SOURCE_PATH  buffer)

SET(VK_BUFFER_FILES     ${BUFFER_HEADER_PATH}/BufferOwner.h
                        ${BUFFER_HEADER_PATH}/DeviceMemory.h
                        ${BUFFER_HEADER_PATH}/DeviceMemoryPool.h
                        ${BUFFER_HEADER_PATH}/BufferPolicy.h
                        ${BUFFER_HEADER_PATH}/Buffer.h
                        ${BUFFER_HEADER_PATH}/VertexAttribBuffer.h
                        ${BUFFER_HEADER_PATH}/IndexBuffer.h
                        ${BUFFER_HEADER_PATH}/IndirectCommandBuffer.h
                        ${BUFFER_HEADER_PATH}/GPUBuffer.h
                        ${BUFFER_HEADER_PATH}/StagedBuffer.h
                        ${BUFFER_HEADER_PATH}/ReBarBuffer.h
                        ${BUFFER_HEADER_PATH}/RingLayout.h
                        ${BUFFER_HEADER_PATH}/BufferView.h
                        ${BUFFER_HEADER_PATH}/StructView.h
                        ${BUFFER_HEADER_PATH}/ArrayView.h
                        ${BUFFER_HEADER_PATH}/TypedArrayView.h
                        ${BUFFER_HEADER_PATH}/ActiveRowPool.h
                        ${BUFFER_HEADER_PATH}/ArenaRangePool.h
                        ${BUFFER_HEADER_PATH}/BufferRangeRegistry.h
                        ${BUFFER_HEADER_PATH}/BufferRangePool.h
                        ${BUFFER_HEADER_PATH}/SharedRangeRegistry.h
                        ${BUFFER_HEADER_PATH}/SharedRangeProofRegistry.h
                        ${BUFFER_HEADER_PATH}/SharedRangeLeaseManager.h
                        ${BUFFER_HEADER_PATH}/ActiveRowView.h
                        ${BUFFER_HEADER_PATH}/ActiveRowLease.h
                        ${BUFFER_SOURCE_PATH}/BufferOwner.cpp
                        ${BUFFER_SOURCE_PATH}/BufferObjectRegistry.cpp
                        ${BUFFER_SOURCE_PATH}/BufferMemory.cpp
                        ${BUFFER_SOURCE_PATH}/DeviceMemoryPool.cpp
                        ${BUFFER_HEADER_PATH}/BufferContentSource.h
                        ${BUFFER_SOURCE_PATH}/BufferContentSource.cpp
                        ${BUFFER_SOURCE_PATH}/DeviceBuffer.cpp
                        ${BUFFER_SOURCE_PATH}/DeviceBufferFactory.cpp
                        ${BUFFER_SOURCE_PATH}/IndirectCommandBuffer.cpp
                        ${BUFFER_SOURCE_PATH}/StagedBuffer.cpp
                        ${BUFFER_SOURCE_PATH}/StagedBufferFactory.cpp
                        ${BUFFER_SOURCE_PATH}/ReBarBuffer.cpp
                        ${BUFFER_SOURCE_PATH}/VertexAttribBuffer.cpp
                        ${BUFFER_SOURCE_PATH}/IndexBuffer.cpp
                        ${BUFFER_SOURCE_PATH}/BufferPolicyResolve.h
                        ${BUFFER_SOURCE_PATH}/BufferView.cpp
                        ${BUFFER_SOURCE_PATH}/ActiveRowPool.cpp
                        ${BUFFER_SOURCE_PATH}/ArenaRangePool.cpp
                        ${BUFFER_SOURCE_PATH}/BufferRangeRegistry.cpp
                        ${BUFFER_SOURCE_PATH}/BufferRangePool.cpp
                        ${BUFFER_SOURCE_PATH}/SharedRangeRegistry.cpp
                        ${BUFFER_SOURCE_PATH}/SharedRangeProofRegistry.cpp
                        ${BUFFER_SOURCE_PATH}/SharedRangeLeaseManager.cpp)

SOURCE_GROUP("Buffer" FILES ${VK_BUFFER_FILES})

# --- 3. Vertex Input (与 Vulkan 底层密切) ---
SET(VK_VERTEX_INPUT_FILES       ${VK_INCLUDE_PATH}/VKVertexInputFormat.h
                                ${COMMON_INCLUDE_PATH}/PrimitiveType.h)

SOURCE_GROUP("VertexInput" FILES ${VK_VERTEX_INPUT_FILES})

# --- 4. Pipeline ---
SET(PIPELINE_HEADER_PATH   ${VK_INCLUDE_PATH}/pipeline)
SET(PIPELINE_SOURCE_PATH   pipeline)

SET(VK_PIPELINE_FILES       ${PIPELINE_HEADER_PATH}/VKPipeline.h
                            ${PIPELINE_HEADER_PATH}/VKPipelineResolver.h
                            ${PIPELINE_HEADER_PATH}/VKComputePipeline.h
                            ${PIPELINE_SOURCE_PATH}/VKPipelineCompare.cpp
                            ${PIPELINE_SOURCE_PATH}/VKPipelineResolver.cpp
                            ${PIPELINE_SOURCE_PATH}/VKPipeline.cpp
                            ${PIPELINE_SOURCE_PATH}/VKPipelineCache.cpp
                            ${PIPELINE_SOURCE_PATH}/VKPipelineLayoutData.cpp
                            VKComputePipeline.cpp)

SOURCE_GROUP("Pipeline" FILES ${VK_PIPELINE_FILES})

# --- 5. Descriptor Sets ---
# 本层无独立文件：descriptor buffer / bindless 归入 VKBindlessTextureManager（见 "13. Buffer Operations"），
# 传统 DescriptorPool 回退路径亦在该文件内（HGL_VK_DESCRIPTOR_POOL_FALLBACK）。

# --- 6. Shader ---
SET(VK_SHADER_FILES             ${VK_INCLUDE_PATH}/VKShaderModule.h
                                ${VK_INCLUDE_PATH}/VKShaderModuleMap.h
                                VKShaderModuleMap.cpp
                                VKShaderModule.cpp
                                VKShaderStage.cpp)

SOURCE_GROUP("Shader" FILES ${VK_SHADER_FILES})

# --- 7. Image & Texture Base (纯 API 层) ---
SET(VK_IMAGE_FILES              ${VK_INCLUDE_PATH}/VKImageCreateInfo.h
                                ${VK_INCLUDE_PATH}/VKImageView.h
                                ${VK_INCLUDE_PATH}/VKTexture.h
                                ${VK_INCLUDE_PATH}/VKTextureOwner.h
                                ${VK_INCLUDE_PATH}/VKTextureCreateInfo.h
                                ${VK_INCLUDE_PATH}/VKSampler.h
                                VKImageView.cpp
                                VKTexture.cpp
                                VKSampler.cpp)

SOURCE_GROUP("Image" FILES ${VK_IMAGE_FILES})

SET(VK_TEXTURE_DEVICE_FILES     Texture/GenMipmaps.cpp)

SOURCE_GROUP("Texture\\Device" FILES ${VK_TEXTURE_DEVICE_FILES})

# --- 8. Render Pass ---
# 说明：本层使用 Dynamic Rendering（VK_KHR_dynamic_rendering），无传统 render pass 构建器；
# 原 VKSubpass.{h,cpp} / VKSubpassInfo.h / VKAttachment.h / VKLoadStoreOpInfo.h 为遗留声明，
# 全仓零 include、零引用，已于 2026-10-16 删除。
SET(VK_RENDER_PASS_FILES        ${VK_INCLUDE_PATH}/VKFramebuffer.h
                                ${VK_INCLUDE_PATH}/VKRenderPass.h
                                VKFramebuffer.cpp
                                VKRenderPass.cpp)

SOURCE_GROUP("RenderPass" FILES ${VK_RENDER_PASS_FILES})

# --- 9. Render Target Base ---
SET(VK_RENDER_TARGET_FILES      ${VK_INCLUDE_PATH}/VKRenderTarget.h
                                ${VK_INCLUDE_PATH}/VKMultiFrameRenderTarget.h
                                ${VK_INCLUDE_PATH}/VKRenderTargetData.h
                                ${VK_INCLUDE_PATH}/VKOffscreenRenderTarget.h
                                ${VK_INCLUDE_PATH}/VKRenderTargetSwapchain.h
                                ${VK_INCLUDE_PATH}/UploadLaneProvider.h
                                ${VK_INCLUDE_PATH}/VKRenderAttachmentInfo.h
                                VKRenderTarget.cpp
                                VKMultiFrameRenderTarget.cpp
                                VKRenderTargetData.cpp
                                VKSwapchainRenderTarget.cpp)

SOURCE_GROUP("RenderTarget" FILES ${VK_RENDER_TARGET_FILES})

# --- 10. Swapchain ---
SET(VK_SWAPCHAIN_FILES          ${VK_INCLUDE_PATH}/VKSwapchain.h
                                VKSwapchain.cpp)

SOURCE_GROUP("Swapchain" FILES ${VK_SWAPCHAIN_FILES})

# --- 11. Command Buffer ---
SET(VK_COMMAND_BUFFER_FILES     ${VK_INCLUDE_PATH}/CommandBuffer.h
                                VKCommandBuffer.cpp
                                VKCommandBufferRender.cpp)

SOURCE_GROUP("CommandBuffer" FILES ${VK_COMMAND_BUFFER_FILES})

# --- 12. Synchronization ---
SET(VK_SYNC_FILES               ${VK_INCLUDE_PATH}/VKSemaphore.h
                                ${VK_INCLUDE_PATH}/SyncObjectLedger.h
                                ${VK_INCLUDE_PATH}/VKFence.h
                                ${VK_INCLUDE_PATH}/Queue.h
                                ${VK_INCLUDE_PATH}/VKSubmissionToken.h
                                ${VK_INCLUDE_PATH}/VKSubmitResult.h
                                ${VK_INCLUDE_PATH}/VKSubmissionTracker.h
                                ${VK_INCLUDE_PATH}/VKFrameSubmission.h
                                ${VK_INCLUDE_PATH}/VKResourceUseSet.h
                                ${VK_INCLUDE_PATH}/ResourceVersionGroup.h
                                ${VK_INCLUDE_PATH}/ResourceVersionAuthority.h
                                ${VK_INCLUDE_PATH}/VKSubmissionFaults.h
                                ${VK_INCLUDE_PATH}/VKDeviceClose.h
                                VKSemaphore.cpp
                                SyncObjectLedger.cpp
                                VKFence.cpp
                                VKQueue.cpp
                                VKSubmissionTracker.cpp
                                VKFrameSubmission.cpp
                                VKResourceUseSet.cpp
                                ResourceUseIndex.cpp
                                VKSubmissionFaults.cpp
                                VKDeviceClose.cpp)

SOURCE_GROUP("Synchronization" FILES ${VK_SYNC_FILES})

# ── 设备无关的用途证据核心（快速测试边界）──────────────────────────────────
# 下面三个实现只做状态机/索引/证据汇合：不调用任何 vk* API，也不持有 VkDevice。
# 抽成独立静态库后，针对性用例只需链接它 + CMCore，修改这部分状态机时不必重建
# 并重新链接 SceneGraph / ECS / WorldAssembly 整条链。
# 头文件仍留在 ${VK_SYNC_FILES}（仅供 IDE 视图），实现文件已从该清单移除。
SET(VK_USE_EVIDENCE_CORE_FILES  VKFrameSubmission.cpp
                                VKResourceUseSet.cpp
                                ResourceUseIndex.cpp)

list(REMOVE_ITEM VK_SYNC_FILES ${VK_USE_EVIDENCE_CORE_FILES})

add_cm_library(ULRE.Render.Vulkan.UseEvidenceCore "ULRE" ${VK_INCLUDE_PATH}
                                ${VK_USE_EVIDENCE_CORE_FILES})
# 核心实现与公有头中的内联路径使用 Vulkan/ECSCore logger；独立链接核心的纯 CPU 测试也需解析。
target_link_libraries(ULRE.Render.Vulkan.UseEvidenceCore PUBLIC ULRE.Debug)

# --- 13. Buffer Operations (Device Level) ---
SET(VK_BUFFER_OPS_FILES         VKDeviceMemory.cpp
                                VKDeviceSampler.cpp
                                VKBindlessTextureManager.cpp)
SOURCE_GROUP("BufferOperations" FILES ${VK_BUFFER_OPS_FILES})

SET(GEOMETRY_VERTEX_DATA_FILES  ${VK_INCLUDE_PATH}/VertexAttribDataAccess.h
                                ${VK_INCLUDE_PATH}/GeometryBufferAllocator.h
                                ${COMMON_INCLUDE_PATH}/VertexAttribDef.h
                                VertexAttrib.cpp)

SOURCE_GROUP("VertexData" FILES ${GEOMETRY_VERTEX_DATA_FILES})

# --- 14. High-level Headers (SceneGraph/ECS 仍使用，但头文件在 vk 目录) ---
SET(VK_HIGH_LEVEL_HEADERS       ${VK_INCLUDE_PATH}/VKShaderProgram.h)

SOURCE_GROUP("HighLevelHeaders" FILES ${VK_HIGH_LEVEL_HEADERS})

# --- 15. Texture / RenderTarget Readback (GPU → CPU) ---
SET(VK_TEXTURE_READBACK_FILES   ${VK_INCLUDE_PATH}/VKTextureReadback.h
                                VKTextureReadback.cpp
                                ReadbackRetirement.h)

SOURCE_GROUP("TextureReadback" FILES ${VK_TEXTURE_READBACK_FILES})

# --- 16. Buffer Readback & Dump (GPU → CPU) ---
SET(VK_BUFFER_READBACK_FILES    ${VK_INCLUDE_PATH}/VKBufferReadback.h
                                VKBufferReadback.cpp)

SOURCE_GROUP("BufferReadback" FILES ${VK_BUFFER_READBACK_FILES})

# --- 17. GPU Query Profiler (timestamp / pipeline statistics) ---
SET(VK_QUERY_PROFILER_FILES     ${VK_INCLUDE_PATH}/VKQueryProfiler.h
                                VKQueryProfiler.cpp)

SOURCE_GROUP("QueryProfiler" FILES ${VK_QUERY_PROFILER_FILES})
if(NOT ULRE_ENABLE_PROFILING)
    set(VK_QUERY_PROFILER_FILES)
endif()

# --- 18. Render diagnostics (health ledger / frame debugger) ---
SET(VK_RENDER_DIAGNOSTICS_FILES ${VK_INCLUDE_PATH}/RenderHealthLedger.h
                                RenderHealthLedger.cpp
                                ${VK_INCLUDE_PATH}/FrameDebugger.h
                                FrameDebugger.cpp)

SOURCE_GROUP("RenderDiagnostics" FILES ${VK_RENDER_DIAGNOSTICS_FILES})
if(NOT ULRE_ENABLE_DEBUG_BRIDGE)
    set(VK_RENDER_DIAGNOSTICS_FILES)
endif()

# --- 18.0 Synchronization trace (bounded record of submitted barriers) ---
SET(VK_SYNC_TRACE_FILES        ${VK_INCLUDE_PATH}/VKSyncTrace.h
                                VKSyncTrace.cpp)

SOURCE_GROUP("SyncTrace" FILES ${VK_SYNC_TRACE_FILES})
if(NOT ULRE_ENABLE_DEBUG_BRIDGE)
    set(VK_SYNC_TRACE_FILES)
endif()

# --- 18.0.1 Sync planning (pure CPU: identity, ranges, dependency frontier) ---
SET(VK_SYNC_PLAN_FILES         ${VK_INCLUDE_PATH}/SyncResourceRegistry.h
                                SyncResourceRegistry.cpp
                                ${VK_INCLUDE_PATH}/SyncPlan.h
                                SyncPlan.cpp
                                ${VK_INCLUDE_PATH}/SyncShadowContrast.h
                                SyncShadowContrast.cpp)

SOURCE_GROUP("SyncPlan" FILES ${VK_SYNC_PLAN_FILES})
if(NOT ULRE_ENABLE_DEBUG_BRIDGE)
    list(REMOVE_ITEM VK_SYNC_PLAN_FILES
        ${VK_INCLUDE_PATH}/SyncShadowContrast.h
        SyncShadowContrast.cpp)
endif()

# --- 18.1 Debug Bridge support (diagnostic queues; ECS-facing server lives in Render.DebugBridge) ---
SET(VK_DEBUG_BRIDGE_FILES       ${VK_INCLUDE_PATH}/ResourceTelemetryJson.h
                                ResourceTelemetryJson.cpp
                                DebugBridgeProtocol.h
                                DebugBridgeJson.h
                                ${VK_INCLUDE_PATH}/DebugCaptureQueue.h
                                DebugCaptureQueue.cpp
                                ${VK_INCLUDE_PATH}/DebugSnapshotQueue.h
                                DebugSnapshotQueue.cpp
                                ${VK_INCLUDE_PATH}/DebugSnapshotGPU.h
                                DebugSnapshotGPU.cpp)

SOURCE_GROUP("DebugBridge" FILES ${VK_DEBUG_BRIDGE_FILES})
if(NOT ULRE_ENABLE_DEBUG_BRIDGE)
    set(VK_DEBUG_BRIDGE_FILES)
endif()

# --- 18.2 DebugView state (independent of the Bridge) ---
SET(VK_DEBUG_VIEW_FILES         ${VK_INCLUDE_PATH}/DebugViewState.h
                                DebugViewState.cpp)

SOURCE_GROUP("DebugView" FILES ${VK_DEBUG_VIEW_FILES})

# --- 18.3 Debug bridge integration hooks (backend side, no ECS dependency) ---
SET(VK_DEBUG_HOOK_FILES         ${VK_INCLUDE_PATH}/DebugBridgeHook.h
                                VKDebugBridgeHook.cpp
                                ${VK_INCLUDE_PATH}/DebugProfileStore.h
                                VKDebugProfileStore.cpp)

SOURCE_GROUP("DebugHooks" FILES ${VK_DEBUG_HOOK_FILES})
if(NOT ULRE_ENABLE_DEBUG_VIEW)
    set(VK_DEBUG_VIEW_FILES)
endif()

# ============================================================================
# Combine all Vulkan files
# ============================================================================

SET(VULKAN_ALL_FILES    ${VK_DEVICE_INSTANCE_FILES}
                        ${VK_CORE_FILES}
                        ${VK_DEVICE_PHYSICAL_FILES}
                        ${VK_DEVICE_LOGICAL_FILES}
                        ${VK_DEVICE_DEBUG_FILES}
                        ${VK_BUFFER_FILES}
                        ${VK_VERTEX_INPUT_FILES}
                        ${VK_PIPELINE_FILES}
                        ${VK_SHADER_FILES}
                        ${VK_IMAGE_FILES}
                        ${VK_TEXTURE_DEVICE_FILES}
                        ${VK_RENDER_PASS_FILES}
                        ${VK_RENDER_TARGET_FILES}
                        ${VK_SWAPCHAIN_FILES}
                        ${VK_COMMAND_BUFFER_FILES}
                        ${VK_SYNC_FILES}
                        ${VK_BUFFER_OPS_FILES}
                        ${VULKAN_RENDER_DEVICE_SOURCE}
                        ${GEOMETRY_VERTEX_DATA_FILES}
                        ${VK_HIGH_LEVEL_HEADERS}
                        ${VK_TEXTURE_READBACK_FILES}
                        ${VK_BUFFER_READBACK_FILES}
                        ${VK_QUERY_PROFILER_FILES}
                        ${VK_RENDER_DIAGNOSTICS_FILES}
                        ${VK_SYNC_TRACE_FILES}
                        ${VK_SYNC_PLAN_FILES}
                        ${VK_DEBUG_BRIDGE_FILES}
                        ${VK_DEBUG_VIEW_FILES}
                        ${VK_DEBUG_HOOK_FILES})

# ============================================================================
# Build Library
# ============================================================================

add_cm_library(ULRE.Render.Vulkan "ULRE"   ${VK_INCLUDE_PATH}
                                    ${VULKAN_ALL_FILES}
                                    ${VK_DEVICE_PLATFORM_FILES}
)

if(TARGET Vulkan::Vulkan)
    target_link_libraries(ULRE.Render.Vulkan PUBLIC Vulkan::Vulkan ULRE.Debug ULRE.Render.Contracts)
elseif(WIN32)
    target_link_libraries(ULRE.Render.Vulkan PUBLIC vulkan-1 ULRE.Debug ULRE.Render.Contracts)
endif()

# 用途证据核心（设备无关状态机）作为 Vulkan 后端的一部分交付；PUBLIC 让所有既有
# 消费者（SceneGraph/ECS/测试）继续通过 ULRE.Render.Vulkan 取得这些符号。
target_link_libraries(ULRE.Render.Vulkan PUBLIC ULRE.Render.Vulkan.UseEvidenceCore)

target_link_libraries(ULRE.Render.Vulkan PUBLIC ULRE.ShaderRuntimeContract)

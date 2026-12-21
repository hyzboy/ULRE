#pragma once

#include <hgl/ecs/core/system/SystemSchedule.h>

namespace hgl::ecs
{
    /**
     * Rendering phases. Numeric values are part of the engine's ordering contract and must stay
     * stable; they map to generic schedule order numbers in the render domain.
     */
    enum class ExecutionPhase
    {
        TickInput,              // user input
        TickPhysics,            // physics simulation & transform sync
        TickTransform,          // transforms, bounds, visibility
        TickCamera,             // camera matrices
        TickPostCamera,         // facing-policy transforms

        RenderSwapchainNextImage,   // acquire swapchain image
        RenderPreBeginFrame,        // per-frame env / viewport sync

        RenderCollect,          // collect / cull visible components
        RenderBatch,            // build batches, write VertexAttribBuffers
        RenderBufferCommit,     // finalize staged CPU writes
        RenderBufferUpload,     // GPU transfer
        RenderFrameSync,        // sync frame UBOs/descriptors after upload

        RenderDrawSubmit,       // record scene draw commands
        RenderDebug,            // no-depth overlay draw
        RenderUI2D,             // 2D UI sprites + regular HUD text
        RenderOverlay,          // final full-screen overlay text

        RenderStat,             // stats systems
        RenderSubmit            // present to swapchain
    };

    /// Rendering layer domain key (distinct from Core's default tick domain).
    inline constexpr SystemDomainKey kRenderSystemDomain{1};

    static_assert(static_cast<int32_t>(ExecutionPhase::TickInput) == kCoreSystemOrderInput,
                  "ExecutionPhase::TickInput must stay aligned with Core default-domain order");
    static_assert(static_cast<int32_t>(ExecutionPhase::TickPhysics) == kCoreSystemOrderPhysics,
                  "ExecutionPhase::TickPhysics must stay aligned with Core default-domain order");
    static_assert(static_cast<int32_t>(ExecutionPhase::TickTransform) == kCoreSystemOrderTransform,
                  "ExecutionPhase::TickTransform must stay aligned with Core default-domain order");

    inline SystemSchedule MakeSystemSchedule(const ExecutionPhase phase) noexcept
    {
        const bool is_render =
            static_cast<int>(phase) >= static_cast<int>(ExecutionPhase::RenderSwapchainNextImage);
        return SystemSchedule{
            is_render ? kRenderSystemDomain : kDefaultSystemDomain,
            static_cast<int32_t>(phase),
            SystemGroupKey{}};
    }
}

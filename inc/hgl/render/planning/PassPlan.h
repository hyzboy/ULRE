#pragma once

#include <hgl/type/ValueArray.h>

#include <cstdint>

namespace hgl::render::planning
{
    struct RenderPassSlice
    {
        int32_t start_phase = 0;
        int32_t end_phase = 0;
    };

    struct RenderPassPlan
    {
        ValueArray<RenderPassSlice> slices;
    };

    // ExecutionPhase numeric contract is checked by the ECS execution adapter.
    inline constexpr int32_t kPhaseRenderDrawSubmit = 12;
    inline constexpr int32_t kPhaseRenderDebug = 13;
    inline constexpr int32_t kPhaseRenderUI2D = 14;
    inline constexpr int32_t kPhaseRenderOverlay = 15;
    inline constexpr int32_t kPhaseRenderStat = 16;

    /// Device-independent fixed pass segmentation. Each slice owns one phase so
    /// every system executes exactly once per frame.
    inline RenderPassPlan BuildFixedRenderPassPlan()
    {
        RenderPassPlan plan;
        plan.slices.Add(RenderPassSlice{kPhaseRenderDrawSubmit, kPhaseRenderDrawSubmit});
        plan.slices.Add(RenderPassSlice{kPhaseRenderDebug, kPhaseRenderDebug});
        plan.slices.Add(RenderPassSlice{kPhaseRenderUI2D, kPhaseRenderUI2D});
        plan.slices.Add(RenderPassSlice{kPhaseRenderOverlay, kPhaseRenderOverlay});
        plan.slices.Add(RenderPassSlice{kPhaseRenderStat, kPhaseRenderStat});
        return plan;
    }
}//namespace hgl::render::planning

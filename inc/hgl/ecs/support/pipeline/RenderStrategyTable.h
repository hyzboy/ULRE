#pragma once

#include <hgl/render/planning/RenderStrategyTable.h>
#include <hgl/ecs/support/storage/ComponentTypeTable.h>

namespace hgl::ecs
{
    /// Convert a complete ECS component mask (after ECS implication closure) to the
    /// planning-owned slot mask. ComponentType numbering is not a planning contract.
    inline constexpr uint32_t ConvertEcsComponentMaskToPlanningMask(
        const uint32_t component_mask) noexcept
    {
        const uint32_t expanded = ExpandComponentImplies(component_mask);
        uint32_t planning_mask = 0;

        if ((expanded & ComponentTypeBit(ComponentType::Geometry)) != 0u)
            planning_mask |= RenderPlanningSlotBit(RenderPlanningSlot::Geometry);
        if ((expanded & ComponentTypeBit(ComponentType::MaterialRuntime)) != 0u)
            planning_mask |= RenderPlanningSlotBit(RenderPlanningSlot::MaterialRuntime);
        if ((expanded & ComponentTypeBit(ComponentType::GPUModelRef)) != 0u)
            planning_mask |= RenderPlanningSlotBit(RenderPlanningSlot::GPUModelRef);
        if ((expanded & ComponentTypeBit(ComponentType::GPUInstancedModelBatch)) != 0u)
            planning_mask |= RenderPlanningSlotBit(RenderPlanningSlot::GPUInstancedModelBatch);

        return planning_mask;
    }
}

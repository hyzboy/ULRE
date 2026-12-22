#pragma once

#include <hgl/render/planning/RenderStrategyTable.h>
#include <hgl/ecs/support/storage/ComponentTypeTable.h>

static_assert(hgl::ecs::ComponentTypeBit(hgl::ecs::ComponentType::Geometry)
              == hgl::ecs::RenderPlanningSlotBit(hgl::ecs::RenderPlanningSlot::Geometry),
              "component slot parity: Geometry");
static_assert(hgl::ecs::ComponentTypeBit(hgl::ecs::ComponentType::MaterialRuntime)
              == hgl::ecs::RenderPlanningSlotBit(hgl::ecs::RenderPlanningSlot::MaterialRuntime),
              "component slot parity: MaterialRuntime");
static_assert(hgl::ecs::ComponentTypeBit(hgl::ecs::ComponentType::GPUModelRef)
              == hgl::ecs::RenderPlanningSlotBit(hgl::ecs::RenderPlanningSlot::GPUModelRef),
              "component slot parity: GPUModelRef");
static_assert(hgl::ecs::ComponentTypeBit(hgl::ecs::ComponentType::GPUInstancedModelBatch)
              == hgl::ecs::RenderPlanningSlotBit(hgl::ecs::RenderPlanningSlot::GPUInstancedModelBatch),
              "component slot parity: GPUInstancedModelBatch");

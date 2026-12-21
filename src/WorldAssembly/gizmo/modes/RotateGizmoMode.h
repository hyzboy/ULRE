#pragma once

#include <memory>
#include <hgl/render/vulkan/VkFwd.h>
#include <hgl/ecs/core/entity/EntityHandle.h>
#include <vector>
#include "GizmoModeRuntime.h"

namespace hgl::ecs
{
class ECSContext;
class Entity;
class InputSystem;
} // namespace hgl::ecs

namespace hgl::world
{


// Owns all visual + drag state for the Rotate gizmo mode.
// No method here takes GizmoECS* — all dependencies pass through explicit parameters.
class RotateGizmoMode
{
public:
    // ─── Visual entities (owned, not in GizmoECS) ─────────────────────────
    hgl::ecs::Entity                                    *entity        = nullptr;
    std::vector<GizmoVisualPrimitive>                    primitives;

    // Extra transform handle for the white view-facing ring.
    hgl::ecs::TransformAccessor                        aux_transform;

    // ─── Hover state ──────────────────────────────────────────────────────
    int hovered_index = -1;

    // ─── Full drag state ──────────────────────────────────────────────────
    GizmoDragState drag;

    // ─── Lifecycle ────────────────────────────────────────────────────────
    void BuildVisual(hgl::ecs::ECSContext *world,
                     hgl::ecs::Entity *parent,
                     std::vector<hgl::ecs::EntityID> &entity_ids);

    void DestroyVisual();
    void SetVisible(bool visible);

    // ─── Per-frame update ─────────────────────────────────────────────────
    void UpdateHover(const GizmoFrameInput &input,
                     const hgl::ecs::TransformAccessor &root_transform);

    // ─── Drag lifecycle ───────────────────────────────────────────────────
    bool TryBeginDrag(const GizmoFrameInput &input,
                      const GizmoPrevTransform &prev,
                      GizmoMode current_mode,
                      bool root_visible);

    void ApplyDrag(const GizmoFrameInput &input,
                   const hgl::ecs::TransformAccessor &root_transform);

    void EndDrag();
    void RecoverIfOrphaned(bool left_down);

    bool IsDragging() const { return drag.active; }
};

} // namespace hgl::world

#pragma once

#include<hgl/world/WorldIncludes.h>

#include<hgl/world/assembly/gizmo/GizmoTypes.h>
#include <hgl/render/vulkan/VkFwd.h>
#include<hgl/render/vulkan/VK.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/graph/CameraInfo.h>
#include<hgl/scene/ubo/ViewportInfo.h>
#include<hgl/ecs/core/system/System.h>
#include<memory>

namespace hgl::render
{
struct ViewportInfo;
}

namespace hgl
{
    namespace ecs
    {
        class ECSContext;
        class World;
        class Entity;
        class InputSystem;
        class CameraSystem;
        class EnvironmentSystem;
    }
}

namespace hgl::world{

// 统一 Gizmo 世界（推荐使用）

}//namespace hgl::world

/// ============= Unified Gizmo Interface (Recommended for external users) =============
/// 外部开发者建议只使用以下 Unified/System API。
/// Move/Rotate/Scale 与资源层细节已转入内部头（GizmoInternal.h）。

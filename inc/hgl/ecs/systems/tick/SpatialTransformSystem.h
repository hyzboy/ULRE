#pragma once

#include <hgl/ecs/core/system/System.h>
#include <hgl/ecs/support/spatial/WorldSpatialState.h>
#include <hgl/ecs/support/spatial/ISpatialStateAware.h>

namespace hgl::ecs
{
    /**
     * SpatialTransformSystem
     *
     * 纯 CPU 变换更新系统（位于 ULRE.ECS.Core，零 Vulkan / 渲染依赖）。
     * 在默认 Tick 调度域驱动 WorldSpatialState::UpdateTransforms()，
     * 供无头 Gameplay 世界直接计算父子层级与世界矩阵。
     */
    class SpatialTransformSystem : public System, public ISpatialStateAware
    {
    private:
        WorldSpatialState *spatial_state = nullptr;

    public:
        explicit SpatialTransformSystem(WorldSpatialState *spatial = nullptr,
                                        const AnsiString &name = "SpatialTransformSystem");
        ~SpatialTransformSystem() override = default;

        void SetSpatialState(WorldSpatialState *s) override { spatial_state = s; }
        WorldSpatialState *GetSpatialState() const override { return spatial_state; }

        void Update(float deltaTime) override;
    };
}

#pragma once

namespace hgl::ecs
{
    class WorldSpatialState;

    /// Minimal injection contract for systems that operate on a world's CPU spatial state.
    class ISpatialStateAware
    {
    public:
        virtual ~ISpatialStateAware() = default;

        virtual WorldSpatialState *GetSpatialState() const = 0;
        virtual void SetSpatialState(WorldSpatialState *state) = 0;
    };
}

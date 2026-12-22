#pragma once

#include <cstdint>

namespace hgl::ecs
{
    class WorldSpatialState;
    class WorldRenderData;
    class WorldRenderRunner;

    /// Read-only spatial facet exposed by a single synchronized world handoff.
    class WorldSpatialReadAccess
    {
        const WorldSpatialState *state_ = nullptr;

    public:
        constexpr WorldSpatialReadAccess() noexcept = default;
        explicit constexpr WorldSpatialReadAccess(const WorldSpatialState *state) noexcept
            : state_(state) {}

        explicit constexpr operator bool() const noexcept { return state_ != nullptr; }
        constexpr const WorldSpatialState *Get() const noexcept { return state_; }
        constexpr const WorldSpatialState &operator*() const noexcept { return *state_; }
        constexpr const WorldSpatialState *operator->() const noexcept { return state_; }
    };

    /// Read-only CPU render-data facet exposed by a single synchronized world handoff.
    class WorldRenderDataReadAccess
    {
        const WorldRenderData *data_ = nullptr;

    public:
        constexpr WorldRenderDataReadAccess() noexcept = default;
        explicit constexpr WorldRenderDataReadAccess(const WorldRenderData *data) noexcept
            : data_(data) {}

        explicit constexpr operator bool() const noexcept { return data_ != nullptr; }
        constexpr const WorldRenderData *Get() const noexcept { return data_; }
        constexpr const WorldRenderData &operator*() const noexcept { return *data_; }
        constexpr const WorldRenderData *operator->() const noexcept { return data_; }
    };

    /// Read-only execution facet exposed by a single synchronized world handoff.
    class WorldRenderRunnerReadAccess
    {
        const WorldRenderRunner *runner_ = nullptr;

    public:
        constexpr WorldRenderRunnerReadAccess() noexcept = default;
        explicit constexpr WorldRenderRunnerReadAccess(const WorldRenderRunner *runner) noexcept
            : runner_(runner) {}

        explicit constexpr operator bool() const noexcept { return runner_ != nullptr; }
        constexpr const WorldRenderRunner *Get() const noexcept { return runner_; }
        constexpr const WorldRenderRunner &operator*() const noexcept { return *runner_; }
        constexpr const WorldRenderRunner *operator->() const noexcept { return runner_; }
    };

    /// One publication of the world's existing read-only facets. It owns no world
    /// state and remains invalid when the world is stopping or closed.
    class WorldRenderSyncHandoff
    {
        uint64_t sequence_ = 0u;
        WorldSpatialReadAccess spatial_{};
        WorldRenderDataReadAccess render_data_{};
        WorldRenderRunnerReadAccess runner_{};

    public:
        constexpr WorldRenderSyncHandoff() noexcept = default;
        WorldRenderSyncHandoff(uint64_t sequence,
                               const WorldSpatialState *spatial,
                               const WorldRenderData *render_data,
                               const WorldRenderRunner *runner) noexcept
            : sequence_(sequence)
            , spatial_(spatial)
            , render_data_(render_data)
            , runner_(runner) {}

        constexpr bool IsPublished() const noexcept
        {
            return sequence_ != 0u && static_cast<bool>(spatial_)
                && static_cast<bool>(render_data_) && static_cast<bool>(runner_);
        }

        explicit constexpr operator bool() const noexcept { return IsPublished(); }
        constexpr uint64_t Sequence() const noexcept { return sequence_; }
        constexpr WorldSpatialReadAccess Spatial() const noexcept { return spatial_; }
        constexpr WorldRenderDataReadAccess RenderData() const noexcept { return render_data_; }
        constexpr WorldRenderRunnerReadAccess Runner() const noexcept { return runner_; }
    };
}

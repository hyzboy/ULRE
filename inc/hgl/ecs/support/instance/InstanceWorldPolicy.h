#pragma once

#include <hgl/scene/ssbo/InstanceTransform.h>
#include <cstdint>
#include <cmath>

namespace hgl::ecs
{
    /// World-owned instance culling thresholds. Color and shadow are independent
    /// and disabled by default; enabled thresholds must be finite and > 0.
    struct InstanceSmallObjectCullingConfig
    {
        bool color_enabled = false;
        float color_min_projected_pixels = 0.0f;
        bool shadow_enabled = false;
        float shadow_min_shadow_pixels = 0.0f;
    };

    /// World-owned activity counters for instance visibility culling.
    struct InstanceCullingStats
    {
        uint64_t color_passes = 0u;
        uint64_t shadow_passes = 0u;
        uint64_t nodes_visited = 0u;
        uint64_t leaf_instance_tests = 0u;
        uint64_t linear_instance_tests = 0u;
        uint64_t instances_submitted = 0u;
        uint64_t instances_culled = 0u;
        uint64_t hierarchy_builds = 0u;
        uint64_t hierarchy_rebuilds = 0u;
        uint64_t hierarchy_fallbacks = 0u;
    };

    /// World-scoped policy shared by all instance pipelines of one world.
    /// Pipeline instances only read/update this state; replacing a pipeline does
    /// not reset the world's HISM option, thresholds or statistics.
    class InstanceWorldPolicy
    {
    public:
        bool SetSmallObjectCulling(const InstanceSmallObjectCullingConfig &config)
        {
            const auto valid_threshold = [](bool enabled, float value) {
                return !enabled || (std::isfinite(value) && value > 0.0f);
            };
            if (!valid_threshold(config.color_enabled, config.color_min_projected_pixels)
             || !valid_threshold(config.shadow_enabled, config.shadow_min_shadow_pixels))
                return false;
            small_object_culling_ = config;
            return true;
        }

        const InstanceSmallObjectCullingConfig &GetSmallObjectCulling() const
        {
            return small_object_culling_;
        }

        void SetHISMEnabled(bool enabled) { hism_enabled_ = enabled; }
        bool IsHISMEnabled() const { return hism_enabled_; }

        const InstanceCullingStats &GetCullingStats() const { return culling_stats_; }
        InstanceCullingStats &MutableCullingStats() { return culling_stats_; }
        void ResetCullingStats() { culling_stats_ = InstanceCullingStats{}; }

        /// Opaque world-space body shadow eligibility. FixedPixelSize never qualifies.
        static bool SupportsShadowCasting(
            const scene::ssbo::InstanceTransformBatchConfig &config) noexcept
        {
            return config.orientation == scene::ssbo::InstanceOrientationMode::World
                && config.size == scene::ssbo::InstanceSizeMode::World;
        }

        /// View-dependent world-size reference casters need explicit opt-in;
        /// FixedPixelSize never qualifies.
        static bool SupportsReferenceViewShadowCasting(
            const scene::ssbo::InstanceTransformBatchConfig &config) noexcept
        {
            return config.orientation != scene::ssbo::InstanceOrientationMode::World
                && config.size == scene::ssbo::InstanceSizeMode::World;
        }

        /// Conservative projected-size culling only applies to world-sized batches.
        /// FixedPixelSize is screen-space constant and is never projected/culled by size.
        static bool SupportsProjectionCulling(
            const scene::ssbo::InstanceTransformBatchConfig &config) noexcept
        {
            return config.size == scene::ssbo::InstanceSizeMode::World;
        }

    private:
        InstanceSmallObjectCullingConfig small_object_culling_{};
        bool hism_enabled_ = true;
        InstanceCullingStats culling_stats_{};
    };
}

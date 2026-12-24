#pragma once

#include <hgl/ecs/support/spline/SplineBakedSnapshot.h>
#include <hgl/scene/ssbo/SplineBatchRows.h>
#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/vulkan/buffer/SharedRangeLeaseManager.h>
#include <hgl/type/ValueArray.h>

namespace hgl::scene { class GraphicsContext; }

namespace hgl::ecs
{
    /// Internal candidate for the new Spline batch ABI (sc-sbind). It owns the
    /// published logical range leases but is never exposed to production consumers
    /// before the sc-sjoin/sc-shader switch.
    struct SplineRenderCandidate
    {
        bool valid = false;
        hgl::scene::ssbo::SplineBatchLayoutError error =
            hgl::scene::ssbo::SplineBatchLayoutError::Ok;
        uint32_t instance_count = 0u;
        uint32_t unique_curve_count = 0u;
        uint32_t total_section_count = 0u;
        hgl::scene::ssbo::SplineBatchHeader header{};
        hgl::ValueArray<hgl::scene::ssbo::SplineBatchInstanceRow> instance_rows;
        hgl::ValueArray<uint8_t> batch_bytes;
        hgl::render::vulkan::SharedRangeLease curve_lease;
        hgl::render::vulkan::SharedRangeLease section_lease;
    };

    /// Build one batch candidate from an immutable world-local cache view.
    /// Curves are deduplicated by immutable local snapshot identity; every
    /// instance references the shared curve row. The instance table uses the
    /// frozen sc-sabi header + row layout. All allocations are rolled back on
    /// any validation/allocation/write failure before publication.
    bool BuildSplineRenderCandidate(hgl::render::vulkan::SharedRangeLeaseManager *leases,
                                    hgl::render::vulkan::ArenaRangePool *curve_pool,
                                    hgl::render::vulkan::ArenaRangePool *section_pool,
                                    const SplineLocalCacheSnapshot &snapshot,
                                    SplineRenderCandidate &out,
                                    const char **out_reason = nullptr);

    /// Convenience overload using the device-shared Spline double pools from GraphicsContext.
    bool BuildSplineRenderCandidate(hgl::scene::GraphicsContext *graphics,
                                    const SplineLocalCacheSnapshot &snapshot,
                                    SplineRenderCandidate &out,
                                    const char **out_reason = nullptr);

    /// Roll back unpublished candidates or close admission on a published one.
    /// Never touches shared owners or production commands.
    bool AbortSplineRenderCandidate(hgl::render::vulkan::SharedRangeLeaseManager *leases,
                                    SplineRenderCandidate &candidate,
                                    const char **out_reason = nullptr);
}

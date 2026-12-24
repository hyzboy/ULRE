#pragma once

#include <hgl/ecs/support/spline/SplineBakedSnapshot.h>
#include <hgl/ecs/support/spline/SplineCurveResidency.h>
#include <hgl/scene/ssbo/SplineBatchRows.h>
#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/vulkan/buffer/SharedRangeLeaseManager.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/Smart.h>
#include <hgl/type/ValueArray.h>

namespace hgl::scene { class GraphicsContext; }

namespace hgl::ecs
{
    /// Internal candidate for the new Spline batch ABI. It holds strong references
    /// to world-resident curves (world-scoped dedupe; device-shared physical pools)
    /// and is never exposed to production consumers before sc-sjoin/sc-shader.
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
        hgl::ManagedArray<hgl::SharedPtr<SplineCurveResident>> residents;
    };

    /// Build one batch candidate through a world-scoped residency table.
    /// Curves are deduplicated by immutable local snapshot identity across single,
    /// instanced and separate batches of the same world; a curve is packed once.
    bool BuildSplineRenderCandidate(SplineCurveResidency &residency,
                                    const SplineLocalCacheSnapshot &snapshot,
                                    SplineRenderCandidate &out,
                                    const char **out_reason = nullptr);

    /// Explicit device-resource overload for isolated fixtures. Each call owns a
    /// transient residency table; cross-batch sharing uses the overload above.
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

    /// Release only this candidate's strong references. Shared curves stay resident
    /// while other holders remain; the last holder closes range admission and lets
    /// the device proof ledger reclaim rows after convergence.
    bool AbortSplineRenderCandidate(hgl::render::vulkan::SharedRangeLeaseManager *leases,
                                    SplineRenderCandidate &candidate,
                                    const char **out_reason = nullptr);
}

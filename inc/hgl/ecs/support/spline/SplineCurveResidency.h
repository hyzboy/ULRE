#pragma once

#include <hgl/ecs/support/spline/SplineBakedSnapshot.h>
#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/vulkan/buffer/SharedRangeLeaseManager.h>
#include <hgl/type/Smart.h>
#include <hgl/type/UnorderedMap.h>

namespace hgl::ecs
{
    /// One immutable world-local curve resident in the device-shared double pools.
    /// The entry owns one curve row lease and one contiguous section row lease.
    struct SplineCurveResident
    {
        const SplineLocalCurveSnapshot *curve = nullptr;
        uint32_t section_count = 0u;
        hgl::render::vulkan::SharedRangeLease curve_lease;
        hgl::render::vulkan::SharedRangeLease section_lease;

        bool IsValid() const
        {
            return curve && curve_lease.IsValid() && section_lease.IsValid()
                && section_count != 0u && section_lease.count == section_count;
        }
        uint32_t CurveRow() const { return curve_lease.first; }
        uint32_t SectionFirstRow() const { return section_lease.first; }
    };

    /// World-scoped residency table for a device-shared double pool.
    /// The table only keeps weak references: candidates hold the strong references.
    /// Entries are deduplicated by immutable local-snapshot identity, not by model
    /// instance or batch. A second world must own a separate table.
    class SplineCurveResidency final
    {
    public:
        SplineCurveResidency() = default;
        SplineCurveResidency(const SplineCurveResidency &) = delete;
        SplineCurveResidency &operator=(const SplineCurveResidency &) = delete;

        bool Init(hgl::render::vulkan::SharedRangeLeaseManager *leases,
                  hgl::render::vulkan::ArenaRangePool *curve_pool,
                  hgl::render::vulkan::ArenaRangePool *section_pool);
        bool IsFor(hgl::render::vulkan::SharedRangeLeaseManager *leases,
                   hgl::render::vulkan::ArenaRangePool *curve_pool,
                   hgl::render::vulkan::ArenaRangePool *section_pool) const;
        bool IsReady() const;

        /// Returns an existing strong reference or allocates, writes and publishes
        /// a new immutable pair of ranges. Failure never leaves a partial entry live.
        bool Acquire(const SplineLocalCurveSnapshot &curve,
                     hgl::SharedPtr<SplineCurveResident> &out,
                     bool *out_created = nullptr,
                     const char **out_reason = nullptr);

        hgl::SharedPtr<SplineCurveResident> FindExisting(
            const SplineLocalCurveSnapshot &curve) const;

        bool CheckCapacity(uint32_t curve_rows,
                           uint32_t section_rows,
                           const char **out_reason = nullptr) const;

        /// Removes expired weak entries so continuously edited curves do not keep
        /// old table keys forever.
        void PruneExpired();

        uint32_t GetLiveEntryCount() const;
        uint32_t GetTrackedEntryCount() const { return static_cast<uint32_t>(entries_.GetCount()); }

    private:
        hgl::render::vulkan::SharedRangeLeaseManager *leases_ = nullptr;
        hgl::render::vulkan::ArenaRangePool *curve_pool_ = nullptr;
        hgl::render::vulkan::ArenaRangePool *section_pool_ = nullptr;
        hgl::UnorderedMap<const SplineLocalCurveSnapshot *,
                          hgl::WeakPtr<SplineCurveResident>> entries_;
    };
}

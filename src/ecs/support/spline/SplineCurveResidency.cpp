#include <hgl/ecs/support/spline/SplineCurveResidency.h>
#include <hgl/scene/ssbo/SplineBatchRows.h>
#include <hgl/type/ValueArray.h>
#include <cmath>
#include <cstring>

namespace hgl::ecs
{
    namespace
    {
        bool SectionIsFinite(const hgl::curve::SplineMeshSection &s)
        {
            const float values[] = {
                s.start_position.x, s.start_position.y, s.start_position.z,
                s.end_position.x, s.end_position.y, s.end_position.z,
                s.start_tangent.x, s.start_tangent.y, s.start_tangent.z,
                s.end_tangent.x, s.end_tangent.y, s.end_tangent.z,
                s.start_normal.x, s.start_normal.y, s.start_normal.z,
                s.end_normal.x, s.end_normal.y, s.end_normal.z,
                s.start_binormal.x, s.start_binormal.y, s.start_binormal.z,
                s.end_binormal.x, s.end_binormal.y, s.end_binormal.z,
                s.start_scale.x, s.start_scale.y, s.start_scale.z,
                s.end_scale.x, s.end_scale.y, s.end_scale.z,
                s.start_width, s.end_width
            };
            for (const float value : values)
                if (!std::isfinite(value))
                    return false;
            return true;
        }

        void PackSectionRow(const hgl::curve::SplineMeshSection &src,
                            hgl::scene::ssbo::SplineSectionRow &dst)
        {
            dst = hgl::scene::ssbo::SplineSectionRow{};
            for (int i = 0; i < 3; ++i)
            {
                dst.start_position[i] = (&src.start_position.x)[i];
                dst.end_position[i] = (&src.end_position.x)[i];
                dst.start_tangent[i] = (&src.start_tangent.x)[i];
                dst.end_tangent[i] = (&src.end_tangent.x)[i];
                dst.start_normal[i] = (&src.start_normal.x)[i];
                dst.end_normal[i] = (&src.end_normal.x)[i];
                dst.start_binormal[i] = (&src.start_binormal.x)[i];
                dst.end_binormal[i] = (&src.end_binormal.x)[i];
                dst.start_scale[i] = (&src.start_scale.x)[i];
                dst.end_scale[i] = (&src.end_scale.x)[i];
            }
            dst.start_width = src.start_width;
            dst.end_width = src.end_width;
        }
    }

    bool SplineCurveResidency::Init(hgl::render::vulkan::SharedRangeLeaseManager *leases,
                                    hgl::render::vulkan::ArenaRangePool *curve_pool,
                                    hgl::render::vulkan::ArenaRangePool *section_pool)
    {
        if (!leases || !curve_pool || !section_pool
            || !leases->IsReady() || !curve_pool->IsReady() || !section_pool->IsReady()
            || !curve_pool->MatchesRowSize<hgl::scene::ssbo::SplineCurveRow>()
            || !section_pool->MatchesRowSize<hgl::scene::ssbo::SplineSectionRow>())
            return false;
        if (leases_ || curve_pool_ || section_pool_)
            return IsFor(leases, curve_pool, section_pool);
        leases_ = leases;
        curve_pool_ = curve_pool;
        section_pool_ = section_pool;
        return true;
    }

    bool SplineCurveResidency::IsFor(hgl::render::vulkan::SharedRangeLeaseManager *leases,
                                     hgl::render::vulkan::ArenaRangePool *curve_pool,
                                     hgl::render::vulkan::ArenaRangePool *section_pool) const
    {
        return leases_ == leases && curve_pool_ == curve_pool && section_pool_ == section_pool;
    }

    bool SplineCurveResidency::IsReady() const
    {
        return leases_ && curve_pool_ && section_pool_
            && leases_->IsReady() && curve_pool_->IsReady() && section_pool_->IsReady();
    }

    hgl::SharedPtr<SplineCurveResident> SplineCurveResidency::FindExisting(
        const SplineLocalCurveSnapshot &curve) const
    {
        if (const hgl::WeakPtr<SplineCurveResident> *weak = entries_.GetValuePointer(&curve))
            return weak->lock();
        return hgl::SharedPtr<SplineCurveResident>();
    }

    bool SplineCurveResidency::CheckCapacity(const uint32_t curve_rows,
                                             const uint32_t section_rows,
                                             const char **out_reason) const
    {
        if (out_reason) *out_reason = "ok";
        if (!IsReady())
        {
            if (out_reason) *out_reason = "residency-not-ready";
            return false;
        }
        if (curve_rows > curve_pool_->GetFreeRowCount())
        {
            if (out_reason) *out_reason = "curve-pool-capacity-exceeded";
            return false;
        }
        if (section_rows > section_pool_->GetFreeRowCount())
        {
            if (out_reason) *out_reason = "section-pool-capacity-exceeded";
            return false;
        }
        return true;
    }

    void SplineCurveResidency::PruneExpired()
    {
        hgl::ValueArray<const SplineLocalCurveSnapshot *> dead;
        for (const auto &pair : entries_)
            if (pair.second.lock() == nullptr)
                dead.Add(pair.first);
        for (int i = 0; i < dead.GetCount(); ++i)
            entries_.DeleteByKey(dead[i]);
    }

    uint32_t SplineCurveResidency::GetLiveEntryCount() const
    {
        uint32_t count = 0u;
        for (const auto &pair : entries_)
            if (pair.second.lock() != nullptr)
                ++count;
        return count;
    }

    bool SplineCurveResidency::Acquire(const SplineLocalCurveSnapshot &curve,
                                       hgl::SharedPtr<SplineCurveResident> &out,
                                       bool *out_created,
                                       const char **out_reason)
    {
        if (out_created) *out_created = false;
        if (out_reason) *out_reason = "ok";
        out = hgl::SharedPtr<SplineCurveResident>();
        if (!IsReady())
        {
            if (out_reason) *out_reason = "residency-not-ready";
            return false;
        }
        if (!curve.valid || !curve.drawable || curve.section_count == 0u
            || curve.section_count > hgl::scene::ssbo::kSplineMaxSectionsPerCurve
            || static_cast<uint32_t>(curve.sections.GetCount()) != curve.section_count)
        {
            if (out_reason) *out_reason = "curve-sections-invalid";
            return false;
        }
        for (int s = 0; s < curve.sections.GetCount(); ++s)
            if (!SectionIsFinite(curve.sections[s]))
            {
                if (out_reason) *out_reason = "curve-section-non-finite";
                return false;
            }

        PruneExpired();
        if (hgl::SharedPtr<SplineCurveResident> existing = FindExisting(curve))
        {
            out = existing;
            return true;
        }
        if (curve_pool_->GetFreeRowCount() < 1u
            || section_pool_->GetFreeRowCount() < curve.section_count)
        {
            if (out_reason)
                *out_reason = curve_pool_->GetFreeRowCount() < 1u
                    ? "curve-pool-capacity-exceeded" : "section-pool-capacity-exceeded";
            return false;
        }

        hgl::SharedPtr<SplineCurveResident> entry(new SplineCurveResident());
        if (!entry)
        {
            if (out_reason) *out_reason = "resident-allocation-failed";
            return false;
        }
        entry->curve = &curve;
        entry->section_count = curve.section_count;

        entry->curve_lease = leases_->Acquire(curve_pool_, 1u, "SplineResidentCurve");
        if (!entry->curve_lease.IsValid())
        {
            if (out_reason) *out_reason = "curve-pool-acquire-failed";
            return false;
        }
        entry->section_lease = leases_->Acquire(section_pool_, curve.section_count,
                                                "SplineResidentSections");
        if (!entry->section_lease.IsValid())
        {
            leases_->Abort(entry->curve_lease);
            if (out_reason) *out_reason = "section-pool-acquire-failed";
            return false;
        }
        if (entry->curve_lease.first == 0u || entry->section_lease.first == 0u)
        {
            leases_->Abort(entry->section_lease);
            leases_->Abort(entry->curve_lease);
            if (out_reason) *out_reason = "pool-returned-sentinel-row";
            return false;
        }

        auto *curve_row = static_cast<hgl::scene::ssbo::SplineCurveRow *>(
            curve_pool_->RowCPU(entry->curve_lease.first));
        if (!curve_row)
        {
            leases_->Abort(entry->section_lease);
            leases_->Abort(entry->curve_lease);
            if (out_reason) *out_reason = "curve-row-cpu-unavailable";
            return false;
        }
        for (uint32_t s = 0u; s < curve.section_count; ++s)
        {
            auto *section_row = static_cast<hgl::scene::ssbo::SplineSectionRow *>(
                section_pool_->RowCPU(entry->section_lease.first + s));
            if (!section_row)
            {
                leases_->Abort(entry->section_lease);
                leases_->Abort(entry->curve_lease);
                if (out_reason) *out_reason = "section-row-cpu-unavailable";
                return false;
            }
            PackSectionRow(curve.sections[static_cast<int>(s)], *section_row);
        }
        curve_row->section_offset = entry->section_lease.first;
        curve_row->section_count = curve.section_count;
        curve_row->flags = 0u;
        curve_row->reserved = 0u;

        if (!leases_->Publish(entry->curve_lease))
        {
            leases_->Abort(entry->section_lease);
            if (out_reason) *out_reason = "curve-lease-publish-failed";
            return false;
        }
        if (!leases_->Publish(entry->section_lease))
        {
            leases_->Retire(entry->curve_lease);
            if (out_reason) *out_reason = "section-lease-publish-failed";
            return false;
        }

        entries_[&curve] = hgl::WeakPtr<SplineCurveResident>(entry);
        out = entry;
        if (out_created) *out_created = true;
        return true;
    }
}

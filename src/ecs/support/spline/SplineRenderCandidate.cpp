#include <hgl/ecs/support/spline/SplineRenderCandidate.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/ssbo/SplineRows.h>
#include <hgl/log/Log.h>
#include <cmath>
#include <cstring>

namespace hgl::ecs
{
    namespace
    {
        bool IsFinite(const float v)
        {
            return std::isfinite(v);
        }

        bool IsFiniteVec3(const hgl::math::Vector3f &v)
        {
            return IsFinite(v.x) && IsFinite(v.y) && IsFinite(v.z);
        }

        bool SectionIsFinite(const hgl::curve::SplineMeshSection &s)
        {
            return IsFiniteVec3(s.start_position) && IsFiniteVec3(s.end_position)
                && IsFiniteVec3(s.start_tangent) && IsFiniteVec3(s.end_tangent)
                && IsFiniteVec3(s.start_normal) && IsFiniteVec3(s.end_normal)
                && IsFiniteVec3(s.start_binormal) && IsFiniteVec3(s.end_binormal)
                && IsFiniteVec3(s.start_scale) && IsFiniteVec3(s.end_scale)
                && IsFinite(s.start_width) && IsFinite(s.end_width);
        }

        bool MappingHeaderMatches(const SplineMappingBinding &a, const SplineMappingBinding &b)
        {
            return a.forward_axis == b.forward_axis
                && a.range_start == b.range_start
                && a.range_end == b.range_end;
        }
    }

    bool BuildSplineRenderCandidate(SplineCurveResidency &residency,
                                    const SplineLocalCacheSnapshot &snapshot,
                                    SplineRenderCandidate &out,
                                    const char **out_reason)
    {
        const auto fail = [&out, out_reason](const hgl::scene::ssbo::SplineBatchLayoutError error,
                                              const char *reason) -> bool
        {
            out = SplineRenderCandidate{};
            out.error = error;
            if(out_reason) *out_reason = reason;
            return false;
        };
        if(out_reason) *out_reason = "ok";
        out = SplineRenderCandidate{};

        if(!residency.IsReady())
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::NullInput, "residency-not-ready");

        if(!snapshot.valid || !snapshot.drawable || snapshot.bindings.IsEmpty())
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidInstanceCount,
                        "snapshot-not-drawable");
        const int count_int = snapshot.bindings.GetCount();
        if(count_int <= 0 || static_cast<uint32_t>(count_int) > hgl::scene::ssbo::kSplineBatchMaxInstances)
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidInstanceCount,
                        "instance-count-out-of-range");

        // Validate all bindings and establish batch-level mapping before allocating.
        const SplineInstanceBinding &first_binding = snapshot.bindings[0];
        if(!first_binding.valid || !first_binding.mapping.valid || !first_binding.curve)
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidInstanceRow,
                        "binding-invalid");
        hgl::scene::ssbo::SplineBatchHeader header{};
        header.version = hgl::scene::ssbo::kSplineBatchVersion;
        header.instance_count = static_cast<uint32_t>(count_int);
        header.forward_axis = static_cast<uint32_t>(first_binding.mapping.forward_axis);
        header.range_start = first_binding.mapping.range_start;
        header.range_end = first_binding.mapping.range_end;
        const hgl::math::Vector3f &bmin = first_binding.mapping.source_bounds_min;
        const hgl::math::Vector3f &bmax = first_binding.mapping.source_bounds_max;
        switch(first_binding.mapping.forward_axis)
        {
            case hgl::curve::SplineForwardAxis::X:
                header.local_axis_min = bmin.x; header.local_axis_max = bmax.x; break;
            case hgl::curve::SplineForwardAxis::Y:
                header.local_axis_min = bmin.y; header.local_axis_max = bmax.y; break;
            case hgl::curve::SplineForwardAxis::Z:
                header.local_axis_min = bmin.z; header.local_axis_max = bmax.z; break;
            default:
                return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidForwardAxis,
                            "unsupported-forward-axis");
        }
        if(!IsFiniteVec3(bmin) || !IsFiniteVec3(bmax))
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidAxisRange,
                        "non-finite-source-bounds");
        const hgl::scene::ssbo::SplineBatchLayoutError header_error =
            hgl::scene::ssbo::ValidateSplineBatchHeader(header);
        if(header_error != hgl::scene::ssbo::SplineBatchLayoutError::Ok)
            return fail(header_error, "header-invalid");

        hgl::ValueArray<const SplineLocalCurveSnapshot *> unique_curves;
        hgl::ValueArray<uint32_t> unique_curve_row_index;
        hgl::ValueArray<uint32_t> binding_curve_index;
        if(!binding_curve_index.Resize(count_int))
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidInstanceRow,
                        "binding-index-allocation-failed");
        uint64_t total_sections64 = 0u;
        for(int i = 0; i < count_int; ++i)
        {
            const SplineInstanceBinding &binding = snapshot.bindings[i];
            if(!binding.valid || !binding.mapping.valid || !binding.curve)
                return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidInstanceRow,
                            "binding-invalid");
            if(!IsFiniteVec3(binding.mapping.source_bounds_min)
               || !IsFiniteVec3(binding.mapping.source_bounds_max))
                return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidAxisRange,
                            "non-finite-binding-bounds");
            if(!MappingHeaderMatches(first_binding.mapping, binding.mapping))
                return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidAxisRange,
                            "mixed-batch-mapping");
            if(!ValidateSplineInstanceTransform(binding.local_transform))
                return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidInstanceRow,
                            "invalid-instance-transform");
            const SplineLocalCurveSnapshot *curve = binding.curve;
            if(!curve->valid || !curve->drawable || curve->section_count == 0u
               || curve->section_count > hgl::scene::ssbo::kSplineMaxSectionsPerCurve
               || static_cast<uint32_t>(curve->sections.GetCount()) != curve->section_count)
                return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidCurveRow,
                            "curve-sections-invalid");
            for(int s = 0; s < curve->sections.GetCount(); ++s)
                if(!SectionIsFinite(curve->sections[s]))
                    return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidCurveRow,
                                "curve-section-non-finite");
            uint32_t index = UINT32_MAX;
            for(int c = 0; c < unique_curves.GetCount(); ++c)
            {
                if(unique_curves[c] == curve)
                {
                    index = static_cast<uint32_t>(c);
                    break;
                }
            }
            if(index == UINT32_MAX)
            {
                index = static_cast<uint32_t>(unique_curves.GetCount());
                unique_curves.Add(curve);
                unique_curve_row_index.Add(0u);
                total_sections64 += curve->section_count;
            }
            binding_curve_index[i] = index;
        }

        const uint32_t unique_curve_count = static_cast<uint32_t>(unique_curves.GetCount());
        if(unique_curve_count == 0u || unique_curve_count > hgl::scene::ssbo::kSplineCurveUsableRows)
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidCurveRow,
                        "curve-count-capacity-exceeded");
        if(total_sections64 == 0u || total_sections64 > hgl::scene::ssbo::kSplineSectionUsableRows
           || total_sections64 > UINT32_MAX)
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::InstanceTableOverflow,
                        "section-count-capacity-exceeded");
        const uint32_t total_sections = static_cast<uint32_t>(total_sections64);

        auto &residents = out.residents;
        uint32_t missing_curves = 0u;
        uint32_t missing_sections = 0u;
        for(uint32_t c = 0u; c < unique_curve_count; ++c)
        {
            const SplineLocalCurveSnapshot *curve = unique_curves[static_cast<int>(c)];
            hgl::SharedPtr<SplineCurveResident> *slot = residents.Create();
            if(!slot)
                return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidCurveRow,
                            "resident-list-allocation-failed");
            *slot = residency.FindExisting(*curve);
            if(!*slot)
            {
                ++missing_curves;
                missing_sections += curve->section_count;
            }
        }
        const char *capacity_reason = nullptr;
        if(!residency.CheckCapacity(missing_curves, missing_sections, &capacity_reason))
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::InstanceTableOverflow,
                        capacity_reason);

        for(uint32_t c = 0u; c < unique_curve_count; ++c)
        {
            const SplineLocalCurveSnapshot *curve = unique_curves[static_cast<int>(c)];
            hgl::SharedPtr<SplineCurveResident> *slot = residents[static_cast<int>(c)];
            if(!slot || !*slot)
            {
                const char *acquire_reason = nullptr;
                if(!slot || !residency.Acquire(*curve, *slot, nullptr, &acquire_reason))
                {
                    const bool overflow = acquire_reason
                        && (std::strcmp(acquire_reason, "curve-pool-acquire-failed") == 0
                         || std::strcmp(acquire_reason, "section-pool-acquire-failed") == 0
                         || std::strcmp(acquire_reason, "curve-pool-capacity-exceeded") == 0
                         || std::strcmp(acquire_reason, "section-pool-capacity-exceeded") == 0);
                    return fail(overflow
                                    ? hgl::scene::ssbo::SplineBatchLayoutError::InstanceTableOverflow
                                    : hgl::scene::ssbo::SplineBatchLayoutError::InvalidCurveRow,
                                acquire_reason ? acquire_reason : "resident-acquire-failed");
                }
            }
            if(!slot || !*slot || !(*slot)->IsValid()
                || (*slot)->curve != curve
                || (*slot)->section_count != curve->section_count)
                return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidCurveRow,
                            "resident-curve-invalid");
            unique_curve_row_index[static_cast<int>(c)] = (*slot)->CurveRow();
        }

        // Build the batch header + instance rows exactly as sc-sabi lays them out.
        hgl::ValueArray<hgl::scene::ssbo::SplineBatchInstanceRow> instance_rows;
        if(!instance_rows.Resize(count_int))
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::InvalidInstanceRow,
                        "instance-table-allocation-failed");
        for(int i = 0; i < count_int; ++i)
        {
            const SplineInstanceBinding &binding = snapshot.bindings[i];
            const uint32_t curve_index = binding_curve_index[i];
            hgl::scene::ssbo::SplineBatchInstanceRow row{};
            row.curve_row = unique_curve_row_index[static_cast<int>(curve_index)];
            row.flags = 0u;
            row.reserved0 = 0u;
            row.reserved1 = 0u;
            std::memcpy(row.local_to_batch, &binding.local_transform[0][0], sizeof(row.local_to_batch));
            const hgl::scene::ssbo::SplineBatchLayoutError row_error =
                hgl::scene::ssbo::ValidateSplineBatchInstanceRow(row, header.instance_count);
            if(row_error != hgl::scene::ssbo::SplineBatchLayoutError::Ok)
                return fail(row_error, "instance-row-invalid");
            instance_rows[i] = row;
        }

        uint64_t batch_bytes_size = 0u;
        if(!hgl::scene::ssbo::GetSplineBatchBytes(header.instance_count, batch_bytes_size))
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::InstanceTableOverflow,
                        "batch-bytes-overflow");
        hgl::ValueArray<uint8_t> batch_bytes;
        if(!batch_bytes.Resize(static_cast<int>(batch_bytes_size)))
            return fail(hgl::scene::ssbo::SplineBatchLayoutError::InstanceTableOverflow,
                        "batch-bytes-allocation-failed");
        std::memcpy(batch_bytes.GetData(), &header, sizeof(header));
        std::memcpy(batch_bytes.GetData() + hgl::scene::ssbo::kSplineBatchInstanceTableOffset,
                    instance_rows.GetData(), static_cast<size_t>(count_int) * sizeof(instance_rows[0]));

        out.valid = true;
        out.error = hgl::scene::ssbo::SplineBatchLayoutError::Ok;
        out.instance_count = header.instance_count;
        out.unique_curve_count = unique_curve_count;
        out.total_section_count = total_sections;
        out.header = header;
        out.instance_rows = instance_rows;
        out.batch_bytes = batch_bytes;
        if(out_reason) *out_reason = "ok";
        return true;
    }

    bool BuildSplineRenderCandidate(hgl::render::vulkan::SharedRangeLeaseManager *leases,
                                    hgl::render::vulkan::ArenaRangePool *curve_pool,
                                    hgl::render::vulkan::ArenaRangePool *section_pool,
                                    const SplineLocalCacheSnapshot &snapshot,
                                    SplineRenderCandidate &out,
                                    const char **out_reason)
    {
        SplineCurveResidency residency;
        if(!residency.Init(leases, curve_pool, section_pool))
        {
            out = SplineRenderCandidate{};
            out.error = hgl::scene::ssbo::SplineBatchLayoutError::NullInput;
            if(out_reason) *out_reason = "lease-or-pool-not-ready";
            return false;
        }
        return BuildSplineRenderCandidate(residency, snapshot, out, out_reason);
    }

    bool BuildSplineRenderCandidate(hgl::scene::GraphicsContext *graphics,
                                    const SplineLocalCacheSnapshot &snapshot,
                                    SplineRenderCandidate &out,
                                    const char **out_reason)
    {
        if(!graphics)
            return BuildSplineRenderCandidate(nullptr, nullptr, nullptr, snapshot, out, out_reason);
        hgl::scene::GlobalSSBOBufferRegistry *registry = graphics->GetGlobalSSBOBufferRegistry();
        if(!registry)
            return BuildSplineRenderCandidate(nullptr, nullptr, nullptr, snapshot, out, out_reason);
        return BuildSplineRenderCandidate(
            graphics->GetSharedRangeLeaseManager(),
            registry->GetRangePool(hgl::scene::GlobalSSBOType::SplineCurvePool),
            registry->GetRangePool(hgl::scene::GlobalSSBOType::SplineSectionPool),
            snapshot, out, out_reason);
    }

    bool AbortSplineRenderCandidate(hgl::render::vulkan::SharedRangeLeaseManager *leases,
                                    SplineRenderCandidate &candidate,
                                    const char **out_reason)
    {
        (void)leases;
        if(out_reason) *out_reason = "ok";
        if(!candidate.valid)
        {
            candidate = SplineRenderCandidate{};
            if(out_reason && !leases) *out_reason = "leases-missing";
            return false;
        }
        // Only this candidate's strong references are released. Resident entries
        // shared with other holders remain alive; the last holder closes admission.
        candidate = SplineRenderCandidate{};
        return true;
    }
}

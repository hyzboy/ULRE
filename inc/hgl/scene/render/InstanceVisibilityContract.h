#pragma once

#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/scene/render/InstanceTransformMath.h>
#include<hgl/math/NumericValidity.h>
#include<hgl/math/geometry/Bounds3.h>
#include<hgl/type/ValueArray.h>
#include<glm/glm.hpp>
#include<cstdint>

namespace hgl::scene::render
{
    using InstanceWorldBounds = hgl::math::Bounds3f;

    /// Conservative world AABB for a World-oriented instance and a local AABB.
    /// Does not handle view-relative orientation/size; callers must keep those
    /// on the conservative path until their bounds are implemented and tested.
    inline InstanceWorldBounds ComputeWorldBounds(const glm::vec3 &local_min,
                                                   const glm::vec3 &local_max,
                                                   const ssbo::InstanceTransformRow &row) noexcept
    {
        InstanceWorldBounds out;
        if (!hgl::math::IsFiniteValue(local_min) || !hgl::math::IsFiniteValue(local_max)
         || !hgl::math::IsFiniteArray(row.position)
         || !hgl::math::IsFiniteArray(row.rotation)
         || !hgl::math::IsFiniteArray(row.scale))
            return out;

        const glm::mat3 basis = InstanceQuatToBasis(row.rotation);
        const glm::mat3 linear(basis[0] * row.scale[0],
                               basis[1] * row.scale[1],
                               basis[2] * row.scale[2]);
        const glm::vec3 origin(row.position[0], row.position[1], row.position[2]);
        hgl::math::TransformAabb(local_min, local_max, origin, linear, out);
        return out;
    }

    /// Conservative projected pixel extent of a world AABB in one camera view.
    /// Returns false when the projection cannot be bounded safely (behind or
    /// crossing the perspective near plane, invalid viewport/matrices, non-finite).
    inline bool ComputeConservativeProjectedPixelSize(const InstanceWorldBounds &bounds,
                                                      const glm::mat4 &view_projection,
                                                      const glm::mat4 &projection,
                                                      const float viewport_width,
                                                      const float viewport_height,
                                                      float &out_max_pixel_size) noexcept
    {
        out_max_pixel_size = 0.0f;
        if (!bounds.IsValid() || !(viewport_width > 0.0f) || !(viewport_height > 0.0f)
         || !hgl::math::IsFiniteValue(viewport_width) || !hgl::math::IsFiniteValue(viewport_height)
         || !hgl::math::IsFiniteValue(view_projection) || !hgl::math::IsFiniteValue(projection))
            return false;

        const bool orthographic = projection[3][3] > 0.5f;
        float min_x = 0.0f;
        float max_x = 0.0f;
        float min_y = 0.0f;
        float max_y = 0.0f;
        bool first = true;
        for (uint32_t corner = 0u; corner < 8u; ++corner)
        {
            const glm::vec4 world((corner & 1u) ? bounds.max.x : bounds.min.x,
                                  (corner & 2u) ? bounds.max.y : bounds.min.y,
                                  (corner & 4u) ? bounds.max.z : bounds.min.z,
                                  1.0f);
            const glm::vec4 clip = view_projection * world;
            if (!hgl::math::IsFiniteValue(clip))
                return false;
            // Vulkan ZO near plane is clip.z = 0. Any corner behind or on the
            // unsafe side of it makes this view unable to bound screen extent.
            if (clip.z < 0.0f)
                return false;
            if (clip.w <= 1.0e-6f)
                return false;
            if (!orthographic && clip.w <= 0.0f)
                return false;

            const float ndc_x = clip.x / clip.w;
            const float ndc_y = clip.y / clip.w;
            if (!hgl::math::IsFiniteValue(ndc_x) || !hgl::math::IsFiniteValue(ndc_y))
                return false;
            if (first)
            {
                min_x = max_x = ndc_x;
                min_y = max_y = ndc_y;
                first = false;
            }
            else
            {
                min_x = ndc_x < min_x ? ndc_x : min_x;
                max_x = ndc_x > max_x ? ndc_x : max_x;
                min_y = ndc_y < min_y ? ndc_y : min_y;
                max_y = ndc_y > max_y ? ndc_y : max_y;
            }
        }
        if (first)
            return false;
        const float width_px = (max_x - min_x) * viewport_width * 0.5f;
        const float height_px = (max_y - min_y) * viewport_height * 0.5f;
        out_max_pixel_size = width_px > height_px ? width_px : height_px;
        return hgl::math::IsFiniteValue(out_max_pixel_size) && out_max_pixel_size >= 0.0f;
    }

    enum class InstanceVisibilityKind : uint8_t
    {
        Color = 0,
        ShadowCascade = 1
    };

    /// Identity of one visible-instance result. Frame slot alone is not enough:
    /// multiple views/cascades can reuse the same slot within one frame.
    struct InstanceVisibilityKey
    {
        InstanceVisibilityKind kind = InstanceVisibilityKind::Color;
        uint64_t world_id = 0u;
        uint32_t batch_slot = 0u;
        uint64_t batch_generation = 0u;
        uint64_t data_revision = 0u;
        uint32_t view_slot = 0u;
        uint32_t pass_serial = 0u;
        uint32_t cascade_index = 0u;
        uint32_t target_generation = 0u;
        uint32_t frame_slot = 0u;
    };

    inline bool operator==(const InstanceVisibilityKey &a, const InstanceVisibilityKey &b) noexcept
    {
        return a.kind == b.kind && a.world_id == b.world_id
            && a.batch_slot == b.batch_slot && a.batch_generation == b.batch_generation
            && a.data_revision == b.data_revision && a.view_slot == b.view_slot
            && a.pass_serial == b.pass_serial && a.cascade_index == b.cascade_index
            && a.target_generation == b.target_generation && a.frame_slot == b.frame_slot;
    }

    inline bool operator!=(const InstanceVisibilityKey &a, const InstanceVisibilityKey &b) noexcept
    {
        return !(a == b);
    }

    enum class InstanceIdMapStatus : uint8_t
    {
        Ok = 0,
        SourceOutOfRange,
        DuplicateSource,
        InvalidSourceCount
    };

    /// Validate a compact visible_slot -> source_instance_id map. Empty maps are
    /// valid (draw zero instances); every nonempty entry must name a unique
    /// existing source row.
    inline InstanceIdMapStatus ValidateInstanceIdMap(const uint32_t *source_ids,
                                                      const uint32_t visible_count,
                                                      const uint32_t source_count) noexcept
    {
        if (visible_count == 0u)
            return InstanceIdMapStatus::Ok;
        if (!source_ids || source_count == 0u)
            return InstanceIdMapStatus::InvalidSourceCount;

        ValueArray<uint8_t> seen;
        if (seen.Reserve(static_cast<int>(source_count)) < 0)
            return InstanceIdMapStatus::InvalidSourceCount;
        for (uint32_t i = 0u; i < source_count; ++i)
            seen.Add(0u);

        for (uint32_t i = 0u; i < visible_count; ++i)
        {
            const uint32_t source = source_ids[i];
            if (source >= source_count)
                return InstanceIdMapStatus::SourceOutOfRange;
            if (seen[source] != 0u)
                return InstanceIdMapStatus::DuplicateSource;
            seen[source] = 1u;
        }
        return InstanceIdMapStatus::Ok;
    }
}//namespace hgl::scene::render

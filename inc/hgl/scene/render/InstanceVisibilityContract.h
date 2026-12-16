#pragma once

#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/type/ValueArray.h>
#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cmath>
#include<cstdint>

namespace hgl::scene::render
{
    struct InstanceWorldBounds
    {
        glm::vec3 min{0.0f};
        glm::vec3 max{0.0f};
        bool valid = false;
    };

    /// Conservative world AABB for a World-oriented instance and a local AABB.
    /// Does not handle view-relative orientation/size; callers must keep those
    /// on the conservative path until their bounds are implemented and tested.
    inline InstanceWorldBounds ComputeWorldBounds(const glm::vec3 &local_min,
                                                   const glm::vec3 &local_max,
                                                   const ssbo::InstanceTransformRow &row) noexcept
    {
        InstanceWorldBounds out;
        if (!(local_min.x <= local_max.x && local_min.y <= local_max.y
           && local_min.z <= local_max.z))
            return out;

        if (!std::isfinite(local_min.x) || !std::isfinite(local_min.y) || !std::isfinite(local_min.z)
         || !std::isfinite(local_max.x) || !std::isfinite(local_max.y) || !std::isfinite(local_max.z)
         || !std::isfinite(row.position[0]) || !std::isfinite(row.position[1]) || !std::isfinite(row.position[2])
         || !std::isfinite(row.rotation[0]) || !std::isfinite(row.rotation[1])
         || !std::isfinite(row.rotation[2]) || !std::isfinite(row.rotation[3])
         || !std::isfinite(row.scale[0]) || !std::isfinite(row.scale[1]) || !std::isfinite(row.scale[2]))
            return out;

        glm::quat q(row.rotation[3], row.rotation[0], row.rotation[1], row.rotation[2]);
        const float len2 = glm::dot(q, q);
        glm::mat3 basis(1.0f);
        if (len2 > 1e-12f)
            basis = glm::mat3_cast(glm::normalize(q));

        const glm::vec3 scale(row.scale[0], row.scale[1], row.scale[2]);
        const glm::vec3 origin(row.position[0], row.position[1], row.position[2]);
        const glm::vec3 local_center = (local_min + local_max) * 0.5f;
        const glm::vec3 local_half = (local_max - local_min) * 0.5f;
        const glm::vec3 center = origin + basis * (scale * local_center);

        glm::vec3 half(0.0f);
        for (int col = 0; col < 3; ++col)
        {
            const glm::vec3 axis = basis[col] * scale[col];
            half += glm::abs(axis) * local_half[col];
        }

        out.min = center - half;
        out.max = center + half;
        out.valid = std::isfinite(out.min.x) && std::isfinite(out.min.y) && std::isfinite(out.min.z)
                 && std::isfinite(out.max.x) && std::isfinite(out.max.y) && std::isfinite(out.max.z)
                 && out.min.x <= out.max.x && out.min.y <= out.max.y && out.min.z <= out.max.z;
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
        if (!bounds.valid || !(viewport_width > 0.0f) || !(viewport_height > 0.0f)
         || !std::isfinite(viewport_width) || !std::isfinite(viewport_height))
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
            if (!std::isfinite(clip.x) || !std::isfinite(clip.y)
             || !std::isfinite(clip.z) || !std::isfinite(clip.w))
                return false;
            if (clip.w <= 1.0e-6f)
                return false;
            if (!orthographic && clip.w <= 0.0f)
                return false;

            const float ndc_x = clip.x / clip.w;
            const float ndc_y = clip.y / clip.w;
            if (!std::isfinite(ndc_x) || !std::isfinite(ndc_y))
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
        return std::isfinite(out_max_pixel_size) && out_max_pixel_size >= 0.0f;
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

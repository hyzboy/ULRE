#pragma once

#include<hgl/scene/impostor/ImpostorTypes.h>

#include<glm/glm.hpp>
#include<glm/gtc/matrix_transform.hpp>
#include<algorithm>
#include<cmath>
#include<limits>

namespace hgl::scene::impostor
{
    struct ImpostorCaptureView
    {
        uint32_t layer = 0u;
        uint32_t azimuth_index = 0u;
        uint32_t elevation_index = 0u;
        bool pole = false;
        float azimuth_rad = 0.0f;
        float elevation_rad = 0.0f;
        glm::vec3 direction{ 0.0f, 1.0f, 0.0f };
        glm::vec3 right{ 1.0f, 0.0f, 0.0f };
        glm::vec3 up{ 0.0f, 0.0f, 1.0f };
    };

    struct ImpostorViewLayout
    {
        ImpostorViewDistributionSpec spec;
        uint32_t ring_count = 0u;
        /// 当 distribution == Octahedral 时为网格边长 N（总视角 N*N，支持单 2D Atlas）。
        uint32_t atlas_grid_size = 0u;
        ValueArray<ImpostorCaptureView> views;
    };

    struct ImpostorBounds
    {
        glm::vec3 min{ 0.0f };
        glm::vec3 max{ 0.0f };
    };

    struct ImpostorViewFraming
    {
        glm::vec3 center{ 0.0f };
        float half_extent = 0.0f;
        float depth_min = 0.0f;
        float depth_max = 0.0f;
    };

    struct ImpostorViewSelection
    {
        uint32_t layer = 0u;
        bool in_domain = false;
        bool fallback_to_model = false;
    };

    struct ImpostorViewBlendSelection
    {
        uint32_t count = 0u;
        uint32_t layers[3] = { 0u, 0u, 0u };
        float weights[3] = { 1.0f, 0.0f, 0.0f };
        bool in_domain = false;
        bool fallback_to_model = false;
    };

    inline glm::vec2 OctahedralEncodeFull(const glm::vec3 &dir) noexcept
    {
        const glm::vec3 d = glm::normalize(dir);
        const float sum = std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z);
        glm::vec2 p = sum > 1.0e-12f ? glm::vec2(d.x, d.y) / sum : glm::vec2(0.0f);
        if (d.z < 0.0f)
        {
            const glm::vec2 sign_not_zero(p.x >= 0.0f ? 1.0f : -1.0f, p.y >= 0.0f ? 1.0f : -1.0f);
            p = glm::vec2(1.0f - std::fabs(p.y), 1.0f - std::fabs(p.x)) * sign_not_zero;
        }
        return p * 0.5f + 0.5f;
    }

    inline glm::vec3 OctahedralDecodeFull(const glm::vec2 &uv) noexcept
    {
        glm::vec2 f = uv * 2.0f - 1.0f;
        glm::vec3 n(f.x, f.y, 1.0f - std::fabs(f.x) - std::fabs(f.y));
        if (n.z < 0.0f)
        {
            const glm::vec2 sign_not_zero(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f);
            n.x = (1.0f - std::fabs(f.y)) * sign_not_zero.x;
            n.y = (1.0f - std::fabs(f.x)) * sign_not_zero.y;
        }
        return glm::normalize(n);
    }

    inline glm::vec2 OctahedralEncodeHemi(const glm::vec3 &dir) noexcept
    {
        glm::vec3 d = glm::normalize(dir);
        if (d.z < 0.0f) d.z = 0.0f;
        const float sum = std::fabs(d.x) + std::fabs(d.y) + std::fabs(d.z);
        const glm::vec2 p = sum > 1.0e-12f ? glm::vec2(d.x, d.y) / sum : glm::vec2(0.0f);
        return glm::vec2(p.x + p.y, p.x - p.y) * 0.5f + 0.5f;
    }

    inline glm::vec3 OctahedralDecodeHemi(const glm::vec2 &uv) noexcept
    {
        const glm::vec2 f = uv * 2.0f - 1.0f;
        const glm::vec2 p((f.x + f.y) * 0.5f, (f.x - f.y) * 0.5f);
        const float z = std::max(0.0f, 1.0f - std::fabs(p.x) - std::fabs(p.y));
        return glm::normalize(glm::vec3(p.x, p.y, z));
    }

    inline bool IsFiniteVec3(const glm::vec3 &v) noexcept
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }

    inline bool ValidateImpostorBounds(const ImpostorBounds &bounds) noexcept
    {
        if (!IsFiniteVec3(bounds.min) || !IsFiniteVec3(bounds.max))
            return false;
        return bounds.min.x <= bounds.max.x && bounds.min.y <= bounds.max.y && bounds.min.z <= bounds.max.z;
    }

    inline void BuildImpostorViewBasis(const glm::vec3 &direction,
                                       glm::vec3 &out_right,
                                       glm::vec3 &out_up,
                                       glm::vec3 &out_forward) noexcept
    {
        const glm::vec3 d = glm::normalize(direction);
        out_forward = -d;
        const glm::vec3 reference_up = (std::fabs(d.z) > 0.999f) ? glm::vec3(0.0f, 1.0f, 0.0f)
                                                                 : glm::vec3(0.0f, 0.0f, 1.0f);
        out_right = glm::normalize(glm::cross(out_forward, reference_up));
        out_up = glm::normalize(glm::cross(out_right, out_forward));
    }

    inline bool BuildImpostorViewLayout(const ImpostorViewDistributionSpec &spec, ImpostorViewLayout &out)
    {
        out = ImpostorViewLayout();
        out.spec = spec;
        if (spec.azimuth_count == 0u || spec.azimuth_count > kImpostorViewLimit)
            return false;
        if (!std::isfinite(spec.base_elevation_deg) || !std::isfinite(spec.min_elevation_deg) || !std::isfinite(spec.max_elevation_deg))
            return false;

        uint32_t rings = 1u;
        float elev_min = 0.0f;
        float elev_max = 0.0f;
        constexpr float kPoleLimit = 90.0f - 1.0e-3f;

        switch (spec.distribution)
        {
        case ImpostorViewDistribution::HorizontalRing:
            if (spec.base_elevation_deg <= -90.0f || spec.base_elevation_deg >= 90.0f)
                return false;
            rings = 1u;
            elev_min = elev_max = spec.base_elevation_deg;
            break;

        case ImpostorViewDistribution::LimitedPitchBand:
            if (spec.elevation_count < 2u || spec.elevation_count > kImpostorViewLimit)
                return false;
            if (!(spec.min_elevation_deg < spec.max_elevation_deg))
                return false;
            if (spec.min_elevation_deg < -kPoleLimit || spec.max_elevation_deg > kPoleLimit)
                return false;
            rings = spec.elevation_count;
            elev_min = spec.min_elevation_deg;
            elev_max = spec.max_elevation_deg;
            break;

        case ImpostorViewDistribution::UpperHemisphere:
            if (spec.elevation_count < 2u || spec.elevation_count > kImpostorViewLimit)
                return false;
            rings = spec.elevation_count;
            elev_min = 0.0f;
            elev_max = 90.0f;
            break;

        case ImpostorViewDistribution::FullSphere:
            if (spec.elevation_count < 2u || spec.elevation_count > kImpostorViewLimit)
                return false;
            rings = spec.elevation_count;
            elev_min = -90.0f;
            elev_max = 90.0f;
            break;

        case ImpostorViewDistribution::Octahedral:
        {
            if (spec.min_elevation_deg < -90.0f || spec.min_elevation_deg > 90.0f)
                return false;
            // 全八面体 2x2 的四个单元中心全部落在赤道（z=0），无法覆盖南北半球；
            // 至少 3x3 才同时包含上、下半球采样。半球映射在 2x2 已覆盖四个象限。
            const bool hemisphere = spec.min_elevation_deg >= 0.0f;
            const uint32_t minimum_grid = hemisphere ? 2u : 3u;
            if (spec.azimuth_count < minimum_grid || spec.azimuth_count > kImpostorViewLimit)
                return false;
            if (static_cast<uint64_t>(spec.azimuth_count) * spec.azimuth_count > kImpostorViewLimit)
                return false;
            out.atlas_grid_size = spec.azimuth_count;
            out.ring_count = spec.azimuth_count;
            out.views.Reserve(static_cast<int>(spec.azimuth_count * spec.azimuth_count));
            for (uint32_t gy = 0u; gy < spec.azimuth_count; ++gy)
            {
                // 单元中心采样：边界(±1)是八面体面缝/极点，包含整条边会让多个格子解码到同一方向。
                const float v = (static_cast<float>(gy) + 0.5f) / static_cast<float>(spec.azimuth_count);
                for (uint32_t gx = 0u; gx < spec.azimuth_count; ++gx)
                {
                    const float u = (static_cast<float>(gx) + 0.5f) / static_cast<float>(spec.azimuth_count);
                    const glm::vec3 dir = hemisphere ? OctahedralDecodeHemi(glm::vec2(u, v))
                                                     : OctahedralDecodeFull(glm::vec2(u, v));
                    ImpostorCaptureView view;
                    view.layer = static_cast<uint32_t>(out.views.GetCount());
                    view.azimuth_index = gx;
                    view.elevation_index = gy;
                    view.pole = std::fabs(std::fabs(dir.z) - 1.0f) < 1.0e-4f;
                    view.azimuth_rad = std::atan2(dir.y, dir.x);
                    view.elevation_rad = std::asin(glm::clamp(dir.z, -1.0f, 1.0f));
                    view.direction = dir;
                    glm::vec3 forward;
                    BuildImpostorViewBasis(view.direction, view.right, view.up, forward);
                    out.views.Add(view);
                }
            }
            return out.views.GetCount() > 0;
        }

        default:
            return false;
        }

        uint64_t estimate = 0u;
        if (spec.distribution == ImpostorViewDistribution::HorizontalRing)
            estimate = spec.azimuth_count;
        else
        {
            const uint64_t interior = (spec.distribution == ImpostorViewDistribution::FullSphere && rings >= 2u)
                                    ? static_cast<uint64_t>(rings - 2u)
                                    : (spec.distribution == ImpostorViewDistribution::UpperHemisphere && rings >= 2u
                                        ? static_cast<uint64_t>(rings - 1u)
                                        : static_cast<uint64_t>(rings));
            estimate = interior * spec.azimuth_count
                     + (spec.distribution == ImpostorViewDistribution::FullSphere ? 2u : 0u)
                     + (spec.distribution == ImpostorViewDistribution::UpperHemisphere ? 1u : 0u);
        }
        if (estimate == 0u || estimate > kImpostorViewLimit)
            return false;

        out.ring_count = rings;
        out.views.Reserve(static_cast<int>(estimate));
        constexpr float kPi = 3.14159265358979323846f;
        constexpr float kDegToRad = kPi / 180.0f;

        for (uint32_t ring = 0u; ring < rings; ++ring)
        {
            float elevation_deg = 0.0f;
            if (rings == 1u)
                elevation_deg = elev_min;
            else
                elevation_deg = elev_min + (elev_max - elev_min) * static_cast<float>(ring) / static_cast<float>(rings - 1u);

            const bool is_pole = std::fabs(std::fabs(elevation_deg) - 90.0f) < 1.0e-4f;
            const uint32_t azimuth_samples = is_pole ? 1u : spec.azimuth_count;
            for (uint32_t az = 0u; az < azimuth_samples; ++az)
            {
                const float az_rad = (static_cast<float>(az) / static_cast<float>(spec.azimuth_count)) * 2.0f * kPi;
                const float el_rad = elevation_deg * kDegToRad;
                const float ce = std::cos(el_rad);
                ImpostorCaptureView view;
                view.layer = static_cast<uint32_t>(out.views.GetCount());
                view.azimuth_index = az;
                view.elevation_index = ring;
                view.pole = is_pole;
                view.azimuth_rad = az_rad;
                view.elevation_rad = el_rad;
                if (is_pole)
                    view.direction = glm::vec3(0.0f, 0.0f, elevation_deg > 0.0f ? 1.0f : -1.0f);
                else
                    view.direction = glm::vec3(ce * std::cos(az_rad), ce * std::sin(az_rad), std::sin(el_rad));
                glm::vec3 forward;
                BuildImpostorViewBasis(view.direction, view.right, view.up, forward);
                out.views.Add(view);
            }
        }
        return out.views.GetCount() > 0;
    }

    inline float ImpostorViewElevationDeg(const ImpostorCaptureView &view) noexcept
    {
        return std::asin(glm::clamp(view.direction.z, -1.0f, 1.0f)) * 180.0f / 3.14159265358979323846f;
    }

    inline bool ImpostorDirectionInDomain(const ImpostorViewDistributionSpec &spec,
                                          const glm::vec3 &local_dir,
                                          float tolerance_deg = 0.05f) noexcept
    {
        if (!IsFiniteVec3(local_dir) || glm::length(local_dir) < 1.0e-12f)
            return false;
        const glm::vec3 d = glm::normalize(local_dir);
        const float elevation = std::asin(glm::clamp(d.z, -1.0f, 1.0f)) * 180.0f / 3.14159265358979323846f;
        switch (spec.distribution)
        {
        case ImpostorViewDistribution::HorizontalRing:
            return std::fabs(elevation - spec.base_elevation_deg) <= tolerance_deg;
        case ImpostorViewDistribution::LimitedPitchBand:
            return elevation >= spec.min_elevation_deg - tolerance_deg && elevation <= spec.max_elevation_deg + tolerance_deg;
        case ImpostorViewDistribution::UpperHemisphere:
            return elevation >= -tolerance_deg;
        case ImpostorViewDistribution::FullSphere:
            return true;
        case ImpostorViewDistribution::Octahedral:
            return spec.min_elevation_deg >= 0.0f ? (elevation >= -tolerance_deg) : true;
        default:
            return false;
        }
    }

    inline bool SelectImpostorView(const ImpostorViewLayout &layout,
                                   const glm::vec3 &local_dir,
                                   ImpostorOutsidePolicy policy,
                                   ImpostorViewSelection &out,
                                   float tolerance_deg = 0.05f) noexcept
    {
        out = ImpostorViewSelection();
        if (layout.views.GetCount() == 0 || !IsFiniteVec3(local_dir) || glm::length(local_dir) < 1.0e-12f)
            return false;
        const glm::vec3 d = glm::normalize(local_dir);
        const bool in_domain = ImpostorDirectionInDomain(layout.spec, d, tolerance_deg);
        if (!in_domain && policy == ImpostorOutsidePolicy::FallbackToModel)
        {
            out.in_domain = false;
            out.fallback_to_model = true;
            return true;
        }
        float best_dot = -2.0f;
        uint32_t best_layer = 0u;
        for (int i = 0; i < layout.views.GetCount(); ++i)
        {
            const ImpostorCaptureView &v = layout.views[i];
            const float dot = glm::dot(d, v.direction);
            if (dot > best_dot + 1.0e-7f || (std::fabs(dot - best_dot) <= 1.0e-7f && v.layer < best_layer))
            {
                best_dot = dot;
                best_layer = v.layer;
            }
        }
        out.layer = best_layer;
        out.in_domain = in_domain;
        out.fallback_to_model = false;
        return true;
    }

    inline bool SelectImpostorViewWeighted(const ImpostorViewLayout &layout,
                                           const glm::vec3 &local_dir,
                                           const ImpostorOutsidePolicy policy,
                                           const ImpostorViewState *ready_states,
                                           const uint32_t ready_count,
                                           const ImpostorMissingViewPolicy missing_policy,
                                           const float max_angle_deg,
                                           ImpostorViewBlendSelection &out,
                                           const float tolerance_deg = 0.05f) noexcept
    {
        out = ImpostorViewBlendSelection();
        if (layout.views.GetCount() == 0 || !IsFiniteVec3(local_dir) || glm::length(local_dir) < 1.0e-12f)
            return false;
        const glm::vec3 d = glm::normalize(local_dir);
        const bool in_domain = ImpostorDirectionInDomain(layout.spec, d, tolerance_deg);
        out.in_domain = in_domain;
        if (!in_domain && policy == ImpostorOutsidePolicy::FallbackToModel)
        {
            out.fallback_to_model = true;
            return true;
        }

        const bool has_state_table = (ready_states != nullptr && ready_count >= static_cast<uint32_t>(layout.views.GetCount()));
        float min_dot = -2.0f;
        if (missing_policy == ImpostorMissingViewPolicy::NearestReadyWithinAngle && std::isfinite(max_angle_deg))
        {
            const float clamped = glm::clamp(max_angle_deg, 0.0f, 180.0f);
            min_dot = std::cos(clamped * 3.14159265358979323846f / 180.0f);
        }

        if (has_state_table && missing_policy == ImpostorMissingViewPolicy::FallbackToModel)
        {
            float nearest_dot = -2.0f;
            uint32_t nearest_layer = 0u;
            for (int i = 0; i < layout.views.GetCount(); ++i)
            {
                const uint32_t layer = layout.views[i].layer;
                const float dot = glm::dot(d, layout.views[i].direction);
                if (dot > nearest_dot + 1.0e-7f
                 || (std::fabs(dot - nearest_dot) <= 1.0e-7f && layer < nearest_layer))
                {
                    nearest_dot = dot;
                    nearest_layer = layer;
                }
            }
            if (nearest_layer >= ready_count
             || ready_states[nearest_layer] != ImpostorViewState::Ready)
            {
                out.fallback_to_model = true;
                return true;
            }
        }

        float top_dots[3] = { -2.0f, -2.0f, -2.0f };
        uint32_t top_layers[3] = { 0u, 0u, 0u };
        uint32_t found = 0u;
        for (int i = 0; i < layout.views.GetCount(); ++i)
        {
            const uint32_t layer = layout.views[i].layer;
            if (has_state_table
             && (layer >= ready_count || ready_states[layer] != ImpostorViewState::Ready))
                continue;
            const float dot = glm::dot(d, layout.views[i].direction);
            if (has_state_table && missing_policy == ImpostorMissingViewPolicy::NearestReadyWithinAngle && dot < min_dot)
                continue;
            for (uint32_t slot = 0u; slot < 3u; ++slot)
            {
                if (slot >= found || dot > top_dots[slot] + 1.0e-7f
                 || (std::fabs(dot - top_dots[slot]) <= 1.0e-7f && layer < top_layers[slot]))
                {
                    for (uint32_t shift = (found < 3u ? found : 2u); shift > slot; --shift)
                    {
                        top_dots[shift] = top_dots[shift - 1u];
                        top_layers[shift] = top_layers[shift - 1u];
                    }
                    top_dots[slot] = dot;
                    top_layers[slot] = layer;
                    if (found < 3u)
                        ++found;
                    break;
                }
            }
        }

        if (found == 0u)
        {
            out.fallback_to_model = true;
            return true;
        }
        if (top_dots[0] >= 1.0f - 1.0e-6f)
        {
            out.count = 1u;
            out.layers[0] = top_layers[0];
            out.weights[0] = 1.0f;
            return true;
        }
        float raw_weights[3] = {};
        float weight_sum = 0.0f;
        // Only blend views close enough to the nearest cell; a 0.35 dot window
        // pulled a third view 22.5~30 degrees away into substantial weight and
        // caused ghosted mosaic on curved surfaces.
        const float floor_dot = top_dots[0] - 0.10f;
        for (uint32_t i = 0u; i < found; ++i)
        {
            const float w = (i == 0u) ? std::max(1.0e-4f, top_dots[i] - floor_dot)
                                      : std::max(0.0f, top_dots[i] - floor_dot);
            raw_weights[i] = w;
            weight_sum += w;
        }
        out.count = found;
        for (uint32_t i = 0u; i < found; ++i)
        {
            out.layers[i] = top_layers[i];
            out.weights[i] = weight_sum > 0.0f ? (raw_weights[i] / weight_sum) : (i == 0u ? 1.0f : 0.0f);
        }
        return true;
    }

    inline bool ComputeLocalViewDirection(const glm::mat4 &model_to_world,
                                          const glm::vec3 &world_center,
                                          const glm::vec3 &camera_pos,
                                          bool orthographic,
                                          const glm::vec3 &ortho_forward_toward_scene,
                                          glm::vec3 &out_local_dir,
                                          bool &out_in_domain) noexcept
    {
        const float det = glm::determinant(glm::mat3(model_to_world));
        if (!std::isfinite(det) || det <= 1.0e-12f)
            return false;
        glm::vec3 world_dir;
        if (orthographic)
        {
            if (!IsFiniteVec3(ortho_forward_toward_scene) || glm::length(ortho_forward_toward_scene) < 1.0e-12f)
                return false;
            world_dir = -glm::normalize(ortho_forward_toward_scene);
        }
        else
        {
            const glm::vec3 delta = camera_pos - world_center;
            if (!IsFiniteVec3(delta) || glm::length(delta) < 1.0e-12f)
                return false;
            world_dir = glm::normalize(delta);
        }
        const glm::mat3 inv = glm::inverse(glm::mat3(model_to_world));
        const glm::vec3 local = inv * world_dir;
        if (!IsFiniteVec3(local) || glm::length(local) < 1.0e-12f)
            return false;
        out_local_dir = glm::normalize(local);
        out_in_domain = true;
        return true;
    }

    inline bool ComputeImpostorViewFraming(const ImpostorCaptureView &view, const ImpostorBounds &bounds, ImpostorViewFraming &out) noexcept
    {
        if (!ValidateImpostorBounds(bounds))
            return false;
        const glm::vec3 center = (bounds.min + bounds.max) * 0.5f;
        const glm::vec3 half = (bounds.max - bounds.min) * 0.5f;
        float max_abs_right = 0.0f;
        float max_abs_up = 0.0f;
        float min_depth = std::numeric_limits<float>::infinity();
        float max_depth = -std::numeric_limits<float>::infinity();
        for (uint32_t x = 0u; x < 2u; ++x)
            for (uint32_t y = 0u; y < 2u; ++y)
                for (uint32_t z = 0u; z < 2u; ++z)
                {
                    const glm::vec3 corner = center + glm::vec3((x ? half.x : -half.x), (y ? half.y : -half.y), (z ? half.z : -half.z));
                    const glm::vec3 rel = corner - center;
                    max_abs_right = std::max(max_abs_right, std::fabs(glm::dot(rel, view.right)));
                    max_abs_up = std::max(max_abs_up, std::fabs(glm::dot(rel, view.up)));
                    const float depth = glm::dot(center - corner, view.direction);
                    min_depth = std::min(min_depth, depth);
                    max_depth = std::max(max_depth, depth);
                }
        const float half_extent = std::max(max_abs_right, max_abs_up);
        if (!std::isfinite(half_extent) || half_extent <= 1.0e-6f)
            return false;
        const float extent = half_extent * 1.02f;
        const float depth_pad = std::max((max_depth - min_depth) * 0.02f, 1.0e-4f);
        out.center = center;
        out.half_extent = extent;
        out.depth_min = min_depth - depth_pad;
        out.depth_max = max_depth + depth_pad;
        if (!(out.depth_min < out.depth_max))
            return false;
        return true;
    }

    inline float QuantizeImpostorDepth(const float depth, const float depth_min, const float depth_max) noexcept
    {
        if (!(depth_max > depth_min) || !std::isfinite(depth))
            return 0.0f;
        const float norm = glm::clamp((depth - depth_min) / (depth_max - depth_min), 0.0f, 1.0f);
        return std::round(norm * 255.0f) / 255.0f;
    }

    inline float DecodeImpostorDepth(const uint8_t byte, const float depth_min, const float depth_max) noexcept
    {
        return depth_min + (static_cast<float>(byte) / 255.0f) * (depth_max - depth_min);
    }

    inline glm::vec3 ReconstructImpostorLocalPosition(const ImpostorCaptureView &view,
                                                      const float u,
                                                      const float v,
                                                      const float linear_depth,
                                                      const ImpostorViewFraming &framing) noexcept
    {
        return framing.center
             + view.right * ((u * 2.0f - 1.0f) * framing.half_extent)
             + view.up * ((1.0f - 2.0f * v) * framing.half_extent)
             - view.direction * linear_depth;
    }

    inline glm::mat4 BuildImpostorCaptureMatrix(const ImpostorCaptureView &view, const ImpostorViewFraming &framing) noexcept
    {
        const float range = framing.depth_max - framing.depth_min;
        const float inv_extent = 1.0f / framing.half_extent;
        const float inv_range = 1.0f / range;
        glm::mat4 m(1.0f);
        m[0] = glm::vec4(view.right.x * inv_extent, -view.up.x * inv_extent, -view.direction.x * inv_range, 0.0f);
        m[1] = glm::vec4(view.right.y * inv_extent, -view.up.y * inv_extent, -view.direction.y * inv_range, 0.0f);
        m[2] = glm::vec4(view.right.z * inv_extent, -view.up.z * inv_extent, -view.direction.z * inv_range, 0.0f);
        m[3] = glm::vec4(-glm::dot(framing.center, view.right) * inv_extent,
                         glm::dot(framing.center, view.up) * inv_extent,
                         (glm::dot(framing.center, view.direction) - framing.depth_min) * inv_range,
                         1.0f);
        return m;
    }
}

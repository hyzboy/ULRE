#include<hgl/scene/impostor/ImpostorBillboard.h>

#include<glm/gtc/matrix_transform.hpp>
#include<cmath>

namespace hgl::scene::impostor
{
    namespace
    {
        bool IsFiniteMatrix(const glm::mat4 &m) noexcept
        {
            for (int column = 0; column < 4; ++column)
                for (int row = 0; row < 4; ++row)
                    if (!std::isfinite(m[column][row]))
                        return false;
            return true;
        }

        bool IsFiniteFraming(const ImpostorViewFraming &framing) noexcept
        {
            return IsFiniteVec3(framing.center)
                && std::isfinite(framing.half_extent)
                && std::isfinite(framing.depth_min)
                && std::isfinite(framing.depth_max)
                && framing.half_extent > 0.0f
                && framing.depth_min < framing.depth_max;
        }

        bool IsUnitOrthonormalView(const ImpostorCaptureView &view) noexcept
        {
            constexpr float kEpsilon = 1.0e-4f;
            return IsFiniteVec3(view.direction)
                && IsFiniteVec3(view.right)
                && IsFiniteVec3(view.up)
                && std::fabs(glm::length(view.direction) - 1.0f) <= kEpsilon
                && std::fabs(glm::length(view.right) - 1.0f) <= kEpsilon
                && std::fabs(glm::length(view.up) - 1.0f) <= kEpsilon
                && std::fabs(glm::dot(view.right, view.up)) <= kEpsilon
                && std::fabs(glm::dot(view.right, view.direction)) <= kEpsilon
                && std::fabs(glm::dot(view.up, view.direction)) <= kEpsilon
                && glm::dot(glm::cross(view.right, view.up), view.direction) > 1.0f - kEpsilon;
        }
    }

    bool BuildImpostorBillboardQuad(const ImpostorSnapshot &snapshot,
                                   const glm::mat4 &model_to_world,
                                   const ImpostorBillboardCamera &camera,
                                   const ImpostorOutsidePolicy policy,
                                   ImpostorBillboardQuad &out,
                                   ImpostorStatusReason *out_reason)
    {
        return BuildImpostorBillboardQuad(snapshot, model_to_world, camera, policy,
                                          ImpostorMissingViewPolicy::FallbackToModel, 0.0f,
                                          out, out_reason);
    }

    bool BuildImpostorBillboardQuad(const ImpostorSnapshot &snapshot,
                                   const glm::mat4 &model_to_world,
                                   const ImpostorBillboardCamera &camera,
                                   const ImpostorOutsidePolicy policy,
                                   const ImpostorMissingViewPolicy missing_policy,
                                   const float max_angle_deg,
                                   ImpostorBillboardQuad &out,
                                   ImpostorStatusReason *out_reason)
    {
        out = ImpostorBillboardQuad();
        if (out_reason)
            *out_reason = ImpostorStatusReason::None;

        if (!snapshot.IsValid()
         || !snapshot.HasChannel(ImpostorChannel::ShadedColor)
         || snapshot.framings.GetCount() != snapshot.layout.views.GetCount()
         || snapshot.layout.views.GetCount() <= 0)
        {
            if (out_reason)
                *out_reason = ImpostorStatusReason::ResourceNotReady;
            return false;
        }

        if (!IsFiniteMatrix(model_to_world) || !IsFiniteVec3(camera.position)
         || (camera.orthographic && !IsFiniteVec3(camera.forward)))
        {
            if (out_reason)
                *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }

        const glm::mat3 linear(model_to_world);
        const float determinant = glm::determinant(linear);
        const glm::vec3 axis_x = linear[0];
        const glm::vec3 axis_y = linear[1];
        const glm::vec3 axis_z = linear[2];
        const float len_x = glm::length(axis_x);
        const float len_y = glm::length(axis_y);
        const float len_z = glm::length(axis_z);
        if (!std::isfinite(determinant) || determinant <= 1.0e-12f
         || !(len_x > 1.0e-12f) || !(len_y > 1.0e-12f) || !(len_z > 1.0e-12f))
        {
            if (out_reason)
                *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }

        constexpr float kUniformTolerance = 1.0e-4f;
        const float max_len = (len_x > len_y ? (len_x > len_z ? len_x : len_z) : (len_y > len_z ? len_y : len_z));
        if (std::fabs(len_x - len_y) > kUniformTolerance * max_len
         || std::fabs(len_y - len_z) > kUniformTolerance * max_len
         || std::fabs(glm::dot(axis_x, axis_y)) > kUniformTolerance * len_x * len_y
         || std::fabs(glm::dot(axis_x, axis_z)) > kUniformTolerance * len_x * len_z
         || std::fabs(glm::dot(axis_y, axis_z)) > kUniformTolerance * len_y * len_z)
        {
            // 非均匀缩放会令捕获平面产生剪切/非正交基，不能由单四元数+轴缩放表达。
            if (out_reason)
                *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }
        const float uniform_scale = (len_x + len_y + len_z) / 3.0f;

        const glm::vec3 bounds_center = (snapshot.bounds.min + snapshot.bounds.max) * 0.5f;
        const glm::vec3 world_model_center = glm::vec3(model_to_world * glm::vec4(bounds_center, 1.0f));
        glm::vec3 local_direction(0.0f);
        bool direction_in_domain = false;
        if (!ComputeLocalViewDirection(model_to_world, world_model_center, camera.position,
                                       camera.orthographic, camera.forward,
                                       local_direction, direction_in_domain))
        {
            if (out_reason)
                *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }

        ImpostorViewSelection selection;
        if (!SelectImpostorView(snapshot.layout, local_direction, policy, selection))
        {
            if (out_reason)
                *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }

        out.selection = selection;
        if (selection.fallback_to_model)
        {
            out.draw_billboard = false;
            return true;
        }

        if (!snapshot.IsViewReady(selection.layer))
        {
            bool found_ready = false;
            uint32_t ready_layer = 0u;
            if (missing_policy == ImpostorMissingViewPolicy::NearestReadyWithinAngle
             && std::isfinite(max_angle_deg) && max_angle_deg >= 0.0f)
            {
                const float clamped_deg = max_angle_deg > 180.0f ? 180.0f : max_angle_deg;
                const float min_dot = std::cos(clamped_deg * 3.14159265358979323846f / 180.0f);
                float best_dot = min_dot - 1.0e-5f;
                for (int vi = 0; vi < snapshot.layout.views.GetCount(); ++vi)
                {
                    if (!snapshot.IsViewReady(static_cast<uint32_t>(vi)))
                        continue;
                    const float d = glm::dot(local_direction, snapshot.layout.views[vi].direction);
                    if (d >= min_dot && d > best_dot)
                    {
                        best_dot = d;
                        ready_layer = static_cast<uint32_t>(vi);
                        found_ready = true;
                    }
                }
            }
            if (!found_ready)
            {
                out.selection.fallback_to_model = true;
                out.draw_billboard = false;
                if (out_reason)
                    *out_reason = ImpostorStatusReason::ResourceNotReady;
                return true;
            }
            selection.layer = ready_layer;
            out.selection.layer = ready_layer;
        }

        const int layer_count = snapshot.layout.views.GetCount();
        if (selection.layer >= static_cast<uint32_t>(layer_count))
        {
            if (out_reason)
                *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }

        const ImpostorCaptureView &view = snapshot.layout.views[static_cast<int>(selection.layer)];
        const ImpostorViewFraming &framing = snapshot.framings[static_cast<int>(selection.layer)];
        if (!IsUnitOrthonormalView(view) || !IsFiniteFraming(framing) || view.layer != selection.layer)
        {
            if (out_reason)
                *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }

        out.layer = selection.layer;
        ImpostorViewBlendSelection blend;
        if (SelectImpostorViewWeighted(snapshot.layout, local_direction, policy,
                                       snapshot.view_states.GetData(),
                                       static_cast<uint32_t>(snapshot.view_states.GetCount()),
                                       missing_policy, max_angle_deg, blend) && !blend.fallback_to_model)
        {
            out.blend_count = blend.count;
            for (uint32_t bi = 0u; bi < 3u; ++bi)
            {
                out.blend_layers[bi] = blend.layers[bi];
                out.blend_weights[bi] = blend.weights[bi];
            }
        }
        else
        {
            out.blend_count = 1u;
            out.blend_layers[0] = selection.layer;
            out.blend_weights[0] = 1.0f;
        }
        out.local_center = framing.center;
        out.local_right = view.right;
        out.local_up = view.up;
        out.local_direction = view.direction;
        out.local_half_extent = framing.half_extent;
        out.local_depth = kImpostorPlanarLocalDepth;

        out.world_center = glm::vec3(model_to_world * glm::vec4(framing.center, 1.0f));
        out.world_right = glm::normalize(linear * view.right);
        out.world_up = glm::normalize(linear * view.up);
        out.world_direction = glm::normalize(linear * view.direction);
        out.world_half_extent = framing.half_extent * uniform_scale;

        if (!IsFiniteVec3(out.world_center) || !IsFiniteVec3(out.world_right)
         || !IsFiniteVec3(out.world_up) || !IsFiniteVec3(out.world_direction)
         || !std::isfinite(out.world_half_extent) || out.world_half_extent <= 0.0f
         || std::fabs(glm::dot(out.world_right, out.world_up)) > 1.0e-4f
         || std::fabs(glm::dot(out.world_right, out.world_direction)) > 1.0e-4f
         || std::fabs(glm::dot(out.world_up, out.world_direction)) > 1.0e-4f
         || glm::dot(glm::cross(out.world_right, out.world_up), out.world_direction) <= 1.0f - 1.0e-4f)
        {
            if (out_reason)
                *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }

        // 本地单位 quad 的 +X 映射图像向右，+Z 映射图像向上，UV 为 u=(x+1)/2，
        // v=(1-z)/2。四元数基列为 [-right, direction, up]，并把 X 轴缩放取负，
        // 使 world_offset = right*(x*half) + up*(z*half)，同时保持 +Y 正面朝向相机。
        const glm::mat3 basis(-out.world_right, out.world_direction, out.world_up);
        glm::quat rotation = glm::quat_cast(basis);
        const float rotation_len = glm::length(rotation);
        if (!(rotation_len > 1.0e-8f) || !std::isfinite(rotation_len))
        {
            if (out_reason)
                *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }
        rotation /= rotation_len;
        out.rotation = rotation;
        out.scale = glm::vec3(-out.world_half_extent, 1.0f, out.world_half_extent);
        out.draw_billboard = true;
        return true;
    }

    bool ApplyImpostorBillboardRow(const ImpostorBillboardQuad &quad,
                                  ssbo::InstanceTransformRow &row) noexcept
    {
        if (!quad.draw_billboard)
            return false;
        row = ssbo::InstanceTransformRow();
        row.position[0] = quad.world_center.x;
        row.position[1] = quad.world_center.y;
        row.position[2] = quad.world_center.z;
        row.rotation[0] = quad.rotation.x;
        row.rotation[1] = quad.rotation.y;
        row.rotation[2] = quad.rotation.z;
        row.rotation[3] = quad.rotation.w;
        row.scale[0] = quad.scale.x;
        row.scale[1] = quad.scale.y;
        row.scale[2] = quad.scale.z;
        row.texture_layer = quad.layer;
        row.flags = 0u;
        if (quad.blend_count > 1u)
        {
            // 世界尺寸 Billboard 不使用 pixel_size；借其两槽携带副视角权重，flags 携带层号。
            // bit31 标识混合；0..10 为第二层，11..21 为第三层。主层权重 = 1-w1-w2。
            const uint32_t l1 = quad.blend_layers[1] & 0x7FFu;
            const uint32_t l2 = (quad.blend_count > 2u ? quad.blend_layers[2] : 0u) & 0x7FFu;
            row.pixel_size[0] = quad.blend_weights[1];
            row.pixel_size[1] = quad.blend_count > 2u ? quad.blend_weights[2] : 0.0f;
            row.flags = 0x80000000u | l1 | (l2 << 11u);
        }
        return true;
    }

    bool ProjectImpostorLocalToUV(const ImpostorCaptureView &view,
                                 const ImpostorViewFraming &framing,
                                 const glm::vec3 &local_pos,
                                 float &out_u,
                                 float &out_v) noexcept
    {
        if (!IsUnitOrthonormalView(view) || !IsFiniteFraming(framing) || !IsFiniteVec3(local_pos))
            return false;
        const glm::vec3 offset = local_pos - framing.center;
        out_u = 0.5f + glm::dot(offset, view.right) / (2.0f * framing.half_extent);
        out_v = 0.5f - glm::dot(offset, view.up) / (2.0f * framing.half_extent);
        return std::isfinite(out_u) && std::isfinite(out_v);
    }

    float ComputeImpostorLocalDepth(const ImpostorCaptureView &view,
                                    const ImpostorViewFraming &framing,
                                    const glm::vec3 &local_pos) noexcept
    {
        if (!IsUnitOrthonormalView(view) || !IsFiniteFraming(framing) || !IsFiniteVec3(local_pos))
            return NAN;
        return glm::dot(framing.center - local_pos, view.direction);
    }
}

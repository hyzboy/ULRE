#pragma once

#include<hgl/scene/ssbo/InstanceTransform.h>
#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>

namespace hgl::scene
{
    /// CPU 参照实现，与 ShaderLibrary/module/vertex/helpers/instance_transform_helpers.glsl
    /// 逐条一致；用于测试、离线工具和未来导入器校验，不进入逐帧 CPU 实例路径。
    inline glm::mat3 InstanceQuatToBasis(const float rotation[4]) noexcept
    {
        const glm::quat q(rotation[3], rotation[0], rotation[1], rotation[2]); // w,x,y,z
        const float len2 = q.w * q.w + q.x * q.x + q.y * q.y + q.z * q.z;
        if (!(len2 > 1e-12f))
            return glm::mat3(1.0f);
        return glm::mat3_cast(glm::normalize(q));
    }

    inline glm::mat3 ComputeInstanceFacingBasis(const glm::vec3 &center,
                                                const glm::vec3 &camera_position,
                                                const glm::vec3 &camera_up,
                                                const glm::vec3 &camera_right,
                                                const glm::vec3 &fallback_forward,
                                                const bool orthographic = false,
                                                const glm::vec3 &camera_view_line = glm::vec3(0, 0, 1)) noexcept
    {
        glm::vec3 F = orthographic ? -camera_view_line : (camera_position - center);
        float len2 = glm::dot(F, F);
        if (len2 > 1e-12f)
            F *= glm::inversesqrt(len2);
        else
        {
            F = fallback_forward;
            len2 = glm::dot(F, F);
            F = (len2 > 1e-12f) ? F * glm::inversesqrt(len2) : glm::vec3(0, 0, 1);
        }

        // Project camera up onto the plane perpendicular to the facing direction.
        glm::vec3 U = camera_up - F * glm::dot(camera_up, F);
        float u2 = glm::dot(U, U);
        if (!(u2 > 1e-12f))
        {
            U = camera_right - F * glm::dot(camera_right, F);
            u2 = glm::dot(U, U);
        }
        if (!(u2 > 1e-12f))
        {
            const glm::vec3 axis = (glm::abs(F.z) < 0.9f) ? glm::vec3(0, 0, 1) : glm::vec3(1, 0, 0);
            U = axis - F * glm::dot(axis, F);
            u2 = glm::dot(U, U);
        }
        U *= glm::inversesqrt(u2);

        const glm::vec3 X = glm::normalize(glm::cross(F, U));
        return glm::mat3(X, F, U);
    }

    inline glm::mat3 ComputeInstanceScreenParallelBasis(const glm::vec3 &camera_up,
                                                        const glm::vec3 &camera_right,
                                                        const glm::vec3 &camera_view_line,
                                                        const glm::vec3 &fallback_forward) noexcept
    {
        glm::vec3 F = -camera_view_line;
        float f2 = glm::dot(F, F);
        if (!(f2 > 1e-12f))
        {
            F = fallback_forward;
            f2 = glm::dot(F, F);
        }
        F = (f2 > 1e-12f) ? F * glm::inversesqrt(f2) : glm::vec3(0, 1, 0);

        glm::vec3 U = camera_up - F * glm::dot(camera_up, F);
        float u2 = glm::dot(U, U);
        if (!(u2 > 1e-12f))
        {
            U = camera_right - F * glm::dot(camera_right, F);
            u2 = glm::dot(U, U);
        }
        if (!(u2 > 1e-12f))
        {
            const glm::vec3 axis = (std::abs(F.z) < 0.9f) ? glm::vec3(0, 0, 1) : glm::vec3(1, 0, 0);
            U = axis - F * glm::dot(axis, F);
            u2 = glm::dot(U, U);
        }
        U = (u2 > 1e-12f) ? U * glm::inversesqrt(u2) : glm::vec3(0, 0, 1);
        const glm::vec3 X = glm::normalize(glm::cross(F, U));
        return glm::mat3(X, F, U);
    }

    inline constexpr float kInstanceAxisLockedHorizontalThresholdSq = 1e-6f;

    inline glm::mat3 ComputeInstanceAxisLockedBasis(const glm::vec3 &center,
                                                    const glm::vec3 &camera_position,
                                                    const glm::vec3 &camera_right,
                                                    const glm::vec3 &fallback_forward,
                                                    const bool orthographic = false,
                                                    const glm::vec3 &camera_view_line = glm::vec3(0, 0, 1)) noexcept
    {
        // Cylindrical billboard: local +Y follows the horizontal direction toward
        // the camera; local +Z is locked to world +Z.
        const glm::vec3 lock_up(0, 0, 1);
        glm::vec3 F = orthographic ? -camera_view_line : (camera_position - center);
        glm::vec3 horizontal = F - lock_up * glm::dot(F, lock_up);
        float h2 = glm::dot(horizontal, horizontal);
        if (!(h2 > 1e-12f))
        {
            horizontal = fallback_forward - lock_up * glm::dot(fallback_forward, lock_up);
            h2 = glm::dot(horizontal, horizontal);
        }
        if (!(h2 > 1e-12f))
        {
            horizontal = camera_right - lock_up * glm::dot(camera_right, lock_up);
            h2 = glm::dot(horizontal, horizontal);
        }
        if (!(h2 > kInstanceAxisLockedHorizontalThresholdSq))
            horizontal = glm::vec3(0, 1, 0);
        else
            horizontal *= glm::inversesqrt(h2);

        const glm::vec3 X = glm::normalize(glm::cross(horizontal, lock_up));
        return glm::mat3(X, horizontal, lock_up);
    }

    inline void SetInstanceVelocityDirection(ssbo::InstanceTransformRow &row,
                                             const glm::vec3 &direction) noexcept
    {
        row.rotation[0] = direction.x;
        row.rotation[1] = direction.y;
        row.rotation[2] = direction.z;
        row.rotation[3] = 0.0f;
    }

    inline glm::mat3 ComputeInstanceVelocityBasis(const ssbo::InstanceTransformRow &row,
                                                  const glm::vec3 &center,
                                                  const glm::vec3 &camera_position,
                                                  const glm::vec3 &camera_up,
                                                  const glm::vec3 &camera_right,
                                                  const glm::vec3 &fallback_forward,
                                                  const bool orthographic = false,
                                                  const glm::vec3 &camera_view_line = glm::vec3(0, 0, 1)) noexcept
    {
        glm::vec3 F(row.rotation[0], row.rotation[1], row.rotation[2]);
        float f2 = glm::dot(F, F);
        if (!(f2 > 1e-12f))
        {
            // Zero velocity: fall back to the camera-facing orientation rather than NaN.
            return ComputeInstanceFacingBasis(center, camera_position, camera_up,
                                              camera_right, fallback_forward,
                                              orthographic, camera_view_line);
        }
        F *= glm::inversesqrt(f2);

        glm::vec3 U = camera_up - F * glm::dot(camera_up, F);
        float u2 = glm::dot(U, U);
        if (!(u2 > 1e-12f))
        {
            U = camera_right - F * glm::dot(camera_right, F);
            u2 = glm::dot(U, U);
        }
        if (!(u2 > 1e-12f))
        {
            const glm::vec3 axis = (std::abs(F.z) < 0.9f) ? glm::vec3(0, 0, 1) : glm::vec3(1, 0, 0);
            U = axis - F * glm::dot(axis, F);
            u2 = glm::dot(U, U);
        }
        U = (u2 > 1e-12f) ? U * glm::inversesqrt(u2) : glm::vec3(0, 0, 1);
        const glm::vec3 X = glm::normalize(glm::cross(F, U));
        return glm::mat3(X, F, U);
    }

    inline glm::mat3 ComputeInstanceBasis(const ssbo::InstanceTransformRow &row,
                                          const ssbo::InstanceTransformBatchConfig &config,
                                          const glm::vec3 &camera_position,
                                          const glm::vec3 &camera_up,
                                          const glm::vec3 &camera_right,
                                          const glm::vec3 &fallback_forward,
                                          const bool orthographic = false,
                                          const glm::vec3 &camera_view_line = glm::vec3(0, 0, 1)) noexcept
    {
        const glm::vec3 center(row.position[0], row.position[1], row.position[2]);
        switch (config.orientation)
        {
        case ssbo::InstanceOrientationMode::FaceCameraLocalY:
            return ComputeInstanceFacingBasis(center, camera_position,
                                              camera_up, camera_right, fallback_forward,
                                              orthographic, camera_view_line);
        case ssbo::InstanceOrientationMode::ScreenParallel:
            return ComputeInstanceScreenParallelBasis(camera_up, camera_right,
                                                      camera_view_line, fallback_forward);
        case ssbo::InstanceOrientationMode::AxisLocked:
            return ComputeInstanceAxisLockedBasis(center, camera_position, camera_right,
                                                  fallback_forward, orthographic, camera_view_line);
        case ssbo::InstanceOrientationMode::VelocityAligned:
            return ComputeInstanceVelocityBasis(row, center, camera_position, camera_up,
                                                camera_right, fallback_forward,
                                                orthographic, camera_view_line);
        case ssbo::InstanceOrientationMode::World:
        default:
            return InstanceQuatToBasis(row.rotation);
        }
    }

    inline glm::vec4 ComputeInstanceClipPosition(const glm::vec4 &local_pos,
                                                 const ssbo::InstanceTransformRow &row,
                                                 const ssbo::InstanceTransformBatchConfig &config,
                                                 const glm::vec3 &camera_position,
                                                 const glm::vec3 &camera_up,
                                                 const glm::vec3 &camera_right,
                                                 const glm::vec3 &fallback_forward,
                                                 const glm::mat4 &view_projection,
                                                 const glm::mat4 &projection,
                                                 const glm::vec2 &viewport_resolution,
                                                 const glm::vec3 &camera_view_line = glm::vec3(0, 0, 1)) noexcept
    {
        const glm::vec3 center(row.position[0], row.position[1], row.position[2]);
        const bool orthographic = projection[3][3] > 0.5f;
        const glm::mat3 basis = ComputeInstanceBasis(row, config, camera_position,
                                                     camera_up, camera_right, fallback_forward,
                                                     orthographic, camera_view_line);

        if (config.size == ssbo::InstanceSizeMode::World)
        {
            const glm::vec3 scaled = glm::vec3(local_pos.x * row.scale[0],
                                               local_pos.y * row.scale[1],
                                               local_pos.z * row.scale[2]);
            return view_projection * glm::vec4(center + basis * scaled, 1.0f);
        }

        // FixedPixelSize applies to the orientation-selected basis; local X/Z span
        // pixel_size at the instance center depth for every orientation mode.
        const glm::vec4 center_clip = view_projection * glm::vec4(center, 1.0f);
        if (!(center_clip.w > 1e-6f)
         || !(viewport_resolution.x > 0.0f) || !(viewport_resolution.y > 0.0f))
            return center_clip;

        const float px = glm::abs(projection[0][0]);
        const float py = glm::abs(projection[1][1]);
        if (!(px > 1e-6f) || !(py > 1e-6f))
            return center_clip;

        const float world_x = (2.0f * center_clip.w) / (px * viewport_resolution.x);
        const float world_y = (2.0f * center_clip.w) / (py * viewport_resolution.y);

        const float sx = (row.pixel_size[0] / (2.0f * config.reference_extent[0])) * world_x;
        const float sy = (row.pixel_size[1] / (2.0f * config.reference_extent[1])) * world_y;
        // FixedPixelSize: scale magnitude does not drive screen size; the sign of
        // scale.x mirrors local X (same convention as the World size path).
        const float mirror_x = (row.scale[0] < 0.0f) ? -1.0f : 1.0f;

        const glm::vec3 scaled = glm::vec3(local_pos.x * sx * mirror_x, local_pos.y * sy, local_pos.z * sy);
        return view_projection * glm::vec4(center + basis * scaled, 1.0f);
    }
}//namespace hgl::scene

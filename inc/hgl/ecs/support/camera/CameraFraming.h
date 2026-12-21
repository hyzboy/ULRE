#pragma once

#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/render/contracts/ViewportInfo.h>
#include<hgl/math/Vector.h>
#include<cmath>

namespace hgl::ecs
{
    /**
     * 相机取景/交互换算（纯数学，无世界状态）。
     *
     * 模型查看类相机（ViewModel/LookAt）的三个量都跟随相机参数与视口：
     * - 取景距离：由包围球半径与实际投影宽高比决定，固定 2×半径在窄视口会裁切；
     * - 平移比例：当前距离处每像素对应的世界尺寸（与 FOV、视口高度一致）；
     * - 缩放范围：随模型半径与近平面给出，而不是写死 1..100。
     */
    namespace CameraFraming
    {
        constexpr float kDefaultFramingMargin = 1.15f;
        constexpr float kDefaultAspect        = 16.0f / 9.0f;
        constexpr float kDegToRad             = 3.14159265358979323846f / 180.0f;

        /// 相机当前投影宽高比：优先 canvas（与 RefreshCameraInfo 的投影口径一致），
        /// 未初始化时退回 viewport，再退回 16:9。
        inline float GetAspectRatio(const CameraComponent &camera)
        {
            if (camera.viewport_info)
            {
                const ::hgl::render::ViewportInfo &vp = *camera.viewport_info;
                if (vp.canvas_resolution.x > 0u && vp.canvas_resolution.y > 0u)
                    return float(vp.canvas_resolution.x) / float(vp.canvas_resolution.y);
                if (vp.viewport_resolution.x > 0u && vp.viewport_resolution.y > 0u)
                    return float(vp.viewport_resolution.x) / float(vp.viewport_resolution.y);
            }

            return kDefaultAspect;
        }

        /// 包围球完整落入视锥所需的相机距离：取垂直/水平半视角较小者，再乘留白系数。
        /// 参数非法（半径<=0 / FOV 越界 / 宽高比<=0）返回 0。
        inline float ComputeDistanceForSphere(const float radius,
                                              const float fov_y_degrees,
                                              const float aspect,
                                              const float margin = kDefaultFramingMargin)
        {
            if (radius <= 0.0f || fov_y_degrees <= 0.0f || fov_y_degrees >= 180.0f
                || aspect <= 0.0f || margin <= 0.0f)
                return 0.0f;

            const float tan_half_v = std::tan(fov_y_degrees * 0.5f * kDegToRad);
            const float tan_half_h = tan_half_v * aspect;
            const float tan_min    = tan_half_v < tan_half_h ? tan_half_v : tan_half_h;

            // sin(atan(t)) = t / sqrt(1 + t²)
            const float sin_min = tan_min / std::sqrt(1.0f + tan_min * tan_min);
            if (sin_min <= 1e-6f)
                return 0.0f;

            return (radius / sin_min) * margin;
        }

        /// 当前距离处每屏幕像素对应的世界单位：2·d·tan(fovY/2) / viewport_height。
        inline float ComputeWorldUnitsPerPixel(const CameraComponent &camera)
        {
            if (camera.distance <= 0.0f || camera.fov <= 0.0f || camera.fov >= 180.0f)
                return 0.0f;

            const ::hgl::render::ViewportInfo *vp = camera.viewport_info;
            if (!vp || vp->viewport_resolution.y == 0u)
                return 0.0f;

            const float tan_half_v = std::tan(camera.fov * 0.5f * kDegToRad);
            return (2.0f * camera.distance * tan_half_v) / float(vp->viewport_resolution.y);
        }

        /// 以模型半径与近平面推导缩放范围：
        /// - 最近：半径的 5%，且不低于 2×近平面（避免钻进模型/穿过近裁剪面）；
        /// - 最远：半径的 100 倍；若当前取景距离更大（极窄视口），至少留出 4 倍余量。
        inline void ComputeDistanceRange(const float radius,
                                         const float near_plane,
                                         const float preferred_distance,
                                         float &out_min_distance,
                                         float &out_max_distance)
        {
            const float safe_radius = radius > 1e-5f ? radius : 1e-5f;
            const float near_safe   = near_plane > 0.0f ? near_plane * 2.0f : 1e-3f;

            float min_d = safe_radius * 0.05f;
            if (min_d < near_safe)
                min_d = near_safe;

            float max_d = safe_radius * 100.0f;
            if (preferred_distance > 0.0f && max_d < preferred_distance * 4.0f)
                max_d = preferred_distance * 4.0f;
            if (max_d < min_d * 10.0f)
                max_d = min_d * 10.0f;

            out_min_distance = min_d;
            out_max_distance = max_d;
        }

        inline float ClampDistance(const CameraComponent &camera, const float distance)
        {
            float min_d = camera.min_distance > 0.0f ? camera.min_distance : 1e-4f;
            float max_d = camera.max_distance > min_d ? camera.max_distance : min_d;
            if (distance < min_d) return min_d;
            if (distance > max_d) return max_d;
            return distance;
        }

        /**
         * 围绕包围球取景并记住聚焦目标（F 键重新聚焦用）。
         * 只改相机目标/距离/缩放范围并标脏；矩阵解算仍由 CameraSystem 完成。
         */
        inline bool FocusCameraOnSphere(CameraComponent *camera,
                                        const math::Vector3f &center,
                                        const float radius,
                                        const float margin = kDefaultFramingMargin)
        {
            if (!camera || radius <= 1e-5f)
                return false;

            const float aspect = GetAspectRatio(*camera);
            const float distance = ComputeDistanceForSphere(radius, camera->fov, aspect, margin);
            if (distance <= 0.0f)
                return false;

            float min_d = 0.0f;
            float max_d = 0.0f;
            ComputeDistanceRange(radius, camera->near_plane, distance, min_d, max_d);

            camera->focus_center = center;
            camera->focus_radius = radius;
            camera->min_distance = min_d;
            camera->max_distance = max_d;
            camera->target       = center;
            camera->distance     = distance < min_d ? min_d : (distance > max_d ? max_d : distance);
            camera->matrix_dirty = true;
            return true;
        }
    }//namespace CameraFraming
}//namespace hgl::ecs

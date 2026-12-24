#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/mtl/VertexShaderNodeConfig.h>
#include <hgl/mtl/contract/WaveRibbonContract.h>
#include <hgl/util/hash/FNV1a.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl::mtl
{
    /// Pure-static utility for resolving GLSL vertex stage module paths
    /// and querying transform properties from a VertexShaderNodeConfig.
    struct VertexNodeConfigResolver
    {
        /// 位置映射的分量数是否与 Stage 1 顶点输入模块一致。
        ///
        /// Stage 1 的 `stream_position_*` 由几何 VkFormat 决定，Stage 2 的映射由材质
        /// `position_mapping` 决定——两个所有者，彼此不可见。分量数不一致时生成器会
        /// 「成功」产出一份编不过的 GLSL（构造参数个数不匹配），错误还会指向 s2 模块，
        /// 极易误判。因此在发射期硬门，口径与 position_*.glsl 的
        /// `@ulre require GeometryAttribute Position Float N N` 同源。
        ///
        /// context：出错时指认来源（domain_name / mesh mode name）。
        static bool CheckPositionComponentCount(const VertexShaderNodeConfig &cfg,
                                                const uint32_t s1_component_count,
                                                const char *context) noexcept
        {
            const uint32_t required = GetPositionMappingComponentCount(cfg.position_mapping);
            if (required == s1_component_count)
                return true;

            MLogErrorF(ECSCore,"位置映射与顶点位置输入不匹配：position_mapping={} 需要 Position 分量数 {}，而 Stage 1 输入模块提供 {} 个分量（{}）",
                      hgl::serialize::EnumNameOf(cfg.position_mapping),
                      required, s1_component_count,
                      context ? context : "");
            return false;
        }

        static const char *GetMappingModulePath(const VertexShaderNodeConfig &cfg) noexcept
        {
            switch (cfg.position_mapping)
            {
            case PositionMappingMode::LiftXY_XY0:      return "module/vertex/position_lift_xy0.glsl";
            case PositionMappingMode::LiftXY_X0Y:      return "module/vertex/position_lift_x0y.glsl";
            case PositionMappingMode::LiftXY_0XY:      return "module/vertex/position_lift_0xy.glsl";
            case PositionMappingMode::NDCLift:          return "module/vertex/position_ndc_lift.glsl";
            case PositionMappingMode::ZeroOneToNDC:     return "module/vertex/position_zeroone_to_ndc.glsl";
            case PositionMappingMode::PixelToLocal:     return "module/vertex/position_pixel_to_local.glsl";
            case PositionMappingMode::Passthrough3D:    return "module/vertex/position_passthrough3d.glsl";
            case PositionMappingMode::WaveRibbonDeform: return "module/vertex/position_wave_ribbon.glsl";
            default:                                    return nullptr;   // 未映射的枚举值 = 映射缺失，调用方必须硬失败而非静默兜底
            }
        }

        static const char *GetStage3ModulePath(const VertexShaderNodeConfig &cfg) noexcept
        {
            if (cfg.orientation == OrientationMode::SplineMesh)
            {
                if (cfg.scale == ScaleMode::World)
                    return "module/vertex/transform_spline_mesh.glsl";
                return nullptr;
            }

            if (cfg.orientation == OrientationMode::SplineInstanced)
            {
                if (cfg.scale == ScaleMode::World)
                    return "module/vertex/transform_spline_instanced.glsl";
                return nullptr;
            }

            // 批量实例变换：朝向策略与尺寸策略正交，所有朝向都支持世界/固定像素尺寸。
            if (cfg.orientation == OrientationMode::InstanceFaceCameraLocalY)
            {
                if (cfg.scale == ScaleMode::World)
                    return "module/vertex/transform_instance_camera_facing.glsl";
                if (cfg.scale == ScaleMode::InstanceFixedPixelSize)
                    return "module/vertex/transform_instance_facing_fixed_pixels.glsl";
                return nullptr;
            }

            if (cfg.orientation == OrientationMode::InstanceScreenParallel)
            {
                if (cfg.scale == ScaleMode::World)
                    return "module/vertex/transform_instance_screen_parallel.glsl";
                if (cfg.scale == ScaleMode::InstanceFixedPixelSize)
                    return "module/vertex/transform_instance_screen_parallel_fixed_pixels.glsl";
                return nullptr;
            }

            if (cfg.orientation == OrientationMode::InstanceAxisLocked)
            {
                if (cfg.scale == ScaleMode::World)
                    return "module/vertex/transform_instance_axis_locked.glsl";
                if (cfg.scale == ScaleMode::InstanceFixedPixelSize)
                    return "module/vertex/transform_instance_axis_locked_fixed_pixels.glsl";
                return nullptr;
            }

            if (cfg.orientation == OrientationMode::InstanceSunFacingCard)
            {
                if (cfg.scale == ScaleMode::World)
                    return "module/vertex/transform_instance_sun_facing.glsl";
                return nullptr;
            }

            if (cfg.orientation == OrientationMode::InstanceVelocityAligned)
            {
                if (cfg.scale == ScaleMode::World)
                    return "module/vertex/transform_instance_velocity_aligned.glsl";
                if (cfg.scale == ScaleMode::InstanceFixedPixelSize)
                    return "module/vertex/transform_instance_velocity_aligned_fixed_pixels.glsl";
                return nullptr;
            }

            if (cfg.scale == ScaleMode::InstanceFixedPixelSize)
            {
                if (cfg.orientation == OrientationMode::World
                 || cfg.orientation == OrientationMode::InstanceWorld)
                    return "module/vertex/transform_instance_fixed_pixels.glsl";
                return nullptr;
            }

            if (cfg.orientation == OrientationMode::InstanceWorld
             && cfg.scale == ScaleMode::World)
                return "module/vertex/transform_instance_world.glsl";

            if (cfg.orientation == OrientationMode::CameraFacingFree
             || cfg.orientation == OrientationMode::CameraFacingAxisY)
            {
                return cfg.scale == ScaleMode::FixedPixelSize
                    ? "module/vertex/transform_camera_facing_fixed_pixels.glsl"
                    : "module/vertex/transform_camera_facing_world.glsl";
            }

            switch (cfg.projection)
            {
            case ProjectionMode::LocalToWorldOnly:      return "module/vertex/transform_l2w_only.glsl";
            case ProjectionMode::OrthoViewport:          return "module/vertex/transform_ortho_viewport.glsl";
            case ProjectionMode::OrthoThenLocalToWorld:  return "module/vertex/transform_ortho_then_l2w.glsl";
            case ProjectionMode::ClipPassthrough:        return "module/vertex/transform_clip_passthrough.glsl";
            case ProjectionMode::WorldCameraVP:
            default:                                    return "module/vertex/transform_world_camera_vp.glsl";
            }
        }

        static bool IsScreenLike(const VertexShaderNodeConfig &cfg) noexcept
        {
            if (cfg.input != VertexInputMode::Vec2Position
             && cfg.input != VertexInputMode::Vec2IntPosition)
                return false;

            switch (cfg.projection)
            {
            case ProjectionMode::LocalToWorldOnly:
            case ProjectionMode::OrthoViewport:
            case ProjectionMode::OrthoThenLocalToWorld:
            case ProjectionMode::ClipPassthrough:
                return true;
            case ProjectionMode::WorldCameraVP:
            default:
                return false;
            }
        }

        static uint64 GetHash(const VertexShaderNodeConfig &cfg) noexcept
        {
            hgl::hash::FNV1aHasher64 h;

            h << cfg.input
              << cfg.position_mapping
              << cfg.orientation
              << cfg.scale
              << cfg.projection;

            if (cfg.position_mapping == PositionMappingMode::WaveRibbonDeform)
                h << contract::WAVE_RIBBON_LAYOUT_VERSION;

            return h;
        }

        // ── Factory methods ──────────────────────────────────────────

        static VertexShaderNodeConfig FlatXY() noexcept
        {
            return Make2DNodeConfigNDC(true);
        }

        static VertexShaderNodeConfig WallXY() noexcept
        {
            VertexShaderNodeConfig cfg = Make2DNodeConfigNDC(true);
            cfg.position_mapping = PositionMappingMode::LiftXY_X0Y;
            return cfg;
        }

        static VertexShaderNodeConfig World3D() noexcept
        {
            return MakeDefault3DNodeConfig();
        }
    };
}

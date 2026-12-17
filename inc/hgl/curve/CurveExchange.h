#pragma once

#include <hgl/curve/CurveTypes.h>
#include <hgl/type/String.h>
#include <cstdint>

namespace hgl::curve
{
    enum class CurveExchangeStatus : uint8_t
    {
        Exact = 0,
        Approximated,
        Unsupported
    };

    struct CurveExchangeResult
    {
        CurveExchangeStatus status = CurveExchangeStatus::Exact;
        float max_error = 0.0f;
        AnsiString diagnostic;
    };

    struct CurveExchangeOptions
    {
        /// 目标世界单位缩放：ULRE 单位 -> 目标单位；Unreal 厘米场景常用 100。
        float unit_scale = 1.0f;
        /// Unreal 为左手系；true 时对 Y 取反并同步转换切线/旋转。
        bool unreal_left_handed = true;
        /// NURBS->Unreal 或自定义节点 NURBS->Blender 采样近似容差。
        float approximation_tolerance = 0.01f;
        uint32_t approximation_max_segments = 4096u;
        bool allow_approximation = true;
    };

    enum class BlenderSplineType : uint8_t
    {
        Poly = 0,
        Bezier,
        Nurbs
    };

    enum class BlenderHandleType : uint8_t
    {
        Free = 0,
        Aligned,
        Vector,
        Auto
    };

    struct BlenderPoint
    {
        math::Vector3f co{0.0f, 0.0f, 0.0f};
        math::Vector3f handle_left{0.0f, 0.0f, 0.0f};
        math::Vector3f handle_right{0.0f, 0.0f, 0.0f};
        BlenderHandleType handle_type = BlenderHandleType::Free;
        float weight = 1.0f;
    };

    /// Blender Curve Spline 数据视图：保留 Poly/Bezier/NURBS 可表达形式；不写 .blend 文件或插件。
    struct BlenderSplineData
    {
        BlenderSplineType type = BlenderSplineType::Poly;
        bool cyclic = false;
        uint32_t order_u = 0;
        bool use_endpoint_u = false;
        bool use_bezier_u = false;
        ValueArray<BlenderPoint> points;
    };

    enum class UnrealSplinePointType : uint8_t
    {
        Linear = 0,
        Curve,
        Constant,
        CurveClamped,
        CurveCustomTangent
    };

    /// 对应 FSplinePoint 的核心几何字段；切线对 Unreal 输入 key 域求导。
    struct UnrealSplinePoint
    {
        float input_key = 0.0f;
        math::Vector3f position{0.0f, 0.0f, 0.0f};
        math::Vector3f arrive_tangent{0.0f, 0.0f, 0.0f};
        math::Vector3f leave_tangent{0.0f, 0.0f, 0.0f};
        math::Vector3f rotation_euler_deg{0.0f, 0.0f, 0.0f};
        math::Vector3f scale{1.0f, 1.0f, 1.0f};
        UnrealSplinePointType type = UnrealSplinePointType::CurveCustomTangent;
    };

    struct UnrealSplineData
    {
        ValueArray<UnrealSplinePoint> points;
        bool closed_loop = false;
    };

    CurveExchangeStatus ConvertToBlender(const CurveData &curve,
                                         const CurveExchangeOptions &options,
                                         BlenderSplineData &out,
                                         CurveExchangeResult &result);

    CurveExchangeStatus ConvertFromBlender(const BlenderSplineData &data,
                                           const CurveExchangeOptions &options,
                                           CurveData &out,
                                           CurveExchangeResult &result);

    CurveExchangeStatus ConvertToUnreal(const CurveData &curve,
                                        const CurveExchangeOptions &options,
                                        UnrealSplineData &out,
                                        CurveExchangeResult &result);

    CurveExchangeStatus ConvertFromUnreal(const UnrealSplineData &data,
                                          const CurveExchangeOptions &options,
                                          CurveData &out,
                                          CurveExchangeResult &result);

    const char *GetCurveExchangeStatusName(CurveExchangeStatus status);
}//namespace hgl::curve

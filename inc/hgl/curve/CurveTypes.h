#pragma once

#include <hgl/math/Matrix.h>
#include <hgl/math/Vector.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::curve
{
    /// CPU 曲线 API 的确定性状态码。
    enum class CurveStatus : uint8_t
    {
        Ok = 0,
        InvalidKind,
        TooFewNodes,
        NonFinite,
        InvalidHandleMode,
        InvalidInterpMode,
        InvalidDegree,
        InvalidKnotVector,
        InvalidWeight,
        InvalidKey,
        InvalidScale,
        InvalidAttribute,
        InvalidParameter,
        Degenerate,
        ToleranceInvalid,
        SegmentLimitExceeded,
        InvalidIndex,
        NotFound,
        InvalidNodeId,
        DuplicateNodeId,
        HistoryEmpty,
        Unsupported
    };

    enum class CurveKind : uint8_t
    {
        Polyline = 0,
        CubicBezier,
        CubicHermite,
        Nurbs,

        Count
    };

    enum class CurveSpace : uint8_t
    {
        Curve3D = 0,
        Curve2D
    };

    /// Bezier 控制柄编辑模式；求值始终读取 handle_in/handle_out 偏移。
    enum class CurveHandleMode : uint8_t
    {
        Free = 0,
        Aligned,
        Vector,
        Auto
    };

    /// Hermite 节点对“从该节点到下一节点”的插值方式；封闭曲线末节点指向首节点。
    enum class CurveNodeInterp : uint8_t
    {
        Linear = 0,
        Constant,
        CurveCustom,
        CurveAuto,
        CurveClamped
    };

    struct CurveNodeAttributes
    {
        float width = 1.0f;
        float roll_rad = 0.0f;
        math::Vector3f scale{1.0f, 1.0f, 1.0f};
        /// 可选的欧拉旋转（度，XYZ 顺序）；用于交换元数据，不影响曲线几何求值。
        math::Vector3f rotation_euler_deg{0.0f, 0.0f, 0.0f};
    };

    /// 曲线节点。id 在文档内稳定；handle_* 是相对节点位置的偏移；Hermite 切线对局部段参数 u∈[0,1] 求导。
    struct CurveNode
    {
        uint32_t id = 0;
        math::Vector3f position{0.0f, 0.0f, 0.0f};
        math::Vector3f handle_in{0.0f, 0.0f, 0.0f};
        math::Vector3f handle_out{0.0f, 0.0f, 0.0f};
        CurveHandleMode handle_mode = CurveHandleMode::Free;
        math::Vector3f arrive_tangent{0.0f, 0.0f, 0.0f};
        math::Vector3f leave_tangent{0.0f, 0.0f, 0.0f};
        CurveNodeInterp interp = CurveNodeInterp::CurveAuto;
        float key = 0.0f;
        CurveNodeAttributes attributes;
    };

    /// 一条曲线的权威数据。每种曲线共用节点数组，weights/knots/degree 仅 NURBS 使用。
    struct CurveData
    {
        uint32_t schema_version = 1;
        CurveKind kind = CurveKind::Polyline;
        CurveSpace space = CurveSpace::Curve3D;
        bool closed = false;
        bool explicit_keys = false;
        uint32_t degree = 3;
        uint32_t source_flags = 0;
        ValueArray<CurveNode> nodes;
        ValueArray<float> weights;
        ValueArray<float> knots;
    };

    inline constexpr uint32_t kCurveMaxNodes = 4096;
    inline constexpr uint32_t kCurveMaxDegree = 64;

    CurveNode MakeCurveNode(const math::Vector3f &position,
                            const uint32_t id = 0,
                            const CurveNodeInterp interp = CurveNodeInterp::CurveAuto);

    /// 便捷构造：开放/闭合折线、Bezier、Hermite，自动分配 1..N 节点 ID。
    CurveData MakePolylineCurve(const math::Vector3f *points,
                                const uint32_t point_count,
                                const bool closed = false);
    CurveData MakeBezierCurve(const math::Vector3f *points,
                              const uint32_t point_count,
                              const bool closed = false);
    CurveData MakeHermiteCurve(const math::Vector3f *points,
                               const uint32_t point_count,
                               const bool closed = false);

    CurveStatus ValidateCurve(const CurveData &curve);
    uint32_t GetCurveSegmentCount(const CurveData &curve);

    /// 返回归一化参数 [0,1] 的内部断点（各段端点、NURBS 节点跨度边界），升序、包含 0 与 1。
    /// 返回 false 表示曲线非法或输出容量不足；失败时 clear out。
    bool GetCurveBreakpoints(const CurveData &curve, ValueArray<float> &out);

    /// 局部段求值，供路径/导出器访问单段；segment_t 限定 [0,1]。
    struct CurveSegmentEval
    {
        math::Vector3f position{0.0f, 0.0f, 0.0f};
        math::Vector3f derivative{0.0f, 0.0f, 0.0f};
        bool constant_hold = false;
    };

    CurveStatus EvaluateCurveSegment(const CurveData &curve,
                                     const uint32_t segment_index,
                                     const float segment_t,
                                     CurveSegmentEval &out);

    /// 归一化参数 t∈[0,1] 求值。未归一化切线见 derivative；零切线时 has_tangent=false。
    struct CurveEvalResult
    {
        math::Vector3f position{0.0f, 0.0f, 0.0f};
        math::Vector3f derivative{0.0f, 0.0f, 0.0f};
        math::Vector3f tangent{0.0f, 0.0f, 0.0f};
        float parameter = 0.0f;
        float native_parameter = 0.0f;
        uint32_t segment_index = 0;
        float segment_t = 0.0f;
        bool has_tangent = false;
        bool discontinuous = false;
    };

    CurveStatus EvaluateCurve(const CurveData &curve,
                              const float normalized_parameter,
                              CurveEvalResult &out);

    /// NURBS 专用原生参数域求值。
    CurveStatus EvaluateCurveNative(const CurveData &curve,
                                    const float native_parameter,
                                    CurveEvalResult &out);

    /// 节点属性在归一化参数 t 处线性插值；支持 roll/scale/width。
    CurveStatus EvaluateCurveAttributes(const CurveData &curve,
                                        const float normalized_parameter,
                                        CurveNodeAttributes &out);

    // CurveNurbs.cpp
    CurveStatus ValidateNurbs(const CurveData &curve);
    CurveData MakeNurbsCurve(const math::Vector3f *points,
                             const float *weights,
                             const uint32_t point_count,
                             const uint32_t degree,
                             const bool closed = false);
    /// 为开放 NURBS 生成 clamped uniform 节点向量；closed 生成 periodic uniform 节点向量。
    bool BuildNurbsKnots(const uint32_t control_count,
                         const uint32_t degree,
                         const bool closed,
                         ValueArray<float> &out_knots);
}//namespace hgl::curve

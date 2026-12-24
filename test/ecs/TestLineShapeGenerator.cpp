/**
 * LineShapeGenerator 纯 CPU 单元测试：形状段数、包围范围、颜色角色、确定性、参数校验。
 */

#include <hgl/ecs/support/line/LineShapeGenerator.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cmath>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }

    bool Near(const float a, const float b, const float eps = 1e-4f)
    {
        return std::fabs(a - b) <= eps;
    }

    bool IsFinite(const math::Vector3f &v)
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }

    bool AllFinite(const LineShapeGeometry &g)
    {
        for (int i = 0; i < g.segments.GetCount(); ++i)
        {
            const auto &s = g.segments[i];
            if (!IsFinite(s.from) || !IsFinite(s.to))
                return false;
        }
        return true;
    }

    bool WithinBox(const LineShapeGeometry &g, const math::Vector3f &half)
    {
        const float eps = 1e-4f;
        for (int i = 0; i < g.segments.GetCount(); ++i)
        {
            const auto &s = g.segments[i];
            for (const math::Vector3f &p : { s.from, s.to })
            {
                if (std::fabs(p.x) > half.x + eps || std::fabs(p.y) > half.y + eps || std::fabs(p.z) > half.z + eps)
                    return false;
            }
        }
        return true;
    }

    void TestBoxAndAxis()
    {
        LineShapeGeometry g;

        Check(BuildLineShape(MakeBoxShapeDesc({2.0f, 4.0f, 6.0f}), g), "LSG-1 Box 生成成功");
        Check(g.segments.GetCount() == 12, "LSG-1 Box 应有 12 条边");
        Check(WithinBox(g, {1.0f, 2.0f, 3.0f}), "LSG-1 Box 顶点应在尺寸范围内");
        Check(AllFinite(g), "LSG-1 Box 顶点应有限");

        bool all_primary = true;
        for (int i = 0; i < g.segments.GetCount(); ++i)
            all_primary = all_primary && g.segments[i].role == LineColorRole::Primary;
        Check(all_primary, "LSG-1 Box 颜色角色应全为 Primary");

        Check(BuildLineShape(MakeAxisShapeDesc(3.0f), g), "LSG-2 Axis 生成成功");
        Check(g.segments.GetCount() == 3, "LSG-2 Axis 应有 3 条线段");
        Check(g.segments[0].role == LineColorRole::AxisX
           && g.segments[1].role == LineColorRole::AxisY
           && g.segments[2].role == LineColorRole::AxisZ,
              "LSG-2 Axis 颜色角色应为 X/Y/Z");

        Check(!BuildLineShape(MakeBoxShapeDesc({0.0f, 1.0f, 1.0f}), g), "LSG-3 Box 零尺寸应失败");
        Check(g.segments.IsEmpty(), "LSG-3 失败后应清空输出");
        Check(!BuildLineShape(MakeAxisShapeDesc(-1.0f), g), "LSG-3 Axis 负长度应失败");
    }

    void TestRoundedBox()
    {
        LineShapeGeometry g;

        Check(BuildLineShape(MakeRoundedBoxShapeDesc({2.0f, 2.0f, 2.0f}, 0.0f, 4), g),
              "LSG-4 RoundedBox 半径 0 可生成");
        Check(g.segments.GetCount() == 12, "LSG-4 RoundedBox 半径 0 应退化为 12 边 Box");

        Check(BuildLineShape(MakeRoundedBoxShapeDesc({2.0f, 2.0f, 2.0f}, 0.2f, 4), g),
              "LSG-5 RoundedBox 生成成功");
        const uint32_t expected = 6u * (4u + 4u * 4u);
        Check(g.segments.GetCount() == static_cast<int>(expected),
              "LSG-5 RoundedBox 段数应为 6*(4 + 4*arc_segments)");
        Check(WithinBox(g, {1.0f, 1.0f, 1.0f}), "LSG-5 RoundedBox 顶点应在外接盒内");
        Check(AllFinite(g), "LSG-5 RoundedBox 顶点应有限");

        bool has_secondary = false;
        for (int i = 0; i < g.segments.GetCount(); ++i)
            has_secondary = has_secondary || g.segments[i].role == LineColorRole::Secondary;
        Check(has_secondary, "LSG-5 RoundedBox 圆角弧应使用 Secondary 角色");

        // 半径超过半尺寸时夹取，仍应成功且不越界。
        Check(BuildLineShape(MakeRoundedBoxShapeDesc({2.0f, 2.0f, 2.0f}, 5.0f, 2), g),
              "LSG-6 RoundedBox 过大半径应夹取后成功");
        Check(WithinBox(g, {1.0f, 1.0f, 1.0f}), "LSG-6 夹取后仍在外接盒内");

        Check(!BuildLineShape(MakeRoundedBoxShapeDesc({-1.0f, 1.0f, 1.0f}, 0.1f, 2), g),
              "LSG-7 RoundedBox 负尺寸应失败");
    }

    void TestSphereCapsuleCylinder()
    {
        LineShapeGeometry g;

        Check(BuildLineShape(MakeRoundedSphereShapeDesc(1.0f, 16, 2), g), "LSG-8 RoundedSphere 生成成功");
        Check(g.segments.GetCount() == 3 * 16 + 2 * 16, "LSG-8 RoundedSphere 段数应为 3 大圆 + 2 纬线环");
        Check(WithinBox(g, {1.0f, 1.0f, 1.0f}), "LSG-8 RoundedSphere 顶点应在半径范围内");

        Check(BuildLineShape(MakeCapsuleShapeDesc(0.5f, 1.0f, 12, 4), g), "LSG-9 Capsule 生成成功");
        Check(g.segments.GetCount() == 2 * 12 + 4 + 2 * 2 * ((12 + 1) / 2),
              "LSG-9 Capsule 段数应与环/母线/端弧公式一致");
        Check(AllFinite(g), "LSG-9 Capsule 顶点应有限");
        Check(WithinBox(g, {0.5f, 0.5f, 1.5f}), "LSG-9 Capsule 顶点应在半径+半高范围内");

        Check(BuildLineShape(MakeCylinderShapeDesc(0.5f, 1.0f, 12, 4), g), "LSG-10 Cylinder 生成成功");
        Check(g.segments.GetCount() == 2 * 12 + 4, "LSG-10 Cylinder 段数应为双环 + 竖线");
        Check(WithinBox(g, {0.5f, 0.5f, 1.0f}), "LSG-10 Cylinder 顶点应在范围内");

        Check(!BuildLineShape(MakeRoundedSphereShapeDesc(0.0f, 16, 2), g), "LSG-11 零半径球应失败");
        Check(!BuildLineShape(MakeCylinderShapeDesc(0.5f, 0.0f, 12, 4), g), "LSG-11 零高圆柱应失败");
    }

    void TestConeAndCamera()
    {
        LineShapeGeometry g;

        Check(BuildLineShape(MakeSpotlightConeShapeDesc(0.5f, 2.0f, 12, 4, false), g),
              "LSG-12 SpotlightCone 生成成功");
        Check(g.segments.GetCount() == 12 + 4, "LSG-12 SpotlightCone 段数应为基圆 + 母线");
        Check(WithinBox(g, {0.5f, 0.5f, 1.0f}), "LSG-12 SpotlightCone 顶点应在范围内");

        Check(BuildLineShape(MakeSpotlightConeShapeDesc(0.5f, 2.0f, 12, 4, true), g),
              "LSG-13 SpotlightCone 含轴线生成成功");
        Check(g.segments.GetCount() == 12 + 4 + 1, "LSG-13 SpotlightCone 轴线应多 1 段");

        Check(BuildLineShape(MakeCameraFrustumShapeDesc(60.0f, 16.0f / 9.0f, 0.1f, 10.0f), g),
              "LSG-14 CameraFrustum 生成成功");
        Check(g.segments.GetCount() == 12, "LSG-14 CameraFrustum 应为近/远矩形 8 边 + 4 侧棱");
        Check(AllFinite(g), "LSG-14 CameraFrustum 顶点应有限");

        bool has_near = false;
        bool has_far = false;
        for (int i = 0; i < g.segments.GetCount(); ++i)
        {
            const auto &s = g.segments[i];
            has_near = has_near || Near(s.from.z, -0.1f) || Near(s.to.z, -0.1f);
            has_far = has_far || Near(s.from.z, -10.0f) || Near(s.to.z, -10.0f);
        }
        Check(has_near && has_far, "LSG-14 CameraFrustum 应包含近平面与远平面 z 坐标");

        Check(BuildLineShape(MakeCameraShapeDesc(60.0f, 16.0f / 9.0f, 0.1f, 10.0f, 0.2f), g),
              "LSG-15 Camera 生成成功");
        Check(g.segments.GetCount() == 12 + 4 + 12, "LSG-15 Camera 段数应为视锥 + 机身棱线 + 机身盒");

        Check(!BuildLineShape(MakeCameraFrustumShapeDesc(0.0f, 1.0f, 0.1f, 10.0f), g),
              "LSG-16 非法 FOV 应失败");
        Check(!BuildLineShape(MakeCameraFrustumShapeDesc(60.0f, 1.0f, 10.0f, 0.1f), g),
              "LSG-16 far<=near 应失败");
    }

    void TestDirectionalShapes()
    {
        LineShapeGeometry g;

        Check(BuildLineShape(MakeLineSegmentShapeDesc({0.0f, 0.0f, 0.0f}, {2.0f, 0.0f, 0.0f}), g),
              "LSG-21 LineSegment 生成成功");
        Check(g.segments.GetCount() == 1, "LSG-21 LineSegment 应为 1 段");
        Check(Near(g.segments[0].from.x, 0.0f) && Near(g.segments[0].to.x, 2.0f),
              "LSG-21 LineSegment 端点应保持");
        Check(!BuildLineShape(MakeLineSegmentShapeDesc({1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f}), g),
              "LSG-21 LineSegment 零长度应失败");

        Check(BuildLineShape(MakeRayShapeDesc({1.0f, 2.0f, 3.0f}, {0.0f, 0.0f, 5.0f}, 2.0f), g),
              "LSG-22 Ray 生成成功");
        Check(g.segments.GetCount() == 1 && Near(g.segments[0].to.z, 5.0f) && Near(g.segments[0].to.x, 1.0f),
              "LSG-22 Ray 方向应归一化后按 length 延伸");
        Check(!BuildLineShape(MakeRayShapeDesc({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, 1.0f), g),
              "LSG-22 Ray 零方向应失败");
        Check(!BuildLineShape(MakeRayShapeDesc({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, 0.0f), g),
              "LSG-22 Ray 非正长度应失败");

        Check(BuildLineShape(MakeArrowShapeDesc({0.0f, 0.0f, 0.0f}, {2.0f, 0.0f, 0.0f}, 0.4f, 0.2f), g),
              "LSG-23 Arrow 生成成功");
        Check(g.segments.GetCount() == 9, "LSG-23 Arrow 应为 1 段主干 + 8 段箭头");
        Check(WithinBox(g, {2.0f, 0.2f, 0.2f}), "LSG-23 Arrow 顶点应在端点和宽度范围内");
        Check(!BuildLineShape(MakeArrowShapeDesc({0.0f, 0.0f, 0.0f}, {0.4f, 0.0f, 0.0f}, 0.4f, 0.2f), g),
              "LSG-23 Arrow 长度不足以容纳箭头应失败");
        Check(!BuildLineShape(MakeArrowShapeDesc({0.0f, 0.0f, 0.0f}, {2.0f, 0.0f, 0.0f}, 0.4f, 0.0f), g),
              "LSG-23 Arrow 零宽度应失败");

        Check(BuildLineShape(MakeDoubleArrowShapeDesc({0.0f, 0.0f, 0.0f}, {2.0f, 0.0f, 0.0f}, 0.4f, 0.2f), g),
              "LSG-24 DoubleArrow 生成成功");
        Check(g.segments.GetCount() == 17, "LSG-24 DoubleArrow 应为 1 段主干 + 两端各 8 段箭头");
        Check(WithinBox(g, {2.0f, 0.2f, 0.2f}), "LSG-24 DoubleArrow 顶点应在端点和宽度范围内");
        Check(!BuildLineShape(MakeDoubleArrowShapeDesc({0.0f, 0.0f, 0.0f}, {0.8f, 0.0f, 0.0f}, 0.4f, 0.2f), g),
              "LSG-24 DoubleArrow 长度不足以容纳两端箭头应失败");
    }

    void TestCurvesAndPlanes()
    {
        LineShapeGeometry g;

        Check(BuildLineShape(MakeCircleShapeDesc(2.0f, 16), g), "LSG-25 Circle 生成成功");
        Check(g.segments.GetCount() == 16, "LSG-25 Circle 段数等于 segments");
        Check(WithinBox(g, {2.0f, 2.0f, 0.0f}), "LSG-25 Circle 应在 XY 平面半径范围内");

        Check(BuildLineShape(MakeArcShapeDesc(2.0f, 0.0f, 90.0f, 4), g), "LSG-26 Arc 生成成功");
        Check(g.segments.GetCount() == 4, "LSG-26 Arc 段数等于 segments");
        Check(Near(g.segments[0].from.x, 2.0f) && Near(g.segments[0].from.y, 0.0f),
              "LSG-26 Arc 起点应在 +X");
        Check(Near(g.segments[3].to.x, 0.0f) && Near(g.segments[3].to.y, 2.0f),
              "LSG-26 Arc 终点应在 +Y");
        Check(BuildLineShape(MakeArcShapeDesc(1.0f, 0.0f, -90.0f, 4), g) && g.segments.GetCount() == 4,
              "LSG-26 Arc 应支持负扫角");
        Check(!BuildLineShape(MakeArcShapeDesc(1.0f, 0.0f, 0.0f, 4), g), "LSG-26 Arc 零扫角应失败");
        Check(!BuildLineShape(MakeArcShapeDesc(1.0f, 0.0f, 361.0f, 4), g), "LSG-26 Arc 扫角超过 360 应失败");

        Check(BuildLineShape(MakeSectorShapeDesc(2.0f, 0.0f, 90.0f, 4), g), "LSG-27 Sector 生成成功");
        Check(g.segments.GetCount() == 6, "LSG-27 Sector 应为弧 4 段 + 两条半径");
        Check(BuildLineShape(MakeSectorShapeDesc(2.0f, 0.0f, 360.0f, 8), g), "LSG-27 Sector 满圆生成成功");
        Check(g.segments.GetCount() == 8, "LSG-27 Sector 满圆不应产生退化半径");

        Check(BuildLineShape(MakeRectangleShapeDesc(4.0f, 2.0f), g), "LSG-28 Rectangle 生成成功");
        Check(g.segments.GetCount() == 4 && WithinBox(g, {2.0f, 1.0f, 0.0f}), "LSG-28 Rectangle 应为 XY 平面矩形");

        Check(BuildLineShape(MakePlaneGridShapeDesc(2.0f, 3.0f, 2, 2), g), "LSG-29 PlaneGrid 生成成功");
        Check(g.segments.GetCount() == 6, "LSG-29 PlaneGrid 应为 (sx+1)+(sy+1) 条网格线");
        uint32_t primary = 0;
        uint32_t secondary = 0;
        for (int i = 0; i < g.segments.GetCount(); ++i)
        {
            if (g.segments[i].role == LineColorRole::Primary) ++primary;
            if (g.segments[i].role == LineColorRole::Secondary) ++secondary;
        }
        Check(primary == 4 && secondary == 2, "LSG-29 PlaneGrid 外边界 Primary、内部 Secondary");
        Check(WithinBox(g, {1.0f, 1.5f, 0.0f}), "LSG-29 PlaneGrid 应在指定尺寸范围内");
        Check(!BuildLineShape(MakePlaneGridShapeDesc(2.0f, 2.0f, 0, 2), g), "LSG-29 PlaneGrid 零细分应失败");
        Check(BuildLineShape(MakePlaneGridShapeDesc(2.0f, 2.0f, 1000, 1000), g) && g.segments.GetCount() == 130,
              "LSG-29 PlaneGrid 细分应夹取上界");
    }

    void TestVolumeAndMarkerShapes()
    {
        LineShapeGeometry g;

        Check(BuildLineShape(MakeTruncatedConeShapeDesc(0.5f, 0.25f, 2.0f, 12, 4), g), "LSG-30 TruncatedCone 生成成功");
        Check(g.segments.GetCount() == 12 + 12 + 4, "LSG-30 TruncatedCone 应为上下环 + 母线");
        Check(WithinBox(g, {0.5f, 0.5f, 1.0f}), "LSG-30 TruncatedCone 应在尺寸范围内");
        Check(BuildLineShape(MakeTruncatedConeShapeDesc(0.5f, 0.0f, 2.0f, 12, 4), g) && g.segments.GetCount() == 12 + 4,
              "LSG-30 TruncatedCone 零上半径只生成下环与母线");
        Check(!BuildLineShape(MakeTruncatedConeShapeDesc(0.0f, 0.0f, 1.0f, 12, 4), g),
              "LSG-30 TruncatedCone 两端半径均为零应失败");
        Check(!BuildLineShape(MakeTruncatedConeShapeDesc(-0.5f, 0.2f, 1.0f, 12, 4), g),
              "LSG-30 TruncatedCone 负半径应失败");

        Check(BuildLineShape(MakePyramidShapeDesc(2.0f, 4.0f, 2.0f), g), "LSG-31 Pyramid 生成成功");
        Check(g.segments.GetCount() == 8 && WithinBox(g, {1.0f, 2.0f, 1.0f}), "LSG-31 Pyramid 应为底 4 边 + 4 棱");
        Check(!BuildLineShape(MakePyramidShapeDesc(0.0f, 1.0f, 1.0f), g), "LSG-31 Pyramid 零底宽应失败");

        Check(BuildLineShape(MakeTruncatedPyramidShapeDesc(2.0f, 2.0f, 1.0f, 1.0f, 2.0f), g), "LSG-32 TruncatedPyramid 生成成功");
        Check(g.segments.GetCount() == 12 && WithinBox(g, {1.0f, 1.0f, 1.0f}), "LSG-32 TruncatedPyramid 应为上下矩形 + 4 侧棱");
        Check(!BuildLineShape(MakeTruncatedPyramidShapeDesc(1.0f, 1.0f, 0.0f, 1.0f, 1.0f), g),
              "LSG-32 TruncatedPyramid 零顶宽应失败");

        Check(BuildLineShape(MakeCrossShapeDesc(0.5f), g), "LSG-33 Cross 生成成功");
        Check(g.segments.GetCount() == 3 && WithinBox(g, {0.5f, 0.5f, 0.5f}), "LSG-33 Cross 应为 3 条过原点线段");
        Check(!BuildLineShape(MakeCrossShapeDesc(0.0f), g), "LSG-33 Cross 零半长应失败");

        Check(BuildLineShape(MakeDiamondShapeDesc({2.0f, 4.0f, 6.0f}), g), "LSG-34 Diamond 生成成功");
        Check(g.segments.GetCount() == 12 && WithinBox(g, {1.0f, 2.0f, 3.0f}), "LSG-34 Diamond 应为 12 边八面体");
        Check(!BuildLineShape(MakeDiamondShapeDesc({1.0f, 0.0f, 1.0f}), g), "LSG-34 Diamond 零尺寸应失败");

        Check(BuildLineShape(MakeMarkerShapeDesc(0.25f, 1.0f), g), "LSG-35 Marker 生成成功");
        Check(g.segments.GetCount() == 24 + 4, "LSG-35 Marker 应为环 + 4 条汇聚线");
        Check(WithinBox(g, {0.25f, 0.25f, 1.0f}), "LSG-35 Marker 应在半径/高度范围内");
        Check(!BuildLineShape(MakeMarkerShapeDesc(0.25f, -1.0f), g), "LSG-35 Marker 负高度应失败");

        LineShapeDesc compound;
        compound.type = LineShapeType::Compound;
        compound.compound_part_count = 1;
        compound.compound_parts[0].type = LineShapeType::Diamond;
        compound.compound_parts[0].params.diamond.size = {1.0f, 1.0f, 1.0f};
        Check(BuildLineShape(compound, g) && g.segments.GetCount() == 12, "LSG-36 Compound 应支持新形状类型");
    }

    void TestPathsTorusAndRings()
    {
        LineShapeGeometry g;
        const math::Vector3f line[3] = {{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {2.0f, 0.0f, 0.0f}};

        Check(BuildLineShape(MakePolylineShapeDesc(line, 3, false), g), "LSG-37 Polyline 生成成功");
        Check(g.segments.GetCount() == 2, "LSG-37 开放折线应为 2 段");
        Check(BuildLineShape(MakePolylineShapeDesc(line, 3, true), g) && g.segments.GetCount() == 3,
              "LSG-37 闭合折线应补末点到首点");
        const math::Vector3f duplicate[3] = {{0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}};
        Check(BuildLineShape(MakePolylineShapeDesc(duplicate, 3, false), g) && g.segments.GetCount() == 1,
              "LSG-37 Polyline 应跳过零长度相邻段");
        Check(!BuildLineShape(MakePolylineShapeDesc(line, 1, false), g), "LSG-37 Polyline 少于 2 点应失败");
        LineShapeDesc too_many = MakePolylineShapeDesc(line, 3, false);
        too_many.params.polyline.point_count = kLineShapeMaxPolylinePoints + 1;
        Check(!BuildLineShape(too_many, g), "LSG-37 Polyline 超过容量应失败");
        const math::Vector3f all_same[2] = {{1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f}};
        Check(!BuildLineShape(MakePolylineShapeDesc(all_same, 2, false), g), "LSG-37 Polyline 全退化为一点应失败");

        Check(BuildLineShape(MakePathArrowShapeDesc(line, 3, 0.2f, false), g), "LSG-38 PathArrow 生成成功");
        Check(g.segments.GetCount() == 2 + 8, "LSG-38 PathArrow 默认仅在终点加 8 段箭头");
        Check(BuildLineShape(MakePathArrowShapeDesc(line, 3, 0.2f, true), g), "LSG-38 PathArrow 每段箭头生成成功");
        Check(g.segments.GetCount() == 2 + 16, "LSG-38 PathArrow 每段应有 2 个箭头");
        const math::Vector3f short_path[2] = {{0.0f, 0.0f, 0.0f}, {0.15f, 0.0f, 0.0f}};
        Check(!BuildLineShape(MakePathArrowShapeDesc(short_path, 2, 0.2f, false), g),
              "LSG-38 PathArrow 末端不足以容纳箭头应失败");

        Check(BuildLineShape(MakeTorusShapeDesc(1.0f, 0.25f, 12, 6, 4), g), "LSG-39 Torus 生成成功");
        Check(g.segments.GetCount() == 4 * 12 + 4 * 6, "LSG-39 Torus 应为 4 条纬线 + section_count 个截面");
        Check(WithinBox(g, {1.25f, 1.25f, 0.25f}), "LSG-39 Torus 应在外半径与副半径范围内");
        Check(!BuildLineShape(MakeTorusShapeDesc(1.0f, 1.0f, 12, 6, 4), g), "LSG-39 Torus minor>=major 应失败");
        Check(!BuildLineShape(MakeTorusShapeDesc(1.0f, 0.0f, 12, 6, 4), g), "LSG-39 Torus 零副半径应失败");

        Check(BuildLineShape(MakeRotationRingsShapeDesc(1.0f, 12, 360.0f), g), "LSG-40 RotationRings 生成成功");
        Check(g.segments.GetCount() == 36, "LSG-40 RotationRings 应为 3 个环");
        uint32_t role_counts[6] = {0, 0, 0, 0, 0, 0};
        for (int i = 0; i < g.segments.GetCount(); ++i)
        {
            const size_t r = static_cast<size_t>(g.segments[i].role);
            if (r < 6) ++role_counts[r];
        }
        Check(role_counts[size_t(LineColorRole::AxisX)] == 12
           && role_counts[size_t(LineColorRole::AxisY)] == 12
           && role_counts[size_t(LineColorRole::AxisZ)] == 12,
              "LSG-40 RotationRings 应分别使用 X/Y/Z 角色");
        Check(BuildLineShape(MakeRotationRingsShapeDesc(1.0f, 12, 90.0f), g) && g.segments.GetCount() == 36,
              "LSG-40 RotationRings 开口仍生成三段圆弧");
        Check(!BuildLineShape(MakeRotationRingsShapeDesc(1.0f, 12, 0.0f), g), "LSG-40 RotationRings 零扫角应失败");
        Check(!BuildLineShape(MakeRotationRingsShapeDesc(1.0f, 12, 361.0f), g), "LSG-40 RotationRings 超过 360 应失败");
    }

    void TestRetroCamera()
    {
        LineShapeGeometry g;
        Check(BuildLineShape(MakeRetroCameraShapeDesc(0.5f), g), "LSG-41 RetroCamera 生成成功");
        Check(g.segments.GetCount() == 12 + 2 * (2 * 24 + 4) + (2 * 24 + 4),
              "LSG-41 RetroCamera 应为机身盒 + 两个胶卷圆柱 + 镜头截锥");
        Check(AllFinite(g), "LSG-41 RetroCamera 顶点应有限");
        Check(WithinBox(g, {0.35f, 0.5125f, 0.55f}), "LSG-41 RetroCamera 应在外接范围内");
        Check(!WithinBox(g, {0.36f, 0.58f, 0.26f}),
              "LSG-41 RetroCamera 应超出机身前后范围（胶卷与镜头）");

        uint32_t roles[6] = {0, 0, 0, 0, 0, 0};
        bool lens_only_front = true;
        bool reel_above_body = true;
        float min_z = 1e9f;
        float max_z = -1e9f;
        float max_y = -1e9f;
        for (int i = 0; i < g.segments.GetCount(); ++i)
        {
            const auto &s = g.segments[i];
            const size_t r = static_cast<size_t>(s.role);
            if (r < 6) ++roles[r];
            min_z = s.from.z < min_z ? s.from.z : min_z;
            min_z = s.to.z < min_z ? s.to.z : min_z;
            max_z = s.from.z > max_z ? s.from.z : max_z;
            max_z = s.to.z > max_z ? s.to.z : max_z;
            max_y = s.from.y > max_y ? s.from.y : max_y;
            max_y = s.to.y > max_y ? s.to.y : max_y;
            if (s.role == LineColorRole::Accent)
                lens_only_front = lens_only_front && s.from.z <= -0.25f + 1e-4f && s.to.z <= -0.25f + 1e-4f;
            if (s.role == LineColorRole::Secondary)
                reel_above_body = reel_above_body && s.from.y >= 0.1625f - 1e-4f && s.to.y >= 0.1625f - 1e-4f;
        }
        Check(Near(min_z, -0.55f) && Near(max_z, 0.3125f) && Near(max_y, 0.5125f),
              "LSG-41 RetroCamera 镜头前端 z、胶卷后缘与顶部范围正确");
        Check(reel_above_body, "LSG-41 RetroCamera 胶卷应位于机身顶部上方");
        Check(roles[size_t(LineColorRole::Primary)] == 12
           && roles[size_t(LineColorRole::Secondary)] == 104
           && roles[size_t(LineColorRole::Accent)] == 52,
              "LSG-41 RetroCamera 机身/胶卷/镜头颜色角色数量正确");
        Check(lens_only_front, "LSG-41 RetroCamera 镜头应全部位于机身前端 -Z");
        Check(!BuildLineShape(MakeRetroCameraShapeDesc(0.0f), g), "LSG-41 RetroCamera 零机身尺度应失败");
        LineShapeDesc bad = MakeRetroCameraShapeDesc(0.5f);
        bad.params.retro_camera.lens_length_scale = 0.0f;
        Check(!BuildLineShape(bad, g), "LSG-41 RetroCamera 零镜头比例应失败");
    }

    void TestCompoundAndDeterminism()
    {
        LineShapeDesc compound;
        compound.type = LineShapeType::Compound;
        compound.compound_part_count = 2;

        compound.compound_parts[0].type = LineShapeType::Box;
        compound.compound_parts[0].params.box.size = {1.0f, 1.0f, 1.0f};

        compound.compound_parts[1].type = LineShapeType::Axis;
        compound.compound_parts[1].params.axis.length = 1.0f;
        compound.compound_parts[1].local_matrix = math::TranslateMatrix(10.0f, 0.0f, 0.0f);

        LineShapeGeometry g;
        Check(BuildLineShape(compound, g), "LSG-17 Compound 生成成功");
        Check(g.segments.GetCount() == 12 + 3, "LSG-17 Compound 段数应为子形状之和");

        bool translated = false;
        for (int i = 12; i < g.segments.GetCount(); ++i)
        {
            const auto &s = g.segments[i];
            if (Near(s.from.x, 10.0f) && Near(s.to.x, 11.0f))
                translated = true;
        }
        Check(translated, "LSG-17 Compound 子部件局部矩阵应生效");

        LineShapeGeometry g2;
        Check(BuildLineShape(compound, g2), "LSG-18 第二次生成成功");
        bool same = g2.segments.GetCount() == g.segments.GetCount();
        for (int i = 0; same && i < g.segments.GetCount(); ++i)
        {
            const auto &a = g.segments[i];
            const auto &b = g2.segments[i];
            same = Near(a.from.x, b.from.x) && Near(a.from.y, b.from.y) && Near(a.from.z, b.from.z)
                && Near(a.to.x, b.to.x) && Near(a.to.y, b.to.y) && Near(a.to.z, b.to.z)
                && a.role == b.role;
        }
        Check(same, "LSG-18 生成器输出应确定一致");

        compound.compound_part_count = 0;
        Check(!BuildLineShape(compound, g), "LSG-19 空 Compound 应失败");
        compound.compound_part_count = kLineShapeMaxCompoundParts + 1;
        Check(!BuildLineShape(compound, g), "LSG-19 超量 Compound 应失败");

        compound.compound_part_count = 1;
        compound.compound_parts[0].type = LineShapeType::Compound;
        Check(!BuildLineShape(compound, g), "LSG-19 嵌套 Compound 应拒绝");

        // 世界矩阵通过 BuildLineShapePart 应用。
        LineShapePart part;
        part.type = LineShapeType::Box;
        part.params.box.size = {2.0f, 2.0f, 2.0f};
        part.local_matrix = math::TranslateMatrix(5.0f, 0.0f, 0.0f);
        ValueArray<LineSegmentData> segs;
        Check(BuildLineShapePart(part, math::ScaleMatrix(2.0f), segs), "LSG-20 BuildLineShapePart 成功");
        bool scaled_translated = false;
        for (int i = 0; i < segs.GetCount(); ++i)
        {
            const auto &s = segs[i];
            if (Near(s.from.x, 8.0f) || Near(s.from.x, 12.0f) || Near(s.to.x, 8.0f) || Near(s.to.x, 12.0f))
                scaled_translated = true;
        }
        Check(scaled_translated, "LSG-20 父矩阵与子局部矩阵应组合应用");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestLineShapeGenerator"));

    TestBoxAndAxis();
    TestRoundedBox();
    TestSphereCapsuleCylinder();
    TestConeAndCamera();
    TestDirectionalShapes();
    TestCurvesAndPlanes();
    TestVolumeAndMarkerShapes();
    TestPathsTorusAndRings();
    TestRetroCamera();
    TestCompoundAndDeterminism();

    if (g_failed > 0)
    {
        GLogError(u8"[TestLineShapeGenerator] FAIL: %d/%d checks failed", g_failed, g_checks);
        return 1;
    }

    GLogInfo(u8"[TestLineShapeGenerator] PASS: %d checks", g_checks);
    return 0;
}

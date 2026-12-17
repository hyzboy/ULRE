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
    TestCompoundAndDeterminism();

    if (g_failed > 0)
    {
        GLogError(u8"[TestLineShapeGenerator] FAIL: %d/%d checks failed", g_failed, g_checks);
        return 1;
    }

    GLogInfo(u8"[TestLineShapeGenerator] PASS: %d checks", g_checks);
    return 0;
}

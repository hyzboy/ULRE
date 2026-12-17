// 场景可编辑折线/曲线系统展示：CPU 曲线 + 控制叠加层 + 轨迹框架，复用原生 1px LineList 合并绘制。
// Scene curve showcase: Polyline/Bezier/Hermite/NURBS, edit/undo/redo, stable frames and palette line layers.

#include <hgl/app/WorkManager.h>
#include <hgl/app/AppExit.h>
#include "../Shared/ExampleBoundedRun.h"
#include <hgl/color/Color.h>
#include <hgl/log/Log.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/String.h>

#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/ecs/support/curve/SceneCurveManager.h>
#include <hgl/ecs/support/curve/SceneCurveSystems.h>
#include <hgl/curve/CurveDocument.h>
#include <hgl/curve/CurvePath.h>
#if ULRE_ENABLE_PROFILING
#include <hgl/ecs/support/debug/ProfOverlaySystem.h>
#endif

#include <hgl/vk/VKRenderTargetSwapchain.h>
#include <hgl/vk/VKTextureReadback.h>
#include <hgl/vk/Format.h>
#include <hgl/util/hash/FNV1a.h>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <cmath>
#include <cstring>
#include <cstdlib>

using namespace hgl::app;
using namespace hgl::graph;
using namespace hgl::vk;
using namespace hgl::mtl;

using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;
using namespace hgl::curve;

namespace
{
    constexpr uint32_t EXPECTED_CURVE_COUNT = 6u;
    constexpr float SELFCHECK_CLEAR_RGB[3] = { 0.2f, 0.2f, 0.2f };
    constexpr float SELFCHECK_CLEAR_TOLERANCE = 0.03f;

    struct SelfCheckRGB
    {
        float r = 0.0f;
        float g = 0.0f;
        float b = 0.0f;
    };

    bool DecodeSelfCheckRGB(const VkFormat format, const uint8_t *px, SelfCheckRGB &out)
    {
        switch (format)
        {
            case VK_FORMAT_R8G8B8A8_UNORM:
            case VK_FORMAT_R8G8B8A8_SRGB:
                out = { float(px[0]) / 255.0f, float(px[1]) / 255.0f, float(px[2]) / 255.0f };
                return true;
            case VK_FORMAT_B8G8R8A8_UNORM:
            case VK_FORMAT_B8G8R8A8_SRGB:
                out = { float(px[2]) / 255.0f, float(px[1]) / 255.0f, float(px[0]) / 255.0f };
                return true;
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            {
                uint32_t v = 0;
                std::memcpy(&v, px, sizeof(v));
                out = { float(v & 1023u) / 1023.0f,
                        float((v >> 10) & 1023u) / 1023.0f,
                        float((v >> 20) & 1023u) / 1023.0f };
                return true;
            }
            case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            {
                uint32_t v = 0;
                std::memcpy(&v, px, sizeof(v));
                out = { float((v >> 20) & 1023u) / 1023.0f,
                        float((v >> 10) & 1023u) / 1023.0f,
                        float(v & 1023u) / 1023.0f };
                return true;
            }
            default:
                return false;
        }
    }

    float MaxRGBDelta(const SelfCheckRGB &a, const SelfCheckRGB &b)
    {
        const float dr = std::fabs(a.r - b.r);
        const float dg = std::fabs(a.g - b.g);
        const float db = std::fabs(a.b - b.b);
        return dr > dg ? (dr > db ? dr : db) : (dg > db ? dg : db);
    }

    CurveColorScheme MakeCurveColors(const COLOR body,
                                     const COLOR control = COLOR::LightGray,
                                     const COLOR node = COLOR::White,
                                     const COLOR handle = COLOR::Cyan)
    {
        CurveColorScheme colors{};
        colors.palette_index[size_t(CurveLineRole::Body)] = static_cast<uint8_t>(body);
        colors.palette_index[size_t(CurveLineRole::ControlPolygon)] = static_cast<uint8_t>(control);
        colors.palette_index[size_t(CurveLineRole::Node)] = static_cast<uint8_t>(node);
        colors.palette_index[size_t(CurveLineRole::Handle)] = static_cast<uint8_t>(handle);
        return colors;
    }
}

class RenderSceneCurvesApp : public WorkObject
{
private:
    ECSContext *ecs_context = nullptr;
    SceneCurveManager *curve_manager = nullptr;
    Entity *camera_entity = nullptr;

    CurveHandle bezier_handle;
    CurveHandle trajectory_handle;
    uint32_t bezier_mid_node_id = 0;

    ulre_example::BoundedRun bounded_run_{"SC"};
    bool selfcheck = false;
    uint32_t selfcheck_frame = 0;
    uint32_t selfcheck_samples = 0;
    uint64_t selfcheck_first_hash = 0;
    uint64_t selfcheck_rebuild_baseline = 0;

    CurveHandle AddCurve(const CurveData &curve,
                         const glm::vec3 &position,
                         const CurveColorScheme &colors)
    {
        const CurveHandle handle = curve_manager->CreateCurve(curve, colors, math::TranslateMatrix(position.x, position.y, position.z));
        if (!handle.IsValid())
            GLogError(u8"[SC] CreateCurve failed (kind=%d)", int(curve.kind));
        return handle;
    }

    bool InitCurves()
    {
        curve_manager = GetSceneCurveManager(ecs_context);
        if (!curve_manager)
        {
            GLogError(u8"[SC] SceneCurveManager not registered");
            return false;
        }

        int created = 0;

        // 1. 开放 3D 折线。
        {
            const math::Vector3f pts[4] = {
                {-1.8f, -1.2f, 0.0f}, {-0.8f, 1.2f, 0.45f}, {0.5f, 0.15f, 0.0f}, {1.8f, 1.05f, 0.55f}
            };
            CurveData c = MakePolylineCurve(pts, 4, false);
            if (AddCurve(c, glm::vec3(-7.0f, 3.5f, 1.0f), MakeCurveColors(COLOR::Lime, COLOR::LightGray)).IsValid())
                ++created;
        }

        // 2. 闭合折线。
        {
            const math::Vector3f pts[4] = {
                {-1.5f, -1.0f, 0.0f}, {1.25f, -1.2f, 0.2f}, {1.65f, 1.0f, 0.0f}, {-0.5f, 1.4f, 0.3f}
            };
            CurveData c = MakePolylineCurve(pts, 4, true);
            if (AddCurve(c, glm::vec3(0.0f, 3.5f, 1.0f), MakeCurveColors(COLOR::GoldenYellow)).IsValid())
                ++created;
        }

        // 3. 三次 Bezier：控制柄叠加 + 程序化节点编辑/撤销/重做。
        {
            const math::Vector3f pts[3] = {
                {-1.8f, -0.8f, 0.0f}, {-0.25f, 1.3f, 0.35f}, {1.8f, -0.2f, 0.0f}
            };
            CurveData c = MakeBezierCurve(pts, 3, false);
            c.nodes[0].handle_out = {1.1f, 0.45f, 0.0f};
            c.nodes[1].handle_in = {-0.85f, 0.0f, 0.0f};
            c.nodes[1].handle_out = {0.85f, 0.0f, 0.0f};
            c.nodes[1].handle_mode = CurveHandleMode::Aligned;
            c.nodes[2].handle_in = {-0.55f, 0.9f, 0.0f};
            bezier_handle = AddCurve(c, glm::vec3(7.0f, 3.5f, 1.0f), MakeCurveColors(COLOR::Cyan, COLOR::LightGray, COLOR::White, COLOR::DeepSkyBlue));
            if (bezier_handle.IsValid())
            {
                ++created;
                const CurveData *stored = curve_manager->GetDocument().GetCurve(bezier_handle);
                bezier_mid_node_id = stored->nodes[1].id;
                CurveDocument &doc = curve_manager->GetDocument();
                const math::Vector3f original = stored->nodes[1].position;
                const math::Vector3f moved = {original.x, original.y, original.z + 0.35f};
                const bool edit_ok = doc.SetNodePosition(bezier_handle, bezier_mid_node_id, moved);
                const bool undo_ok = doc.Undo();
                const CurveData *after_undo = doc.GetCurve(bezier_handle);
                const bool restored = after_undo && after_undo->nodes[1].position.z == original.z;
                const bool redo_ok = doc.Redo();
                const CurveData *after_redo = doc.GetCurve(bezier_handle);
                const bool reapplied = after_redo && after_redo->nodes[1].position.z == moved.z;
                CurveSelection sel;
                sel.curve = bezier_handle;
                sel.node_id = bezier_mid_node_id;
                sel.part = CurveHitPart::Node;
                doc.SetSelection(sel);
                if (!edit_ok || !undo_ok || !restored || !redo_ok || !reapplied)
                {
                    GLogError(u8"[SC] edit/undo/redo demonstration failed (edit=%d undo=%d restored=%d redo=%d reapplied=%d)",
                              edit_ok ? 1 : 0, undo_ok ? 1 : 0, restored ? 1 : 0, redo_ok ? 1 : 0, reapplied ? 1 : 0);
                    return false;
                }
                GLogInfo(u8"[SC] edit/undo/redo on Bezier node id=%u verified", bezier_mid_node_id);
            }
        }

        // 4. Hermite 混合模式：自定义切线 -> 线性 -> Constant 不连续保持。
        {
            const math::Vector3f pts[4] = {
                {-1.8f, -0.8f, 0.0f}, {-0.55f, 1.05f, 0.35f}, {0.7f, 0.85f, 0.0f}, {1.8f, -0.95f, 0.15f}
            };
            CurveData c = MakeHermiteCurve(pts, 4, false);
            c.nodes[0].interp = CurveNodeInterp::CurveCustom;
            c.nodes[0].leave_tangent = {1.2f, 1.45f, 0.2f};
            c.nodes[1].interp = CurveNodeInterp::Linear;
            c.nodes[2].interp = CurveNodeInterp::Constant;
            c.nodes[3].interp = CurveNodeInterp::CurveAuto;
            if (AddCurve(c, glm::vec3(-7.0f, -3.5f, 1.0f), MakeCurveColors(COLOR::Magenta, COLOR::LightGray, COLOR::White, COLOR::Orange)).IsValid())
                ++created;
        }

        // 5. NURBS 曲线：加权二次精确圆 + 控制多边形/节点。
        {
            const math::Vector3f circle[9] = {
                {1.2f,0,0},{1.2f,1.2f,0},{0,1.2f,0},{-1.2f,1.2f,0},{-1.2f,0,0},
                {-1.2f,-1.2f,0},{0,-1.2f,0},{1.2f,-1.2f,0},{1.2f,0,0}
            };
            const float weights[9] = {1.0f,0.70710678f,1.0f,0.70710678f,1.0f,0.70710678f,1.0f,0.70710678f,1.0f};
            CurveData c = MakeNurbsCurve(circle, weights, 9, 2, false);
            c.knots.Clear();
            for (float k : {0.0f,0.0f,0.0f,1.0f,1.0f,2.0f,2.0f,3.0f,3.0f,4.0f,4.0f,4.0f})
                c.knots.Add(k);
            if (AddCurve(c, glm::vec3(0.0f, -3.5f, 1.2f), MakeCurveColors(COLOR::Tomato, COLOR::LightGray, COLOR::White)).IsValid())
                ++created;
        }

        // 6. 轨迹 / Spline Mesh 示例曲线：Body + 稳定框架叠加（启用 Frames 图层）。
        {
            const math::Vector3f pts[4] = {
                {-1.8f, -1.0f, 0.0f}, {-0.6f, 1.2f, 0.5f}, {0.85f, 0.8f, 0.95f}, {1.8f, -0.8f, 0.2f}
            };
            CurveData c = MakeHermiteCurve(pts, 4, false);
            for (int i = 0; i < c.nodes.GetCount(); ++i)
                c.nodes[i].interp = CurveNodeInterp::CurveAuto;
            const CurveHandle trajectory = AddCurve(c, glm::vec3(7.0f, -3.5f, 1.0f),
                                                    MakeCurveColors(COLOR::Orange, COLOR::LightGray, COLOR::White));
            if (trajectory.IsValid())
            {
                ++created;
                trajectory_handle = trajectory;
                SceneCurveSamplingSettings s;
                s.bake_tolerance = 0.01f;
                s.max_segments = 4096;
                s.frame_sample_count = 7;
                s.frame_axis_size = 0.38f;
                s.marker_size = 0.07f;
                if (!curve_manager->SetLayerSettings(trajectory,
                                                     CurveLayer_Body | CurveLayer_Nodes | CurveLayer_Frames, s))
                {
                    GLogError(u8"[SC] enabling trajectory frames failed");
                    return false;
                }
            }
        }

        if (created != int(EXPECTED_CURVE_COUNT))
        {
            GLogError(u8"[SC] curve creation incomplete: %d/%u", created, EXPECTED_CURVE_COUNT);
            return false;
        }

        // 通过 CPU 取样验证导出/运行期数据契约（轨迹与 Spline Mesh 分段仅依赖 CMMath 曲线核心）。
        const CurveData *trajectory_curve = curve_manager->GetDocument().GetCurve(trajectory_handle);
        if (!trajectory_curve)
            return false;
        CurveBakeOptions bo;
        bo.tolerance = 0.01f;
        CurvePath path;
        CurveFrameOptions fo;
        fo.initial_up = {0, 0, 1};
        CurveArray<SplineMeshSection> sections;
        const CurveMotionKey motion[3] = {{0.0f, 0.0f}, {2.0f, 0.5f}, {4.0f, 1.0f}};
        CurvePathQuery tq;
        if (BakeCurvePath(*trajectory_curve, bo, path) != CurveStatus::Ok
         || BuildSplineMeshSections(*trajectory_curve, path, 6, fo, sections) != CurveStatus::Ok
         || sections.GetCount() != 6
         || SampleCurveTrajectory(*trajectory_curve, path, motion, 3, 1.0f, false, tq) != CurveStatus::Ok)
        {
            GLogError(u8"[SC] CPU trajectory / spline mesh section validation failed");
            return false;
        }

        return true;
    }

    void CheckFrame()
    {
        if (!curve_manager || curve_manager->GetCurveCount() != EXPECTED_CURVE_COUNT
         || !curve_manager->IsDrawReady() || curve_manager->GetTotalLineCount() == 0)
        {
            GLogError(u8"[SC] FAIL: manager state invalid (curves=%u lines=%u draw_ready=%d)",
                      curve_manager ? curve_manager->GetCurveCount() : 0u,
                      curve_manager ? curve_manager->GetTotalLineCount() : 0u,
                      (curve_manager && curve_manager->IsDrawReady()) ? 1 : 0);
            hgl::app::RequestAppExit(1);
            return;
        }

        const uint64_t rebuilds = curve_manager->GetCacheRebuildCount();
        if (selfcheck_samples == 0)
            selfcheck_rebuild_baseline = rebuilds;
        else if (rebuilds != selfcheck_rebuild_baseline)
        {
            GLogError(u8"[SC] FAIL: static curve cache rebuilt while rendering (baseline=%llu now=%llu)",
                      static_cast<unsigned long long>(selfcheck_rebuild_baseline),
                      static_cast<unsigned long long>(rebuilds));
            hgl::app::RequestAppExit(1);
            return;
        }

        auto *target = ecs_context->Environment().GetRenderTarget();
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info{};
        if (!ReadbackColorTarget(target, pixels, 0, &info) || pixels.IsEmpty() || !info.valid
            || info.width == 0 || info.height == 0 || info.pixel_size < 3)
        {
            GLogError(u8"[SC] FAIL: frame readback unavailable");
            hgl::app::RequestAppExit(1);
            return;
        }

        SelfCheckRGB expected_clear{SELFCHECK_CLEAR_RGB[0], SELFCHECK_CLEAR_RGB[1], SELFCHECK_CLEAR_RGB[2]};
        const uint8_t *base = pixels.GetData();
        uint64_t non_clear_pixels = 0;
        for (uint32_t y = 0; y < info.height; ++y)
        {
            const uint8_t *row = base + size_t(y) * size_t(info.row_pitch);
            for (uint32_t x = 0; x < info.width; ++x)
            {
                SelfCheckRGB rgb{};
                if (!DecodeSelfCheckRGB(info.format, row + size_t(x) * size_t(info.pixel_size), rgb))
                {
                    GLogError(u8"[SC] FAIL: unsupported readback format=%s", GetVulkanFormatName(info.format));
                    hgl::app::RequestAppExit(1);
                    return;
                }
                if (MaxRGBDelta(rgb, expected_clear) > SELFCHECK_CLEAR_TOLERANCE)
                    ++non_clear_pixels;
            }
        }

        const uint64_t pixel_count = uint64_t(info.width) * uint64_t(info.height);
        if (non_clear_pixels < 500ull || non_clear_pixels * 1000ull < pixel_count)
        {
            GLogError(u8"[SC] FAIL: curve pixels not found (non_clear=%llu total=%llu)",
                      static_cast<unsigned long long>(non_clear_pixels), static_cast<unsigned long long>(pixel_count));
            hgl::app::RequestAppExit(1);
            return;
        }

        hash::FNV1aHasher64 digest;
        digest.AppendBytes(pixels.GetData(), pixels.GetCount());
        const uint64_t frame_hash = digest.Result();

        GLogInfo(u8"[SC] FRAME sample=%u hash=%016llx curves=%u lines=%u non_clear=%llu rebuilds=%llu format=%s",
                 selfcheck_samples, static_cast<unsigned long long>(frame_hash),
                 curve_manager->GetCurveCount(), curve_manager->GetTotalLineCount(),
                 static_cast<unsigned long long>(non_clear_pixels),
                 static_cast<unsigned long long>(rebuilds), GetVulkanFormatName(info.format));

        if (selfcheck_samples == 0)
            selfcheck_first_hash = frame_hash;
        else if (frame_hash != selfcheck_first_hash)
        {
            GLogError(u8"[SC] FAIL: frame hash unstable sample=%u hash=%016llx first=%016llx",
                      selfcheck_samples, static_cast<unsigned long long>(frame_hash),
                      static_cast<unsigned long long>(selfcheck_first_hash));
            hgl::app::RequestAppExit(1);
            return;
        }

        if (++selfcheck_samples == 3u)
        {
            GLogInfo(u8"[SC] PASS: SceneCurve showcase rendered %u curves / %u lines stably across three frames; cache rebuilds=%llu",
                     curve_manager->GetCurveCount(), curve_manager->GetTotalLineCount(),
                     static_cast<unsigned long long>(curve_manager->GetCacheRebuildCount()));
            hgl::app::RequestAppExit(0);
        }
    }

public:
    bool Init() override
    {
        selfcheck = getenv("SCENE_CURVES_SELFCHECK") != nullptr;
        SetClearColor(Color4f(0.2f, 0.2f, 0.2f, 1.0f));

        ecs_context = GetECSContext();
        if (!ecs_context)
            return false;
        if (!InitCurves())
            return false;
        if (!ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);
        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->distance = 34.0f;
        camera->yaw = 45.0f;
        camera->pitch = -34.0f;
        camera->is_main_camera = true;
        camera->matrix_dirty = true;
        camera->viewport_info = GetViewportInfo();

#if ULRE_ENABLE_PROFILING
        if (selfcheck)
            if (auto overlay = ecs_context->GetSystem<ProfOverlaySystem>())
                overlay->Disable();
#endif
        return true;
    }

    const bool IsDestroy() const override
    {
        return bounded_run_.ShouldExit() || WorkObject::IsDestroy();
    }

    void Tick(double delta_time) override
    {
        bounded_run_.TickFrame();
        WorkObject::Tick(delta_time);
        if (!selfcheck)
            return;

        if (++selfcheck_frame >= 60u)
        {
            GLogError(u8"[SC] FAIL: self-check frame budget exhausted");
            hgl::app::RequestAppExit(1);
            return;
        }
        if (selfcheck_frame >= 8u)
        {
            auto *target = dynamic_cast<SwapchainRenderTarget *>(ecs_context->Environment().GetRenderTarget());
            if (!target)
            {
                GLogError(u8"[SC] FAIL: self-check requires a swapchain");
                hgl::app::RequestAppExit(1);
                return;
            }
            target->SetInFrameReadbackHook([this]() { CheckFrame(); });
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<RenderSceneCurvesApp>(OS_TEXT("Render Scene Curves"), argc, argv, 1280, 720);
}

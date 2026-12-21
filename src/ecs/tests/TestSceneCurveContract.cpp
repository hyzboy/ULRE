/** SceneCurveManager 句柄/图层/缓存与渲染契约（纯 CPU，无 GPU 依赖）。 */

#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/curve/SceneCurveManager.h>
#include <hgl/ecs/support/curve/SceneCurveSystems.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <cstring>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    int checks = 0;
    int failed = 0;
    bool Check(bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }
    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;
        char chunk[4096];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));
        return true;
    }
    bool Contains(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    void TestRegistryAndSettings()
    {
        SceneCurveManager manager(nullptr);
        Check(manager.GetCurveCount() == 0 && manager.GetTotalLineCount() == 0, "SCC-1 empty manager");
        const math::Vector3f pts[3] = {{0,0,0},{1,0,0},{1,1,0}};
        curve::CurveHandle h = manager.CreateCurve(curve::MakePolylineCurve(pts, 3, false));
        Check(h.IsValid() && manager.GetCurveCount() == 1 && manager.GetDocument().ValidateHandle(h), "SCC-2 create curve through manager");
        Check(!manager.CreateCurve(curve::MakePolylineCurve(pts, 1, false)).IsValid() && manager.GetCurveCount() == 1,
              "SCC-2 invalid curve rejected");
        CurveColorScheme colors;
        colors.palette_index[size_t(CurveLineRole::Body)] = static_cast<uint8_t>(COLOR::Cyan);
        Check(manager.SetColorScheme(h, colors), "SCC-3 set colors");
        Check(!manager.SetColorScheme(curve::CurveHandle{}, colors), "SCC-3 invalid handle color rejected");
        SceneCurveSamplingSettings s;
        s.frame_sample_count = 7;
        Check(manager.SetLayerSettings(h, CurveLayer_Body | CurveLayer_Frames, s), "SCC-3 set layers/sampling");
        Check(!manager.SetLayerSettings(h, 1u << 30, s), "SCC-3 unknown layer rejected");
        s.bake_tolerance = 0.0f;
        Check(!manager.SetSampling(h, s), "SCC-3 invalid sampling rejected");
        Check(!manager.SetSampling(curve::CurveHandle{}, s), "SCC-3 invalid handle sampling rejected");
        Check(manager.SetVisible(h, false) && !manager.GetDocument().IsVisible(h), "SCC-4 visibility delegates document");
        Check(manager.SetVisible(h, true), "SCC-4 restore visibility");
        Check(manager.SetWorldMatrix(h, math::TranslateMatrix(1.0f, 2.0f, 3.0f)), "SCC-4 world matrix delegates document");
        Check(manager.GetDocument().SetNodePosition(h, manager.GetDocument().GetCurve(h)->nodes[1].id, {2,0,0}),
              "SCC-4 document edits available through manager");
        Check(manager.DestroyCurve(h) && manager.GetCurveCount() == 0, "SCC-4 destroy curve");
        Check(!manager.SetVisible(h, true), "SCC-4 stale handle rejected after destroy");
        manager.Clear();
        Check(manager.GetCurveCount() == 0, "SCC-4 clear manager");
        Check(GetSceneCurveManager(nullptr) == nullptr, "SCC-4 null context manager lookup");
    }

    void TestSourceContracts()
    {
        AnsiString manager_cpp, manager_h, systems_cpp, systems_h, defaults;
        if (!ReadSource(OS_TEXT("src/ecs/support/curve/SceneCurveManager.cpp"), manager_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/support/curve/SceneCurveManager.h"), manager_h)
         || !ReadSource(OS_TEXT("src/ecs/support/curve/SceneCurveSystems.cpp"), systems_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/support/curve/SceneCurveSystems.h"), systems_h)
         || !ReadSource(OS_TEXT("src/ecs/core/DefaultSystems.cpp"), defaults))
        {
            Check(false, "SCC-5 source files readable");
            return;
        }
        Check(!Contains(manager_cpp, "CreateEntity") && !Contains(manager_cpp, "AddComponent")
           && !Contains(manager_cpp, "GetComponents<"), "SCC-5 no Entity/Component usage");
        Check(!Contains(manager_cpp, "TaskShader") && !Contains(manager_cpp, "task_source")
           && !Contains(manager_cpp, "EmitMeshTasks"), "SCC-5 no TaskShader path");
        Check(Contains(manager_cpp, "MaterialDomain::VertexPaletteLines"), "SCC-5 palette lines domain");
        Check(Contains(manager_cpp, "MakeLineMeshConfig()"), "SCC-5 reuse line mesh config");
        Check(Contains(manager_cpp, "ComputeSimpleLineDispatchPlan("), "SCC-5 dispatch plan helper");
        Check(Contains(manager_cpp, "RecordGeometryReadUses(cmd, geometry)"), "SCC-5 geometry read use registration");
        Check(Contains(manager_cpp, "RecordBufferReadUse(cmd, mesh_draw_params->GetResourceIdentity()"), "SCC-5 params read use registration");
        Check(Contains(manager_cpp, "line_buffer_.draw_ready = build_ok && params_row_ok && command_ok"), "SCC-5 draw_ready gate");
        Check(Contains(manager_cpp, "if (!draw_ready)"), "SCC-5 draw checks draw_ready");
        Check(Contains(manager_cpp, "TransformIDAccessor") && Contains(manager_cpp, "WriteSegments(*cache, *visual, 0u)"),
              "SCC-6 CPU world-baked vertices with TransformID 0");
        Check(Contains(manager_cpp, "cache->revision != rev") && Contains(manager_cpp, "cache->layers != visual->layers"),
              "SCC-6 per-curve revision/layer dirty detection");
        Check(Contains(manager_cpp, "RebuildCurveCache("), "SCC-6 rebuild only dirty curve cache");
        Check(Contains(manager_cpp, "if (active_count == 0 || expected_total == 0)"), "SCC-6 empty/hidden zero GPU");
        Check(Contains(manager_cpp, "CurveLayer_Body") && Contains(manager_cpp, "CurveLayer_ControlPolygon")
           && Contains(manager_cpp, "CurveLayer_Handles") && Contains(manager_cpp, "CurveLayer_Frames"),
              "SCC-6 overlay layers supported");
        Check(Contains(manager_cpp, "SceneCurve:mesh_draw_params"), "SCC-6 distinct usage tag");
        Check(Contains(systems_cpp, "ExecutionPhase::RenderBatch") && Contains(systems_cpp, "ExecutionPhase::RenderDrawSubmit"),
              "SCC-7 build/render phases");
        Check(!Contains(systems_cpp, "SetRenderElementType"), "SCC-7 thin systems not component-driven");
        Check(Contains(defaults, "SceneCurveManager::kName") && Contains(defaults, "SceneCurveBuildSystem")
           && Contains(defaults, "SceneCurveRenderSystem"), "SCC-8 registered in default systems");
        Check(Contains(manager_h, "static_assert(MESH_GROUP_SIZE == ::hgl::mtl::kMeshLineListMaxInvocations"),
              "SCC-8 LineList thread group contract bound");
        Check(Contains(manager_h, "GetDocument()") && Contains(manager_h, "GetCacheRebuildCount()"),
              "SCC-8 document access and cache rebuild observability");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSceneCurveContract"));
    TestRegistryAndSettings();
    TestSourceContracts();
    if (failed)
    {
        GLogError(u8"[TestSceneCurveContract] FAIL %d/%d", failed, checks);
        return 1;
    }
    GLogInfo(u8"[TestSceneCurveContract] PASS %d checks", checks);
    return 0;
}

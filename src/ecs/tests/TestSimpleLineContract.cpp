/**
 * SimpleLine 线条管线契约测试（CPU-only，无 GPU 依赖）。
 *
 * 覆盖两类判据：
 *  1. `ComputeSimpleLineDispatchPlan` 的边界算术（线段数 -> 顶点数 / 派发组数，超限拒绝）；
 *  2. 源码门禁：draw_ready 就绪门禁、64 线程组 static_assert、RenderBoundBox 自检/单位盒/STL 清理。
 */

#include <hgl/ecs/support/line/SimpleLineRenderPipeline.h>
#include <hgl/ecs/support/line/LineRenderPipeline.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <cstring>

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

    void TestDispatchPlanBoundaries()
    {
        detail::SimpleLineDispatchPlan plan{};

        Check(!detail::ComputeSimpleLineDispatchPlan(0, 64, 65535, plan),
              "SLP-1 空线段集不应进入派发");
        Check(plan.vertex_count == 0 && plan.group_count == 0,
              "SLP-1 拒绝时输出必须清零");

        Check(!detail::ComputeSimpleLineDispatchPlan(1, 0, 65535, plan),
              "SLP-2 group_size=0 必须拒绝");
        Check(!detail::ComputeSimpleLineDispatchPlan(1, 64, 0, plan),
              "SLP-2 max_group_count_x=0 必须拒绝");

        Check(detail::ComputeSimpleLineDispatchPlan(1, SimpleLineRenderPipeline::MESH_GROUP_SIZE, 65535, plan),
              "SLP-3 单线段可派发");
        Check(plan.vertex_count == 2 && plan.group_count == 1,
              "SLP-3 单线段应写出 2 顶点 / 1 组");

        Check(detail::ComputeSimpleLineDispatchPlan(64, SimpleLineRenderPipeline::MESH_GROUP_SIZE, 65535, plan),
              "SLP-4 恰好 64 线段可派发");
        Check(plan.vertex_count == 128 && plan.group_count == 1,
              "SLP-4 64 线段应写 128 顶点 / 1 组");

        Check(detail::ComputeSimpleLineDispatchPlan(65, SimpleLineRenderPipeline::MESH_GROUP_SIZE, 65535, plan),
              "SLP-5 65 线段可派发");
        Check(plan.vertex_count == 130 && plan.group_count == 2,
              "SLP-5 65 线段应跨越到 2 组");

        Check(!detail::ComputeSimpleLineDispatchPlan(65, SimpleLineRenderPipeline::MESH_GROUP_SIZE, 1, plan),
              "SLP-6 组数超过设备 maxComputeWorkGroupCount[0] 必须拒绝");
        Check(plan.vertex_count == 0 && plan.group_count == 0,
              "SLP-6 超限拒绝时输出必须清零");

        const uint32_t max_lines = detail::kSimpleLineMaxLines;
        Check(detail::ComputeSimpleLineDispatchPlan(max_lines, SimpleLineRenderPipeline::MESH_GROUP_SIZE, 0xFFFFFFFFu, plan),
              "SLP-7 上限线段数在足够大的组数上限下可派发");
        Check(plan.vertex_count == max_lines * 2u,
              "SLP-7 上限线段数对应的顶点数应为 line_count * 2");
        Check(plan.vertex_count == 0xFFFFFFFEu,
              "SLP-7 kSimpleLineMaxLines 必须保证 vertex_count 不溢出 uint32");

        Check(!detail::ComputeSimpleLineDispatchPlan(max_lines + 1u, SimpleLineRenderPipeline::MESH_GROUP_SIZE, 0xFFFFFFFFu, plan),
              "SLP-8 超过 kSimpleLineMaxLines 必须拒绝（防止 vertex_count 溢出）");
    }

    void TestFamilyFacts()
    {
        SimpleLineRenderPipeline simple(nullptr);
        LineRenderPipeline line(nullptr);
        presentation::FamilyPresentationFacts simple_facts{};
        presentation::FamilyPresentationFacts line_facts{};
        Check(simple.GetPresentationFacts(simple_facts)
              && simple_facts.family == presentation::PresentationFamily::SimpleLine
              && !simple_facts.visible && !simple_facts.drawable
              && simple_facts.item_count == 0u,
              "SLP-25 空 SimpleLine 只导出独立家庭事实且不可绘制");
        Check(line.GetPresentationFacts(line_facts)
              && line_facts.family == presentation::PresentationFamily::Line
              && line_facts.family != simple_facts.family
              && !line_facts.visible && !line_facts.drawable,
              "SLP-26 Line 与 SimpleLine 事实保持独立且不合并管线");
    }

    void TestSourceContracts()
    {
        AnsiString simple_cpp;
        AnsiString simple_h;
        AnsiString line_h;
        AnsiString rbb_cpp;
        AnsiString linelist_mesh;
        AnsiString linequad_mesh;

        if (!ReadSource(OS_TEXT("src/ecs/support/line/SimpleLineRenderPipeline.cpp"), simple_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/support/line/SimpleLineRenderPipeline.h"), simple_h)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/support/line/LineRenderPipeline.h"), line_h)
         || !ReadSource(OS_TEXT("example/DebugDraw/RenderBoundBox.cpp"), rbb_cpp)
         || !ReadSource(OS_TEXT("ShaderLibrary/topology/linelist_128.mesh"), linelist_mesh)
         || !ReadSource(OS_TEXT("ShaderLibrary/topology/linequad_256.mesh"), linequad_mesh))
        {
            Check(false, "SLP-9 契约源码文件必须全部可读");
            return;
        }

        Check(strstr(simple_cpp.c_str(), "if (!draw_ready)") != nullptr,
              "SLP-10 Draw 必须先检查 draw_ready 门禁");
        Check(strstr(simple_cpp.c_str(), "line_buffer_.draw_ready = build_ok && params_row_ok && command_ok;") != nullptr,
              "SLP-11 draw_ready 必须由 build/参数行/命令三项共同决定");
        Check(strstr(simple_cpp.c_str(), "if (!line_buffer_.AddSegment(") != nullptr,
              "SLP-12 AddSegment 失败必须被捕获（不得静默忽略）");
        Check(strstr(simple_cpp.c_str(), "if (!detail::ComputeSimpleLineDispatchPlan(") != nullptr,
              "SLP-13 Draw 必须通过 ComputeSimpleLineDispatchPlan 校验派发");
        Check(strstr(simple_cpp.c_str(), "maxComputeWorkGroupCount[0]") != nullptr,
              "SLP-14 Draw 必须读取设备 maxComputeWorkGroupCount[0] 作为组数上限");
        Check(strstr(simple_cpp.c_str(), "detail::kSimpleLineMaxLines") != nullptr,
              "SLP-15 RunBuild 必须按 kSimpleLineMaxLines 收紧线段总数上限");

        Check(strstr(simple_h.c_str(), "static_assert(MESH_GROUP_SIZE == ::hgl::mtl::kMeshLineListMaxInvocations") != nullptr,
              "SLP-16 SimpleLine MESH_GROUP_SIZE 必须与 kMeshLineListMaxInvocations 静态绑定");
        Check(strstr(simple_h.c_str(), "inline constexpr uint32_t kSimpleLineMaxLines = 0x7FFFFFFFu;") != nullptr,
              "SLP-17 kSimpleLineMaxLines 必须为 0x7FFFFFFF（vertex_count 不溢出 uint32）");
        Check(strstr(line_h.c_str(), "static_assert(MESH_GROUP_SIZE == ::hgl::mtl::kMeshLineQuadMaxInvocations") != nullptr,
              "SLP-18 Line MESH_GROUP_SIZE 必须与 kMeshLineQuadMaxInvocations 静态绑定");

        Check(strstr(linelist_mesh.c_str(), "layout(local_size_x = 64) in;") != nullptr
         && strstr(linelist_mesh.c_str(), "layout(lines, max_vertices = 128, max_primitives = 64) out;") != nullptr,
              "SLP-19 linelist_128.mesh 的布局必须与 ResolveMeshModeTopology(LineList,64) 一致");
        Check(strstr(linequad_mesh.c_str(), "layout(local_size_x = 64) in;") != nullptr
         && strstr(linequad_mesh.c_str(), "layout(triangles, max_vertices = 256, max_primitives = 128) out;") != nullptr,
              "SLP-20 linequad_256.mesh 的布局必须与 ResolveMeshModeTopology(LineQuad,64) 一致");

        Check(strstr(rbb_cpp.c_str(), "BOUND_BOX_COLOR_ROW = 5") != nullptr
         && strstr(rbb_cpp.c_str(), "static_assert(BOUND_BOX_COLOR_ROW < COLOR_COUNT") != nullptr,
              "SLP-21 RenderBoundBox 包围盒颜色行必须命名并做行数边界断言");
        Check(strstr(rbb_cpp.c_str(), "selfcheck_first_hash") != nullptr
         && strstr(rbb_cpp.c_str(), "SELFCHECK_BBOX_TOLERANCE") != nullptr,
              "SLP-22 RenderBoundBox 自检必须包含颜色像素判据与跨帧哈希稳定性判据");
        Check(strstr(rbb_cpp.c_str(), "unit_size") != nullptr,
              "SLP-23 RenderBoundBox 必须按包围盒几何实际 AABB 计算缩放/偏移");

        Check(strstr(rbb_cpp.c_str(), "std::vector") == nullptr
         && strstr(rbb_cpp.c_str(), "std::unique_ptr") == nullptr
         && strstr(rbb_cpp.c_str(), "std::make_unique") == nullptr
         && strstr(rbb_cpp.c_str(), "std::to_string") == nullptr,
              "SLP-24 RenderBoundBox 示例不得残留 STL 容器/字符串用法");
    }
}

int main()
{
    TestDispatchPlanBoundaries();
    TestFamilyFacts();
    TestSourceContracts();

    if (g_failed > 0)
    {
        GLogError(u8"[TestSimpleLineContract] FAIL: %d/%d checks failed", g_failed, g_checks);
        return 1;
    }

    GLogInfo(u8"[TestSimpleLineContract] PASS: %d checks", g_checks);
    return 0;
}

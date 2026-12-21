/**
 * DebugLineShape 管理器/系统契约测试（纯 CPU，无 GPU 依赖）。
 *
 * 覆盖：句柄 generation 语义、无 GPU 时形状注册/更新/删除/清空、源码契约
 * （无 Entity/Component、无 TaskShader、复用 LineList/调色板、就绪门禁与派发上限）。
 */

#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/line/DebugLineShapeManager.h>
#include <hgl/ecs/support/line/DebugLineShapeSystems.h>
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

    bool Contains(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    void TestHandleAndRegistry()
    {
        DebugLineShapeManager manager(nullptr);

        Check(manager.GetShapeCount() == 0, "DLS-1 空管理器形状数为 0");
        Check(manager.GetTotalLineCount() == 0, "DLS-1 空管理器线段数为 0");

        const LineShapeHandle box = manager.CreateShape(MakeBoxShapeDesc({1.0f, 1.0f, 1.0f}));
        Check(box.IsValid(), "DLS-2 创建 Box 返回有效句柄");
        Check(manager.GetShapeCount() == 1, "DLS-2 形状数应为 1");

        const LineShapeHandle axis = manager.CreateShape(MakeAxisShapeDesc(1.0f));
        Check(axis.IsValid() && axis.index != box.index, "DLS-3 第二个形状索引不同");
        Check(manager.GetShapeCount() == 2, "DLS-3 形状数应为 2");

        Check(!manager.CreateShape(MakeBoxShapeDesc({0.0f, 1.0f, 1.0f})).IsValid(),
              "DLS-4 非法参数形状应返回无效句柄");
        Check(manager.GetShapeCount() == 2, "DLS-4 非法形状不应进入注册表");

        Check(manager.UpdateShape(box, MakeBoxShapeDesc({2.0f, 2.0f, 2.0f})), "DLS-5 UpdateShape 成功");
        Check(manager.UpdateShape(box, MakeBoxShapeDesc({0.0f, 1.0f, 1.0f})) == false,
              "DLS-5 UpdateShape 非法参数应失败");
        Check(manager.SetWorldMatrix(box, math::TranslateMatrix(1.0f, 2.0f, 3.0f)), "DLS-5 SetWorldMatrix 成功");
        Check(manager.SetColorScheme(box, LineColorScheme{}), "DLS-5 SetColorScheme 成功");

        Check(manager.SetVisible(box, false), "DLS-6 SetVisible 成功");
        Check(manager.SetVisible(box, true), "DLS-6 SetVisible 恢复成功");

        Check(!manager.UpdateShape(LineShapeHandle{}, MakeBoxShapeDesc({1.0f, 1.0f, 1.0f})),
              "DLS-7 无效句柄 UpdateShape 应失败");
        Check(!manager.SetWorldMatrix(LineShapeHandle{}, math::Matrix4f(1.0f)),
              "DLS-7 无效句柄 SetWorldMatrix 应失败");

        manager.DestroyShape(box);
        Check(manager.GetShapeCount() == 1, "DLS-8 Destroy 后形状数减少");
        Check(!manager.UpdateShape(box, MakeBoxShapeDesc({1.0f, 1.0f, 1.0f})),
              "DLS-8 Destroy 后旧句柄应失效");

        const LineShapeHandle reused = manager.CreateShape(MakeAxisShapeDesc(2.0f));
        Check(reused.IsValid(), "DLS-9 槽位复用创建成功");
        Check(reused.index == box.index, "DLS-9 应复用已销毁槽位");
        Check(reused.generation != box.generation, "DLS-9 复用槽位必须推进 generation（旧句柄不能复活）");
        Check(!manager.SetVisible(box, true), "DLS-9 旧句柄仍应失效");

        manager.Clear();
        Check(manager.GetShapeCount() == 0, "DLS-10 Clear 后形状数为 0");
        Check(!manager.SetVisible(reused, true), "DLS-10 Clear 后旧句柄应失效");

        const LineShapeHandle after_clear = manager.CreateShape(MakeBoxShapeDesc({1.0f, 1.0f, 1.0f}));
        Check(after_clear.IsValid(), "DLS-11 Clear 后可重新创建");
        Check(after_clear.generation != reused.generation, "DLS-11 Clear 后 generation 单调不碰撞");
        Check(GetDebugLineShapeManager(nullptr) == nullptr, "DLS-11 空世界获取管理器返回空");
    }

    void TestSourceContracts()
    {
        AnsiString manager_cpp, manager_h, systems_cpp, systems_h, default_systems;

        if (!ReadSource(OS_TEXT("src/ecs/support/line/DebugLineShapeManager.cpp"), manager_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/support/line/DebugLineShapeManager.h"), manager_h)
         || !ReadSource(OS_TEXT("src/ecs/support/line/DebugLineShapeSystems.cpp"), systems_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/support/line/DebugLineShapeSystems.h"), systems_h)
         || !ReadSource(OS_TEXT("src/ecs/core/DefaultSystems.cpp"), default_systems))
        {
            Check(false, "DLS-12 契约源码文件必须全部可读");
            return;
        }

        Check(!Contains(manager_cpp, "CreateEntity") && !Contains(manager_cpp, "AddComponent")
           && !Contains(manager_cpp, "GetComponents<"), "DLS-13 管理器不得创建 Entity/Component 或按组件收集");
        Check(!Contains(manager_cpp, "TaskShader") && !Contains(manager_cpp, "task_source")
           && !Contains(manager_cpp, "EmitMeshTasks"), "DLS-13 不得引入 TaskShader 路径");

        Check(Contains(manager_cpp, "MaterialDomain::VertexPaletteLines"),
              "DLS-14 必须复用 VertexPaletteLines 领域（调色板颜色）");
        Check(Contains(manager_cpp, "MakeLineMeshConfig()"),
              "DLS-14 必须复用 LineMesh 管线配置（双面+深度）");
        Check(Contains(manager_cpp, "detail::ComputeSimpleLineDispatchPlan("),
              "DLS-15 必须通过派发上限 helper 校验组数");
        Check(Contains(manager_cpp, "RecordGeometryReadUses(cmd, geometry)"),
              "DLS-15 绘制前必须登记几何 VertexAttribBuffer 用途");
        Check(Contains(manager_cpp, "RecordBufferReadUse(cmd, mesh_draw_params->GetResourceIdentity()"),
              "DLS-15 绘制前必须登记参数表用途");
        Check(Contains(manager_cpp, "line_buffer_.draw_ready = build_ok && params_row_ok && command_ok"),
              "DLS-16 必须保留 draw_ready 门禁");
        Check(Contains(manager_cpp, "if (!draw_ready)"),
              "DLS-16 Draw 必须检查 draw_ready");
        Check(Contains(manager_cpp, "TransformShapePoint("),
              "DLS-17 世界矩阵必须在 CPU 烘焙进顶点");
        Check(Contains(manager_cpp, "WriteSegments(*entry, 0u)"),
              "DLS-17 TransformID 必须恒写 0（L2W[0] 单位阵）");
        Check(Contains(manager_cpp, "buffer_dirty_"),
              "DLS-18 必须支持脏标记，无变化不重写顶点缓冲");
        Check(Contains(manager_cpp, "if (active_count == 0 || expected_total == 0)"),
              "DLS-18 空集必须早退（不初始化 GPU 资源）");

        Check(Contains(systems_cpp, "ExecutionPhase::RenderBatch")
           && Contains(systems_cpp, "ExecutionPhase::RenderDrawSubmit"),
              "DLS-19 两个薄系统应分别在 RenderBatch / RenderDrawSubmit");
        Check(!Contains(systems_cpp, "SetRenderElementType"),
              "DLS-19 薄系统不得设置 RenderElementType（不挂组件驱动组）");
        Check(Contains(default_systems, "DebugLineShapeManager::kName")
           && Contains(default_systems, "DebugLineShapeBuildSystem")
           && Contains(default_systems, "DebugLineShapeRenderSystem"),
              "DLS-20 必须在 EnsureCoreEcsSystems 注册管理器与两个薄系统");

        Check(Contains(manager_h, "struct LineShapeHandle")
           && Contains(manager_h, "uint32_t generation"),
              "DLS-21 句柄必须包含 generation 防复用误命中");
        Check(Contains(manager_h, "static_assert(MESH_GROUP_SIZE == ::hgl::mtl::kMeshLineListMaxInvocations"),
              "DLS-21 MESH_GROUP_SIZE 必须与 LineList 线程组契约静态绑定");
        Check(Contains(manager_cpp, "LineShapeGeometry local;")
           && Contains(manager_cpp, "BuildLineShape(desc, local)"),
              "DLS-22 管理器必须调用纯 CPU 生成器并缓存本地线段");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestDebugLineShapeContract"));

    TestHandleAndRegistry();
    TestSourceContracts();

    if (g_failed > 0)
    {
        GLogError(u8"[TestDebugLineShapeContract] FAIL: %d/%d checks failed", g_failed, g_checks);
        return 1;
    }

    GLogInfo(u8"[TestDebugLineShapeContract] PASS: %d checks", g_checks);
    return 0;
}

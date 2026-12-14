/**
 * l3-line-growth-gpu：线条缓冲「扩容 + 关闭」真机验收。
 *
 * Text 侧已由 `TestTextBufferCoverageGPU` TB-1..4 覆盖（首帧建表、在飞扩容旧表
 * 保活、逐帧写同步、独立关闭 Blocked + 宿主关闭收敛）。本用例补的是 **Line**：
 *
 *   LG-1 首帧建立：少量线段驱动线缓冲建立（容量 ≥ 线数、槽持有 GPU 资源）。
 *   LG-2 扩容：线数远超容量 ⇒ 几何式增长；新容量必须真的变大，且本帧绘制成功
 *        （`GetTotalLineCount()` 等于写入数）。扩容是「先备后换」，旧资源当帧回收，
 *        因此设备跟踪对象数不得随容量成倍堆积。
 *   LG-3 容量不回退：规模降回小值后容量保持（避免抖动重分配），仍可绘制。
 *   LG-4 关闭收敛：`Shutdown()` 必须等到设备证明完成再释放（`IsShutdownDeferred()`
 *        为假），全部帧槽的 GPU 资源真正释放、容量归零。
 *   LG-5 宿主关闭终态成功。
 *
 * 为什么用离屏 `RenderTo` 而不是主窗口 `Render`：渲染管线（Collect/Build/Render）
 * 由帧驱动执行，`Tick` 只跑 tick 系统。主窗口路径依赖交换链取图/提交的成对节奏，
 * 单独驱动会留下永不 reset 的命令单元（关闭期如实报 Blocked，属别的问题）；
 * 离屏路径自带 `WaitFence` 与提交收敛，帧边界可证明。
 *
 * 为什么容量要看**所有**帧槽的最大值：渲染色按帧轮换槽位，每个槽各自扩容。
 */

#include <hgl/app/AppFramework.h>
#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/components/LinesComponent.h>
#include <hgl/ecs/support/line/LineRenderPipeline.h>
#include <hgl/scene/core/GraphicsContext.h>
#include <hgl/scene/module/RenderTargetManager.h>
#include <hgl/scene/render/RenderTargetDesc.h>
#include <hgl/vk/VKDevice.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
using namespace hgl::app;
using namespace hgl::graph;
using namespace hgl::vk;



using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene;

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

    /// 把线段铺在原点附近的小盒子里：既避免被视锥剔掉，又让包围盒保持稳定。
    void FillLines(LinesComponent *lines, const uint32_t count)
    {
        lines->ClearLines();

        for (uint32_t i = 0; i < count; ++i)
        {
            const float t = static_cast<float>(i % 32) * 0.05f;

            lines->AddLine({ -1.0f + t, 0.0f, -1.0f },
                           { -1.0f + t, 0.0f,  1.0f },
                           static_cast<uint8_t>(i & 0xFFu));
        }
    }

    /// 推进一帧：`Tick` 跑 tick 系统，`RenderTo` 驱动渲染管线并收敛该次提交。
    void Frame(ECSContext *world, IRenderTarget *rt)
    {
        world->Tick(0.016f);
        world->RenderTo(rt, hgl::Color4f(0.0f, 0.0f, 0.0f, 1.0f), 0.016f);
    }

    /// 帧槽按帧轮换，每槽各自扩容 ⇒ 判据取所有槽的最大容量。
    uint32_t MaxCapacity(const LineRenderPipeline *line)
    {
        uint32_t max_capacity = 0;

        for (uint32_t slot = 0; slot < HGL_FRAME_SLOT_TOTAL; ++slot)
        {
            const uint32_t capacity = line->GetLineBufferCapacity(slot);
            if (capacity > max_capacity)
                max_capacity = capacity;
        }

        return max_capacity;
    }

    uint32_t LiveSlotCount(const LineRenderPipeline *line)
    {
        uint32_t count = 0;

        for (uint32_t slot = 0; slot < HGL_FRAME_SLOT_TOTAL; ++slot)
            if (line->IsLineBufferLive(slot))
                ++count;

        return count;
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestLineGrowthGPU"));

    AppFramework app(OS_TEXT("TestLineGrowthGPU"));
    if (!app.Init(128, 128))
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过线条扩容真机验收");
        (void)app.Close();
        return 77;
    }

    VulkanDevice *device = app.GetDevice();
    ECSContext *world = app.GetECSContext();
    if (!Check(device != nullptr && world != nullptr, "LG-0 初始化后设备与世界必须存在"))
    {
        (void)app.Close();
        return 1;
    }

    RenderPipelineBase *const base = world->PipelineRegistry().Get(LineRenderPipeline::kName);
    LineRenderPipeline *const line = dynamic_cast<LineRenderPipeline *>(base);
    if (!Check(line != nullptr, "LG-0 Line 管线必须已由默认系统组注册"))
    {
        (void)app.Close();
        return 1;
    }

    Check(!line->IsShutdownDeferred(), "LG-0 新建立的世界不得处于推迟关闭态");

    GraphicsContext *const gc = world->Environment().GetGraphicsContext();
    RenderTargetManager *const rtm = gc ? gc->GetRenderTargetManager() : nullptr;
    if (!Check(rtm != nullptr, "LG-0 渲染目标管理器必须就绪"))
    {
        (void)app.Close();
        return 1;
    }

    RenderTargetOwnership rt = rtm->Create(RenderTargetDesc::OffscreenColorDepth(
        128, 128, AnsiString("LineGrowthProbe")));
    if (!Check(rt && rt->GetColorTexture(0) && rt->GetDepthTexture(),
               "LG-0 离屏颜色+深度目标必须创建成功"))
    {
        (void)app.Close();
        return 1;
    }

    Entity *entity = world->CreateEntity();
    LinesComponent *lines = entity ? entity->AddComponent<LinesComponent>() : nullptr;
    if (!Check(lines != nullptr, "LG-1 必须能创建 LinesComponent"))
    {
        (void)app.Close();
        return 1;
    }

    // ── LG-1：首帧建立 ─────────────────────────────────────────────────
    FillLines(lines, 8);
    Frame(world, rt.get());

    if (!Check(LiveSlotCount(line) >= 1u, "LG-1 首帧必须建立线缓冲（某槽持有 GPU 资源）"))
    {
        (void)app.Close();
        return 1;
    }

    const uint32_t cap_first = MaxCapacity(line);
    Check(cap_first >= 8u, "LG-1 首帧容量必须覆盖 8 条线段");
    Check(line->GetTotalLineCount() == 8u, "LG-1 首帧必须恰好写入 8 条线段");

    // ── LG-2：扩容 ─────────────────────────────────────────────────────
    FillLines(lines, 5000);

    const size_t tracked_before_grow = device->GetTrackedObjectCount();

    // 每个帧槽各自扩容 ⇒ 推进一轮覆盖全部槽位。
    for (uint32_t i = 0; i < HGL_FRAME_SLOT_TOTAL; ++i)
        Frame(world, rt.get());

    const uint32_t cap_grown = MaxCapacity(line);
    Check(cap_grown > cap_first, "LG-2 线数远超容量时必须真的扩容");
    Check(cap_grown >= 5000u, "LG-2 扩容后容量必须覆盖 5000 条线段");
    Check(line->GetTotalLineCount() == 5000u, "LG-2 扩容当帧必须完整写入 5000 条线段");
    Check(LiveSlotCount(line) >= 1u, "LG-2 扩容后必须持有新 GPU 资源");

    // 扩容是「先备后换」：旧资源在安装新缓冲的同一帧回收，因此不应成批堆积。
    for (uint32_t i = 0; i < HGL_FRAME_SLOT_TOTAL; ++i)
        Frame(world, rt.get());

    const size_t tracked_after_grow = device->GetTrackedObjectCount();
    Check(tracked_after_grow >= tracked_before_grow,
          "LG-2 扩容不得让设备跟踪对象数下降（新资源必须真的建立）");
    Check(tracked_after_grow < tracked_before_grow + 64u,
          "LG-2 单次扩容不得留下成批未回收的旧缓冲");

    // ── LG-3：容量不回退 ───────────────────────────────────────────────
    FillLines(lines, 8);

    for (uint32_t i = 0; i < HGL_FRAME_SLOT_TOTAL; ++i)
        Frame(world, rt.get());

    Check(MaxCapacity(line) == cap_grown,
          "LG-3 规模降回小值后容量不得回退（否则每帧重分配）");
    Check(line->GetTotalLineCount() == 8u, "LG-3 降规模后必须仍能正常绘制");

    // ── LG-4：关闭收敛 ─────────────────────────────────────────────────
    // 关闭必须等到设备证明完成再释放；推迟态只允许出现在「GPU 完成未证明」时。
    FillLines(lines, 4096);

    for (uint32_t i = 0; i < HGL_FRAME_SLOT_TOTAL; ++i)
        Frame(world, rt.get());

    const size_t tracked_before_shutdown = device->GetTrackedObjectCount();
    Check(LiveSlotCount(line) >= 1u, "LG-4 前置：关闭前必须持有 GPU 资源");

    line->Shutdown();

    Check(!line->IsShutdownDeferred(),
          "LG-4 设备可用时必须证明完成并真正关闭，不得进入推迟态");
    Check(LiveSlotCount(line) == 0u, "LG-4 关闭后所有槽都不得残留 GPU 资源");
    Check(MaxCapacity(line) == 0u, "LG-4 关闭后容量必须归零");

    const size_t tracked_after_shutdown = device->GetTrackedObjectCount();
    Check(tracked_after_shutdown < tracked_before_shutdown,
          "LG-4 关闭必须真的释放被跟踪对象（不得只清索引）");

    rt.reset();

    // ── LG-5：宿主关闭终态成功 ─────────────────────────────────────────
    const DeviceCloseReport report = app.Close();
    Check(report.IsTerminalSuccess(), "LG-5 宿主关闭必须达终态成功");
    Check(app.IsClosed(), "LG-5 AppFramework::IsClosed() 必须为真");

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestLineGrowthGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestLineGrowthGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}

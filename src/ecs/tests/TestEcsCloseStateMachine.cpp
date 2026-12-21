// TestEcsCloseStateMachine.cpp —— 方案 A / R2-D：`ECSContext` 关闭状态机契约
//
// 覆盖 §5 R2 验收矩阵中与 ECS 层相关的格子：正常关闭、重复 `Close()` 幂等、
// 重入返回 `Blocked` 且**不缓存**、以及 N1 的「ECS 内部不再有本地 `vkDeviceWaitIdle`」
// 的可观测后果（无设备 ⇒ 无静默点也无需静默 ⇒ 直接 `Closed`）。
//
// 判据（红的样子）：
//   C1 红 = 无设备世界 `Close()` 未达 `Closed`/`DestroyDependents`，或阶段状态未落到 `Closed`
//         （说明阶段状态机没写完，或某段提前 return 把报告丢了）；
//   C2 红 = 第二次 `Close()` 返回了与缓存报告不同的终态（幂等被破坏 ⇒ 宿主可能重复销毁）；
//   C3 红 = 系统 `Shutdown()` 里重入 `Close()` 没有拿到 `Blocked`（重入保护丢失 ⇒ 递归拆树），
//         或该 `Blocked` 被写进缓存（外层终态被内层污染 ⇒ 世界永远关不掉）；
//   C4 红 = 终态后 `CreateEntity` 被拒绝（改变了 R2 之前的宽容语义；该语义由
//         `IsShutdownInProgress()` 只在 `Stopping` 为真表达，不允许改用 `IsCloseTerminal()`）；
//   C5 红 = `Shutdown()` 适配器不再推进到终态（外部调用方行为改变）；
//   C6 红 = 设备驱动顺序（先 `ContributorStopProducers()` 再 `Close()`）被误判成「从未激活」，
//         走 inactive 的 CPU 直清路径 ⇒ 系统 `Shutdown()` 未执行、env profile 与 GPU 资源未归还。
//
// 本测试不建设备：设备在场时的 Quiesce/Blocked 分支由 R2-A/R2-B 台架与 R2-E 真机 probe 覆盖。
#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/core/system/System.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/render/vulkan/VKDeviceClose.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::ecs;

namespace hgl::ecs
{
    // 复用既有 friend（`RenderPassSetupTestAccess`）：世界必须处于 active 才会走
    // `ShutdownSystems()` 这条真实拆树路径，从而能观测到重入。
    struct RenderPassSetupTestAccess
    {
        static void Activate(ECSContext &context) { context.active = true; }
        static bool IsActive(ECSContext &context) { return context.active; }
        static bool RegisterDependency(ECSContext &context, scene::GraphicsContext *graphics)
        {
            context.Environment().SetGraphicsContext(graphics);
            return context.RegisterCloseDependency(graphics);
        }
    };
}

namespace
{
    ECSContext *g_probe_context = nullptr;

    ::hgl::render::vulkan::DeviceCloseStatus g_reentry_status = ::hgl::render::vulkan::DeviceCloseStatus::Closed;
    bool g_reentry_seen = false;
    int g_shutdown_count = 0;
    AnsiString g_reentry_reason;
    int g_counting_shutdown_count = 0;

    /// 只计数的探针系统：`Shutdown()` 只被 `ShutdownSystems()`（曾激活路径）调用，
    /// inactive 直清路径走的是 `ClearRegistrations()`，不会调它 ⇒ 可用来判别选路（修2.5）。
    class CountingProbeSystem final : public System
    {
    public:
        CountingProbeSystem() : System("CountingProbeSystem")
        {
            SetExecutionPhase(ExecutionPhase::TickInput);
        }

        void Update(float) override {}

        void Shutdown() override { ++g_counting_shutdown_count; }
    };

    /// 在 `Shutdown()`（即 Close 的 RetireResources 阶段内）重入 `Close()` 的探针系统。
    class ReentryProbeSystem final : public System
    {
    public:
        ReentryProbeSystem() : System("ReentryProbeSystem")
        {
            SetExecutionPhase(ExecutionPhase::TickInput);
        }

        void Update(float) override {}

        void Shutdown() override
        {
            ++g_shutdown_count;
            if(g_probe_context)
            {
                const ::hgl::render::vulkan::DeviceCloseReport inner = g_probe_context->Close();
                g_reentry_seen = true;
                g_reentry_status = inner.status;
                g_reentry_reason = inner.reason;
            }
        }
    };

    bool Check(bool ok,const char *name)
    {
        if(!ok)
            GLogError(u8"FAIL: %s",name);
        return ok;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestEcsCloseStateMachine"));

    // ── C1/C2: 无设备世界的正常关闭 + 幂等回放 ──────────────────────────
    {
        ECSContext context("CloseProbe");

        if(!Check(context.GetClosePhase() == EcsClosePhase::Running,"C1a 初始阶段为 Running"))
            return 1;
        if(!Check(!context.IsClosed() && !context.IsShutdownInProgress(),"C1b 初始未关闭且未在处理中"))
            return 1;

        // 未 Initialize 的世界走 inactive 直清路径（与 R2 之前的 Shutdown 同序）
        const ::hgl::render::vulkan::DeviceCloseReport first = context.Close();

        if(!Check(first.status == ::hgl::render::vulkan::DeviceCloseStatus::Closed,"C1c 无设备关闭达 Closed"))
            return 1;
        if(!Check(first.stage == ::hgl::render::vulkan::DeviceCloseStage::DestroyDependents,"C1d 终态阶段为 DestroyDependents"))
            return 1;
        if(!Check(first.IsTerminalSuccess(),"C1e IsTerminalSuccess 为真"))
            return 1;
        if(!Check(first.device_lost == false,"C1f 未误判 device lost"))
            return 1;
        if(!Check(context.GetClosePhase() == EcsClosePhase::Closed,"C1g 阶段状态落到 Closed"))
            return 1;
        if(!Check(context.IsClosed(),"C1h IsClosed 为真"))
            return 1;

        // ── C2: 重复调用必须回放同一终态，且不得再次拆树 ──
        const ::hgl::render::vulkan::DeviceCloseReport second = context.Close();
        if(!Check(second.status == ::hgl::render::vulkan::DeviceCloseStatus::Closed,"C2a 二次 Close 仍为 Closed"))
            return 1;
        if(!Check(second.stage == first.stage && second.status == context.GetCloseReport().status,
                  "C2b 二次 Close 与缓存报告一致"))
            return 1;

        // ── C4: 终态后实体创建仍被放行（固化 R2 之前的宽容语义，见头文件警告）──
        if(!Check(!context.IsShutdownInProgress(),"C4a 终态后 IsShutdownInProgress 为假"))
            return 1;
        Entity *probe = context.CreateEntity<Entity>("AfterClose");
        if(!Check(probe != nullptr,"C4b 终态后 CreateEntity 仍放行（既有语义）"))
            return 1;
        context.DestroyEntity(probe);
    }

    // ── C3: RetireResources 期间重入 —— Blocked 且不污染缓存 ──────────────
    {
        ECSContext context("ReentryProbe");
        context.RegisterSystem<ReentryProbeSystem>();
        g_probe_context = &context;

        // 必须 active，否则 `ShutdownSystems()` 不参与，重入窗口不存在
        RenderPassSetupTestAccess::Activate(context);

        const ::hgl::render::vulkan::DeviceCloseReport outer = context.Close();

        if(!Check(g_reentry_seen && g_shutdown_count == 1,"C3a 探针系统收到一次 Shutdown"))
            return 1;
        if(!Check(g_reentry_status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,"C3b 重入返回 Blocked"))
            return 1;
        if(!Check(g_reentry_reason.FindString(AnsiString("re-entered")) >= 0,"C3c 重入原因可诊断"))
            return 1;
        if(!Check(outer.status == ::hgl::render::vulkan::DeviceCloseStatus::Closed,"C3d 外层终态未被内层污染"))
            return 1;
        if(!Check(context.IsClosed(),"C3e 世界最终达终态"))
            return 1;

        g_probe_context = nullptr;
    }

    // ── C6: 设备驱动顺序 —— 贡献者先停生产者，随后 Close() 仍须走完整拆树路径（修2.5）──
    {
        ECSContext context("DeviceDrivenOrder");
        context.RegisterSystem<CountingProbeSystem>();
        g_counting_shutdown_count = 0;

        RenderPassSetupTestAccess::Activate(context);

        AnsiString reason;
        if(!Check(context.ContributorStopProducers(reason),"C6a 贡献者桩 StopProducers 返回成功"))
            return 1;
        if(!Check(!RenderPassSetupTestAccess::IsActive(context),"C6b 心跳已停"))
            return 1;

        const ::hgl::render::vulkan::DeviceCloseReport report = context.Close();
        if(!Check(report.IsTerminalSuccess(),"C6c 设备驱动顺序仍达终态"))
            return 1;
        if(!Check(g_counting_shutdown_count == 1,"C6d 关闭被识别为「曾激活」，系统 Shutdown 已执行"))
            return 1;
    }

    // ── C5: 适配器仍推进到终态（外部调用方零改动）────────────────────────
    {
        ECSContext context("AdapterProbe");
        context.Shutdown();
        if(!Check(context.IsClosed(),"C5a Shutdown() 适配器仍达终态"))
            return 1;
        if(!Check(context.GetCloseReport().status == ::hgl::render::vulkan::DeviceCloseStatus::Closed,"C5b 适配器报告为 Closed"))
            return 1;

        // 适配器之后再 Close 必须幂等（不重复拆树）
        const ::hgl::render::vulkan::DeviceCloseReport again = context.Close();
        if(!Check(again.IsTerminalSuccess(),"C5c 适配器后 Close 幂等"))
            return 1;
    }

    {
        scene::GraphicsContext graphics(nullptr);
        ECSContext context("DependencyProbe");
        if(!Check(RenderPassSetupTestAccess::RegisterDependency(context, &graphics),
                  "C7a 世界登记图形上下文依赖"))
            return 1;
        if(!Check(graphics.Close().status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,
                  "C7b 活动世界阻止图形上下文关闭"))
            return 1;
        if(!Check(context.Close().IsTerminalSuccess(), "C7c 世界关闭成功"))
            return 1;
        if(!Check(graphics.Close().IsTerminalSuccess(), "C7d 图形上下文可重试关闭"))
            return 1;
    }

    GLogInfo(u8"TestEcsCloseStateMachine: PASS");
    return 0;
}

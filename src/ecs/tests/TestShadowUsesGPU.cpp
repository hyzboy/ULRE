// TestShadowUsesGPU.cpp — rh6-shadow：阴影 pass 附件写用途登记真机验收
//
// 被测实现：`hgl::ecs::RecordShadowAttachmentUse` / `hgl::ecs::RecordShadowTargetUses`
//           与 `scene::MakeAttachmentResourceIdentity`（跑生产同一份代码，不是复刻语义）。
//
// 背景：阴影 pass 把级联深度图当附件写。此前只有 RenderTargetData 的**事务引用**一套账
// 认识这些附件，命令单元的用途集合（RecordResourceUse）里一条都没有 ⇒ 提交完成证据覆盖
// 不到「本帧写了哪张阴影图」。本节点把写入端登记补上，并把附件身份规则收敛成唯一实现，
// 让事务侧与用途侧对同一个附件给出同一个键。
//
// 本用例证明什么（真机、真实提交）：
//   1. 参数门与状态门：cmd/attachment/target 为空、目标零附件一律 Invalid 且 reason 点名；
//      集合非 Recording 一律 Rejected 且 reason 如实取当前状态名；被拒登记不占用途槽；
//      `refused_count` 只数「真的尝试过登记但被拒」的附件，参数门失败不计数；
//   2. 目标聚合登记：真实离屏深度目标（与 CSM 级联同一种 desc）登记一条 Write；
//      颜色+深度目标登记两条；身份键来自纹理本体登记句柄（`TextureObjectTag` 域），未登记 ⇒ 空身份；
//   3. 两个入口共用同一身份：聚合入口登记过的附件，再用单附件入口登记必定撞同一个槽
//      （Write 独占 ⇒ Rejected），而不是各记一份；未登记的键不得命中；
//   4. 空槽容忍与容量门：颜色槽位取不到纹理时跳过且不计失败；集合容量耗尽如实 Blocked；
//   5. 真实提交闭环：BeginRender → 登记 → EndRender → SubmitDetailed → 完成证明 →
//      ReportCompletion → ConfirmUseReset 收敛；同一目标再次 BeginRender（dirty-rect
//      多 strip 的生产形态）得到全新用途集合，同一附件可再次登记 Write。
//
// 本用例**不**证明什么（诚实边界，见 doc/resource-handle-r6-shadow.md）：
//   * 不执行真实阴影绘制（无 mesh 管线 / 无 .spv）：命令缓冲里只有附件布局与空 pass，
//     证明的是「附件写依赖被登记、提交证据可绑定可收敛」，不是阴影图像正确；
//   * 不覆盖**采样读端**（bindless 阴影图 Read）：其余 bindless 纹理读用途至今全未登记，
//     只给阴影读端登记会造成任意口径，留给后续节点统一处理；
//   * 不做自动收敛的验证：本用例自己持 token 并显式回报完成，只证明「登记出来的用途
//     可以被真实提交证据收敛」。生产链上的**自动**收敛由 rh6-offscreen 补齐
//     （RenderTargetData::TxConvergeUseSet，槽复用与 Clear 两条路径），
//     其真机验收见 TestOffscreenUsesGPU 与 doc/resource-handle-r6-offscreen.md。
//
// 运行：`TestShadowUsesGPU`，退出码 0 = 全部通过；无设备/无窗口环境自行跳过并返回 0。

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GraphModuleManager.h>
#include <hgl/scene/module/RenderTargetManager.h>
#include <hgl/scene/module/SwapchainModule.h>
#include <hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include <hgl/scene/render/RenderTargetDesc.h>
#include <hgl/scene/render/RenderTargetObserver.h>
#include <hgl/ecs/support/render/ShadowPassUse.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/String.h>
#include <hgl/type/Smart.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestVKValidationCount.h"

#include <cstdint>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;
using hgl::ecs::RecordShadowAttachmentUse;
using hgl::ecs::RecordShadowTargetUses;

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

    bool ReasonIs(const FrameDiag &diag, const char *expect)
    {
        return diag.reason == expect || AnsiString(diag.reason) == AnsiString(expect);
    }

    /// 离屏目标创建要求非空观察者（生产是 ECSContext）。本用例不建世界，只提供一个
    /// 不做事的观察者：它只影响 resize 通知，与附件身份/用途登记无关。
    class SilentObserver final : public RenderTargetObserver
    {
    public:
        void OnSwapchainTargetChanged(IRenderTarget *) override {}
        void OnRenderTargetResized(IRenderTarget *, uint32_t, uint32_t) override {}
    };

    /// 只用来喂聚合入口的「形状」：颜色槽数与槽内指针可控，其余接口一律不参与。
    /// 真实附件指针来自真实离屏目标 ⇒ 登记走的仍是真实身份与真实用途集合。
    class ShapeTarget final : public IRenderTarget
    {
    public:
        Texture2D *color0 = nullptr;
        Texture2D *color1 = nullptr;
        Texture2D *depth  = nullptr;
        uint32_t   colors = 0;

        ShapeTarget() : IRenderTarget(nullptr, VkExtent2D{1, 1}) {}

        uint32_t GetColorCount() override { return colors; }
        bool     hasDepth() override { return depth != nullptr; }

        Framebuffer *   GetFramebuffer() override { return nullptr; }
        RenderPass *    GetRenderPass() override { return nullptr; }
        Texture2D *     GetColorTexture(int index) override { return 0 == index ? color0 : color1; }
        Texture2D *     GetDepthTexture() override { return depth; }
        hgl::render::vulkan::Queue *   GetQueue() override { return nullptr; }
        RenderCmdBuffer *GetRenderCmdBuffer() override { return nullptr; }
        bool            Submit(const SemaphoreSubmit *, uint32_t) override { return false; }
        bool            WaitQueue() override { return false; }
        bool            WaitFence() override { return false; }
        RenderCmdBuffer *BeginRender() override { return nullptr; }
        void            EndRender() override {}
    };

    struct DeviceProbe
    {
        Window          *win    = nullptr;
        Instance  *inst   = nullptr;
        Device    *device = nullptr;

        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestShadowUsesGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestShadowUsesGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            return device != nullptr;
        }

        void Teardown()
        {
            if (device)
            {
                SubmissionFaults::Clear();
                RunRawQueueOp(device->GetSubmissionTracker(), device->GetGraphicsQueue(),
                              [this] { return device->WaitIdleResult(); });

                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功（阴影目标与命令单元已全部归还）");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());

                delete device;
                device = nullptr;
            }

            if (validation) validation_errors = validation->TotalErrors();

            if (inst) { delete inst; inst = nullptr; }
            if (win)  { delete win;  win  = nullptr; }
        }
    };

    bool WaitProven(hgl::render::vulkan::Queue &queue, const GpuSubmissionToken &token)
    {
        if (!token.IsValid())
            return false;

        for (int i = 0; i < 500; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.01);
        }
        return false;
    }

    bool QueryHit(ResourceUseSet &us, const ResourceIdentity &key, ResourceUsage &usage)
    {
        uint32_t closure = 0;
        return us.QueryUse(key, usage, closure);
    }

    // ── SH-1：参数门 / 状态门 / 被拒不占槽 / refused_count 语义 ────────────────
    void PhaseGates(DeviceProbe &probe, IRenderTarget *shadow_rt, Texture2D *depth_tex)
    {
        RenderCmdBuffer *cmd = probe.device->CreateRenderCommandBuffer(ObjectNameBuilder("ShadowGateCmd"));
        if (!Check(cmd != nullptr, "门控相位命令缓冲必须创建成功"))
            return;

        ShapeTarget empty;      // 零颜色 + 无深度

        uint32_t refused = 7;
        FrameDiag diag = RecordShadowAttachmentUse(nullptr, depth_tex, ResourceUsage::Write);
        Check(FrameSubmitStatus::Invalid == diag.status && ReasonIs(diag, "shadow-use-cmd-null"),
              "SH-1 单附件入口 cmd 为空必须 Invalid/shadow-use-cmd-null");

        diag = RecordShadowAttachmentUse(cmd, nullptr, ResourceUsage::Write);
        Check(FrameSubmitStatus::Invalid == diag.status && ReasonIs(diag, "shadow-use-attachment-null"),
              "SH-1 单附件入口附件为空必须 Invalid/shadow-use-attachment-null");

        diag = RecordShadowTargetUses(nullptr, shadow_rt, &refused);
        Check(FrameSubmitStatus::Invalid == diag.status && ReasonIs(diag, "shadow-use-cmd-null"),
              "SH-1 聚合入口 cmd 为空必须 Invalid/shadow-use-cmd-null");
        Check(0u == refused, "SH-1 参数门失败必须把 refused_count 清零（没有附件被尝试登记）");

        diag = RecordShadowTargetUses(cmd, nullptr, &refused);
        Check(FrameSubmitStatus::Invalid == diag.status && ReasonIs(diag, "shadow-use-target-null"),
              "SH-1 聚合入口目标为空必须 Invalid/shadow-use-target-null");
        Check(0u == refused, "SH-1 目标为空时 refused_count 必须为 0");

        diag = RecordShadowTargetUses(cmd, &empty, &refused);
        Check(FrameSubmitStatus::Invalid == diag.status && ReasonIs(diag, "shadow-target-no-attachment"),
              "SH-1 零附件目标必须 Invalid/shadow-target-no-attachment");
        Check(0u == refused, "SH-1 零附件目标 refused_count 必须为 0");

        // 尚未 Begin ⇒ 集合非 Recording。状态门必须如实报当前状态名，不得伪装成成功。
        ResourceUseSet &us = cmd->GetUseSet();
        Check(ResourceUseSetState::Recording != us.GetState(), "SH-1 Begin 之前集合不得处于 Recording");

        diag = RecordShadowAttachmentUse(cmd, depth_tex, ResourceUsage::Write);
        Check(FrameSubmitStatus::Rejected == diag.status &&
              ReasonIs(diag, ResourceUseSetStateName(us.GetState())),
              "SH-1 非 Recording 单附件登记必须 Rejected 且 reason 取当前状态名");

        diag = RecordShadowTargetUses(cmd, shadow_rt, &refused);
        Check(FrameSubmitStatus::Rejected == diag.status &&
              ReasonIs(diag, ResourceUseSetStateName(us.GetState())),
              "SH-1 非 Recording 聚合登记必须 Rejected 且 reason 取当前状态名");
        Check(1u == refused, "SH-1 深度-only 目标在非 Recording 下必须恰好拒绝 1 条");
        Check(0u == us.GetActiveUseCount(), "SH-1 被拒登记不得占用任何用途槽");

        delete cmd;
    }

    // ── SH-2/SH-4：空槽容忍 / 跨键独立 / 容量门（真实纹理 + 可控形状）──────────
    void PhaseShapeAndCapacity(DeviceProbe &probe, Texture2D *color_tex,
                               Texture2D *color_depth_tex, Texture2D *shadow_depth_tex)
    {
        RenderCmdBuffer *cmd = probe.device->CreateRenderCommandBuffer(ObjectNameBuilder("ShadowShapeCmd"));
        if (!Check(cmd != nullptr, "形状相位命令缓冲必须创建成功"))
            return;

        // 容量必须在下次 Begin 之前设定：只留 2 槽，第三个不同身份必须 Blocked。
        cmd->SetUseSetCapacity(2);

        bool ok = false;
        do
        {
            if (!Check(cmd->Begin(), "形状相位命令缓冲必须可开始录制"))
                break;

            ResourceUseSet &us = cmd->GetUseSet();

            ShapeTarget holes;
            holes.colors = 2;
            holes.color0 = color_tex;
            holes.color1 = nullptr;         // 该槽位没有附件 ⇒ 跳过，不计失败

            uint32_t refused = 9;
            FrameDiag diag = RecordShadowTargetUses(cmd, &holes, &refused);
            if (!Check(diag.Ok() && ReasonIs(diag, "shadow-uses-registered"),
                       "SH-4 含空槽的目标必须整体登记成功"))
                break;
            Check(0u == refused, "SH-4 空槽跳过不得计入 refused_count");
            Check(1u == us.GetActiveUseCount(), "SH-4 空槽目标只应登记 1 条写用途");

            ResourceUsage usage = ResourceUsage::Read;
            Check(QueryHit(us, MakeAttachmentResourceIdentity(color_tex), usage) &&
                  ResourceUsage::Write == usage,
                  "SH-4 颜色附件必须以 Write 命中");

            ShapeTarget second;
            second.colors = 1;
            second.color0 = color_depth_tex;
            diag = RecordShadowTargetUses(cmd, &second, &refused);
            Check(diag.Ok() && 0u == refused, "SH-4 第二个不同身份必须独立登记成功");
            Check(2u == us.GetActiveUseCount(), "SH-4 跨键登记必须各占一槽");

            ShapeTarget third;
            third.depth = shadow_depth_tex;
            diag = RecordShadowTargetUses(cmd, &third, &refused);
            Check(FrameSubmitStatus::Blocked == diag.status && ReasonIs(diag, "use-capacity-exhausted"),
                  "SH-4 容量耗尽必须 Blocked/use-capacity-exhausted");
            Check(1u == refused, "SH-4 容量耗尽必须恰好计 1 条被拒");
            Check(2u == us.GetActiveUseCount(), "SH-4 被拒登记不得膨胀槽位");
            Check(!QueryHit(us, MakeAttachmentResourceIdentity(shadow_depth_tex), usage),
                  "SH-4 被拒的键不得命中（身份不混叠）");

            ok = true;
        } while (false);

        Check(!cmd->End(), "R1-D 容量失败毒化录制后 End 必须返回失败");
        Check(cmd->GetUseSet().IsUsePoisoned(), "R1-D 容量失败必须标记录制失效");
        Check(cmd->RequestUseDiscard("bench-shadow-capacity-poisoned").Ok()
                  && cmd->ConfirmUseDiscard("bench-shadow-shape-done").Ok(),
              "R1-D 失效录制按丢弃协议收尾（不得发布 Recorded）");
        Check(0u == cmd->GetUseSet().GetActiveUseCount(), "形状相位收尾后不得残留活跃用途");
        Check(ok, "SH-4 形状与容量相位必须全部走通");

        delete cmd;
    }

    // ── SH-3/SH-5：真实目标登记 → 提交 → 证明 → 收敛 → 多 strip 全新集合 ────────
    bool PhaseSubmitAndConverge(IRenderTarget *rt, Texture2D *depth_tex, Texture2D *unregistered)
    {
        RenderCmdBuffer *cmd = rt->BeginRender();
        if (!Check(cmd != nullptr, "SH-3 离屏目标 BeginRender 必须给出命令缓冲"))
            return false;

        hgl::render::vulkan::Queue *queue = rt->GetQueue();
        if (!Check(queue != nullptr, "SH-3 离屏目标必须自带提交队列"))
            return false;

        ResourceUseSet &us = cmd->GetUseSet();
        if (!Check(ResourceUseSetState::Recording == us.GetState(),
                   "SH-3 BeginRender 之后用途集合必须处于 Recording"))
            return false;

        uint32_t refused = 9;
        FrameDiag diag = RecordShadowTargetUses(cmd, rt, &refused);
        if (!Check(diag.Ok() && ReasonIs(diag, "shadow-uses-registered") && 0u == refused,
                   "SH-3 深度-only 阴影目标必须登记成功且无被拒条目"))
            return false;

        const ResourceIdentity key = MakeAttachmentResourceIdentity(depth_tex);
        Check(IsUsableResourceIdentity(key) &&
              SameResourceIdentity(key,MakeResourceIdentity(depth_tex->GetHandle())),
              "SH-3 附件身份必须取纹理本体登记句柄（不是进程计数器）");
        Check(1u == us.GetActiveUseCount(), "SH-3 深度-only 目标必须恰好登记 1 条用途");

        ResourceUsage usage = ResourceUsage::Read;
        Check(QueryHit(us, key, usage) && ResourceUsage::Write == usage,
              "SH-3 阴影深度附件必须以 Write 命中");
        Check(!QueryHit(us, MakeAttachmentResourceIdentity(unregistered), usage),
              "SH-3 未登记的附件键不得命中");

        // R1：同一录制同键重复 Write 合并为一个持有并返回 Already；跨录制仍独占。
        diag = RecordShadowAttachmentUse(cmd, depth_tex, ResourceUsage::Write);
        Check(FrameSubmitStatus::Already == diag.status && ReasonIs(diag, "hold-reused"),
              "SH-3 同键重复 Write 必须 Already/hold-reused");
        Check(1u == us.GetActiveUseCount(), "SH-3 重复登记不得膨胀槽位");

        diag = RecordShadowTargetUses(cmd, rt, &refused);
        Check(diag.Ok() && 0u == refused,
              "SH-3 聚合入口重登记同一目标复用已有持有且 refused=0");
        Check(1u == us.GetActiveUseCount(), "SH-3 聚合入口不得新增重复槽");

        rt->EndRender();

        const SubmitResult res = rt->SubmitDetailed();
        if (!Check(res.IsSubmitted() && res.token.IsValid(), "SH-3 阴影目标真实提交必须成功并带凭据"))
            return false;
        if (!Check(WaitProven(*queue, res.token), "SH-3 阴影提交必须可证明完成"))
            return false;

        ResourceUseSetReport live{};
        us.GetReport(live);
        Check(1u == live.uses_active, "SH-3 证明前阴影写用途仍在飞");

        if (live.submits_live >= 1u &&
            !Check(us.ReportCompletion(res.token.queue_instance, res.token.submit_serial,
                                       DependencyCompletion::Complete).Ok(),
                   "SH-3 完成回报必须被接受"))
            return false;

        Check(cmd->ConfirmUseReset("bench-shadow-proven").Ok(),
              "SH-3 证明完成后必须可确认 reset");

        ResourceUseSetReport done{};
        us.GetReport(done);
        Check(0u == done.uses_active && done.Clean(), "SH-3 收敛后报告必须 Clean 且无活跃用途");

        // 生产 dirty-rect 形态：同一目标再次 BeginRender ⇒ 全新集合，同一附件可再写。
        RenderCmdBuffer *next = rt->BeginRender();
        if (!Check(next != nullptr, "SH-5 同一目标必须可再次 BeginRender（多 strip）"))
            return false;

        ResourceUseSet &next_us = next->GetUseSet();
        Check(0u == next_us.GetActiveUseCount(), "SH-5 新 strip 的用途集合必须从零开始");

        diag = RecordShadowTargetUses(next, rt, &refused);
        Check(diag.Ok() && 0u == refused, "SH-5 新 strip 必须能重新登记同一附件的 Write");
        Check(1u == next_us.GetActiveUseCount(), "SH-5 新 strip 必须恰好登记 1 条用途");

        rt->EndRender();
        const SubmitResult res2 = rt->SubmitDetailed();
        if (!Check(res2.IsSubmitted() && WaitProven(*queue, res2.token),
                   "SH-5 第二个 strip 必须同样可提交可证明"))
            return false;

        ResourceUseSetReport live2{};
        next_us.GetReport(live2);
        if (live2.submits_live >= 1u)
            Check(next_us.ReportCompletion(res2.token.queue_instance, res2.token.submit_serial,
                                           DependencyCompletion::Complete).Ok(),
                  "SH-5 第二个 strip 的完成回报必须被接受");

        Check(next->ConfirmUseReset("bench-shadow-strip2").Ok(),
              "SH-5 第二个 strip 证明后必须可确认 reset");
        Check(0u == next_us.GetActiveUseCount(), "SH-5 第二个 strip 收敛后不得残留用途");
        return true;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestShadowUsesGPU"));

    DeviceProbe probe;
    if (!probe.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        probe.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    // GraphicsContext 析构按 fail-fast 契约 abort：关闭未到终态宁可丢弃所有权，
    // 也不把契约违约升级成整个套件的崩溃（与 rh6-upload 同口径）。
    // 观察者必须比上下文活得久：管理器由 module_manager 持有，直到 Close 才析构。
    SilentObserver observer;
    hgl::AutoDelete<GraphicsContext> graphics{ new GraphicsContext(probe.device) };

    auto close_terminal = [&probe, &graphics]() -> bool
    {
        if (probe.device)
        {
            DeviceCloseReport step;
            Check(probe.device->PrepareCloseGate(DeviceClosePolicy::Default()).status != DeviceCloseStatus::Error, "设备预检门不得以 Error 结束");
            Check(probe.device->CloseStopAdmissions(step), "关闭必须关闭提交准入");
            Check(probe.device->CloseResolveRecorded(step), "关闭必须解析已录制命令单元");
            Check(probe.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step), "关闭必须排空已提交工作");
            Check(probe.device->CloseQuiesce(step), "关闭必须证明静默");
        }

        for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
            graphics->Close();

        if (graphics->IsClosed())
            return true;

        const DeviceCloseReport &report = graphics->GetCloseReport();
        GLogError(u8"rh6-shadow 关闭未到终态：status=%d stage=%d，丢弃上下文所有权以免中止套件",
                  static_cast<int>(report.status), static_cast<int>(report.stage));
        graphics.Discard();
        return false;
    };

    int exit_code = 1;
    do
    {
        if (!Check(graphics->Initialize(), "设备已就位，GraphicsContext::Initialize() 必须完成"))
            break;

        // GraphicsContext::Initialize() 不建 RenderTargetManager（生产由 AppFramework
        // 在 ECSContext 就位后创建并回设）。这里照同一条路径建：交给 module_manager
        // 持有，Close 的 DestroyDependents 阶段统一回收，顺序与生产一致。
        GraphicsContext *gc = graphics;
        RenderTargetManager *rtm = new RenderTargetManager(
            gc, &observer,
            graphics->GetTextureManager(), graphics->GetRenderPassManager());
        if (!Check(graphics->GetModuleManager()->Register(rtm), "RenderTargetManager 必须注册成功"))
            break;
        if (!Check(graphics->GetRenderTargetManager() == rtm, "RenderTargetManager 必须回设到上下文"))
            break;

        // 与 MainLightShadowSystem 建级联 RT 完全同一种 desc（depth-only / D32F）。
        RenderTargetOwnership shadow_rt = rtm->Create(RenderTargetDesc::OffscreenDepthOnly(
            64, 64, AnsiString("ShadowUsesProbe"), PF_D32F));
        RenderTargetOwnership color_rt = rtm->Create(RenderTargetDesc::OffscreenColorDepth(
            64, 64, AnsiString("ShadowUsesColorProbe")));

        if (!Check(shadow_rt && shadow_rt->hasDepth() && shadow_rt->GetDepthTexture(),
                   "深度-only 阴影目标必须创建成功且带深度附件"))
            break;
        if (!Check(color_rt && color_rt->GetColorTexture(0) && color_rt->GetDepthTexture(),
                   "颜色+深度目标必须创建成功且两类附件齐备"))
            break;

        Texture2D *shadow_depth = shadow_rt->GetDepthTexture();
        Texture2D *color_tex    = color_rt->GetColorTexture(0);
        Texture2D *color_depth  = color_rt->GetDepthTexture();

        Check(!SameResourceIdentity(MakeAttachmentResourceIdentity(shadow_depth),
                                    MakeAttachmentResourceIdentity(color_depth)),
              "不同附件的资源身份必须互不相同");
        Check(!IsUsableResourceIdentity(MakeAttachmentResourceIdentity(nullptr)),
              "空附件的身份必须为空（交由集合的身份门拒绝）");

        PhaseGates(probe, shadow_rt.get(), shadow_depth);
        PhaseShapeAndCapacity(probe, color_tex, color_depth, shadow_depth);

        // 颜色+深度目标：两条附件各一条 Write（MRT 形状的聚合口径）。
        {
            RenderCmdBuffer *cmd = color_rt->BeginRender();
            if (Check(cmd != nullptr, "颜色+深度目标 BeginRender 必须给出命令缓冲"))
            {
                uint32_t refused = 9;
                const FrameDiag diag = RecordShadowTargetUses(cmd, color_rt.get(), &refused);
                Check(diag.Ok() && 0u == refused, "SH-2 颜色+深度目标必须整体登记成功");
                Check(2u == cmd->GetUseSet().GetActiveUseCount(),
                      "SH-2 颜色+深度目标必须登记 2 条写用途");

                ResourceUsage usage = ResourceUsage::Read;
                Check(QueryHit(cmd->GetUseSet(), MakeAttachmentResourceIdentity(color_tex), usage) &&
                      ResourceUsage::Write == usage, "SH-2 颜色附件必须以 Write 命中");
                Check(QueryHit(cmd->GetUseSet(), MakeAttachmentResourceIdentity(color_depth), usage) &&
                      ResourceUsage::Write == usage, "SH-2 深度附件必须以 Write 命中");

                color_rt->EndRender();
                Check(cmd->ConfirmUseReset("bench-shadow-color-registered").Ok(),
                      "SH-2 只登记不提交的颜色目标必须可确认 reset");
            }
        }

        if (!Check(PhaseSubmitAndConverge(shadow_rt.get(), shadow_depth, color_depth),
                   "SH-3/SH-5 阴影目标登记-提交-证明-收敛与多 strip 必须闭环"))
            break;

        // R1-E：交换链录制失效必须上报 RenderSystemCore/WorldRenderRunner，立即废弃
        // acquire 并请求重建；重建后的下一帧必须可正常 acquire/record/submit/present。
        {
            SwapchainModule *sc = new SwapchainModule(gc,&observer,gc->GetTextureManager(),rtm,gc->GetRenderPassManager());
            if (!Check(sc != nullptr && gc->GetModuleManager()->Register(sc),
                       "R1-E SwapchainModule 必须可注册"))
                break;
            SwapchainRenderTarget *sc_rt = sc->GetRenderTarget();
            if (!Check(sc_rt != nullptr, "R1-E 交换链目标必须创建成功"))
                break;

            const auto record_empty_pass = [](RenderCmdBuffer *cmd, SwapchainRenderTarget *target)
            {
                if (!cmd->BeginRendering(target))
                    return false;
                cmd->EndRenderingPresent(target);
                return true;
            };

            // 正常帧基线。
            if (!Check(sc_rt->NextFrame(), "R1-E 正常下一帧必须可 acquire"))
                break;
            RenderCmdBuffer *sc_cmd = sc_rt->BeginRender();
            if (!Check(sc_cmd != nullptr && sc_rt->IsRenderRecordingValid(),
                       "R1-E 正常帧 BeginRender 后录制有效"))
                break;
            Check(record_empty_pass(sc_cmd, sc_rt), "R1-E 正常帧最小渲染通道必须把交换链图像转入呈现布局");
            sc_rt->EndRender();
            if (!Check(sc_rt->IsRenderRecordingValid(), "R1-E 正常帧 EndRender 后录制仍有效"))
                break;
            SubmitResult sc_res = sc_rt->SubmitDetailed(nullptr, 0);
            if (!Check(sc_res.IsSubmitted(), "R1-E 正常交换链帧必须可提交"))
                break;
            Check(sc_rt->LastPresentOk(), "R1-E 正常交换链帧必须可 present");
            (void)sc_rt->WaitFence();

            // 注入一：acquire 后首项必需失败（零用途槽），不得提交/呈现。
            if (!Check(sc_rt->NextFrame(), "R1-E 注入首项失败前必须可 acquire"))
                break;
            const uint64_t script_submits_before = sc_rt->GetQueue()
                ? sc_rt->GetQueue()->GetSubmitCount() : 0u;
            sc_cmd = sc_rt->BeginRender();
            if (!Check(sc_cmd != nullptr, "R1-E 注入首项失败 BeginRender"))
                break;
            sc_cmd->NoteUseFailure("TestWSI","injected-first-required-failure",true);
            sc_rt->EndRender();
            Check(!sc_rt->IsRenderRecordingValid(), "R1-E 首项失败后 IsRenderRecordingValid 必须为 false");
            Check(sc_rt->NeedsResize(), "R1-E 首项失败必须立即请求重建/废弃 acquire");
            Check(sc_rt->GetQueue() && sc_rt->GetQueue()->GetSubmitCount() == script_submits_before,
                  "R1-E 失败帧不得进入队列提交");
            Check(!sc_rt->NextFrame(), "R1-E 未消费 acquire 必须拒绝下一次 NextFrame 直到重建");
            Check(sc_cmd->GetUseSet().GetState()==ResourceUseSetState::DiscardConfirmed
                      && 0u==sc_cmd->GetUseSet().GetActiveUseCount(),
                  "R1-E 首项失败由所有者确认丢弃后才释放用途");

            // 重建后下一帧必须真实完成 acquire/record/submit/present。
            sc->OnResize(sc_rt->GetExtent());
            sc_rt = sc->GetRenderTarget();
            if (!Check(sc_rt != nullptr && sc_rt->NextFrame(),
                       "R1-E 首项失败重建后必须可正常 acquire"))
                break;
            sc_cmd = sc_rt->BeginRender();
            if (!Check(sc_cmd != nullptr && sc_rt->IsRenderRecordingValid(),
                       "R1-E 首项失败重建后下一帧必须可录制"))
                break;
            // 已有用途后中途失败：保持旧持有直到确认丢弃，拒绝提交。
            uint32_t refused_sc = 0u;
            const FrameDiag reg = RecordShadowTargetUses(sc_cmd, shadow_rt.get(), &refused_sc);
            Check(reg.Ok() && 0u == refused_sc, "R1-E 重建后正常登记阴影用途");
            sc_cmd->NoteUseFailure("TestWSI","injected-mid-required-failure",true);
            const uint32_t before_discard = sc_cmd->GetUseSet().GetActiveUseCount();
            Check(before_discard >= 1u, "R1-E 中途失败前已有持有");
            sc_rt->EndRender();
            Check(!sc_rt->IsRenderRecordingValid(), "R1-E 中途失败后录制无效");
            Check(sc_cmd->GetUseSet().GetActiveUseCount() == 0u
                      && sc_cmd->GetUseSet().GetState()==ResourceUseSetState::DiscardConfirmed,
                  "R1-E 中途失败确认丢弃后旧持有释放");
            Check(sc_rt->NeedsResize(), "R1-E 中途失败同样请求重建");

            sc->OnResize(sc_rt->GetExtent());
            sc_rt = sc->GetRenderTarget();
            if (!Check(sc_rt != nullptr && sc_rt->NextFrame(),
                       "R1-E 中途失败重建后必须可正常 acquire"))
                break;
            sc_cmd = sc_rt->BeginRender();
            if (!Check(sc_cmd != nullptr && sc_rt->IsRenderRecordingValid(),
                       "R1-E 中途失败重建后下一帧必须可录制"))
                break;
            Check(record_empty_pass(sc_cmd, sc_rt), "R1-E 重建恢复帧最小渲染通道必须可录制");
            sc_rt->EndRender();
            if (!Check(sc_rt->IsRenderRecordingValid(), "R1-E 恢复帧录制必须有效"))
                break;
            sc_res = sc_rt->SubmitDetailed(nullptr, 0);
            Check(sc_res.IsSubmitted() && sc_rt->LastPresentOk(),
                  "R1-E 恢复后的下一帧必须真实提交并 present");
            (void)sc_rt->WaitFence();

            // R1-H 反例：队列提交成功但 Present 失败 —— GPU 已接受事实与凭据必须保留，
            // 不得按提交失败回滚（后续 CPU 状态由真实 queue status=Submitted 收敛）。
            if (Check(sc_rt->NextFrame(), "R1-H Present 失败注入前必须可 acquire"))
            {
                sc_cmd = sc_rt->BeginRender();
                if (Check(sc_cmd != nullptr && sc_rt->IsRenderRecordingValid(),
                          "R1-H Present 失败注入帧必须可录制"))
                {
                    Check(record_empty_pass(sc_cmd, sc_rt), "R1-H 注入帧最小渲染通道必须可录制");
                    sc_rt->EndRender();
                    ::hgl::render::vulkan::SubmissionFaults::Arm(::hgl::render::vulkan::kSubmissionFaultPresentFail, 1u);
                    const ::hgl::render::vulkan::SubmitResult present_failed = sc_rt->SubmitDetailed(nullptr, 0);
                    const bool present_failed_submitted = present_failed.IsSubmitted();
                    const bool present_failed_ok = sc_rt->LastPresentOk();
                    const bool present_failed_token_valid = sc_rt->GetLastQueueSubmission().IsValid();
                    const uint32_t present_failed_hits =
                        ::hgl::render::vulkan::SubmissionFaults::Hits(::hgl::render::vulkan::kSubmissionFaultPresentFail);
                    ::hgl::render::vulkan::SubmissionFaults::Clear();
                    Check(present_failed_submitted && !present_failed_ok
                              && present_failed_token_valid && present_failed_hits >= 1u,
                          "R1-H 队列提交成功但 Present 失败必须保留提交事实与真实凭据");
                    (void)sc_rt->WaitFence();
                }
            }
        }

        GLogInfo(u8"[rh6-shadow] 阴影附件写用途登记：门控 / 聚合 / 容量 / 真实提交闭环全部通过");
        exit_code = 0;
    } while (false);

    Check(close_terminal(), "上下文必须关闭到终态");
    probe.Teardown();
    Check(0u == probe.validation_errors, "全程不得出现 Vulkan validation 错误");

    if (0 == g_failed && 0 == exit_code)
    {
        GLogInfo(u8"=== TestShadowUsesGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestShadowUsesGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
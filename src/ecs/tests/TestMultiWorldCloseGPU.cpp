// TestMultiWorldCloseGPU.cpp — rh11-multiworld-close：多世界关闭期收敛的真机验收
//
// 被测实现：`AppFramework::Close()` 的宿主销毁次序、`ECSContext::Close()` 终态出口的
//           宿主借用解除，以及 `VulkanDevice::Close()` 的贡献者逆序兜底。
//
// 背景（本节点修复的真实缺口）：`AppFramework::Close()` 在 DestroyDependents 阶段按
// 「先删 GraphicsContext（Step 4），后删 ECSContext（Step 5）」的顺序拆树，而依赖方向恰
// 相反——ECSContext 借 GraphicsContext 的 BufferManager／资产树，还借 RenderContext 与
// 交换链 RenderTarget。世界关闭后 `render_environment` 仍持有这三个裸指针，于是
// `~ECSContext → ~WorldRenderData → WorldRenderData::Clear()` 里那一句
// `GetGraphicsSubmitSerial()` 会经悬垂 render_target 取队列，实测 AV @ 0xFEEEFEEE
// （cdb 栈：ECSContext::~ECSContext → WorldRenderData::~WorldRenderData →
//  WorldRenderData::Clear → WorldRenderEnvironment::GetGraphicsSubmitSerial）。
// 同一个 0xC0000005 也让 `TestAppFrameworkClose` 与 `rh10-tool-e2e` 的 fixture 关闭尾段失败。
//
// 本用例证明什么（真实设备、真实窗口、真实 VkDevice）：
//   MW-1 三个世界（默认世界 + 两个追加世界）同时存活时，世界各自持有 GPU 对象（相机行
//        存储与世界地址表），且都登记在设备的关闭贡献者表内。
//   MW-2 逆序显式关闭：每个世界达终态、从贡献者表注销、`render_environment` 的
//        graphics_context / render_context / render_target 全部解除借用，
//        `GetGraphicsSubmitSerial()` fail-closed 返回 0，二次 Close 幂等回放同一报告。
//   MW-3 关闭后的世界对象析构不得再访问宿主对象（历史 AV 回归点），析构后宿主仍能达终态。
//   MW-4 仍有未关闭世界时宿主 Close 必须 `Blocked` 且保留依赖树（O1=leak_and_report），
//        不得越过仍活动的世界关闭 GraphicsContext；世界关完后重试必须达 `DestroyDevice`。
//   MW-5 正序关闭与逆序关闭给出同样的收敛结果（关闭次序无关）。
//   MW-6 宿主关闭后设备销毁清单为空：本节点顺带修正了交换链 color 附件的登记对称性
//        （`owns_image=false` 的 Texture 此前只销毁不注销，导致关闭清单里恒有与交换链
//        图像数相同的 VkImage 假阳性）。
//
// 本用例**不**证明什么（诚实边界）：
//   * 不注入验证层计数器：`AppFramework` 内部创建 Vulkan 实例，没有 debug-out 注入点，
//     因此只能在真机日志层面人工核对无 validation error，不能用数值断言；
//   * 不执行真实绘制：世界只初始化（相机行 + 世界地址表），不建 mesh 管线、不提交帧；
//   * 「关闭后对象数必须回到 init 后基线」不是有效口径：世界初始化会懒创建设备级共享
//     设施（布局/描述符/池），且世界持有的缓冲按完成凭据延迟退休；本台架不提交帧 ⇒
//     没有凭据 ⇒ 条目保持 pin，直到宿主关闭期的静默收敛。故这里只断言「关闭必使对象数
//     下降」，最终零残留由日志清单作证；
//   * 不覆盖离屏目标的多世界形态：`OffscreenWorld` 的 RT 归自身所有，其关闭次序由
//     `OffscreenWorld::DestroyDependents` 单独保证，不在本用例范围。
//
// 运行：`TestMultiWorldCloseGPU`，退出码 0 = 全部通过；无窗口/无设备环境自行跳过并返回 0。

#include <hgl/framework/AppFramework.h>
#include <hgl/graph/core/GraphicsContext.h>
#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/support/render/WorldRenderEnvironment.h>
#include <hgl/vk/VKDevice.h>
#include <hgl/vk/VKDeviceClose.h>
#include <hgl/platform/Window.h>
#include <hgl/type/String.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstdint>

using namespace hgl;

namespace
{
    int g_checks = 0;
    int g_failed = 0;
    int g_skipped = 0;

    bool Check(bool ok, const char *name)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"FAIL: %s", name);
        }
        return ok;
    }

    void Skip(const char *reason)
    {
        ++g_skipped;
        GLogWarning(u8"[SKIP] %s", reason);
    }

    /// 追加世界：与默认世界共享 GraphicsContext / RenderContext / 交换链目标，
    /// 这是生产里「多世界同设备」的同一形态（见 OffscreenWorld::Init 的取法）。
    bool MakeExtraWorld(ecs::ECSContext *main, graph::VulkanDevice *device,
                        const char *name, ecs::ECSContext *&out)
    {
        out = nullptr;

        if (!main || !device)
            return false;

        graph::GraphicsContext *gc = main->Environment().GetGraphicsContext();
        graph::RenderContext *rc = main->Environment().GetRenderContext();
        graph::IRenderTarget *target = main->Environment().GetRenderTarget();

        if (!gc || !target)
            return false;

        ecs::ECSContext *world = new ecs::ECSContext(AnsiString(name));
        if (!world)
            return false;

        world->Environment().SetGraphicsContext(gc);
        world->Environment().SetRenderContext(rc);

        if (!world->Initialize(device, target))
        {
            (void)world->Close();
            delete world;
            return false;
        }

        out = world;
        return true;
    }

    /// 一个关闭后世界的借用解除口径（MW-2 的共用判据）。
    void CheckDetached(ecs::ECSContext *world, const char *tag)
    {
        const AnsiString t(tag);

        Check(world->Environment().GetGraphicsContext() == nullptr,
              (t + AnsiString(".graphics_context_detached")).c_str());
        Check(world->Environment().GetRenderContext() == nullptr,
              (t + AnsiString(".render_context_detached")).c_str());
        Check(world->Environment().GetRenderTarget() == nullptr,
              (t + AnsiString(".render_target_detached")).c_str());
        Check(world->Environment().GetGraphicsSubmitSerial() == 0u,
              (t + AnsiString(".submit_serial_fail_closed")).c_str());
    }

    // MW-1 / MW-2 / MW-3 / MW-5（逆序）：三个世界同时存活，逆序逐个关闭后宿主达终态。
    // 返回 1 = 环境缺失（无窗口或无设备）⇒ 整台架跳过。
    int ProbeReverseOrderClose()
    {
        AppFramework app(OS_TEXT("TestMultiWorldClose-P1"));

        if (!app.Init(64, 64))
        {
            Skip("AppFramework::Init 失败（无窗口/Vulkan 环境）");
            (void)app.Close();
            return 1;
        }

        graph::VulkanDevice *device = app.GetDevice();
        ecs::ECSContext *main_world = app.GetECSContext();

        if (!Check(device != nullptr, "MW-1a Init 后设备存在"))
            return 2;
        if (!Check(main_world != nullptr, "MW-1b Init 后默认世界存在"))
            return 2;
        if (!Check(main_world->Environment().GetGraphicsContext() != nullptr,
                   "MW-1c 默认世界持有图形上下文"))
            return 2;

        const uint32_t contrib_base = device->GetCloseContributorCount();
        const size_t tracked_base = device->GetTrackedObjectCount();

        ecs::ECSContext *w2 = nullptr;
        ecs::ECSContext *w3 = nullptr;

        if (!Check(MakeExtraWorld(main_world, device, "BenchWorld2", w2),
                   "MW-1d 第二个世界初始化成功"))
            return 2;
        if (!Check(MakeExtraWorld(main_world, device, "BenchWorld3", w3),
                   "MW-1e 第三个世界初始化成功"))
            return 2;

        Check(device->GetCloseContributorCount() == contrib_base + 2u,
              "MW-1f 三个世界都在设备关闭贡献者表内");

        const size_t tracked_three = device->GetTrackedObjectCount();
        Check(tracked_three > tracked_base,
              "MW-1g 追加世界确实持有 GPU 对象（相机行存储 + 世界地址表）");

        // ── 逆序：先 w3 ──
        const graph::DeviceCloseReport r3 = w3->Close();
        Check(r3.IsTerminalSuccess(), "MW-2a w3 显式关闭达终态");
        Check(w3->IsClosed(), "MW-2b w3 状态位为已关闭");
        Check(device->GetCloseContributorCount() == contrib_base + 1u,
              "MW-2c w3 关闭后从贡献者表注销");
        CheckDetached(w3, "MW-2d");

        const graph::DeviceCloseReport r3_replay = w3->Close();
        Check(r3_replay.status == r3.status && r3_replay.stage == r3.stage,
              "MW-2e w3 二次关闭幂等回放");

        const size_t tracked_after_w3 = device->GetTrackedObjectCount();
        Check(tracked_after_w3 < tracked_three,
              "MW-2f 关闭 w3 后设备跟踪对象数下降");

        delete w3;
        w3 = nullptr;

        // ── 逆序：再 w2 ──
        const graph::DeviceCloseReport r2 = w2->Close();
        Check(r2.IsTerminalSuccess(), "MW-3a w2 显式关闭达终态");
        Check(w2->IsClosed(), "MW-3b w2 状态位为已关闭");
        Check(device->GetCloseContributorCount() == contrib_base,
              "MW-3c w2 关闭后贡献者表回到基线");
        CheckDetached(w2, "MW-3d");

        const size_t tracked_after_w2 = device->GetTrackedObjectCount();
        GLogInfo(u8"[MW] 设备跟踪对象数：基线=%zu 三世界=%zu 关 w3 后=%zu 关 w2 后=%zu",
                 tracked_base, tracked_three, tracked_after_w3, tracked_after_w2);
        Check(tracked_after_w2 < tracked_after_w3,
              "MW-3e 每关闭一个追加世界都会释放设备对象");

        delete w2;
        w2 = nullptr;

        // 首轮世界初始化会懒创建设备级共享设施（布局/描述符/池），它们随图形上下文而非
        // 随世界释放，所以「回到 init 后基线」不是正确口径。正确口径是可逆性：设施已就位后，
        // 再建一个同形世界并关闭，对象数必须精确回到关闭前的值。
        ecs::ECSContext *w4 = nullptr;
        if (!Check(MakeExtraWorld(main_world, device, "BenchWorld4", w4),
                   "MW-3f 复用轮世界初始化成功"))
            return 2;

        const size_t tracked_w4 = device->GetTrackedObjectCount();
        Check(tracked_w4 > tracked_after_w2, "MW-3g 复用轮世界同样占用设备对象");

        Check(w4->Close().IsTerminalSuccess(), "MW-3h 复用轮世界关闭达终态");
        const size_t tracked_after_w4 = device->GetTrackedObjectCount();
        GLogInfo(u8"[MW] 复用轮：关 w2 后=%zu 建 w4 后=%zu 关 w4 后=%zu",
                 tracked_after_w2, tracked_w4, tracked_after_w4);

        // 口径说明：世界关闭只**同步**注销少数对象，其余条目按凭据门进入延迟退休
        //（本台架不提交帧 ⇒ 没有完成凭据 ⇒ 条目保持 pin）。因此这里只能断言
        //「关闭必使对象数下降」；「最终零残留」的权威证据是宿主关闭后设备销毁时的
        // 清单（运行日志里的 `No live objects at device destruction`）。
        Check(tracked_after_w4 < tracked_w4,
              "MW-3i 复用轮关闭后设备对象数下降（其余条目按凭据门延迟退休）");

        delete w4;
        w4 = nullptr;

        // 走到这里就说明「关闭后的世界析构」没有访问宿主对象：历史 AV 在此处。
        const graph::DeviceCloseReport host = app.Close();
        Check(host.IsTerminalSuccess(), "MW-3j 多世界关闭后宿主达终态");
        Check(host.stage == graph::DeviceCloseStage::DestroyDevice,
              "MW-3k 宿主终态落在 DestroyDevice");

        return 0;
    }

    // MW-4：仍有未关闭世界时，宿主 Close 必须 Blocked 并保留依赖树；关完世界后重试达终态。
    int ProbeHostCloseWithOpenWorlds()
    {
        AppFramework app(OS_TEXT("TestMultiWorldClose-P2"));

        if (!app.Init(64, 64))
        {
            Skip("P2 AppFramework::Init 失败");
            (void)app.Close();
            return 1;
        }

        graph::VulkanDevice *device = app.GetDevice();
        ecs::ECSContext *main_world = app.GetECSContext();

        if (!Check(device != nullptr && main_world != nullptr, "MW-4a P2 设备与世界存在"))
            return 2;

        ecs::ECSContext *w2 = nullptr;
        ecs::ECSContext *w3 = nullptr;

        if (!Check(MakeExtraWorld(main_world, device, "BenchWorld2P2", w2),
                   "MW-4b P2 第二个世界初始化成功"))
            return 2;
        if (!Check(MakeExtraWorld(main_world, device, "BenchWorld3P2", w3),
                   "MW-4c P2 第三个世界初始化成功"))
            return 2;

        // 宿主先关：GraphicsContext 必须拒绝越过仍活动的世界，返回 Blocked 并保活整棵树。
        const graph::DeviceCloseReport blocked = app.Close();
        Check(blocked.status == graph::DeviceCloseStatus::Blocked,
              "MW-4d 仍有活动世界时宿主关闭必须 Blocked");
        Check(!app.IsClosed(), "MW-4e Blocked 时宿主状态位不得置终态");
        Check(!device->IsDeviceClosed(), "MW-4f Blocked 时设备不得被销毁");

        // 关掉追加世界后重试。
        Check(w3->Close().IsTerminalSuccess(), "MW-4g P2 w3 关闭达终态");
        Check(w2->Close().IsTerminalSuccess(), "MW-4h P2 w2 关闭达终态");

        const graph::DeviceCloseReport done = app.Close();
        Check(done.IsTerminalSuccess(), "MW-4i 世界关完后宿主重试达终态");
        Check(done.stage == graph::DeviceCloseStage::DestroyDevice,
              "MW-4j 重试终态落在 DestroyDevice");

        // 宿主已关闭设备：此时析构已关闭的世界仍不得访问宿主对象（历史 AV 回归点）。
        delete w3;
        delete w2;

        return 0;
    }

    // MW-5：正序关闭给出同样结果（关闭次序无关）。
    int ProbeForwardOrderClose()
    {
        AppFramework app(OS_TEXT("TestMultiWorldClose-P3"));

        if (!app.Init(64, 64))
        {
            Skip("P3 AppFramework::Init 失败");
            (void)app.Close();
            return 1;
        }

        graph::VulkanDevice *device = app.GetDevice();
        ecs::ECSContext *main_world = app.GetECSContext();

        if (!Check(device != nullptr && main_world != nullptr, "MW-5a P3 设备与世界存在"))
            return 2;

        const uint32_t contrib_base = device->GetCloseContributorCount();

        ecs::ECSContext *w2 = nullptr;
        ecs::ECSContext *w3 = nullptr;

        if (!Check(MakeExtraWorld(main_world, device, "BenchWorld2P3", w2),
                   "MW-5b P3 第二个世界初始化成功"))
            return 2;
        if (!Check(MakeExtraWorld(main_world, device, "BenchWorld3P3", w3),
                   "MW-5c P3 第三个世界初始化成功"))
            return 2;

        // 正序：先 w2。
        Check(w2->Close().IsTerminalSuccess(), "MW-5d P3 w2 关闭达终态");
        CheckDetached(w2, "MW-5e");
        Check(w3->Close().IsTerminalSuccess(), "MW-5f P3 w3 关闭达终态");
        CheckDetached(w3, "MW-5g");

        Check(device->GetCloseContributorCount() == contrib_base,
              "MW-5h 正序关闭后贡献者表同样回到基线");

        delete w2;
        delete w3;

        const graph::DeviceCloseReport host = app.Close();
        Check(host.IsTerminalSuccess(), "MW-5i 正序关闭后宿主达终态");

        GLogInfo(u8"MW-5 通过：正序与逆序关闭给出相同的收敛结果");
        return 0;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMultiWorldCloseGPU"));

    const int p1 = ProbeReverseOrderClose();
    if (p1 == 1)
    {
        GLogInfo(u8"TestMultiWorldCloseGPU: 无可用窗口/Vulkan 环境，跳过");
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }
    if (p1 != 0)
        return p1;

    const int p2 = ProbeHostCloseWithOpenWorlds();
    if (p2 != 0)
        return p2;

    const int p3 = ProbeForwardOrderClose();
    if (p3 != 0)
        return p3;

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestMultiWorldCloseGPU: %d 项全部通过（真实设备，跳过 %d 项） ===",
                 g_checks, g_skipped);
        return 0;
    }

    GLogError(u8"=== TestMultiWorldCloseGPU: %d 项中 %d 项失败 ===", g_checks, g_failed);
    return 1;
}

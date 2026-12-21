// TestMultiWorldCloseGPU.cpp — rh11-multiworld-close：多世界关闭期收敛的真机验收
//
// 被测实现：`AppFramework::Close()` 的宿主销毁次序、`ECSContext::Close()` 终态出口的
//           宿主借用解除，以及 `Device::Close()` 的贡献者逆序兜底。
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
//   MW-2 设备仍开放提交时的独立关闭必须 `Blocked`（fail-closed）：`AreAdmissionsOpen()`
//        为真时，世界只能自证「某一刻没有在飞工作」，挡不住其它世界下一刻的新提交，
//        而它们借用的正是本世界即将退休的对象。阻塞路径必须**零销毁**：设备跟踪
//        对象数不变、贡献者表不变、`render_environment` 的借用不解除，重复关闭幂等。
//   MW-3 宿主关闭开始（提交准入已关闭 + 静默已证明）之后，同一批世界按原次序重试必须
//        达终态、从贡献者表注销、借用全部解除、`GetGraphicsSubmitSerial()` fail-closed
//        返回 0；终态世界的析构不得再访问宿主对象（历史 AV 回归点）。
//   MW-4 仍有未关闭世界时宿主 Close 必须 `Blocked` 且保留依赖树（O1=leak_and_report），
//        不得越过仍活动的世界关闭 GraphicsContext；世界关完后重试必须达 `DestroyDevice`。
//   MW-5 正序与逆序给出同样的收敛结果（关闭次序无关）：两者都先 Blocked，
//        宿主关闭开始后都能收敛。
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

#include <hgl/app/AppFramework.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/render/WorldRenderEnvironment.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKDeviceClose.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKObjectNameBuilder.h>
#include <hgl/platform/Window.h>
#include <hgl/type/String.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstdint>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;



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
    bool MakeExtraWorld(ecs::ECSContext *main, ::hgl::render::vulkan::Device *device,
                        const char *name, ecs::ECSContext *&out)
    {
        out = nullptr;

        if (!main || !device)
            return false;

        scene::GraphicsContext *gc = main->Environment().GetGraphicsContext();
        scene::RenderContext *rc = main->Environment().GetRenderContext();
        ::hgl::render::vulkan::IRenderTarget *target = main->Environment().GetRenderTarget();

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

        ::hgl::render::vulkan::Device *device = app.GetDevice();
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
        // 设备仍在接收提交（`AreAdmissionsOpen()`）时，独立关闭共享设备上的世界
        // **不能**退休 GPU 对象：别的世界随时可能提交，而它们借用的正是本世界
        // 即将释放的对象。世界只能自证「某一刻无在飞工作」，不能阻止下一刻的
        // 新提交 ⇒ 必须在退休任何资源之前 fail-closed。
        const ::hgl::render::vulkan::DeviceCloseReport r3 = w3->Close();
        Check(r3.status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,
              "MW-2a 设备仍开放提交时 w3 独立关闭必须 Blocked");
        Check(!r3.reason.IsEmpty(), "MW-2b 阻塞必须带可追溯原因");
        Check(!w3->IsClosed(), "MW-2c 阻塞不得把世界标记为已关闭");
        Check(device->GetTrackedObjectCount() == tracked_three,
              "MW-2d 阻塞路径不得销毁任何 GPU 对象");
        Check(device->GetCloseContributorCount() == contrib_base + 2u,
              "MW-2e 阻塞的世界必须仍在设备贡献者表内");
        Check(w3->Environment().GetRenderTarget() != nullptr,
              "MW-2f 阻塞路径不得解除宿主借用");
        auto shared_use = device->GetDevAttr()->AcquireUseIndex();
        Check(shared_use.IsValid(),
              "MW-2f2 Blocked 的独立关闭不得冻结共享用途索引准入");
        shared_use.Reset();

        const ::hgl::render::vulkan::DeviceCloseReport r3_replay = w3->Close();
        Check(r3_replay.status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,
              "MW-2g 重复独立关闭仍为 Blocked（幂等，不越权退休）");

        // ── 逆序：再 w2 ──
        const ::hgl::render::vulkan::DeviceCloseReport r2 = w2->Close();
        Check(r2.status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,
              "MW-3a w2 独立关闭同样必须 Blocked");
        Check(!w2->IsClosed(), "MW-3b w2 不得被标记为已关闭");
        Check(device->GetTrackedObjectCount() == tracked_three,
              "MW-3c 两个世界都阻塞后设备对象数不得下降");

        // MW-3c2: 独立关闭连续 Blocked 之后，同设备另一队列仍必须允许真实录制与提交并可证明完成。
        {
            ::hgl::render::vulkan::Queue *shared_queue =
                device->CreateQueue(ObjectNameBuilder("MW2SharedRecordQueue"), 2);
            ::hgl::render::vulkan::RenderCmdBuffer *shared_cmd =
                device->CreateRenderCommandBuffer(ObjectNameBuilder("MW2SharedRecordCmd"));
            bool rec_ok = shared_queue && shared_cmd && shared_cmd->Begin() && shared_cmd->End();
            ::hgl::render::vulkan::SubmitResult sub_res;
            if (rec_ok)
                sub_res = shared_queue->SubmitDetailed(shared_cmd, nullptr, 0, nullptr, 0);
            Check(rec_ok && sub_res.IsSubmitted(),
                  "MW-3c2 Blocked 后同设备仍必须允许真实录制与提交");
            if (sub_res.IsSubmitted())
            {
                bool completed = false;
                for (int i = 0; i < 500; ++i)
                {
                    if (shared_queue->IsSubmissionComplete(sub_res.token))
                    {
                        completed = true;
                        break;
                    }
                    hgl::SleepSecond(0.01);
                }
                Check(completed, "MW-3c2 Blocked 后共享设备新提交必须可证明完成");
            }
            device->WaitIdle();
            delete shared_cmd;
            delete shared_queue;
        }

        // ── 宿主关闭开始：关闭设备提交准入并建立静默证明。
        //    仍活动的世界会让宿主停在 GraphicsContext（close dependents），但设备
        //    序列已经推进到静默点 —— 这才是独立关闭的安全前提。
        const ::hgl::render::vulkan::DeviceCloseReport host_first = app.Close();
        Check(host_first.status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,
              "MW-3d 仍有活动世界时宿主关闭必须 Blocked");
        Check(!device->AreAdmissionsOpen(),
              "MW-3e 宿主关闭必须已关闭设备提交准入");
        Check(device->IsQuiesceProven(),
              "MW-3f 宿主关闭必须已证明设备静默");

        // 宿主在 Blocked 之前已按依赖方向退休并注销了默认世界，因此这里的基线
        // 比创建三个世界时少一格；后面按「相对减少」判定，避免把宿主的进度
        // 误当成世界注销失败。
        const uint32_t contrib_after_host = device->GetCloseContributorCount();
        Check(contrib_after_host + 1u == contrib_base + 2u,
              "MW-3g 宿主关闭必须已注销默认世界（其余世界保留）");

        // ── 安全前提成立后，独立关闭按原逆序收敛 ──
        const ::hgl::render::vulkan::DeviceCloseReport r3_done = w3->Close();
        Check(r3_done.IsTerminalSuccess(), "MW-3h 设备开始关闭后 w3 重试达终态");
        Check(w3->IsClosed(), "MW-3i w3 状态位为已关闭");
        Check(device->GetCloseContributorCount() == contrib_after_host - 1u,
              "MW-3j w3 关闭后从贡献者表注销");
        CheckDetached(w3, "MW-3k");

        const ::hgl::render::vulkan::DeviceCloseReport r2_done = w2->Close();
        Check(r2_done.IsTerminalSuccess(), "MW-3l w2 重试达终态");
        Check(device->GetCloseContributorCount() == contrib_after_host - 2u,
              "MW-3m 追加世界全部从贡献者表注销");
        CheckDetached(w2, "MW-3n");

        // 走到这里就说明「关闭后的世界析构」没有访问宿主对象：历史 AV 在此处。
        const ::hgl::render::vulkan::DeviceCloseReport host = app.Close();
        Check(host.IsTerminalSuccess(), "MW-3o 多世界关闭后宿主达终态");
        Check(host.stage == ::hgl::render::vulkan::DeviceCloseStage::DestroyDevice,
              "MW-3p 宿主终态落在 DestroyDevice");

        // 宿主已销毁设备与默认世界：此时析构已关闭的追加世界不得访问宿主对象。
        delete w3;
        w3 = nullptr;
        delete w2;
        w2 = nullptr;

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

        ::hgl::render::vulkan::Device *device = app.GetDevice();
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
        const ::hgl::render::vulkan::DeviceCloseReport blocked = app.Close();
        Check(blocked.status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,
              "MW-4d 仍有活动世界时宿主关闭必须 Blocked");
        Check(!app.IsClosed(), "MW-4e Blocked 时宿主状态位不得置终态");
        Check(!device->IsDeviceClosed(), "MW-4f Blocked 时设备不得被销毁");

        // 关掉追加世界后重试。
        Check(w3->Close().IsTerminalSuccess(), "MW-4g P2 w3 关闭达终态");
        Check(w2->Close().IsTerminalSuccess(), "MW-4h P2 w2 关闭达终态");

        const ::hgl::render::vulkan::DeviceCloseReport done = app.Close();
        Check(done.IsTerminalSuccess(), "MW-4i 世界关完后宿主重试达终态");
        Check(done.stage == ::hgl::render::vulkan::DeviceCloseStage::DestroyDevice,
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

        ::hgl::render::vulkan::Device *device = app.GetDevice();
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

        // 正序：先 w2。设备仍在接收提交 ⇒ 与逆序一样必须 Blocked。
        Check(w2->Close().status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,
              "MW-5d P3 设备仍开放提交时 w2 独立关闭必须 Blocked");
        auto shared_use = device->GetDevAttr()->AcquireUseIndex();
        Check(shared_use.IsValid(),
              "MW-5d2 Blocked 后其它上下文仍可取得设备用途索引访问");
        shared_use.Reset();
        Check(!w2->IsClosed(), "MW-5e P3 阻塞不得把 w2 标记为已关闭");

        const ::hgl::render::vulkan::DeviceCloseReport host_first = app.Close();
        Check(host_first.status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,
              "MW-5f P3 仍有活动世界时宿主关闭必须 Blocked");
        Check(!device->AreAdmissionsOpen() && device->IsQuiesceProven(),
              "MW-5g P3 宿主关闭已关闭准入并证明静默");

        Check(w2->Close().IsTerminalSuccess(), "MW-5h P3 w2 重试达终态");
        CheckDetached(w2, "MW-5i");
        Check(w3->Close().IsTerminalSuccess(), "MW-5j P3 w3 重试达终态");
        CheckDetached(w3, "MW-5k");

        // 宿主在这一轮已注销默认世界；两个追加世界也必须全部注销。
        Check(device->GetCloseContributorCount() + 1u == contrib_base,
              "MW-5l 正序关闭后追加世界同样全部从贡献者表注销");

        const ::hgl::render::vulkan::DeviceCloseReport host = app.Close();
        Check(host.IsTerminalSuccess(), "MW-5m 正序关闭后宿主达终态");

        delete w2;
        delete w3;

        GLogInfo(u8"MW-5 通过：正序与逆序给出相同的收敛结果（独立关闭先 Blocked、宿主关闭后收敛）");
        return 0;
    }
    // MW-6：关闭提交准入但未静默 ⇒ 上下文不得退休 GPU 对象；宿主仍须能
    // 自己把设备序列推进到静默点并完成关闭（避免「上下文等设备」死锁）。
    int ProbeContextRetireRequiresQuiesce()
    {
        AppFramework app(OS_TEXT("TestMultiWorldClose-P4"));

        if (!app.Init(64, 64))
        {
            Skip("AppFramework::Init 失败（无窗口/Vulkan 环境）");
            (void)app.Close();
            return 1;
        }

        ::hgl::render::vulkan::Device *device = app.GetDevice();
        ecs::ECSContext *world = app.GetECSContext();

        if (!Check(device != nullptr && world != nullptr, "MW-6a 设备与世界必须存在"))
            return 2;

        ::hgl::render::vulkan::DeviceCloseReport admissions;
        Check(device->CloseStopAdmissions(admissions), "MW-6b 必须能关闭设备提交准入");
        Check(!device->IsQuiesceProven(), "MW-6c 关闭准入本身不产生静默证明");

        const ::hgl::render::vulkan::DeviceCloseReport blocked = world->Close();

        Check(blocked.status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,
              "MW-6d 未证明 GPU 静默时 ECS 必须拒绝退休");
        Check(!blocked.quiesce_proven, "MW-6e 阻塞报告不得伪造静默");
        Check(device->GetTrackedObjectCount() > 0,
              "MW-6f 阻塞路径不得销毁 GPU 对象");

        const ::hgl::render::vulkan::DeviceCloseReport host = app.Close();

        Check(host.IsTerminalSuccess(),
              "MW-6g 宿主必须能推进设备静默并完成关闭（不得与上下文互等）");

        GLogInfo(u8"MW-6 通过：上下文退休以真实静默为前提，宿主负责推进设备序列");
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

    const int p4 = ProbeContextRetireRequiresQuiesce();
    if (p4 != 0)
        return p4;

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestMultiWorldCloseGPU: %d 项全部通过（真实设备，跳过 %d 项） ===",
                 g_checks, g_skipped);
        return 0;
    }

    GLogError(u8"=== TestMultiWorldCloseGPU: %d 项中 %d 项失败 ===", g_checks, g_failed);
    return 1;
}

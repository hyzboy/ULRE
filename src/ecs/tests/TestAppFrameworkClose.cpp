// TestAppFrameworkClose.cpp —— 方案 A / R2-E：`AppFramework::Close()` 宿主仲裁契约
//
// 覆盖 doc/meshlet-lod-device-lifecycle-refactor-plan.md §3.1（权威次序）与
// §3.3（硬约束）在**宿主层**的后果，以及 O1=`leak_and_report` 的可观测面：
//   P1 显式 `Close()`：终态 `Closed`、宿主先驱动 ECS→GraphicsContext 再交设备
//      （设备侧贡献者表届时只剩台架自己 ⇒ 次序可证）、唯一静默点先于退休（N5）、
//      关闭回调里重入返回 `Blocked` 且不污染外层（N2）、第二次 `Close()` 幂等重放。
//   P2 漏调 `Close()`：析构兜底仲裁，进程存活、无崩溃。
//   P3 兜底之后再 `Init()`+`Close()`：证明 P2 确实走完了进程级收尾
//      （着色器编译器/资产挂载可重建 ⇒ 全局态没被 Blocked 路径跳过而卡死）。
//   P4 从未 `Init()` 的框架：`Close()` 合成终态（半初始化/空框架不得报错）。
//
// 与无设备台架的分工：`TestEcsCloseStateMachine` 管 ECS 层、`TestSubmissionTracker`
// 管设备状态机与闸门纯函数；本台架**用真实窗口 + 真实 VkDevice**，因为 R2-E 改的
// 正是宿主如何驱动这条链。无 Vulkan/窗口环境时记日志跳过并返回 0
// （与 `TestBufferSnapshotGPU` 同口径）。
#include <hgl/app/AppFramework.h>
#include <hgl/app/WorkManager.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/world/assembly/OffscreenWorld.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKDeviceClose.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/platform/Window.h>
#include <hgl/type/String.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/log/LogMessage.h>
#include <hgl/sync/Atomic.h>
#include <cstring>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;

namespace
{
    bool IsDeadBufferViewDiagnostic(const char *file, const char *text, const int length)
    {
        if (!file || !text || length <= 0 || !strstr(file, "BufferView.cpp"))
            return false;

        static const char needle[] = "BufferOwner";
        constexpr int needle_len = static_cast<int>(sizeof(needle) - 1);

        for (int i = 0; i + needle_len <= length; ++i)
        {
            if (memcmp(text + i, needle, static_cast<size_t>(needle_len)) == 0)
                return true;
        }
        return false;
    }

    class DeadViewLogProbe final : public hgl::logger::Logger
    {
    public:
        DeadViewLogProbe()
            : Logger(hgl::LogLevel::Verbose)
        {
            SetOutputterName(OS_TEXT("DeadViewLogProbe"));
        }

        void Close() override {}

        void Write(const hgl::logger::LogMessage *msg) override
        {
            if (!msg || msg->meta.level != hgl::LogLevel::Error)
                return;

            const char *file = msg->meta.source_location.file_name();
            const char *text = reinterpret_cast<const char *>(msg->text.message_u8);
            if (IsDeadBufferViewDiagnostic(file, text, msg->text.message_u8_length))
                dead_count_.fetch_add(1u);
        }

        uint32_t GetDeadCount() const { return dead_count_.load(); }

    private:
        hgl::atom<uint32_t> dead_count_{0u};
    };

    DeadViewLogProbe g_dead_view_log_probe;

    /// 挂在真实设备上的观测贡献者：次序、静默点、重入保护三件事都只能在这里取样，
    /// 因为它们是「设备阶段进行中」的事实，事后无从还原。
    class WatchContributor final : public ::hgl::render::vulkan::IDeviceCloseContributor
    {
        AppFramework *app_;
        ::hgl::render::vulkan::Device *dev_;

    public:
        bool stop_called = false;
        bool retire_called = false;
        bool admissions_closed_at_stop = false;
        uint32_t contributor_count_at_stop = 0xFFFFFFFFu;
        uint32_t contributor_count_at_retire = 0xFFFFFFFFu;
        bool quiesce_proven_at_retire = false;
        bool reentry_seen = false;
        ::hgl::render::vulkan::DeviceCloseStatus reentry_status = ::hgl::render::vulkan::DeviceCloseStatus::Closed;
        ::hgl::render::vulkan::DeviceCloseStage reentry_stage = ::hgl::render::vulkan::DeviceCloseStage::None;
        AnsiString reentry_reason;

        bool hold_managed_access_on_retire = false;
        ::hgl::render::vulkan::ResourceUseIndexAccess held_managed_access;

        WatchContributor(AppFramework *app, ::hgl::render::vulkan::Device *dev)
            : app_(app), dev_(dev)
        {
        }

        const char *CloseContributorName() const override { return "BenchWatch"; }

        bool ContributorStopProducers(AnsiString &reason) override
        {
            stop_called = true;
            admissions_closed_at_stop = (dev_ && !dev_->AreAdmissionsOpen());

            // 宿主已驱动完 ECS/GC（两者都在自己 Close 的尾部注销）⇒ 表里只剩我。
            contributor_count_at_stop = dev_ ? dev_->GetCloseContributorCount() : 0u;

            // N2：在关闭回调里重入宿主。必须拿到 Blocked，且外层不受影响
            //（外层结束时仍是 Closed）。
            const ::hgl::render::vulkan::DeviceCloseReport inner = app_->Close();
            reentry_seen = true;
            reentry_status = inner.status;
            reentry_stage = inner.stage;
            reentry_reason = inner.reason;

            reason.Clear();
            return true;
        }

        bool ContributorRetireResources(AnsiString &reason) override
        {
            retire_called = true;
            contributor_count_at_retire = dev_ ? dev_->GetCloseContributorCount() : 0u;

            // §3.3-5：退休只能发生在唯一静默点之后。
            quiesce_proven_at_retire = (dev_ && dev_->IsQuiesceProven());

            if (hold_managed_access_on_retire && dev_ && dev_->GetDevAttr() &&
                !held_managed_access.IsValid())
            {
                held_managed_access = dev_->GetDevAttr()->AcquireUseIndexForRetirement();
            }

            reason.Clear();
            return true;
        }
    };

    bool Check(bool ok, const char *name)
    {
        if (!ok)
            GLogError(u8"FAIL: %s", name);
        return ok;
    }

    class ExitCodeProbe final : public WorkObject
    {
    public:
        bool Init() override { return true; }
    };

    int ProbeExitCodeLatch()
    {
        ExitCodeProbe success_then_failure;
        success_then_failure.RequestExit(0);
        if (!Check(success_then_failure.IsExitRequested()
                   && success_then_failure.GetExitCode() == 0,
                   "退出成功请求必须记录退出意图"))
            return 10;
        success_then_failure.RequestExit(7);
        if (!Check(success_then_failure.GetExitCode() == 7,
                   "失败请求必须提升此前的成功退出码"))
            return 10;
        success_then_failure.RequestExit(0);
        if (!Check(success_then_failure.GetExitCode() == 7,
                   "后续成功退出请求不得覆盖已锁存的失败码"))
            return 10;
        success_then_failure.RequestExit(-2);
        if (!Check(success_then_failure.GetExitCode() == 7,
                   "首个非零退出码必须在后续非零请求后保持不变"))
            return 10;

        ExitCodeProbe failure_then_success;
        failure_then_success.RequestExit(3);
        failure_then_success.RequestExit(0);
        if (!Check(failure_then_success.GetExitCode() == 3,
                   "失败后收到成功请求仍必须保留失败码"))
            return 10;

        GLogInfo(u8"退出码锁存通过：首个非零结果优先");
        return 0;
    }

    const char *StatusText(::hgl::render::vulkan::DeviceCloseStatus s)
    {
        return ::hgl::render::vulkan::DeviceCloseStatusName(s);
    }

    // P1：真实设备上的显式关闭 + 次序/静默/重入/幂等取证。
    // 返回 1 = 环境缺失（无窗口或无 Vulkan 设备）⇒ 整台架跳过。
    int ProbeExplicitClose()
    {
        AppFramework app(OS_TEXT("TestAppFrameworkClose-P1"));

        if (!app.Init(64, 64))
        {
            GLogWarning(u8"跳过 TestAppFrameworkClose：AppFramework::Init 失败（无窗口/Vulkan 环境）");
            (void)app.Close();
            return 1;
        }

        ::hgl::render::vulkan::Device *device = app.GetDevice();
        if (!Check(device != nullptr, "P1a Init 后设备存在"))
            return 2;
        if (!Check(app.GetECSContext() != nullptr, "P1b Init 后默认世界存在"))
            return 2;
        if (!Check(!device->IsDeviceClosed(), "P1c 关闭前设备未终态"))
            return 2;
        if (!Check(device->AreAdmissionsOpen(), "P1d 关闭前设备准入仍开"))
            return 2;

        auto *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
        if (!Check(graphics && graphics->Close().status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked
                   && !app.GetECSContext()->IsClosed(),
                   "P1d2 图形上下文必须等待活动世界关闭"))
            return 2;

        const uint64_t identity = device->GetDevAttr() ? device->GetDevAttr()->device_generation : 0ull;

        // 非拥有契约：贡献者表里存的是裸指针，设备不负责在对象析构时摘除。
        // watch 是栈对象，必须由它自己的作用域收尾（本用例靠宿主 Close 走终态 + 设备 LIFO 清表）；
        // 引擎内的 GraphicsContext / ECSContext 仅在成功关闭后注销；
        // Blocked 时拥有者须保留对象，强制析构会终止进程。
        WatchContributor watch(&app, device);
        device->RegisterCloseContributor(&watch);
        if (!Check(device->GetCloseContributorCount() >= 1u, "P1e 台架贡献者已入表"))
            return 2;

        auto *world = app.GetECSContext();
        const uint32 contributors = device->GetCloseContributorCount();
        auto access = device->GetDevAttr()->AcquireUseIndex();
        ::hgl::render::vulkan::DeviceClosePolicy prepare_policy;
        prepare_policy.use_index_timeout_ns = 1000000ull;
        const ::hgl::render::vulkan::DeviceCloseReport blocked = app.PrepareClose(prepare_policy);
        const bool preparation_blocked = Check(access.IsValid()
            && blocked.status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked && !blocked.reason.IsEmpty()
            && !app.IsClosed() && !world->IsClosed()
            && graphics->GetBufferManager() && !device->IsDeviceClosed(),
            "blocked preparation preserves host resources and reports failure");
        access.Reset();
        if (!preparation_blocked)
            return 2;

        const ::hgl::render::vulkan::DeviceCloseReport prepared = app.PrepareClose();
        if (!Check(prepared.status == ::hgl::render::vulkan::DeviceCloseStatus::GatePrepared
                   && prepared.use_index_gate_drained && prepared.quiesce_proven && !app.IsClosed(),
                   "prepare close proves quiescence without reporting terminal success")
            || !Check(!device->AreAdmissionsOpen() && device->IsQuiesceProven(),
                      "prepare close stops device submissions before work destruction")
            || !Check(app.GetECSContext() == world && !world->IsClosed()
                      && world->Environment().GetGraphicsContext() == graphics
                      && graphics->GetBufferManager() && !device->IsDeviceClosed(),
                      "prepare close preserves the world, managers and device")
            || !Check(device->GetCloseContributorCount() == contributors && !watch.retire_called,
                      "prepare close does not retire contributors")
            || !Check(app.PrepareClose().status == ::hgl::render::vulkan::DeviceCloseStatus::GatePrepared,
                      "prepare close is retryable before final close"))
            return 2;

        const ::hgl::render::vulkan::DeviceCloseReport report = app.Close();

        if (!Check(report.status == ::hgl::render::vulkan::DeviceCloseStatus::Closed, "P1f 显式关闭达 Closed"))
        {
            GLogError(u8"  实况：%s", report.ToString().c_str());
            return 2;
        }
        if (!Check(report.stage == ::hgl::render::vulkan::DeviceCloseStage::DestroyDevice, "P1g 终态落在 DestroyDevice"))
            return 2;
        if (!Check(report.IsTerminalSuccess(), "P1h IsTerminalSuccess 为真"))
            return 2;
        if (!Check(identity == 0ull || report.device_identity == identity, "P1i 报告携带设备代次"))
            return 2;

        // 次序与静默点取证（都在设备阶段进行中采样）
        if (!Check(watch.stop_called, "P1j 设备 StopProducers 驱动了贡献者"))
            return 2;
        if (!Check(watch.admissions_closed_at_stop, "P1k 贡献者被驱动时设备准入已关"))
            return 2;
        if (!Check(watch.contributor_count_at_stop == 1u, "P1l 宿主已先关掉 ECS/GC 两层（表内只剩台架）"))
            return 2;
        if (!Check(watch.retire_called, "P1m 设备 RetireResources 驱动了贡献者"))
            return 2;
        if (!Check(watch.contributor_count_at_retire == 1u, "P1n 退休时表内仍只剩台架（无遗留注册）"))
            return 2;
        if (!Check(watch.quiesce_proven_at_retire, "P1o 退休发生在唯一静默点之后（N5）"))
            return 2;

        // 重入保护（N2）
        if (!Check(watch.reentry_seen, "P1p 关闭回调内的重入已发生"))
            return 2;
        if (!Check(watch.reentry_status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked, "P1q 重入返回 Blocked"))
            return 2;
        if (!Check(watch.reentry_stage == ::hgl::render::vulkan::DeviceCloseStage::StopProducers, "P1r 重入停在 StopProducers"))
            return 2;
        if (!Check(!watch.reentry_reason.IsEmpty(), "P1s 重入报告带原因"))
            return 2;

        if (!Check(app.IsClosed(), "P1t 宿主状态位已置终态"))
            return 2;

        // 幂等重放：不得重复拆除，报告一致
        const ::hgl::render::vulkan::DeviceCloseReport replay = app.Close();
        if (!Check(replay.status == ::hgl::render::vulkan::DeviceCloseStatus::Closed, "P1u 二次 Close 重放终态"))
            return 2;
        if (!Check(replay.stage == report.stage && replay.device_identity == report.device_identity,
                   "P1v 二次 Close 与缓存报告一致"))
            return 2;

        GLogInfo(u8"P1 通过：%s", report.ToString().c_str());
        return 0;
    }

    int ProbeNormalCloseMultiContributorWithManagedAccess()
    {
        AppFramework app(OS_TEXT("TestAppFrameworkClose-NormalManagedAccess"));
        if (!app.Init(64, 64))
        {
            GLogWarning(u8"跳过正常关闭多贡献者管理访问子用例：AppFramework::Init 失败");
            (void)app.Close();
            return 1;
        }

        ::hgl::render::vulkan::Device *device = app.GetDevice();
        scene::GraphicsContext *graphics =
            app.GetECSContext() ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
        if (!Check(device && graphics && graphics->GetBufferManager(),
                   "正常关闭多贡献者用例必须有活动图形模块"))
            return 7;

        ::hgl::render::vulkan::DeviceClosePolicy policy;
        policy.use_index_timeout_ns = 10000000ull;

        const ::hgl::render::vulkan::DeviceCloseReport gate = device->PrepareCloseGate(policy);
        if (!Check(gate.status == ::hgl::render::vulkan::DeviceCloseStatus::GatePrepared,
                   "正常关闭多贡献者用例预检门必须准备完成"))
            return 7;

        auto managed_access = device->GetDevAttr()->AcquireUseIndexForRetirement();
        if (!Check(managed_access.IsValid(),
                   "预检门通过后、封门前必须能取得退休期管理访问"))
            return 7;

        const ::hgl::render::vulkan::DeviceCloseReport blocked = app.Close(policy);
        if (!Check(blocked.status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked &&
                   blocked.stage == ::hgl::render::vulkan::DeviceCloseStage::SealUseIndex,
                   "正常关闭持有管理访问时必须阻塞在 SealUseIndex"))
        {
            GLogError(u8"  实况：%s", blocked.ToString().c_str());
            managed_access.Reset();
            return 7;
        }
        if (!Check(!app.IsClosed() && !device->IsDeviceClosed() &&
                   graphics->GetBufferManager() != nullptr,
                   "SealUseIndex 阻塞时必须保留依赖模块与设备"))
        {
            managed_access.Reset();
            return 7;
        }

        managed_access.Reset();
        const ::hgl::render::vulkan::DeviceCloseReport retry = app.Close(policy);
        if (!Check(retry.status == ::hgl::render::vulkan::DeviceCloseStatus::Closed && app.IsClosed(),
                   "释放管理访问后多贡献者重试必须收敛到 Closed"))
        {
            GLogError(u8"  重试实况：%s", retry.ToString().c_str());
            return 7;
        }

        GLogInfo(u8"正常关闭多贡献者管理访问阻塞重试通过：%s", retry.ToString().c_str());
        return 0;
    }

    int ProbeDeviceLostDuringHostQuiesce()
    {
        AppFramework app(OS_TEXT("TestAppFrameworkClose-DeviceLost"));
        if (!app.Init(64, 64))
        {
            GLogWarning(u8"跳过设备丢失关闭子用例：AppFramework::Init 失败");
            (void)app.Close();
            return 1;
        }

        ::hgl::render::vulkan::Device *device = app.GetDevice();
        scene::GraphicsContext *graphics =
            app.GetECSContext()->Environment().GetGraphicsContext();
        if (!Check(device && graphics && graphics->GetBufferManager(),
                   "设备丢失用例必须有活动图形模块"))
            return 6;

        ::hgl::render::vulkan::DeviceClosePolicy policy;
        policy.use_index_timeout_ns = 10000000ull;
        ::hgl::render::vulkan::SubmissionFaults::Arm(::hgl::render::vulkan::kSubmissionFaultQuiesceDeviceLost, 1u);
        const ::hgl::render::vulkan::DeviceCloseReport prepared = app.PrepareClose(policy);
        ::hgl::render::vulkan::SubmissionFaults::Clear();
        if (!Check(prepared.status == ::hgl::render::vulkan::DeviceCloseStatus::DeviceLostLeaked
                   && prepared.device_lost && !prepared.IsTerminalSuccess()
                   && !prepared.quiesce_proven && !app.IsClosed()
                   && !app.GetECSContext()->IsClosed()
                   && graphics->GetBufferManager() && !device->IsDeviceClosed(),
                   "device loss during preparation reports failure without retiring host resources"))
            return 6;

        ::hgl::render::vulkan::SubmissionFaults::Arm(::hgl::render::vulkan::kSubmissionFaultQuiesceDeviceLost, 1u);
        const ::hgl::render::vulkan::DeviceCloseReport report = app.Close(policy);
        ::hgl::render::vulkan::SubmissionFaults::Clear();

        if (!Check(report.status == ::hgl::render::vulkan::DeviceCloseStatus::DeviceLostLeaked,
                   "宿主静默期间设备丢失必须转入设备终态仲裁并保留未收敛资源"))
        {
            GLogError(u8"  实况：%s", report.ToString().c_str());
            return 6;
        }
        if (!Check(report.device_lost && !report.dependents_destroyed &&
                   graphics->GetBufferManager() != nullptr && !device->IsDeviceClosed(),
                   "设备丢失且资源未收敛时必须保留贡献者模块与设备"))
            return 6;

        const ::hgl::render::vulkan::DeviceCloseReport retry = app.Close(policy);
        if (!Check(retry.status == ::hgl::render::vulkan::DeviceCloseStatus::DeviceLostFinalized,
                   "资源退休重试必须到达设备丢失终态"))
            return 6;
        if (!Check(app.IsClosed(), "设备丢失终态必须结束宿主关闭"))
            return 6;

        GLogInfo(u8"设备丢失宿主路径安全保留：%s", retry.ToString().c_str());
        return 0;
    }

    int ProbeDeviceLostWithManagedAccess()
    {
        AppFramework app(OS_TEXT("TestAppFrameworkClose-DeviceLostAccess"));
        if (!app.Init(64, 64))
        {
            GLogWarning(u8"跳过设备丢失管理访问子用例：AppFramework::Init 失败");
            (void)app.Close();
            return 1;
        }

        ::hgl::render::vulkan::Device *device = app.GetDevice();
        scene::GraphicsContext *graphics =
            app.GetECSContext()->Environment().GetGraphicsContext();
        if (!Check(device && graphics && graphics->GetBufferManager(),
                   "管理访问用例必须有活动图形模块"))
            return 6;

        auto managed_access = device->GetDevAttr()->AcquireUseIndexForRetirement();
        if (!Check(managed_access.IsValid(),
                   "设备丢失用例必须持有退休期管理访问"))
            return 6;

        ::hgl::render::vulkan::DeviceClosePolicy policy;
        policy.use_index_timeout_ns = 10000000ull;
        device->NotifyDeviceLost(VK_ERROR_DEVICE_LOST);
        const ::hgl::render::vulkan::DeviceCloseReport blocked = device->Close(policy);
        if (!Check(blocked.status == ::hgl::render::vulkan::DeviceCloseStatus::Blocked,
                   "设备丢失时退休管理访问仍在飞必须保留上下文"))
        {
            GLogError(u8"  实况：%s", blocked.ToString().c_str());
            return 6;
        }
        if (!Check(graphics->GetBufferManager() != nullptr && !device->IsDeviceClosed(),
                   "退休访问未封门前不得销毁 GraphicsContext 模块或设备"))
            return 6;

        managed_access.Reset();
        const ::hgl::render::vulkan::DeviceCloseReport report = device->Close(policy);
        if (!Check(report.status == ::hgl::render::vulkan::DeviceCloseStatus::DeviceLostLeaked,
                   "释放管理访问后仍未退休资源必须继续保留"))
        {
            GLogError(u8"  实况：%s", report.ToString().c_str());
            return 6;
        }
        if (!Check(!report.dependents_destroyed && !device->IsDeviceClosed() &&
                   graphics->GetBufferManager() != nullptr,
                   "资源未收敛时仍不得销毁依赖或设备"))
            return 6;

        const ::hgl::render::vulkan::DeviceCloseReport host_report = app.Close(policy);
        if (!Check(host_report.IsTerminalSuccess() && app.IsClosed(),
                   "设备终态完成后宿主关闭仍须收敛"))
        {
            GLogError(u8"  宿主实况：%s", host_report.ToString().c_str());
            return 6;
        }

        GLogInfo(u8"设备丢失管理访问路径通过：%s", report.ToString().c_str());
        return 0;
    }

    // P2：漏调 Close() —— 析构兜底。只能断言「活下来了」：对象随作用域消失。
    void ProbeDtorBottomLine()
    {
        AppFramework app(OS_TEXT("TestAppFrameworkClose-P2"));

        if (!app.Init(64, 64))
        {
            GLogWarning(u8"P2 跳过：AppFramework::Init 失败");
            (void)app.Close();
            return;
        }

        GLogInfo(u8"P2：故意不调用 Close()，由析构兜底仲裁");
    }

    // P3：兜底之后重新 Init/Close —— 证明进程级全局态可重建（P2 走完了收尾）。
    int ProbeReinitAfterBottomLine()
    {
        AppFramework app(OS_TEXT("TestAppFrameworkClose-P3"));

        if (!app.Init(64, 64))
        {
            GLogError(u8"P3 失败：P2 兜底收尾后无法再次 Init（全局态被卡死）");
            (void)app.Close();
            return 3;
        }

        const ::hgl::render::vulkan::DeviceCloseReport report = app.Close();
        if (!Check(report.status == ::hgl::render::vulkan::DeviceCloseStatus::Closed, "P3a 二次框架仍能 Closed"))
        {
            GLogError(u8"  实况：%s", report.ToString().c_str());
            return 3;
        }

        GLogInfo(u8"P3 通过：%s", report.ToString().c_str());
        return 0;
    }

    bool pool_work_destroyed=false;
    bool pool_alive_in_work_destructor=false;
    bool child_world_closed_in_work_destructor=false;
    bool fail_pool_work_init=false;

    class PoolWork final : public WorkObject
    {
        scene::GeometryBufferPool *pool=nullptr;
        AutoDelete<hgl::world::OffscreenWorld> child_world;

    public:
        bool Init() override
        {
            auto *manager=GetManager<scene::GeometryManager>();
            if(!manager)
                return false;

            const scene::GeometryVertexFormat format{
                {::hgl::render::VertexSemantic::Position,VF_V3F}};
            pool=manager->CreateGeometryBufferPool(format);
            if(!pool || !pool->Init(4096,4096,::hgl::render::vulkan::IndexType::U32))
                return false;

            scene::GeometryCreater creater(pool);
            scene::SharedCreaterScope scope(GetGeometryAssetRegistry(),&creater);
            if (!GetGeometry("geo:builtin:cube"))
                return false;

            hgl::world::OffscreenWorldDesc desc;
            desc.width = 64;
            desc.height = 64;
            desc.name = "PoolWorkChild";
            desc.resource_prefix = "PoolWorkChild:RT";
            child_world = hgl::world::OffscreenWorld::Create(GetGraphicsContext(), GetECSContext(), desc).release();
            if (!child_world)
                return false;
            return !fail_pool_work_init;
        }

        const bool IsDestroy() const override { return true; }

        ~PoolWork() override
        {
            pool_work_destroyed=true;
            pool_alive_in_work_destructor=pool && pool->GetIBO()
                && GetDevice() && !GetDevice()->IsDeviceClosed();
            AnsiString reason;
            child_world_closed_in_work_destructor = child_world
                && !GetDevice()->AreAdmissionsOpen() && GetDevice()->IsQuiesceProven()
                && child_world->DestroyDependents(reason);
            if (!child_world_closed_in_work_destructor)
                GLogError(u8"Offscreen work destruction failed: %s", reason.c_str());
        }
    };

    int ProbeRunFrameworkSharedPool()
    {
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            fail_pool_work_init = (attempt != 0);
            pool_work_destroyed = false;
            pool_alive_in_work_destructor = false;
            child_world_closed_in_work_destructor = false;
            const int result=RunFramework<PoolWork>(
                OS_TEXT("TestAppFrameworkClose-Pool"),0,nullptr,64,64);
            if(!Check(result == (fail_pool_work_init ? -2 : 0),
                      "framework preserves success and failed-init return codes")
               || !Check(pool_work_destroyed,"work object is destroyed before host shutdown")
               || !Check(pool_alive_in_work_destructor,"shared pool and device outlive work object")
               || !Check(child_world_closed_in_work_destructor,
                         "child world closes safely during work destruction, including failed Init"))
                return 5;
        }
        return 0;
    }

    // P4：从未 Init 的框架 —— 合成终态，不是错误。放在最后：它不进 APP_FRAMEWORK_COUNT
    // 的配对（Init 未执行），会把计数压成负数，因此不能污染前面各阶段。
    int ProbeEmptyFramework()
    {
        AppFramework app(OS_TEXT("TestAppFrameworkClose-P4"));

        const ::hgl::render::vulkan::DeviceCloseReport report = app.Close();
        if (!Check(report.IsTerminalSuccess(), "P4a 空框架 Close 达终态"))
            return 4;
        if (!Check(report.status == ::hgl::render::vulkan::DeviceCloseStatus::Closed, "P4b 空框架判为 Closed 而非 Error"))
            return 4;
        if (!Check(app.IsClosed(), "P4c 空框架状态位已置终态"))
            return 4;

        const ::hgl::render::vulkan::DeviceCloseReport replay = app.Close();
        if (!Check(replay.status == report.status, "P4d 空框架二次 Close 幂等"))
            return 4;

        GLogInfo(u8"P4 通过：%s", report.ToString().c_str());
        return 0;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestAppFrameworkClose"));

    const int exit_code_latch = ProbeExitCodeLatch();
    if (exit_code_latch != 0)
        return exit_code_latch;

    if (!Check(hgl::logger::AddLogger(&g_dead_view_log_probe),
               "注册宿主关闭日志探针"))
        return 9;

    const char old_dead_view[] = "BufferView accessor rejected dead BufferOwner";
    if (!Check(IsDeadBufferViewDiagnostic("BufferView.cpp", old_dead_view,
                                          static_cast<int>(strlen(old_dead_view))),
               "日志探针必须拒绝旧的失效 BufferView 诊断")
        || !Check(!IsDeadBufferViewDiagnostic("Other.cpp", old_dead_view,
                                              static_cast<int>(strlen(old_dead_view))),
                  "日志探针不得把其他来源诊断为失效 BufferView"))
        return 9;

    const int p1 = ProbeExplicitClose();
    if (p1 == 1)
    {
        GLogInfo(u8"TestAppFrameworkClose: 无可用窗口/Vulkan 环境，跳过");
        return 0;
    }
    if (p1 != 0)
        return p1;

    const int normal_access = ProbeNormalCloseMultiContributorWithManagedAccess();
    if (normal_access != 0 && normal_access != 1)
        return normal_access;

    const int lost = ProbeDeviceLostDuringHostQuiesce();
    if (lost != 0 && lost != 1)
        return lost;

    const int lost_access = ProbeDeviceLostWithManagedAccess();
    if (lost_access != 0 && lost_access != 1)
        return lost_access;

    ProbeDtorBottomLine();

    const int p3 = ProbeReinitAfterBottomLine();
    if (p3 != 0)
        return p3;

    const int pool=ProbeRunFrameworkSharedPool();
    if(pool!=0)
        return pool;

    const int p4 = ProbeEmptyFramework();
    if (p4 != 0)
        return p4;

    if (!Check(g_dead_view_log_probe.GetDeadCount() == 0u,
               "正常宿主关闭不得产生失效 BufferOwner / BufferView 诊断"))
        return 9;

    GLogInfo(u8"TestAppFrameworkClose: 全部宿主关闭验收通过");
    return 0;
}

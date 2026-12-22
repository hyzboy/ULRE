#include<hgl/log/LogModules.h>
#include <hgl/app/AppFramework.h>
#include <hgl/platform/Window.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GraphModuleManager.h>
#include <hgl/scene/module/SwapchainModule.h>
#include <hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include <hgl/scene/module/RenderTargetManager.h>
#include <hgl/scene/render/RenderContext.h>
#include <hgl/core/ResourceOrphanLedger.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/log/Logger.h>
#include <hgl/debug/DebugChannel.h>
#include <stdlib.h>
#include <hgl/io/event/MouseEvent.h>
#include <hgl/ecs/systems/render/collect/RenderCollectSystem.h>
#include <hgl/ecs/systems/render/frame/RenderTargetSystem.h>
#include <hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include <hgl/ecs/systems/render/frame/SwapchainNextImageSystem.h>
#include <hgl/ecs/systems/render/frame/SwapchainSubmitSystem.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/systems/tick/InputSystem.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/asset/AssetSourceAndroid.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include <hgl/render/diagnostics/DebugBridgeServer.h>
#include <hgl/render/vulkan/DebugCaptureQueue.h>

#include<hgl/mtl/MtlIncludes.h>


#endif

#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
namespace hgl::render
{
    bool InitShaderCompiler();
    void CloseShaderCompiler();
}//namespace hgl::render

// 领域构建后端的显式接线（定义在 ULRE.ShaderProgramBuild，随本文件的
// 引用被常规静态链接拉入 —— 不再有静态注册对象，也就没有整库链接）。
// 只在 AppFramework 被链接进最终可执行文件时才生效：
// 发行形态走 EnsureShaderProgramManifestBackend()，与此无关。
namespace hgl::mtl
{
    void InstallDomainShaderBuildBackend();
    void UninstallDomainShaderBuildBackend();
}//namespace hgl::mtl
#endif

namespace hgl::app
{
    namespace
    {
        static int APP_FRAMEWORK_COUNT = 0;

        ::hgl::render::vulkan::Instance *CreateVulkanInstance(const U8String &app_name, ::hgl::render::vulkan::VKDebugOut *debug_out)
        {
            ::hgl::render::vulkan::CreateInstanceLayerInfo cili;

            mem_zero(cili);

            cili.lunarg.standard_validation = true;
            cili.khronos.validation = true;
            if(debug_out)
                cili.khronos.debug_callbacks = true;

            ::hgl::render::vulkan::InitVulkanInstanceProperties();

            return ::hgl::render::vulkan::CreateInstance(app_name, debug_out, &cili);
        }
    } // namespace

    AppFramework::AppFramework(const OSString &name)
        : app_name(name)
    {
    }

    AppFramework::~AppFramework()
    {
        MLogDebug(App, "================ AppFramework Destructor Start ================");

        // 析构兜底走同一仲裁；未达终态时不能继续执行成员析构。
        if (!close_attempted_)
        {
            MLogErrorF(App, "[AppFramework] 宿主未显式 Close()，析构兜底仲裁");
        }

        const ::hgl::render::vulkan::DeviceCloseReport report = Close();
        if (!report.IsTerminalSuccess())
        {
            MLogFatalF(App, "[AppFramework] 析构期关闭未达终态，不能销毁依赖树：{}",
                       report.ToString().c_str());
            ::abort();
        }

        // 窗口不在设备仲裁的管辖内：外部注入的窗口由其创建方管理，
        // 自有的窗口在设备与实例之后销毁（与历史次序一致）。
        if (owns_window)
        {
            SAFE_CLEAR(win);
        }
        else
        {
            win = nullptr;   // 外部窗口由创建方管理
        }
        MLogDebug(App, "================ AppFramework Destructor End ================");

        --APP_FRAMEWORK_COUNT;

        if (APP_FRAMEWORK_COUNT == 0)
        {
            // B-2（R2-F）：最后一个宿主收尾时全量扫描活动设备。本宿主的设备若未达终态，
            // 上面已按自己的报告记过一次；这里补的是「别的宿主建的、没人仲裁的」设备。
            ::hgl::render::vulkan::Device::ReportUnclosedLiveDevices("AppFramework last host");

#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
            // 先摘后端再关插件（原 on_close 钩子的时序等价）：
            // 避免关闭窗口期还有 TU 拿旧后端指针乱转
            ::hgl::mtl::UninstallDomainShaderBuildBackend();
            ::hgl::render::CloseShaderCompiler();
#endif
            // 与 Init 的挂载成对：此时图形上下文与各装载器均已销毁，
            // 注销全部包裹不会让任何在途读盘踩空。
            scene::UnmountAllAssetSources();
        }
    }

    ::hgl::render::vulkan::DeviceCloseReport AppFramework::Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy)
    {
        return CloseImpl(policy, false);
    }

    ::hgl::render::vulkan::DeviceCloseReport AppFramework::PrepareClose(const ::hgl::render::vulkan::DeviceClosePolicy &policy)
    {
        return CloseImpl(policy, true);
    }

    ::hgl::render::vulkan::DeviceCloseReport AppFramework::CloseImpl(const ::hgl::render::vulkan::DeviceClosePolicy &policy, bool prepare_only)
    {
        using ::hgl::render::vulkan::DeviceCloseReport;
        using ::hgl::render::vulkan::DeviceCloseStage;
        using ::hgl::render::vulkan::DeviceCloseStatus;

        // ── 幂等：整棵树拆完才算终态；只重放到设备终态时仍要继续拆宿主对象 ──
        if (close_attempted_ && host_trees_destroyed_ && close_report_.IsTerminalSuccess())
        {
            // 关闭之后才析构的份额仍会写进长寿命台账。缓存报告不能因此永久
            // 声称干净：重放时再对账一次，发现残留或无法判定就降级为非成功。
            uint32 late_residue = 0;
            const bool late_ok = DrainAllRegisteredOrphanLedgers(late_residue);

            if (!late_ok || late_residue != 0)
            {
                close_report_.status = ::hgl::render::vulkan::DeviceCloseStatus::Error;
                close_report_.reason = late_ok
                    ? (AnsiString("late unfulfilled share responsibility: ") +
                       AnsiString::numberOf(late_residue))
                    : AnsiString("late orphan ledger query unavailable; responsibility not decidable");
            }

            MLogVerboseF(App, "[AppFramework] 已关闭，重放缓存报告：{}",
                         close_report_.ToString().c_str());
            return close_report_;
        }

        // ── 重入保护：ECS/GC 的关闭回调里再调宿主时不得递归拆树 ──
        if (in_close_)
        {
            ::hgl::render::vulkan::DeviceCloseReport reentrant;
            reentrant.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
            reentrant.stage = ::hgl::render::vulkan::DeviceCloseStage::StopProducers;
            reentrant.reason = AnsiString("AppFramework::Close() re-entered before the outer call finished");
            MLogErrorF(App, "[AppFramework] 关闭重入，按 Blocked 返回（本次未拆除任何对象）：{}",
                       reentrant.reason.c_str());
            return reentrant;
        }

        // ── 从未创建过任何资源（未 Init 或 Init 首步即失败）：合成终态，不算失败 ──
        if (!inst && !device && !graphics_context && !default_ecs_context && !render_context)
        {
            close_attempted_ = true;
            host_trees_destroyed_ = true;
            close_report_ = ::hgl::render::vulkan::DeviceCloseReport();
            close_report_.status = ::hgl::render::vulkan::DeviceCloseStatus::Closed;
            close_report_.stage = ::hgl::render::vulkan::DeviceCloseStage::DestroyDevice;
            close_report_.reason = AnsiString("no framework resources to close");
            return close_report_;
        }

        in_close_ = true;
        close_attempted_ = true;

        ::hgl::render::vulkan::DeviceCloseReport report;
        report.status = ::hgl::render::vulkan::DeviceCloseStatus::Closed;
        if (device && device->GetDevAttr())
            report.device_identity = device->GetDevAttr()->device_generation;

        // 非终态出口：缓存报告 + 审计日志 + 保留全部对象后返回（O1=leak_and_report）。
        auto retain_and_report = [&](const ::hgl::render::vulkan::DeviceCloseReport &inner, const char *layer) -> ::hgl::render::vulkan::DeviceCloseReport
        {
            close_report_ = inner;
            if (prepare_only && close_report_.IsTerminalSuccess())
                close_report_.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
            close_report_.reason = AnsiString("host retained at ") +
                                   AnsiString(::hgl::render::vulkan::DeviceCloseStageName(inner.stage)) +
                                   AnsiString(" [") + AnsiString(layer) +
                                   AnsiString("] ") + inner.reason;
            MLogErrorF(App, "[AppFramework] 关闭未达终态，保留依赖树与设备（leak_and_report，可重试）：{}",
                       close_report_.ToString().c_str());
            in_close_ = false;
            return close_report_;
        };

        // ── 阶段 StopProducers（宿主级生产者）：调试桥 + 异步资产读盘。
        // 准入闸门由各层 Close() 自己推入，宿主不重复驱动（避免第二个仲裁点）。
        report.stage = ::hgl::render::vulkan::DeviceCloseStage::StopProducers;

#if ULRE_ENABLE_DEBUG_BRIDGE
        ::hgl::render::diagnostics::DebugBridgeServer::StopActive();
        ::hgl::render::vulkan::DebugCaptureQueue::ResetAllTargets();
#endif

        if (graphics_context)
            graphics_context->StopAsyncProducers();

        // ── 预检门：在任何资源退休 / 清域 / 拆依赖发生之前排空 CPU 访问者。
        // 失败 ⇒ 本方法立即返回，资源、域与依赖树一个都没动（真正可重试的
        // Blocked）。成功后完整设备关闭会跳过重复静默。
        if (device)
        {
            report.stage = ::hgl::render::vulkan::DeviceCloseStage::DrainUseIndex;
            const ::hgl::render::vulkan::DeviceCloseReport gate_report = device->PrepareCloseGate(policy);

            // 预检门只证明 CPU 访问者已排空：它不是终态，也不代表设备已静默。
            if (gate_report.status != ::hgl::render::vulkan::DeviceCloseStatus::GatePrepared)
                return retain_and_report(gate_report, "Device.PrepareCloseGate");
            report.use_index_gate_drained = gate_report.use_index_gate_drained;
        }

        // ── 设备级预静默：在退休任何 GPU 资源之前取得真实完成证明 ──────────
        // 上下文自己的 Close 只能在设备仍开放准入时借用这些阶段；一旦设备
        // 准入已关闭（例如前一次关闭推进到中途），上下文就不能自行静默，
        // 必须由宿主先把设备序列推进到静默点，否则会出现「上下文等设备、
        // 宿主等上下文」的互等。失败时尚未退休/销毁任何东西，可重试。
        if (device)
        {
            report.stage = ::hgl::render::vulkan::DeviceCloseStage::StopAdmissions;
            if (!device->CloseStopAdmissions(report))
                return retain_and_report(report, "Device.StopAdmissions");

            report.stage = ::hgl::render::vulkan::DeviceCloseStage::ResolveRecorded;
            if (!device->CloseResolveRecorded(report))
                return retain_and_report(report, "Device.ResolveRecorded");

            report.stage = ::hgl::render::vulkan::DeviceCloseStage::DrainSubmitted;
            if (!device->CloseDrainSubmitted(policy, report))
                return retain_and_report(report, "Device.DrainSubmitted");

            report.stage = ::hgl::render::vulkan::DeviceCloseStage::Quiesce;
            if (!device->CloseQuiesce(report))
            {
                if (prepare_only)
                {
                    report.device_lost = device->IsDeviceLost();
                    report.status = report.device_lost ? ::hgl::render::vulkan::DeviceCloseStatus::DeviceLostLeaked
                                                      : ::hgl::render::vulkan::DeviceCloseStatus::Error;
                    return retain_and_report(report, "Device.Quiesce");
                }
                if (!device->IsDeviceLost())
                    return retain_and_report(report, "Device.Quiesce");

                // DEVICE_LOST is owned by the device state machine. It must
                // still drain CPU submitters, retire contributor resources,
                // seal management access, and only then destroy dependencies.
                const ::hgl::render::vulkan::DeviceCloseReport lost_report = device->Close(policy);
                if (!lost_report.IsTerminalSuccess())
                    return retain_and_report(lost_report, "Device.DeviceLostFinalize");

                report = lost_report;
            }

            report.quiesce_proven = device->IsQuiesceProven();
        }

        if (prepare_only)
        {
            report.status = ::hgl::render::vulkan::DeviceCloseStatus::GatePrepared;
            close_report_ = report;
            in_close_ = false;
            return close_report_;
        }

        // ── 阶段 RetireResources（宿主驱动次序）：先 ECS，后 GraphicsContext。
        // ECSContext 借 GraphicsContext 的 BufferManager 与资产树，必须先于它退休。
        // 设备侧的兜底遍历已是逆注册序（N6/LIFO），但注册序只表达「谁后建」，
        // 未必等于依赖序，因此仍由宿主显式驱动；走完时设备侧贡献者表已空。
        if (default_ecs_context)
        {
            report.stage = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
            const ::hgl::render::vulkan::DeviceCloseReport ecs_report = default_ecs_context->Close(policy);
            if (!ecs_report.IsTerminalSuccess())
                return retain_and_report(ecs_report, "ECSContext");
        }

        if (graphics_context)
        {
            report.stage = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
            const ::hgl::render::vulkan::DeviceCloseReport gc_report = graphics_context->Close(policy);
            if (!gc_report.IsTerminalSuccess())
                return retain_and_report(gc_report, "GraphicsContext");
        }

        // ── 退休期结束：关闭管理侧证据访问并排空在飞访问。
        // 上下文自己的 Close 已经做过（幂等）；这里覆盖无 GraphicsContext 或
        // 只有 ECS 的宿主路径，保证销毁依赖树之前不可能再有管理访问进场。
        if (device)
        {
            report.stage = ::hgl::render::vulkan::DeviceCloseStage::SealUseIndex;
            const ::hgl::render::vulkan::DeviceCloseReport sealed = device->SealRetirementAccess(policy);

            if (!sealed.use_index_retirement_closed)
                return retain_and_report(sealed, "Device.SealRetirementAccess");
        }

        // ── 阶段 DestroyDependents：拆除宿主拥有的对象，不再依赖成员析构顺序。
        report.stage = ::hgl::render::vulkan::DeviceCloseStage::DestroyDependents;

        // rh11-multiworld-close：销毁次序必须与依赖方向一致——ECSContext 借宿主
        // 的 RenderContext 与 GraphicsContext（以及交换链 RenderTarget），所以先拆世界，
        // 再放 RenderContext，最后删 GraphicsContext。旧次序（GC → ECS）会让世界析构
        // 路径踩悬垂宿主指针：实测 AV @ 0xFEEEFEEE（ECSContext::~ECSContext →
        // WorldRenderData::~WorldRenderData → WorldRenderData::Clear →
        // WorldRenderEnvironment::GetGraphicsSubmitSerial）。
        MLogDebug(App, "Step 3: Deleting ECSContext (dependents first)");
        if (default_ecs_context)
        {
            delete default_ecs_context;
            default_ecs_context = nullptr;
        }

        MLogDebug(App, "Step 4: Resetting RenderContext");
        render_context.reset();

        MLogDebug(App, "Step 5: Deleting GraphicsContext");
        sc_module = nullptr;   // 观测指针：所有权在 module_manager（随下一步销毁）
        SAFE_CLEAR(graphics_context);

        host_trees_destroyed_ = true;

        // ── 阶段 DestroyDevice：唯一静默点在设备状态机内（§3.1）。
        // 这里不再做宿主级 vkDeviceWaitIdle —— 历史上那句裸等待（缺陷 N1）已删除。
        report.stage = ::hgl::render::vulkan::DeviceCloseStage::DestroyDevice;
        bool device_arbitrated = false;
        uint32_t refused_admissions = 0;
        ::hgl::render::vulkan::DeviceCloseReport device_report_holder;

        if (device)
        {
            const ::hgl::render::vulkan::DeviceCloseReport device_report = device->Close(policy);
            if (!device_report.IsTerminalSuccess())
                return retain_and_report(device_report, "Device");

            refused_admissions = device->GetRefusedAdmissionCount();
            device_report_holder = device_report;
            device_arbitrated = true;

            MLogDebug(App, "Step 7: Deleting Device (will check for leaks)");
            SAFE_CLEAR(device);
            MLogDebug(App, "Step 7 complete");
        }

        SAFE_CLEAR(inst);

        // 宿主收尾：遍历所有 Tag 的份额责任台账，**只报告**仍然未履行的责任。
        // 台账记录不在这里清空：清空会把「没人履行」变成「看起来干净」，也会让
        // 之后晚到的责任重新变成只进不出。台账是长寿命承接者，不是日志缓冲。
        uint32 orphan_residue = 0;
        const bool orphan_query_ok = DrainAllRegisteredOrphanLedgers(orphan_residue);

        if (!orphan_query_ok)
        {
            MLogErrorF(App, "[AppFramework] 收尾时孤儿台账无法完整查询：责任状态不可判定，不得据此宣称干净");
        }
        else if (orphan_residue != 0)
        {
            MLogErrorF(App, "[AppFramework] 收尾发现 {} 条未履行的份额责任（资源未退休，仅已逐条上报；不得据此宣称干净）",
                       orphan_residue);
        }

        // 终态报告以设备仲裁结果为准（携带 status/device_lost/各类残留计数）；
        // 本就没有设备时沿用宿主报告（ECS/GC 空树路径给出的终态）。
        if (device_arbitrated)
        {
            close_report_ = device_report_holder;
        }
        else
        {
            if (report.reason.IsEmpty())
                report.reason = AnsiString("no vulkan device to arbitrate");
            close_report_ = report;
        }

        // 未履行的责任优先于设备仲裁结果：关闭不得报告终态成功，即使设备侧
        // 各阶段都已推进完成。查询不可判定同样不得报告干净。
        if (!orphan_query_ok || orphan_residue != 0)
        {
            close_report_.status = ::hgl::render::vulkan::DeviceCloseStatus::Error;
            close_report_.reason = orphan_query_ok
                ? (AnsiString("unfulfilled share responsibility: ") +
                   AnsiString::numberOf(orphan_residue))
                : AnsiString("orphan ledger query unavailable; responsibility not decidable");
        }

        close_report_.stage = ::hgl::render::vulkan::DeviceCloseStage::DestroyDevice;
        in_close_ = false;

        MLogInfoF(App, "[AppFramework] 关闭完成 status={} stage={} 设备已仲裁={} "
                  "拒绝新建={} 残留(环={} 域={} 记录={} 租约={})：{}",
                  static_cast<int>(close_report_.status), ::hgl::render::vulkan::DeviceCloseStageName(close_report_.stage),
                  device_arbitrated ? 1 : 0, refused_admissions,
                  close_report_.rings_left, close_report_.domains_left,
                  close_report_.records_left, close_report_.leases_left,
                  close_report_.ToString().c_str());

        return close_report_;
    }

    io::EventProcResult AppFramework::OnEvent(const io::EventHeader &header, const uint64 data)
    {
        // InputSystem 的事件分发只走一条路径：RegisterDefaultEcsSystems 时已把
        // InputSystem（自身即 dispatcher）AddChildDispatcher 挂到本对象
        //（下方 WindowEvent::OnEvent → EventDispatcher::OnEvent 会遍历 children）。
        // 此处不再手工转发——双路径会让每个输入事件投递两次，实测滚轮
        // 等累加量（wheel_delta += ...）翻倍（注入 10 条滚轮 → InputSystem 收 20 次）。
        return io::WindowEvent::OnEvent(header, data);
    }

    ::hgl::render::vulkan::SwapchainRenderTarget *AppFramework::GetSwapchainRenderTarget()
    {
        return sc_module ? sc_module->GetRenderTarget() : nullptr;
    }

    const ::hgl::render::vulkan::SwapchainRenderTarget *AppFramework::GetSwapchainRenderTarget() const
    {
        return sc_module ? sc_module->GetRenderTarget() : nullptr;
    }

    bool AppFramework::SetExternalWindow(Window *external_win)
    {
        if (win || !external_win)
            return false;

        win          = external_win;
        owns_window  = false;
        return true;
    }

    bool AppFramework::Init(uint w, uint h)
    {
        return Init(w, h, 0, nullptr);
    }

    bool AppFramework::Init(uint w, uint h, int argc, os_char **argv)
    {
        (void)argc;
        (void)argv;
        init_failure_ = AppInitFailure::None;

        if (APP_FRAMEWORK_COUNT == 0)
        {
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::diagnostics::InstallVulkanDebugBridgeHooks();
#endif
            // 发行形态（ULRE_ENABLE_SHADER_PROGRAM_BUILD=0）不带 GLSL→SPIR-V 编译器：
            // 此时 SPV 全部来自预烘焙资产，生成器初始化必须整段消失，否则会拉入 glslang。
#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
            if (!::hgl::render::InitShaderCompiler())
            {
                init_failure_ = AppInitFailure::InitializationFailed;
                return false;
            }
            // 插件就绪后立刻装领域构建后端（原先由生命周期钩子在 InitShaderCompiler
            // 内部触发；改为显式调用，链接器凭引用自然拉入后端 TU）。
            ::hgl::mtl::InstallDomainShaderBuildBackend();
#endif

            logger::InitLogger(app_name);
            ::hgl::debug::ApplyLogFilterConfig();

            // 资产包裹统一挂载（进程级能力，职责在框架而非图形层）：
            // 读当前工作目录下的 asset_mount.toml，逐条登记 pack(<name>)；
            // 找不到配置文件才退回内置默认（仅 res）。失败不阻断启动 ——
            // 缺包裹只是让 pack 寻址不可用，历史裸路径引用仍按物理路径解析。
            {
                AnsiString mount_error;
                const OSString mount_config = OS_TEXT("asset_mount.toml");

                if (!scene::MountAssetSourcesFromToml(mount_config, &mount_error))
                {
                    if (!mount_error.IsEmpty() &&
                        mount_error != AnsiString("mount toml: cannot open file"))
                        MLogWarningF(App, "资产挂载配置未生效（{}），退回默认包裹",
                                     mount_error.c_str());

                    if (!scene::MountDefaultAssetSources(&mount_error) &&
                        !mount_error.IsEmpty())
                        MLogWarningF(App, "默认资产包裹挂载失败：{}", mount_error.c_str());
                }
            }

#if defined(__ANDROID__)
            // Android 的三个平台保留段（apk / ext / data）在这里挂上：它们不需要
            // asset_mount.toml，根路径由平台决定，URI 拼写与桌面 pack 完全同构，
            // 因此上层读资源的代码不必分平台。已在位的同名挂载不会被覆盖。
            // 失败不阻断启动（缺哪个段就只有哪个段寻址不到），但要留下完整原因。
            {
                AnsiString android_error;

                if (!hgl::asset::AutoMountAndroidSources(&android_error))
                {
                    MLogWarningF(App, "Android 资源段挂载不完整：{}",
                                 android_error.IsEmpty() ? "unknown" : android_error.c_str());
                }
            }
#endif

            InitNativeWindowSystem();
        }

        ++APP_FRAMEWORK_COUNT;

        // Create window（已注入外部窗口则跳过创建）
        if (!win)
        {
            win = CreateRenderWindow(app_name);
            if (!win)
            {
                init_failure_ = AppInitFailure::EnvironmentUnavailable;
                return false;
            }

            if (!win->Create(w, h))
            {
                delete win;
                win = nullptr;
                init_failure_ = AppInitFailure::EnvironmentUnavailable;
                return false;
            }

            owns_window = true;
        }
        else
        {
            // 外部注入的窗口：仅同步初始尺寸（不创建 OS 窗口）
            if (!win->Create(w, h))
            {
                init_failure_ = AppInitFailure::EnvironmentUnavailable;
                return false;
            }
        }

        // Create Vulkan instance
        const U8String u8_app_name = to_u8(app_name.c_str(), app_name.Length());

        inst = CreateVulkanInstance(u8_app_name, external_vulkan_debug_out);
        if (!inst)
        {
            init_failure_ = AppInitFailure::EnvironmentUnavailable;
            return false;
        }
        external_vulkan_debug_out = nullptr;

        // Create Vulkan device
        ::hgl::render::vulkan::HardwareRequirement vh_req;

        device = ::hgl::render::vulkan::CreateRenderDevice(inst, win, &vh_req);
        if (!device)
        {
            init_failure_ = AppInitFailure::EnvironmentUnavailable;
            return false;
        }

        win->AddChildDispatcher(this);

        // Create graphics context
        graphics_context = new scene::GraphicsContext(device);
        if (!graphics_context)
        {
            init_failure_ = AppInitFailure::InitializationFailed;
            return false;
        }

        if (!graphics_context->Initialize())
        {
            init_failure_ = AppInitFailure::InitializationFailed;
            return false;
        }

        // Create render context
        render_context = std::make_unique<scene::RenderContext>();

        // Create default ECS context early so modules can access it
        default_ecs_context = new ecs::ECSContext("DefaultECSWorld");

        if (default_ecs_context)
        {
            default_ecs_context->Environment().SetGraphicsContext(graphics_context);
        }

        // Create render target manager (needs ECS context)
        auto *rt_manager = new scene::RenderTargetManager(
            graphics_context,
            default_ecs_context,
            graphics_context->GetTextureManager(),
            graphics_context->GetRenderPassManager());

        graphics_context->GetModuleManager()->Register(rt_manager);

        // Create swapchain module
        sc_module = new scene::SwapchainModule(
            graphics_context,
            default_ecs_context,
            graphics_context->GetTextureManager(),
            rt_manager,
            graphics_context->GetRenderPassManager());

        graphics_context->GetModuleManager()->Register(sc_module);

        // Setup render context
        if (render_context)
        {
            render_context->SetGraphicsContext(graphics_context);
        }

        // W3 合并：注册默认系统后一次性 Initialize（GPU 绑定 + 系统初始化）
        if (default_ecs_context)
        {
            auto systems = ecs::RegisterDefaultEcsSystems(default_ecs_context, GetSwapchainRenderTarget());
            if (systems.input_system)
                AddChildDispatcher(systems.input_system->GetEventDispatcher());

            default_ecs_context->Environment().SetRenderContext(render_context.get());

            // 初始化失败（世界相机行存储 / WorldAddresses 创建失败）会让世界处于
            // 半初始化状态：地址表与相机槽是空的，继续跑每帧必踩空指针。
            // 必须把失败上抛，不能像过去那样忽略返回值后当作正常启动。
            if (!default_ecs_context->Initialize(device, GetSwapchainRenderTarget()))
            {
                MLogErrorF(App, "[AppFramework] ECSContext::Initialize failed; aborting startup");
                init_failure_ = AppInitFailure::InitializationFailed;
                return false;
            }
        }

        return true;
    }

    void AppFramework::OnResize(uint w, uint h)
    {
        MLogInfoF(App, "AppFramework::OnResize: window size {}x{}", w, h);

        // WM_SIZE reports a zero extent while the window is minimized. Keep the
        // current swapchain alive and rebuild it on the next non-zero resize.
        if (w == 0 || h == 0)
            return;

        VkExtent2D ext(w, h);

        if (sc_module)
            sc_module->OnResize(ext);

        // Vulkan may clamp the surface extent. Propagate the actual swapchain
        // extent to dependent managers instead of the raw WM_SIZE value.
        if (sc_module)
        {
            VkExtent2D swapchain_ext;
            if (sc_module->GetSwapchainSize(&swapchain_ext))
                ext = swapchain_ext;
        }

        if (graphics_context)
            graphics_context->OnResize(ext);

        if (default_ecs_context)
        {
            // Update render target first
            default_ecs_context->Environment().SetRenderTarget(GetSwapchainRenderTarget());
            // Then notify all dependent systems via OnResize
            default_ecs_context->OnResize(ext);
        }
    }

    } // namespace hgl::app

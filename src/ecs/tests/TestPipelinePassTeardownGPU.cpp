// TestPipelinePassTeardownGPU.cpp —— 通道析构与管线移交路线（真机门禁）
//
// 为什么单独成测：
//   `MaterialErrorFallback` 在统一关闭时崩于 `RenderPass::~RenderPass+0x334`：
//   反汇编显示是一次「虚删除已释放对象」（edx=1 的 scalar deleting destructor），
//   发生在三条管线载荷全部移交并销毁成功**之后**。该段只剩
//   `Publish → PruneSafetySources → ManagedArray<SafetySource>::DeleteAt` 会删多态对象。
//   本门禁不复现材质错误回退场景，只搭「创建通道 → 关闭上下文」的最小生产接线，
//   让这类二次删除在秒级暴露，而不是靠跑材质示例。
//
// 诚实边界：
//   · 无可用 Vulkan 设备/窗口时按既有 GPU 用例约定跳过（退出码 0 + 明确日志）；
//   · 真实窗口仅 64×64，用于创建设备与交换链，不进入帧循环。

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKRenderPass.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/RenderPassManager.h>
#include <hgl/platform/Window.h>
#include <hgl/type/Smart.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestVKValidationCount.h"
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_failed = 0;
    int g_checks = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;

        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestPipelinePassTeardownGPU 失败: %s", what);
        }

        return ok;
    }

    struct Probe
    {
        Window                                 *win        = nullptr;
        Instance                         *inst       = nullptr;
        Device                           *device     = nullptr;
        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t                                validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();
            win = CreateRenderWindow(OS_TEXT("TestPipelinePassTeardownGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();
            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestPipelinePassTeardownGPU"), validation, &cili);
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
                device->WaitIdle();

            if (device)
            {
                const ::hgl::render::vulkan::DeviceCloseReport report = device->Close(::hgl::render::vulkan::DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功");
                Check(device->GetTrackedObjectCount() == 0, "设备关闭后不得残留被跟踪对象");

                delete device;
                device = nullptr;
            }

            if (validation)
                validation_errors = validation->TotalErrors();

            if (inst)
            {
                delete inst;
                inst = nullptr;
            }

            if (win)
            {
                delete win;
                win = nullptr;
            }
        }
    };

    void RunPassTeardown(Probe &p)
    {
        hgl::AutoDelete<scene::GraphicsContext> graphics{ new scene::GraphicsContext(p.device) };

        auto close_terminal = [&p, &graphics]() -> bool {
            if (p.device)
            {
                ::hgl::render::vulkan::DeviceCloseReport step;
                Check(p.device->PrepareCloseGate(::hgl::render::vulkan::DeviceClosePolicy::Default()).status != ::hgl::render::vulkan::DeviceCloseStatus::Error, "设备预检门不得以 Error 结束");
                Check(p.device->CloseStopAdmissions(step), "关闭必须关闭提交准入");
                Check(p.device->CloseResolveRecorded(step), "关闭必须解析已录制命令单元");
                Check(p.device->CloseDrainSubmitted(::hgl::render::vulkan::DeviceClosePolicy::Default(), step), "关闭必须排空已提交工作");
                Check(p.device->CloseQuiesce(step), "关闭必须证明静默");
            }

            for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
                graphics->Close();

            if (graphics->IsClosed())
                return true;

            const ::hgl::render::vulkan::DeviceCloseReport &report = graphics->GetCloseReport();
            GLogError(u8"上下文关闭未到终态：status=%d stage=%d，丢弃所有权以免中止套件",
                      static_cast<int>(report.status), static_cast<int>(report.stage));
            graphics.Discard();
            return false;
        };

        if (!Check(graphics->Initialize(), "GraphicsContext 初始化必须完成"))
        {
            close_terminal();
            return;
        }

        auto *rpm = graphics->GetRenderPassManager();
        if (!Check(rpm != nullptr, "初始化后必须能取得 RenderPassManager"))
        {
            close_terminal();
            return;
        }

        // 两条 depth-only 通道：走真实的 CreateRenderPass / 槽表登记 / 遥测 Publish
        ::hgl::render::vulkan::RenderPass *pass_a = rpm->AcquireDepthOnlyRenderPass(VK_FORMAT_D32_SFLOAT);
        ::hgl::render::vulkan::RenderPass *pass_b = rpm->AcquireDepthOnlyRenderPass(VK_FORMAT_D32_SFLOAT);

        Check(pass_a != nullptr, "第一条 depth-only 通道必须创建成功");
        Check(pass_b != nullptr, "第二条 depth-only 通道必须创建成功");

        // 关闭上下文：模块逆序释放会先走 RenderPassManager::Release → ~RenderPass
        Check(close_terminal(), "上下文关闭必须到达终态（含通道析构）");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestPipelinePassTeardownGPU"));

    Probe p;
    if (!p.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机门禁");
        p.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    RunPassTeardown(p);

    p.Teardown();

    Check(p.validation_errors == 0u, "0 Validation Error：验证层全程（含关闭路径）不得报错");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestPipelinePassTeardownGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestPipelinePassTeardownGPU: %d/%d 项失败 ===", g_failed, g_checks);
    return 1;
}

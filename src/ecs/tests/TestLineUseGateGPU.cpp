/**
 * rh11-line-usegate：线条绘制的「用途登记闸门」真机行为验收。
 *
 * 被验收对象是 `hgl::ecs::detail::RecordBufferReadUse` —— 两个线条入口
 * （`LineRenderPipeline::Render`、`SimpleLineRenderPipeline::Render`）在
 * `DrawMeshTasks` 之前调用的唯一闸门。它是「登记失败就不发绘制」的实际执行点，
 * 因此必须用真实命令单元验证，而不是只做源码字符串断言。
 *
 * 断言：
 *   L1 空命令单元 ⇒ 拒绝（调用方据此放弃绘制）。
 *   L2 身份不可用 ⇒ 拒绝，且命令单元里不得出现用途槽（没有登记就绝不冒充已覆盖）。
 *   L3 可用身份 ⇒ 接受，且用途槽为 Read。
 *   L4 同一身份重复登记 ⇒ 幂等接受（Already 不算失败），不重复计槽。
 *   L5 命令单元已 End 后登记 ⇒ 被拒（闸门不得在收口后放开）。
 *
 * 诚实边界：本用例不构造完整线条管线（需要材质/SSBO 表），因此验证的是
 * 「闸门本身」的行为；两个入口在闸门前后的位置仍由
 * TestGeometryRetirement::TestLineDrawUseEvidenceContract 的源码契约钉住，
 * 二者互补，不能单独以本用例代替入口级 GPU 绘制验证。
 */

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/ecs/support/line/LineBufferCommon.h>
#include <hgl/platform/Window.h>
#include <hgl/type/Smart.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestVKValidationCount.h"

#include <cstdint>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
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

    void RunLineUseGate(::hgl::render::vulkan::Device *device)
    {
        // L1：空命令单元必须被拒。
        Check(!ecs::detail::RecordBufferReadUse(nullptr, ResourceIdentity(), "line-test"),
              "L1 空命令单元必须拒绝用途登记（不得静默放行）");

        ::hgl::render::vulkan::BufferAutoDelete<::hgl::render::vulkan::Buffer> buffer(device->CreateBuffer(
            ObjectNameBuilder(AnsiString("LineUseGateSrc")),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, 4096, 4096, nullptr,
            BufferAllocPolicy::GPUOnly, SharingMode::Exclusive));
        if (!Check(buffer && buffer->GetGPUBuffer(), "前置：探针缓冲必须创建成功"))
            return;

        const ::hgl::render::vulkan::ResourceIdentity valid_key = buffer->GetResourceIdentity();
        if (!Check(::hgl::render::vulkan::IsUsableResourceIdentity(valid_key), "前置：探针缓冲必须有可用身份"))
            return;

        ::hgl::render::vulkan::RenderCmdBuffer *cmd = device->CreateRenderCommandBuffer(
            ObjectNameBuilder(AnsiString("LineUseGateCmd")));
        if (!Check(cmd != nullptr, "前置：命令单元必须创建成功"))
            return;

        ::hgl::render::vulkan::Queue *queue = device->CreateQueue(ObjectNameBuilder(AnsiString("LineUseGateQueue")), 4);
        if (!Check(queue != nullptr, "前置：探针队列必须创建成功"))
        {
            delete cmd;
            return;
        }

        // 录制必须已开始：生产入口在 Begin() 与 End() 之间登记用途。
        if (!Check(cmd->Begin(), "前置：命令单元必须可开始录制"))
        {
            delete queue;
            delete cmd;
            return;
        }

        // L2：身份不可用必须拒绝，且不得留下任何用途槽。
        {
            const ::hgl::render::vulkan::ResourceIdentity empty_key;
            Check(!ecs::detail::RecordBufferReadUse(cmd, empty_key, "line-test"),
                  "L2 身份不可用时必须拒绝登记（线条入口据此放弃绘制）");

            ::hgl::render::vulkan::UseSetUseEvidence evidence;
            cmd->GetUseSet().QueryUseEvidence(empty_key, evidence);
            Check(!evidence.present, "L2 被拒登记不得在命令单元里留下用途槽");
        }

        // L3：可用身份必须被接受并登记成 Read。
        Check(ecs::detail::RecordBufferReadUse(cmd, valid_key, "line-test"),
              "L3 可用身份必须被接受（缺这条就等于线条绘制没有保活证据）");
        {
            ::hgl::render::vulkan::UseSetUseEvidence evidence;
            cmd->GetUseSet().QueryUseEvidence(valid_key, evidence);
            Check(evidence.present && evidence.usage == ::hgl::render::vulkan::ResourceUsage::Read,
                  "L3 登记的用途必须是 Read（shader 经 BDA 读取该表）");
        }

        // L4：同一身份重复登记必须幂等（Already 不得被当成失败）。
        Check(ecs::detail::RecordBufferReadUse(cmd, valid_key, "line-test"),
              "L4 同一身份重复登记必须幂等接受（多入口共用同一表时不得误判失败）");

        // 提交并证明完成：既验证闸门允许的命令真的能提交，也不把命令单元留在
        // Recorded 状态（否则关闭会因「已录制未提交」正确拒绝）。
        if (!Check(cmd->End(), "前置：命令单元必须可结束录制"))
        {
            delete queue;
            delete cmd;
            return;
        }

        const ::hgl::render::vulkan::SubmitResult res = queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
        Check(res.IsSubmitted(), "前置：闸门允许的命令必须能真实提交");

        bool proven = false;
        for (int i = 0; i < 500 && res.IsSubmitted(); ++i)
        {
            if (queue->IsSubmissionComplete(res.token))
            {
                proven = true;
                break;
            }
            SleepSecond(0.01);
        }
        Check(proven, "前置：探针提交必须拿到完成证明");

        // L5：已提交并证明完成后，同一命令单元不得再接受用途登记。
        Check(!ecs::detail::RecordBufferReadUse(cmd, valid_key, "line-test"),
              "L5 已收口的命令单元不得再接受用途登记（闸门不得事后放开）");

        delete queue;
        delete cmd;
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestLineUseGateGPU"));

    InitNativeWindowSystem();
    Window *win = CreateRenderWindow(OS_TEXT("TestLineUseGateGPU"));
    if (!win || !win->Create(64, 64))
    {
        GLogWarning(u8"无可用窗口，跳过线条用途闸门真机验收");
        if (win) delete win;
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    CreateInstanceLayerInfo cili{};
    cili.lunarg.standard_validation = true;
    cili.khronos.validation         = true;

    InitVulkanInstanceProperties();
    auto *validation = new vk_validation_test::ValidationCountOut;
    ::hgl::render::vulkan::Instance *inst = CreateInstance(U8_TEXT("TestLineUseGateGPU"), validation, &cili);

    if (!inst)
    {
        GLogWarning(u8"无可用 Vulkan 实例，跳过线条用途闸门真机验收");
        delete validation;
        delete win;
        return 77;
    }

    ::hgl::render::vulkan::Device *device = CreateRenderDevice(inst, win, nullptr);

    if (!device)
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过线条用途闸门真机验收");
        delete inst;
        delete validation;
        delete win;
        return 77;
    }

    RunLineUseGate(device);

    const ::hgl::render::vulkan::DeviceCloseReport report = device->Close(::hgl::render::vulkan::DeviceClosePolicy::Default());
    Check(report.IsTerminalSuccess(), "设备关闭必须终态成功");
    delete device;

    // 校验层归实例所有：销毁实例前取快照，把关闭路径的错误也算进来。
    // （validation 由实例托管，此处不单独 delete，与其余 GPU 用例一致。）
    const uint32_t validation_errors = validation ? validation->TotalErrors() : 0u;
    delete inst;
    delete win;

    Check(validation_errors == 0u, "全程不得出现 Vulkan validation 错误");

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestLineUseGateGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestLineUseGateGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}

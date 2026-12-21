// TestMainDrawUsesGPU.cpp — rh6-main-draw M2：主 Draw 间接命令缓冲（ICB）读用途登记的真机验收
//
// 被测实现：`PipelineMaterialRenderer::RecordIndirectDrawUse`（跑生产同一份代码，不是复刻语义）。
//
// 本用例证明什么（真机、真实提交）：
//   1. 身份入口把 ICB 的 `Read` 用途登记进命令缓冲的 `ResourceUseSet`；同键重复登记幂等
//      （`Already` + 复用计数），不膨胀槽位；未登记的资源键不得命中（身份不混叠）；
//   2. 登记之后走**真实 `SubmitDetailed` 提交**：用途与真实提交 token 绑定（`submits_bound`/
//      `submits_live`），在飞期间用途保活（`QueryUse` 仍命中），未知身份的回报被拒且不释放；
//   3. 完成证明回报后收敛（两种命令单元口径都钉住）：`submits_live` 归零；可重提交命令单元
//      （引擎默认）证明后用途**保活**，只有所有者 `ConfirmUseReset` 才释放，且在飞未证明时
//      确认 reset 必须被拒（`in-flight-submission`）；一次性命令单元
//      （`SetUseResubmittable(false)`）证明后**自动**释放用途并转 `Retired`，无需任何确认
//      ——退休闸门依赖的正是这条；同一命令缓冲连续多轮逐轮收敛，不留残余；
//   4. GPU **真的读了那块 ICB**：同一命令缓冲内 `vkCmdFillBuffer` 写图案 → barrier →
//      `vkCmdCopyBuffer(icb → host-visible)` → 映射逐字比对。写与读都在 GPU 侧，
//      不依赖「CPU 写的可见性」这类假设；
//   5. 状态机负例：非 `Recording`（Begin 之前、End 之后、提交在飞未回报）一律 `Rejected`，
//      reason 如实取当前状态名；空参数一律 `Invalid`。
//
// 本用例**不**证明什么（诚实边界，见 doc/resource-handle-r6-main-draw.md）：
//   * 不执行 `vkCmdDrawMeshTasksIndirectEXT` 本身——那需要完整 mesh 管线与渲染目标，属既有
//     真机渲染用例（GPUModelChessboardStress 等）的范围。这里证明的是「被登记的资源确实被
//     GPU 读取、且提交证据可绑定可收敛」，即登记口径与证据链成立；
//   * 不覆盖 `BufferHandle → BorrowIndirectBuffer` 那段：`BufferManager` 构造函数是
//     `private + friend class GraphModuleManager`，测试环境无法取得真实例。该段由
//     `BufferManager::BorrowIndirectBuffer` 的 Indirect 类型守卫既有测试与 BO-26 源码钉覆盖；
//     三层入口借用成功后**委托同一身份实现**，不存在两套语义。
//
// 运行：`TestMainDrawUsesGPU`，退出码 0 = 全部通过；无设备/无窗口环境自行跳过并返回 0。

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/render/vulkan/buffer/IndirectCommandBuffer.h>
#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/DeviceMemory.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/SwapchainModule.h>
#include <hgl/scene/module/RenderTargetManager.h>
#include <hgl/scene/render/RenderTargetObserver.h>
#include <hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include <hgl/ecs/support/pipeline/PipelineMaterialRenderer.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/String.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestVKValidationCount.h"

#include <cstdint>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;
using hgl::ecs::PipelineMaterialRenderer;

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

    /// reason 全部是实现里的字符串字面量或 `ResourceUseSetStateName`，用 HGL 字符串比对。
    bool ReasonIs(const FrameDiag &diag, const char *expect)
    {
        return diag.reason == expect || AnsiString(diag.reason) == AnsiString(expect);
    }

    constexpr uint32_t kCmdCount = 64;
    constexpr uint32_t kMagic    = 0x5A17C0DEu;

    struct Fixture
    {
        Window          *win    = nullptr;
        Instance  *inst   = nullptr;
        Device    *device = nullptr;
        hgl::render::vulkan::Queue     *queue  = nullptr;
        RenderCmdBuffer *cmd    = nullptr;

        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestMainDrawUsesGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestMainDrawUsesGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;   // CreateInstance 失败时不接管所有权
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            queue = device->CreateQueue(ObjectNameBuilder("MainDrawUsesQueue"), 4);
            if (!queue)
                return false;

            cmd = device->CreateRenderCommandBuffer(ObjectNameBuilder("MainDrawUsesCmd"));
            return cmd != nullptr;
        }

        void Teardown()
        {
            SubmissionFaults::Clear();

            if (device)
            {
                RunRawQueueOp(device->GetSubmissionTracker(), device->GetGraphicsQueue(),
                              [this] { return device->WaitIdleResult(); });
            }

            if (cmd)   { delete cmd;   cmd   = nullptr; }
            if (queue) { delete queue; queue = nullptr; }

            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功（ICB 与读回缓冲已全部归还）");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }

            // 校验层归实例所有：销毁实例前取快照，把关闭路径的错误也算进来。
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

    ResourceUseSet &Uses(Fixture &f) { return f.cmd->GetUseSet(); }

    bool QueryHit(Fixture &f, const ResourceIdentity &key, ResourceUsage &out_usage)
    {
        uint32_t closure = 0;
        return Uses(f).QueryUse(key, out_usage, closure);
    }

    /// 按登记身份找回用途槽（取 reuse_count 等细节；查不到返回 nullptr）。
    bool FindUse(Fixture &f, const ResourceIdentity &key, ResourceUseSet::Use &out)
    {
        ResourceUseSet &us = Uses(f);
        for (uint32 i = 0; i < us.GetUseSlotCount(); ++i)
        {
            ResourceUseSet::Use u{};
            if (us.GetUseSnapshot(static_cast<int>(i),u) && SameResourceIdentity(u.key,key))
            {
                out = u;
                return true;
            }
        }
        return false;
    }

    /// 同队列内「先写后读」的转移屏障：TRANSFER_WRITE → TRANSFER_READ。
    void TransferWriteBarrier(const VkCommandBuffer cb, const VkBuffer buffer)
    {
        VkBufferMemoryBarrier barrier{};
        barrier.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        barrier.buffer              = buffer;
        barrier.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.size                = VK_WHOLE_SIZE;

        vkCmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 1, &barrier, 0, nullptr);
    }

    // ── MD-1 参数门与状态门（Begin 之前，集合非 Recording）────────────────────
    void PhaseArgAndStateGate(Fixture &f, const BufferOwner *icb)
    {
        ResourceUseSet &us = Uses(f);
        const ResourceUseSetState state = us.GetState();

        const FrameDiag null_cmd =
            PipelineMaterialRenderer::RecordIndirectDrawUse(nullptr, icb);
        Check(FrameSubmitStatus::Invalid == null_cmd.status, "cmd 为空必须 Invalid");
        Check(ReasonIs(null_cmd, "indirect-draw-cmd-null"), "cmd 为空的 reason 必须点名 cmd");

        const FrameDiag null_owner =
            PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd, static_cast<const BufferOwner *>(nullptr));
        Check(FrameSubmitStatus::Invalid == null_owner.status, "icb 为空必须 Invalid");
        Check(ReasonIs(null_owner, "indirect-draw-icb-owner-null"), "icb 为空的 reason 必须点名 owner");

        // 三层入口：没有 BufferManager 就借不到句柄，必须停在 Invalid，而不是崩或误登记。
        const FrameDiag null_mgr = PipelineMaterialRenderer::RecordIndirectDrawUse(
            f.cmd, static_cast<BufferManager *>(nullptr), BufferHandle());
        Check(FrameSubmitStatus::Invalid == null_mgr.status, "BufferManager 为空必须 Invalid");
        Check(ReasonIs(null_mgr, "indirect-draw-buffer-manager-null"),
              "BufferManager 为空的 reason 必须点名 buffer_manager");
        Check(ReasonIs(PipelineMaterialRenderer::RecordIndirectDrawUse(
                           nullptr, static_cast<BufferManager *>(nullptr), BufferHandle()),
                       "indirect-draw-cmd-null"),
              "三层入口也必须先验 cmd（两层参数校验次序一致）");

        // Begin 之前 ⇒ 非 Recording ⇒ Rejected，reason 如实为当前状态名（不猜、不静默接受）。
        const FrameDiag before_begin = PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd, icb);
        Check(FrameSubmitStatus::Rejected == before_begin.status, "Begin 之前登记必须 Rejected");
        Check(ReasonIs(before_begin, ResourceUseSetStateName(state)),
              "Begin 之前被拒的 reason 必须等于当前状态名");
        Check(0u == us.GetActiveUseCount(), "被拒登记不得占用用途槽");
    }

    // ── MD-2 Recording 登记、同键去重、未登记资源不命中────────────────────────
    void PhaseRegisterAndDedupe(Fixture &f, const IndirectMeshTaskBuffer *icb,
                                const IndirectMeshTaskBuffer *other)
    {
        ResourceUseSet &us = Uses(f);

        Check(f.cmd->Begin(), "命令缓冲必须可开始录制");
        Check(ResourceUseSetState::Recording == us.GetState(), "Begin 后集合必须处于 Recording");

        const ResourceIdentity key = icb->GetResourceIdentity();
        Check(IsUsableResourceIdentity(key), "ICB 必须携带结构有效的登记身份");

        const FrameDiag first = PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd, icb);
        Check(FrameSubmitStatus::Ok == first.status, "首次登记必须 Ok");
        Check(1u == us.GetActiveUseCount(), "首次登记后活跃用途数必须为 1");

        ResourceUsage usage = ResourceUsage::Write;
        Check(QueryHit(f, key, usage), "按 ICB 资源键必须查到用途");
        Check(ResourceUsage::Read == usage, "间接绘制对 ICB 是读依赖");

        // 同键 Read 去重：多流/多批共用一个 ICB 时天然幂等，不得吃掉第二个槽位。
        const FrameDiag second = PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd, icb);
        Check(FrameSubmitStatus::Already == second.status, "同键重复登记必须 Already");
        Check(1u == us.GetActiveUseCount(), "重复登记不得增加活跃用途数");

        ResourceUseSet::Use u{};
        const bool has_u = FindUse(f, key, u);
        Check(has_u, "用途槽必须可按登记身份找回");
        Check(!has_u || u.reuse_count >= 1u, "重复登记必须累加复用计数");
        Check(!has_u || u.active, "Recording 期间的用途必须标记为活跃");

        ResourceUseSetReport rep{};
        us.GetReport(rep);
        Check(1u == rep.uses_acquired, "只应取得一个用途槽");
        Check(0u == rep.uses_rejected, "Recording 内不应有被拒登记");

        // 未登记的第二块 ICB：其资源键不得命中（防「同址即同资源」）。
        ResourceUsage dummy = ResourceUsage::Read;
        Check(!QueryHit(f, other->GetResourceIdentity(), dummy),
              "未登记的 ICB 资源键必须查不到用途");
    }

    // ── MD-3 一轮完整闭环：登记 → GPU 读写 → 提交绑定 → 完成证明 → 收敛 → 读回比对 ──
    bool PhaseSubmitAndConverge(Fixture &f, IndirectMeshTaskBuffer *icb, Buffer *dst,
                                const uint32_t bytes)
    {
        ResourceUseSet &us = Uses(f);
        const ResourceIdentity key = icb->GetResourceIdentity();

        // 上一轮已收敛（Submitted→证明→Clean），重开录制即所有者确认重置，集合回到 Recording。
        if (ResourceUseSetState::Recording != us.GetState())
        {
            if (!Check(f.cmd->Begin(), "命令缓冲必须可开始录制"))
                return false;
        }

        const FrameDiag rec = PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd, icb);
        Check(rec.Ok(), "每轮登记必须收敛到 Ok/Already");
        Check(1u == us.GetActiveUseCount(), "每轮活跃用途数必须回到 1");

        const VkCommandBuffer cb = VkCommandBuffer(*f.cmd);

        // GPU 侧写图案进 ICB，再作为 copy 的**源**搬进 host-visible 读回缓冲。
        f.cmd->FillBuffer(icb->GetVkBuffer(), 0, VK_WHOLE_SIZE, kMagic);
        TransferWriteBarrier(cb, icb->GetVkBuffer());
        Check(VK_NULL_HANDLE != icb->GetVkBuffer(), "ICB 必须持有真实 VkBuffer");

        VkBufferCopy region{};
        region.srcOffset = 0;
        region.dstOffset = 0;
        region.size      = VkDeviceSize(bytes);
        vkCmdCopyBuffer(cb, icb->GetVkBuffer(), dst->GetBuffer(), 1, &region);

        const FrameDiag still_recording = PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd, icb);
        Check(FrameSubmitStatus::Already == still_recording.status,
              "End 之前同键登记仍是 Already（状态未变）");

        if (!Check(f.cmd->End(), "命令缓冲必须可结束录制"))
            return false;

        const FrameDiag post_end = PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd, icb);
        Check(FrameSubmitStatus::Rejected == post_end.status, "End 之后登记必须 Rejected");
        Check(ReasonIs(post_end, ResourceUseSetStateName(us.GetState())),
              "End 之后被拒的 reason 必须等于当前状态名");

        const SubmitResult res = f.queue->SubmitDetailed(f.cmd, nullptr, 0, nullptr, 0);
        if (!Check(res.IsSubmitted(), "提交必须成功"))
            return false;
        if (!Check(res.token.IsValid(), "成功提交必须交出有效 token"))
            return false;

        ResourceUseSetReport bound{};
        us.GetReport(bound);
        Check(bound.submits_bound >= 1u, "提交成功后必须绑定至少一条提交记录");
        Check(bound.submits_live >= 1u, "在飞提交必须计入 submits_live");
        Check(bound.uses_active >= 1u, "在飞期间用途必须保活");

        ResourceUsage usage = ResourceUsage::Write;
        Check(QueryHit(f, key, usage), "在飞期间按资源键仍必须查到用途（不得提前释放）");

        if (!Check(WaitProven(*f.queue, res.token), "提交必须可证明完成"))
            return false;

        // 完成证明可能已由提交路径回报；未回报时台架自行回报（与生产退休轮询同一接口）。
        ResourceUseSetReport waited{};
        us.GetReport(waited);
        if (waited.submits_live >= 1u)
        {
            const FrameDiag rep = us.ReportCompletion(res.token.queue_instance,
                                                      res.token.submit_serial,
                                                      DependencyCompletion::Complete);
            Check(rep.Ok(), "完成证明回报必须被接受");
        }
        else
        {
            GLogInfo(u8"[rh6-main-draw] 提交完成路径已自动回报用途，台架不重复回报");
        }

        // 不认识的提交身份必须被拒且不释放任何用途（身份精确匹配，不跨队列比 serial）。
        const FrameDiag bogus = us.ReportCompletion(res.token.queue_instance ^ 0x7FULL,
                                                   res.token.submit_serial + 9999ULL,
                                                   DependencyCompletion::Complete);
        Check(FrameSubmitStatus::Invalid == bogus.status, "未知提交身份的回报必须 Invalid");

        ResourceUseSetReport done{};
        us.GetReport(done);
        Check(done.submits_proven >= 1u, "已证明完成的提交必须计数");
        Check(0u == done.submits_live, "全部证明后不得有在飞提交");

        // 可重提交命令单元（引擎默认 use_resubmittable=true）：完成证明后用途**保活**，
        // 直到所有者确认 reset。这是「同一 CB 反复复用」场景的保守口径——
        // 提前释放会让退休闸门误判「无活跃用途」而放行仍在池中的命令缓冲。
        Check(done.uses_active >= 1u, "可重提交命令单元完成后用途必须保活");
        Check(QueryHit(f, key, usage), "可重提交命令单元确认 reset 前资源键仍须命中");
        Check(ResourceUseSetState::Submitted == us.GetState(),
              "可重提交命令单元完成后仍是 Submitted（等待所有者确认）");

        const FrameDiag rst = f.cmd->ConfirmUseReset("bench-converge");
        Check(rst.Ok(), "所有者确认 reset 必须释放全部用途");

        ResourceUseSetReport reset{};
        us.GetReport(reset);
        Check(0u == reset.uses_active, "确认 reset 后不得残留活跃用途");
        Check(!QueryHit(f, key, usage), "确认 reset 后资源键不得再命中");
        Check(reset.Clean(), "本轮结束时报告必须 Clean");

        // GPU 真的读了这块 ICB：copy 结果落进 host-visible 缓冲，逐字比对。
        bool contents_ok = false;
        DeviceMemory *mem = dst->GetMemory();
        if (Check(mem != nullptr, "读回缓冲必须可取设备内存"))
        {
            uint32_t *mapped = static_cast<uint32_t *>(mem->Map(0, VkDeviceSize(bytes)));
            if (Check(mapped != nullptr, "读回缓冲必须可映射"))
            {
                mem->InvalidateMapped();
                const uint32_t count = bytes / sizeof(uint32_t);
                contents_ok = (count > 0u);
                for (uint32_t i = 0; i < count; ++i)
                {
                    if (mapped[i] != kMagic)
                    {
                        contents_ok = false;
                        GLogError(u8"[FAIL] 第 %u 个字读回 0x%08X，期望 0x%08X", i, mapped[i], kMagic);
                        break;
                    }
                }
                mem->Unmap();
            }
        }
        Check(contents_ok, "读回内容必须与 GPU 写入图案逐字一致（证明 GPU 真实读取了 ICB）");
        return contents_ok;
    }

    // ── MD-4 在飞未回报：旧用途保活、新登记被拒，补报后才收敛──────────────────
    void PhaseInFlightKeepsUses(Fixture &f, IndirectMeshTaskBuffer *icb, Buffer *dst,
                                const uint32_t bytes)
    {
        ResourceUseSet &us = Uses(f);
        const ResourceIdentity key = icb->GetResourceIdentity();

        if (ResourceUseSetState::Recording != us.GetState())
        {
            if (!Check(f.cmd->Begin(), "命令缓冲必须可再次开始录制"))
                return;
        }
        Check(PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd, icb).Ok(),
              "在飞用例的 Recording 登记必须成功");

        const VkCommandBuffer cb = VkCommandBuffer(*f.cmd);
        f.cmd->FillBuffer(icb->GetVkBuffer(), 0, VK_WHOLE_SIZE, kMagic ^ 0x1u);
        TransferWriteBarrier(cb, icb->GetVkBuffer());
        VkBufferCopy region{};
        region.size = VkDeviceSize(bytes);
        vkCmdCopyBuffer(cb, icb->GetVkBuffer(), dst->GetBuffer(), 1, &region);
        Check(f.cmd->End(), "命令缓冲必须可结束录制");

        const SubmitResult res = f.queue->SubmitDetailed(f.cmd, nullptr, 0, nullptr, 0);
        if (!Check(res.IsSubmitted(), "在飞用例提交必须成功"))
            return;

        // 未回报完成 ⇒ 已提交状态。此时重新登记必须被拒：实现既不假装成功，
        // 也不替调用方丢弃旧用途（退休闸门最需要的保守行为）。
        ResourceUsage usage = ResourceUsage::Read;
        Check(QueryHit(f, key, usage), "未回报完成时用途必须保活");

        const FrameDiag busy = PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd, icb);
        Check(FrameSubmitStatus::Rejected == busy.status, "已提交未证明时登记必须 Rejected");
        Check(ReasonIs(busy, ResourceUseSetStateName(us.GetState())),
              "已提交被拒的 reason 必须等于当前状态名");

        // 在飞未证明时，所有者也不能靠确认 reset 绕过证明闸门（否则用途会被静默丢弃）。
        const FrameDiag early = f.cmd->ConfirmUseReset("bench-in-flight");
        Check(!early.Ok() && FrameSubmitStatus::Rejected == early.status,
              "在飞未证明时确认 reset 必须被拒");
        Check(ReasonIs(early, "in-flight-submission"),
              "在飞未证明时确认 reset 的 reason 必须是 in-flight-submission");
        ResourceUseSetReport held{};
        us.GetReport(held);
        Check(held.uses_active >= 1u && ResourceUseSetState::Submitted == us.GetState(),
              "确认 reset 被拒时不得静默释放用途");

        if (Check(WaitProven(*f.queue, res.token), "在飞提交必须可证明完成"))
        {
            ResourceUseSetReport waited{};
            us.GetReport(waited);
            if (waited.submits_live >= 1u)
            {
                Check(us.ReportCompletion(res.token.queue_instance, res.token.submit_serial,
                                          DependencyCompletion::Complete).Ok(),
                      "补报完成必须被接受");
            }
        }

        ResourceUseSetReport after{};
        us.GetReport(after);
        Check(after.uses_active >= 1u, "可重提交命令单元补报后用途仍须保活");
        Check(0u == after.submits_live, "补报后不得残留在飞提交");

        const FrameDiag rst = f.cmd->ConfirmUseReset("bench-in-flight-done");
        Check(rst.Ok(), "证明完成后确认 reset 必须成功");
        ResourceUseSetReport cleared{};
        us.GetReport(cleared);
        Check(0u == cleared.uses_active, "确认 reset 后不得残留活跃用途");
        Check(cleared.Clean(), "补报并确认 reset 后报告必须 Clean");
    }

    bool PhaseAutomaticBeginConvergence(Fixture &f, IndirectMeshTaskBuffer *icb)
    {
        for(uint32_t i=0u;i<3u*kResourceUseSetMaxSubmits;++i)
        {
            if(!Check(f.cmd->Begin(),"automatic begin must settle the previous real token"))
                return false;
            Check(0u==Uses(f).GetLiveSubmitCount(),"automatic begin leaves no old live submissions");
            Check(PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd,icb).Ok(),
                  "automatic begin opens a new recording use set");
            f.cmd->FillBuffer(icb->GetVkBuffer(),0,VK_WHOLE_SIZE,kMagic);
            if(!Check(f.cmd->End(),"automatic convergence command ends"))
                return false;
            const SubmitResult result=f.queue->SubmitDetailed(f.cmd,nullptr,0,nullptr,0);
            if(!Check(result.IsSubmitted(),"automatic convergence submit succeeds")
               || !Check(WaitProven(*f.queue,result.token),"automatic convergence waits real fence"))
                return false;
            // 不人工 ReportCompletion/ConfirmUseReset；下一轮 Begin 必须自己查询 tracker。
        }
        if(!Check(f.cmd->Begin(),"last submitted use set converges on begin"))
            return false;
        Check(0u==Uses(f).GetActiveUseCount(),"driver reset releases previous uses");
        return Check(f.cmd->End(),"last empty recording ends")
            && Check(f.cmd->ConfirmUseReset("empty-test-recording").Ok(),"empty test recording closes");
    }

    void PhaseWriteCoverage(Fixture &f,IndirectMeshTaskBuffer *icb,IndirectMeshTaskBuffer *other)
    {
        if(!Check(f.cmd->Begin(),"ICB write coverage begins"))
            return;
        Check(f.cmd->RecordDispatchUse(icb->GetResourceIdentity(),ResourceUsage::Write).Ok(),
              "compute writes ICB before draw consumption");
        Check(PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd,icb).status==FrameSubmitStatus::Already,
              "ICB draw reuses the same command write use");
        Check(Uses(f).GetActiveUseCount()==1u,"ICB draw does not allocate another write use");
        Check(PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd,other).status==FrameSubmitStatus::Ok,
              "another ICB owner still needs its own read");
        Check(f.cmd->End(),"ICB write coverage ends");
        Check(PipelineMaterialRenderer::RecordIndirectDrawUse(f.cmd,icb).status==FrameSubmitStatus::Rejected,
              "existing ICB write does not bypass the state gate");
        Check(f.cmd->ConfirmUseReset("icb-write-coverage-test").Ok(),"ICB coverage test resets");
    }

    void PhaseSwapchainAcquireFailure(Fixture &f)
    {
        struct Observer final:RenderTargetObserver
        {
            void OnSwapchainTargetChanged(IRenderTarget *) override {}
            void OnRenderTargetResized(IRenderTarget *,uint32_t,uint32_t) override {}
        } observer;
        GraphicsContext graphics(f.device);
        if(!Check(graphics.Initialize(),"WSI regression graphics context initializes"))
            return;
        {
            RenderTargetManager targets(&graphics,&observer,graphics.GetTextureManager(),
                                        graphics.GetRenderPassManager());
            SwapchainModule swap(&graphics,&observer,graphics.GetTextureManager(),
                                 &targets,graphics.GetRenderPassManager());
            do
            {
                SwapchainRenderTarget *target=swap.GetRenderTarget();
                if(!Check(target && target->NextFrame(),"WSI regression acquires an image"))
                    break;
                const VkExtent2D extent=target->GetExtent();
                RenderCmdBuffer *cmd=target->GetRenderCmdBuffer();
                if(!Check(cmd->Begin() && cmd->End(),"prepare unsubmitted image command"))
                    break;
                Check(cmd->RequestUseDiscard("wsi-begin-failure-test").Ok(),
                      "pending discard blocks driver re-recording");
                Check(!target->BeginRender(),"begin failure after acquire must be reported");
                Check(target->NeedsResize() && !target->IsColorReadbackWindowOpen(),
                      "failed begin closes window and requests recreation");
                Check(!target->NextFrame(),"unconsumed acquire semaphore cannot be signaled twice");

                swap.OnResize(extent);
                target=swap.GetRenderTarget();
                if(!Check(target && target->NextFrame(),"recreated sync objects allow another acquire")
                   || !Check(target->BeginRender()!=nullptr,"recreated image can begin"))
                    break;
                target->EndRender();
                SubmissionFaults::Arm(kSubmissionFaultRingFull,1u);
                Check(!target->Submit(nullptr,0),"deterministic pre-driver submit failure is reported");
                Check(SubmissionFaults::Hits(kSubmissionFaultRingFull)==1u,
                      "submit failure injection hits production tracker");
                SubmissionFaults::Clear();
                Check(target->NeedsResize() && !target->NextFrame(),
                      "unsubmitted acquire also requires recreation before another acquire");
                swap.OnResize(extent);
                target=swap.GetRenderTarget();
                Check(target && target->NextFrame(),"second recreation restores acquire");
            } while(false);
            SubmissionFaults::Clear();
        }
        graphics.SetRenderTargetManager(nullptr);
        if(f.device)
        {
            DeviceCloseReport step;
            Check(f.device->PrepareCloseGate(DeviceClosePolicy::Default()).status != DeviceCloseStatus::Error, "设备预检门不得以 Error 结束");
            Check(f.device->CloseStopAdmissions(step), "关闭必须关闭提交准入");
            Check(f.device->CloseResolveRecorded(step), "关闭必须解析已录制命令单元");
            Check(f.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step), "关闭必须排空已提交工作");
            Check(f.device->CloseQuiesce(step), "关闭必须证明静默");
        }
        Check(graphics.Close().IsTerminalSuccess(),"WSI regression context closes cleanly");
    }

    // 一次性命令单元（use_resubmittable=false）：完成证明后必须**自动**收敛，
    // 不需要所有者确认 reset —— 这才是退休闸门可直接依赖的「证明即释放」路径。
    bool PhaseOneShotConverge(Fixture &f, IndirectMeshTaskBuffer *icb)
    {
        if (!Check(icb != nullptr, "一次性用例需要有效 ICB"))
            return false;

        RenderCmdBuffer *one =
            f.device->CreateRenderCommandBuffer(ObjectNameBuilder("MainDrawOneShotCmd"));
        if (!Check(one != nullptr, "一次性命令单元必须可创建"))
            return false;

        one->SetUseResubmittable(false);
        ResourceUseSet   &us  = one->GetUseSet();
        const ResourceIdentity key = icb->GetResourceIdentity();
        bool              ok  = false;

        do
        {
            if (!Check(one->Begin(), "一次性命令单元必须可开始录制"))
                break;
            if (!Check(PipelineMaterialRenderer::RecordIndirectDrawUse(one, icb).Ok(),
                       "一次性命令单元登记必须成功"))
                break;

            one->FillBuffer(icb->GetVkBuffer(), 0, VK_WHOLE_SIZE, kMagic ^ 0x2u);
            TransferWriteBarrier(VkCommandBuffer(*one), icb->GetVkBuffer());
            if (!Check(one->End(), "一次性命令单元必须可结束录制"))
                break;

            const SubmitResult res = f.queue->SubmitDetailed(one, nullptr, 0, nullptr, 0);
            if (!Check(res.IsSubmitted(), "一次性命令单元提交必须成功"))
                break;
            if (!Check(WaitProven(*f.queue, res.token), "一次性提交必须可证明完成"))
                break;

            ResourceUseSetReport live{};
            us.GetReport(live);
            Check(live.uses_active >= 1u, "证明前一次性命令单元的用途仍在飞");
            if (live.submits_live >= 1u &&
                !Check(us.ReportCompletion(res.token.queue_instance, res.token.submit_serial,
                                           DependencyCompletion::Complete).Ok(),
                       "一次性命令单元完成回报必须被接受"))
            {
                break;
            }

            ResourceUseSetReport done{};
            us.GetReport(done);
            Check(0u == done.uses_active, "一次性命令单元在全部提交证明后必须自动释放用途");
            Check(0u == done.submits_live, "一次性命令单元收敛后不得残留在飞提交");
            Check(done.Clean(), "一次性命令单元收敛后报告必须 Clean");
            Check(ResourceUseSetState::Retired == us.GetState(),
                  "一次性命令单元收敛后必须转 Retired");

            ResourceUsage usage   = ResourceUsage::Read;
            uint32_t      closure = 0u;
            Check(!us.QueryUse(key, usage, closure), "自动释放后资源键不得再命中");
            ok = true;
        } while (false);

        delete one;
        return ok;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMainDrawUsesGPU"));

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        f.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    // ICB 工厂固定带 INDIRECT_BUFFER_BIT；本用例还需要 TRANSFER_DST（GPU 填图案）与
    // TRANSFER_SRC（作为 copy 的源被 GPU 读取），二者经 extra_usage 注入。
    IndirectMeshTaskBuffer *icb = f.device->CreateIndirectMeshTaskBuffer(
        kCmdCount, BufferAllocPolicy::CPUVisible, ObjectNameBuilder("MainDrawICB"),
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    IndirectMeshTaskBuffer *other = f.device->CreateIndirectMeshTaskBuffer(
        16, BufferAllocPolicy::CPUVisible, ObjectNameBuilder("MainDrawICBOther"),
        VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);

    const uint32_t bytes = icb ? uint32_t(icb->GetTotalBytes()) : 0u;
    Buffer *dst = f.device->CreateBuffer(ObjectNameBuilder("MainDrawReadback"),
                                               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                               bytes, bytes, nullptr,
                                               BufferAllocPolicy::Readback);

    if (!Check(icb != nullptr && other != nullptr && dst != nullptr,
               "ICB 与读回缓冲必须创建成功"))
    {
        if (dst) BufferLifecycleAccess::Destroy(dst);
        if (other) BufferLifecycleAccess::Destroy(other);
        if (icb) BufferLifecycleAccess::Destroy(icb);
        f.Teardown();
        return 1;
    }

    Check(BufferKind::Indirect == icb->GetBufferKind(),
          "工厂产物必须是 Indirect 类（生产借用路径的类型守卫前提）");
    Check(icb->GetMaxCount() == kCmdCount, "ICB 命令数必须与请求一致");
    Check(icb->GetCommandLength() == sizeof(VkDrawMeshTasksIndirectCommandEXT),
          "ICB 命令长度必须是 mesh task 命令");
    Check(icb->GetTotalBytes() == kCmdCount * sizeof(VkDrawMeshTasksIndirectCommandEXT),
          "ICB 总字节必须等于条数 × 命令长度");
    Check(!SameResourceIdentity(icb->GetResourceIdentity(), other->GetResourceIdentity()),
          "两块 ICB 的资源身份必须互不相同");

    PhaseArgAndStateGate(f, icb);
    PhaseRegisterAndDedupe(f, icb, other);

    for (int round = 1; round <= 3; ++round)
    {
        if (!Check(PhaseSubmitAndConverge(f, icb, dst, bytes),
                   "每一轮：真实提交 + 完成证明 + GPU 读回必须闭环"))
            break;
        GLogInfo(u8"[rh6-main-draw] 第 %d 轮 登记-提交-证明-读回 闭环通过", round);
    }

    PhaseInFlightKeepsUses(f, icb, dst, bytes);
    Check(PhaseAutomaticBeginConvergence(f,icb),"real command reuse must not exhaust use-set capacity");
    PhaseWriteCoverage(f,icb,other);

    if (!Check(PhaseOneShotConverge(f, icb),
               "一次性命令单元：证明后必须自动释放用途并转 Retired"))
        GLogError(u8"[rh6-main-draw] 一次性命令单元收敛未闭环");

    BufferLifecycleAccess::Destroy(dst);
    BufferLifecycleAccess::Destroy(other);
    BufferLifecycleAccess::Destroy(icb);

    PhaseSwapchainAcquireFailure(f);
    f.Teardown();
    Check(0u == f.validation_errors, "全程不得出现 Vulkan validation 错误");

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestMainDrawUsesGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestMainDrawUsesGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}

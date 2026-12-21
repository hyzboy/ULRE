// TestModelIndirectUsesGPU.cpp — rh6-model-indirect：模型间接绘制的数据缓冲读用途登记真机验收
//
// 被测实现：`PipelineMaterialRenderer::RecordModelIndirectUse` /
//           `PipelineMaterialRenderer::RecordModelIndirectUses`（跑生产同一份代码，不是复刻语义）。
//
// 背景：间接绘制除了读 ICB（rh6-main-draw 已登记），mesh/task 阶段还按根地址读本批的模型数据
// 缓冲——per-draw 参数表、L2W 索引表、DataIndex 行表、L2W 变换表。这些读依赖此前完全不在用途
// 集合里 ⇒ 提交完成证据覆盖不到它们。本用例证明登记口径与证据链在真机上成立。
//
// 本用例证明什么（真机、真实提交）：
//   1. 参数门与状态门：cmd/owner/batch 为空一律 Invalid 且 reason 点名；非 Recording 一律
//      Rejected 且 reason 如实取当前状态名；被拒登记不得占用用途槽；
//   2. 批级聚合登记：本批三类数据缓冲各登记一条 Read；同键重复登记幂等（不膨胀槽位、
//      累加复用计数）；未登记的资源键不得命中（身份不混叠）；
//   3. 缺省容忍：批里为空的数据指针跳过且**不计失败**（批本来就可能没有该类数据）；
//   4. 真实提交闭环：登记 → GPU 侧 fill→barrier→copy 读回逐字比对 → SubmitDetailed 绑定 →
//      完成证明 → 收敛；可重提交单元证明后保活、只有 ConfirmUseReset 才释放；
//      在飞未证明时新登记与 ConfirmUseReset 均被拒且不静默丢弃用途；
//      一次性单元（SetUseResubmittable(false)）证明后自动释放并转 Retired。
//
// 本用例**不**证明什么（诚实边界，见 doc/resource-handle-r6-model-indirect.md）：
//   * 不执行 `vkCmdDrawMeshTasksIndirectEXT` 本身——那需要完整 mesh 管线与渲染目标，属既有
//     真机渲染用例的范围；这里证明的是「被登记的资源确实被 GPU 读取、提交证据可绑定可收敛」；
//   * 聚合入口的第四类（`transform_buffer->GetTransformDataBuffer()`）在台架里取不到真实缓冲：
//     `TransformAssignmentBuffer` 的 L2W SSBO 由 `BufferManager` 创建，而 `BufferManager`
//     构造函数是 `private + friend class GraphModuleManager`。台架用空 BufferManager 构造它
//     ⇒ 该指针为空，正好覆盖「缺省跳过」分支；非空时的登记走的是**同一个**
//     `RecordModelIndirectUse`（本用例已单独钉住），其取值来源由 BO-34 源码钉覆盖。
//
// 运行：`TestModelIndirectUsesGPU`，退出码 0 = 全部通过；无设备/无窗口环境自行跳过并返回 0。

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
#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/DeviceMemory.h>
#include <hgl/ecs/core/render/MaterialBatch.h>
#include <hgl/ecs/support/transform/TransformAssignmentBuffer.h>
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
using hgl::ecs::MaterialBatch;
using hgl::ecs::PipelineMaterialRenderer;
using hgl::ecs::ShaderProgramPipelineKey;
using hgl::ecs::TransformAssignmentBuffer;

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

    constexpr uint32_t kBytes = 4096;
    constexpr uint32_t kMagic = 0x30D1A7E5u;

    struct Fixture
    {
        Window          *win    = nullptr;
        Instance  *inst   = nullptr;
        Device    *device = nullptr;
        Queue     *queue  = nullptr;
        RenderCmdBuffer *cmd    = nullptr;

        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestModelIndirectUsesGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestModelIndirectUsesGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            queue = device->CreateQueue(ObjectNameBuilder("ModelIndirectUsesQueue"), 4);
            if (!queue)
                return false;

            cmd = device->CreateRenderCommandBuffer(ObjectNameBuilder("ModelIndirectUsesCmd"));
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
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功（模型数据缓冲已全部归还）");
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

    bool WaitProven(Queue &queue, const GpuSubmissionToken &token)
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

    Buffer *CreateDataBuffer(Fixture &f, const char *name)
    {
        return f.device->CreateBuffer(ObjectNameBuilder(name),
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                      kBytes, kBytes, nullptr,
                                      BufferAllocPolicy::CPUVisible);
    }

    // ── MI-1 参数门与状态门（Begin 之前，集合非 Recording）────────────────────
    void PhaseArgAndStateGate(Fixture &f, MaterialBatch &batch, Buffer *params)
    {
        ResourceUseSet &us = Uses(f);
        const ResourceUseSetState state = us.GetState();

        const FrameDiag null_cmd =
            PipelineMaterialRenderer::RecordModelIndirectUse(nullptr, params);
        Check(FrameSubmitStatus::Invalid == null_cmd.status, "单缓冲入口 cmd 为空必须 Invalid");
        Check(ReasonIs(null_cmd, "model-indirect-cmd-null"), "cmd 为空的 reason 必须点名 cmd");

        const FrameDiag null_owner = PipelineMaterialRenderer::RecordModelIndirectUse(
            f.cmd, static_cast<const BufferOwner *>(nullptr));
        Check(FrameSubmitStatus::Invalid == null_owner.status, "数据缓冲为空必须 Invalid");
        Check(ReasonIs(null_owner, "model-indirect-owner-null"), "数据缓冲为空的 reason 必须点名 owner");

        uint32_t refused = 7u;
        const FrameDiag agg_null_cmd =
            PipelineMaterialRenderer::RecordModelIndirectUses(nullptr, &batch, nullptr, &refused);
        Check(FrameSubmitStatus::Invalid == agg_null_cmd.status, "聚合入口 cmd 为空必须 Invalid");
        Check(ReasonIs(agg_null_cmd, "model-indirect-cmd-null"), "聚合入口也必须先验 cmd");
        Check(0u == refused, "参数门失败时不得把整批算成被拒条数");

        const FrameDiag agg_null_batch =
            PipelineMaterialRenderer::RecordModelIndirectUses(f.cmd, nullptr, nullptr, &refused);
        Check(FrameSubmitStatus::Invalid == agg_null_batch.status, "批为空必须 Invalid");
        Check(ReasonIs(agg_null_batch, "model-indirect-batch-null"), "批为空的 reason 必须点名 batch");

        const FrameDiag before_begin =
            PipelineMaterialRenderer::RecordModelIndirectUse(f.cmd, params);
        Check(FrameSubmitStatus::Rejected == before_begin.status, "Begin 之前登记必须 Rejected");
        Check(ReasonIs(before_begin, ResourceUseSetStateName(state)),
              "Begin 之前被拒的 reason 必须等于当前状态名");

        const FrameDiag agg_before_begin =
            PipelineMaterialRenderer::RecordModelIndirectUses(f.cmd, &batch, nullptr, &refused);
        Check(FrameSubmitStatus::Rejected == agg_before_begin.status, "Begin 之前聚合登记必须 Rejected");
        Check(ReasonIs(agg_before_begin, ResourceUseSetStateName(state)),
              "聚合被拒的 reason 必须等于当前状态名");
        Check(3u == refused, "非 Recording 时本批三条数据依赖必须逐条计为被拒");
        Check(0u == us.GetActiveUseCount(), "被拒登记不得占用用途槽");
    }

    // ── MI-2 聚合登记、同键去重、未登记资源不命中──────────────────────────────
    void PhaseRegisterAndDedupe(Fixture &f, MaterialBatch &batch, TransformAssignmentBuffer &tab,
                                Buffer *unregistered)
    {
        ResourceUseSet &us = Uses(f);

        Check(f.cmd->Begin(), "命令缓冲必须可开始录制");
        Check(ResourceUseSetState::Recording == us.GetState(), "Begin 后集合必须处于 Recording");
        Check(nullptr == tab.GetTransformDataBuffer(),
              "无 BufferManager 的 Transform 缓冲必须为空（本用例的缺省跳过前提）");

        const ResourceIdentity keys[3] =
        {
            batch.mesh_draw_params_buffer->GetResourceIdentity(),
            batch.l2w_index_buffer->GetResourceIdentity(),
            batch.material_data_index_rows_buffer->GetResourceIdentity()
        };
        for (const ResourceIdentity &key : keys)
            Check(IsUsableResourceIdentity(key), "模型数据缓冲必须携带结构有效的登记身份");

        uint32_t refused = 9u;
        const FrameDiag first =
            PipelineMaterialRenderer::RecordModelIndirectUses(f.cmd, &batch, &tab, &refused);
        Check(FrameSubmitStatus::Ok == first.status, "首次聚合登记必须 Ok");
        Check(0u == refused, "首次聚合登记不得有被拒条目");
        Check(3u == us.GetActiveUseCount(), "三类数据缓冲必须各占一个用途槽");

        for (const ResourceIdentity &key : keys)
        {
            ResourceUsage usage = ResourceUsage::Write;
            Check(QueryHit(f, key, usage), "按数据缓冲资源键必须查到用途");
            Check(ResourceUsage::Read == usage, "间接绘制对模型数据缓冲是读依赖");
        }

        // 同键 Read 去重：多流/多 pass 复用同一批时天然幂等，不得吃掉更多槽位。
        const FrameDiag second =
            PipelineMaterialRenderer::RecordModelIndirectUses(f.cmd, &batch, &tab, &refused);
        Check(second.Ok(), "重复聚合登记必须收敛到 Ok/Already");
        Check(0u == refused, "重复登记不得算作被拒");
        Check(3u == us.GetActiveUseCount(), "重复登记不得增加活跃用途数");

        ResourceUseSet::Use u{};
        const bool has_u = FindUse(f, keys[0], u);
        Check(has_u, "用途槽必须可按登记身份找回");
        Check(!has_u || u.reuse_count >= 1u, "重复登记必须累加复用计数");
        Check(!has_u || u.active, "Recording 期间的用途必须标记为活跃");

        ResourceUseSetReport rep{};
        us.GetReport(rep);
        Check(3u == rep.uses_acquired, "只应取得三个用途槽");
        Check(0u == rep.uses_rejected, "Recording 内不应有被拒登记");

        ResourceUsage dummy = ResourceUsage::Read;
        Check(!QueryHit(f, unregistered->GetResourceIdentity(), dummy),
              "未登记的数据缓冲资源键必须查不到用途");

        // 第四类（L2W 变换表）非空时走的是同一个单缓冲入口——这里单独钉住该入口的语义。
        const FrameDiag single = PipelineMaterialRenderer::RecordModelIndirectUse(f.cmd, unregistered);
        Check(FrameSubmitStatus::Ok == single.status, "单缓冲入口登记必须 Ok");
        Check(4u == us.GetActiveUseCount(), "第四块缓冲登记后活跃用途数必须为 4");
        ResourceUsage fourth = ResourceUsage::Write;
        Check(QueryHit(f, unregistered->GetResourceIdentity(), fourth), "第四块缓冲必须可按资源键查到");
        Check(ResourceUsage::Read == fourth, "单缓冲入口登记的也是读依赖");
    }

    void PhaseWriteCoverage(Fixture &f,MaterialBatch &batch,Buffer *other)
    {
        if(!Check(f.cmd->Begin(),"write coverage begins a fresh command"))
            return;
        const BufferOwner *owners[3]={batch.mesh_draw_params_buffer,batch.l2w_index_buffer,
                                      batch.material_data_index_rows_buffer};
        for(const BufferOwner *owner:owners)
            Check(f.cmd->RecordDispatchUse(owner->GetResourceIdentity(),ResourceUsage::Write).Ok(),
                  "compute output write is registered first");
        uint32_t refused=9u;
        Check(PipelineMaterialRenderer::RecordModelIndirectUses(f.cmd,&batch,nullptr,&refused).Ok()
                  && refused==0u,
              "draw reads reuse all existing compute writes without a conflict");
        Check(Uses(f).GetActiveUseCount()==3u,"read coverage does not allocate new uses");
        for(const BufferOwner *owner:owners)
        {
            ResourceUsage usage=ResourceUsage::Read;
            Check(QueryHit(f,owner->GetResourceIdentity(),usage) && usage==ResourceUsage::Write,
                  "draw consumption preserves the original write coverage");
        }

        ResourceIdentity stale=other->GetResourceIdentity();

        // 同槽位、下一代际：用真实构造入口得到「另一个代际」的身份（不得改字段拼出来）。
        ResourceHandle<BufferTag>::SlotRef next_slot;
        next_slot.index      = stale.Index();
        next_slot.generation = static_cast<uint64>(stale.Generation())+1ull;
        const ResourceIdentity other_generation =
            ResourceIdentity::Of(ResourceHandle<BufferTag>::Make(stale.HighWord(),next_slot));

        Check(IsUsableResourceIdentity(other_generation) && !SameResourceIdentity(other_generation,stale),
              "下一代际身份必须结构有效且与原代际不同");
        Check(f.cmd->RecordDispatchUse(other_generation,ResourceUsage::Write).Ok(),"register another generation");
        Check(PipelineMaterialRenderer::RecordModelIndirectUse(f.cmd,other).status==FrameSubmitStatus::Ok,
              "a different generation cannot cover this buffer read");
        ResourceUsage usage=ResourceUsage::Write;
        Check(QueryHit(f,other->GetResourceIdentity(),usage) && usage==ResourceUsage::Read,
              "the actual generation gets a separate read use");
        Check(f.cmd->End(),"write coverage ends");
        Check(PipelineMaterialRenderer::RecordModelIndirectUse(f.cmd,owners[0]).status
                  ==FrameSubmitStatus::Rejected,
              "existing write never bypasses the recording state gate");
        Check(f.cmd->ConfirmUseReset("write-coverage-test").Ok(),"unsubmitted write coverage resets");
    }

    // ── MI-3 缺省容忍：空数据指针跳过且不计失败────────────────────────────────
    void PhasePartialBatch(Fixture &f, Buffer *params)
    {
        ResourceUseSet &us = Uses(f);

        ShaderProgramPipelineKey key;
        MaterialBatch partial(key, f.device, nullptr);
        partial.mesh_draw_params_buffer = params;   // 其余三类为空

        const uint32_t before = us.GetActiveUseCount();
        uint32_t refused = 5u;
        const FrameDiag diag =
            PipelineMaterialRenderer::RecordModelIndirectUses(f.cmd, &partial, nullptr, &refused);
        Check(diag.Ok(), "只有一类数据的批必须登记成功");
        Check(0u == refused, "空数据指针必须跳过而不是计为被拒");
        Check(before == us.GetActiveUseCount(),
              "已登记过的同一块缓冲不得因换批而重复占槽");

        // 全空批：无读依赖可登记，必须 Ok 且不动用途集合。
        MaterialBatch empty(key, f.device, nullptr);
        const FrameDiag empty_diag =
            PipelineMaterialRenderer::RecordModelIndirectUses(f.cmd, &empty, nullptr, &refused);
        Check(empty_diag.Ok(), "全空批必须 Ok（没有读依赖可登记）");
        Check(0u == refused, "全空批不得有被拒条目");
        Check(before == us.GetActiveUseCount(), "全空批不得改动用途集合");
    }

    // ── MI-4 一轮完整闭环：登记 → GPU 读写 → 提交绑定 → 完成证明 → 收敛 → 读回比对 ──
    bool PhaseSubmitAndConverge(Fixture &f, MaterialBatch &batch, TransformAssignmentBuffer &tab,
                                Buffer *dst)
    {
        ResourceUseSet &us = Uses(f);
        Buffer *params = batch.mesh_draw_params_buffer;
        const ResourceIdentity key = params->GetResourceIdentity();

        if (ResourceUseSetState::Recording != us.GetState())
        {
            if (!Check(f.cmd->Begin(), "命令缓冲必须可开始录制"))
                return false;
        }

        uint32_t refused = 0;
        Check(PipelineMaterialRenderer::RecordModelIndirectUses(f.cmd, &batch, &tab, &refused).Ok(),
              "每轮聚合登记必须收敛到 Ok/Already");
        Check(0u == refused, "每轮登记不得有被拒条目");
        Check(3u == us.GetActiveUseCount(), "每轮活跃用途数必须回到 3");

        const VkCommandBuffer cb = VkCommandBuffer(*f.cmd);

        // GPU 侧写图案进参数表，再作为 copy 的**源**搬进 host-visible 读回缓冲。
        f.cmd->FillBuffer(params->GetBuffer(), 0, VK_WHOLE_SIZE, kMagic);
        TransferWriteBarrier(cb, params->GetBuffer());

        VkBufferCopy region{};
        region.srcOffset = 0;
        region.dstOffset = 0;
        region.size      = VkDeviceSize(kBytes);
        vkCmdCopyBuffer(cb, params->GetBuffer(), dst->GetBuffer(), 1, &region);

        if (!Check(f.cmd->End(), "命令缓冲必须可结束录制"))
            return false;

        const FrameDiag post_end =
            PipelineMaterialRenderer::RecordModelIndirectUses(f.cmd, &batch, &tab, &refused);
        Check(FrameSubmitStatus::Rejected == post_end.status, "End 之后登记必须 Rejected");
        Check(ReasonIs(post_end, ResourceUseSetStateName(us.GetState())),
              "End 之后被拒的 reason 必须等于当前状态名");
        Check(3u == refused, "End 之后三条依赖必须逐条计为被拒");

        const SubmitResult res = f.queue->SubmitDetailed(f.cmd, nullptr, 0, nullptr, 0);
        if (!Check(res.IsSubmitted(), "提交必须成功"))
            return false;
        if (!Check(res.token.IsValid(), "成功提交必须交出有效 token"))
            return false;

        ResourceUseSetReport bound{};
        us.GetReport(bound);
        Check(bound.submits_bound >= 1u, "提交成功后必须绑定至少一条提交记录");
        Check(bound.submits_live >= 1u, "在飞提交必须计入 submits_live");
        Check(3u == bound.uses_active, "在飞期间三条用途必须全部保活");

        ResourceUsage usage = ResourceUsage::Write;
        Check(QueryHit(f, key, usage), "在飞期间按资源键仍必须查到用途（不得提前释放）");

        if (!Check(WaitProven(*f.queue, res.token), "提交必须可证明完成"))
            return false;

        ResourceUseSetReport waited{};
        us.GetReport(waited);
        if (waited.submits_live >= 1u)
        {
            const FrameDiag rep = us.ReportCompletion(res.token.queue_instance,
                                                      res.token.submit_serial,
                                                      DependencyCompletion::Complete);
            Check(rep.Ok(), "完成证明回报必须被接受");
        }

        const FrameDiag bogus = us.ReportCompletion(res.token.queue_instance ^ 0x7FULL,
                                                   res.token.submit_serial + 9999ULL,
                                                   DependencyCompletion::Complete);
        Check(FrameSubmitStatus::Invalid == bogus.status, "未知提交身份的回报必须 Invalid");

        ResourceUseSetReport done{};
        us.GetReport(done);
        Check(done.submits_proven >= 1u, "已证明完成的提交必须计数");
        Check(0u == done.submits_live, "全部证明后不得有在飞提交");
        Check(3u == done.uses_active, "可重提交命令单元完成后三条用途必须保活");
        Check(ResourceUseSetState::Submitted == us.GetState(),
              "可重提交命令单元完成后仍是 Submitted（等待所有者确认）");

        const FrameDiag rst = f.cmd->ConfirmUseReset("bench-model-converge");
        Check(rst.Ok(), "所有者确认 reset 必须释放全部用途");

        ResourceUseSetReport reset{};
        us.GetReport(reset);
        Check(0u == reset.uses_active, "确认 reset 后不得残留活跃用途");
        Check(!QueryHit(f, key, usage), "确认 reset 后资源键不得再命中");
        Check(reset.Clean(), "本轮结束时报告必须 Clean");

        bool contents_ok = false;
        DeviceMemory *mem = dst->GetMemory();
        if (Check(mem != nullptr, "读回缓冲必须可取设备内存"))
        {
            uint32_t *mapped = static_cast<uint32_t *>(mem->Map(0, VkDeviceSize(kBytes)));
            if (Check(mapped != nullptr, "读回缓冲必须可映射"))
            {
                mem->InvalidateMapped();
                const uint32_t count = kBytes / sizeof(uint32_t);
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
        Check(contents_ok, "读回内容必须与 GPU 写入图案逐字一致（证明 GPU 真实读取了模型数据缓冲）");
        return contents_ok;
    }

    // ── MI-5 在飞未回报：旧用途保活、新登记被拒，补报后才收敛──────────────────
    void PhaseInFlightKeepsUses(Fixture &f, MaterialBatch &batch, TransformAssignmentBuffer &tab,
                                Buffer *dst)
    {
        ResourceUseSet &us = Uses(f);
        Buffer *params = batch.mesh_draw_params_buffer;
        const ResourceIdentity key = params->GetResourceIdentity();

        if (ResourceUseSetState::Recording != us.GetState())
        {
            if (!Check(f.cmd->Begin(), "命令缓冲必须可再次开始录制"))
                return;
        }

        uint32_t refused = 0;
        Check(PipelineMaterialRenderer::RecordModelIndirectUses(f.cmd, &batch, &tab, &refused).Ok(),
              "在飞用例的 Recording 登记必须成功");

        const VkCommandBuffer cb = VkCommandBuffer(*f.cmd);
        f.cmd->FillBuffer(params->GetBuffer(), 0, VK_WHOLE_SIZE, kMagic ^ 0x1u);
        TransferWriteBarrier(cb, params->GetBuffer());
        VkBufferCopy region{};
        region.size = VkDeviceSize(kBytes);
        vkCmdCopyBuffer(cb, params->GetBuffer(), dst->GetBuffer(), 1, &region);
        Check(f.cmd->End(), "命令缓冲必须可结束录制");

        const SubmitResult res = f.queue->SubmitDetailed(f.cmd, nullptr, 0, nullptr, 0);
        if (!Check(res.IsSubmitted(), "在飞用例提交必须成功"))
            return;

        ResourceUsage usage = ResourceUsage::Read;
        Check(QueryHit(f, key, usage), "未回报完成时用途必须保活");

        const FrameDiag busy =
            PipelineMaterialRenderer::RecordModelIndirectUses(f.cmd, &batch, &tab, &refused);
        Check(FrameSubmitStatus::Rejected == busy.status, "已提交未证明时登记必须 Rejected");
        Check(ReasonIs(busy, ResourceUseSetStateName(us.GetState())),
              "已提交被拒的 reason 必须等于当前状态名");
        Check(3u == refused, "已提交未证明时三条依赖必须逐条计为被拒");

        const FrameDiag early = f.cmd->ConfirmUseReset("bench-model-in-flight");
        Check(!early.Ok() && FrameSubmitStatus::Rejected == early.status,
              "在飞未证明时确认 reset 必须被拒");
        Check(ReasonIs(early, "in-flight-submission"),
              "在飞未证明时确认 reset 的 reason 必须是 in-flight-submission");
        ResourceUseSetReport held{};
        us.GetReport(held);
        Check(3u == held.uses_active && ResourceUseSetState::Submitted == us.GetState(),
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
        Check(3u == after.uses_active, "可重提交命令单元补报后用途仍须保活");
        Check(0u == after.submits_live, "补报后不得残留在飞提交");

        const FrameDiag rst = f.cmd->ConfirmUseReset("bench-model-in-flight-done");
        Check(rst.Ok(), "证明完成后确认 reset 必须成功");
        ResourceUseSetReport cleared{};
        us.GetReport(cleared);
        Check(0u == cleared.uses_active, "确认 reset 后不得残留活跃用途");
        Check(cleared.Clean(), "补报并确认 reset 后报告必须 Clean");
    }

    // ── MI-6 一次性命令单元：证明后自动释放并转 Retired────────────────────────
    bool PhaseOneShotConverge(Fixture &f, MaterialBatch &batch, TransformAssignmentBuffer &tab)
    {
        RenderCmdBuffer *one =
            f.device->CreateRenderCommandBuffer(ObjectNameBuilder("ModelIndirectOneShotCmd"));
        if (!Check(one != nullptr, "一次性命令单元必须可创建"))
            return false;

        one->SetUseResubmittable(false);
        ResourceUseSet   &us     = one->GetUseSet();
        Buffer     *params = batch.mesh_draw_params_buffer;
        const ResourceIdentity key    = params->GetResourceIdentity();
        bool              ok     = false;

        do
        {
            if (!Check(one->Begin(), "一次性命令单元必须可开始录制"))
                break;

            uint32_t refused = 0;
            if (!Check(PipelineMaterialRenderer::RecordModelIndirectUses(one, &batch, &tab, &refused).Ok(),
                       "一次性命令单元登记必须成功"))
                break;
            Check(0u == refused, "一次性命令单元登记不得有被拒条目");

            one->FillBuffer(params->GetBuffer(), 0, VK_WHOLE_SIZE, kMagic ^ 0x2u);
            TransferWriteBarrier(VkCommandBuffer(*one), params->GetBuffer());
            if (!Check(one->End(), "一次性命令单元必须可结束录制"))
                break;

            const SubmitResult res = f.queue->SubmitDetailed(one, nullptr, 0, nullptr, 0);
            if (!Check(res.IsSubmitted(), "一次性命令单元提交必须成功"))
                break;
            if (!Check(WaitProven(*f.queue, res.token), "一次性提交必须可证明完成"))
                break;

            ResourceUseSetReport live{};
            us.GetReport(live);
            Check(3u == live.uses_active, "证明前一次性命令单元的三条用途仍在飞");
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
    hgl::logger::InitLogger(OS_TEXT("TestModelIndirectUsesGPU"));

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        f.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    Buffer *params    = CreateDataBuffer(f, "ModelDrawParams");
    Buffer *l2w_index = CreateDataBuffer(f, "ModelL2WIndex");
    Buffer *data_rows = CreateDataBuffer(f, "ModelDataIndexRows");
    Buffer *extra     = CreateDataBuffer(f, "ModelUnregistered");
    Buffer *dst       = f.device->CreateBuffer(ObjectNameBuilder("ModelIndirectReadback"),
                                                     VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                     kBytes, kBytes, nullptr,
                                                     BufferAllocPolicy::Readback);

    if (!Check(params && l2w_index && data_rows && extra && dst,
               "模型数据缓冲与读回缓冲必须创建成功"))
    {
        if (dst)       BufferLifecycleAccess::Destroy(dst);
        if (extra)     BufferLifecycleAccess::Destroy(extra);
        if (data_rows) BufferLifecycleAccess::Destroy(data_rows);
        if (l2w_index) BufferLifecycleAccess::Destroy(l2w_index);
        if (params)    BufferLifecycleAccess::Destroy(params);
        f.Teardown();
        return 1;
    }

    Check(!SameResourceIdentity(params->GetResourceIdentity(), l2w_index->GetResourceIdentity()) &&
          !SameResourceIdentity(l2w_index->GetResourceIdentity(), data_rows->GetResourceIdentity()),
          "各数据缓冲的资源身份必须互不相同");

    // 生产同构的批对象：无 shader program ⇒ 不创建渲染器，只用作数据指针载体。
    ShaderProgramPipelineKey key;
    MaterialBatch batch(key, f.device, nullptr);
    batch.mesh_draw_params_buffer         = params;
    batch.l2w_index_buffer                = l2w_index;
    batch.material_data_index_rows_buffer = data_rows;

    // 无 BufferManager ⇒ L2W SSBO 为空，覆盖聚合入口的「缺省跳过」分支（见文件头诚实边界）。
    TransformAssignmentBuffer tab(nullptr, 2, 8, 8);

    PhaseArgAndStateGate(f, batch, params);
    PhaseRegisterAndDedupe(f, batch, tab, extra);
    PhasePartialBatch(f, params);

    // 后续相位按「每轮 3 条用途」计数 ⇒ 先把上面多登记的第四条与录制态收敛掉。
    Check(f.cmd->End(), "登记相位结束时命令缓冲必须可结束录制");
    Check(f.cmd->ConfirmUseReset("bench-model-setup-done").Ok(),
          "登记相位收尾必须确认 reset（只登记不提交的命令单元不得留残余用途）");
    Check(0u == Uses(f).GetActiveUseCount(), "登记相位收尾后不得残留活跃用途");

    for (int round = 1; round <= 3; ++round)
    {
        if (!Check(PhaseSubmitAndConverge(f, batch, tab, dst),
                   "每一轮：真实提交 + 完成证明 + GPU 读回必须闭环"))
            break;
        GLogInfo(u8"[rh6-model-indirect] 第 %d 轮 登记-提交-证明-读回 闭环通过", round);
    }

    PhaseInFlightKeepsUses(f, batch, tab, dst);
    PhaseWriteCoverage(f,batch,extra);

    if (!Check(PhaseOneShotConverge(f, batch, tab),
               "一次性命令单元：证明后必须自动释放用途并转 Retired"))
        GLogError(u8"[rh6-model-indirect] 一次性命令单元收敛未闭环");

    BufferLifecycleAccess::Destroy(dst);
    BufferLifecycleAccess::Destroy(extra);
    BufferLifecycleAccess::Destroy(data_rows);
    BufferLifecycleAccess::Destroy(l2w_index);
    BufferLifecycleAccess::Destroy(params);

    f.Teardown();
    Check(0u == f.validation_errors, "全程不得出现 Vulkan validation 错误");

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestModelIndirectUsesGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestModelIndirectUsesGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
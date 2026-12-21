/**
 * rh6-compute：compute dispatch 的资源用途登记 + 提交完成收敛（真机验收）。
 *
 * 本用例证明什么：
 *   1. `RecordComputeUse` 的参数门/状态门 fail-closed：cmd/owner 为空、句柄入口缺
 *      BufferManager、集合不在 Recording ⇒ 如实 Invalid/Rejected，reason 指名原因
 *      （非 Recording 时 reason 就是当前状态名），且不占用用途槽；
 *   2. Recording 内登记进的是**命令单元自带的 ResourceUseSet**：按资源键可查、
 *      读写用途各自成立、同键去重返回 Already 并累加复用计数、未登记键不命中；
 *   3. 真机 compute 命令缓冲上「登记 → GPU 真的读写 → End → 提交 → 队列证明 →
 *      `SettleComputeSubmission` 收敛 → 读回比对」多轮闭环成立（槽位复用语义）；
 *   4. `SettleComputeSubmission` 的边界：在飞不伪造完成、凭据缺失如实报错、
 *      身份不符（另一条队列 wrapper / 另一世代）一律 Rejected 且保留凭据；
 *   5. 一次性命令单元（SetUseResubmittable(false)）证明后自动收敛并转 Retired；
 *      可重提交命令单元证明后**保活**，直到所有者确认 reset。
 *   6. 稀疏槽位跨过历史记录回收后仍可收敛；伪造槽位不能借已证明水位放行。
 *
 * 本用例不证明什么（诚实边界）：
 *   * 不执行 `vkCmdDispatch` 本身——那需要完整 bindless compute 管线（descriptor
 *     buffer + BDA 布局 + GLSL 编译），属 GPUModelChessboardStress 等既有真机用例的
 *     覆盖范围。本节点验收对象是「compute 资源作为用途进入命令单元、并随提交证据
 *     收敛」，GPU 侧读写用 fill + copy 在同一 compute 命令缓冲上真实执行并读回比对；
 *   * `BufferHandle → BufferManager::BorrowDeviceBuffer` 一段未在真机覆盖
 *     （BufferManager 构造函数 private 且仅 friend GraphModuleManager，台架取不到
 *     真实例），由句柄入口参数门 + 两层入口共享同一身份实现 + BO 源码钉代偿；
 *   * `GPUCullSystem` 三个 dispatch 站点的接线由 TestBufferHandleLifecycle 源码钉核对。
 *
 * 无 Vulkan 设备/无窗口时自行跳过并返回 0。
 */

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
#include <hgl/render/vulkan/buffer/DeviceMemory.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/core/BufferLifecycleBook.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/render/vulkan/buffer/IndirectCommandBuffer.h>
#include <hgl/ecs/support/cull/CullComputeUse.h>
#include <hgl/ecs/support/cull/GPUCullSystem.h>
#include <hgl/ecs/support/cull/ClusterLodSelection.h>
#include <hgl/ecs/support/cull/PartHistoryVisibilityBuffer.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/Smart.h>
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

namespace hgl::scene
{
    struct BufferManagerTestAccess
    {
        static BufferManager *Create(GraphicsContext *gc) { return new BufferManager(gc); }
        static void Destroy(BufferManager *manager) { delete manager; }
    };
}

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

    // R1-G：录制期 CPU 状态的三态收敛（无需设备的纯状态检查）。
    void PhaseCullCpuSubmissionStateContract()
    {
        {
            hgl::ecs::GPUCullSystem cull;
            Check(!cull.IsCullCpuStateFrozen() && !cull.IsModelBatchHistoryFrozen(),
                  "R1-G 初始 cull CPU 状态不得冻结");
            cull.NotifyMainCullSubmitStatus(::hgl::render::vulkan::SyncSubmitStatus::Submitted);
            Check(!cull.IsCullCpuStateFrozen() && !cull.IsModelBatchHistoryFrozen(),
                  "R1-G 提交成功回调不得冻结状态");
            cull.NotifyMainCullSubmitStatus(::hgl::render::vulkan::SyncSubmitStatus::Unknown);
            Check(cull.IsCullCpuStateFrozen() && cull.IsModelBatchHistoryFrozen(),
                  "R1-G 未知提交必须冻结 cull/历史 CPU 状态");
            cull.NotifyMainCullSubmitted(false);
            Check(cull.IsCullCpuStateFrozen() && cull.IsModelBatchHistoryFrozen(),
                  "R1-G 冻结后的迟到/重复回调不得解冻或回滚");
        }
        {
            hgl::ecs::ClusterLodSelection selection;
            selection.CommitSubmission(::hgl::render::vulkan::SyncSubmitStatus::NotSubmitted);
            Check(!selection.IsFrozen(), "R1-G ClusterLOD 确定未提交可重录且不冻结");
            selection.CommitSubmission(::hgl::render::vulkan::SyncSubmitStatus::Submitted);
            Check(!selection.IsFrozen(), "R1-G ClusterLOD 提交成功不冻结");
            selection.CommitSubmission(::hgl::render::vulkan::SyncSubmitStatus::Unknown);
            Check(selection.IsFrozen() && !selection.Prepare(nullptr, 0u, false),
                  "R1-G ClusterLOD 未知提交冻结并拒绝下次复用");
        }
        {
            hgl::ecs::PartHistoryVisibilityBuffer history;
            (void)history.CommitFrameStatus(::hgl::render::vulkan::SyncSubmitStatus::NotSubmitted);
            Check(!history.IsFrozen(), "R1-G PartHistory 确定未提交可重录且不冻结");
            Check(history.CommitFrameStatus(::hgl::render::vulkan::SyncSubmitStatus::Submitted) && !history.IsFrozen(),
                  "R1-G PartHistory 提交成功保持可用");
            Check(history.CommitFrameStatus(::hgl::render::vulkan::SyncSubmitStatus::Unknown) && history.IsFrozen(),
                  "R1-G PartHistory 未知提交必须冻结");
            Check(!history.RecordClearWriteBuffer(nullptr) && !history.MarkWriteContentsProduced(),
                  "R1-G 冻结后的 PartHistory 必须拒绝清除/发布");
        }
    }

    constexpr uint32_t kBytes = 256u;
    constexpr uint32_t kMagic = 0x5A17C0DEu;

    struct Fixture
    {
        Window *win = nullptr;
        Instance *inst = nullptr;
        Device *device = nullptr;
        Queue *queue = nullptr;
        ComputeCmdBuffer *cmd = nullptr;
        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestComputeUsesGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut();
            inst = CreateInstance(U8_TEXT("TestComputeUsesGPU"), validation, &cili);
            if (!inst)
            {
                delete validation; // 创建失败时实例不接管所有权
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            queue = device->CreateQueue(ObjectNameBuilder("ComputeUsesQueue"), 4);
            cmd = device->CreateComputeCommandBuffer(ObjectNameBuilder("ComputeUsesCmd"));

            return queue != nullptr && cmd != nullptr;
        }

        void Teardown()
        {
            SubmissionFaults::Clear();

            if (device)
            {
                RunRawQueueOp(device->GetSubmissionTracker(), device->GetGraphicsQueue(),
                              [this] { return device->WaitIdleResult(); });
            }

            if (cmd) { delete cmd; cmd = nullptr; }
            if (queue) { delete queue; queue = nullptr; }

            if (device)
            {
                const auto report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终结成功");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[FAIL] 设备关闭报告：%s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }

            if (validation)
                validation_errors = validation->TotalErrors(); // 销毁实例前取快照

            if (inst) { delete inst; inst = nullptr; }
            if (win) { delete win; win = nullptr; }
        }
    };

    bool WaitProven(Queue &queue, const GpuSubmissionToken &token)
    {
        for (int i = 0; i < 500; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.01);
        }
        return false;
    }

    ResourceUseSet &Uses(Fixture &f) { return f.cmd->GetUseSet(); }

    bool QueryHit(Fixture &f, const ResourceIdentity &key, ResourceUsage &usage)
    {
        uint32_t closure = 0u;
        return Uses(f).QueryUse(key, usage, closure);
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

    void TransferWriteBarrier(VkCommandBuffer cb, VkBuffer buffer)
    {
        VkBufferMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.buffer = buffer;
        barrier.offset = 0;
        barrier.size = VK_WHOLE_SIZE;

        vkCmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 1, &barrier, 0, nullptr);
    }

    // R0-B：真实受管 IndirectMeshTaskBuffer 经生产句柄入口登记；旧机制下必须失败。
    struct ManagedBufferFixture
    {
        BufferSlotMap slots;
        DeferredRetirementQueue retirement;
        BufferRetireRing ring;
        ResourceDependencyGraph graph;
        BufferLifecycleBook book;
        BufferManager *manager = nullptr;

        ManagedBufferFixture() : ring(slots, retirement, false) {}

        ~ManagedBufferFixture()
        {
            if (manager)
                BufferManagerTestAccess::Destroy(manager);
            manager = nullptr;
        }

        bool Init(Device *device)
        {
            const DeviceRuntimeState *attr = device ? device->GetDevAttr() : nullptr;
            const uint64_t generation = attr ? attr->device_generation : 0u;
            if (generation == 0u)
                return false;

            const uint64_t domain = GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::Device(ResourceKind::Buffer, 0x53B00001u, generation));
            if (domain == 0u || !slots.BindDomain(domain) || !slots.BindDeviceGeneration(generation))
                return false;
            if (!book.Bind(graph, domain))
                return false;

            manager = BufferManagerTestAccess::Create(nullptr);
            if (!manager)
                return false;

            manager->SetBufferSlots(&slots);
            manager->SetBufferRetireRing(&ring);
            manager->SetBufferLifecycle(&book);
            return true;
        }
    };

    void PhaseR0RealManagedIndirect(Fixture &f)
    {
        ManagedBufferFixture mf;
        if (!Check(mf.Init(f.device), "R0-B 真实 BufferManager 夹具必须可初始化"))
            return;

        IndirectMeshTaskBuffer *indirect =
            f.device->CreateIndirectMeshTaskBuffer(2u, ObjectNameBuilder("R0B.IndirectMeshTask"));
        if (!Check(indirect != nullptr, "R0-B IndirectMeshTaskBuffer 必须创建成功"))
            return;

        const BufferHandle ih = mf.manager->RegisterDeviceBuffer(indirect);
        if (!Check(ih.IsValid(), "R0-B Indirect 缓冲必须经 BufferManager 受管登记"))
        {
            BufferLifecycleAccess::Destroy(indirect);
            return;
        }

        const ::hgl::render::vulkan::BufferBorrow expected = mf.manager->BorrowIndirectBuffer(ih);
        Check(expected.IsValid(), "R0-B 正向借用必须接受 Indirect 缓冲");
        const ResourceIdentity indirect_key = expected.IsValid() ? expected->GetResourceIdentity() : ResourceIdentity();
        Check(IsUsableResourceIdentity(indirect_key), "R0-B 身份必须由当次有效借用解析");

        Buffer *general = f.device->CreateBuffer(ObjectNameBuilder("R0B.General"),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, nullptr, BufferAllocPolicy::CPUVisible);
        const BufferHandle gh = general ? mf.manager->RegisterDeviceBuffer(general) : BufferHandle();
        if (!Check(gh.IsValid(), "R0-B General 缓冲必须经 BufferManager 受管登记"))
        {
            if (general) BufferLifecycleAccess::Destroy(general);
            BufferLifecycleAccess::Destroy(indirect);
            return;
        }

        Check(f.cmd->Begin(), "R0-B 命令缓冲必须可开始录制");
        ResourceUseSet &us = Uses(f);

        const FrameDiag general_diag = ecs::RequireComputeUse(f.cmd, mf.manager, gh, ResourceUsage::Write);
        Check(general_diag.Ok(), "R0-B General 正对照必须登记成功");
        Check(us.GetActiveUseCount() >= 1u, "R0-B General 正对照必须占有用途槽");

        // 旧 General 入口必须拒绝 Indirect，且按受管载荷类型如实细分原因。
        const FrameDiag wrong_entry = ecs::RecordComputeUse(f.cmd, mf.manager, ih, ResourceUsage::Write);
        Check(FrameSubmitStatus::Invalid == wrong_entry.status
                  && ReasonIs(wrong_entry, "compute-use-buffer-kind-mismatch"),
              "R0-B General 入口必须拒绝 Indirect 并报 kind-mismatch");
        Check(1u == us.GetActiveUseCount(), "R0-B 被拒错误入口不得占用用途槽");

        ComputeCmdBuffer *neg_cmd =
            f.device->CreateComputeCommandBuffer(ObjectNameBuilder("R0B.NegativeCmd"));
        if (!Check(neg_cmd != nullptr, "R0-B 必需失败反例命令缓冲必须创建成功"))
        {
            if (general) BufferLifecycleAccess::Destroy(general);
            BufferLifecycleAccess::Destroy(indirect);
            return;
        }

        const FrameDiag reverse_mismatch = ecs::RequireComputeIndirectUse(
            neg_cmd, mf.manager, gh, ResourceUsage::Write);
        Check(FrameSubmitStatus::Invalid == reverse_mismatch.status
                  && ReasonIs(reverse_mismatch, "compute-use-buffer-kind-mismatch"),
              "R0-B Indirect 入口必须拒绝 General 并报 kind-mismatch");

        const FrameDiag required_missing = ecs::RequireComputeIndirectUse(
            neg_cmd, mf.manager, BufferHandle(), ResourceUsage::Write);
        Check(FrameSubmitStatus::Invalid == required_missing.status
                  && ReasonIs(required_missing, "compute-use-required-missing"),
              "R0-B 必需入口的空句柄必须报 required-missing");

        const FrameDiag optional_empty = ecs::RecordComputeIndirectUse(
            f.cmd, mf.manager, BufferHandle(), ResourceUsage::Read);
        Check(optional_empty.Ok() && ReasonIs(optional_empty, "compute-use-handle-empty"),
              "R0-B 明确可选的空句柄保持 Ok/handle-empty");

        const FrameDiag null_manager = ecs::RequireComputeIndirectUse(
            neg_cmd, nullptr, ih, ResourceUsage::Write);
        Check(FrameSubmitStatus::Invalid == null_manager.status
                  && ReasonIs(null_manager, "compute-use-buffer-manager-null"),
              "R0-B 必需入口缺 manager 必须报 manager-null");

        const BufferHandle stale = BufferHandle::Make(ih.Domain(), BufferHandle::SlotRef{ih.Index(), uint64_t(ih.Generation()) + 1u});
        const FrameDiag stale_diag = ecs::RequireComputeIndirectUse(
            neg_cmd, mf.manager, stale, ResourceUsage::Write);
        Check(FrameSubmitStatus::Invalid == stale_diag.status
                  && ReasonIs(stale_diag, "compute-use-buffer-borrow-failed"),
              "R0-B 失效代际必须被拒绝且不得占槽");
        delete neg_cmd;
        Check(1u == us.GetActiveUseCount(), "R0-B 类型/缺失/失效反例均不得新增用途槽");

        const FrameDiag indirect_diag = ecs::RequireComputeIndirectUse(f.cmd, mf.manager, ih, ResourceUsage::Write);
        Check(indirect_diag.Ok(), "R0-B 真实受管 IndirectMeshTaskBuffer 必须登记成功");
        Check(2u == us.GetActiveUseCount(), "R0-B Indirect 必须独立占用一个用途槽");

        ::hgl::render::vulkan::UseSetUseEvidence ev;
        if (IsUsableResourceIdentity(indirect_key))
        {
            us.QueryUseEvidence(indirect_key, ev);
            Check(ev.present, "R0-B Indirect 完整身份必须出现在用途证据中");
        }

        Check(f.cmd->End(), "R0-B 相位录制必须可结束");
        Check(f.cmd->ConfirmUseReset("r0b-managed-indirect").Ok(), "R0-B 用途必须可由所有者确认 reset");

        // R1-D：首项必需失败、已有槽中途失败、混批与裸句柄提交都必须在驱动前被拒。
        ComputeCmdBuffer *poison_cmd =
            f.device->CreateComputeCommandBuffer(ObjectNameBuilder("R1D.PoisonCmd"));
        ComputeCmdBuffer *good_cmd =
            f.device->CreateComputeCommandBuffer(ObjectNameBuilder("R1D.GoodCmd"));
        ComputeCmdBuffer *bad_cmd =
            f.device->CreateComputeCommandBuffer(ObjectNameBuilder("R1D.BadCmd"));
        if (Check(poison_cmd && good_cmd && bad_cmd, "R1-D 测试命令缓冲必须创建成功"))
        {
            const uint64_t submits_before = f.queue->GetSubmitCount();
            ResourceUseSet &pu = poison_cmd->GetUseSet();

            Check(poison_cmd->Begin(), "R1-D 首项失败命令缓冲必须可开始录制");
            const FrameDiag missing = ecs::RequireComputeUse(poison_cmd, mf.manager, BufferHandle(), ResourceUsage::Write);
            Check(FrameSubmitStatus::Invalid == missing.status
                      && ReasonIs(missing, "compute-use-required-missing"),
                  "R1-D 首项必需失败返回 required-missing");
            Check(pu.IsUsePoisoned(), "R1-D 首项必需失败必须毒化录制");
            Check(0u == pu.GetActiveUseCount(), "R1-D 首项失败时零用途槽");
            Check(!poison_cmd->End(), "R1-D 毒化录制 End 必须返回失败");
            Check(ResourceUseSetState::Recording == pu.GetState(), "R1-D 毒化 End 不得发布 Recorded");

            const SubmitResult rejected = f.queue->SubmitDetailed(poison_cmd, nullptr, 0, nullptr, 0);
            Check(!rejected.IsSubmitted() && rejected.IsDeterministicNotSubmitted()
                      && ReasonIs(FrameDiag{FrameSubmitStatus::Rejected,rejected.reason,0}, "recording-poisoned"),
                  "R1-D 忽略 End 返回值仍不得提交");
            Check(f.queue->GetSubmitCount() == submits_before, "R1-D 被拒提交不得触碰驱动");

            const VkCommandBuffer poison_raw = VkCommandBuffer(*poison_cmd);
            const SubmitResult raw_rejected = f.queue->SubmitDetailed(&poison_raw, 1, nullptr, 0, nullptr, 0);
            Check(!raw_rejected.IsSubmitted() && ReasonIs(FrameDiag{FrameSubmitStatus::Rejected,raw_rejected.reason,0}, "recording-poisoned"),
                  "R1-D 裸 VkCommandBuffer 入口不得绕过录制失效门");
            Check(f.queue->GetSubmitCount() == submits_before, "R1-D 裸句柄被拒同样零驱动");

            Check(poison_cmd->RequestUseDiscard("r1d-first-poison").Ok()
                      && poison_cmd->ConfirmUseDiscard("r1d-first-poison").Ok(),
                  "R1-D 首项失败录制必须可按所有者丢弃协议收口");
            Check(0u == pu.GetActiveUseCount(), "R1-D 确认丢弃后零残留用途");

            Check(poison_cmd->Begin(), "R1-D 丢弃后合法新录制必须可重新 Begin");
            Check(!pu.IsUsePoisoned(), "R1-D 合法新录制必须清除失效状态");
            Check(ecs::RequireComputeUse(poison_cmd, mf.manager, gh, ResourceUsage::Write).Ok(),
                  "R1-D 新录制必需用途可正常登记");
            Check(1u == pu.GetActiveUseCount(), "R1-D 新录制持有一份用途");
            Check(poison_cmd->End(), "R1-D 合法重录必须可正常结束");
            Check(poison_cmd->ConfirmUseReset("r1d-recovered").Ok(), "R1-D 合法重录可收口");
            Check(0u == pu.GetActiveUseCount(), "R1-D 合法重录收口后零残留");

            Check(poison_cmd->Begin(), "R1-D 中途失败形态重新 Begin");
            Check(ecs::RequireComputeUse(poison_cmd, mf.manager, gh, ResourceUsage::Write).Ok(),
                  "R1-D 中途失败：先登记已有用途");
            Check(1u == pu.GetActiveUseCount(), "R1-D 中途失败：已有 1 槽");
            const FrameDiag mid_fail = ecs::RequireComputeUse(poison_cmd, mf.manager, BufferHandle(), ResourceUsage::Write);
            Check(FrameSubmitStatus::Invalid == mid_fail.status && pu.IsUsePoisoned(),
                  "R1-D 中途必需失败必须毒化且保留已有持有");
            Check(1u == pu.GetActiveUseCount(), "R1-D 中途失败不得抹掉已有用途");
            const ::hgl::render::vulkan::BufferBorrow gh_borrow = mf.manager->BorrowDeviceBuffer(gh);
            ::hgl::render::vulkan::UseSetUseEvidence mid_ev{};
            pu.QueryUseEvidence(gh_borrow.Get()->GetResourceIdentity(), mid_ev);
            Check(gh_borrow.IsValid() && mid_ev.present, "R1-D 中途失败后原持有仍可查证");
            Check(!poison_cmd->End(), "R1-D 中途失败 End 同样返回失败");
            const SubmitResult mid_rejected = f.queue->SubmitDetailed(poison_cmd, nullptr, 0, nullptr, 0);
            Check(!mid_rejected.IsSubmitted() && ReasonIs(FrameDiag{FrameSubmitStatus::Rejected,mid_rejected.reason,0}, "recording-poisoned"),
                  "R1-D 中途失败不得提交半套结果");
            Check(f.queue->GetSubmitCount() == submits_before, "R1-D 中途失败零驱动提交");
            Check(poison_cmd->RequestUseDiscard("r1d-mid-cleanup").Ok()
                      && poison_cmd->ConfirmUseDiscard("r1d-mid-cleanup").Ok()
                      && 0u == pu.GetActiveUseCount(),
                  "R1-D 中途失败确认丢弃后才释放旧持有");

            // 混批：一条正常空录制 + 一条毒化录制，整批 NotSubmitted，正常一条也不得提交。
            Check(good_cmd->Begin(), "R1-D 正常空录制 Begin");
            Check(bad_cmd->Begin(), "R1-D 混批坏录制 Begin");
            Check(ecs::RequireComputeUse(bad_cmd, mf.manager, BufferHandle(), ResourceUsage::Write).status
                      == FrameSubmitStatus::Invalid, "R1-D 混批坏录制必需失败");
            CommandBuffer *batch[2]={good_cmd,bad_cmd};
            const SubmitResult batch_result = f.queue->SubmitDetailed(batch, 2, nullptr, 0, nullptr, 0);
            Check(!batch_result.IsSubmitted() && batch_result.IsDeterministicNotSubmitted()
                      && ReasonIs(FrameDiag{FrameSubmitStatus::Rejected,batch_result.reason,0}, "recording-poisoned"),
                  "R1-D 好坏混批必须整批拒绝");
            Check(f.queue->GetSubmitCount() == submits_before, "R1-D 混批拒绝零驱动调用");
            Check(ResourceUseSetState::Recording == good_cmd->GetUseSet().GetState(),
                  "R1-D 混批中被拒的正常命令仍保持 Recording");

            Check(good_cmd->End(), "R1-D 正常空录制仍可结束");
            Check(good_cmd->ConfirmUseReset("r1d-good-cleanup").Ok(), "R1-D 正常空录制可收口");
            Check(bad_cmd->RequestUseDiscard("r1d-bad-cleanup").Ok()
                      && bad_cmd->ConfirmUseDiscard("r1d-bad-cleanup").Ok(), "R1-D 混批坏录制可丢弃");
        }
        delete bad_cmd;
        delete good_cmd;
        delete poison_cmd;

        ::hgl::render::vulkan::DeviceRuntimeLease lifetime(f.device->GetDevAttr());
        const ::hgl::render::vulkan::ResourceUseIndex *device_index = us.GetUseIndex();
        if (device_index && IsUsableResourceIdentity(indirect_key))
        {
            ::hgl::render::vulkan::UseIndexReport report{};
            const ::hgl::render::vulkan::UseIndexVerdict verdict = device_index->Query(indirect_key, report);
            Check(verdict != ::hgl::render::vulkan::UseIndexVerdict::Pending, "R0-B 设备索引不得记录失效的 Indirect 用途");
        }

        Check(f.device->WaitIdleResult() == VK_SUCCESS, "R0-B 清理前设备必须可等待空闲");
        BufferLifecycleAccess::Destroy(indirect);
        BufferLifecycleAccess::Destroy(general);
    }

    // ── CU-1 参数门与状态门（Begin 之前，集合非 Recording）────────────────────
    void PhaseArgAndStateGate(Fixture &f, const BufferOwner *ssbo)
    {
        ResourceUseSet &us = Uses(f);
        const ResourceUseSetState state = us.GetState();

        const FrameDiag null_cmd = ecs::RecordComputeUse(nullptr, ssbo, ResourceUsage::Write);
        Check(FrameSubmitStatus::Invalid == null_cmd.status, "cmd 为空必须 Invalid");
        Check(ReasonIs(null_cmd, "compute-use-cmd-null"), "cmd 为空的 reason 必须点名 cmd");

        const FrameDiag null_owner =
            ecs::RecordComputeUse(f.cmd, static_cast<const BufferOwner *>(nullptr), ResourceUsage::Write);
        Check(FrameSubmitStatus::Invalid == null_owner.status, "owner 为空必须 Invalid");
        Check(ReasonIs(null_owner, "compute-use-owner-null"), "owner 为空的 reason 必须点名 owner");

        // 句柄入口：未创建的句柄是「本帧该用途不存在」的正常形态，静默 Ok。
        const FrameDiag empty_handle = ecs::RecordComputeUse(
            f.cmd, static_cast<BufferManager *>(nullptr), BufferHandle(), ResourceUsage::Read);
        Check(FrameSubmitStatus::Ok == empty_handle.status, "空句柄必须 Ok（可选缓冲静默跳过）");
        Check(ReasonIs(empty_handle, "compute-use-handle-empty"), "空句柄 reason 必须是 handle-empty");

        const FrameDiag null_cmd_handle = ecs::RecordComputeUse(
            nullptr, static_cast<BufferManager *>(nullptr), BufferHandle(), ResourceUsage::Read);
        Check(ReasonIs(null_cmd_handle, "compute-use-cmd-null"), "句柄入口也必须先验 cmd");

        // Begin 之前 ⇒ 非 Recording ⇒ Rejected，reason 如实为当前状态名。
        const FrameDiag before_begin = ecs::RecordComputeUse(f.cmd, ssbo, ResourceUsage::Write);
        Check(FrameSubmitStatus::Rejected == before_begin.status, "Begin 之前登记必须 Rejected");
        Check(ReasonIs(before_begin, ResourceUseSetStateName(state)),
              "Begin 之前被拒的 reason 必须等于当前状态名");
        Check(0u == us.GetActiveUseCount(), "被拒登记不得占用用途槽");

        // 收敛入口的参数门：缺 cmd / 缺队列都不得动凭据，也不得伪造完成。
        GpuSubmissionToken token;
        const FrameDiag settle_null_cmd = ecs::SettleComputeSubmission(nullptr, f.queue, token, false);
        Check(FrameSubmitStatus::Invalid == settle_null_cmd.status, "settle 缺 cmd 必须 Invalid");
        Check(ReasonIs(settle_null_cmd, "settle-cmd-null"), "settle 缺 cmd 的 reason 必须点名 cmd");

        const FrameDiag settle_null_queue = ecs::SettleComputeSubmission(f.cmd, nullptr, token, false);
        Check(FrameSubmitStatus::Invalid == settle_null_queue.status, "settle 缺队列必须 Invalid");
        Check(ReasonIs(settle_null_queue, "settle-queue-null"), "settle 缺队列的 reason 必须点名 queue");

        // 无凭据且无用途 ⇒ 幂等空操作（生产 Shutdown 对未提交槽位就是这个形态）。
        const FrameDiag settle_nothing = ecs::SettleComputeSubmission(f.cmd, f.queue, token, false);
        Check(FrameSubmitStatus::Ok == settle_nothing.status, "无凭据无用途必须 Ok");
        Check(ReasonIs(settle_nothing, "settle-nothing"), "空收敛的 reason 必须是 settle-nothing");
    }

    // ── CU-2 Recording 登记、读写用途、同键去重 ───────────────────────────────
    void PhaseRegisterAndDedupe(Fixture &f, const BufferOwner *ssbo, const BufferOwner *other)
    {
        ResourceUseSet &us = Uses(f);

        Check(f.cmd->Begin(), "compute 命令缓冲必须可开始录制");
        Check(ResourceUseSetState::Recording == us.GetState(), "Begin 后集合必须处于 Recording");

        const ResourceIdentity key = ssbo->GetResourceIdentity();
        Check(IsUsableResourceIdentity(key), "缓冲必须携带结构有效的登记身份");

        const FrameDiag first = ecs::RecordComputeUse(f.cmd, ssbo, ResourceUsage::Write);
        Check(FrameSubmitStatus::Ok == first.status, "首次登记写用途必须 Ok");
        Check(1u == us.GetActiveUseCount(), "首次登记后活跃用途数必须为 1");

        ResourceUsage usage = ResourceUsage::Read;
        Check(QueryHit(f, key, usage), "按资源键必须查到用途");
        Check(ResourceUsage::Write == usage, "dispatch 输出缓冲登记的是写用途");

        // R1：同一录制一身份只取一份持有；重复登记合并访问掩码并返回 Already。
        const FrameDiag second = ecs::RecordComputeUse(f.cmd, ssbo, ResourceUsage::Write);
        Check(FrameSubmitStatus::Already == second.status && ReasonIs(second,"hold-reused"),
              "同键重复写用途必须 Already/hold-reused");
        Check(1u == us.GetActiveUseCount(), "重复写不得增加活跃用途数");

        // HZB 形态：同一块缓冲既写目标 mip 又读上级 mip，合并为一个访问掩码。
        const FrameDiag read_same = ecs::RecordComputeUse(f.cmd, ssbo, ResourceUsage::Read);
        Check(FrameSubmitStatus::Already == read_same.status && ReasonIs(read_same,"hold-reused"),
              "写后再登记读必须 Already/hold-reused");
        Check(1u == us.GetActiveUseCount(), "写读合并不得额外占槽");

        ResourceUseSet::Use w{};
        const bool has_w = FindUse(f, key, w);
        Check(has_w, "用途槽必须可按登记身份找回");
        Check(!has_w || ResourceUsage::Write == w.usage, "槽内保留最强用途 Write");
        Check(!has_w || (w.access_mask & 0x3u) == 0x3u, "写读合并后访问掩码必须同时含 Read/Write");

        // 另一块缓冲独立成槽（输入表与输出表不得互相顶替）。
        const FrameDiag other_read = ecs::RecordComputeUse(f.cmd, other, ResourceUsage::Read);
        Check(FrameSubmitStatus::Ok == other_read.status, "另一块缓冲的读用途必须独立登记");
        Check(2u == us.GetActiveUseCount(), "两块缓冲必须各占一个用途槽");

        ResourceUsage other_usage = ResourceUsage::Write;
        Check(QueryHit(f, other->GetResourceIdentity(), other_usage), "第二块缓冲必须可按自己的键查到");
        Check(ResourceUsage::Read == other_usage, "第二块缓冲登记的是读用途");

        // 读用途可共享：同键重复读登记 ⇒ Already + 复用计数累加（多张输入表读同一块的形态）。
        const FrameDiag other_again = ecs::RecordComputeUse(f.cmd, other, ResourceUsage::Read);
        Check(FrameSubmitStatus::Already == other_again.status, "同键重复读登记必须 Already");
        Check(ReasonIs(other_again, "read-reused"), "读复用的 reason 必须是 read-reused");
        Check(2u == us.GetActiveUseCount(), "读复用不得增加活跃用途数");

        ResourceUseSet::Use r{};
        Check(FindUse(f, other->GetResourceIdentity(), r) && r.reuse_count >= 1u, "读复用必须累加复用计数");

        // 未登记的键不得命中。
        ResourceUsage probe = ResourceUsage::Read;
        const ResourceIdentity absent = ResourceIdentity::Of(ResourceHandle<BufferTag>::Make(0xABCDull,ResourceHandle<BufferTag>::SlotRef{0x123u,1u}));
        uint32_t closure = 0u;
        Check(!us.QueryUse(absent, probe, closure), "未登记的资源键不得命中");

        // 本相位只验登记语义（不提交），收尾按「结束录制 → 所有者确认 reset」交还干净状态。
        Check(f.cmd->End(), "登记相位收尾必须可结束录制");
        Check(f.cmd->ConfirmUseReset("compute-dedupe").Ok(), "登记相位收尾必须可确认 reset");
        Check(0u == us.GetActiveUseCount(), "登记相位收尾后不得残留用途");
    }

    // ── CU-3 一轮完整闭环：登记 → GPU 读写 → 提交 → 证明 → 收敛 → 读回比对 ────
    bool PhaseSubmitAndSettle(Fixture &f, Buffer *ssbo, Buffer *dst)
    {
        ResourceUseSet &us = Uses(f);
        const ResourceIdentity key = ssbo->GetResourceIdentity();

        if (ResourceUseSetState::Recording != us.GetState())
        {
            if (!Check(f.cmd->Begin(), "槽位复用：命令缓冲必须可重新开始录制"))
                return false;
        }

        const FrameDiag rec = ecs::RecordComputeUse(f.cmd, ssbo, ResourceUsage::Write);
        Check(rec.Ok(), "每轮登记必须收敛到 Ok/Already");
        Check(1u == us.GetActiveUseCount(), "每轮活跃用途数必须回到 1（上一轮已确认 reset）");

        const VkCommandBuffer cb = VkCommandBuffer(*f.cmd);

        // GPU 侧真的写这块缓冲，再作为 copy 的源搬进 host-visible 读回缓冲。
        f.cmd->FillBuffer(ssbo->GetBuffer(), 0, VK_WHOLE_SIZE, kMagic);
        TransferWriteBarrier(cb, ssbo->GetBuffer());

        VkBufferCopy region{};
        region.size = VkDeviceSize(kBytes);
        vkCmdCopyBuffer(cb, ssbo->GetBuffer(), dst->GetBuffer(), 1, &region);

        if (!Check(f.cmd->End(), "命令缓冲必须可结束录制"))
            return false;

        const FrameDiag post_end = ecs::RecordComputeUse(f.cmd, ssbo, ResourceUsage::Write);
        Check(FrameSubmitStatus::Rejected == post_end.status, "End 之后登记必须 Rejected");
        Check(ReasonIs(post_end, ResourceUseSetStateName(us.GetState())),
              "End 之后被拒的 reason 必须等于当前状态名");

        const SubmitResult res = f.queue->SubmitDetailed(f.cmd, nullptr, 0, nullptr, 0);
        if (!Check(res.IsSubmitted(), "compute 提交必须成功"))
            return false;
        if (!Check(res.token.IsValid(), "成功提交必须交出有效凭据"))
            return false;

        GpuSubmissionToken token = res.token;

        ResourceUseSetReport bound{};
        us.GetReport(bound);
        Check(bound.submits_bound >= 1u, "提交成功后必须绑定至少一条提交记录");
        Check(bound.uses_active >= 1u, "在飞期间用途必须保活");

        // 热路径收敛：证明未到 ⇒ Rejected 且保留凭据；已到 ⇒ 直接收敛。两者都合法，
        // 但**不允许**在证明未到时把用途抹掉。
        const FrameDiag hot = ecs::SettleComputeSubmission(f.cmd, f.queue, token, false);
        const bool hot_converged = (FrameSubmitStatus::Rejected != hot.status);
        if (!hot_converged)
        {
            Check(ReasonIs(hot, "settle-in-flight"), "在飞被拒的 reason 必须是 settle-in-flight");
            Check(token.IsValid(), "在飞被拒后必须保留凭据待下次收敛");
            Check(us.GetActiveUseCount() >= 1u, "在飞被拒不得释放用途");
        }
        else
        {
            Check(hot.Ok(), "证明已到时热路径收敛必须 Ok/Already");
        }

        if (!Check(WaitProven(*f.queue, res.token), "compute 提交必须可证明完成"))
            return false;

        if (hot_converged)
        {
            // 热路径已经把这次提交收敛掉了：凭据已作废、用途按「可重提交」口径保活。
            // 因此这条路径不能再要求「再收敛一次成功」——那会与下面的
            // 「凭据缺失不静默 Ok」判据自相矛盾（CI 上是否走到这里取决于 GPU 有多快）。
            Check(!token.IsValid(), "热路径收敛后凭据必须已作废");
            const FrameDiag settled_after_hot =
                ecs::SettleComputeSubmission(f.cmd, f.queue, token, false);
            Check(FrameSubmitStatus::Invalid == settled_after_hot.status
                      && ReasonIs(settled_after_hot, "settle-token-missing"),
                  "热路径已收敛后再收敛必须如实报凭据缺失");
        }
        else
        {
            const FrameDiag settled = ecs::SettleComputeSubmission(f.cmd, f.queue, token, false);
            Check(settled.Ok(), "证明到达后收敛必须 Ok/Already");
            Check(!token.IsValid(), "收敛成功必须作废凭据（同一提交不得二次回报）");
        }

        ResourceUseSetReport done{};
        us.GetReport(done);
        Check(done.submits_proven >= 1u, "已证明完成的提交必须计数");
        Check(0u == done.submits_live, "全部证明后不得有在飞提交");

        // 可重提交命令单元（引擎默认）：完成后用途保活，直到所有者确认 reset。
        Check(done.uses_active >= 1u, "可重提交命令单元完成后用途必须保活");
        ResourceUsage usage = ResourceUsage::Write;
        Check(QueryHit(f, key, usage), "确认 reset 前资源键仍须命中");

        // 凭据已作废但用途仍活跃 ⇒ 再收敛必须如实报「凭据缺失」，不得静默 Ok。
        // 生产侧靠 cull_cmd_submitted_ 标志避免走到这里；这条钉住的是「不静默」口径。
        const FrameDiag again = ecs::SettleComputeSubmission(f.cmd, f.queue, token, false);
        Check(FrameSubmitStatus::Invalid == again.status, "凭据缺失但仍有用途必须 Invalid");
        Check(ReasonIs(again, "settle-token-missing"), "凭据缺失的 reason 必须是 settle-token-missing");

        const FrameDiag rst = f.cmd->ConfirmUseReset("compute-settle");
        Check(rst.Ok(), "所有者确认 reset 必须释放全部用途");

        ResourceUseSetReport reset{};
        us.GetReport(reset);
        Check(0u == reset.uses_active, "确认 reset 后不得残留活跃用途");
        Check(!QueryHit(f, key, usage), "确认 reset 后资源键不得再命中");
        Check(reset.Clean(), "本轮结束时报告必须 Clean");

        // GPU 真的写了这块缓冲：copy 结果落进 host-visible 缓冲，逐字比对。
        bool contents_ok = false;
        DeviceMemory *mem = dst->GetMemory();
        if (Check(mem != nullptr, "读回缓冲必须可取设备内存"))
        {
            uint32_t *mapped = static_cast<uint32_t *>(mem->Map(0, VkDeviceSize(kBytes)));
            if (Check(mapped != nullptr, "读回缓冲必须可映射"))
            {
                mem->InvalidateMapped();
                contents_ok = true;
                for (uint32_t i = 0; i < kBytes / sizeof(uint32_t); ++i)
                {
                    if (mapped[i] != kMagic)
                    {
                        contents_ok = false;
                        break;
                    }
                }
                mem->Unmap();
            }
        }
        Check(contents_ok, "读回内容必须与 GPU 写入图案逐字一致");
        return contents_ok;
    }

    // ── CU-4 在飞不可被 reset 抹掉；身份不符一律拒绝且保留凭据 ────────────────
    void PhaseInFlightAndIdentity(Fixture &f, Buffer *ssbo)
    {
        ResourceUseSet &us = Uses(f);

        Check(f.cmd->Begin(), "在飞相位：命令缓冲必须可开始录制");
        Check(ecs::RecordComputeUse(f.cmd, ssbo, ResourceUsage::Write).Ok(), "在飞相位登记必须成功");
        f.cmd->FillBuffer(ssbo->GetBuffer(), 0, VK_WHOLE_SIZE, kMagic);
        Check(f.cmd->End(), "在飞相位：命令缓冲必须可结束录制");

        const SubmitResult res = f.queue->SubmitDetailed(f.cmd, nullptr, 0, nullptr, 0);
        if (!Check(res.IsSubmitted(), "在飞相位提交必须成功"))
            return;

        GpuSubmissionToken token = res.token;

        const FrameDiag rst = f.cmd->ConfirmUseReset("compute-in-flight");
        Check(FrameSubmitStatus::Rejected == rst.status, "在飞提交的 reset 确认必须被拒");
        Check(ReasonIs(rst, "in-flight-submission"), "在飞 reset 被拒的 reason 必须是 in-flight-submission");
        Check(us.GetActiveUseCount() >= 1u, "reset 被拒后用途不得被静默释放");

        // 身份不符：换一条队列 wrapper 的 instance（本机与 graphics 共用物理队列，
        // 正是「跨队列比序号」会出错的构造）。必须拒绝且保留凭据。
        GpuSubmissionToken foreign = token;
        foreign.queue_instance = f.queue->GetInstanceId() + 1u;
        const FrameDiag wrong_queue = ecs::SettleComputeSubmission(f.cmd, f.queue, foreign, true);
        Check(FrameSubmitStatus::Rejected == wrong_queue.status, "身份不符的凭据必须 Rejected");
        Check(ReasonIs(wrong_queue, "settle-unknown-submission"),
              "身份不符的 reason 必须是 settle-unknown-submission");
        Check(foreign.IsValid(), "身份不符被拒后必须保留凭据");
        Check(us.GetActiveUseCount() >= 1u, "身份不符被拒不得释放用途");

        // 设备世代不符同样拒绝（设备重建后旧凭据不得替新设备背书）。
        GpuSubmissionToken stale = token;
        stale.device_generation = f.queue->GetDeviceGeneration() + 1u;
        const FrameDiag wrong_gen = ecs::SettleComputeSubmission(f.cmd, f.queue, stale, true);
        Check(ReasonIs(wrong_gen, "settle-unknown-submission"), "世代不符也必须是 unknown-submission");

        Check(WaitProven(*f.queue, res.token), "在飞提交最终必须可证明完成");
        const FrameDiag settled = ecs::SettleComputeSubmission(f.cmd, f.queue, token, true);
        Check(settled.Ok(), "证明到达后（等待模式）收敛必须 Ok/Already");
        Check(!token.IsValid(), "等待模式收敛成功同样作废凭据");

        Check(f.cmd->ConfirmUseReset("compute-in-flight-done").Ok(), "证明后 reset 确认必须成功");
        ResourceUseSetReport rep{};
        us.GetReport(rep);
        Check(rep.Clean(), "在飞相位收尾报告必须 Clean");
    }

    // ── CU-5 一次性命令单元：证明后自动收敛并转 Retired ───────────────────────
    bool PhaseOneShotConverge(Fixture &f, Buffer *ssbo)
    {
        ComputeCmdBuffer *one = f.device->CreateComputeCommandBuffer(ObjectNameBuilder("ComputeUsesOneShot"));
        if (!Check(one != nullptr, "一次性 compute 命令缓冲必须创建成功"))
            return false;

        one->SetUseResubmittable(false); // 必须在 Begin 之前

        bool ok = false;
        do
        {
            if (!Check(one->Begin(), "一次性命令缓冲必须可开始录制"))
                break;

            ResourceUseSet &us = one->GetUseSet();
            const ResourceIdentity key = ssbo->GetResourceIdentity();

            Check(ecs::RecordComputeUse(one, ssbo, ResourceUsage::Write).Ok(), "一次性单元登记必须成功");
            one->FillBuffer(ssbo->GetBuffer(), 0, VK_WHOLE_SIZE, kMagic);
            if (!Check(one->End(), "一次性命令缓冲必须可结束录制"))
                break;

            const SubmitResult res = f.queue->SubmitDetailed(one, nullptr, 0, nullptr, 0);
            if (!Check(res.IsSubmitted(), "一次性单元提交必须成功"))
                break;

            GpuSubmissionToken token = res.token;
            if (!Check(WaitProven(*f.queue, token), "一次性单元提交必须可证明完成"))
                break;

            const FrameDiag settled = ecs::SettleComputeSubmission(one, f.queue, token, false);
            Check(settled.Ok(), "一次性单元收敛必须 Ok/Already");
            Check(!token.IsValid(), "一次性单元收敛后凭据必须作废");

            ResourceUseSetReport done{};
            us.GetReport(done);
            Check(0u == done.uses_active, "一次性单元证明后必须自动释放用途");
            Check(0u == done.submits_live, "一次性单元收敛后不得残留在飞提交");
            Check(done.Clean(), "一次性单元收敛后报告必须 Clean");
            Check(ResourceUseSetState::Retired == us.GetState(), "一次性单元收敛后必须转 Retired");

            ResourceUsage usage = ResourceUsage::Write;
            uint32_t closure = 0u;
            Check(!us.QueryUse(key, usage, closure), "自动释放后资源键不得再命中");

            // 已收敛且无用途 ⇒ 再收敛是幂等空操作（不是 token-missing）。
            const FrameDiag again = ecs::SettleComputeSubmission(one, f.queue, token, false);
            Check(FrameSubmitStatus::Ok == again.status, "一次性单元收敛后再收敛必须 Ok");
            Check(ReasonIs(again, "settle-nothing"), "幂等空收敛的 reason 必须是 settle-nothing");
            ok = true;
        } while (false);

        delete one;
        return ok;
    }

    // ── CU-6 多队列 wrapper：同物理队列不同身份，凭据不得互相背书 ─────────────
    void PhaseCrossQueue(Fixture &f, Buffer *ssbo)
    {
        Queue *other_queue = f.device->CreateQueue(ObjectNameBuilder("ComputeUsesQueueB"), 2);
        ComputeCmdBuffer *other_cmd =
            f.device->CreateComputeCommandBuffer(ObjectNameBuilder("ComputeUsesCmdB"));

        if (!Check(other_queue != nullptr && other_cmd != nullptr, "第二条队列与命令缓冲必须创建成功"))
        {
            if (other_cmd) delete other_cmd;
            if (other_queue) delete other_queue;
            return;
        }

        Check(other_queue->GetInstanceId() != f.queue->GetInstanceId(),
              "两条 wrapper 身份必须不同（身份是 wrapper 不是 VkQueue）");

        Check(other_cmd->Begin(), "第二条命令缓冲必须可开始录制");
        Check(ecs::RecordComputeUse(other_cmd, ssbo, ResourceUsage::Write).Ok(), "第二条单元登记必须成功");
        other_cmd->FillBuffer(ssbo->GetBuffer(), 0, VK_WHOLE_SIZE, kMagic);
        Check(other_cmd->End(), "第二条命令缓冲必须可结束录制");

        const SubmitResult res = other_queue->SubmitDetailed(other_cmd, nullptr, 0, nullptr, 0);
        if (Check(res.IsSubmitted(), "第二条队列提交必须成功"))
        {
            GpuSubmissionToken token = res.token;
            Check(token.queue_instance == other_queue->GetInstanceId(), "凭据身份必须等于提交它的 wrapper");

            // 拿另一条 wrapper 来收敛：即使物理队列相同、序号相同，也必须拒绝。
            const FrameDiag cross = ecs::SettleComputeSubmission(other_cmd, f.queue, token, true);
            Check(FrameSubmitStatus::Rejected == cross.status, "跨 wrapper 收敛必须 Rejected");
            Check(ReasonIs(cross, "settle-unknown-submission"), "跨 wrapper 的 reason 必须是 unknown-submission");
            Check(token.IsValid(), "跨 wrapper 被拒后必须保留凭据");

            Check(WaitProven(*other_queue, res.token), "第二条队列提交必须可证明完成");
            Check(ecs::SettleComputeSubmission(other_cmd, other_queue, token, false).Ok(),
                  "用正确的 wrapper 收敛必须成功");
            Check(other_cmd->ConfirmUseReset("compute-cross-queue").Ok(), "第二条单元 reset 确认必须成功");
        }

        delete other_cmd;
        delete other_queue;
    }

    void PhaseRecycledSubmission(Fixture &f, Buffer *ssbo)
    {
        AutoDelete<ComputeCmdBuffer> churn(
            f.device->CreateComputeCommandBuffer(ObjectNameBuilder("ComputeUsesRecordChurn")));
        if (!Check(churn != nullptr, "record churn command buffer must be created")
            || !Check(churn->Begin() && churn->End(), "record churn command must be executable"))
            return;

        for (uint32_t mode = 0; mode < 2; ++mode)
        {
            const bool wait = mode != 0u;
            if (!Check(f.cmd->Begin(), "sparse cull slot must begin recording")
                || !Check(ecs::RecordComputeUse(f.cmd, ssbo, ResourceUsage::Write).Ok(),
                          "sparse cull slot must register its use")
                || !Check(f.cmd->End(), "sparse cull slot must end recording"))
                return;

            const SubmitResult first = f.queue->SubmitDetailed(f.cmd, nullptr, 0, nullptr, 0);
            if (!Check(first.IsSubmitted() && f.queue->WaitSubmissionComplete(first.token),
                       "sparse cull submission must finish before record churn"))
                return;

            const VkCommandBuffer raw = VkCommandBuffer(*churn);
            for (uint32_t i = 0; i < SubmissionTracker::kDefaultMaxRecordsPerRing; ++i)
            {
                const SubmitResult next = f.queue->SubmitDetailed(&raw, 1, nullptr, 0, nullptr, 0);
                if (!Check(next.IsSubmitted() && f.queue->WaitSubmissionComplete(next.token),
                           "other cull slots must continue submitting during sparse slot inactivity"))
                    return;
            }

            auto *tracker = f.queue->GetSubmissionTracker();
            if (!Check(tracker->QueryToken(first.token) == SubmissionQueryResult::Invalid,
                       "sparse slot submission record must actually be recycled"))
                return;
            Check(tracker->ValidateTokenStructure(first.token),
                  "recycled submission must still have a valid identity");
            Check(tracker->GetProvenCompletedSerial(first.token.queue_instance) >= first.token.submit_serial,
                  "authoritative completion watermark must cover the recycled submission");

            GpuSubmissionToken forged = first.token;
            forged.fence_index = (forged.fence_index + 1u) % f.queue->GetFenceCount();
            const FrameDiag rejected = ecs::SettleComputeSubmission(f.cmd, f.queue, forged, wait);
            Check(rejected.status == FrameSubmitStatus::Rejected
                      && ReasonIs(rejected, "settle-proof-unavailable"),
                  "forged fence slots must be rejected as unavailable proof, not a timeout");
            Check(forged.IsValid() && Uses(f).GetActiveUseCount() > 0u,
                  "rejected proof must preserve both token and resource uses");

            GpuSubmissionToken token = first.token;
            Check(ecs::SettleComputeSubmission(f.cmd, f.queue, token, wait).Ok(),
                  "recycled completed submission must settle in polling and waiting modes");
            Check(!token.IsValid(), "successful recycled submission settlement must clear its token");
            Check(f.cmd->ConfirmUseReset("compute-recycled-proof").Ok(),
                  "sparse cull command must be reusable after its record is recycled");
            ResourceUseSetReport report{};
            Uses(f).GetReport(report);
            Check(report.Clean(), "sparse cull slot must retain no unresolved uses after reset");
        }
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestComputeUsesGPU"));

    PhaseCullCpuSubmissionStateContract();

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        f.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    Buffer *ssbo = f.device->CreateBuffer(ObjectNameBuilder("ComputeUsesSSBO"),
                                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                                                    | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                                                    | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                kBytes, kBytes, nullptr,
                                                BufferAllocPolicy::CPUVisible);
    Buffer *input = f.device->CreateBuffer(ObjectNameBuilder("ComputeUsesInput"),
                                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                                 kBytes, kBytes, nullptr,
                                                 BufferAllocPolicy::CPUVisible);
    Buffer *dst = f.device->CreateBuffer(ObjectNameBuilder("ComputeUsesReadback"),
                                               VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                               kBytes, kBytes, nullptr,
                                               BufferAllocPolicy::Readback);

    if (!Check(ssbo != nullptr && input != nullptr && dst != nullptr,
               "compute 缓冲与读回缓冲必须创建成功"))
    {
        if (dst) BufferLifecycleAccess::Destroy(dst);
        if (input) BufferLifecycleAccess::Destroy(input);
        if (ssbo) BufferLifecycleAccess::Destroy(ssbo);
        f.Teardown();
        return 1;
    }

    Check(!SameResourceIdentity(ssbo->GetResourceIdentity(), input->GetResourceIdentity()),
          "两块缓冲的资源身份必须互不相同");

    PhaseR0RealManagedIndirect(f);

    PhaseArgAndStateGate(f, ssbo);
    PhaseRegisterAndDedupe(f, ssbo, input);

    // 槽位复用：连续多轮「登记-提交-证明-收敛-读回」，用途数每轮都必须回到 1 再归零。
    for (int round = 1; round <= 3; ++round)
    {
        if (!Check(PhaseSubmitAndSettle(f, ssbo, dst),
                   "每一轮：compute 登记 + 提交 + 证明 + 收敛 + 读回必须闭环"))
            break;
        GLogInfo(u8"[rh6-compute] 第 %d 轮 compute 登记-提交-证明-收敛 闭环通过", round);
    }

    PhaseInFlightAndIdentity(f, ssbo);

    if (!Check(PhaseOneShotConverge(f, ssbo), "一次性 compute 单元：证明后必须自动收敛并转 Retired"))
        GLogError(u8"[rh6-compute] 一次性 compute 单元收敛未闭环");

    PhaseCrossQueue(f, ssbo);
    PhaseRecycledSubmission(f, ssbo);

    BufferLifecycleAccess::Destroy(dst);
    BufferLifecycleAccess::Destroy(input);
    BufferLifecycleAccess::Destroy(ssbo);

    f.Teardown();
    Check(0u == f.validation_errors, "全程不得出现 Vulkan validation 错误");

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestComputeUsesGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestComputeUsesGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
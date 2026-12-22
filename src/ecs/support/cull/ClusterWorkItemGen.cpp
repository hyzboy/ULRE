#include <hgl/ecs/support/cull/ClusterWorkItemGen.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>

#include <hgl/ecs/support/cull/CullComputeUse.h>
#include <hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/ShaderProgramManager.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>
#include <hgl/sync/Atomic.h>
#include <hgl/type/Smart.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/pipeline/VKComputePipeline.h>

#include <cstring>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs
{
namespace
{
    /// 与 cluster_work_item_gen.comp 的 push_constant 逐字段一致（4×u64 + 4×u32 = 48B）
    constexpr uint32_t kGenPushBytes = 48;
    constexpr uint32_t kGenLocalSize = 64;      // local_size_x
    constexpr uint32_t kGenCountWords = 4;      // [count, overflow, capacity, rejected]

    struct ClusterWorkItemGenPush
    {
        uint64_t addr_candidate;
        uint64_t addr_emitted;
        uint64_t addr_geom_base;
        uint64_t addr_count;

        uint32_t candidate_count;
        uint32_t geom_base_capacity;
        uint32_t mode_flags;                    // 保留，必须为 0
        uint32_t reserved;
    };
    static_assert(sizeof(ClusterWorkItemGenPush) == kGenPushBytes,
                  "push constant 必须与 cluster_work_item_gen.comp 逐字节一致");

    /// §4.2h 输入校验：`Run` 与帧槽流共用同一口径，两条路径不得各说各话。
    /// 返回 false 时 `why` 指向静态串。
    bool ValidateGenInput(const ClusterWorkItemGenInput &in, const char *&why)
    {
        if (!in.candidates || in.candidate_count == 0)
        { why = "候选表为空"; return false; }
        if (in.candidate_count > ClusterWorkItemGen::kMaxCandidates)
        { why = "候选行数超过单批上限"; return false; }
        if (in.capacity == 0)
        { why = "发射表容量为 0"; return false; }
        if (in.capacity > ClusterWorkItemGen::kMaxCandidates)
        { why = "发射表容量超过单批上限"; return false; }
        if (in.addr_geometry_base == 0 || in.geometry_base_capacity == 0)
        { why = "基址表地址/容量未设置"; return false; }
        return true;
    }

    // rh5-cull-history（R4）：帧槽流生产门。默认关闭——C4 生产帧接线未落地前，
    // 流路径只允许显式 opt-in 的验证工程（probe/example）驱动。
    hgl::atom<bool> g_stream_production_enabled{false};
    hgl::atom<bool> g_stream_gate_logged{false};
}//namespace

ClusterWorkItemGen::~ClusterWorkItemGen()
{
    Shutdown();
}

bool ClusterWorkItemGen::Init(scene::GraphicsContext *context)
{
    if (pipeline_)
        return true;
    if (!context)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] Init: context 为空");
        return false;
    }
    context_ = context;
    buffer_manager_ = context->GetBufferManager();
    if (!buffer_manager_)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] Init: BufferManager 不可用");
        context_ = nullptr;
        return false;
    }

    auto *shader_manager = context->GetMaterialManager();
    if (!shader_manager)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] Init: ShaderProgramManager 不可用");
        context_ = nullptr;
        return false;
    }

    AnsiString source;
    const OSString rel = OS_TEXT("module/cluster/cluster_work_item_gen.comp");
    if (!::hgl::scene::assets::ReadShaderLibraryText(rel, source) || source.IsEmpty())
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] Init: 读不到着色器 {}", rel.c_str());
        context_ = nullptr;
        return false;
    }

    pipeline_ = shader_manager->CreateComputePipeline("ClusterWorkItemGen.Pipeline",
                                                      source, kGenPushBytes);
    if (!pipeline_)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] Init: compute 管线创建失败（{}，见上面的编译诊断）",
                  rel.c_str());
        context_ = nullptr;
        return false;
    }

    // C03：取本体身份，派发前据此登记 Read 用途（裸指针退休侧不可见）。
    pipeline_handle_ = shader_manager->HandleOfComputePipeline(pipeline_);

    MLogInfoF(ECSCull,"[ClusterWorkItemGen] compute 管线就绪（push {}B）", kGenPushBytes);
    return true;
}

void ClusterWorkItemGen::Shutdown()
{
    // 管线归 ShaderProgramManager 所有，这里只断引用
    if (pending_run_.queue && !RunWaitPending(0))
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 自有提交尚未完成，拒绝关闭");
        return;
    }
    if (!StreamRelease())
        return;
    pipeline_ = nullptr;
    context_ = nullptr;
}

bool ClusterWorkItemGen::BuildReference(const ClusterWorkItemGenInput &in,
                                        const scene::ssbo::ClusterGeometryBaseRow *base_rows,
                                        ClusterWorkItemGenResult &result)
{
    auto reject = [&result](const char *why)
    {
        result.error = why;
        return false;
    };

    if (!in.candidates || in.candidate_count == 0 || in.capacity == 0)
        return reject("生成输入非法");
    if (in.candidate_count > kMaxCandidates)
        return reject("候选行数超过单批上限");
    if (in.geometry_base_capacity == 0)
        return reject("基址表容量为 0");
    if (!base_rows)
        return reject("缺少基址表宿主镜像");

    result.candidate_count = in.candidate_count;
    result.capacity = in.capacity;
    result.emitted.Resize(int(in.capacity));

    using namespace scene::ssbo;
    uint32_t valid = 0, rejected = 0;
    for (uint32_t i = 0; i < in.candidate_count; ++i)
    {
        const ClusterWorkItem &c = in.candidates[int(i)];

        // 与核内同序的三条非法判定
        if (c.cluster_first != 0u || c.group_first != 0u || c.descriptor_first != 0u)
        {
            ++rejected;
            continue;
        }
        if (c.geometry_id == 0u || c.geometry_id >= in.geometry_base_capacity)
        {
            ++rejected;
            continue;
        }
        const ClusterGeometryBaseRow &b = base_rows[int(c.geometry_id)];
        if ((b.flags & kClusterGeometryBaseFlagHasDag) == 0u)
            continue;                                   // 无 DAG ⇒ 正常跳过
        if (b.cluster_count == 0u || b.group_count == 0u)
        {
            ++rejected;
            continue;
        }

        // 与核内同口径：先占位再判容量（溢出也计入 count，只是不写行）
        const uint32_t slot = valid++;
        if (slot >= in.capacity)
            continue;

        ClusterWorkItem &w = result.emitted[int(slot)];
        w = c;
        w.cluster_first = b.cluster_first;
        w.cluster_count = b.cluster_count;
        w.group_first = b.group_first;
        w.group_count = b.group_count;
        w.descriptor_first = b.descriptor_first;
        w.flags = kClusterWorkItemFlagHasLod | (c.flags & kClusterWorkItemFlagOrtho);
    }

    result.count = valid;
    result.rejected = rejected;
    result.overflow = (valid > in.capacity) ? (valid - in.capacity) : 0u;
    result.overflowed = (valid > in.capacity);
    result.ran = true;
    return true;
}

bool ClusterWorkItemGen::Run(const ClusterWorkItemGenInput &in, ClusterWorkItemGenResult &result)
{
    result = ClusterWorkItemGenResult{};

    auto reject = [&result](const char *why)
    {
        result.error = why;
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] {}", why);
        return false;
    };

    if (!pipeline_ || !context_)
        return reject("生成核未初始化");
    if (pending_run_.queue)
        return reject("前次生成提交尚未回收");

    const char *why = nullptr;
    if (!ValidateGenInput(in, why))
        return reject(why);

    auto *device = context_->GetDevice();
    if (!device)
        return reject("VkDevice 不可用");

    // §4.2h：派发边界要在**提交前**挡住，不能指望核内早退
    if (!CheckDispatchBound(device, (in.candidate_count + kGenLocalSize - 1) / kGenLocalSize, why))
        return reject(why);

    constexpr ::hgl::render::vulkan::BufferUsageFlags kUsage =
        ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;

    // 计数初值 [0, 0, capacity, 0]：count/overflow/rejected 靠 atomicAdd 累加，初值必须为 0
    uint32_t count_init[kGenCountWords] = { 0u, 0u, in.capacity, 0u };

    ::hgl::render::vulkan::Buffer *buf_candidate = nullptr;
    ::hgl::render::vulkan::Buffer *buf_emitted = nullptr;
    ::hgl::render::vulkan::Buffer *buf_count = nullptr;
    BufferHandle h_candidate, h_emitted, h_count;

    auto cleanup = [&]()
    {
        if (buffer_manager_)
        {
            buffer_manager_->ReleaseByHandle((buf_candidate)->GetHandle(), (buf_candidate)->GetBufferKind(), "cluster-workitem");
            buffer_manager_->ReleaseByHandle((buf_emitted)->GetHandle(), (buf_emitted)->GetBufferKind(), "cluster-workitem");
            buffer_manager_->ReleaseByHandle((buf_count)->GetHandle(), (buf_count)->GetBufferKind(), "cluster-workitem");
        }
        else
        {
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_candidate);
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_emitted);
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf_count);
        }
    };

    buf_candidate = device->CreateBuffer(kUsage,
                                         sizeof(scene::ssbo::ClusterWorkItem) * in.candidate_count,
                                         in.candidates, ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
    // 0xDEADBEEF 填充：任何「写了半行」或「读到未发射行」都能一眼看出
    {
        hgl::ValueArray<uint32_t> sentinel;
        const int words = int(in.capacity) * int(sizeof(scene::ssbo::ClusterWorkItem) / sizeof(uint32_t));
        sentinel.Resize(words);
        uint32_t *sv = sentinel.GetData();
        for (int i = 0; i < words; ++i)
            sv[i] = 0xDEADBEEFu;
        buf_emitted = device->CreateBuffer(kUsage,
                                           sizeof(scene::ssbo::ClusterWorkItem) * in.capacity,
                                           sentinel.GetData(), ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
    }
    buf_count = device->CreateBuffer(kUsage, sizeof(count_init), count_init,
                                     ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);

    if (!buf_candidate || !buf_emitted || !buf_count)
    {
        cleanup();
        return reject("生成核缓冲创建失败");
    }

    h_candidate = buffer_manager_->RegisterDeviceBuffer(buf_candidate);
    h_emitted = buffer_manager_->RegisterDeviceBuffer(buf_emitted);
    h_count = buffer_manager_->RegisterDeviceBuffer(buf_count);
    if (!h_candidate.IsValid() || !h_emitted.IsValid() || !h_count.IsValid())
    {
        cleanup();
        return reject("生成核缓冲登记失败");
    }

    ClusterWorkItemGenPush pc{};
    pc.addr_candidate = buffer_manager_->GetDeviceBufferAddressAligned16(h_candidate).Resolve();
    pc.addr_emitted = buffer_manager_->GetDeviceBufferAddressAligned16(h_emitted).Resolve();
    pc.addr_geom_base = in.addr_geometry_base;
    pc.addr_count = buffer_manager_->GetDeviceBufferAddressAligned16(h_count).Resolve();
    pc.candidate_count = in.candidate_count;
    pc.geom_base_capacity = in.geometry_base_capacity;
    pc.mode_flags = 0u;
    pc.reserved = 0u;

    ::hgl::render::vulkan::Queue *queue = device->CreateQueue("ClusterWorkItemGen.Queue", 1);
    if (!queue)
    {
        cleanup();
        return reject("队列创建失败");
    }

    bool submitted = false;
    hgl::AutoDelete<::hgl::render::vulkan::CommandBuffer> cb_holder(
        device->CreateComputeCommandBuffer("ClusterWorkItemGen.Cmd"));
    {
        ::hgl::render::vulkan::CommandBuffer *cb = cb_holder;
        if (!cb)
        {
            delete queue;
            cleanup();
            return reject("命令缓冲分配失败");
        }

        if (!cb->Begin())
        {
            delete queue;
            cleanup();
            return reject("vkBeginCommandBuffer 失败");
        }

        // C03：登记管线的本体 Read 用途；失败即放弃本次提交。
        if (!detail::RecordPipelineReadUse(cb, pipeline_handle_, "cluster-work-item-gen"))
        {
            delete queue;
            cleanup();
            return reject("管线用途登记失败");
        }

        cb->BindPipeline(pipeline_);
        vkCmdPushConstants(static_cast<VkCommandBuffer>(*cb), pipeline_->GetPipelineLayout(),
                           VK_SHADER_STAGE_COMPUTE_BIT, 0, kGenPushBytes, &pc);
        // §83.4：候选表 Read / 发射表 Write / 计数表 Write 必须成功登记后才派发。
        if (!RequireComputeUse(cb, buffer_manager_, h_candidate, ::hgl::render::vulkan::ResourceUsage::Read).Ok()
            || !RequireComputeUse(cb, buffer_manager_, h_emitted, ::hgl::render::vulkan::ResourceUsage::Write).Ok()
            || !RequireComputeUse(cb, buffer_manager_, h_count, ::hgl::render::vulkan::ResourceUsage::Write).Ok())
        {
            cb->End();
            delete queue;
            cleanup();
            return reject("资源用途登记失败");
        }
        cb->Dispatch((in.candidate_count + kGenLocalSize - 1) / kGenLocalSize, 1, 1);

        if (!cb->End())
        {
            delete queue;
            cleanup();
            return reject("vkEndCommandBuffer 失败");
        }

        ::hgl::render::vulkan::SubmitResult sr = queue->SubmitDetailed(cb, nullptr, 0, nullptr, 0);
        submitted = sr.IsSubmitted();
        if (sr.IsPossiblyIssued())
        {
            // Submitted / Failed / Unknown 都可能已下发：必须拿到完成证明，否则保留
            // 队列、缓冲与命令缓冲（绝不在飞销毁）；NotSubmitted 才允许下方安全清理。
            if (submitted && queue->WaitSubmissionComplete(sr.token))
            {
                SettleComputeSubmission(cb, queue, sr.token, false);
            }
            else
            {
                pending_run_ = PendingRun{queue, buf_candidate, buf_emitted, buf_count,
                                          h_candidate, h_emitted, h_count, cb_holder.Finish()};
                return reject("compute 完成无法证明，保留队列和缓冲");
            }
        }
    }

    delete queue;

    if (!submitted)
    {
        cleanup();
        return reject("compute 提交或 fence 等待失败");
    }

    // ── 回读计数 ──
    uint32_t count_read[kGenCountWords] = { 0u, 0u, 0u, 0u };
    {
        const auto *mapped = static_cast<const uint32_t *>(
            buffer_manager_->MapDeviceBuffer(h_count, 0, sizeof(count_read)).Resolve());
        if (!mapped)
        {
            cleanup();
            return reject("count 映射失败");
        }
        std::memcpy(count_read, mapped, sizeof(count_read));
        buffer_manager_->UnmapDeviceBuffer(h_count);
    }
    result.count = count_read[0];
    result.overflow = count_read[1];
    result.capacity = count_read[2];
    result.rejected = count_read[3];
    result.candidate_count = in.candidate_count;
    result.overflowed = (result.count > in.capacity);
    if (result.capacity != in.capacity)
    {
        cleanup();
        return reject("count 缓冲 capacity 槽被改写");
    }

    // ── 回读发射行（整段回读：未写入的行仍是 0xDEADBEEF 哨兵，可据此自证「没多写」）──
    result.emitted.Resize(int(in.capacity));
    if (in.capacity != 0)
    {
        const auto *mapped = static_cast<const scene::ssbo::ClusterWorkItem *>(
            buffer_manager_->MapDeviceBuffer(h_emitted, 0, sizeof(scene::ssbo::ClusterWorkItem) * in.capacity).Resolve());
        if (!mapped)
        {
            cleanup();
            return reject("emitted 映射失败");
        }
        std::memcpy(result.emitted.GetData(), mapped,
                    sizeof(scene::ssbo::ClusterWorkItem) * in.capacity);
        buffer_manager_->UnmapDeviceBuffer(h_emitted);
    }

    cleanup();
    result.ran = true;
    return true;
}

bool ClusterWorkItemGen::RunWaitPending(uint64_t timeout_ns)
{
    if (timeout_ns == UINT64_MAX || !pending_run_.queue)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 自有提交不存在或等待超时不有限");
        return false;
    }
    if (!pending_run_.queue->WaitLastSubmitFence(true, timeout_ns))
        return false;
    // R3-E 注入点④：重置失败 ⇒ 已录制未提交的缓冲不得释放/不得退回可用态。
    // 注入时跳过真实 vkResetCommandBuffer（避免把缓冲置于不确定状态），
    // 直接报告失败并保持 pending_run_ 原样 —— 保守即正确。
    if (::hgl::render::vulkan::SubmissionFaults::Consume(::hgl::render::vulkan::kSubmissionFaultResetFail))
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 自有提交完成后命令缓冲重置失败（injected-reset-fail）");
        return false;
    }
    if (pending_run_.cmd)
    {
        if (vkResetCommandBuffer(static_cast<VkCommandBuffer>(*pending_run_.cmd), 0) != VK_SUCCESS)
        {
            MLogErrorF(ECSCull,"[ClusterWorkItemGen] 自有提交完成后命令缓冲重置失败");
            return false;
        }
        // 完成已证明且 reset 成功 ⇒ 确认用途集重置后安全释放命令缓冲。
        pending_run_.cmd->ConfirmUseReset("run-wait-pending");
        delete pending_run_.cmd;
        pending_run_.cmd = nullptr;
    }
    hgl::AutoDelete<::hgl::render::vulkan::Queue> queue(pending_run_.queue);
    if (buffer_manager_)
    {
        buffer_manager_->ReleaseByHandle((pending_run_.candidate)->GetHandle(), (pending_run_.candidate)->GetBufferKind(), "cluster-workitem");
        buffer_manager_->ReleaseByHandle((pending_run_.emitted)->GetHandle(), (pending_run_.emitted)->GetBufferKind(), "cluster-workitem");
        buffer_manager_->ReleaseByHandle((pending_run_.count)->GetHandle(), (pending_run_.count)->GetBufferKind(), "cluster-workitem");
    }
    else
    {
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_run_.candidate);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_run_.emitted);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(pending_run_.count);
    }
    pending_run_ = PendingRun{};
    return true;
}

//── §4.2h 帧槽流 ─────────────────────────────────────────────────────────────
//
// 为什么需要「流」：`Run()` 每次自建自毁缓冲，cut 链**拿不到**它的发射表 —— 想在同一次
// 提交里让 NF/闭包/cut 消费 GPU 生成的工作项，发射表就必须活到提交结束，且不能和在飞帧
// 互相覆写。当前槽数为 `1u`；通过本类提交的单次命令缓冲
// 须以原队列的 fence 证明完成后退役。生产帧和共享几何的寿命仍未接入。

bool ClusterWorkItemGen::CheckDispatchBound(::hgl::render::vulkan::Device *device, uint32_t group_count_x,
                                            const char *&why)
{
    if (!device)
    { why = "VkDevice 不可用"; return false; }

    const uint32_t limit = device->GetPhyDevice()->GetLimits().maxComputeWorkGroupCount[0];
    if (limit == 0)
    { why = "读不到 maxComputeWorkGroupCount"; return false; }
    // 规范要求下限 65535，正常设备不可能为 0；为 0 说明 limits 没填，宁可拒绝
    if (group_count_x == 0)
    { why = "单派组数为 0"; return false; }
    if (group_count_x > limit)
    { why = "单派 x 维超出设备 maxComputeWorkGroupCount"; return false; }
    return true;
}

void ClusterWorkItemGen::SetStreamProductionEnabled(bool enabled)
{
    g_stream_production_enabled.store(enabled);
}

bool ClusterWorkItemGen::IsStreamProductionEnabled()
{
    return g_stream_production_enabled.load();
}

uint32_t ClusterWorkItemGen::MaxDispatchX() const
{
    if (!context_)
        return 0;
    const auto *device = context_->GetDevice();
    if (!device)
        return 0;
    return device->GetPhyDevice()->GetLimits().maxComputeWorkGroupCount[0];
}

bool ClusterWorkItemGen::WorstCaseSelectedCapacity(uint32_t work_item_capacity,
                                                  uint32_t max_cluster_count,
                                                  uint64_t &out)
{
    // 上界 = 活行数 × 单行 cluster_count。活行数 GPU 生成链里宿主只知道容量 ⇒ 按容量算。
    // 返回 false 表示该乘积超出 u32 行号空间（表建不出来），调用方必须缩小容量。
    const uint64_t rows = uint64_t(work_item_capacity) * uint64_t(max_cluster_count);
    if (work_item_capacity != 0 && max_cluster_count != 0 &&
        rows / uint64_t(max_cluster_count) != uint64_t(work_item_capacity))
        return false;                                    // 64 位回绕
    return rows <= uint64_t(0xFFFFFFFFu) ? (out = rows, true) : false;
}

bool ClusterWorkItemGen::WorstCaseNfWords(uint32_t work_item_capacity,
                                          uint32_t max_group_count,
                                          uint64_t &out)
{
    // NF 表：每行 max_group_count 个字（nf_stride），行数上限同样是活行数 ≤ 容量
    const uint64_t words = uint64_t(work_item_capacity) * uint64_t(max_group_count);
    if (work_item_capacity != 0 && max_group_count != 0 &&
        words / uint64_t(max_group_count) != uint64_t(work_item_capacity))
        return false;
    return words <= uint64_t(0xFFFFFFFFu) ? (out = words, true) : false;
}

void ClusterWorkItemGen::ReleaseSlot(StreamSlot &s)
{
    if (buffer_manager_)
    {
        buffer_manager_->ReleaseByHandle((s.candidate)->GetHandle(), (s.candidate)->GetBufferKind(), "cluster-workitem");
        buffer_manager_->ReleaseByHandle((s.emitted)->GetHandle(), (s.emitted)->GetBufferKind(), "cluster-workitem");
        buffer_manager_->ReleaseByHandle((s.count)->GetHandle(), (s.count)->GetBufferKind(), "cluster-workitem");
    }
    else
    {
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(s.candidate);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(s.emitted);
        hgl::render::vulkan::BufferLifecycleAccess::Destroy(s.count);
    }
    // §83.4：释放本槽自建的命令缓冲（外部 CB 的 owned_cmd 恒空）。能走到这里
    // 说明槽已非 Recording/Submitted（StreamRelease 门禁），GPU 已完成，可安全销毁。
    delete s.owned_cmd;
    s = StreamSlot{};
}

bool ClusterWorkItemGen::StreamRelease()
{
    for (uint32_t i = 0; i < kStreamSlots; ++i)
        if (streams_[i].state == StreamSlot::State::Recording ||
            streams_[i].state == StreamSlot::State::Submitted)
        {
            MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 尚在录制或提交中，拒绝释放", i);
            return false;
        }
    for (uint32_t i = 0; i < kStreamSlots; ++i)
        ReleaseSlot(streams_[i]);
    return true;
}

bool ClusterWorkItemGen::PrepareSlot(StreamSlot &s, const ClusterWorkItemGenInput &in,
                                     bool prefill_sentinel)
{
    s.prepared = false;
    s.state = StreamSlot::State::Idle;
    auto *device = context_->GetDevice();
    if (!device)
        return false;

    constexpr ::hgl::render::vulkan::BufferUsageFlags kUsage =
        ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;
    const uint32_t row_bytes = uint32_t(sizeof(scene::ssbo::ClusterWorkItem));

    // ── 候选表：分配只增不减，本批只上传 candidate_count 行 ──
    if (!s.candidate || s.candidate_rows < in.candidate_count)
    {
        if (buffer_manager_) buffer_manager_->ReleaseByHandle((s.candidate)->GetHandle(), (s.candidate)->GetBufferKind(), "cluster-workitem"); else hgl::render::vulkan::BufferLifecycleAccess::Destroy(s.candidate);
        s.candidate = nullptr;
        s.candidate_handle = BufferHandle();
        s.candidate_rows = 0;
        s.candidate = device->CreateBuffer(kUsage, row_bytes * in.candidate_count, in.candidates,
                                           ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
        if (!s.candidate)
        { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽候选表分配失败"); return false; }
        s.candidate_handle = buffer_manager_->RegisterDeviceBuffer(s.candidate);
        if (!s.candidate_handle.IsValid())
        { hgl::render::vulkan::BufferLifecycleAccess::Destroy(s.candidate); s.candidate=nullptr; MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽候选表登记失败"); return false; }
        s.candidate_rows = in.candidate_count;
    }
    else if (!buffer_manager_->WriteDeviceBuffer(s.candidate_handle, in.candidates, 0,
                                                 row_bytes * in.candidate_count))
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽候选表上传失败");
        return false;
    }

    // ── 发射表：新分配时**总是**整段预置哨兵（未定义内存可能恰好长得像合法行，
    //     比多付一次 memset 危险得多）；复用分配时按 prefill_sentinel 决定是否重刷 ──
    hgl::ValueArray<uint32_t> sentinel;
    auto fill_sentinel = [&](uint32_t rows) -> bool
    {
        const int words = int(uint64_t(rows) * kEmittedWordsPerRow);
        if (words <= 0)
            return true;
        sentinel.Resize(words);
        uint32_t *sv = sentinel.GetData();
        for (int i = 0; i < words; ++i)
            sv[i] = 0xDEADBEEFu;
        return buffer_manager_->WriteDeviceBuffer(s.emitted_handle, sv, 0, row_bytes * rows);
    };

    if (!s.emitted || s.emitted_rows < in.capacity)
    {
        if (buffer_manager_) buffer_manager_->ReleaseByHandle((s.emitted)->GetHandle(), (s.emitted)->GetBufferKind(), "cluster-workitem"); else hgl::render::vulkan::BufferLifecycleAccess::Destroy(s.emitted);
        s.emitted = nullptr;
        s.emitted_handle = BufferHandle();
        s.emitted_rows = 0;
        s.emitted = device->CreateBuffer(kUsage, row_bytes * in.capacity, nullptr,
                                          ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
        if (!s.emitted)
        { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽发射表分配失败"); return false; }
        s.emitted_handle = buffer_manager_->RegisterDeviceBuffer(s.emitted);
        if (!s.emitted_handle.IsValid())
        { hgl::render::vulkan::BufferLifecycleAccess::Destroy(s.emitted); s.emitted=nullptr; MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽发射表登记失败"); return false; }
        s.emitted_rows = in.capacity;
        if (!fill_sentinel(in.capacity))
        { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽发射表预置哨兵失败"); return false; }
    }
    else if (prefill_sentinel && !fill_sentinel(in.capacity))
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽发射表重刷哨兵失败");
        return false;
    }

    // ── 计数表：每批重置 [0, 0, capacity, 0]；槽位固定 16B，不增长 ──
    const uint32_t count_init[kGenCountWords] = { 0u, 0u, in.capacity, 0u };
    if (!s.count)
    {
        s.count = device->CreateBuffer(kUsage, sizeof(count_init), count_init,
                                       ::hgl::render::vulkan::BufferAllocPolicy::CPUVisible);
        if (!s.count)
        { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽计数表分配失败"); return false; }
        s.count_handle = buffer_manager_->RegisterDeviceBuffer(s.count);
        if (!s.count_handle.IsValid())
        { hgl::render::vulkan::BufferLifecycleAccess::Destroy(s.count); s.count=nullptr; MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽计数表登记失败"); return false; }
    }
    else if (!buffer_manager_->WriteDeviceBuffer(s.count_handle, count_init, 0, sizeof(count_init)))
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽计数表重置失败");
        return false;
    }

    s.candidate_count = in.candidate_count;
    s.capacity = in.capacity;
    s.addr_geom_base = in.addr_geometry_base;
    s.geom_base_capacity = in.geometry_base_capacity;
    s.prepared = true;
    s.state = StreamSlot::State::Prepared;
    return true;
}

bool ClusterWorkItemGen::StreamPrepare(uint32_t slot, const ClusterWorkItemGenInput &in,
                                       bool prefill_sentinel)
{
    if (!g_stream_production_enabled.load())
    {
        if (!g_stream_gate_logged.exchange(true))
            MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽流生产未启用（C4 接线未落地，rh5-cull-history R4）：StreamPrepare/StreamRun 拒绝。验证工程需显式调用 ClusterWorkItemGen::SetStreamProductionEnabled(true)。");
        return false;
    }
    if (!pipeline_ || !context_)
    { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 生成核未初始化，StreamPrepare 拒绝"); return false; }
    if (slot >= kStreamSlots)
    { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽号越界：{}", slot); return false; }
    if (streams_[slot].state == StreamSlot::State::Recording ||
        streams_[slot].state == StreamSlot::State::Submitted)
    { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 尚在录制或提交中，拒绝复用", slot); return false; }

    const char *why = nullptr;
    if (!ValidateGenInput(in, why))
    { MLogErrorF(ECSCull,"[ClusterWorkItemGen] StreamPrepare：{}", why); return false; }

    auto *device = context_->GetDevice();
    if (!device)
    { MLogErrorF(ECSCull,"[ClusterWorkItemGen] VkDevice 不可用"); return false; }
    if (!CheckDispatchBound(device, (in.candidate_count + kGenLocalSize - 1) / kGenLocalSize, why))
    { MLogErrorF(ECSCull,"[ClusterWorkItemGen] StreamPrepare：{}", why); return false; }

    return PrepareSlot(streams_[slot], in, prefill_sentinel);
}

bool ClusterWorkItemGen::StreamQuery(uint32_t slot, ClusterWorkItemGenStreamDesc &desc) const
{
    desc = ClusterWorkItemGenStreamDesc{};
    if (slot >= kStreamSlots)
        return false;
    const StreamSlot &s = streams_[slot];
    if (!s.prepared || !s.emitted || !s.count)
        return false;

    const auto *device = context_->GetDevice();
    if (!device)
        return false;

    desc.addr_candidate = buffer_manager_->GetDeviceBufferAddressAligned16(s.candidate_handle).Resolve();
    desc.addr_emitted = buffer_manager_->GetDeviceBufferAddressAligned16(s.emitted_handle).Resolve();
    desc.addr_count = buffer_manager_->GetDeviceBufferAddressAligned16(s.count_handle).Resolve();
    desc.candidate_count = s.candidate_count;
    desc.capacity = s.capacity;
    desc.prepared = true;
    return desc.addr_emitted != 0 && desc.addr_count != 0;
}

bool ClusterWorkItemGen::StreamRecord(uint32_t slot, ::hgl::render::vulkan::CommandBuffer *cmd)
{
    if (!cmd)
    { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 命令缓冲为空", slot); return false; }
    if (slot >= kStreamSlots || streams_[slot].state != StreamSlot::State::Prepared)
    { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 未 Prepare，无法录制派发", slot); return false; }

    for (uint32_t i = 0; i < kStreamSlots; ++i)
        if (streams_[i].recorded_cmd == cmd &&
            (streams_[i].state == StreamSlot::State::Recording ||
             streams_[i].state == StreamSlot::State::Submitted))
        {
            MLogErrorF(ECSCull,"[ClusterWorkItemGen] 命令缓冲已被帧槽 {} 占用", i);
            return false;
        }

    StreamSlot &s = streams_[slot];
    ClusterWorkItemGenStreamDesc desc{};
    if (!StreamQuery(slot, desc))
    { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 地址查询失败", slot); return false; }

    ClusterWorkItemGenPush pc{};
    pc.addr_candidate = desc.addr_candidate;
    pc.addr_emitted = desc.addr_emitted;
    pc.addr_geom_base = s.addr_geom_base;
    pc.addr_count = desc.addr_count;
    pc.candidate_count = desc.candidate_count;
    pc.geom_base_capacity = s.geom_base_capacity;
    pc.mode_flags = 0u;
    pc.reserved = 0u;

    // C03：登记管线的本体 Read 用途；失败即放弃本次录制（帧槽保持未占用）。
    if (!detail::RecordPipelineReadUse(cmd, pipeline_handle_, "cluster-work-item-gen.stream"))
        return false;

    cmd->BindPipeline(pipeline_);
    vkCmdPushConstants(static_cast<VkCommandBuffer>(*cmd), pipeline_->GetPipelineLayout(),
                       VK_SHADER_STAGE_COMPUTE_BIT, 0, kGenPushBytes, &pc);
    // §83.4：候选表 Read / 发射表 Write / 计数表 Write 必须成功登记后才派发。
    if (!RequireComputeUse(cmd, buffer_manager_, s.candidate_handle, ::hgl::render::vulkan::ResourceUsage::Read).Ok()
        || !RequireComputeUse(cmd, buffer_manager_, s.emitted_handle, ::hgl::render::vulkan::ResourceUsage::Write).Ok()
        || !RequireComputeUse(cmd, buffer_manager_, s.count_handle, ::hgl::render::vulkan::ResourceUsage::Write).Ok())
        return false;
    cmd->Dispatch((desc.candidate_count + kGenLocalSize - 1) / kGenLocalSize, 1, 1);
    s.recorded_cmd = cmd;
    s.state = StreamSlot::State::Recording;
    return true;
}

::hgl::render::vulkan::SubmitResult ClusterWorkItemGen::StreamSubmit(uint32_t slot, ::hgl::render::vulkan::Queue &queue,
                                                     ::hgl::render::vulkan::CommandBuffer *cmd,
                                                     const ::hgl::render::vulkan::SemaphoreSubmit *waits,
                                                     uint32_t wait_count,
                                                     const ::hgl::render::vulkan::SemaphoreSubmit *signals,
                                                     uint32_t signal_count)
{
    if (slot >= kStreamSlots || streams_[slot].state != StreamSlot::State::Recording ||
        !cmd || streams_[slot].recorded_cmd != cmd)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 提交与录制不匹配", slot);
        return ::hgl::render::vulkan::SubmitResult::NotSubmitted(queue.GetInstanceId(), "stream-record-mismatch");
    }
    StreamSlot &s = streams_[slot];
    // §83.4：走 wrapper SubmitDetailed，驱动前收口录制并把用途集绑定到本次提交。
    const ::hgl::render::vulkan::SubmitResult sr = queue.SubmitDetailed(cmd, waits, wait_count, signals, signal_count);
    if (sr.IsSubmitted())
    {
        s.token = sr.token;
        s.state = StreamSlot::State::Submitted;
        return sr;
    }
    s.token.Reset();
    // Failed/Unknown（可能已下发）⇒ 冻结槽：Submitted 态但 token 无效，Cancel/Prepare/
    // Retire/Release 全拒，绝不按未提交回滚。NotSubmitted 保持 Recording 供调用方 Cancel。
    if (sr.IsPossiblyIssued())
        s.state = StreamSlot::State::Submitted;
    return sr;
}

bool ClusterWorkItemGen::StreamCancel(uint32_t slot)
{
    if (slot >= kStreamSlots || streams_[slot].state != StreamSlot::State::Recording)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 不处于未提交录制状态", slot);
        return false;
    }
    StreamSlot &s = streams_[slot];
    // R3-E 注入点④：Recording（已录制未提交）状态下重置失败 ⇒ 必须留在 Recording，
    // 不得清空 recorded_cmd、不得退回 Prepared（A4/A5）。
    if (::hgl::render::vulkan::SubmissionFaults::Consume(::hgl::render::vulkan::kSubmissionFaultResetFail))
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 命令缓冲重置失败（injected-reset-fail）", slot);
        return false;
    }
    // §83.4：从未提交的录制取消 ⇒ 请求并确认用途集丢弃，再 reset 命令缓冲（不销毁，
    // 外部 CB 由调用方拥有；自建 CB 仍留在 owned_cmd）。
    s.recorded_cmd->RequestUseDiscard("stream-cancel");
    s.recorded_cmd->ConfirmUseDiscard("stream-cancel");
    if (vkResetCommandBuffer(static_cast<VkCommandBuffer>(*s.recorded_cmd), 0) != VK_SUCCESS)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 命令缓冲重置失败", slot);
        return false;
    }
    s.recorded_cmd = nullptr;
    s.state = StreamSlot::State::Prepared;
    return true;
}

bool ClusterWorkItemGen::StreamTryRetire(uint32_t slot, ::hgl::render::vulkan::Queue &queue)
{
    if (slot >= kStreamSlots || streams_[slot].state != StreamSlot::State::Submitted)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 无待完成提交", slot);
        return false;
    }
    StreamSlot &s = streams_[slot];
    if (!queue.IsSubmissionComplete(s.token))
        return false;
    // R3-E 注入点④：完成后重置失败 ⇒ token 不得清空、状态不得进入 Complete。
    if (::hgl::render::vulkan::SubmissionFaults::Consume(::hgl::render::vulkan::kSubmissionFaultResetFail))
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 完成后命令缓冲重置失败（injected-reset-fail）", slot);
        return false;
    }
    // §83.4：以原队列完成证明收敛用途集（可重提交 CB 保活到所有者确认 reset），
    // 再确认重置并 reset 命令缓冲（不销毁；自建 CB 仍留在 owned_cmd）。
    SettleComputeSubmission(s.recorded_cmd, &queue, s.token, false);
    s.recorded_cmd->ConfirmUseReset("stream-retire");
    if (vkResetCommandBuffer(static_cast<VkCommandBuffer>(*s.recorded_cmd), 0) != VK_SUCCESS)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 完成后命令缓冲重置失败", slot);
        return false;
    }
    s.recorded_cmd = nullptr;
    s.token.Reset();
    s.state = StreamSlot::State::Complete;
    return true;
}

bool ClusterWorkItemGen::StreamWaitOwned(uint32_t slot, uint64_t timeout_ns)
{
    if (timeout_ns == UINT64_MAX)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 等待超时必须有限", slot);
        return false;
    }
    if (slot >= kStreamSlots || streams_[slot].state != StreamSlot::State::Submitted ||
        !streams_[slot].owned_queue)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 没有可恢复的自有队列", slot);
        return false;
    }
    StreamSlot &s = streams_[slot];
    if (!s.owned_queue->WaitLastSubmitFence(true, timeout_ns) ||
        !StreamTryRetire(slot, *s.owned_queue))
        return false;

    hgl::AutoDelete<::hgl::render::vulkan::Queue> finished(s.owned_queue);
    s.owned_queue = nullptr;
    // §83.4：恢复成功（TryRetire 已 reset 并确认用途集）⇒ 释放自建命令缓冲。
    delete s.owned_cmd;
    s.owned_cmd = nullptr;
    return true;
}

bool ClusterWorkItemGen::StreamReadback(uint32_t slot, ClusterWorkItemGenResult &result)
{
    result = ClusterWorkItemGenResult{};
    if (slot >= kStreamSlots || streams_[slot].state != StreamSlot::State::Complete)
    { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} 未完成，无法回读", slot); return false; }

    StreamSlot &s = streams_[slot];
    uint32_t count_read[kGenCountWords] = { 0u, 0u, 0u, 0u };
    {
        const auto *mapped = static_cast<const uint32_t *>(
            buffer_manager_->MapDeviceBuffer(s.count_handle, 0, sizeof(count_read)).Resolve());
        if (!mapped)
        { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} count 映射失败", slot); return false; }
        std::memcpy(count_read, mapped, sizeof(count_read));
        buffer_manager_->UnmapDeviceBuffer(s.count_handle);
    }

    result.candidate_count = s.candidate_count;
    result.count = count_read[0];
    result.overflow = count_read[1];
    result.capacity = count_read[2];
    result.rejected = count_read[3];
    result.overflowed = (result.count > s.capacity);
    if (result.capacity != s.capacity)
    {
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} count 的 capacity 槽被改写（{} ≠ {}）",
                  slot, result.capacity, s.capacity);
        return false;
    }

    const uint32_t row_bytes = uint32_t(sizeof(scene::ssbo::ClusterWorkItem));
    result.emitted.Resize(int(s.capacity));
    if (s.capacity != 0)
    {
        const auto *mapped = static_cast<const scene::ssbo::ClusterWorkItem *>(
            buffer_manager_->MapDeviceBuffer(s.emitted_handle, 0, row_bytes * s.capacity).Resolve());
        if (!mapped)
        { MLogErrorF(ECSCull,"[ClusterWorkItemGen] 帧槽 {} emitted 映射失败", slot); return false; }
        std::memcpy(result.emitted.GetData(), mapped, row_bytes * s.capacity);
        buffer_manager_->UnmapDeviceBuffer(s.emitted_handle);
    }

    result.ran = true;
    return true;
}

bool ClusterWorkItemGen::StreamRun(uint32_t slot, const ClusterWorkItemGenInput &in,
                                   ClusterWorkItemGenResult &result, bool prefill_sentinel)
{
    result = ClusterWorkItemGenResult{};
    if (!StreamPrepare(slot, in, prefill_sentinel))
    { result.error = "帧槽准备失败"; return false; }

    auto *device = context_->GetDevice();
    hgl::AutoDelete<::hgl::render::vulkan::Queue> queue(device->CreateQueue("ClusterWorkItemGen.Stream.Queue", 1));
    if (!queue)
    { result.error = "队列创建失败"; MLogErrorF(ECSCull,"[ClusterWorkItemGen] {}", result.error); return false; }

    bool ok = false;
    {
        // §83.4：自建引擎 compute 命令缓冲，所有权立即交给槽（owned_cmd）。复用
        // Complete/Prepared 槽时先释放上一轮自建 CB（StreamPrepare 已保证非在飞）。
        StreamSlot &s = streams_[slot];
        delete s.owned_cmd;
        s.owned_cmd = device->CreateComputeCommandBuffer("ClusterWorkItemGen.Stream.Cmd");
        ::hgl::render::vulkan::CommandBuffer *cb = s.owned_cmd;
        if (cb)
        {
            bool recorded = false;
            if (cb->Begin() &&
                (recorded = StreamRecord(slot, cb)) &&
                cb->End())
            {
                const ::hgl::render::vulkan::SubmitResult sr = StreamSubmit(slot, *queue, cb, nullptr, 0, nullptr, 0);
                if (!sr.IsSubmitted())
                {
                    if (sr.IsDeterministicNotSubmitted())
                    {
                        StreamCancel(slot);
                        result.error = "compute 提交失败";
                    }
                    else
                    {
                        // PossiblyIssued：槽已冻结，保留队列与自建 CB，绝不在飞销毁。
                        result.error = "compute 提交结果不确定，保留队列和槽";
                        MLogErrorF(ECSCull,"[ClusterWorkItemGen] StreamRun 帧槽 {}：{}", slot, result.error);
                        streams_[slot].owned_queue = queue.Finish();
                        return false;
                    }
                }
                else if (!queue->WaitLastSubmitFence() || !StreamTryRetire(slot, *queue))
                {
                    result.error = "compute 完成无法证明，保留队列和槽";
                    MLogErrorF(ECSCull,"[ClusterWorkItemGen] StreamRun 帧槽 {}：{}", slot, result.error);
                    streams_[slot].owned_queue = queue.Finish();
                    return false;
                }
                else
                    ok = StreamReadback(slot, result);
            }
            else
            {
                if (recorded)
                    StreamCancel(slot);
                result.error = "命令缓冲录制失败";
            }
        }
        else
            result.error = "命令缓冲分配失败";
    }

    if (!ok)
        MLogErrorF(ECSCull,"[ClusterWorkItemGen] StreamRun 帧槽 {} 失败：{}", slot,
                  result.error ? result.error : "unknown");
    return ok;
}
}//namespace hgl::ecs

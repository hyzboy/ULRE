// ============================================================================
// GpuQueryProfiler 实现（详见 VKQueryProfiler.h 头注释）
// ============================================================================

#include<hgl/render/vulkan/VKQueryProfiler.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/VkContractAliases.h>
#include<hgl/debug/DebugChannel.h>

namespace hgl::render::vulkan
{

GpuQueryProfiler *GpuQueryProfiler::active = nullptr;

const char *GpuQueryProfiler::GetStatName(StatType type)
{
    switch(type)
    {
    case StatFragmentShaderInvocations:return "fragment_shader_invocations";
    case StatComputeShaderInvocations: return "compute_shader_invocations";
    case StatTaskShaderInvocations:    return "task_shader_invocations";
    case StatMeshShaderInvocations:    return "mesh_shader_invocations";
    default:                           return "unknown";
    }
}

static void CopyName(char *dst,size_t cap,const char *src)
{
    if(!src){ dst[0]=0; return; }
    size_t i=0;
    for(; i+1<cap && src[i]; i++) dst[i]=src[i];
    dst[i]=0;
}

GpuQueryProfiler::GpuQueryProfiler(Device *device)
{
    for(uint32_t i=0;i<StatCount;i++) stats_result_map[i]=0xFFFFFFFFu;

    const PhysicalDevice *phy = device->GetPhyDevice();
    const VkPhysicalDeviceProperties &props = phy->GetProperties();

    timestamp_period_ns = props.limits.timestampPeriod;
    host_query_reset = phy->GetFeatures12().hostQueryReset != VK_FALSE;
    pipeline_statistics_supported = phy->GetFeatures10().pipelineStatisticsQuery != VK_FALSE;
    timestamp_valid_bits = 0;
    const VkQueueFamilyPropertiesList &families = phy->GetQueueFamilyProperties();
    for (int i = 0; i < families.GetCount(); ++i)
    {
        const VkQueueFamilyProperties &family = families[i];
        if (QueueFamilyTimestampUsable(family.timestampValidBits, family.queueFlags) &&
            family.timestampValidBits > timestamp_valid_bits)
            timestamp_valid_bits = family.timestampValidBits;
    }
    CopyName(device_name,sizeof(device_name),props.deviceName);

    LogInfoF("GpuQueryProfiler: device=\"{}\" timestampPeriod={:.3f} ns timestampValidBits={} hostQueryReset={} pipelineStatistics={}",
            props.deviceName, timestamp_period_ns, timestamp_valid_bits,
            host_query_reset, pipeline_statistics_supported);
}

GpuQueryProfiler::~GpuQueryProfiler()
{
    if(stats_pool) vkDestroyQueryPool(device,stats_pool,nullptr);
    if(scope_pool) vkDestroyQueryPool(device,scope_pool,nullptr);
    if(ts_pool)    vkDestroyQueryPool(device,ts_pool,nullptr);
}

// 测试替身构造：不触碰设备，设备侧操作全部由派生类覆盖。
GpuQueryProfiler::GpuQueryProfiler()
{
    for(uint32_t i=0;i<StatCount;i++) stats_result_map[i]=0xFFFFFFFFu;
    timestamp_period_ns = 1.0;
    timestamp_valid_bits = 64;
    host_query_reset = true;
    enabled = true;
}

// ── 设备侧操作接缝（真实实现）─────────────────────────────────────────────

VkResult GpuQueryProfiler::ReadTimestampResults(uint32_t slot,uint32_t pass_count,uint64_t *buf)
{
    return vkGetQueryPoolResults(device,ts_pool,
        slot*kMaxPassesPerFrame*2, pass_count*2,
        sizeof(uint64_t)*kMaxPassesPerFrame*4, buf, sizeof(uint64_t)*2,
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
}

VkResult GpuQueryProfiler::ReadScopeTimestampResults(uint32_t slot,uint32_t scope_count,uint64_t *buf)
{
    if(!scope_pool || scope_count==0) return VK_SUCCESS;
    return vkGetQueryPoolResults(device,scope_pool,
        slot*kMaxScopesPerFrame*2, scope_count*2,
        sizeof(uint64_t)*kMaxScopesPerFrame*4, buf, sizeof(uint64_t)*2,
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
}

VkResult GpuQueryProfiler::ReadStatsResults(uint32_t slot,uint32_t pass_count,uint64_t *buf)
{
    return vkGetQueryPoolResults(device,stats_pool,
        slot*kMaxPassesPerFrame, pass_count,
        sizeof(uint64_t)*kMaxPassesPerFrame*(1+StatCount+1), buf, sizeof(uint64_t)*(stats_result_count+1),
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
}

bool GpuQueryProfiler::IsSubmissionComplete(Queue *queue,const GpuSubmissionToken &token,uint64_t generation)
{
    (void)generation; // 代际仅供测试替身/可追溯；判据来自提交凭据的身份全等校验
    if(!token.IsValid())
        return false;                 // 无凭据 ⇒ 无证据 ⇒ 不复用（安全丢样）

    // 首选 tracker：它不解引用 wrapper 指针，因此 ForgetSubmitQueue 或 wrapper 析构后
    // 仍能证明完成；tracker 生命周期晚于所有 wrapper（§4.1），不存在悬垂读取。
    if(submit_tracker)
    {
        const SubmissionQueryResult verdict=submit_tracker->QueryToken(token);
        if(verdict==SubmissionQueryResult::Complete)
            return true;
        if(verdict!=SubmissionQueryResult::Error)
            return false;             // Pending/Invalid/DeviceLost ⇒ 无证明，绝不猜测
    }

    // 回退（无 tracker 的接入方式，例如未注册环的测试/替身路径）：走 wrapper 的非阻塞判定
    return queue && !queue->IsDeviceLost() && queue->IsSubmissionComplete(token);
}

void GpuQueryProfiler::ForgetSubmitQueue(Queue *queue)
{
    if(submit_queue==queue)
        submit_queue=nullptr;
    for(uint32_t i=0;i<kFrameSlots;++i)
    {
        if(slots[i].submit_queue==queue)
            slots[i].submit_queue=nullptr;
        for(uint32_t p=0;p<slots[i].pass_count;++p)
            if(slots[i].passes[p].submit_queue==queue)
                slots[i].passes[p].submit_queue=nullptr;
    }
}

void GpuQueryProfiler::CmdBeginPassQueries(VkCommandBuffer cb,PassSlot &ps)
{
    vkCmdResetQueryPool(cb,ts_pool,ps.ts_first,2);
    vkCmdWriteTimestamp(cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,ts_pool,ps.ts_first);
    if(ps.has_stats)
    {
        vkCmdResetQueryPool(cb,stats_pool,ps.stats_index,1);
        vkCmdBeginQuery(cb,stats_pool,ps.stats_index,0);
    }
}

void GpuQueryProfiler::CmdEndPassQueries(VkCommandBuffer cb,PassSlot &ps)
{
    if(ps.has_stats)
        vkCmdEndQuery(cb,stats_pool,ps.stats_index);
    vkCmdWriteTimestamp(cb,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,ts_pool,ps.ts_first+1);
}

// ── 池创建：timestamp 必建；stats 依特性/建池结果逐级降配 ──────────────────

static const VkQueryPipelineStatisticFlagBits kStatBits[static_cast<int>(GpuQueryProfiler::StatCount)] =
{
    VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT,
    VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT,
    VK_QUERY_PIPELINE_STATISTIC_TASK_SHADER_INVOCATIONS_BIT_EXT,
    VK_QUERY_PIPELINE_STATISTIC_MESH_SHADER_INVOCATIONS_BIT_EXT,
};

bool GpuQueryProfiler::InitPools(Device *device_)
{
    device = device_->GetDevice();

    // 首次初始化使用 host 复位；运行期仅在命令缓冲中复位。
    if(!device_->GetPhyDevice()->GetFeatures12().hostQueryReset)
    {
        LogErrorF("GpuQueryProfiler: 设备不支持 hostQueryReset，禁用 GPU 查询采样");
        return false;
    }

    VkQueryPoolCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;

    // timestamp：一对/pass × pass 上限 × 帧槽
    ci.queryType   = VK_QUERY_TYPE_TIMESTAMP;
    ci.queryCount  = kFrameSlots * kMaxPassesPerFrame * 2;
    if(vkCreateQueryPool(device,&ci,nullptr,&ts_pool)!=VK_SUCCESS)
    {
        LogErrorF("GpuQueryProfiler: timestamp QueryPool 创建失败");
        return false;
    }

    // 查询池新建后各查询处于“未初始化”态，必须先复位才能首次使用（VUID-00830）
    vkResetQueryPool(device,ts_pool,0,static_cast<uint32_t>(kTotalPassQueries));

    {
        VkQueryPoolCreateInfo scope_ci{};
        scope_ci.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        scope_ci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        scope_ci.queryCount = static_cast<uint32_t>(kTotalScopeQueries);
        if (vkCreateQueryPool(device, &scope_ci, nullptr, &scope_pool) == VK_SUCCESS)
            vkResetQueryPool(device, scope_pool, 0, static_cast<uint32_t>(kTotalScopeQueries));
        else
        {
            scope_pool = VK_NULL_HANDLE;
            LogInfoF("GpuQueryProfiler: scope timestamp QueryPool 创建失败，仅保留 Pass 时间戳");
        }
    }

    if(!device_->GetPhyDevice()->GetFeatures10().pipelineStatisticsQuery)
    {
        LogInfoF("GpuQueryProfiler: 设备不支持 pipelineStatisticsQuery，仅采集 timestamp");
        return true;
    }

    // 只请求与 mesh shader 绘制兼容的位（见头文件 07076 注释）；
    // VUID-07069：未启用 meshShaderQueries 时不得请求 task/mesh 位 —— 校验层在
    // **首次建池**就会判错，不能只靠失败后重试（重试前的那次 VUID 已被记录）。
    // 本工程在 VKDeviceCreator 里把设备支持的 mesh 特性原样启用，故此处读支持值即可。
    VkQueryPipelineStatisticFlags stat_flags =
        VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT
      | VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;

    if(device_->GetPhyDevice()->GetMeshShaderFeatures().meshShaderQueries)
        stat_flags |= VK_QUERY_PIPELINE_STATISTIC_TASK_SHADER_INVOCATIONS_BIT_EXT
                    | VK_QUERY_PIPELINE_STATISTIC_MESH_SHADER_INVOCATIONS_BIT_EXT;

    VkQueryPoolCreateInfo sci{};
    sci.sType      = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    sci.queryType  = VK_QUERY_TYPE_PIPELINE_STATISTICS;
    sci.queryCount = kFrameSlots * kMaxPassesPerFrame;
    sci.pipelineStatistics = stat_flags;

    // 建池仍可能因其他原因失败（位不受支持等）：去掉 task/mesh 位重试
    if(vkCreateQueryPool(device,&sci,nullptr,&stats_pool)!=VK_SUCCESS)
    {
        sci.pipelineStatistics &= ~(VK_QUERY_PIPELINE_STATISTIC_TASK_SHADER_INVOCATIONS_BIT_EXT
                                  | VK_QUERY_PIPELINE_STATISTIC_MESH_SHADER_INVOCATIONS_BIT_EXT);
        if(vkCreateQueryPool(device,&sci,nullptr,&stats_pool)!=VK_SUCCESS)
        {
            LogInfoF("GpuQueryProfiler: statistics QueryPool 创建失败，仅采集 timestamp");
            stats_pool = VK_NULL_HANDLE;
            return true;
        }
    }

    // 结果映射：统计结果按 bit 升序排列；为每个已请求位计算下标
    {
        uint32_t index=0;
        for(uint32_t bit=0; bit<32; bit++)
        {
            const VkQueryPipelineStatisticFlagBits flag = static_cast<VkQueryPipelineStatisticFlagBits>(1u<<bit);
            if(!(sci.pipelineStatistics & flag)) continue;
            for(uint32_t s=0;s<StatCount;s++)
                if(kStatBits[s]==flag) stats_result_map[s]=index;
            index++;
        }
        stats_result_count = index;
    }

    vkResetQueryPool(device,stats_pool,0,kFrameSlots*kMaxPassesPerFrame);

    LogInfoF("GpuQueryProfiler: pipeline statistics 已启用（{} 个计数器）",stats_result_count);
    return true;
}

GpuQueryProfiler *GpuQueryProfiler::Create(Device *device)
{
    if(active) return active;

    GpuQueryProfiler *profiler = new GpuQueryProfiler(device);

    if(!profiler->InitPools(device))
    {
        delete profiler;
        return(nullptr);
    }

    active = profiler;
    return profiler;
}

void GpuQueryProfiler::DestroyActive()
{
    if(!active) return;

    delete active;
    active = nullptr;
}

// ── 录制钩子 ───────────────────────────────────────────────────────────────

void GpuQueryProfiler::CmdResetScopeQueries(VkCommandBuffer cb,uint32_t first,uint32_t count)
{
    vkCmdResetQueryPool(cb, scope_pool, first, count);
}

void GpuQueryProfiler::CmdWriteScopeTimestamp(VkCommandBuffer cb,uint32_t query,bool end)
{
    vkCmdWriteTimestamp(cb, end ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        scope_pool, query + (end ? 1u : 0u));
}

bool GpuQueryProfiler::BeginScopeRecording(VkCommandBuffer cb)
{
    if (!cb || !enabled || !IsScopeSupported() || !SlotWritable(write_slot))
        return false;
    const QueryResetRange range = ScopeResetRange(write_slot);
    if (!range.IsValid())
        return false;
    CmdResetScopeQueries(cb, range.first, range.count);
    FrameSlot &fs = slots[write_slot];
    fs.conflicting_submission = false;
    for (uint32_t i = 0; i < kMaxScopesPerFrame; ++i)
    {
        fs.scopes[i] = ScopeSlot{};
    }
    fs.scope_count = 0;
    scope_reset_cmd = cb;
    ++scope_generation;
    return true;
}

GpuQueryProfiler::GpuScopeHandle GpuQueryProfiler::BeginGpuScope(VkCommandBuffer cb, uint32_t metric_id,
                                                                 uint64_t correlation)
{
    GpuScopeHandle invalid;
    if (!cb || !enabled || !IsScopeSupported() || !SlotWritable(write_slot) ||
        scope_reset_cmd != cb || scope_generation == 0)
        return invalid;
    FrameSlot &fs = slots[write_slot];
    if (fs.scope_count >= kMaxScopesPerFrame)
        return invalid;
    const uint32_t scope = fs.scope_count;
    const uint32_t query = ScopeTimestampIndex(write_slot, scope);
    CmdWriteScopeTimestamp(cb, query, false);
    ScopeSlot &slot = fs.scopes[scope];
    slot.generation = scope_generation;
    slot.metric_id = metric_id;
    slot.correlation = correlation;
    slot.cmd_buf = cb;
    slot.recording = true;
    fs.scope_count++;
    return {scope_generation, write_slot, scope};
}

bool GpuQueryProfiler::EndGpuScope(const GpuScopeHandle &handle, VkCommandBuffer cb)
{
    if (!handle.IsValid() || !cb || !enabled || !IsScopeSupported() || handle.slot != write_slot ||
        handle.generation != scope_generation || !SlotWritable(write_slot))
        return false;
    FrameSlot &fs = slots[write_slot];
    if (handle.scope >= fs.scope_count)
        return false;
    ScopeSlot &slot = fs.scopes[handle.scope];
    if (!slot.recording || slot.cmd_buf != cb || slot.generation != handle.generation)
        return false;
    CmdWriteScopeTimestamp(cb, ScopeTimestampIndex(write_slot, handle.scope), true);
    slot.recording = false;
    return true;
}

void GpuQueryProfiler::PassBegin(VkCommandBuffer cb,const char *name,uint32_t width,uint32_t height)
{
    if(!enabled || !IsTimestampSupported()) return;

    FrameSlot &fs = slots[write_slot];
    if(fs.submitted || fs.awaiting_retirement) return; // 已提交或待退休：本帧丢弃记录（不覆盖 GPU 仍在用的查询）
    if(fs.pass_count >= kMaxPassesPerFrame) return;   // pass 数超上限：不记录（避免未闭合查询）

    if(fs.pass_count==0 && fs.queries_dirty)
    {
        // 缺少提交证据的脏槽不能通过重录隐式复位。
        fs.awaiting_retirement = true;
        return;
    }

    fs.queries_dirty = true;

    const uint32_t pi = fs.pass_count;
    PassSlot &ps = fs.passes[pi];

    ps.ts_first    = write_slot*kMaxPassesPerFrame*2 + pi*2;
    ps.stats_index = write_slot*kMaxPassesPerFrame + pi;
    ps.cmd_buf     = cb;
    ps.submit_token.Reset();
    ps.submit_queue = nullptr;
    ps.width=width; ps.height=height;
    CopyName(ps.name,sizeof(ps.name),name);

    ps.has_stats = (stats_pool!=VK_NULL_HANDLE);
    CmdBeginPassQueries(cb,ps);

    ps.recording = true;
    fs.pass_count++;
    if (ULRE_DEBUG_ON(Perf))
        LogInfoF("GpuQueryProfiler: PassBegin [{}] pi={} slot={} cb={:p}", name, pi, write_slot, (void*)cb);
}

void GpuQueryProfiler::PassEnd(VkCommandBuffer cb)
{
    if(!enabled) return;

    FrameSlot &fs = slots[write_slot];
    if(fs.submitted || fs.awaiting_retirement || fs.pass_count==0) return;

    // 独立 compute 录制可能插入尚未闭合的 graphics pass，不能只检查全局最后一个 pass。
    for(uint32_t p=fs.pass_count;p>0;--p)
    {
        PassSlot &ps = fs.passes[p-1];
        if(!ps.recording || ps.cmd_buf!=cb)
            continue;
        ps.recording = false;
        CmdEndPassQueries(cb,ps);
        if (ULRE_DEBUG_ON(Perf))
            LogInfoF("GpuQueryProfiler: PassEnd [{}] pi={} slot={} cb={:p}", ps.name, p-1, write_slot, (void*)cb);
        return;
    }
}

static bool SameSubmissionToken(const GpuSubmissionToken &a,const GpuSubmissionToken &b)
{
    return a.submitted == b.submitted && a.queue_instance == b.queue_instance &&
           a.device_generation == b.device_generation && a.submit_serial == b.submit_serial &&
           a.fence_index == b.fence_index;
}

void GpuQueryProfiler::CommandBufferSubmitted(VkCommandBuffer cb,Queue *queue,const GpuSubmissionToken &token)
{
    if(!token.IsValid())
        return;
    if(queue)
        submit_tracker = queue->GetSubmissionTracker();

    FrameSlot &fs = slots[write_slot];
    if(!SlotWritable(write_slot))
        return;
    for(uint32_t p=0;p<fs.pass_count;++p)
    {
        PassSlot &ps = fs.passes[p];
        if(ps.cmd_buf!=cb)
            continue;
        if(ps.submit_token.IsValid() && !SameSubmissionToken(ps.submit_token,token))
        {
            fs.conflicting_submission = true;
            continue;
        }
        if(!ps.submit_token.IsValid())
        {
            ps.submit_token = token;
            ps.submit_queue = queue;
            ps.timestamp_valid_bits = queue ? queue->GetTimestampValidBits() : timestamp_valid_bits;
        }
    }
    for(uint32_t s=0;s<fs.scope_count;++s)
    {
        ScopeSlot &ss = fs.scopes[s];
        if(ss.cmd_buf!=cb)
            continue;
        if(ss.submit_token.IsValid() && !SameSubmissionToken(ss.submit_token,token))
        {
            fs.conflicting_submission = true;
            continue;
        }
        if(!ss.submit_token.IsValid())
        {
            ss.submit_token = token;
            ss.submit_queue = queue;
            ss.timestamp_valid_bits = queue ? queue->GetTimestampValidBits() : timestamp_valid_bits;
        }
    }
}

bool GpuQueryProfiler::IsSlotComplete(const FrameSlot &fs)
{
    if(fs.conflicting_submission)
        return false;
    if(!IsSubmissionComplete(fs.submit_queue,fs.submit_token,fs.submit_generation))
        return false;
    for(uint32_t p=0;p<fs.pass_count;++p)
    {
        const PassSlot &ps = fs.passes[p];
        if(!ps.submit_token.IsValid()
         || !IsSubmissionComplete(ps.submit_queue,ps.submit_token,fs.submit_generation))
            return false;
    }
    for(uint32_t s=0;s<fs.scope_count;++s)
    {
        const ScopeSlot &ss = fs.scopes[s];
        if(!ss.submit_token.IsValid()
         || !IsSubmissionComplete(ss.submit_queue,ss.submit_token,fs.submit_generation))
            return false;
    }
    return true;
}

bool GpuQueryProfiler::CancelUnsubmittedRecording()
{
    if (!SlotWritable(write_slot))
        return false;
    FrameSlot &fs = slots[write_slot];
    if (fs.conflicting_submission)
        return false;
    for (uint32_t i = 0; i < fs.scope_count; ++i)
        if (fs.scopes[i].submit_token.IsValid())
            return false;
    for (uint32_t i = 0; i < fs.pass_count; ++i)
        if (fs.passes[i].submit_token.IsValid())
            return false;
    for (uint32_t i = 0; i < fs.scope_count; ++i)
        fs.scopes[i] = ScopeSlot{};
    for (uint32_t i = 0; i < fs.pass_count; ++i)
        fs.passes[i].recording = false;
    fs.pass_count = 0;
    fs.scope_count = 0;
    fs.queries_dirty = false;
    scope_reset_cmd = VK_NULL_HANDLE;
    ++scope_generation;
    return true;
}

bool GpuQueryProfiler::BeginLogicalFrame(uint64_t session, uint64_t frame)
{
    if (session == 0 || frame == 0 || pending_logical_key)
        return false;
    pending_logical_key = true;
    pending_profile_session = session;
    pending_profile_frame = frame;
    return true;
}

bool GpuQueryProfiler::AbortLogicalFrame()
{
    if (!pending_logical_key)
        return false;
    const bool cancelled = CancelUnsubmittedRecording();
    // Always release the logical identity. If the physical slot is blocked, its
    // queries remain quarantined by the normal slot state; keeping pending_logical_key
    // would reject every future logical frame forever.
    pending_logical_key = false;
    pending_profile_session = 0;
    pending_profile_frame = 0;
    return cancelled;
}

bool GpuQueryProfiler::SealLogicalFrame(Queue *queue, const GpuSubmissionToken &token, bool has_submission)
{
    if (!pending_logical_key)
        return false;
    if (!has_submission)
    {
        allow_empty_seal = true;
        const bool sealed = FrameSubmitted(nullptr, GpuSubmissionToken{});
        allow_empty_seal = false;
        return sealed;
    }
    if (!token.IsValid())
        return false;
    return FrameSubmitted(queue, token);
}

bool GpuQueryProfiler::FrameSubmitted(Queue *queue,const GpuSubmissionToken &token)
{
    // 回收推进与可写槽解耦：无论本帧能否记录，都先非阻塞轮询 FIFO 并释放已证明完成的待退休槽。
    // 旧实现在环满（write_slot 仍 submitted）时提前 return，永远不再 Collect，造成永久卡死。
    Collect();

    // 记录本次提交的证据权威（tracker 由 Queue 从设备属性取得，生命周期晚于 wrapper）。
    // 与 SetSubmitQueue 不同：这里每次帧边界都刷新，保证 ForgetSubmitQueue 后仍能凭 token 证明。
    if(queue)
        submit_tracker = queue->GetSubmissionTracker();

    FrameSlot &fs = slots[write_slot];
    if(!SlotWritable(write_slot))
    {
        // 无可写槽（GPU 落后整环或物理槽待退休）：本帧安全丢样，绝不 host reset 在飞查询。
        // 回收仍由上面的 Collect 持续轮询，GPU 恢复后自动续录。
        // The logical identity belongs to this rejected frame and must not poison the next one.
        pending_logical_key = false;
        pending_profile_session = 0;
        pending_profile_frame = 0;
        ++blocked_frame_count;
        if((blocked_frame_count & 0xFFu)==1)
            LogWarningF("GpuQueryProfiler: 无可写查询槽，安全丢样（累计 {} 帧）",
                (unsigned long long)blocked_frame_count);
        return false;
    }

    if(!token.IsValid())
    {
        // 没有凭据也必须封存槽位，不能覆盖可能已由独立队列提交的查询。
        // 显式声明的空帧/无 Present 逻辑帧允许无提交凭据完成。
        if(!allow_empty_seal)
        {
            ++unproven_frame_count;
            if((unproven_frame_count & 0xFFu)==1)
                LogWarningF("GpuQueryProfiler: 帧边界缺少提交凭据，安全丢样（累计 {} 帧）",
                    (unsigned long long)unproven_frame_count);
        }
    }

    fs.frame_id    = frame_counter++;
    if (pending_logical_key)
    {
        fs.profile_session = pending_profile_session;
        fs.profile_frame = pending_profile_frame;
        pending_logical_key = false;
        pending_profile_session = 0;
        pending_profile_frame = 0;
    }
    else
    {
        fs.profile_session = 0;
        fs.profile_frame = 0;
    }
    fs.submit_token = token;
    fs.submit_queue = queue ? queue : submit_queue;
    fs.submit_generation = ++submit_generation_counter;
    fs.in_fifo     = true;

    fifo[(fifo_head+fifo_count)%kFrameSlots] = write_slot;
    fs.submitted = true;
    fifo_count++;

    scope_reset_cmd = VK_NULL_HANDLE;
    write_slot = (write_slot+1)%kFrameSlots;
    return true;
}

// ── 非阻塞回收 ─────────────────────────────────────────────────────────────

uint32_t GpuQueryProfiler::BuildFrameMetric(const uint64_t *ts_buf,const uint64_t *st_buf,
    const PassDesc *descs,uint32_t pass_count,uint32_t stats_result_count,
    const uint32_t *stats_result_map,double timestamp_period_ns,
    uint64_t frame_id,FrameMetric &out,uint32_t timestamp_valid_bits)
{
    out = FrameMetric();
    out.frame_id = frame_id;

    if(pass_count > kMaxPassesPerFrame) pass_count = kMaxPassesPerFrame;

    uint32_t n = 0;
    for(uint32_t i=0;i<pass_count;i++)
    {
        // timestamp 决定 pass 是否计入本帧；stats 作为可选增强独立判定，避免驱动未写入
        // stats availability 时连带丢弃有效的 GPU 耗时。
        if(ts_buf[i*4+1]==0 || ts_buf[i*4+3]==0) continue;
        const bool want_stats = (st_buf!=nullptr) && descs[i].has_stats;
        const bool stats_ready = want_stats
            && (st_buf[i*(stats_result_count+1)+stats_result_count]!=0);

        const uint32_t valid_bits = descs[i].timestamp_valid_bits ? descs[i].timestamp_valid_bits : timestamp_valid_bits;
        const GpuTimestampCapabilities caps{valid_bits, timestamp_period_ns};
        uint64_t delta_ns = 0;
        if(!ConvertGpuTimestampDelta(ts_buf[i*4+0], ts_buf[i*4+2], caps, delta_ns))
            continue;

        PassMetric &pm = out.passes[n++];
        pm.name    = AnsiString(descs[i].name?descs[i].name:"");
        pm.width   = descs[i].width;
        pm.height  = descs[i].height;
        pm.gpu_ms = static_cast<double>(delta_ns) / 1.0e6;
        out.total_gpu_ms += pm.gpu_ms;

        if(stats_ready)
        {
            const uint64_t *row = st_buf + i*(stats_result_count+1);
            for(uint32_t s=0;s<StatCount;s++)
            {
                const uint32_t r = stats_result_map[s];
                pm.stats[s] = (r<stats_result_count) ? row[r] : 0;
            }
            pm.has_stats = true;
        }
    }

    out.pass_count = n;
    out.dropped_pass_count = pass_count - n;
    return n;
}

bool GpuQueryProfiler::BumpCollectAttempt(FrameSlot &fs)
{
    // collect_attempts 由 Collect() 在每次帧边界为 FIFO 中所有在飞槽统一累加，
    // 此处只判定是否已到强收上限。
    if(fs.collect_attempts < kMaxCollectAttempts)
        return false;                       // 还有重试窗口：下一帧再轮询
    fs.queries_dirty = true;                // 强收：残余查询延后到槽位复用时复位
    return true;                            // 允许出队（队头不再被卡死）
}

bool GpuQueryProfiler::CollectSlot(uint32_t slot_index)
{
    FrameSlot &fs = slots[slot_index];

    if(fs.pass_count==0 && fs.scope_count==0)
    {
        // 空逻辑帧也保留原 FrameKey，便于无 Present/仅计算/失败帧按 key 收尾。
        if (fs.profile_session != 0 && fs.profile_frame != 0)
        {
            FrameMetric empty;
            empty.frame_id = fs.frame_id;
            empty.profile_session = fs.profile_session;
            empty.profile_frame = fs.profile_frame;
            PushHistory(empty);
        }
        return true;
    }

    // Resets are recorded in the command buffers. Before their submission
    // completes, available results may still belong to an earlier use of the slot.
    if(!IsSlotComplete(fs))
    {
        if(!BumpCollectAttempt(fs))
            return false;
        fs.awaiting_retirement = true;
        return true;
    }

    // timestamp 结果：每个 u64 查询后跟一个 availability u64。
    // 带 VK_QUERY_RESULT_WITH_AVAILABILITY_BIT 时 VK_NOT_READY 是**合法返回**：
    // 整批值未必全部有效，但逐查询可用位已写入缓冲 ⇒ 允许部分回收。
    uint64_t ts_buf[kMaxPassesPerFrame*4]{};
    const VkResult ts_r = fs.pass_count>0 ? ReadTimestampResults(slot_index,fs.pass_count,ts_buf) : VK_SUCCESS;

    const bool ts_usable = (ts_r==VK_SUCCESS || ts_r==VK_NOT_READY);
    if(!ts_usable)
    {
        // 真错误（例如 VK_ERROR_DEVICE_LOST）：也计入重试上限，避免无限等待
        LogErrorF("GpuQueryProfiler: ts_r={}", (int)ts_r);
        return BumpCollectAttempt(fs);
    }

    uint64_t st_buf[kMaxPassesPerFrame*(1+GpuQueryProfiler::StatCount+1)]{};
    bool st_usable = true;
    if(stats_pool)
    {
        const VkResult st_r = ReadStatsResults(slot_index,fs.pass_count,st_buf);
        if(st_r!=VK_SUCCESS && st_r!=VK_NOT_READY)
        {
            st_usable = false;      // 本次统计不可读；timestamp 子集仍可回收

            static int limit_str = 0;
            if(limit_str++ < 10)
            {
                LogErrorF("GpuQueryProfiler: st_r={} for slot={}, pass_count={}", (int)st_r, slot_index, fs.pass_count);
                for(uint32_t p=0; p<fs.pass_count; ++p)
                {
                    uint64_t single_st[16]{};
                    VkResult single_r = vkGetQueryPoolResults(device, stats_pool,
                        slot_index*kMaxPassesPerFrame + p, 1,
                        sizeof(single_st), single_st, sizeof(uint64_t)*(stats_result_count+1),
                        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
                    LogErrorF("  pass[{}]={} has_stats={} recording={} single_r={} avail={}",
                        p, fs.passes[p].name, (int)fs.passes[p].has_stats, (int)fs.passes[p].recording,
                        (int)single_r, (unsigned long long)single_st[stats_result_count]);
                    if(single_r == VK_SUCCESS)
                    {
                        for(uint32_t s=0; s<stats_result_count; ++s)
                            LogErrorF("    stat[{}]={}", s, (unsigned long long)single_st[s]);
                    }
                }
            }
        }
    }

    // 装配本帧可用子集（timestamp 全可用 ⇒ dropped==0 即完整帧；stats 独立降级）
    PassDesc descs[kMaxPassesPerFrame];
    for(uint32_t i=0;i<fs.pass_count;i++)
    {
        descs[i].name      = fs.passes[i].name;
        descs[i].width     = fs.passes[i].width;
        descs[i].height    = fs.passes[i].height;
        descs[i].has_stats = fs.passes[i].has_stats;
        descs[i].timestamp_valid_bits = fs.passes[i].timestamp_valid_bits;
    }
    FrameMetric metric;
    const uint32_t avail = BuildFrameMetric(ts_buf,st_usable?st_buf:nullptr,descs,
        fs.pass_count,stats_result_count,stats_result_map,timestamp_period_ns,
        fs.frame_id,metric,timestamp_valid_bits);
    metric.profile_session = fs.profile_session;
    metric.profile_frame = fs.profile_frame;

    uint32_t scope_avail = 0;
    if (fs.scope_count > 0)
    {
        uint64_t scope_buf[kMaxScopesPerFrame*4]{};
        const VkResult scope_r = ReadScopeTimestampResults(slot_index, fs.scope_count, scope_buf);
        const bool scope_usable = (scope_r == VK_SUCCESS || scope_r == VK_NOT_READY);
        for (uint32_t si = 0; si < fs.scope_count; ++si)
        {
            ScopeMetric &sm = metric.scopes[metric.scope_count++];
            sm.metric_id = fs.scopes[si].metric_id;
            sm.correlation = fs.scopes[si].correlation;
            const uint64_t *row = scope_buf + si * 4;
            if (scope_usable && row[1] != 0 && row[3] != 0)
            {
                const uint32_t valid_bits = fs.scopes[si].timestamp_valid_bits
                    ? fs.scopes[si].timestamp_valid_bits : timestamp_valid_bits;
                const GpuTimestampCapabilities caps{valid_bits, timestamp_period_ns};
                uint64_t delta_ns = 0;
                if (ConvertGpuTimestampDelta(row[0], row[2], caps, delta_ns))
                {
                    sm.gpu_ms = static_cast<double>(delta_ns) / 1.0e6;
                    sm.valid = true;
                    ++scope_avail;
                    continue;
                }
            }
            ++metric.dropped_scope_count;
        }
    }

    const bool complete = (avail==fs.pass_count) && (ts_r==VK_SUCCESS) &&
                          (metric.dropped_scope_count == 0);
    if(!complete)
    {
        for(uint32_t i=0; i<fs.pass_count; ++i)
        {
            const bool ts_ok = (ts_buf[i*4+1] != 0 && ts_buf[i*4+3] != 0);
            if (!ts_ok && ULRE_DEBUG_ON(Perf))
            {
                LogInfoF("GpuQueryProfiler: slot={} pass[{}]={} timestamp NOT READY",
                    slot_index, i, fs.passes[i].name);
            }
        }

        if(!BumpCollectAttempt(fs))
        {
            if (ULRE_DEBUG_ON(Perf))
                LogInfoF("GpuQueryProfiler: slot={} not ready (avail={}/{}, attempt={}); keep in fifo",
                        slot_index,avail,fs.pass_count,fs.collect_attempts);
            return false;       // 保序：队头等下一帧
        }

        // 重试超限：强收可用子集出队，防止队头无限滞留。
        // 逻辑记录已收，但物理槽能否复用取决于 GPU 完成证据，而非计数阈值：
        if(IsSlotComplete(fs))
        {
            fs.queries_dirty = false;
            fs.awaiting_retirement = false;
        }
        else
        {
            // 无完成证据：保持脏标记与待退休，绝不 host reset 在飞查询、绝不复用
            fs.queries_dirty = true;
            fs.awaiting_retirement = true;
        }
        if(avail>0 || metric.scope_count>0)
        {
            metric.partial = true;
            PushHistory(metric);
        }
        static int limit_pt = 0;
        if(limit_pt++ < 10)
        {
            LogWarningF("GpuQueryProfiler: slot={} frame={} 回收超限，强收 partial={}/{}（丢 {} 个 pass，待退休={}）",
                slot_index,(unsigned long long)fs.frame_id,avail,fs.pass_count,metric.dropped_pass_count,(int)fs.awaiting_retirement);
        }
        return true;            // 逻辑出队；槽位复用由完成证据门控
    }

    PushHistory(metric);

    // Query availability does not prove that the submission has completed.
    if(IsSlotComplete(fs))
    {
        fs.queries_dirty = false;
        fs.awaiting_retirement = false;
    }
    else
    {
        fs.queries_dirty = true;
        fs.awaiting_retirement = true;
    }

    return true;
}

void GpuQueryProfiler::Collect()
{
    ReclaimRetired();

    // 对 FIFO 中全部在飞槽各记一次轮询：队头未就绪时后面的槽也在同步变老，
    // 否则队头被强收后下一槽才从 0 attempts 重新计数，会拖过 write_slot 回绕点。
    for(uint32_t k=0;k<fifo_count;++k)
    {
        const uint32_t si=fifo[(fifo_head+k)%kFrameSlots];
        if(slots[si].collect_attempts<kMaxCollectAttempts)
            ++slots[si].collect_attempts;
    }

    while(fifo_count>0)
    {
        const uint32_t si = fifo[fifo_head];

        if(!CollectSlot(si)) break;       // 保序：最老帧未完成则等下一轮

        FrameSlot &fs = slots[si];
        fs.submitted  = false;
        fs.in_fifo    = false;
        if(!fs.awaiting_retirement)
        {
            fs.pass_count = 0;
            fs.scope_count = 0;
            fs.conflicting_submission = false;
            for (uint32_t i = 0; i < kMaxScopesPerFrame; ++i)
                fs.scopes[i] = ScopeSlot{};
        }
        fs.collect_attempts = 0;
        for(uint32_t i=0;i<kMaxPassesPerFrame;i++)
            fs.passes[i].recording = false;

        fifo_head = (fifo_head+1)%kFrameSlots;
        fifo_count--;
    }
}

void GpuQueryProfiler::ReclaimRetired()
{
    // 待退休槽：逻辑记录已强收，但物理查询可能仍在 GPU 执行。
    // 仅在取得全部提交的完成证据后释放槽位，绝不以计数阈值代替完成证明。
    for(uint32_t i=0;i<kFrameSlots;i++)
    {
        FrameSlot &fs = slots[i];
        if(!fs.awaiting_retirement) continue;
        if(!IsSlotComplete(fs)) continue;

        fs.queries_dirty = false;
        fs.awaiting_retirement = false;
        fs.submitted = false;
        fs.in_fifo = false;
        fs.pass_count = 0;
        fs.scope_count = 0;
        fs.conflicting_submission = false;
        for (uint32_t p = 0; p < kMaxScopesPerFrame; ++p)
            fs.scopes[p] = ScopeSlot{};
        fs.collect_attempts = 0;
        for(uint32_t p=0;p<kMaxPassesPerFrame;p++)
            fs.passes[p].recording = false;
    }
}

bool GpuQueryProfiler::SlotWritable(uint32_t slot)const
{
    const FrameSlot &fs = slots[slot];
    return !fs.submitted && !fs.awaiting_retirement;
}

// ── 历史读取 ───────────────────────────────────────────────────────────────

void GpuQueryProfiler::PushHistory(const FrameMetric &metric)
{
    hgl::MutexLock lock(&history_mutex);
    history[history_head] = metric;
    history_head = (history_head+1)%kHistoryFrames;
    if(history_count < kHistoryFrames) history_count++;
}

const GpuQueryProfiler::FrameMetric *GpuQueryProfiler::GetHistory(uint32_t index)const
{
    if(index >= history_count) return(nullptr);

    const uint32_t oldest = (history_head + kHistoryFrames - history_count)%kHistoryFrames;
    return(&history[(oldest+index)%kHistoryFrames]);
}

const GpuQueryProfiler::FrameMetric *GpuQueryProfiler::GetLatestFrame()const
{
    if(history_count==0) return(nullptr);
    return(&history[(history_head + kHistoryFrames - 1)%kHistoryFrames]);
}

bool GpuQueryProfiler::GetLatestFrameSnapshot(FrameMetric &snapshot)const
{
    hgl::MutexLock lock(&history_mutex);
    if(history_count==0) return false;

    snapshot=history[(history_head+kHistoryFrames-1)%kHistoryFrames];
    return true;
}

uint32_t GpuQueryProfiler::GetHistorySnapshot(FrameMetric *snapshots,uint32_t max_count)const
{
    if(!snapshots || max_count==0) return 0;

    hgl::MutexLock lock(&history_mutex);
    const uint32_t count=(history_count<max_count)?history_count:max_count;
    const uint32_t oldest=(history_head+kHistoryFrames-history_count)%kHistoryFrames;
    for(uint32_t i=0;i<count;++i)
        snapshots[i]=history[(oldest+i)%kHistoryFrames];
    return count;
}

bool GpuQueryProfiler::GetFrameByKey(const uint64_t session,const uint64_t frame,FrameMetric &snapshot)const
{
    if(session==0 || frame==0)
        return false;

    hgl::MutexLock lock(&history_mutex);
    const uint32_t oldest=(history_head+kHistoryFrames-history_count)%kHistoryFrames;
    for(uint32_t i=0;i<history_count;++i)
    {
        const FrameMetric &candidate=history[(oldest+i)%kHistoryFrames];
        if(candidate.profile_session==session && candidate.profile_frame==frame)
        {
            snapshot=candidate;
            return true;
        }
    }
    return false;
}

}//namespace hgl::render::vulkan

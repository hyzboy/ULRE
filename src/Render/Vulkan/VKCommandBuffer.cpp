#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/render/vulkan/VKSyncTrace.h>
#endif
#include<assert.h>
#include<cstdio>
#include<hgl/sync/Atomic.h>
#include<hgl/sync/Mutex.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

// 命令单元所有者身份：进程内单调递增，绝不复用（防 ABA）。
static hgl::atom<uint64_t> g_cmd_owner_seq{0u};

// R1-D：受管命令缓冲的裸句柄 → 对象映射，使 Queue 的 VkCommandBuffer 重载
// 也不能绕过录制失效门；析构最先摘除映射，不把裸句柄当作所有权证明。
static hgl::UnorderedMap<uint64_t,CommandBuffer *> g_managed_cmd_buffers;
static hgl::Mutex g_managed_cmd_buffers_lock;

bool IsManagedCommandBufferPoisoned(VkCommandBuffer cb,const char **out_reason)
{
    if(out_reason)
        *out_reason=nullptr;
    if(cb==VK_NULL_HANDLE)
        return false;

    hgl::MutexLock lock(&g_managed_cmd_buffers_lock);
    CommandBuffer *obj=nullptr;
    if(!g_managed_cmd_buffers.Get(uint64_t(reinterpret_cast<uintptr_t>(cb)),obj) || !obj)
        return false;
    if(!obj->IsRecordingPoisoned())
        return false;
    if(out_reason)
        *out_reason=obj->GetUseSet().GetUsePoisonReason();
    return true;
}

CommandBuffer::CommandBuffer(const DeviceRuntimeState *attr,VkCommandBuffer cb,VkCommandPool pool)
    : attr_lifetime(attr)
{
    dev_attr=attr;
    cmd_pool=pool?pool:(attr?attr->cmd_pool:VK_NULL_HANDLE);
    cmd_buf=cb;

    cmd_begin=false;

    use_owner.id        =g_cmd_owner_seq.fetch_add(1)+1u;
    use_owner.generation=0u;

    if(cmd_buf!=VK_NULL_HANDLE)
    {
        hgl::MutexLock lock(&g_managed_cmd_buffers_lock);
        g_managed_cmd_buffers.Add(uint64_t(reinterpret_cast<uintptr_t>(cmd_buf)),this);
    }
}

CommandBuffer::~CommandBuffer()
{
    if(cmd_buf!=VK_NULL_HANDLE)
    {
        hgl::MutexLock lock(&g_managed_cmd_buffers_lock);
        g_managed_cmd_buffers.DeleteByKey(uint64_t(reinterpret_cast<uintptr_t>(cmd_buf)));
    }

    // 设备已关闭/已拆除时不能再用 Vk 句柄：属性对象由令牌保活，但 `device`
    // 已被清空。此时释放命令缓冲只会制造无效 Vk 调用；如实记录而不是静默。
    if (!dev_attr || dev_attr->device == VK_NULL_HANDLE)
    {
        if (cmd_pool)
            LogErrorF("[CMD] command buffer outlived its Vulkan device; Vk teardown skipped cmd={:p}",
                     (void*)cmd_buf);
        return;
    }

    Device *owner = Device::FromDevice(dev_attr->device);
    if (owner)
        owner->UntrackObject(VK_OBJECT_TYPE_COMMAND_BUFFER, (uint64_t)(uintptr_t)cmd_buf);

    if(cmd_pool)
    {
        const FrameDiag completion=PollUseCompletions();
        vkFreeCommandBuffers(dev_attr->device,cmd_pool,1,&cmd_buf);
        if(use_set.GetState()!=ResourceUseSetState::Invalid)
        {
            const FrameDiag released=!completion.Ok()?completion:
                (use_set.GetState()==ResourceUseSetState::DiscardPending
                    ?ConfirmUseDiscard("cmd-free"):ConfirmUseReset("cmd-free"));
            if(!released.Ok())
                LogErrorF("[CMD] freed command uses remain unproven cmd={:p} reason={}",
                         (void*)cmd_buf,released.reason);
        }
    }
}

bool CommandBuffer::BindPipeline(ComputePipeline *p)
{
    if(!p || !CanRecordCompute("BindPipeline"))
        return false;

    vkCmdBindPipeline(cmd_buf,VK_PIPELINE_BIND_POINT_COMPUTE,*p);
    return true;
}

void CommandBuffer::Dispatch(uint32_t group_count_x,uint32_t group_count_y,uint32_t group_count_z)
{
    if(!CanRecordCompute("Dispatch"))
        return;

    // 本次命令单元出现闭入/索引登记失败 ⇒ 证据不完整，必须放弃发出命令。
    if(use_set.HasRegistrationRefusal())
    {
        if(use_set.ShouldLogRegistrationRefusal())
            LogErrorF("[CMD] dispatch skipped: use registration refused cmd={:p}",(void*)cmd_buf);
        return;
    }

    vkCmdDispatch(cmd_buf,group_count_x,group_count_y,group_count_z);
}

void CommandBuffer::DispatchIndirect(VkBuffer buf,VkDeviceSize offset)
{
    if(!CanRecordCompute("DispatchIndirect"))
        return;

    if(use_set.HasRegistrationRefusal())
    {
        if(use_set.ShouldLogRegistrationRefusal())
            LogErrorF("[CMD] dispatch-indirect skipped: use registration refused cmd={:p}",(void*)cmd_buf);
        return;
    }

    vkCmdDispatchIndirect(cmd_buf,buf,offset);
}

FrameDiag CommandBuffer::PollUseCompletions()
{
    // 追踪器在关闭阶段被销毁。命令单元即使持有属性令牌，也不能在锁外直接读
    // `dev_attr->submission_tracker`；`WithTracker` 与销毁互斥，追踪器已消失
    // 时按保守结论（未完成）上报，绝不假装已证明。
    FrameDiag diag;

    const bool ran = dev_attr && dev_attr->WithTracker(
        [this,&diag](SubmissionTracker *tracker)
        {
            const TrackerCompletionOracle oracle(tracker);
            diag = use_set.PollCompletions(oracle);
        });

    if (!ran)
    {
        diag.status = FrameSubmitStatus::Unknown;
        diag.reason = "submission tracker unavailable";
    }

    return diag;
}

bool CommandBuffer::Begin()
{
    if(cmd_begin)
    {
        LogErrorF("[CMD] vkBeginCommandBuffer rejected: command buffer already recording cmd={:p}",
                 (void*)cmd_buf);
        return false;
    }

    // ── 录制准入：每次 Begin 都独立取得，不能用长期引脚代替 ──────────────
    //
    // 引脚只保证「索引对象还能安全解绑」，不表达「现在允许开始新用途」。若用
    // 已有引脚跳过准入，设备封门后同一命令缓冲仍能重启录制。
    // 短期租约覆盖本函数的关键窗口：读门 → 驱动 begin → 录制状态发布，
    // 返回时归还；关闭的 `DrainUseIndex` 因此能等到这次 Begin 越过发布点。
    ResourceUseIndexAccess admit;

    if(dev_attr)
    {
        admit = dev_attr->AcquireUseIndex();

        if(!admit.IsValid())
        {
            LogErrorF("[CMD] Begin rejected: use-index admission closed cmd={:p}",(void*)cmd_buf);
            return false;
        }

        // 寿命引脚：只负责集合绑定期间索引对象的存活与最终解绑。
        if(!use_index_pin.IsValid())
            use_index_pin = dev_attr->PinUseIndex(false);

        if(!use_index_pin.IsValid())
        {
            LogErrorF("[CMD] Begin rejected: use-index unavailable for binding cmd={:p}",(void*)cmd_buf);
            return false;
        }
    }

    if(use_set.GetState()!=ResourceUseSetState::Invalid)
    {
        const FrameDiag completion=PollUseCompletions();
        const FrameDiag reset_check=use_set.CheckReset(use_owner);
        if(!completion.Ok() || !reset_check.Ok())
        {
            LogErrorF("[CMD] Begin rejected before driver cmd={:p} reason={}",
                     (void*)cmd_buf,completion.Ok()?reset_check.reason:completion.reason);
            return false;
        }
    }

    CommandBufferBeginInfo cmd_buf_info;

    cmd_buf_info.pInheritanceInfo = nullptr;

    VkResult result=vkBeginCommandBuffer(cmd_buf, &cmd_buf_info);
    if(result!=VK_SUCCESS)
    {
        LogErrorF("[CMD] vkBeginCommandBuffer failed cmd={:p} result={}",
                 (void*)cmd_buf,static_cast<int>(result));
        return(false);
    }

    cmd_begin=true;
    global_sets_bound=false;

    // 驱动已成功重置旧命令，此时才可归还旧用途；驱动失败时仍保留原用途。
    if(use_set.GetState()!=ResourceUseSetState::Invalid)
    {
        const FrameDiag reset_diag=use_set.ConfirmReset(use_owner,"cmd-begin");
        if(!reset_diag.Ok())
        {
            LogErrorF("[CMD] use-set reset failed after driver begin cmd={:p} reason={}",
                       (void*)cmd_buf,reset_diag.reason);
            return false;
        }
    }

    if(use_set.GetState()==ResourceUseSetState::Invalid
       || use_set.GetState()==ResourceUseSetState::Reset
       || use_set.GetState()==ResourceUseSetState::DiscardConfirmed
       || use_set.GetState()==ResourceUseSetState::Retired)
    {
        ++use_owner.generation;
        if(!use_set.Open(use_owner,use_options,use_resubmittable,use_label.c_str())
           || !use_set.BeginRecording().Ok())
        {
            LogErrorF("[CMD] use-set recording failed cmd={:p}",(void*)cmd_buf);
            return false;
        }

        // C03：把本命令单元的用途登记进设备级索引，使退休侧能按本体身份
        // 汇合「还有谁在用」。设备无索引（早期失败/纯 CPU 台架）⇒ 空租约，
        // 退休侧据此保守等待。
        use_set.BindUseIndex(use_index_pin.Get());
    }

#if ULRE_ENABLE_DEBUG_BRIDGE
    SyncTrace::OnCommandBufferBegin();
#endif

    // 顶层调试区域：整条命令缓冲一个作用域。抓帧工具里这一层下面的所有
    // barrier / pass / draw 都归它管；由 End() 收口（正常路径在 End() 里闭合）。
    BeginRegion("cmd");

    return(true);
}

void CommandBuffer::PipelineBarrier2(const VkDependencyInfo *dep_info)
{
    if(dev_attr && dev_attr->cmd_pipeline_barrier2 && dep_info)
    {
        // 唯一的同步2 屏障提交点：先记录（关闭态为一次原子读），再原样提交。
#if ULRE_ENABLE_DEBUG_BRIDGE
        SyncTrace::RecordDependency(*dep_info);
#endif

        dev_attr->cmd_pipeline_barrier2(cmd_buf, dep_info);
    }
}

void CommandBuffer::PipelineBarrier2(const VkDependencyInfo &dep_info)
{
    PipelineBarrier2(&dep_info);
}

void CommandBuffer::MemoryBarrier2(VkPipelineStageFlags2 src_stage,
                                    VkPipelineStageFlags2 dst_stage,
                                    VkAccessFlags2 src_access,
                                    VkAccessFlags2 dst_access)
{
    if(!dev_attr || !dev_attr->cmd_pipeline_barrier2)
        return;

    VkMemoryBarrier2 barrier{};
    barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    barrier.pNext         = nullptr;
    barrier.srcStageMask  = src_stage;
    barrier.srcAccessMask = src_access;
    barrier.dstStageMask  = dst_stage;
    barrier.dstAccessMask = dst_access;

    VkDependencyInfo dep_info{};
    dep_info.sType                    = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep_info.pNext                    = nullptr;
    dep_info.memoryBarrierCount       = 1;
    dep_info.pMemoryBarriers          = &barrier;

    PipelineBarrier2(&dep_info);
}

void CommandBuffer::BufferMemoryBarrier2(VkBuffer buffer,
                                          VkPipelineStageFlags2 srcStageMask,
                                          VkPipelineStageFlags2 dstStageMask,
                                          VkAccessFlags2 srcAccessMask,
                                          VkAccessFlags2 dstAccessMask,
                                          VkDeviceSize offset,
                                          VkDeviceSize size)
{
    if(!dev_attr || !dev_attr->cmd_pipeline_barrier2)
        return;

    VkBufferMemoryBarrier2 barrier{};
    barrier.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    barrier.pNext               = nullptr;
    barrier.srcStageMask        = srcStageMask;
    barrier.srcAccessMask       = srcAccessMask;
    barrier.dstStageMask        = dstStageMask;
    barrier.dstAccessMask       = dstAccessMask;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer              = buffer;
    barrier.offset              = offset;
    barrier.size                = size;

    VkDependencyInfo dep_info{};
    dep_info.sType                    = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep_info.pNext                    = nullptr;
    dep_info.bufferMemoryBarrierCount = 1;
    dep_info.pBufferMemoryBarriers    = &barrier;

    PipelineBarrier2(&dep_info);
}

void CommandBuffer::ImageMemoryBarrier2(VkImage image,
                                         VkPipelineStageFlags2 srcStageMask,
                                         VkPipelineStageFlags2 dstStageMask,
                                         VkAccessFlags2 srcAccessMask,
                                         VkAccessFlags2 dstAccessMask,
                                         VkImageLayout oldImageLayout,
                                         VkImageLayout newImageLayout,
                                         const VkImageSubresourceRange &subresourceRange)
{
    if(!dev_attr || !dev_attr->cmd_pipeline_barrier2)
        return;

    VkImageMemoryBarrier2 barrier{};
    barrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    barrier.pNext               = nullptr;
    barrier.srcStageMask        = srcStageMask;
    barrier.srcAccessMask       = srcAccessMask;
    barrier.dstStageMask        = dstStageMask;
    barrier.dstAccessMask       = dstAccessMask;
    barrier.oldLayout           = oldImageLayout;
    barrier.newLayout           = newImageLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image               = image;
    barrier.subresourceRange    = subresourceRange;

    VkDependencyInfo dep_info{};
    dep_info.sType                   = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep_info.pNext                   = nullptr;
    dep_info.imageMemoryBarrierCount = 1;
    dep_info.pImageMemoryBarriers    = &barrier;

    PipelineBarrier2(&dep_info);
}

#ifdef _DEBUG
// ── 调试标注实现（VK_EXT_debug_utils 的 label 系列）────────────────────────────
// 只有 _DEBUG 才存在这些调用；dev_attr->debug_utils 为空（未启用校验层/抓帧层）
// 时全部安全空转——所以调用点可以无条件写，不需要环绕判断。

void CommandBuffer::SetDebugName(const AnsiString &object_name)
{
    if(dev_attr && dev_attr->debug_utils)
        dev_attr->debug_utils->SetCommandBuffer(cmd_buf,object_name);
}

void CommandBuffer::BeginRegion(const char *name,const Color4f &color)
{
    if(!dev_attr || !dev_attr->debug_utils || !name || !*name)
        return;

    dev_attr->debug_utils->CmdBegin(cmd_buf,name,color);
    ++debug_region_depth;
}

void CommandBuffer::BeginPassRegion(const char *kind,uint32_t width,uint32_t height)
{
    if(!dev_attr || !dev_attr->debug_utils)
        return;

    char name[96];

    snprintf(name,sizeof(name),"%s %ux%u",kind?kind:"pass",width,height);

    dev_attr->debug_utils->CmdBegin(cmd_buf,name,Color4f(0.30f,0.55f,0.90f,1.0f));
    ++debug_region_depth;
}

void CommandBuffer::EndRegion()
{
    if(debug_region_depth<=0)   // 未配对 ⇒ 安全空转，不产生悬空 CmdEnd
        return;

    --debug_region_depth;

    if(dev_attr && dev_attr->debug_utils)
        dev_attr->debug_utils->CmdEnd(cmd_buf);
}

void CommandBuffer::InsertMarker(const char *name,const Color4f &color)
{
    if(!dev_attr || !dev_attr->debug_utils || !name || !*name)
        return;

    dev_attr->debug_utils->CmdInsert(cmd_buf,name,color);
}
#endif//_DEBUG
}//namespace hgl::render::vulkan

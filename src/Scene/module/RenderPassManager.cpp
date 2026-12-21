#include<hgl/scene/module/RenderPassManager.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VKRenderPass.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKRenderAttachmentInfo.h>
#include<hgl/render/vulkan/VKObjectNameBuilder.h>
#include<cstdint>



namespace hgl::scene{
void CreateSubpassDependency(ValueArray<VkSubpassDependency> &subpass_dependency_list,const uint32_t count)
{
    if(count<=0)return;

    subpass_dependency_list.Resize(count);

    VkSubpassDependency *dependency=subpass_dependency_list.GetData();

        dependency->srcSubpass      = VK_SUBPASS_EXTERNAL;
        dependency->dstSubpass      = 0;
        dependency->srcStageMask    = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        dependency->srcAccessMask   = VK_ACCESS_MEMORY_READ_BIT;
        dependency->dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;

    if(count==1)
    {
        dependency->dstStageMask    = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        dependency->dstAccessMask   = VK_ACCESS_MEMORY_READ_BIT;
    }
    else
    {
        dependency->dstStageMask    = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependency->dstAccessMask   = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

        ++dependency;

        for(uint32_t i=1;i<count;i++)
        {
                dependency->srcSubpass        = i-1;
                dependency->srcStageMask      = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

            if(i==count-1)
            {
                dependency->dstSubpass        = VK_SUBPASS_EXTERNAL;
                dependency->dstStageMask      = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
                dependency->srcAccessMask     = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                dependency->dstAccessMask     = VK_ACCESS_MEMORY_READ_BIT;
            }
            else
            {
                dependency->dstSubpass        = i;
                dependency->dstStageMask      = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                dependency->srcAccessMask     = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                dependency->dstAccessMask     = VK_ACCESS_SHADER_READ_BIT;
            }

                dependency->dependencyFlags  = VK_DEPENDENCY_BY_REGION_BIT;

            ++dependency;
        }
    }
}

void CreateAttachmentReference(VkAttachmentReference *ref_list,uint start,uint count,VkImageLayout layout)
{
    VkAttachmentReference *ref=ref_list;

    for(uint i=start;i<start+count;i++)
    {
        ref->attachment =i;
        ref->layout     =layout;

        ++ref;
    }
}

inline void CreateColorAttachmentReference(VkAttachmentReference *ref_list, uint start,uint count)  {CreateAttachmentReference(ref_list,    start,count,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);}
inline void CreateDepthAttachmentReference(VkAttachmentReference *depth_ref,uint index)             {CreateAttachmentReference(depth_ref,   index,1    ,VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);}
inline void CreateInputAttachmentReference(VkAttachmentReference *ref_list, uint start,uint count)  {CreateAttachmentReference(ref_list,    start,count,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);}

bool CreateAttachmentDescription(ValueArray<VkAttachmentDescription> &desc_list,const ::hgl::render::vulkan::RenderAttachmentInfo *rbi)
{
    const uint image_count=rbi->GetColorCount();

    const uint count=(rbi->HasDepthOrStencil())?image_count+1:image_count;

    desc_list.Resize(count);

    VkAttachmentDescription *desc=desc_list.GetData();

    for(uint i=0;i<count;i++)
    {
        desc->flags         = 0;
        desc->samples       = VK_SAMPLE_COUNT_1_BIT;
        desc->loadOp        = VK_ATTACHMENT_LOAD_OP_CLEAR;      //LOAD_OP_CLEAR代表LOAD时清空内容
        desc->storeOp       = VK_ATTACHMENT_STORE_OP_STORE;     //STORE_OP_STROE代表SOTRE时储存内容
        desc->stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  //DONT CARE表示不在意
        desc->stencilStoreOp= VK_ATTACHMENT_STORE_OP_DONT_CARE;
        desc->initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;        //代表不关心初始布局

        ++desc;
    }

    desc=desc_list.GetData();
    const VkFormat *cf=rbi->GetColorFormat();
    for(uint i=0;i<image_count;i++)
    {
        desc->finalLayout      = rbi->GetColorLayout();
        desc->format           = *cf;

        ++desc;
        ++cf;
    }

    if(rbi->GetDepthFormat()!=PF_UNDEFINED)
    {
        desc->finalLayout  = rbi->GetDepthLayout();
        desc->format       = rbi->GetDepthFormat();
        desc->storeOp      = rbi->IsSwapchain()?VK_ATTACHMENT_STORE_OP_DONT_CARE:VK_ATTACHMENT_STORE_OP_STORE;
    }

    return(true);
}

bool CreateColorAttachment( ValueArray<VkAttachmentReference> &ref_list,ValueArray<VkAttachmentDescription> &desc_list,const ValueArray<VkFormat> &color_format,const VkImageLayout color_final_layout=VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
{
    //const VkFormat *cf=color_format_list.GetData();

    //for(int i=0;i<color_format_list.GetCount();i++)
    //{
    //    if(!attr->physical_device->IsColorAttachmentOptimal(*cf))
    //        return(false);

    //    ++cf;
    //}

    ref_list.Resize(color_format.GetCount());
    VkAttachmentReference *ref=ref_list.GetData();

    desc_list.Resize(color_format.GetCount());
    VkAttachmentDescription *desc=desc_list.GetData();

    for(int i=0;i<color_format.GetCount();i++)
    {
        desc->flags             = 0;
        desc->samples           = VK_SAMPLE_COUNT_1_BIT;
        desc->loadOp            = VK_ATTACHMENT_LOAD_OP_CLEAR;      //LOAD_OP_CLEAR代表LOAD时清空内容
        desc->storeOp           = VK_ATTACHMENT_STORE_OP_STORE;     //STORE_OP_STROE代表SOTRE时储存内容
        desc->stencilLoadOp     = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  //DONT CARE表示不在意
        desc->stencilStoreOp    = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        desc->initialLayout     = VK_IMAGE_LAYOUT_UNDEFINED;        //代表不关心初始布局
        desc->finalLayout       = color_final_layout;
        ++desc;

        ref->attachment       = i;
        ref->layout           = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ++ref;
    }

    return(true);
}

bool CreateDepthAttachment( ValueArray<VkAttachmentReference> &ref_list,ValueArray<VkAttachmentDescription> &desc_list,const VkFormat &depth_format,const VkImageLayout depth_final_layout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL)
{
    //if(!attr->physical_device->IsDepthAttachmentOptimal(depth_format))
    //    return(false);

    {
        ref_list.Resize(1);
        VkAttachmentReference *ref=ref_list.GetData();

        ref->attachment=0;
        ref->layout=VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    }

    {
        desc_list.Resize(1);
        VkAttachmentDescription *desc=desc_list.GetData();

        desc->flags             = 0;
        desc->samples           = VK_SAMPLE_COUNT_1_BIT;
        desc->loadOp            = VK_ATTACHMENT_LOAD_OP_CLEAR;      //LOAD_OP_CLEAR代表LOAD时清空内容
        desc->storeOp           = VK_ATTACHMENT_STORE_OP_DONT_CARE; //DONT CARE表示不在意
        desc->stencilLoadOp     = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        desc->stencilStoreOp    = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        desc->initialLayout     = VK_IMAGE_LAYOUT_UNDEFINED;        //代表不关心初始布局
        desc->finalLayout       = depth_final_layout;
    }

    return(true);
}

GRAPH_MODULE_CONSTRUCT(RenderPassManager)
{
    // 每个管理器是一张独立的通道身份表：设备/上下文重建后旧句柄必然失效，
    // 而不是在同址新表里静默命中。
    render_pass_slots.BindDomain(
        GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::RenderPass)));
}

RenderPassManager::~RenderPassManager()
{
    // Release 已一次完成「准入关闭 + 无借用载荷回收」；此处只剩违约收尾。
    Release();

    // 析构兜底：仍有借用在手时（属违约收尾）强制关闭域并销毁载荷，
    // 否则设备关闭时通道会泄漏。违约路径不置位 ClosedViaAdmission。
    if (render_pass_slots.BorrowedSlotCount() > 0)
    {
        MLogWarningF(SceneModule,"[RenderPassManager] 析构时仍有 {} 个借用在手，强制关闭通道域",
                    render_pass_slots.BorrowedSlotCount());

        render_pass_slots.CloseDomain();
    }

    // 借用已归还的推迟载荷：此处取走并销毁。仍被借用方持有的载荷由控制存储
    // 在最后一个租约归还时 fail-closed 保留（宁可泄漏也不 UAF）。
    DrainDeferredDestroy();

    RenderPassIndex.Clear();
}

void RenderPassManager::EraseIndexByPayload(const ::hgl::render::vulkan::RenderPass *rp)
{
    if (!rp)
        return;

    for (auto &kv : RenderPassIndex)
    {
        RenderPassHandle handle = kv.second;

        if (!handle.IsValid())
            continue;

        if (render_pass_slots.PeekForDiagnostics(handle) == rp)
        {
            RenderPassIndex.DeleteByKey(kv.first);
            return;
        }
    }
}

void RenderPassManager::Release()
{
    RenderPassSlotMap::CloseBlockers blockers;

    // 关闭前先收割通道级推迟管线（rh7-pass-retire）：此时借用已全部退出
    // （Shutdown 序列在最外层帧之后），仍留在 pending_released 的只能是违约收尾。
    DrainDeferredPipelines();

    // GPU 在飞退役若无人证明完成，通道销毁会按 fail-closed 保留而不销毁；
    // 那属于泄漏而非 UAF，但必须可见，不能静默。
    const uint32 pending_retirement = PendingPipelineRetirementCount();

    if (pending_retirement > 0)
        MLogWarningF(SceneModule,"[RenderPassManager] 关闭时仍有 {} 条管线退役未被证明完成（fail-closed 保留）",
                    pending_retirement);

    // 关闭与载荷移交必须是**一次原子操作**：`TryClose` 内部会先清空无借用槽位的
    // 载荷指针，之后再 `TakeAllAlive` 恒为空 —— 旧写法把全部通道漏掉（rh-close-handout）。
    ValueArray<::hgl::render::vulkan::RenderPass *> alive;

    const RenderPassSlotMap::CloseResult result =
        render_pass_slots.TryCloseAndTakeAlive(alive, nullptr, &blockers);

    RenderPassIndex.Clear();

    for (int i = 0; i < alive.GetCount(); ++i)
        delete alive[i];

    switch (result)
    {
        case RenderPassSlotMap::CloseResult::BlockedByUses:
            // 仍有借用/在途回收任务：槽表已进入 Closing，身份全部失效；无借用载荷
            // 已在上方回收，借出部分等归还后由 DrainDeferredDestroy 收割。
            MLogWarningF(SceneModule,"[RenderPassManager] 关闭被占用阻塞：borrow={} pending={} 已回收={}",
                        blockers.borrow_slots,
                        blockers.pending_release_tasks,
                        alive.GetCount());
            break;

        case RenderPassSlotMap::CloseResult::BlockedByLeases:
            MLogWarningF(SceneModule,"[RenderPassManager] 关闭被依赖租约阻塞：leases={} 已回收={}",
                        blockers.dependency_leases,
                        alive.GetCount());
            break;

        case RenderPassSlotMap::CloseResult::Failed:
            MLogErrorF(SceneModule,"[RenderPassManager] 关闭准入失败（域未绑定）——通道身份未失效");
            break;

        default:
            break;
    }

    DrainDeferredDestroy();
}

void RenderPassManager::DrainDeferredDestroy()
{
    ValueArray<::hgl::render::vulkan::RenderPass *> pending;
    render_pass_slots.TakePendingReleased(pending);

    for (int i = 0; i < pending.GetCount(); ++i)
    {
        ::hgl::render::vulkan::RenderPass *rp = pending[i];

        EraseIndexByPayload(rp);
        delete rp;
    }

    // 通道级收割：管理器不拥有通道内的管线，通道的 pending_released 只能由通道自己取走。
    // 与上面的通道收割在同一帧边界成对完成，避免「通道还在、管线推迟载荷无人认领」。
    DrainDeferredPipelines();
}

void RenderPassManager::DrainDeferredPipelines()
{
    // 索引是「本管理器发放过的全部活通道」的权威清单：通道被释放时先摘索引，
    // 故这里不需要额外过滤失效身份。
    for (auto &kv : RenderPassIndex)
    {
        ::hgl::render::vulkan::RenderPass *rp = render_pass_slots.PeekForDiagnostics(kv.second);

        if (rp)
            rp->DrainDeferredPipelines();
    }
}

int RenderPassManager::PumpPipelineRetirements(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle)
{
    int total = 0;

    for (auto &kv : RenderPassIndex)
    {
        ::hgl::render::vulkan::RenderPass *rp = render_pass_slots.PeekForDiagnostics(kv.second);

        if (rp)
            total += rp->PumpPipelineRetirement(oracle);
    }

    return total;
}

uint32 RenderPassManager::PendingPipelineRetirementCount()
{
    uint32 total = 0;

    for (auto &kv : RenderPassIndex)
    {
        ::hgl::render::vulkan::RenderPass *rp = render_pass_slots.PeekForDiagnostics(kv.second);

        if (rp)
            total += rp->PendingPipelineRetirementCount();
    }

    return total;
}

bool RenderPassManager::ReleaseRenderPass(const RenderPassHandle handle)
{
    if (!handle.IsValid())
        return false;

    /* ── C03 证据门（c31-render-pass）─────────────────────────────────────
     *
     * 通道整体释放会连同内部管线一起销毁，`RenderPass::ReleasePipeline` 上的
     * 逐管线证据门在这条路径上不生效。此处先问一次：只要还有任何管线带着
     * 已证实的在飞用途，就如实拒绝（等命令单元 reset/discard 后再退休），
     * 而不是把可能仍被 GPU 引用的管线一起删掉。
     *
     * 只读窥视：随后立刻 `ReleaseSlot` 关闭身份，因此这个值不会跨越所有权变化。
     */
    if (const ::hgl::render::vulkan::RenderPass *peek = render_pass_slots.PeekForDiagnostics(handle))
    {
        if (peek->HasAnyUnprovenPipelineUses())
        {
            MLogWarningF(SceneModule,"[RenderPassManager::ReleaseRenderPass] 通道 '0x{:x}' 内仍有管线带着未证明的在飞用途，拒绝整体释放（等命令单元收口后可重试）",
                        (unsigned long long)handle.Index());
            return false;
        }
    }

    ::hgl::render::vulkan::RenderPass *payload = nullptr;

    const RenderPassSlotMap::ReleaseResult result =
        render_pass_slots.ReleaseSlot(handle, payload);

    switch (result)
    {
        case RenderPassSlotMap::ReleaseResult::Released:
        {
            EraseIndexByPayload(payload);
            delete payload;
            return true;
        }

        case RenderPassSlotMap::ReleaseResult::DeferredUses:
        {
            // 身份已失效、载荷仍被借用持有：等最后一次归还后由 DrainDeferredDestroy 回收。
            return true;
        }

        default:
            return false;
    }
}

namespace
{
    AnsiString GenerateRenderPassKey(const ::hgl::render::vulkan::RenderAttachmentInfo *rbi,const uint8 subpass_count)
    {
        AnsiString key;
        hgl::Sprintf(key,
                     "RenderPass_%d_%d_%u_%u_%u",
                     subpass_count,
                     rbi->GetDepthFormat(),
                     (uint)rbi->GetColorLayout(),
                     (uint)rbi->GetDepthLayout(),
                     rbi->GetColorCount());

        for (const VkFormat &fmt : rbi->GetColorFormatList())
        {
            key += "_";
            key += AnsiString::numberOf((int)fmt);
        }

        return key;
    }
}

::hgl::render::vulkan::RenderPass *RenderPassManager::CreateRenderPass(const AnsiString &name,
                                                const ValueArray<VkAttachmentDescription> &desc_list,
                                                const ValueArray<VkSubpassDescription> &subpass,
                                                const ValueArray<VkSubpassDependency> &dependency,
                                                const ::hgl::render::vulkan::RenderAttachmentInfo *rbi)
{
    const VkFormat depth_format=rbi->GetDepthFormat();

    VkRenderPassCreateInfo rp_info;
    rp_info.sType           = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rp_info.pNext           = nullptr;
    rp_info.flags           = 0;
    rp_info.attachmentCount = desc_list.GetCount();
    rp_info.pAttachments    = desc_list.GetData();
    rp_info.subpassCount    = subpass.GetCount();
    rp_info.pSubpasses      = subpass.GetData();
    rp_info.dependencyCount = dependency.GetCount();
    rp_info.pDependencies   = dependency.GetData();

    VkRenderPass render_pass;

    if(vkCreateRenderPass(GetVkDevice(),&rp_info,nullptr,&render_pass)!=VK_SUCCESS)
        return(nullptr);

    return(new ::hgl::render::vulkan::RenderPass(GetDevice(),name,render_pass,rbi->GetColorFormatList(),depth_format));
}

::hgl::render::vulkan::RenderPass *RenderPassManager::AcquireRenderPass(const ::hgl::render::vulkan::RenderAttachmentInfo *rbi,const uint subpass_count)
{

    {
        const auto *phy_dev=GetPhyDevice();

        for(const VkFormat &fmt:rbi->GetColorFormatList())
            if(!phy_dev->IsColorAttachmentOptimal(fmt))
                return(nullptr);

        if(rbi->HasDepthOrStencil())
        if(!phy_dev->IsDepthAttachmentOptimal(rbi->GetDepthFormat()))
                return(nullptr);
    }

    AnsiString key=GenerateRenderPassKey(rbi,subpass_count);

    RenderPassHandle cached_handle;

    if (RenderPassIndex.Get(key, cached_handle))
    {
        if (::hgl::render::vulkan::RenderPass *cached = render_pass_slots.PeekForDiagnostics(cached_handle))
            return cached;

        // 索引里是已失效身份（通道被释放/域已关）：摘掉后按 miss 重建。
        RenderPassIndex.DeleteByKey(key);
    }

    ValueArray<VkAttachmentReference> color_ref_list;
    VkAttachmentReference depth_ref;
    ValueArray<VkAttachmentDescription> atta_desc_list;
    ValueArray<VkSubpassDescription> subpass_desc_list;
    ValueArray<VkSubpassDependency> subpass_dependency_list;

    color_ref_list.Resize(rbi->GetColorCount());
    CreateColorAttachmentReference(color_ref_list.GetData(),0,rbi->GetColorCount());

    CreateAttachmentDescription(atta_desc_list,rbi);

    if(rbi->HasDepthOrStencil())
    {
        CreateDepthAttachmentReference(&depth_ref,rbi->GetColorCount());
        subpass_desc_list.Add(::hgl::render::vulkan::SubpassDescription(color_ref_list.GetData(),color_ref_list.GetCount(),&depth_ref));
    }
    else
    {
        subpass_desc_list.Add(::hgl::render::vulkan::SubpassDescription(color_ref_list.GetData(),color_ref_list.GetCount()));
    }

    CreateSubpassDependency(subpass_dependency_list,subpass_count);

    ::hgl::render::vulkan::RenderPass *rp=CreateRenderPass(key,atta_desc_list,subpass_desc_list,subpass_dependency_list,rbi);

    if (!rp)
    {
        // 创建失败绝不入缓存：登记空条目会让同一个 key 之后恒命中 nullptr，
        // 把一次瞬时失败固化成永久的「该格式不可用」。不入表则可原地重试。
        MLogErrorF(SceneModule,"[RenderPassManager::AcquireRenderPass] Failed to create RenderPass '{}'",
                  key.c_str());
        return nullptr;
    }

    // 身份准入：先发代际身份，再登记名称索引。发不出身份就丢弃本次新建，
    // 绝不留下「有对象、无身份」的半登记。
    const RenderPassHandle handle = render_pass_slots.Acquire(rp);

    if (!handle.IsValid())
    {
        MLogErrorF(SceneModule,"[RenderPassManager::AcquireRenderPass] 身份分配失败，通道未入表：'{}'",
                  key.c_str());
        delete rp;
        return nullptr;
    }

    if (!RenderPassIndex.Add(key, handle))
    {
        // 键已被占用（并发或重复登记）：保留既有实例，丢弃本次新建。
        // 槽位必须显式交回，否则会留下一个永远无人认领的身份。
        RenderPassHandle existing_handle;
        ::hgl::render::vulkan::RenderPass     *existing = nullptr;

        if (RenderPassIndex.Get(key, existing_handle))
            existing = render_pass_slots.PeekForDiagnostics(existing_handle);

        ::hgl::render::vulkan::RenderPass *handed = nullptr;
        render_pass_slots.ReleaseSlot(handle, handed);

        if (handed)
            delete handed;

        // 索引读不到既有值（并发窗口内被摘除）：本次同样不入表，交给调用方重试，
        // 绝不把已交回槽位的对象再当作已登记返回。
        return existing;
    }

    GetDevice()->TrackObject(VK_OBJECT_TYPE_RENDER_PASS,
                             (uint64_t)(uintptr_t)rp->GetVkRenderPass(),
                             ::hgl::render::vulkan::ObjectNameBuilder(key).Append(::hgl::render::vulkan::ObjectTypeTag::VKRenderPass));

    return rp;
}

::hgl::render::vulkan::RenderPass *RenderPassManager::AcquireDepthOnlyRenderPass(const VkFormat depth_format)
{
    ::hgl::render::vulkan::RenderAttachmentInfo rbi;
    if(!rbi.SetDepth(depth_format))
        return nullptr;

    return AcquireRenderPass(&rbi);
}
}//namespace hgl::scene

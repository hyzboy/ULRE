#include <cstdint>
#include <vulkan/vulkan.h>
#include <hgl/scene/GraphTypes.h>
#include <hgl/scene/module/GraphModule.h>
#include <hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/module/RenderPassManager.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/render/RenderTargetObserver.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/asset/RenderTargetAsset.h>
#include<hgl/scene/asset/TextureURI.h>
#include <hgl/Macro.h>
#include <hgl/type/MemoryAlloc.h>
#include <hgl/type/Smart.h>
#include<hgl/vk/Device.h>
#include<hgl/vk/VKSubmissionTracker.h>   // R3-D: RunRawQueueOp（未追踪队列操作统一入口）
#include <hgl/vk/Format.h>
#include <hgl/vk/VKFramebuffer.h>
#include <hgl/vk/VKImageView.h>
#include <hgl/vk/VKRenderbufferInfo.h>
#include <hgl/vk/VKRenderPass.h>
#include <hgl/vk/VKRenderTargetData.h>
#include<hgl/vk/VKOffscreenRenderTarget.h>
#include<hgl/debug/DebugChannel.h>
#include <hgl/vk/VKTexture.h>
#include <hgl/vk/VKTextureCreateInfo.h>
#include <vulkan/vulkan_core.h>



namespace hgl::scene{

RenderTargetManager::RenderTargetManager(GraphicsContext *gc,RenderTargetObserver *observer,TextureManager *tm,RenderPassManager *rpm)
    :GraphModuleInherit<RenderTargetManager,GraphModule>(gc,"RenderTargetManager")
{
    tex_manager=tm;
    rp_manager=rpm;
    target_observer=observer;

    // 目标身份表绑定独立注册域：管理器重建后旧句柄必然解析失败，而不是在同址新表里
    // 静默命中另一个目标（rh4-target-owner）。
    target_slots.BindDomain(
        GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::RenderTarget)));

    // 离屏 RT 的 per-frame 数据槽带由 slot_bands 分配（带空间 = [HGL_FRAME_SLOT_MAIN,
    // HGL_FRAME_SLOT_TOTAL)，见 OffscreenSlotBands.h）；Destroy 归还 ⇒ 带随 RT 生命周期回收。
    // 回设到 GraphicsContext：其余 manager 由 module_manager->GetOrCreate 创建并
    // 赋给 GraphicsContext 成员；RTM 从外部接收目标观察者。
    // 若此处不回设，gc->GetRenderTargetManager() 恒为 nullptr。
    if(gc)
        gc->SetRenderTargetManager(this);
}

RenderTargetManager::~RenderTargetManager()
{
    Release();
}

bool RenderTargetManager::ResolveFramebufferInfo(const RenderTargetDesc &desc,vk::FramebufferInfo &fbi)
{
    auto *dev_attr = GetDevAttr();
    if(!dev_attr || !dev_attr->physical_device)
        return(false);

    // 颜色格式：desc 显式给出的优先；has_color 为真且未给出时补设备默认 surface format。
    // has_color 为假时保持零颜色附件——depth-only（如 shadow map）不能有颜色附件，
    // 若在此无条件补默认格式，"仅深度"将无法表达。
    ValueArray<VkFormat> color_formats;
    color_formats.Add(desc.color_formats);

    if(desc.has_color && color_formats.IsEmpty())
        color_formats.Add(dev_attr->surface_format.format);

    for(const VkFormat fmt : color_formats)
    {
        if(!fbi.AddColor(fmt))
            return(false);
    }

    if(desc.has_depth)
    {
        // 深度格式：desc 未指定时取设备默认深度格式
        VkFormat depth_format = desc.depth_format;

        if(depth_format == PF_UNDEFINED)
            depth_format = dev_attr->physical_device->GetDepthFormat();

        if(!fbi.SetDepth(depth_format))
            return(false);
    }

    fbi.SetExtent(desc.width, desc.height);
    return(true);
}

RenderTargetOwnership RenderTargetManager::Create(const RenderTargetDesc &desc)
{
    RenderTargetOwnership empty_handle;

    if(!desc.IsValid())
        return(empty_handle);

    // Swapchain RT 由 SwapchainModule 负责，Manager 只创建离屏 RT
    if(desc.kind != RenderTargetKind::Offscreen)
        return(empty_handle);

    if(!target_observer)
        return(empty_handle);

    vk::FramebufferInfo fbi;

    if(!ResolveFramebufferInfo(desc, fbi))
        return(empty_handle);

    AnsiString name = desc.name;

    if(name.IsEmpty())
        name = "RT_" + AnsiString::numberOf(desc.width) + "x" + AnsiString::numberOf(desc.height);

    vk::OffscreenRenderTarget *rt = CreateOffscreenRT(
        target_observer, name, &fbi, desc.slot_count, true,
        desc.attachment_mode==RenderTargetAttachmentMode::PerFrame);

    if(!rt)
        return(empty_handle);

    // 渲染参数收归 RT（阶段 C 起由 ECSContext::RenderTo 统一从 RT 读取）
    rt->SetClearColor(desc.clear_color);
    rt->SetEnvironmentProfile(desc.env_profile);

    // 登记 desc，供 Resize() 按 desc 重建
    for(RenderTargetEntry &entry : Entries())
    {
        if(entry.rt == rt)
        {
            entry.desc = desc;
            break;
        }
    }

    return RenderTargetOwnership(this, rt);
}

RenderTargetOwnership RenderTargetManager::CreateFromSpec(const RenderTargetAssetSpec &spec,
                                                       const uint32_t window_width,
                                                       const uint32_t window_height)
{
    RenderTargetDesc desc;

    if(!spec.ToDesc(window_width, window_height, desc))
    {
        GLogError("[RenderTargetManager] CreateFromSpec: 规约非法（name=%s）", spec.name.c_str());
        return RenderTargetOwnership();
    }

    // 名字是 rt: 的寻址键，重名会让「这张纹理来自哪个 RT」变得不确定 ⇒ fail-fast
    if(Find(desc.name))
    {
        GLogError("[RenderTargetManager] CreateFromSpec: 同名 RenderTarget 已存在（%s）", desc.name.c_str());
        return RenderTargetOwnership();
    }

    return Create(desc);
}

RenderTargetOwnership RenderTargetManager::CreateFromSpecFile(const OSString &filename,
                                                           const uint32_t window_width,
                                                           const uint32_t window_height)
{
    RenderTargetAssetSpec spec;

    if(!LoadRenderTargetAssetSpecFromTOML(filename, spec))
        return RenderTargetOwnership();

    return CreateFromSpec(spec, window_width, window_height);
}

void RenderTargetOwnership::reset()
{
    if(!target)
    {
        manager=nullptr;
        return;
    }

    RenderTargetManager *m=manager;
    vk::IRenderTarget *const rt=target;

    manager=nullptr;
    target =nullptr;

    if(!m)
    {
        // Manager 不可达（关停后期）⇒ 目标已经随设备/注册表一起收走，此处不碰。
        GLogError(u8"[RenderTargetOwnership] 无管理器可归还目标 %p（关停期已收权，不在此销毁）",(void *)rt);
        return;
    }

    // 这只是**提交释放意图**。RT-1：被受理即代表管理器接下「什么时候真销毁」这个
    // 责任（借用归零 + 凭据到位后由帧边界泵推进），调用方不需要第二次机会。
    if (m->Destroy(rt))
        return;

    if (m->HandleOf(rt).IsValid() || m->IsRetirePending(rt))
    {
        // 已受理：借用未归还，或还没有可判定完成凭据。管理器会在帧边界重试。
        GLogWarning(u8"[RenderTargetOwnership] 释放请求已受理，但仍在等待（借用/凭据）："
                    u8"目标由 RenderTargetManager 继续登记并按帧边界推进回收");
        return;
    }

    // 未受理：目标根本不在管理器里（或在受理前已失效）—— 这是真泄漏，必须可见。
    GLogError(u8"[RenderTargetOwnership] 释放请求未被受理：目标 %p 不属于该管理器，"
              u8"没有任何一侧持有其销毁责任",(void *)rt);
}

vk::OffscreenRenderTarget *RenderTargetManager::CreateOffscreenRT(RenderTargetObserver *observer,
                                                              const AnsiString &name,
                                                              const vk::FramebufferInfo *fbi,
                                                              const uint32_t slot_count,
                                                              const bool register_debug_capture,
                                                              const bool per_frame_attachments)
{
    if(!fbi || !observer)
        return(nullptr);

    vk::Device *device = GetDevice();
    if(!device)
        return(nullptr);

    // 成员可能由构造函数传入；为空时回退到 GraphicsContext 上取（防御 rt_manager 先于其他模块构造）
    if(!tex_manager)
        tex_manager = GetGraphicsContext() ? GetGraphicsContext()->GetTextureManager() : nullptr;
    if(!rp_manager)
        rp_manager = GetGraphicsContext() ? GetGraphicsContext()->GetRenderPassManager() : nullptr;

    if(!tex_manager || !rp_manager)
        return(nullptr);

    vk::RenderTargetData *rtd = new vk::RenderTargetData{};
    rtd->device = device;       // Clear() 需在销毁同步对象前 WaitIdle

    // ---- in-flight 槽（A7）----
    // 每个槽独占一组 {cmd_buf, queue(1 fence), render_complete_semaphore}，按提交次数轮转
    // （复用前等该槽 fence，见 RenderTargetData::BeginRender）；同时占一段 per-frame 数据槽带
    // （主帧槽之上整带分配，见 RenderOptions.h 的槽划分）。
    //
    // 带分配 = `slot_bands` first-fit；`Destroy` 归还 ⇒ 带随 RT 生命周期回收（历史只增游标
    // 让 CSM 一次 Enable 即耗尽、二次 Enable 必越界）。固定上限、不为极端场景预留增长：
    // 分配失败即 fail-fast（属项目 bug，不是要扩容的场景）。
    const uint32_t slots = (slot_count > 0) ? slot_count : 1;

    const uint32_t band_base = slot_bands.AcquireBand(slots);

    if(band_base == OffscreenSlotBands::kInvalidBase)
    {
        GLogError("[RenderTargetManager] %s: in-flight 槽带耗尽（请求槽数=%u 带空间=[%u,%u) 已占=%u）"
                 "—— 请减少该 RT 的 slot_count、及时 Destroy 不再使用的离屏 RT，或提高 HGL_FRAME_SLOT_TOTAL",
                 name.c_str(), slots, OffscreenSlotBands::kBandBegin, OffscreenSlotBands::kBandEnd,
                 slot_bands.GetOccupiedCount());
        delete rtd;
        return(nullptr);
    }

    rtd->slot_count             = slots;
    rtd->slot_index             = slots - 1;              // 首次 BeginRender 前进后落在槽 0
    rtd->data_slot_base         = band_base;
    rtd->frame_slot_total       = HGL_FRAME_SLOT_TOTAL;
    rtd->per_frame_attachments  = per_frame_attachments;
    rtd->attachment_frame_count = per_frame_attachments ? slots : 1u;

    // 带已在上面 AcquireBand 成功 ⇒ 本函数此后任一失败路径都必须归还，否则带泄漏
    //（只增不还正是本改造要根除的病）。用 scope guard 收口：成功走到登记入册时 Dismiss。
    struct BandGuard
    {
        OffscreenSlotBands *bands; uint32_t base; uint32_t slots; bool armed = true;
        ~BandGuard(){ if(armed) bands->ReleaseBand(base, slots); }
        void Dismiss(){ armed = false; }
    } band_guard{ &slot_bands, band_base, slots };

    rtd->cmd_bufs                   = new vk::RenderCmdBuffer *[slots]();
    rtd->queues                     = new vk::Queue *[slots]();

    if(!rtd->cmd_bufs || !rtd->queues)
    {
        GLogError("[RenderTargetManager] %s: 槽数组分配失败", name.c_str());
        rtd->Clear();
        delete rtd;
        return(nullptr);
    }

    // 车道（A1）：本 RT 的 timeline 信号量 —— 提交时 signal、主帧提交 await 本帧的值，
    // 取代改造前的二进制「渲染完成」信号量（二进制每帧重复 signal 需要配对的等待方）。
    rtd->lane = device->CreateTimelineSemaphore(name + ":Lane");

    if(!rtd->lane)
    {
        GLogError("[RenderTargetManager] %s: 车道（timeline 信号量）创建失败", name.c_str());
        rtd->Clear();
        delete rtd;
        return(nullptr);
    }

    for(uint32_t i = 0; i < slots; i++)
    {
        const AnsiString slot_name = name + ":RT[slot" + AnsiString::numberOf(i) + "]";

        rtd->queues[i]   = device->CreateQueue(slot_name, 1, false);
        rtd->cmd_bufs[i] = device->CreateRenderCommandBuffer(slot_name);

        if(!rtd->queues[i] || !rtd->cmd_bufs[i])
        {
            GLogError("[RenderTargetManager] %s: 槽 %u 设备资源创建失败", name.c_str(), i);
            rtd->Clear();
            delete rtd;
            return(nullptr);
        }
    }

    if(!CreateAttachments(rtd, name, fbi))
    {
        rtd->Clear();
        delete rtd;
        return(nullptr);
    }

    {
        const AnsiString rt_name = name + ":RT";

        vk::OffscreenRenderTarget *rt = new vk::OffscreenRenderTarget(rtd);
        if(register_debug_capture && ULRE_DEBUG_ON(DebugBridge))
            rt->RegisterDebugCapture(name.c_str());

        // 登记入注册表：所有权归本 Manager，创建方拿到的只是 RenderTargetOwnership（释放意图凭证），
        // 裸指针场景用 Destroy()，不得手动 delete。带信息一并登记 ⇒ Destroy 时归还。
        RenderTargetEntry entry;
        entry.name       = name;
        entry.rt         = rt;
        entry.slot_base  = band_base;
        entry.slot_count = slots;

        // 身份发放是登记的一部分：发放失败则不登记、不留半成品（带由 band_guard 归还，
        // 目标对象在此销毁）。
        entry.handle = target_slots.Acquire(rt);

        if(!entry.handle.IsValid())
        {
            GLogError("[RenderTargetManager] %s: 目标身份分配失败，创建回滚", name.c_str());
            delete rt;
            return(nullptr);
        }

        registry.Add(new RenderTargetEntry(entry));

        band_guard.Dismiss();   // 带的所有权移交 registry（由 Destroy 归还）

        return rt;
    }
}

bool RenderTargetManager::CreateAttachments(vk::RenderTargetData *data,const AnsiString &name,const vk::FramebufferInfo *fbi)
{
    if(!data || !fbi)
        return(false);

    if(!tex_manager)
        tex_manager = GetGraphicsContext() ? GetGraphicsContext()->GetTextureManager() : nullptr;
    if(!rp_manager)
        rp_manager = GetGraphicsContext() ? GetGraphicsContext()->GetRenderPassManager() : nullptr;

    if(!tex_manager || !rp_manager)
        return(false);

    const uint32_t color_count  = fbi->GetColorCount();
    const VkExtent2D extent     = fbi->GetExtent();
    const VkFormat depth_format = fbi->GetDepthFormat();

    if(color_count==0 && depth_format==PF_UNDEFINED)
        return(false);

    vk::RenderPass *rp = rp_manager->AcquireRenderPass(fbi);
    if(!rp)
        return(false);

    const uint32_t frame_count = data->attachment_frame_count ? data->attachment_frame_count : 1u;
    const uint32_t max_attachments = frame_count * color_count;

    AutoDeleteArray<vk::Texture2D *> frame_colors(color_count ? color_count : 1);
    AutoDeleteArray<vk::ImageView *> frame_ivs(color_count ? color_count : 1);

    vk::Framebuffer **fbos = new vk::Framebuffer *[frame_count]();
    vk::Texture2D **colors = max_attachments ? new vk::Texture2D *[max_attachments]() : nullptr;
    vk::Texture2D **depths = new vk::Texture2D *[frame_count]();

    if(!fbos || (max_attachments && !colors) || !depths)
    {
        delete[] fbos;
        delete[] colors;
        delete[] depths;
        return(false);
    }

    uint32_t created_colors = 0;
    uint32_t created_depths = 0;
    bool ok = true;

    for(uint32_t frame=0; frame<frame_count && ok; ++frame)
    {
        vk::Texture2D **tp = frame_colors;
        vk::ImageView **iv = frame_ivs;

        for(uint32_t c=0; c<color_count; ++c)
        {
            const AnsiString suffix = (frame_count>1)
                ? AnsiString(":Color[") + AnsiString::numberOf(frame) + "][" + AnsiString::numberOf(c) + "]"
                : AnsiString(":Color[") + AnsiString::numberOf(c) + "]";

            vk::Texture2D *tex = tex_manager->CreateTexture2D(
                new vk::ColorAttachmentTextureCreateInfo(fbi->GetColorFormatList().GetData()[c], extent, ToU8String(name + suffix)));

            if(!tex)
            {
                ok = false;
                break;
            }

            colors[frame*color_count+c] = tex;
            ++created_colors;
            *tp++ = tex;
            *iv++ = tex->GetImageView();
        }

        if(!ok)
            break;

        vk::Texture2D *depth_texture = nullptr;

        if(depth_format!=PF_UNDEFINED)
        {
            const AnsiString suffix = (frame_count>1)
                ? AnsiString(":Depth[") + AnsiString::numberOf(frame) + "]"
                : AnsiString(":Depth");

            depth_texture = tex_manager->CreateTexture2D(
                new vk::DepthAttachmentTextureCreateInfo(depth_format, extent, ToU8String(name + suffix)));

            if(!depth_texture)
            {
                ok = false;
                break;
            }

            depths[frame] = depth_texture;
            ++created_depths;
        }

        vk::Framebuffer *fb = CreateFBO(rp, frame_ivs, color_count,
                                        depth_texture ? depth_texture->GetImageView() : nullptr);

        if(!fb)
        {
            ok = false;
            break;
        }

        fbos[frame] = fb;
    }

    if(!ok)
    {
        for(uint32_t f=0; f<frame_count; ++f)
        {
            if(fbos[f]) delete fbos[f];
            if(depths[f]) tex_manager->Destory(depths[f]);
        }
        for(uint32_t i=0; i<created_colors; ++i)
            if(colors[i]) tex_manager->Destory(colors[i]);
        delete[] fbos;
        delete[] colors;
        delete[] depths;
        return(false);
    }

    data->fbos = fbos;
    data->color_textures = colors;
    data->depth_textures = depths;
    data->color_count = color_count;

    const OSString rt_name = FromRenderTargetName(name);

    // URI 寻址保留单附件语义：共享模式绑定唯一集合，PerFrame 模式绑定第 0 帧。
    if(color_count>0 && colors)
    {
        for(uint32_t c=0; c<color_count; ++c)
            if(colors[c])
                tex_manager->BindRenderTargetTextures(rt_name, colors[c], MakeColorAttachmentName(c));
    }
    if(depths[0])
        tex_manager->BindRenderTargetTextures(rt_name, depths[0], OSString(kTextureURIAttachmentDepth));

    return(true);
}

bool RenderTargetManager::RebuildOffscreenRT(vk::OffscreenRenderTarget *rt,const RenderTargetDesc &desc)
{
    if(!rt)
        return(false);

    vk::RenderTargetData *data = rt->data;      // friend class RenderTargetManager
    if(!data)
        return(false);

    // ---- 1. 先解析出新配置 ----
    // 必须在释放旧资源之前完成：解析失败（如设备不可用）时旧纹理与 FBO 保持完好，
    // 否则 RT 会停在"资源已释放但没重建"的残废状态。
    vk::FramebufferInfo fbi;

    if(!ResolveFramebufferInfo(desc, fbi))
        return(false);

    // ---- 2. 排空本 RT 在途提交 ----
    // 附件纹理和 framebuffer 可能在上一帧的离屏提交里仍被 GPU 读写（阴影 pass、后处理）。
    // Destroy() 走的是 device->WaitIdle()，此处却直接释放 ⇒ 驱动层 Use-After-Free /
    // 校验层报 FBO 与 image view 被销毁时仍在使用。这里按本 RT 自己的帧槽 fence 精确等待，
    // 不引入全局 WaitIdle（那是全设备停顿）。
    if(data->queues)
    {
        for(uint32_t i = 0; i < data->slot_count; ++i)
        {
            if(!data->queues[i])
                continue;

            if(!data->queues[i]->WaitLastSubmitFence() && !data->queues[i]->WaitQueue())
            {
                GLogError("[RenderTargetManager] Cannot rebuild target %s: offscreen slot %u is still in flight",
                          desc.name.IsEmpty() ? "RT" : desc.name.c_str(), i);
                return(false);
            }
        }
    }

    // ---- 3. 销毁旧 framebuffer，再销毁其附件纹理 ----
    // Vulkan framebuffer 依赖 image views，必须先销毁 framebuffer。
    AnsiString name = desc.name;
    if(name.IsEmpty())
        name = "RT_" + AnsiString::numberOf(desc.width) + "x" + AnsiString::numberOf(desc.height);

    // 附件纹理即将被销毁 ⇒ 先把所有引用本 RT 的句柄退回 MetaOnly，
    // 否则句柄会继续指向已销毁的 Texture2D。重建成功后 CreateAttachments 会重新接上。
    tex_manager->UnbindRenderTargetTextures(FromRenderTargetName(name));

    const uint32_t attachment_frames = data->attachment_frame_count;
    const uint32_t attachment_colors = data->color_count;

    if(data->fbos)
    {
        for(uint32_t f=0; f<attachment_frames; ++f)
            SAFE_CLEAR(data->fbos[f]);
        delete[] data->fbos;
        data->fbos = nullptr;
    }

    if(data->color_textures)
    {
        for(uint32_t i=0; i<attachment_frames*attachment_colors; ++i)
            if(data->color_textures[i])
                tex_manager->Destory(data->color_textures[i]);
        delete[] data->color_textures;
        data->color_textures = nullptr;
    }

    if(data->depth_textures)
    {
        for(uint32_t f=0; f<attachment_frames; ++f)
            if(data->depth_textures[f])
                tex_manager->Destory(data->depth_textures[f]);
        delete[] data->depth_textures;
        data->depth_textures = nullptr;
    }

    // queue / cmd_buf / render_complete_semaphore 由设备侧持有，保留复用；
    // 这里只替换随尺寸变化的附件与 framebuffer。
    data->color_count = 0;
    data->attachment_frame_count = data->per_frame_attachments ? data->slot_count : 1u;

    // ---- 4. 按新尺寸与附件配置重建 ----
    const bool created=CreateAttachments(data, name, &fbi);
    if(rt->HasDebugCapture())
        rt->RegisterDebugCapture();
    return created;
}

bool RenderTargetManager::Resize(vk::IRenderTarget *rt,const uint32_t width,const uint32_t height)
{
    if(!rt || width == 0 || height == 0)
        return(false);

    for(RenderTargetEntry &entry : Entries())
    {
        if(entry.rt != rt)
            continue;

        // 借用中不得重建：Rebuild 会替换附件纹理，借用方手里的 GetColorTexture()
        // 结果会立刻失效。与 Destroy 同口径 —— 拒绝而不改变状态。
        if(entry.handle.IsValid() && target_slots.BorrowCountOf(entry.handle) != 0)
        {
            GLogWarning("[RenderTargetManager] 拒绝重建正在被借用的目标 %s（borrow=%u）",
                        entry.name.c_str(),
                        target_slots.BorrowCountOf(entry.handle));
            return false;
        }

        if(!entry.desc.resizable)
            return(false);

        RenderTargetDesc desc = entry.desc;
        desc.width  = width;
        desc.height = height;

        if(!RebuildOffscreenRT(static_cast<vk::OffscreenRenderTarget *>(rt), desc))
            return(false);

        entry.desc = desc;

        // 同步 RT 自身 extent 与视口 UBO
        VkExtent2D ext;
        ext.width  = width;
        ext.height = height;
        rt->OnResize(ext);
        if(target_observer)
            target_observer->OnRenderTargetResized(rt, ext.width, ext.height);

        return(true);
    }

    return(false);
}

bool RenderTargetManager::ReleaseTargetEntry(vk::IRenderTarget *rt)
{
    if (!rt)
        return false;

    for (int it_index = 0; it_index < registry.GetCount(); ++it_index)
    {
        RenderTargetEntry *const it = registry[it_index];

        if (!it || it->rt != rt)
            continue;

        if (it->retire_requested)
        {
            --retire_requested_count_;
            it->retire_requested = false;
        }

        // 归还本 RT 占用的数据槽带（erase 前先取带信息；带随 RT 生命周期回收——
        // 历史只增游标不归还 ⇒ CSM 一次 Enable 即耗尽 4 带、二次 Enable 必越界）
        if (it->slot_base != OffscreenSlotBands::kInvalidBase && it->slot_count > 0)
            slot_bands.ReleaseBand(it->slot_base, it->slot_count);

        if (tex_manager)
        {
            // RT 消失 ⇒ 引用它的句柄退回 MetaOnly（材质不会继续往一个不存在的目标上绑）
            tex_manager->UnbindRenderTargetTextures(FromRenderTargetName(it->name));
        }

        ValueArray<vk::Texture2D *> attachments;

        if (auto *offscreen = dynamic_cast<vk::OffscreenRenderTarget *>(rt); offscreen && offscreen->data)
        {
            vk::RenderTargetData *const data = offscreen->data;
            const uint32_t frames = data->attachment_frame_count;

            for (uint32_t f = 0; f < frames; ++f)
            {
                for (uint32_t i = 0; i < data->color_count; ++i)
                    if (vk::Texture2D *texture = data->GetColorTextureAt(f, i))
                        attachments.Add(texture);

                if (vk::Texture2D *texture = data->GetDepthTextureAt(f))
                    attachments.Add(texture);
            }
        }
        else
        {
            for (uint32_t i = 0; i < rt->GetColorCount(); ++i)
                if (vk::Texture2D *texture = rt->GetColorTexture(i))
                    attachments.Add(texture);

            if (vk::Texture2D *texture = rt->GetDepthTexture())
                attachments.Add(texture);
        }

        registry.DeleteAt(it_index);
        delete rt;

        if (tex_manager)
            for (vk::Texture2D *texture : attachments)
                tex_manager->Destory(texture);

        return true;
    }

    return false;
}

void RenderTargetManager::ReleaseTargetNow(void *owner, void *payload)
{
    if (!owner || !payload)
        return;

    static_cast<RenderTargetManager *>(owner)->ReleaseTargetEntry(
        static_cast<vk::IRenderTarget *>(payload));
}

bool RenderTargetManager::Destroy(vk::IRenderTarget *rt, const vk::GpuSubmissionToken *usage_token)
{
    if(!rt)
        return(false);

    for(int it_index=0;it_index<registry.GetCount();++it_index)
    {
        RenderTargetEntry *const it=registry[it_index];

        if(it->rt != rt)
            continue;

        // 已入队等完成证明：队列已接管责任，重复 Destroy 不得再入队一次。
        // （物理回收由 ReleaseTargetNow / PumpRenderTargetRetirement 兑现在队列记录上。）
        if(it->retire_requested && !it->handle.IsValid())
            return true;

        // 借用中 ⇒ 整体拒绝：身份与设备资源都不动。
        //
        // 为什么不是「先让身份失效再推迟销毁」：目标没有第二份所有权记录，一旦身份
        // 失效而销毁又因借用没能完成，调用方再也无法按句柄表达「我还要这个目标」。
        // 拒绝销毁、等借用归还后重试，是唯一可判定且不留残废状态的语义
        // （与管线不同：管线是可重建的派生资源）。
        if(it->handle.IsValid() && target_slots.BorrowCountOf(it->handle) != 0)
        {
            GLogWarning("[RenderTargetManager] 拒绝销毁正在被借用的目标 %s（borrow=%u）",
                        it->name.c_str(),
                        target_slots.BorrowCountOf(it->handle));

            // RT-1：拒绝不等于把责任推回调用方 —— 登记这一条「已受理的退休请求」，
            // 借用归零后由 PumpRenderTargetRetirement 推进。
            if(!it->retire_requested)
            {
                it->retire_requested = true;
                ++retire_requested_count_;
            }

            return false;
        }

        vk::Device *device = rt->GetDevice();

        // RT-2：设备已证明静默 ⇒ 立即回收。这是唯一的免凭据销毁依据。
        if(!device || device->IsQuiesceProven())
        {
            if(it->handle.IsValid())
            {
                vk::IRenderTarget *released = nullptr;
                target_slots.ReleaseSlot(it->handle, released);
                it->handle = RenderTargetHandle();
            }

            return ReleaseTargetEntry(rt);
        }

        // RT-2：设备未静默。用目标最近一次成功提交的凭据推迟回收，绝不在这里
        // 同步 WaitIdle —— 那会让一次目标销毁停顿整个设备（所有队列）。
        // 目标若没有自己的队列提交（如 DebugView 目标直接写入主交换链命令缓冲），
        // 调用方可提供覆盖这次使用的提交凭据。
        const vk::GpuSubmissionToken &own_token = rt->GetLastQueueSubmission();
        const vk::GpuSubmissionToken &token =
            (usage_token && usage_token->IsValid()) ? *usage_token : own_token;

        if(token.IsValid() &&
           retired_targets_.Enqueue(rt, this, ReleaseTargetNow, token, "render-target"))
        {
            // 身份当场失效（此后任何句柄解析失败），载荷与登记保留到完成证明到位。
            if(it->handle.IsValid())
            {
                vk::IRenderTarget *released = nullptr;
                const RenderTargetSlotMap::ReleaseResult release_result =
                    target_slots.ReleaseSlot(it->handle, released);

                it->handle = RenderTargetHandle();

                if(release_result == RenderTargetSlotMap::ReleaseResult::DeferredUses)
                {
                    // 借用检查与失效之间被抢到借用：载荷随后由借用的最终归还接回
                    // （DrainDeferredTargets）。此处只记录，不撤销已受理的退休。
                    GLogWarning("[RenderTargetManager] 目标 %s 在退休过程中出现新借用，等归还后回收",
                                it->name.c_str());
                }
            }

            return true;
        }

        // 没有可判定凭据（目标从未提交成功）⇒ 保留登记并等泵在下一次提交后重试。
        if(!it->retire_requested)
        {
            it->retire_requested = true;
            ++retire_requested_count_;
        }

        GLogVerbose("[RenderTargetManager] 目标 %s 暂无可判定完成凭据，退休推迟到帧边界",
                    it->name.c_str());
        return false;
    }

    return(false);
}

int RenderTargetManager::PumpRenderTargetRetirement(const vk::SubmissionCompletionOracle *oracle)
{
    int released = retired_targets_.Pump(oracle, this);

    vk::Device *device = GetDevice();
    const bool quiesced = device && device->IsQuiesceProven();

    // 倒序：ReleaseTargetEntry 会摘除登记。
    for (int i = registry.GetCount() - 1; i >= 0; --i)
    {
        RenderTargetEntry *const it = registry[i];

        if (!it || !it->retire_requested)
            continue;

        // 借用中的条目等借用归还；归还后会再走一次本泵。
        if (it->handle.IsValid() && target_slots.BorrowCountOf(it->handle) != 0)
            continue;

        vk::IRenderTarget *const rt = it->rt;

        if (!rt)
            continue;

        // ① 静默已证明 ⇒ 免凭据回收（关闭路径唯一的兜底依据）。
        if (quiesced)
        {
            if (it->handle.IsValid())
            {
                vk::IRenderTarget *handed = nullptr;
                target_slots.ReleaseSlot(it->handle, handed);
                it->handle = RenderTargetHandle();
            }

            if (ReleaseTargetEntry(rt))
                ++released;
            continue;
        }

        // ② 身份仍有效：拿目标最近一次提交凭据入队。
        if (!it->handle.IsValid())
            continue;   // 已入队等完成证明，或已失效待静默点

        const vk::GpuSubmissionToken &token = rt->GetLastQueueSubmission();

        if (!token.IsValid())
            continue;   // 仍然没有凭据：保持受理状态，下一帧再试

        if (!retired_targets_.Enqueue(rt, this, ReleaseTargetNow, token, "render-target-pump"))
            continue;

        vk::IRenderTarget *handed = nullptr;
        target_slots.ReleaseSlot(it->handle, handed);
        it->handle = RenderTargetHandle();
    }

    return released;
}

vk::IRenderTarget *RenderTargetManager::Find(const AnsiString &name)const
{
    for(const RenderTargetEntry &entry : Entries())
    {
        // 已受理退休的目标身份已失效：它不再是可寻址对象，绝不交给新使用者。
        if(entry.retire_requested)
            continue;

        if(entry.name == name)
            return entry.rt;
    }

    return(nullptr);
}

void RenderTargetManager::Release()
{
    // 统一回收所有仍登记的 RT（GraphModuleManager 销毁前调用）。
    //
    // 必须逐条走 Destroy：它会归还数据槽带、解绑并销毁附件纹理、让身份失效，
    // 并且在设备未静默时拒绝销毁。旧写法直接 `delete entry.rt`，附件纹理与带
    // 信息一起漏掉，也不等设备静默（在飞命令仍可能写这些附件）。
    {
        // RT-2：关闭路径上「未来提交」不会再来，已入队记录只能靠设备静默兑现。
        // 静默已证明 ⇒ 兑现全部在册记录；未证明 ⇒ 保留并计入下方残留告警。
        vk::Device *device = GetDevice();

        if (device && device->IsQuiesceProven())
        {
            int settled = 0;

            while (retired_targets_.PendingCount() > 0)
            {
                ValueArray<vk::DeferredRetirementQueue::Record> pending;
                retired_targets_.Drain(pending);

                if (pending.GetCount() == 0)
                    break;

                for (const auto &record : pending)
                {
                    if (!record.release)
                        continue;

                    record.release(record.owner, record.payload);
                    ++settled;
                }
            }

            if (settled > 0)
                GLogNotice("[RenderTargetManager] 关闭期按设备静默兑现 %d 个在飞退休目标", settled);
        }

        ValueArray<vk::IRenderTarget *> snapshot;

        for (const RenderTargetEntry &entry : Entries())
            if (entry.rt)
                snapshot.Add(entry.rt);

        for (int i = 0; i < snapshot.GetCount(); ++i)
            Destroy(snapshot[i]);
    }

    // 仍有登记 ⇒ 被借用（Destroy 拒绝）或走了推迟回收。关闭身份域并取走
    // 无借用载荷；借用中的按 fail-closed 保留（宁可关停期泄漏，也不 UAF）。
    if (!registry.IsEmpty())
    {
        RenderTargetSlotMap::CloseBlockers blockers;

        ValueArray<vk::IRenderTarget *> leftover;
        const RenderTargetSlotMap::CloseResult result =
            target_slots.TryCloseAndTakeAlive(leftover, nullptr, &blockers);

        for (int i = 0; i < leftover.GetCount(); ++i)
            ReleaseTargetEntry(leftover[i]);

        if (result == RenderTargetSlotMap::CloseResult::BlockedByUses)
        {
            GLogWarning("[RenderTargetManager] 关闭时仍有 %u 个目标借用未归还；"
                        "剩余 %u 个目标按 fail-closed 保留（不 UAF，仅在关停期泄漏）",
                        blockers.borrow_slots,
                        static_cast<uint32>(registry.GetCount()));
        }

        registry.Clear();
    }

    // 借用已归还的推迟载荷：此时才可能真正回收。
    DrainDeferredTargets();

    // RT-2：队列里仍有记录 ⇒ 静默未证明且凭据未到。不能在这里假装兑现（fail-closed
    // 保留），但必须让它在关闭报告里可见，而不是安静地漏掉。
    if (retired_targets_.PendingCount() > 0)
    {
        GLogError("[RenderTargetManager] 关闭时仍有 %u 个目标退休记录未兑现"
                  "（设备静默未证明且凭据未到位），按 fail-closed 保留",
                  static_cast<uint32>(retired_targets_.PendingCount()));
    }

    if (retire_requested_count_ > 0)
    {
        GLogError("[RenderTargetManager] 关闭时仍有 %u 条已受理的退休请求未推进",
                  static_cast<uint32>(retire_requested_count_));
        retire_requested_count_ = 0;
    }

    // 全部 RT 已销毁 ⇒ 带记账整体归零（与逐条 ReleaseBand 等价；若漏掉这行，
    // Release 后管理器若被复用（理论上不会）会带着假占用的位图）
    slot_bands.Reset();
}

void RenderTargetManager::DrainDeferredTargets()
{
    ValueArray<vk::IRenderTarget *> pending;
    target_slots.TakePendingReleased(pending);

    for (int i = 0; i < pending.GetCount(); ++i)
    {
        vk::IRenderTarget *rt = pending[i];

        // 统一回收顺序只在一处：槽带 → 解绑 → 附件 → 摘登记 → 销毁目标。
        const bool found = ReleaseTargetEntry(rt);

        // R7 兜底（rh7-target-retire）：槽表已经把载荷交出，registry 里却找不到对应条目
        // ⇒ 若在这里静默 continue，这份载荷就再也不会被销毁（无人可解析、无人登记），
        // 属于不可观测的泄漏。登记已不存在说明带/绑定早已处理过，故此时直接销毁并告警。
        if (!found)
        {
            GLogError("[RenderTargetManager] 推迟回收的目标 %p 不在 registry 中："
                      "已直接销毁以避免不可见泄漏（若反复出现说明登记与槽表失配）", (void *)rt);
            delete rt;
        }
    }
}

void RenderTargetManager::OnResize(const VkExtent2D &extent)
{
    // 只重建显式声明 follow_window 的 RT。
    // 离屏 RT 尺寸通常与窗口无关（如固定 512x512 的 RTT），不应被窗口缩放连带改变；
    // Swapchain RT 不在本 registry 中，由 SwapchainModule 自行处理。
    if(extent.width == 0 || extent.height == 0)
        return;

    for(RenderTargetEntry &entry : Entries())
    {
        if(!entry.rt)
            continue;

        if(!entry.desc.follow_window || !entry.desc.resizable)
            continue;

        if(entry.handle.IsValid() && target_slots.BorrowCountOf(entry.handle) != 0)
        {
            GLogWarning("[RenderTargetManager] follow-window 目标 %s 正在被借用，跳过本次重建",
                        entry.name.c_str());
            continue;
        }

        RenderTargetDesc desc = entry.desc;

        desc.width  = extent.width;
        desc.height = extent.height;

        if(!RebuildOffscreenRT(static_cast<vk::OffscreenRenderTarget *>(entry.rt), desc))
        {
            GLogError("[RenderTargetManager] follow-window RT resize to %ux%u failed",
                      extent.width, extent.height);
            continue;
        }

        entry.desc = desc;
        entry.rt->OnResize(extent);
        if(target_observer)
            target_observer->OnRenderTargetResized(entry.rt, extent.width, extent.height);
    }
}

}//namespace hgl::scene

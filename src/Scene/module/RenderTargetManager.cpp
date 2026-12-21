#include<hgl/log/LogModules.h>
#include <cstdint>
#include <vulkan/vulkan.h>
#include <hgl/scene/GraphTypes.h>
#include <hgl/scene/module/GraphModule.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/RenderPassManager.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/render/RenderTargetObserver.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/vulkan/assets/RenderTargetAsset.h>
#include<hgl/scene/assets/TextureURI.h>
#include <hgl/Macro.h>
#include <hgl/type/MemoryAlloc.h>
#include <hgl/type/Smart.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>   // R3-D: RunRawQueueOp（未追踪队列操作统一入口）
#include <hgl/render/vulkan/Format.h>
#include <hgl/render/vulkan/VKFramebuffer.h>
#include <hgl/render/vulkan/VKImageView.h>
#include <hgl/render/vulkan/VKRenderAttachmentInfo.h>
#include <hgl/render/vulkan/VKRenderPass.h>
#include <hgl/render/vulkan/VKRenderTargetData.h>
#include<hgl/render/vulkan/VKOffscreenRenderTarget.h>
#include<hgl/debug/DebugChannel.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/VKTextureCreateInfo.h>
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

    // 离屏 RT 不再占用全局数据槽带；每个目标只管理自身私有的在途提交资源。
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

bool RenderTargetManager::ResolveFramebufferInfo(const RenderTargetDesc &desc,::hgl::render::vulkan::FramebufferInfo &fbi)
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

    ::hgl::render::vulkan::FramebufferInfo fbi;

    if(!ResolveFramebufferInfo(desc, fbi))
        return(empty_handle);

    AnsiString name = desc.name;

    if(name.IsEmpty())
        name = "RT_" + AnsiString::numberOf(desc.width) + "x" + AnsiString::numberOf(desc.height);

    ::hgl::render::vulkan::OffscreenRenderTarget *rt = CreateOffscreenRT(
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
        MLogErrorF(SceneModule,"[RenderTargetManager] CreateFromSpec: 规约非法（name={}）", spec.name.c_str());
        return RenderTargetOwnership();
    }

    // 名字是 rt: 的寻址键，重名会让「这张纹理来自哪个 RT」变得不确定 ⇒ fail-fast
    if(Find(desc.name))
    {
        MLogErrorF(SceneModule,"[RenderTargetManager] CreateFromSpec: 同名 RenderTarget 已存在（{}）", desc.name.c_str());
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
    ::hgl::render::vulkan::IRenderTarget *const rt=target;

    manager=nullptr;
    target =nullptr;

    if(!m)
    {
        // Manager 不可达（关停后期）⇒ 目标已经随设备/注册表一起收走，此处不碰。
        MLogErrorF(SceneModule,"[RenderTargetOwnership] 无管理器可归还目标 {:p}（关停期已收权，不在此销毁）",(void *)rt);
        return;
    }

    // 这只是**提交释放意图**。RT-1：被受理即代表管理器接下「什么时候真销毁」这个
    // 责任（借用归零 + 凭据到位后由帧边界泵推进），调用方不需要第二次机会。
    if (m->Destroy(rt))
        return;

    if (m->HandleOf(rt).IsValid() || m->IsRetirePending(rt))
    {
        // 已受理：借用未归还，或还没有可判定完成凭据。管理器会在帧边界重试。
        MLogWarningF(SceneModule,"[RenderTargetOwnership] 释放请求已受理，但仍在等待（借用/凭据）：目标由 RenderTargetManager 继续登记并按帧边界推进回收");
        return;
    }

    // 未受理：目标根本不在管理器里（或在受理前已失效）—— 这是真泄漏，必须可见。
    MLogErrorF(SceneModule,"[RenderTargetOwnership] 释放请求未被受理：目标 {:p} 不属于该管理器，没有任何一侧持有其销毁责任",(void *)rt);
}

::hgl::render::vulkan::OffscreenRenderTarget *RenderTargetManager::CreateOffscreenRT(RenderTargetObserver *observer,
                                                              const AnsiString &name,
                                                              const ::hgl::render::vulkan::FramebufferInfo *fbi,
                                                              const uint32_t slot_count,
                                                              const bool register_debug_capture,
                                                              const bool per_frame_attachments)
{
    if(!fbi || !observer)
        return(nullptr);

    ::hgl::render::vulkan::Device *device = GetDevice();
    if(!device)
        return(nullptr);

    // 成员可能由构造函数传入；为空时回退到 GraphicsContext 上取（防御 rt_manager 先于其他模块构造）
    if(!tex_manager)
        tex_manager = GetGraphicsContext() ? GetGraphicsContext()->GetTextureManager() : nullptr;
    if(!rp_manager)
        rp_manager = GetGraphicsContext() ? GetGraphicsContext()->GetRenderPassManager() : nullptr;

    if(!tex_manager || !rp_manager)
        return(nullptr);

    ::hgl::render::vulkan::RenderTargetData *rtd = new ::hgl::render::vulkan::RenderTargetData{};
    rtd->device = device;       // Clear() 需在销毁同步对象前 WaitIdle

    // ---- RT 私有在途提交槽 ----
    // 每个槽独占一组 {cmd_buf, queue(1 fence)}；数量只由本 RT 自己的 slot_count 决定，
    // 不再占用任何全引擎共享的数据槽带。
    const uint32_t slots = (slot_count > 0) ? slot_count : 1;

    rtd->slot_count             = slots;
    rtd->slot_index             = slots - 1;              // 首次 BeginRender 前进后落在槽 0
    rtd->per_frame_attachments  = per_frame_attachments;
    rtd->attachment_frame_count = per_frame_attachments ? slots : 1u;

    rtd->cmd_bufs                   = new ::hgl::render::vulkan::RenderCmdBuffer *[slots]();
    rtd->queues                     = new ::hgl::render::vulkan::Queue *[slots]();

    if(!rtd->cmd_bufs || !rtd->queues)
    {
        MLogErrorF(SceneModule,"[RenderTargetManager] {}: 槽数组分配失败", name.c_str());
        rtd->Clear();
        delete rtd;
        return(nullptr);
    }

    // 车道（A1）：本 RT 的 timeline 信号量 —— 提交时 signal、主帧提交 await 本帧的值，
    // 取代改造前的二进制「渲染完成」信号量（二进制每帧重复 signal 需要配对的等待方）。
    rtd->lane = device->CreateTimelineSemaphore(name + ":Lane");

    if(!rtd->lane)
    {
        MLogErrorF(SceneModule,"[RenderTargetManager] {}: 车道（timeline 信号量）创建失败", name.c_str());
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
            MLogErrorF(SceneModule,"[RenderTargetManager] {}: 槽 {} 设备资源创建失败", name.c_str(), i);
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

        ::hgl::render::vulkan::OffscreenRenderTarget *rt = new ::hgl::render::vulkan::OffscreenRenderTarget(rtd);
        if(register_debug_capture && ULRE_DEBUG_ON(DebugBridge))
            rt->RegisterDebugCapture(name.c_str());

        // 登记入注册表：所有权归本 Manager，创建方拿到的只是 RenderTargetOwnership（释放意图凭证），
        // 裸指针场景用 Destroy()，不得手动 delete。
        RenderTargetEntry entry;
        entry.name       = name;
        entry.rt         = rt;

        // 身份发放是登记的一部分：发放失败则不登记、不留半成品（目标对象在此销毁）。
        entry.handle = target_slots.Acquire(rt);

        if(!entry.handle.IsValid())
        {
            MLogErrorF(SceneModule,"[RenderTargetManager] {}: 目标身份分配失败，创建回滚", name.c_str());
            delete rt;
            return(nullptr);
        }

        registry.Add(new RenderTargetEntry(entry));

        return rt;
    }
}

bool RenderTargetManager::CreateAttachments(::hgl::render::vulkan::RenderTargetData *data,const AnsiString &name,const ::hgl::render::vulkan::FramebufferInfo *fbi)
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

    ::hgl::render::vulkan::RenderPass *rp = rp_manager->AcquireRenderPass(fbi);
    if(!rp)
        return(false);

    const uint32_t frame_count = data->attachment_frame_count ? data->attachment_frame_count : 1u;
    const uint32_t max_attachments = frame_count * color_count;

    AutoDeleteArray<::hgl::render::vulkan::Texture2D *> frame_colors(color_count ? color_count : 1);
    AutoDeleteArray<::hgl::render::vulkan::ImageView *> frame_ivs(color_count ? color_count : 1);

    ::hgl::render::vulkan::Framebuffer **fbos = new ::hgl::render::vulkan::Framebuffer *[frame_count]();
    ::hgl::render::vulkan::Texture2D **colors = max_attachments ? new ::hgl::render::vulkan::Texture2D *[max_attachments]() : nullptr;
    ::hgl::render::vulkan::Texture2D **depths = new ::hgl::render::vulkan::Texture2D *[frame_count]();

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
        ::hgl::render::vulkan::Texture2D **tp = frame_colors;
        ::hgl::render::vulkan::ImageView **iv = frame_ivs;

        for(uint32_t c=0; c<color_count; ++c)
        {
            const AnsiString suffix = (frame_count>1)
                ? AnsiString(":Color[") + AnsiString::numberOf(frame) + "][" + AnsiString::numberOf(c) + "]"
                : AnsiString(":Color[") + AnsiString::numberOf(c) + "]";

            ::hgl::render::vulkan::Texture2D *tex = tex_manager->CreateTexture2D(
                new ::hgl::render::vulkan::ColorAttachmentTextureCreateInfo(fbi->GetColorFormatList().GetData()[c], extent, ToU8String(name + suffix)));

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

        ::hgl::render::vulkan::Texture2D *depth_texture = nullptr;

        if(depth_format!=PF_UNDEFINED)
        {
            const AnsiString suffix = (frame_count>1)
                ? AnsiString(":Depth[") + AnsiString::numberOf(frame) + "]"
                : AnsiString(":Depth");

            depth_texture = tex_manager->CreateTexture2D(
                new ::hgl::render::vulkan::DepthAttachmentTextureCreateInfo(depth_format, extent, ToU8String(name + suffix)));

            if(!depth_texture)
            {
                ok = false;
                break;
            }

            depths[frame] = depth_texture;
            ++created_depths;
        }

        ::hgl::render::vulkan::Framebuffer *fb = CreateFBO(rp, frame_ivs, color_count,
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

bool RenderTargetManager::RebuildOffscreenRT(::hgl::render::vulkan::OffscreenRenderTarget *rt,const RenderTargetDesc &desc)
{
    if(!rt)
        return(false);

    ::hgl::render::vulkan::RenderTargetData *data = rt->data;      // friend class RenderTargetManager
    if(!data)
        return(false);

    // ---- 1. 先解析出新配置 ----
    // 必须在释放旧资源之前完成：解析失败（如设备不可用）时旧纹理与 FBO 保持完好，
    // 否则 RT 会停在"资源已释放但没重建"的残废状态。
    ::hgl::render::vulkan::FramebufferInfo fbi;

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
                MLogErrorF(SceneModule,"[RenderTargetManager] Cannot rebuild target {}: offscreen slot {} is still in flight",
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

bool RenderTargetManager::Resize(::hgl::render::vulkan::IRenderTarget *rt,const uint32_t width,const uint32_t height)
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
            MLogWarningF(SceneModule,"[RenderTargetManager] 拒绝重建正在被借用的目标 {}（borrow={}）",
                        entry.name.c_str(),
                        target_slots.BorrowCountOf(entry.handle));
            return false;
        }

        if(!entry.desc.resizable)
            return(false);

        RenderTargetDesc desc = entry.desc;
        desc.width  = width;
        desc.height = height;

        if(!RebuildOffscreenRT(static_cast<::hgl::render::vulkan::OffscreenRenderTarget *>(rt), desc))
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

bool RenderTargetManager::ReleaseTargetEntry(::hgl::render::vulkan::IRenderTarget *rt)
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

        if (tex_manager)
        {
            // RT 消失 ⇒ 引用它的句柄退回 MetaOnly（材质不会继续往一个不存在的目标上绑）
            tex_manager->UnbindRenderTargetTextures(FromRenderTargetName(it->name));
        }

        ValueArray<::hgl::render::vulkan::Texture2D *> attachments;

        if (auto *offscreen = dynamic_cast<::hgl::render::vulkan::OffscreenRenderTarget *>(rt); offscreen && offscreen->data)
        {
            ::hgl::render::vulkan::RenderTargetData *const data = offscreen->data;
            const uint32_t frames = data->attachment_frame_count;

            for (uint32_t f = 0; f < frames; ++f)
            {
                for (uint32_t i = 0; i < data->color_count; ++i)
                    if (::hgl::render::vulkan::Texture2D *texture = data->GetColorTextureAt(f, i))
                        attachments.Add(texture);

                if (::hgl::render::vulkan::Texture2D *texture = data->GetDepthTextureAt(f))
                    attachments.Add(texture);
            }
        }
        else
        {
            for (uint32_t i = 0; i < rt->GetColorCount(); ++i)
                if (::hgl::render::vulkan::Texture2D *texture = rt->GetColorTexture(i))
                    attachments.Add(texture);

            if (::hgl::render::vulkan::Texture2D *texture = rt->GetDepthTexture())
                attachments.Add(texture);
        }

        registry.DeleteAt(it_index);
        delete rt;

        if (tex_manager)
            for (::hgl::render::vulkan::Texture2D *texture : attachments)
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
        static_cast<::hgl::render::vulkan::IRenderTarget *>(payload));
}

bool RenderTargetManager::Destroy(::hgl::render::vulkan::IRenderTarget *rt, const ::hgl::render::vulkan::GpuSubmissionToken *usage_token)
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
            MLogWarningF(SceneModule,"[RenderTargetManager] 拒绝销毁正在被借用的目标 {}（borrow={}）",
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

        ::hgl::render::vulkan::Device *device = rt->GetDevice();

        // RT-2：设备已证明静默 ⇒ 立即回收。这是唯一的免凭据销毁依据。
        if(!device || device->IsQuiesceProven())
        {
            if(it->handle.IsValid())
            {
                ::hgl::render::vulkan::IRenderTarget *released = nullptr;
                target_slots.ReleaseSlot(it->handle, released);
                it->handle = RenderTargetHandle();
            }

            return ReleaseTargetEntry(rt);
        }

        // RT-2：设备未静默。用目标最近一次成功提交的凭据推迟回收，绝不在这里
        // 同步 WaitIdle —— 那会让一次目标销毁停顿整个设备（所有队列）。
        // 目标若没有自己的队列提交（如 DebugView 目标直接写入主交换链命令缓冲），
        // 调用方可提供覆盖这次使用的提交凭据。
        const ::hgl::render::vulkan::GpuSubmissionToken &own_token = rt->GetLastQueueSubmission();
        const ::hgl::render::vulkan::GpuSubmissionToken &token =
            (usage_token && usage_token->IsValid()) ? *usage_token : own_token;

        if(token.IsValid() &&
           retired_targets_.Enqueue(rt, this, ReleaseTargetNow, token, "render-target"))
        {
            // 身份当场失效（此后任何句柄解析失败），载荷与登记保留到完成证明到位。
            if(it->handle.IsValid())
            {
                ::hgl::render::vulkan::IRenderTarget *released = nullptr;
                const RenderTargetSlotMap::ReleaseResult release_result =
                    target_slots.ReleaseSlot(it->handle, released);

                it->handle = RenderTargetHandle();

                if(release_result == RenderTargetSlotMap::ReleaseResult::DeferredUses)
                {
                    // 借用检查与失效之间被抢到借用：载荷随后由借用的最终归还接回
                    // （DrainDeferredTargets）。此处只记录，不撤销已受理的退休。
                    MLogWarningF(SceneModule,"[RenderTargetManager] 目标 {} 在退休过程中出现新借用，等归还后回收",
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

        MLogVerboseF(SceneModule,"[RenderTargetManager] 目标 {} 暂无可判定完成凭据，退休推迟到帧边界",
                    it->name.c_str());
        return false;
    }

    return(false);
}

int RenderTargetManager::PumpRenderTargetRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle)
{
    int released = retired_targets_.Pump(oracle, this);

    ::hgl::render::vulkan::Device *device = GetDevice();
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

        ::hgl::render::vulkan::IRenderTarget *const rt = it->rt;

        if (!rt)
            continue;

        // ① 静默已证明 ⇒ 免凭据回收（关闭路径唯一的兜底依据）。
        if (quiesced)
        {
            if (it->handle.IsValid())
            {
                ::hgl::render::vulkan::IRenderTarget *handed = nullptr;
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

        const ::hgl::render::vulkan::GpuSubmissionToken &token = rt->GetLastQueueSubmission();

        if (!token.IsValid())
            continue;   // 仍然没有凭据：保持受理状态，下一帧再试

        if (!retired_targets_.Enqueue(rt, this, ReleaseTargetNow, token, "render-target-pump"))
            continue;

        ::hgl::render::vulkan::IRenderTarget *handed = nullptr;
        target_slots.ReleaseSlot(it->handle, handed);
        it->handle = RenderTargetHandle();
    }

    return released;
}

::hgl::render::vulkan::IRenderTarget *RenderTargetManager::Find(const AnsiString &name)const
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
        ::hgl::render::vulkan::Device *device = GetDevice();

        if (device && device->IsQuiesceProven())
        {
            int settled = 0;

            while (retired_targets_.PendingCount() > 0)
            {
                ValueArray<::hgl::render::vulkan::DeferredRetirementQueue::Record> pending;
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
                MLogNoticeF(SceneModule,"[RenderTargetManager] 关闭期按设备静默兑现 {} 个在飞退休目标", settled);
        }

        ValueArray<::hgl::render::vulkan::IRenderTarget *> snapshot;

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

        ValueArray<::hgl::render::vulkan::IRenderTarget *> leftover;
        const RenderTargetSlotMap::CloseResult result =
            target_slots.TryCloseAndTakeAlive(leftover, nullptr, &blockers);

        for (int i = 0; i < leftover.GetCount(); ++i)
            ReleaseTargetEntry(leftover[i]);

        if (result == RenderTargetSlotMap::CloseResult::BlockedByUses)
        {
            MLogWarningF(SceneModule,"[RenderTargetManager] 关闭时仍有 {} 个目标借用未归还；剩余 {} 个目标按 fail-closed 保留（不 UAF，仅在关停期泄漏）",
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
        MLogErrorF(SceneModule,"[RenderTargetManager] 关闭时仍有 {} 个目标退休记录未兑现（设备静默未证明且凭据未到位），按 fail-closed 保留",
                  static_cast<uint32>(retired_targets_.PendingCount()));
    }

    if (retire_requested_count_ > 0)
    {
        MLogErrorF(SceneModule,"[RenderTargetManager] 关闭时仍有 {} 条已受理的退休请求未推进",
                  static_cast<uint32>(retire_requested_count_));
        retire_requested_count_ = 0;
    }

    // 全部 RT 已销毁 ⇒ 带记账整体归零（与逐条 ReleaseBand 等价；若漏掉这行，
    // Release 后管理器若被复用（理论上不会）会带着假占用的位图）
}

void RenderTargetManager::DrainDeferredTargets()
{
    ValueArray<::hgl::render::vulkan::IRenderTarget *> pending;
    target_slots.TakePendingReleased(pending);

    for (int i = 0; i < pending.GetCount(); ++i)
    {
        ::hgl::render::vulkan::IRenderTarget *rt = pending[i];

        // 统一回收顺序只在一处：槽带 → 解绑 → 附件 → 摘登记 → 销毁目标。
        const bool found = ReleaseTargetEntry(rt);

        // R7 兜底（rh7-target-retire）：槽表已经把载荷交出，registry 里却找不到对应条目
        // ⇒ 若在这里静默 continue，这份载荷就再也不会被销毁（无人可解析、无人登记），
        // 属于不可观测的泄漏。登记已不存在说明带/绑定早已处理过，故此时直接销毁并告警。
        if (!found)
        {
            MLogErrorF(SceneModule,"[RenderTargetManager] 推迟回收的目标 {:p} 不在 registry 中：已直接销毁以避免不可见泄漏（若反复出现说明登记与槽表失配）", (void *)rt);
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
            MLogWarningF(SceneModule,"[RenderTargetManager] follow-window 目标 {} 正在被借用，跳过本次重建",
                        entry.name.c_str());
            continue;
        }

        RenderTargetDesc desc = entry.desc;

        desc.width  = extent.width;
        desc.height = extent.height;

        if(!RebuildOffscreenRT(static_cast<::hgl::render::vulkan::OffscreenRenderTarget *>(entry.rt), desc))
        {
            MLogErrorF(SceneModule,"[RenderTargetManager] follow-window RT resize to {}x{} failed",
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

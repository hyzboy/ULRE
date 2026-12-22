#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/VKRenderPass.h>
#include<hgl/render/vulkan/PipelineStateVk.h>
#include<hgl/render/vulkan/VKFramebuffer.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/render/vulkan/Queue.h>
#if ULRE_ENABLE_PROFILING
#include<hgl/render/vulkan/VKQueryProfiler.h>
#endif
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/render/vulkan/DebugCaptureQueue.h>
#include<hgl/render/vulkan/VkContractAliases.h>

#include<hgl/mtl/MtlIncludes.h>
#endif


namespace hgl::render::vulkan
{
RenderCmdBuffer::RenderCmdBuffer(const DeviceRuntimeState *attr,VkCommandBuffer cb):CommandBuffer(attr,cb)
{
    cv_count=0;
    clear_values=nullptr;

    mem_zero(render_area);
    mem_zero(viewport);

    pipeline_layout=VK_NULL_HANDLE;
    cull_mode=-1;
}

RenderCmdBuffer::~RenderCmdBuffer()
{
    if(clear_values)
        hgl_free(clear_values);
}

bool RenderCmdBuffer::CanRecordCompute(const char *operation)
{
    if(!is_rendering_active_)
        return true;

    LogErrorF("[CMD] {} rejected while dynamic rendering is active cmd={:p}",
             operation,(void*)cmd_buf);
    assert(!is_rendering_active_ && "Compute commands are invalid inside dynamic rendering");
    return false;
}

bool RenderCmdBuffer::BeginRendering(IRenderTarget *rt, const RenderPassOptions *options)
{
    if(!rt)return(false);

    const uint32_t color_count=options && !options->bind_color ? 0 : rt->GetColorCount();
    const uint32_t has_depth=options && !options->bind_depth ? 0 : (rt->hasDepth()?1:0);

    const VkExtent2D &ext=rt->GetExtent();
    if(color_count+has_depth==0 || color_count+has_depth>8 || !ext.width || !ext.height)
        return false;
    if(options && options->depth_read_only
        && (!has_depth || !options->load_depth || options->clear_scissor_depth))
    {
        LogErrorF("[CMD] read-only depth rendering requires a loaded depth attachment without scissored clear");
        return false;
    }
    for(uint32_t i=0;i<color_count;++i)
        if(!rt->GetColorTexture(i) || !rt->GetColorAttachment(i).IsValid())
            return false;
    if(has_depth && (!rt->GetDepthTexture() || !rt->GetDepthAttachment().IsValid()))
        return false;

    const bool resources_prepared = options && options->resources_prepared;
    if(resources_prepared)
    {
        for(uint32_t i=0;i<color_count;++i)
        {
            if(rt->GetColorTexture(i)->GetImageLayout()!=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
            {
                LogErrorF("[CMD] managed rendering pass received an unprepared color attachment");
                return false;
            }
        }

        if(has_depth)
        {
            const VkImageLayout expected_depth_layout = options && options->depth_read_only
                                                      ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                                      : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            if(rt->GetDepthTexture()->GetImageLayout()!=expected_depth_layout)
            {
                LogErrorF("[CMD] managed rendering pass received an unprepared depth attachment");
                return false;
            }
        }
    }

    const char *pass_name = options && options->pass_name
                          ? options->pass_name
                          : (rt->IsSwapchain() ? "pass:swapchain" : "pass:offscreen");

    // pass 作用域：在 vkCmdBeginRendering 前打开，由 EndRendering() /
    // EndRenderingPresent() 关闭。抓帧工具里本 pass 的全部屏障、清屏、绘制
    // 都挂在这一层下面；下面两个短作用域是它的子区域。
    BeginPassRegion(pass_name,ext.width,ext.height);

    // Dynamic Rendering：无 render pass 的自动布局转换——必须先手动把附件
    // 从 UNDEFINED 转换到 attachment 布局（VUID-vkCmdBeginRendering-pRenderingInfo-09592/09588）
    BeginRegion("layout transition",Color4f(0.90f,0.70f,0.25f,1.0f));

    VkImageMemoryBarrier2 barriers[8]{};

    for(uint32_t i=0;i<color_count;i++)
    {
        if(resources_prepared)
            continue;

        Texture2D *tex=rt->GetColorTexture(i);
        if(!tex)continue;

        barriers[i].sType               =VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        // The layout transition must be ordered after the acquire semaphore wait.
        const bool load_color = options && options->load_color;
        const bool reopen_from_present = load_color
                                      && options->color_old_layout==VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barriers[i].srcStageMask        =reopen_from_present
                                         ?VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
                                         : (load_color
                                             ?VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
                                             : (rt->IsSwapchain()
                                                 ?SemaphoreSubmit::SwapchainAcquireStage
                                                 :VK_PIPELINE_STAGE_2_NONE));
        barriers[i].srcAccessMask       =reopen_from_present
                                         ?(VK_ACCESS_2_MEMORY_READ_BIT|VK_ACCESS_2_MEMORY_WRITE_BIT)
                                         : (load_color
                                             ?VK_ACCESS_2_SHADER_READ_BIT
                                             :VK_ACCESS_2_NONE);
        barriers[i].dstStageMask        =VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        barriers[i].dstAccessMask       =VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        barriers[i].oldLayout           =(load_color
                                         && options->color_old_layout!=VK_IMAGE_LAYOUT_UNDEFINED)
                                         ?options->color_old_layout
                                         :VK_IMAGE_LAYOUT_UNDEFINED;
        barriers[i].newLayout           =VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        barriers[i].srcQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
        barriers[i].dstQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
        barriers[i].image               =tex->GetImage();
        barriers[i].subresourceRange    ={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};

        tex->SetImageLayout(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);   // 布局跟踪同步
    }

    if(has_depth && !resources_prepared)
    {
        Texture2D *depth_tex=rt->GetDepthTexture();
        if(depth_tex)
        {
            VkImageMemoryBarrier2 &db=barriers[color_count];

            const bool load_depth = options && options->load_depth;
            VkImageLayout old_layout = VK_IMAGE_LAYOUT_UNDEFINED;
            VkPipelineStageFlags2 src_stage = VK_PIPELINE_STAGE_2_NONE;
            VkAccessFlags2 src_access = VK_ACCESS_2_NONE;

            if (load_depth)
            {
                old_layout = (options && options->depth_old_layout != VK_IMAGE_LAYOUT_UNDEFINED)
                             ? options->depth_old_layout
                             : (options && options->depth_read_only
                                ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                if(old_layout != VK_IMAGE_LAYOUT_UNDEFINED)
                {
                    src_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                    src_access = VK_ACCESS_2_MEMORY_READ_BIT|VK_ACCESS_2_MEMORY_WRITE_BIT;
                }
            }

            db.sType               =VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
            db.srcStageMask        =src_stage;
            db.srcAccessMask       =src_access;
            db.dstStageMask        =VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
            db.dstAccessMask       =options && options->depth_read_only
                                   ?VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                                   :VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT|VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            db.oldLayout           =old_layout;
            db.newLayout           =options && options->depth_read_only
                                   ?VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                   :VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            db.srcQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
            db.dstQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
            db.image               =depth_tex->GetImage();
            // aspectMask 必须与格式匹配：D32_SFLOAT_S8_UINT 这类混合格式要 DEPTH+STENCIL
            //（VUID-VkImageMemoryBarrier-image-03320，未启用 separateDepthStencilLayouts），
            // 而 D16_UNORM / D32_SFLOAT 这类纯深度格式不能带 STENCIL 位。
            db.subresourceRange    ={IsStencilFormat(depth_tex->GetFormat())
                                         ?static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT)
                                         :static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_DEPTH_BIT),
                                    0,1,0,1};

            depth_tex->SetImageLayout(db.newLayout);   // 布局跟踪同步
        }
    }

    VkDependencyInfo dep_info{};
    dep_info.sType                    =VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep_info.imageMemoryBarrierCount =resources_prepared?0:color_count+has_depth;
    dep_info.pImageMemoryBarriers    =barriers;

    if(dep_info.imageMemoryBarrierCount>0)
        PipelineBarrier2(&dep_info);

    EndRegion();    // layout transition

    // render_area / viewport 从 render target extent 设置
    //（原 BindFramebuffer 负责此初始化；dynamic rendering 下无 framebuffer，改在此处）
    render_area.offset.x=0;
    render_area.offset.y=0;
    render_area.extent=ext;

    viewport.x          =0;
    viewport.y          =0;
    viewport.minDepth   =0.0f;
    viewport.maxDepth   =1.0f;
    viewport.width      =static_cast<float>(ext.width);
    viewport.height     =static_cast<float>(ext.height);

    // clear value 数组：color_count 个颜色 + 1 个深度（如需要）
    const uint32_t clear_count=color_count+has_depth;

    if(cv_count<clear_count)
    {
        clear_values=hgl_align_realloc<VkClearValue>(clear_values,clear_count);
        cv_count=clear_count;
        // 不调 SetClear()——其"最后一个是 depth"的语义是老 render pass 布局，
        // dynamic rendering 下 color/depth 的 clear 值分别从 clear_values[0..color_count) 与 [color_count] 取
    }

    // 深度清屏值：本引擎为 **Reversed-Z**——`::hgl::mtl::PipelineConfig::depth_compare_op`
    // 默认 VK_COMPARE_OP_GREATER_OR_EQUAL，`Camera::use_reversed_z` 默认 true，
    // 投影走 MakeInfiniteReversedZProj（近平面 1.0 / 远平面 0.0）。
    // 因此深度附件必须清 **0.0f**（远平面）。清 1.0f 会让 GREATER_OR_EQUAL 拒绝
    // 所有片元——整个场景只剩清屏色，表现为「示例什么都看不到」。
    // 也与 SetClearDepthStencil() 的既有默认值一致。
    if(has_depth && !(options && options->depth_read_only))
        SetClearDepthStencil(color_count,options?options->clear_depth_value:0.0f,0.0f);

    VkRenderingAttachmentInfo color_atts[8]{};

    for(uint32_t i=0;i<color_count;i++)
    {
        const RenderingAttachment att=rt->GetColorAttachment(i);
        if(!att.IsValid())continue;

        const bool load_color = options && options->load_color;

        color_atts[i].sType         =VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        color_atts[i].imageView     =att.image_view;
        color_atts[i].imageLayout   =VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_atts[i].loadOp        =load_color ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        color_atts[i].storeOp       =VK_ATTACHMENT_STORE_OP_STORE;
        color_atts[i].clearValue    =(i<cv_count)?clear_values[i]:VkClearValue{};
    }

    VkRenderingAttachmentInfo depth_att{};

    if(has_depth)
    {
        const RenderingAttachment att=rt->GetDepthAttachment();

        if(att.IsValid())
        {
            const bool load_depth = options && options->load_depth;
            const bool depth_read_only = options && options->depth_read_only;

            depth_att.sType         =VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            depth_att.imageView     =att.image_view;
            depth_att.imageLayout   =depth_read_only
                                     ?VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL
                                     :VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            depth_att.loadOp        =load_depth || depth_read_only
                                     ?VK_ATTACHMENT_LOAD_OP_LOAD
                                     :VK_ATTACHMENT_LOAD_OP_CLEAR;
            depth_att.storeOp       =VK_ATTACHMENT_STORE_OP_STORE;
            depth_att.clearValue    =(color_count<cv_count)?clear_values[color_count]:VkClearValue{};
        }
    }

    VkRenderingInfo ri{};
    ri.sType                =VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea           =render_area;
    ri.layerCount           =1;
    ri.colorAttachmentCount =color_count;
    ri.pColorAttachments    =color_count ? color_atts : nullptr;
    ri.pDepthAttachment     =depth_att.imageView?&depth_att:nullptr;

    // GPU 查询：pass 边界采样（统计查询的 begin/end 必须在 renderpass 实例之外）
#if ULRE_ENABLE_PROFILING
    if(GpuQueryProfiler *gp=GpuQueryProfiler::GetActive())
        gp->PassBegin(cmd_buf,pass_name,ext.width,ext.height);
#endif

    vkCmdBeginRendering(cmd_buf,&ri);
    is_rendering_active_ = true;
    active_color_attachment_count_ = color_count;
    active_depth_read_only_ = options && options->depth_read_only;
    ResetPipelineStateCache();
#if ULRE_ENABLE_DEBUG_BRIDGE
    if(has_depth && rt->IsSwapchain())
    {
        auto *swapchain=dynamic_cast<SwapchainRenderTarget *>(rt);
        if(swapchain)
            DebugCaptureQueue::RecordDepthClear(swapchain->GetDebugCaptureTargetID(),
                depth_att.loadOp==VK_ATTACHMENT_LOAD_OP_CLEAR,depth_att.clearValue.depthStencil.depth);
    }
#endif

    vkCmdSetViewport(cmd_buf,0,1,&viewport);

    if (options && options->use_scissor)
    {
        vkCmdSetScissor(cmd_buf,0,1,&options->scissor);
    }
    else
    {
        vkCmdSetScissor(cmd_buf,0,1,&render_area);
    }

    if (options && (options->clear_scissor_depth || options->clear_scissor_color))
    {
        VkClearRect clear_rect{};
        clear_rect.rect = options->use_scissor ? options->scissor : render_area;
        clear_rect.baseArrayLayer = 0;
        clear_rect.layerCount = 1;

        if (options->clear_scissor_color && color_count > 0)
        {
            BeginRegion("color clear",Color4f(0.35f,0.65f,0.95f,1.0f));
            for (uint32_t i = 0; i < color_count; ++i)
            {
                VkClearAttachment clear_att{};
                clear_att.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                clear_att.colorAttachment = i;
                clear_att.clearValue = (i < cv_count) ? clear_values[i] : VkClearValue{};
                vkCmdClearAttachments(cmd_buf, 1, &clear_att, 1, &clear_rect);
            }
            EndRegion();    // color clear
        }

        if (options->clear_scissor_depth && has_depth)
        {
            BeginRegion("depth clear",Color4f(0.90f,0.35f,0.35f,1.0f));

            VkClearAttachment clear_att{};
            clear_att.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            clear_att.clearValue.depthStencil.depth = options->clear_depth_value;
            clear_att.clearValue.depthStencil.stencil = 0;

            vkCmdClearAttachments(cmd_buf, 1, &clear_att, 1, &clear_rect);

            EndRegion();    // depth clear
        }
    }

    pipeline_layout=VK_NULL_HANDLE;

    // pass 级剔除模式：只接受显式声明（ecs::CullMode → RenderPassOptions::cull_mode）。
    // 本层不做任何隐式推断——尤其**不再**因为目标是 depth-only 就自动翻面：那会让
    // 任何新增的 depth-only pass 在无人察觉的情况下被改成背面渲染（OffscreenWorld
    // 的 depth_only 目标就属于这一类）。
    //
    // 需要背面投射阴影（shadow map）的 pass 在 TargetPassRequest 里显式写
    // CullMode::Front。绕序前提：主相机的透视投影与光源的正交投影同为 RH + 负 Y
    // 分量（m11 < 0），二者绕序不反转，故 VK_CULL_MODE_FRONT_BIT 剔除的就是几何正面。
    cull_mode = options ? options->cull_mode : -1;

    return(true);
}

void RenderCmdBuffer::ProfilerPassEnd()
{
#if ULRE_ENABLE_PROFILING
    if(GpuQueryProfiler *gp=GpuQueryProfiler::GetActive())
        gp->PassEnd(cmd_buf);
#endif
}

void RenderCmdBuffer::TransitionSwapchainToPresent(IRenderTarget *rt)
{
    if(!rt || !rt->IsSwapchain())return;

    const uint32_t color_count = rt->GetColorCount();
    BeginRegion("present transition",Color4f(0.60f,0.40f,0.85f,1.0f));

    VkImageMemoryBarrier2 barriers[8]{};

    for(uint32_t i=0;i<color_count;i++)
    {
        Texture2D *tex=rt->GetColorTexture(i);
        if(!tex)continue;

        barriers[i].sType               =VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        barriers[i].srcStageMask        =VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        barriers[i].srcAccessMask       =VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        barriers[i].dstStageMask        =VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT;
        barriers[i].dstAccessMask       =VK_ACCESS_2_NONE;
        barriers[i].oldLayout           =VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        barriers[i].newLayout           =VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        barriers[i].srcQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
        barriers[i].dstQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
        barriers[i].image               =tex->GetImage();
        barriers[i].subresourceRange    ={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};

        // 布局跟踪：barrier 落地后纹理真实布局就是 newLayout。不同步跟踪值会让
        // GetImageLayout() 停在更早的布局（如 SHADER_READ_ONLY_OPTIMAL），任何据此
        // 做转换/读回的代码都会用错 oldLayout（校验层报非法转换、拷贝不可信）。
        tex->SetImageLayout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }

    if(color_count>0)
    {
        VkDependencyInfo dep_info{};
        dep_info.sType                    =VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep_info.imageMemoryBarrierCount =color_count;
        dep_info.pImageMemoryBarriers    =barriers;

        PipelineBarrier2(&dep_info);
    }

    EndRegion();    // present transition
}

void RenderCmdBuffer::EndRenderingPresent(IRenderTarget *rt)
{
    EndRegion();                    // 关闭 BeginRendering 打开的 pass 作用域
    vkCmdEndRendering(cmd_buf);
    is_rendering_active_ = false;
    active_color_attachment_count_ = 0;
    active_depth_read_only_ = false;
    ResetPipelineStateCache();

    ProfilerPassEnd();

    if(!rt)return;

    const uint32_t color_count = rt->GetColorCount();
    Texture2D *depth_tex = rt->hasDepth() ? rt->GetDepthTexture() : nullptr;

    // ---- 窗口交换链：颜色附件转 PRESENT_SRC 交呈现引擎（维持原有语义）----
    if(rt->IsSwapchain())
    {
        TransitionSwapchainToPresent(rt);
        return;
    }

    // ---- 离屏：转可采样布局，供后续 pass 绑定采样 ----
    // 颜色与深度都转 SHADER_READ_ONLY_OPTIMAL——采样侧（BindlessTextureManager）
    // 的 descriptor imageLayout 固定为 SHADER_READ_ONLY_OPTIMAL，两者必须一致。
    // depth-only RT（shadow map）没有任何颜色附件，深度是唯一需要转换的附件——
    // 原实现只在 color_count>0 时才发 barrier，导致纯深度目标的深度停留在
    // attachment 布局，采样即为非法。
    BeginRegion("sampled transition",Color4f(0.45f,0.80f,0.55f,1.0f));

    VkImageMemoryBarrier2 barriers[8]{};
    uint32_t barrier_count=0;

    for(uint32_t i=0;i<color_count&&barrier_count<8;i++)
    {
        Texture2D *tex=rt->GetColorTexture(i);
        if(!tex)continue;

        VkImageMemoryBarrier2 &b=barriers[barrier_count];

        b.sType               =VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask        =VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        b.srcAccessMask       =VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstStageMask        =VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        b.dstAccessMask       =VK_ACCESS_2_SHADER_READ_BIT;
        b.oldLayout           =VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.newLayout           =VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
        b.image               =tex->GetImage();
        b.subresourceRange    ={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};

        tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);   // 同上：布局跟踪同步

        ++barrier_count;
    }

    if(depth_tex&&barrier_count<8)
    {
        VkImageMemoryBarrier2 &b=barriers[barrier_count];

        b.sType               =VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask        =VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT|VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        b.srcAccessMask       =VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        b.dstStageMask        =VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        b.dstAccessMask       =VK_ACCESS_2_SHADER_READ_BIT;
        b.oldLayout           =VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        b.newLayout           =VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex =VK_QUEUE_FAMILY_IGNORED;
        b.image               =depth_tex->GetImage();
        // aspectMask 必须与格式匹配：纯深度格式（D16/D32）不能声明 STENCIL 位
        b.subresourceRange    ={IsStencilFormat(depth_tex->GetFormat())
                                     ?static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT)
                                     :static_cast<VkImageAspectFlags>(VK_IMAGE_ASPECT_DEPTH_BIT),
                                0,1,0,1};

        depth_tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);   // 同上：布局跟踪同步

        ++barrier_count;
    }

    if(barrier_count>0)
    {
        VkDependencyInfo dep_info{};
        dep_info.sType                    =VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep_info.imageMemoryBarrierCount =barrier_count;
        dep_info.pImageMemoryBarriers    =barriers;

        PipelineBarrier2(&dep_info);
    }

    EndRegion();    // sampled transition
}

void RenderCmdBuffer::ApplyPipelineState(const ::hgl::mtl::MaterialPipelineConfig &config)
{
    // EDS 1/2/3 动态状态应用（与 Resolver 的 pDynamicState 列表一一对应）：
    // pipeline 只保留 shader 部分，材质渲染状态全部在渲染侧设置。
    // 函数指针设备创建时 vkGetDeviceProcAddr 加载一次（DeviceRuntimeState）。
    //
    // 动态状态在 vkCmdBindPipeline 之间按 Vulkan 规范保留，因此可按命令缓冲当前值
    // 做差异下发；缓存由 Begin()/BeginRendering()/EndRendering() 等 pass 边界重置。

    if(!dev_attr)
        return;

    // pass 级显式声明（如 shadow map 渲染背面）优先于材质配置；材质显式声明
    // 双面（cull NONE——MaterialPipelineConfig 默认 Back；Lines 图元在管线创建时
    // 被合并为 NONE）时保持双面，语义不被 pass 覆盖改写
    CullModeFlags cull_mode_value = ToVkCullMode(config.cull_mode.value);

    if(cull_mode >= 0 && cull_mode_value != CullModeFlagBits::eNone)
        cull_mode_value = CullModeFlags(static_cast<uint32_t>(cull_mode));

    const uint32_t effective_cull_mode = cull_mode_value.ToMask();
    const bool effective_depth_write = config.depth_write && !active_depth_read_only_;

    if(!has_cached_pipeline_state_)
    {
        if(dev_attr->cmd_set_cull_mode)
            dev_attr->cmd_set_cull_mode(cmd_buf, effective_cull_mode);
        if(dev_attr->cmd_set_depth_test_enable)
            dev_attr->cmd_set_depth_test_enable(cmd_buf, config.depth_test ? VK_TRUE : VK_FALSE);
        if(dev_attr->cmd_set_depth_write_enable)
            dev_attr->cmd_set_depth_write_enable(cmd_buf, effective_depth_write ? VK_TRUE : VK_FALSE);
        if(dev_attr->cmd_set_depth_compare_op)
            dev_attr->cmd_set_depth_compare_op(cmd_buf, ToVkCompareOp(config.depth_compare_op.value));

        // 颜色混合：attachment 0（alpha 通道 src=ONE/dst=ZERO——RGB 通道混合、alpha 通道直通，
        // 与旧 pipeline 烘焙路径的 SetAlphaBlend 一致）
        const VkBool32 blend_enable = config.alpha_blend ? VK_TRUE : VK_FALSE;

        if(active_color_attachment_count_ > 0)
        {
            if(dev_attr->cmd_set_color_blend_enable)
                dev_attr->cmd_set_color_blend_enable(cmd_buf, 0u, 1u, &blend_enable);

            if(dev_attr->cmd_set_color_blend_equation)
            {
                VkColorBlendEquationEXT blend_equation{};
                blend_equation.srcColorBlendFactor = ToVkBlendFactor(config.blend_src.value);
                blend_equation.dstColorBlendFactor = ToVkBlendFactor(config.blend_dst.value);
                blend_equation.colorBlendOp = VK_BLEND_OP_ADD;
                blend_equation.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                blend_equation.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                blend_equation.alphaBlendOp = VK_BLEND_OP_ADD;
                dev_attr->cmd_set_color_blend_equation(cmd_buf, 0u, 1u, &blend_equation);
            }

            if(dev_attr->cmd_set_color_write_mask)
            {
                const ColorComponentFlags write_mask =
                    ColorComponentFlagBits::eR | ColorComponentFlagBits::eG
                    | ColorComponentFlagBits::eB | ColorComponentFlagBits::eA;
                const VkColorComponentFlags write_mask_raw = write_mask.ToMask();
                dev_attr->cmd_set_color_write_mask(cmd_buf, 0u, 1u, &write_mask_raw);
            }

            cached_color_blend_applied_ = true;
        }

        const float blend_constants[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        vkCmdSetBlendConstants(cmd_buf, blend_constants);   // 1.0 核心函数（无 EXT 名）

        if(dev_attr->cmd_set_polygon_mode)
            dev_attr->cmd_set_polygon_mode(cmd_buf, config.wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL);

        vkCmdSetLineWidth(cmd_buf, config.line_width);

        cached_pipeline_config_ = config;
        cached_effective_cull_mode_ = effective_cull_mode;
        cached_effective_depth_write_ = effective_depth_write;
        has_cached_pipeline_state_ = true;
        return;
    }

    if(effective_cull_mode != cached_effective_cull_mode_ && dev_attr->cmd_set_cull_mode)
        dev_attr->cmd_set_cull_mode(cmd_buf, effective_cull_mode);

    if(config.depth_test != cached_pipeline_config_.depth_test && dev_attr->cmd_set_depth_test_enable)
        dev_attr->cmd_set_depth_test_enable(cmd_buf, config.depth_test ? VK_TRUE : VK_FALSE);

    if(effective_depth_write != cached_effective_depth_write_ && dev_attr->cmd_set_depth_write_enable)
        dev_attr->cmd_set_depth_write_enable(cmd_buf, effective_depth_write ? VK_TRUE : VK_FALSE);

    if(config.depth_compare_op != cached_pipeline_config_.depth_compare_op && dev_attr->cmd_set_depth_compare_op)
        dev_attr->cmd_set_depth_compare_op(cmd_buf, ToVkCompareOp(config.depth_compare_op.value));

    if(active_color_attachment_count_ > 0)
    {
        if(!cached_color_blend_applied_ || config.alpha_blend != cached_pipeline_config_.alpha_blend)
        {
            const VkBool32 blend_enable = config.alpha_blend ? VK_TRUE : VK_FALSE;
            if(dev_attr->cmd_set_color_blend_enable)
                dev_attr->cmd_set_color_blend_enable(cmd_buf, 0u, 1u, &blend_enable);
        }

        if(!cached_color_blend_applied_
           || config.blend_src != cached_pipeline_config_.blend_src
           || config.blend_dst != cached_pipeline_config_.blend_dst)
        {
            VkColorBlendEquationEXT blend_equation{};
            blend_equation.srcColorBlendFactor = ToVkBlendFactor(config.blend_src.value);
            blend_equation.dstColorBlendFactor = ToVkBlendFactor(config.blend_dst.value);
            blend_equation.colorBlendOp = VK_BLEND_OP_ADD;
            blend_equation.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            blend_equation.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            blend_equation.alphaBlendOp = VK_BLEND_OP_ADD;
            if(dev_attr->cmd_set_color_blend_equation)
                dev_attr->cmd_set_color_blend_equation(cmd_buf, 0u, 1u, &blend_equation);
        }

        if(!cached_color_blend_applied_ && dev_attr->cmd_set_color_write_mask)
        {
            const ColorComponentFlags write_mask =
                ColorComponentFlagBits::eR | ColorComponentFlagBits::eG
                | ColorComponentFlagBits::eB | ColorComponentFlagBits::eA;
            const VkColorComponentFlags write_mask_raw = write_mask.ToMask();
            dev_attr->cmd_set_color_write_mask(cmd_buf, 0u, 1u, &write_mask_raw);
        }

        cached_color_blend_applied_ = true;
    }

    if(config.wireframe != cached_pipeline_config_.wireframe && dev_attr->cmd_set_polygon_mode)
        dev_attr->cmd_set_polygon_mode(cmd_buf, config.wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL);

    if(config.line_width != cached_pipeline_config_.line_width)
        vkCmdSetLineWidth(cmd_buf, config.line_width);

    cached_pipeline_config_ = config;
    cached_effective_cull_mode_ = effective_cull_mode;
    cached_effective_depth_write_ = effective_depth_write;
}

void RenderCmdBuffer::DrawMeshTasks(const uint32_t group_count_x,const uint32_t group_count_y,const uint32_t group_count_z)
{
    if(!dev_attr||!dev_attr->cmd_draw_mesh_tasks)
        return;

    if(use_set.HasRegistrationRefusal())
    {
        if(use_set.ShouldLogRegistrationRefusal())
            MLogErrorF(Vulkan,"[CMD] draw skipped: use registration refused cmd={:p}",(void*)cmd_buf);
        return;
    }

    dev_attr->cmd_draw_mesh_tasks(cmd_buf,group_count_x,group_count_y,group_count_z);
}

void RenderCmdBuffer::DrawMeshTasksIndirect(VkBuffer buffer,VkDeviceSize offset,uint32_t drawCount,uint32_t stride)
{
    if(!dev_attr||!dev_attr->cmd_draw_mesh_tasks_indirect)
        return;

    if(use_set.HasRegistrationRefusal())
    {
        if(use_set.ShouldLogRegistrationRefusal())
            MLogErrorF(Vulkan,"[CMD] draw-indirect skipped: use registration refused cmd={:p}",(void*)cmd_buf);
        return;
    }

    // 多命令直发——引擎设备创建强制 multiDrawIndirect（VKDeviceCreator VHRC_F10），
    // 无逐条退化路径（零兼容：必用不留分支）
    // 点标记：GPU-driven 路径下"一次批绘制"是要在抓帧里定位的关键事件，
    // 频率是每批一次（非每对象），标注开销可忽略。
    InsertMarker("mesh tasks indirect");

    dev_attr->cmd_draw_mesh_tasks_indirect(cmd_buf,buffer,offset,drawCount,stride);
}

void RenderCmdBuffer::DrawMeshTasksIndirectCount(VkBuffer buffer,VkDeviceSize offset,
                                                 VkBuffer countBuffer,VkDeviceSize countBufferOffset,
                                                 uint32_t maxDrawCount,uint32_t stride)
{
    if(!dev_attr||!dev_attr->cmd_draw_mesh_tasks_indirect_count)
        return;

    if(use_set.HasRegistrationRefusal())
    {
        if(use_set.ShouldLogRegistrationRefusal())
            MLogErrorF(Vulkan,"[CMD] draw-indirect-count skipped: use registration refused cmd={:p}",(void*)cmd_buf);
        return;
    }

    InsertMarker("mesh tasks indirect-count");

    dev_attr->cmd_draw_mesh_tasks_indirect_count(cmd_buf,buffer,offset,countBuffer,countBufferOffset,maxDrawCount,stride);
}

}//namespace hgl::render::vulkan

#pragma once

#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKRenderTargetData.h>
#include<hgl/common/BuildFeatures.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/render/vulkan/DebugCaptureQueue.h>
#endif
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

/**
 * 离屏（单帧）渲染目标
 *
 * 与 SwapchainRenderTarget 对称：
 * - OffscreenRenderTarget —— 离屏纹理，由 RenderTargetManager 创建并持有
 * - SwapchainRenderTarget —— 窗口交换链，由 SwapchainModule 创建
 *
 * 文件名原为 VKRenderTargetSingle.h，类名原为 RenderTarget；
 * 标准化阶段 B 起统一使用 OffscreenRenderTarget。
 */
class OffscreenRenderTarget:public IRenderTarget
{
    RenderTargetData *data;
#if ULRE_ENABLE_DEBUG_BRIDGE
    uint64_t debug_capture_target=0;
    uint64_t debug_capture_frame=0;
    bool debug_recording=false;
    bool debug_managed_pass=false;
    bool debug_managed_opt_in=false;
    float debug_clear_depth=0.0f;
#endif
    bool render_recording_valid=false;

protected:

    friend class ::hgl::scene::SwapchainModule;
    friend class ::hgl::scene::RenderTargetManager;

    OffscreenRenderTarget(RenderTargetData *rtd):IRenderTarget(rtd->device,rtd->GetFramebufferAt(0)->GetExtent())
    {
        data=rtd;
    }

    /// RT-3：与 `IRenderTarget` 同口径 —— 离屏目标只由 `RenderTargetManager` 销毁。
    virtual ~OffscreenRenderTarget() override
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        if(debug_capture_target)
            DebugCaptureQueue::UnregisterTarget(debug_capture_target);
#endif
        if(data)
        {
            data->Clear();
            delete data;
        }
    }

public:

#if ULRE_ENABLE_DEBUG_BRIDGE
    void RegisterDebugCapture(const char *name=nullptr)
    {
        if(!debug_capture_target)
            debug_capture_target=DebugCaptureQueue::RegisterTarget(
                false,false,DebugCaptureQueue::Source::Offscreen,this,name);

        DeclareDebugCaptureAttachments(debug_capture_target,debug_managed_opt_in);
    }

    /**
     * 把本目标的真实附件事实登记到指定的捕获目标 id 上（批次 F）。
     *
     * 自持 id 的宿主（如 DebugViewPass 用 Source::DebugView 注册）不走
     * RegisterDebugCapture，因此必须由这里补齐逐附件声明，否则多附件同帧
     * 捕获组会被判为 attachment_capability_undeclared。
     *
     * @param target_id 已注册的捕获目标 id
     * @param opt_in    该 id 的所有者是否已托管写与图形队列独占（决定 registered）
     */
    void DeclareDebugCaptureAttachments(uint64_t target_id,bool opt_in)
    {
        if(!target_id) return;
        // 批次 D2：逐附件声明能力，附件数量不再作为"能否捕获"的判据。
        // MRT 的多达 8 个颜色槽因此可以各自独立被抓取，而不再整体降级为不支持。
        DebugCaptureQueue::AttachmentInfo colors[DebugCaptureQueue::kMaxColorAttachments]{};
        const uint32_t count=GetColorCount()<DebugCaptureQueue::kMaxColorAttachments
                            ?GetColorCount():DebugCaptureQueue::kMaxColorAttachments;
        for(uint32_t i=0;i<count;++i)
            FillDebugAttachment(colors[i],GetColorTexture(static_cast<int>(i)),true,opt_in);
        DebugCaptureQueue::AttachmentInfo depth{};
        FillDebugAttachment(depth,GetDepthTexture(),false,opt_in);
        DebugCaptureQueue::SetAttachments(target_id,colors,count,&depth);
    }

    /// 多帧 PerFrame 槽轮转：刷新当前槽的附件身份但不把槽切换当成目标重建。
    void UpdateDebugCaptureFrameAttachments()
    {
        if(!debug_capture_target || !data || !data->per_frame_attachments || data->attachment_frame_count<=1u)
            return;

        DebugCaptureQueue::AttachmentInfo colors[DebugCaptureQueue::kMaxColorAttachments]{};
        const uint32_t count=GetColorCount()<DebugCaptureQueue::kMaxColorAttachments
                            ?GetColorCount():DebugCaptureQueue::kMaxColorAttachments;
        for(uint32_t i=0;i<count;++i)
            FillDebugAttachment(colors[i],GetColorTexture(static_cast<int>(i)),true,debug_managed_opt_in);
        DebugCaptureQueue::AttachmentInfo depth{};
        FillDebugAttachment(depth,GetDepthTexture(),false,debug_managed_opt_in);
        DebugCaptureQueue::UpdateFrameAttachments(debug_capture_target,colors,count,&depth);
    }

    /// 把一个真实附件登记成捕获能力描述：事实（格式/尺寸/VkImage 身份）总是如实填写，
    /// 未托管 opt-in 时 registered=false，请求侧据此拒绝，理由留在 unavailable_reason。
    void FillDebugAttachment(DebugCaptureQueue::AttachmentInfo &info,Texture2D *texture,bool color,
                             bool opt_in)
    {
        info=DebugCaptureQueue::AttachmentInfo{};
        info.declared=true;

        if(!texture)
        {
            info.unavailable_reason=color?"attachment_missing":"attachment_missing";
            return;
        }

        const VkExtent3D *extent=texture->GetExtent();
        info.image=texture->GetImage();
        info.image_serial=0;      // 引擎未维护 image 版本计数，身份一律以 VkImage 句柄为准
        info.format=texture->GetFormat();
        info.aspect=texture->GetAspect();
        info.width=extent?extent->width:0;
        info.height=extent?extent->height:0;
        info.row_pitch=info.width*DebugCaptureQueue::FormatPixelSize(info.format,color);

        if(!opt_in)
        {
            info.unavailable_reason="capture_not_opt_in";
            return;
        }

        info.transfer_src=texture->GetUsage().Has(ImageUsageFlagBits::eTransferSrc);
        info.format_supported=DebugCaptureQueue::SupportsFormat(
            info.format,color?DebugCaptureQueue::Attachment::Color:DebugCaptureQueue::Attachment::Depth);
        info.registered=info.transfer_src && info.format_supported && info.width && info.height;

        if(!info.registered)
            info.unavailable_reason=!info.transfer_src?"transfer_src_unavailable"
                                :(!info.format_supported?"readback_unsupported":"attachment_unavailable");
    }

    bool HasDebugCapture() const { return debug_capture_target!=0; }
    uint64_t GetDebugCaptureTargetID() const { return debug_capture_target; }

    // The owner guarantees managed writes and graphics-queue-only access to these attachments.
    void EnableManagedDebugCapture()
    {
        if(!debug_capture_target)
            return;
        debug_managed_opt_in=true;
        RegisterDebugCapture();
    }
#else
    void RegisterDebugCapture(const char * = nullptr) {}
    void DeclareDebugCaptureAttachments(uint64_t, bool) {}
    bool HasDebugCapture() const { return false; }
    uint64_t GetDebugCaptureTargetID() const { return 0; }
    void EnableManagedDebugCapture() {}
#endif

    Framebuffer *       GetFramebuffer      ()override{return data->GetFramebuffer();}
    RenderPass *        GetRenderPass       ()override{return data->GetFramebufferAt(0)->GetRenderPass();}

    uint32_t            GetColorCount       ()override{return data->color_count;}

    bool                hasDepth            ()override{return data->GetDepthTexture()!=nullptr;}

    Texture2D *         GetColorTexture     (const int index=0) override{return data->GetColorTexture(uint32_t(index));}
    Texture2D *         GetDepthTexture     ()                  override{return data->GetDepthTexture();}

    /// 显式按在途提交槽取得结果附件；PerFrame 下不同槽是独立纹理。
    Texture2D *         GetFrameColorTexture(const uint32_t frame,const int index=0)
    {
        return data ? data->GetColorTextureAt(data->per_frame_attachments?frame:0u,uint32_t(index)) : nullptr;
    }

    Texture2D *         GetFrameDepthTexture(const uint32_t frame)
    {
        return data ? data->GetDepthTextureAt(data->per_frame_attachments?frame:0u) : nullptr;
    }

    uint32_t            GetAttachmentFrameCount() const
    {
        return data ? data->attachment_frame_count : 1u;
    }

public: // Command Buffer

    Queue *       GetQueue            ()override{return data ? data->GetQueue() : nullptr;}

    /// 本 RT 的车道（离屏 pass 的完成时点，主帧提交 await 它）
    Semaphore *         GetLane             ()override{return data ? data->GetLane() : nullptr;}
    uint64_t            GetLaneValue        ()const override{return data ? data->GetLaneValue() : 0;}

    RenderCmdBuffer *   GetRenderCmdBuffer  ()override{return data ? data->GetCmdBuffer() : nullptr;}

    /// 提交：extra_waits 由调用方给出（主帧车道、上传完成等）
    /// R3-C 起本函数是 `SubmitDetailed` 的 bool 适配层（true == 已提交）。
    virtual bool        Submit              (const SemaphoreSubmit *extra_waits,const uint32_t extra_wait_count)override
    {
        return SubmitDetailed(extra_waits,extra_wait_count).IsSubmitted();
    }

    /**
    * R3-C：结构化提交（契约 §4.1）。
    *
    * 与旧 bool 的差别不只是「带上原因」：`data->SubmitDetailed` 先做事务预留，
    * 预留被硬阻塞时**不会**调用 vkQueueSubmit*，返回 `NotSubmitted`；驱动可能已
    * 执行的失败返回 `Failed/Unknown`，调用方不得据此回滚为「未提交」（A6/A7）。
    * `queue_submit_status` 与 `last_queue_submission` 仍按同一次调用的证据发布。
    */
    virtual SubmitResult SubmitDetailed     (const SemaphoreSubmit *extra_waits,
                                             const uint32_t extra_wait_count)override
    {
        // R3：离屏 RT 无 present，结果即队列真实结果；结构化状态同步记账。
        BeginQueueSubmit();

        if(!data)
            return(SubmitResult::NotSubmitted(0u,"missing-target-data"));

        if(!render_recording_valid)
        {
#if ULRE_ENABLE_DEBUG_BRIDGE
            if(debug_capture_target)
                DebugCaptureQueue::FailQueued(debug_capture_target,"recording_failed");
#endif
            ClearQueueSubmission(SyncSubmitStatus::NotSubmitted);
            Queue *queue=data->GetQueue();
            return(SubmitResult::NotSubmitted(queue?queue->GetInstanceId():0u,"recording_invalid"));
        }

        const SubmitResult res=data->SubmitDetailed(extra_waits,extra_wait_count,nullptr);
        const bool submitted=res.IsSubmitted();
        if(submitted)
            PublishQueueSubmission(res.token);
        else
            ClearQueueSubmission(res.status);
#if ULRE_ENABLE_DEBUG_BRIDGE
        if(debug_capture_target)
        {
            Queue *queue=data->GetQueue();
            const bool same_queue=queue && data->device
                && static_cast<VkQueue>(*queue)==data->device->GetGraphicsQueue();
            // 每个已声明附件都要满足原来只作用于 color[0] 的"帧外可读"判据（批次 D2 扩到 MRT 全槽）
            bool layouts=true;
            const uint32_t layout_count=GetColorCount()<DebugCaptureQueue::kMaxColorAttachments
                                       ?GetColorCount():DebugCaptureQueue::kMaxColorAttachments;
            for(uint32_t i=0;i<layout_count && layouts;++i)
            {
                Texture2D *attachment=GetColorTexture(static_cast<int>(i));
                layouts=!attachment || attachment->GetImageLayout()==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
            if(layouts)
            {
                Texture2D *depth=GetDepthTexture();
                layouts=!depth || depth->GetImageLayout()==VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                             || depth->GetImageLayout()==VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
            }
            if(!submitted || !debug_managed_opt_in || !debug_managed_pass || !same_queue
               || !layouts || debug_capture_frame==UINT64_MAX)
                DebugCaptureQueue::FailQueued(debug_capture_target,
                    submitted?"frame_unavailable":"submission_failed");
            else
            {
                ++debug_capture_frame;
                DebugCaptureQueue::BeginFrame(debug_capture_target,debug_capture_frame);
                DebugCaptureQueue::RecordDepthClear(debug_capture_target,hasDepth(),debug_clear_depth);
                DebugCaptureQueue::Process(this,debug_capture_target,debug_capture_frame);
            }
        }
        debug_managed_pass=false;
#endif
        render_recording_valid=false;
        return res;
    }

    bool                WaitQueue           ()override
    {
        Queue *q = GetQueue();
        return q ? q->WaitQueue() : false;
    }

    /// 全槽排空：等本 RT 所有在途槽完成（resize / 生命周期 / 帧间同步点用）。
    /// 逐槽的复用等待在 RenderTargetData::BeginRender 内完成，无需调用方参与。
    bool                WaitFence           ()override
    {
        if(!data || !data->queues)
            return(false);

        bool ok = true;
        for(uint32_t i = 0; i < data->slot_count; i++)
            if(data->queues[i] && !data->queues[i]->WaitLastSubmitFence())
                ok = false;

        return ok;
    }

public:

    virtual RenderCmdBuffer *BeginRender()override
    {
        if(!data)
            return(nullptr);

        RenderCmdBuffer *cmd=data->BeginRender();
#if ULRE_ENABLE_DEBUG_BRIDGE
        debug_recording=cmd!=nullptr;
        render_recording_valid=false;
        debug_managed_pass=false;
        if(!cmd && debug_capture_target)
            DebugCaptureQueue::FailQueued(debug_capture_target,"recording_failed");
        if(cmd)
            UpdateDebugCaptureFrameAttachments();
#else
        render_recording_valid=cmd!=nullptr;
#endif
        return cmd;
    }

    virtual void EndRender() override
    {
        if(!data)
            return;

#if ULRE_ENABLE_DEBUG_BRIDGE
        render_recording_valid=debug_recording && data->EndRender();
        if(!render_recording_valid && debug_capture_target)
            DebugCaptureQueue::FailQueued(debug_capture_target,"recording_failed");
        else if(debug_capture_target && debug_managed_opt_in && !debug_managed_pass)
            DebugCaptureQueue::FailQueued(debug_capture_target,"frame_unavailable");
        debug_recording=false;
#else
        if(render_recording_valid)
            render_recording_valid=data->EndRender();
#endif
    }

    void MarkManagedCapturePass(bool safe,float clear_depth) override
    {
#if ULRE_ENABLE_DEBUG_BRIDGE
        debug_managed_pass=debug_recording && safe;
        debug_clear_depth=clear_depth;
#else
        (void)safe;
        (void)clear_depth;
#endif
    }
    bool IsRenderRecordingValid() const override { return render_recording_valid; }
};//class OffscreenRenderTarget

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>

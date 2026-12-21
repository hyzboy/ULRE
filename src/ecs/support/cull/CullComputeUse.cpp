#include <hgl/ecs/support/cull/CullComputeUse.h>

#include <hgl/scene/module/BufferManager.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include <hgl/render/vulkan/VKRenderTarget.h>   // MakeAttachmentResourceIdentity（纹理用途与附件同一身份规则）



namespace hgl::ecs
{
    ::hgl::render::vulkan::FrameDiag RecordComputeUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                      const ::hgl::render::vulkan::BufferOwner *owner,
                                      ::hgl::render::vulkan::ResourceUsage usage)
    {
        if(nullptr == cmd)
            return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Invalid,"compute-use-cmd-null",0};

        if(nullptr == owner)
        {
            const char *const reason="compute-use-owner-null";
            cmd->NoteUseFailure("RecordComputeUse",reason,true,
                                ::hgl::render::vulkan::ResourceIdentity(),false,0u,usage,::hgl::render::vulkan::FrameSubmitStatus::Invalid);
            return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Invalid,reason,0};
        }

        return cmd->RecordDispatchUse(owner->GetResourceIdentity(),usage);
    }

    namespace
    {
        ::hgl::render::vulkan::FrameDiag RecordTypedComputeUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                            scene::BufferManager *buffer_manager,
                                            const BufferHandle &handle,
                                            ::hgl::render::vulkan::ResourceUsage usage,
                                            ::hgl::render::vulkan::BufferKind expected_kind,
                                            bool required,
                                            const char *site)
        {
            if(nullptr == cmd)
                return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Invalid,"compute-use-cmd-null",0};

            if(!handle.IsValid())
            {
                if(!required)
                {
                    cmd->NoteUseDisabled(site,"compute-use-handle-empty",
                                         ::hgl::render::vulkan::ResourceIdentity(),false,0u,usage);
                    return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Ok,"compute-use-handle-empty",0};
                }
                cmd->NoteUseFailure(site,"compute-use-required-missing",true,
                                    ::hgl::render::vulkan::ResourceIdentity(),false,0u,usage,::hgl::render::vulkan::FrameSubmitStatus::Invalid);
                return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Invalid,"compute-use-required-missing",0};
            }

            if(nullptr == buffer_manager)
            {
                cmd->NoteUseFailure(site,"compute-use-buffer-manager-null",required,
                                    ::hgl::render::vulkan::ResourceIdentity(),false,handle.LowWord(),usage,::hgl::render::vulkan::FrameSubmitStatus::Invalid);
                return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Invalid,"compute-use-buffer-manager-null",0};
            }

            ::hgl::render::vulkan::BufferBorrow borrow = expected_kind==::hgl::render::vulkan::BufferKind::Indirect
                                          ? buffer_manager->BorrowIndirectBuffer(handle)
                                          : buffer_manager->BorrowDeviceBuffer(handle);
            if(!borrow.IsValid())
            {
                ::hgl::render::vulkan::BufferKind actual_kind=::hgl::render::vulkan::BufferKind::Unknown;
                const bool kind_known=buffer_manager->QueryBufferKind(handle,actual_kind);
                const char *reason=(kind_known && actual_kind!=expected_kind)
                                       ? "compute-use-buffer-kind-mismatch"
                                       : "compute-use-buffer-borrow-failed";
                cmd->NoteUseFailure(site,reason,required,
                                    ::hgl::render::vulkan::ResourceIdentity(),false,handle.LowWord(),usage,::hgl::render::vulkan::FrameSubmitStatus::Invalid);
                return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Invalid,reason,0};
            }

            const ::hgl::render::vulkan::FrameDiag diag=RecordComputeUse(cmd,borrow.Get(),usage);
            if(!diag.Ok() && required)
            {
                const ::hgl::render::vulkan::ResourceIdentity identity=borrow->GetResourceIdentity();
                cmd->NoteUseFailure(site,diag.reason?diag.reason:"required-use-failed",
                                    true,identity,true,handle.LowWord(),usage,diag.status);
            }
            return diag;
        }
    }

    ::hgl::render::vulkan::FrameDiag RecordComputeUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                      scene::BufferManager *buffer_manager,
                                      const BufferHandle &handle,
                                      ::hgl::render::vulkan::ResourceUsage usage)
    {
        return RecordTypedComputeUse(cmd,buffer_manager,handle,usage,
                                     ::hgl::render::vulkan::BufferKind::General,false,"RecordComputeUse");
    }

    ::hgl::render::vulkan::FrameDiag RecordComputeIndirectUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                           scene::BufferManager *buffer_manager,
                                           const BufferHandle &handle,
                                           ::hgl::render::vulkan::ResourceUsage usage)
    {
        return RecordTypedComputeUse(cmd,buffer_manager,handle,usage,
                                     ::hgl::render::vulkan::BufferKind::Indirect,false,"RecordComputeIndirectUse");
    }

    ::hgl::render::vulkan::FrameDiag RequireComputeUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                    scene::BufferManager *buffer_manager,
                                    const BufferHandle &handle,
                                    ::hgl::render::vulkan::ResourceUsage usage)
    {
        return RecordTypedComputeUse(cmd,buffer_manager,handle,usage,
                                     ::hgl::render::vulkan::BufferKind::General,true,"RequireComputeUse");
    }

    ::hgl::render::vulkan::FrameDiag RequireComputeIndirectUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                            scene::BufferManager *buffer_manager,
                                            const BufferHandle &handle,
                                            ::hgl::render::vulkan::ResourceUsage usage)
    {
        return RecordTypedComputeUse(cmd,buffer_manager,handle,usage,
                                     ::hgl::render::vulkan::BufferKind::Indirect,true,"RequireComputeIndirectUse");
    }

    ::hgl::render::vulkan::FrameDiag RecordComputeTextureUse(::hgl::render::vulkan::CommandBuffer *cmd,
                                             ::hgl::render::vulkan::Texture2D *texture,
                                             ::hgl::render::vulkan::ResourceUsage usage)
    {
        if(nullptr == cmd)
            return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Invalid,"compute-use-cmd-null",0};

        // 该用途本帧不存在（可选纹理）是正常形态，静默跳过：调用点不必逐个判空。
        if(nullptr == texture)
        {
            cmd->NoteUseDisabled("RecordComputeTextureUse","compute-use-texture-empty",
                                 ::hgl::render::vulkan::ResourceIdentity(),false,0u,usage);
            return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Ok,"compute-use-texture-empty",0};
        }

        const ::hgl::render::vulkan::ResourceIdentity identity = ::hgl::render::vulkan::MakeAttachmentResourceIdentity(texture);

        if(!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
        {
            cmd->NoteUseFailure("RecordComputeTextureUse","compute-use-texture-unregistered",true,
                                identity,true,0u,usage,::hgl::render::vulkan::FrameSubmitStatus::Invalid);
            return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Invalid,"compute-use-texture-unregistered",0};
        }

        return cmd->RecordDispatchUse(identity,usage);
    }

    ::hgl::render::vulkan::FrameDiag SettleComputeSubmission(::hgl::render::vulkan::CommandBuffer *cmd,                                             ::hgl::render::vulkan::Queue *queue,
                                             ::hgl::render::vulkan::GpuSubmissionToken &token,
                                             bool wait_for_completion)
    {
        if(nullptr == cmd)
            return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Invalid,"settle-cmd-null",0};

        if(nullptr == queue)
            return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Invalid,"settle-queue-null",0};

        ::hgl::render::vulkan::ResourceUseSet &use_set = cmd->GetUseSet();

        if(!token.IsValid())
        {
            // 无凭据却仍持有用途 ⇒ 提交事实丢失，必须报出来；否则用途静默悬挂。
            if(use_set.GetActiveUseCount()>0)
            {
                MLogErrorF(ECSCull,"[CullComputeUse] compute 提交凭据缺失但仍有 {} 条活跃用途，无法收敛",
                          use_set.GetActiveUseCount());
                return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Invalid,"settle-token-missing",0};
            }
            return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Ok,"settle-nothing",0};
        }

        // 身份不符（换了队列 wrapper / 设备重建过）⇒ 这不是本队列的提交。
        // 必须先按身份拒绝：跨队列比 submit_serial 会让先完成的那条替别的队列背书。
        if(token.queue_instance!=queue->GetInstanceId()
           || token.device_generation!=queue->GetDeviceGeneration())
        {
            MLogWarningF(ECSCull,"[CullComputeUse] compute 提交凭据不属于本队列（凭据队列={} 本队列={}），拒绝收敛",
                        (unsigned long long)token.queue_instance,
                        (unsigned long long)queue->GetInstanceId());
            return ::hgl::render::vulkan::FrameDiag{::hgl::render::vulkan::FrameSubmitStatus::Rejected,"settle-unknown-submission",0};
        }

        // 稀疏更新的级联可能跨过记录回收周期；QueryToken 找不到旧记录不等于仍在飞。
        // 统一判定器在身份校验后复用已证明水位，不为伪造 token 背书。
        const ::hgl::render::vulkan::DeviceQueueCompletionOracle oracle(queue);
        ::hgl::render::vulkan::SubmissionCompletion completion = oracle.Query(token);
        if(completion==::hgl::render::vulkan::SubmissionCompletion::Pending && wait_for_completion)
        {
            queue->WaitSubmissionComplete(token);
            completion = oracle.Query(token);
        }
        if(completion!=::hgl::render::vulkan::SubmissionCompletion::Complete)
        {
            const char *reason = completion==::hgl::render::vulkan::SubmissionCompletion::Unknown
                ? "settle-proof-unavailable"
                : (wait_for_completion?"settle-wait-failed":"settle-in-flight");
            const ::hgl::render::vulkan::FrameDiag diag{::hgl::render::vulkan::FrameSubmitStatus::Rejected,reason,0};
            MLogWarningF(ECSCull,"[CullComputeUse] compute 提交尚未证明完成（{}），队列={:p} ring={} gen={} submit={} fence_slot={}",
                        diag.reason,(void*)queue,
                        static_cast<unsigned long long>(token.queue_instance),
                        static_cast<unsigned long long>(token.device_generation),
                        static_cast<unsigned long long>(token.submit_serial),token.fence_index);
            return diag;
        }

        const ::hgl::render::vulkan::FrameDiag diag = use_set.ReportCompletion(token.queue_instance,
                                                              token.submit_serial,
                                                              ::hgl::render::vulkan::DependencyCompletion::Complete);
        if(::hgl::render::vulkan::FrameSubmitStatus::Ok!=diag.status
           && ::hgl::render::vulkan::FrameSubmitStatus::Already!=diag.status)
        {
            MLogErrorF(ECSCull,"[CullComputeUse] compute 用途完成回报被拒：{} 队列={} 序号={}",
                      diag.reason,
                      (unsigned long long)token.queue_instance,
                      (unsigned long long)token.submit_serial);
            return diag;
        }

        // 收敛成功即作废凭据：同一提交不得二次回报（幂等由上一条守卫保证）。
        token = ::hgl::render::vulkan::GpuSubmissionToken{};
        return diag;
    }
}//namespace hgl::ecs

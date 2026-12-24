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
    ::hgl::vulkan::FrameDiag RecordComputeUse(::hgl::vulkan::CommandBuffer *cmd,
                                      const ::hgl::vulkan::BufferOwner *owner,
                                      ::hgl::vulkan::ResourceUsage usage)
    {
        if(nullptr == cmd)
            return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Invalid,"compute-use-cmd-null",0};

        if(nullptr == owner)
        {
            const char *const reason="compute-use-owner-null";
            cmd->NoteUseFailure("RecordComputeUse",reason,true,
                                ::hgl::vulkan::ResourceIdentity(),false,0u,usage,::hgl::vulkan::FrameSubmitStatus::Invalid);
            return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Invalid,reason,0};
        }

        return cmd->RecordDispatchUse(owner->GetResourceIdentity(),usage);
    }

    namespace
    {
        ::hgl::vulkan::FrameDiag RecordTypedComputeUse(::hgl::vulkan::CommandBuffer *cmd,
                                            scene::BufferManager *buffer_manager,
                                            const BufferHandle &handle,
                                            ::hgl::vulkan::ResourceUsage usage,
                                            ::hgl::vulkan::BufferKind expected_kind,
                                            bool required,
                                            const char *site)
        {
            if(nullptr == cmd)
                return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Invalid,"compute-use-cmd-null",0};

            if(!handle.IsValid())
            {
                if(!required)
                {
                    cmd->NoteUseDisabled(site,"compute-use-handle-empty",
                                         ::hgl::vulkan::ResourceIdentity(),false,0u,usage);
                    return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Ok,"compute-use-handle-empty",0};
                }
                cmd->NoteUseFailure(site,"compute-use-required-missing",true,
                                    ::hgl::vulkan::ResourceIdentity(),false,0u,usage,::hgl::vulkan::FrameSubmitStatus::Invalid);
                return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Invalid,"compute-use-required-missing",0};
            }

            if(nullptr == buffer_manager)
            {
                cmd->NoteUseFailure(site,"compute-use-buffer-manager-null",required,
                                    ::hgl::vulkan::ResourceIdentity(),false,handle.LowWord(),usage,::hgl::vulkan::FrameSubmitStatus::Invalid);
                return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Invalid,"compute-use-buffer-manager-null",0};
            }

            ::hgl::vulkan::BufferBorrow borrow = expected_kind==::hgl::vulkan::BufferKind::Indirect
                                          ? buffer_manager->BorrowIndirectBuffer(handle)
                                          : buffer_manager->BorrowDeviceBuffer(handle);
            if(!borrow.IsValid())
            {
                ::hgl::vulkan::BufferKind actual_kind=::hgl::vulkan::BufferKind::Unknown;
                const bool kind_known=buffer_manager->QueryBufferKind(handle,actual_kind);
                const char *reason=(kind_known && actual_kind!=expected_kind)
                                       ? "compute-use-buffer-kind-mismatch"
                                       : "compute-use-buffer-borrow-failed";
                cmd->NoteUseFailure(site,reason,required,
                                    ::hgl::vulkan::ResourceIdentity(),false,handle.LowWord(),usage,::hgl::vulkan::FrameSubmitStatus::Invalid);
                return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Invalid,reason,0};
            }

            const ::hgl::vulkan::FrameDiag diag=RecordComputeUse(cmd,borrow.Get(),usage);
            if(!diag.Ok() && required)
            {
                const ::hgl::vulkan::ResourceIdentity identity=borrow->GetResourceIdentity();
                cmd->NoteUseFailure(site,diag.reason?diag.reason:"required-use-failed",
                                    true,identity,true,handle.LowWord(),usage,diag.status);
            }
            return diag;
        }
    }

    ::hgl::vulkan::FrameDiag RecordComputeUse(::hgl::vulkan::CommandBuffer *cmd,
                                      scene::BufferManager *buffer_manager,
                                      const BufferHandle &handle,
                                      ::hgl::vulkan::ResourceUsage usage)
    {
        return RecordTypedComputeUse(cmd,buffer_manager,handle,usage,
                                     ::hgl::vulkan::BufferKind::General,false,"RecordComputeUse");
    }

    ::hgl::vulkan::FrameDiag RecordComputeIndirectUse(::hgl::vulkan::CommandBuffer *cmd,
                                           scene::BufferManager *buffer_manager,
                                           const BufferHandle &handle,
                                           ::hgl::vulkan::ResourceUsage usage)
    {
        return RecordTypedComputeUse(cmd,buffer_manager,handle,usage,
                                     ::hgl::vulkan::BufferKind::Indirect,false,"RecordComputeIndirectUse");
    }

    ::hgl::vulkan::FrameDiag RequireComputeUse(::hgl::vulkan::CommandBuffer *cmd,
                                    scene::BufferManager *buffer_manager,
                                    const BufferHandle &handle,
                                    ::hgl::vulkan::ResourceUsage usage)
    {
        return RecordTypedComputeUse(cmd,buffer_manager,handle,usage,
                                     ::hgl::vulkan::BufferKind::General,true,"RequireComputeUse");
    }

    ::hgl::vulkan::FrameDiag RequireComputeIndirectUse(::hgl::vulkan::CommandBuffer *cmd,
                                            scene::BufferManager *buffer_manager,
                                            const BufferHandle &handle,
                                            ::hgl::vulkan::ResourceUsage usage)
    {
        return RecordTypedComputeUse(cmd,buffer_manager,handle,usage,
                                     ::hgl::vulkan::BufferKind::Indirect,true,"RequireComputeIndirectUse");
    }

    ::hgl::vulkan::FrameDiag RecordComputeTextureUse(::hgl::vulkan::CommandBuffer *cmd,
                                             ::hgl::vulkan::Texture2D *texture,
                                             ::hgl::vulkan::ResourceUsage usage)
    {
        if(nullptr == cmd)
            return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Invalid,"compute-use-cmd-null",0};

        // 该用途本帧不存在（可选纹理）是正常形态，静默跳过：调用点不必逐个判空。
        if(nullptr == texture)
        {
            cmd->NoteUseDisabled("RecordComputeTextureUse","compute-use-texture-empty",
                                 ::hgl::vulkan::ResourceIdentity(),false,0u,usage);
            return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Ok,"compute-use-texture-empty",0};
        }

        const ::hgl::vulkan::ResourceIdentity identity = ::hgl::vulkan::MakeAttachmentResourceIdentity(texture);

        if(!::hgl::vulkan::IsUsableResourceIdentity(identity))
        {
            cmd->NoteUseFailure("RecordComputeTextureUse","compute-use-texture-unregistered",true,
                                identity,true,0u,usage,::hgl::vulkan::FrameSubmitStatus::Invalid);
            return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Invalid,"compute-use-texture-unregistered",0};
        }

        return cmd->RecordDispatchUse(identity,usage);
    }

    ::hgl::vulkan::FrameDiag SettleComputeSubmission(::hgl::vulkan::CommandBuffer *cmd,                                             ::hgl::vulkan::Queue *queue,
                                             ::hgl::vulkan::GpuSubmissionToken &token,
                                             bool wait_for_completion)
    {
        if(nullptr == cmd)
            return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Invalid,"settle-cmd-null",0};

        if(nullptr == queue)
            return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Invalid,"settle-queue-null",0};

        ::hgl::vulkan::ResourceUseSet &use_set = cmd->GetUseSet();

        if(!token.IsValid())
        {
            // 无凭据却仍持有用途 ⇒ 提交事实丢失，必须报出来；否则用途静默悬挂。
            if(use_set.GetActiveUseCount()>0)
            {
                MLogErrorF(ECSCull,"[CullComputeUse] compute 提交凭据缺失但仍有 {} 条活跃用途，无法收敛",
                          use_set.GetActiveUseCount());
                return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Invalid,"settle-token-missing",0};
            }
            return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Ok,"settle-nothing",0};
        }

        // 身份不符（换了队列 wrapper / 设备重建过）⇒ 这不是本队列的提交。
        // 必须先按身份拒绝：跨队列比 submit_serial 会让先完成的那条替别的队列背书。
        if(token.queue_instance!=queue->GetInstanceId()
           || token.device_generation!=queue->GetDeviceGeneration())
        {
            MLogWarningF(ECSCull,"[CullComputeUse] compute 提交凭据不属于本队列（凭据队列={} 本队列={}），拒绝收敛",
                        (unsigned long long)token.queue_instance,
                        (unsigned long long)queue->GetInstanceId());
            return ::hgl::vulkan::FrameDiag{::hgl::vulkan::FrameSubmitStatus::Rejected,"settle-unknown-submission",0};
        }

        // 稀疏更新的级联可能跨过记录回收周期；QueryToken 找不到旧记录不等于仍在飞。
        // 统一判定器在身份校验后复用已证明水位，不为伪造 token 背书。
        const ::hgl::vulkan::DeviceQueueCompletionOracle oracle(queue);
        ::hgl::vulkan::SubmissionCompletion completion = oracle.Query(token);
        if(completion==::hgl::vulkan::SubmissionCompletion::Pending && wait_for_completion)
        {
            queue->WaitSubmissionComplete(token);
            completion = oracle.Query(token);
        }
        if(completion!=::hgl::vulkan::SubmissionCompletion::Complete)
        {
            const char *reason = completion==::hgl::vulkan::SubmissionCompletion::Unknown
                ? "settle-proof-unavailable"
                : (wait_for_completion?"settle-wait-failed":"settle-in-flight");
            const ::hgl::vulkan::FrameDiag diag{::hgl::vulkan::FrameSubmitStatus::Rejected,reason,0};
            MLogWarningF(ECSCull,"[CullComputeUse] compute 提交尚未证明完成（{}），队列={:p} ring={} gen={} submit={} fence_slot={}",
                        diag.reason,(void*)queue,
                        static_cast<unsigned long long>(token.queue_instance),
                        static_cast<unsigned long long>(token.device_generation),
                        static_cast<unsigned long long>(token.submit_serial),token.fence_index);
            return diag;
        }

        const ::hgl::vulkan::FrameDiag diag = use_set.ReportCompletion(token.queue_instance,
                                                              token.submit_serial,
                                                              ::hgl::vulkan::DependencyCompletion::Complete);
        if(::hgl::vulkan::FrameSubmitStatus::Ok!=diag.status
           && ::hgl::vulkan::FrameSubmitStatus::Already!=diag.status)
        {
            MLogErrorF(ECSCull,"[CullComputeUse] compute 用途完成回报被拒：{} 队列={} 序号={}",
                      diag.reason,
                      (unsigned long long)token.queue_instance,
                      (unsigned long long)token.submit_serial);
            return diag;
        }

        // 收敛成功即作废凭据：同一提交不得二次回报（幂等由上一条守卫保证）。
        token = ::hgl::vulkan::GpuSubmissionToken{};
        return diag;
    }
}//namespace hgl::ecs

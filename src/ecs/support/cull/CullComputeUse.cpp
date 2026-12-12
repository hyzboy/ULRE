#include <hgl/ecs/support/cull/CullComputeUse.h>

#include <hgl/graph/module/BufferManager.h>
#include <hgl/log/Log.h>
#include <hgl/vk/DeviceQueueCompletionOracle.h>
#include <hgl/vk/VKQueue.h>
#include <hgl/vk/VKSubmissionToken.h>
#include <hgl/vk/buffer/BufferOwner.h>
#include <hgl/vk/VKRenderTarget.h>   // MakeAttachmentResourceIdentity（纹理用途与附件同一身份规则）

namespace hgl::ecs
{
    graph::FrameDiag RecordComputeUse(graph::VulkanCmdBuffer *cmd,
                                      const graph::BufferOwner *owner,
                                      graph::ResourceUsage usage)
    {
        if(nullptr == cmd)
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"compute-use-cmd-null",0};

        if(nullptr == owner)
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"compute-use-owner-null",0};

        return cmd->RecordDispatchUse(owner->GetResourceIdentity(),usage);
    }

    graph::FrameDiag RecordComputeUse(graph::VulkanCmdBuffer *cmd,
                                      graph::BufferManager *buffer_manager,
                                      const BufferHandle &handle,
                                      graph::ResourceUsage usage)
    {
        if(nullptr == cmd)
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"compute-use-cmd-null",0};

        // 句柄未创建（该用途本帧不存在）是正常形态，静默跳过：调用点不必为
        // 「可选缓冲」逐个加判空，否则接线处必然漏掉某一条。
        if(!handle.IsValid())
            return graph::FrameDiag{graph::FrameSubmitStatus::Ok,"compute-use-handle-empty",0};

        if(nullptr == buffer_manager)
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"compute-use-buffer-manager-null",0};

        // 借用只用于解析 owner，不跨调用持有：用途登记进命令单元后，
        // 生命周期由 use set 的用途保活接管（与借用租约无关）。
        graph::BufferBorrow borrow = buffer_manager->BorrowDeviceBuffer(handle);
        if(!borrow.IsValid())
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"compute-use-buffer-borrow-failed",0};

        return RecordComputeUse(cmd,borrow.Get(),usage);
    }

    graph::FrameDiag RecordComputeTextureUse(graph::VulkanCmdBuffer *cmd,
                                             graph::Texture2D *texture,
                                             graph::ResourceUsage usage)
    {
        if(nullptr == cmd)
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"compute-use-cmd-null",0};

        // 该用途本帧不存在（可选纹理）是正常形态，静默跳过：调用点不必逐个判空。
        if(nullptr == texture)
            return graph::FrameDiag{graph::FrameSubmitStatus::Ok,"compute-use-texture-empty",0};

        const graph::ResourceIdentity identity = graph::MakeAttachmentResourceIdentity(texture);

        if(!graph::IsUsableResourceIdentity(identity))
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"compute-use-texture-unregistered",0};

        return cmd->RecordDispatchUse(identity,usage);
    }

    graph::FrameDiag SettleComputeSubmission(graph::VulkanCmdBuffer *cmd,                                             graph::DeviceQueue *queue,
                                             graph::GpuSubmissionToken &token,
                                             bool wait_for_completion)
    {
        if(nullptr == cmd)
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"settle-cmd-null",0};

        if(nullptr == queue)
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"settle-queue-null",0};

        graph::ResourceUseSet &use_set = cmd->GetUseSet();

        if(!token.IsValid())
        {
            // 无凭据却仍持有用途 ⇒ 提交事实丢失，必须报出来；否则用途静默悬挂。
            if(use_set.GetActiveUseCount()>0)
            {
                GLogError(u8"[CullComputeUse] compute 提交凭据缺失但仍有 %u 条活跃用途，无法收敛",
                          use_set.GetActiveUseCount());
                return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"settle-token-missing",0};
            }
            return graph::FrameDiag{graph::FrameSubmitStatus::Ok,"settle-nothing",0};
        }

        // 身份不符（换了队列 wrapper / 设备重建过）⇒ 这不是本队列的提交。
        // 必须先按身份拒绝：跨队列比 submit_serial 会让先完成的那条替别的队列背书。
        if(token.queue_instance!=queue->GetInstanceId()
           || token.device_generation!=queue->GetDeviceGeneration())
        {
            GLogWarning(u8"[CullComputeUse] compute 提交凭据不属于本队列（凭据队列=%llu 本队列=%llu），拒绝收敛",
                        (unsigned long long)token.queue_instance,
                        (unsigned long long)queue->GetInstanceId());
            return graph::FrameDiag{graph::FrameSubmitStatus::Rejected,"settle-unknown-submission",0};
        }

        // 稀疏更新的级联可能跨过记录回收周期；QueryToken 找不到旧记录不等于仍在飞。
        // 统一判定器在身份校验后复用已证明水位，不为伪造 token 背书。
        const graph::DeviceQueueCompletionOracle oracle(queue);
        graph::SubmissionCompletion completion = oracle.Query(token);
        if(completion==graph::SubmissionCompletion::Pending && wait_for_completion)
        {
            queue->WaitSubmissionComplete(token);
            completion = oracle.Query(token);
        }
        if(completion!=graph::SubmissionCompletion::Complete)
        {
            const char *reason = completion==graph::SubmissionCompletion::Unknown
                ? "settle-proof-unavailable"
                : (wait_for_completion?"settle-wait-failed":"settle-in-flight");
            const graph::FrameDiag diag{graph::FrameSubmitStatus::Rejected,reason,0};
            GLogWarning(u8"[CullComputeUse] compute 提交尚未证明完成（%s），队列=%p ring=%llu gen=%llu submit=%llu fence_slot=%u",
                        diag.reason,(void*)queue,
                        static_cast<unsigned long long>(token.queue_instance),
                        static_cast<unsigned long long>(token.device_generation),
                        static_cast<unsigned long long>(token.submit_serial),token.fence_index);
            return diag;
        }

        const graph::FrameDiag diag = use_set.ReportCompletion(token.queue_instance,
                                                              token.submit_serial,
                                                              graph::DependencyCompletion::Complete);
        if(graph::FrameSubmitStatus::Ok!=diag.status
           && graph::FrameSubmitStatus::Already!=diag.status)
        {
            GLogError(u8"[CullComputeUse] compute 用途完成回报被拒：%s 队列=%llu 序号=%llu",
                      diag.reason,
                      (unsigned long long)token.queue_instance,
                      (unsigned long long)token.submit_serial);
            return diag;
        }

        // 收敛成功即作废凭据：同一提交不得二次回报（幂等由上一条守卫保证）。
        token = graph::GpuSubmissionToken{};
        return diag;
    }
}//namespace hgl::ecs

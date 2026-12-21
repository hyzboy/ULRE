#include <hgl/ecs/support/render/ShadowPassUse.h>



namespace hgl::ecs
{
    ::hgl::render::vulkan::FrameDiag RecordShadowAttachmentUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                               ::hgl::render::vulkan::Texture2D *attachment,
                                               ::hgl::render::vulkan::ResourceUsage usage)
    {
        if (nullptr == cmd)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "shadow-use-cmd-null", 0 };

        if (nullptr == attachment)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "shadow-use-attachment-null", 0 };

        // 集合不在 Recording ⇒ 上一轮用途仍在飞（Submitted）或被不可判定提交隔离（Quarantined）。
        // 这里不猜完成、也不替调用方丢弃旧用途：如实报 Rejected，由证据链自己解释缺口。
        ::hgl::render::vulkan::ResourceUseSet &use_set = cmd->GetUseSet();
        if (::hgl::render::vulkan::ResourceUseSetState::Recording != use_set.GetState())
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Rejected,
                                     ::hgl::render::vulkan::ResourceUseSetStateName(use_set.GetState()), 0 };

        // 出参租约只是槽位值凭据（≠ 完成证明）；用途本身由集合保活，不需要跨帧持有它。
        ::hgl::render::vulkan::ResourceLease lease;
        return cmd->RecordResourceUse(::hgl::render::vulkan::MakeAttachmentResourceIdentity(attachment), usage, lease);
    }

    ::hgl::render::vulkan::FrameDiag RecordShadowTargetUses(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                            ::hgl::render::vulkan::IRenderTarget *target,
                                            uint32_t *refused_count)
    {
        uint32_t refused = 0;
        if (refused_count)
            *refused_count = 0;

        if (nullptr == cmd)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "shadow-use-cmd-null", 0 };

        if (nullptr == target)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "shadow-use-target-null", 0 };

        const uint32_t color_count = target->GetColorCount();
        ::hgl::render::vulkan::Texture2D *depth = target->GetDepthTexture();

        if (0 == color_count && nullptr == depth)
            return ::hgl::render::vulkan::FrameDiag{ ::hgl::render::vulkan::FrameSubmitStatus::Invalid, "shadow-target-no-attachment", 0 };

        ::hgl::render::vulkan::FrameDiag first_refusal{ ::hgl::render::vulkan::FrameSubmitStatus::Ok, "shadow-uses-registered", 0 };

        for (uint32_t i = 0; i < color_count; ++i)
        {
            ::hgl::render::vulkan::Texture2D *color = target->GetColorTexture(static_cast<int>(i));
            if (nullptr == color)
                continue;                       // 该槽位没有附件 ⇒ 无写依赖可登记

            const ::hgl::render::vulkan::FrameDiag diag =
                RecordShadowAttachmentUse(cmd, color, ::hgl::render::vulkan::ResourceUsage::Write);
            if (diag.Ok())
                continue;

            ++refused;
            if (1 == refused)
                first_refusal = diag;
        }

        if (depth)
        {
            const ::hgl::render::vulkan::FrameDiag diag =
                RecordShadowAttachmentUse(cmd, depth, ::hgl::render::vulkan::ResourceUsage::Write);
            if (!diag.Ok())
            {
                ++refused;
                if (1 == refused)
                    first_refusal = diag;
            }
        }

        if (refused_count)
            *refused_count = refused;
        return first_refusal;
    }
}//namespace hgl::ecs
#include <hgl/ecs/support/render/ShadowPassUse.h>



namespace hgl::ecs
{
    vk::FrameDiag RecordShadowAttachmentUse(vk::RenderCmdBuffer *cmd,
                                               vk::Texture2D *attachment,
                                               vk::ResourceUsage usage)
    {
        if (nullptr == cmd)
            return vk::FrameDiag{ vk::FrameSubmitStatus::Invalid, "shadow-use-cmd-null", 0 };

        if (nullptr == attachment)
            return vk::FrameDiag{ vk::FrameSubmitStatus::Invalid, "shadow-use-attachment-null", 0 };

        // 集合不在 Recording ⇒ 上一轮用途仍在飞（Submitted）或被不可判定提交隔离（Quarantined）。
        // 这里不猜完成、也不替调用方丢弃旧用途：如实报 Rejected，由证据链自己解释缺口。
        vk::ResourceUseSet &use_set = cmd->GetUseSet();
        if (vk::ResourceUseSetState::Recording != use_set.GetState())
            return vk::FrameDiag{ vk::FrameSubmitStatus::Rejected,
                                     scene::ResourceUseSetStateName(use_set.GetState()), 0 };

        // 出参租约只是槽位值凭据（≠ 完成证明）；用途本身由集合保活，不需要跨帧持有它。
        vk::ResourceLease lease;
        return cmd->RecordResourceUse(scene::MakeAttachmentResourceIdentity(attachment), usage, lease);
    }

    vk::FrameDiag RecordShadowTargetUses(vk::RenderCmdBuffer *cmd,
                                            vk::IRenderTarget *target,
                                            uint32_t *refused_count)
    {
        uint32_t refused = 0;
        if (refused_count)
            *refused_count = 0;

        if (nullptr == cmd)
            return vk::FrameDiag{ vk::FrameSubmitStatus::Invalid, "shadow-use-cmd-null", 0 };

        if (nullptr == target)
            return vk::FrameDiag{ vk::FrameSubmitStatus::Invalid, "shadow-use-target-null", 0 };

        const uint32_t color_count = target->GetColorCount();
        vk::Texture2D *depth = target->GetDepthTexture();

        if (0 == color_count && nullptr == depth)
            return vk::FrameDiag{ vk::FrameSubmitStatus::Invalid, "shadow-target-no-attachment", 0 };

        vk::FrameDiag first_refusal{ vk::FrameSubmitStatus::Ok, "shadow-uses-registered", 0 };

        for (uint32_t i = 0; i < color_count; ++i)
        {
            vk::Texture2D *color = target->GetColorTexture(static_cast<int>(i));
            if (nullptr == color)
                continue;                       // 该槽位没有附件 ⇒ 无写依赖可登记

            const vk::FrameDiag diag =
                RecordShadowAttachmentUse(cmd, color, vk::ResourceUsage::Write);
            if (diag.Ok())
                continue;

            ++refused;
            if (1 == refused)
                first_refusal = diag;
        }

        if (depth)
        {
            const vk::FrameDiag diag =
                RecordShadowAttachmentUse(cmd, depth, vk::ResourceUsage::Write);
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
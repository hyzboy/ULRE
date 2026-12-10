#include <hgl/ecs/support/render/ShadowPassUse.h>

namespace hgl::ecs
{
    graph::FrameDiag RecordShadowAttachmentUse(graph::RenderCmdBuffer *cmd,
                                               graph::Texture2D *attachment,
                                               graph::ResourceUsage usage)
    {
        if (nullptr == cmd)
            return graph::FrameDiag{ graph::FrameSubmitStatus::Invalid, "shadow-use-cmd-null", 0 };

        if (nullptr == attachment)
            return graph::FrameDiag{ graph::FrameSubmitStatus::Invalid, "shadow-use-attachment-null", 0 };

        // 集合不在 Recording ⇒ 上一轮用途仍在飞（Submitted）或被不可判定提交隔离（Quarantined）。
        // 这里不猜完成、也不替调用方丢弃旧用途：如实报 Rejected，由证据链自己解释缺口。
        graph::ResourceUseSet &use_set = cmd->GetUseSet();
        if (graph::ResourceUseSetState::Recording != use_set.GetState())
            return graph::FrameDiag{ graph::FrameSubmitStatus::Rejected,
                                     graph::ResourceUseSetStateName(use_set.GetState()), 0 };

        // 出参租约只是槽位值凭据（≠ 完成证明）；用途本身由集合保活，不需要跨帧持有它。
        graph::ResourceLease lease;
        return cmd->RecordResourceUse(graph::MakeAttachmentResourceIdentity(attachment), usage, lease);
    }

    graph::FrameDiag RecordShadowTargetUses(graph::RenderCmdBuffer *cmd,
                                            graph::IRenderTarget *target,
                                            uint32_t *refused_count)
    {
        uint32_t refused = 0;
        if (refused_count)
            *refused_count = 0;

        if (nullptr == cmd)
            return graph::FrameDiag{ graph::FrameSubmitStatus::Invalid, "shadow-use-cmd-null", 0 };

        if (nullptr == target)
            return graph::FrameDiag{ graph::FrameSubmitStatus::Invalid, "shadow-use-target-null", 0 };

        const uint32_t color_count = target->GetColorCount();
        graph::Texture2D *depth = target->GetDepthTexture();

        if (0 == color_count && nullptr == depth)
            return graph::FrameDiag{ graph::FrameSubmitStatus::Invalid, "shadow-target-no-attachment", 0 };

        graph::FrameDiag first_refusal{ graph::FrameSubmitStatus::Ok, "shadow-uses-registered", 0 };

        for (uint32_t i = 0; i < color_count; ++i)
        {
            graph::Texture2D *color = target->GetColorTexture(static_cast<int>(i));
            if (nullptr == color)
                continue;                       // 该槽位没有附件 ⇒ 无写依赖可登记

            const graph::FrameDiag diag =
                RecordShadowAttachmentUse(cmd, color, graph::ResourceUsage::Write);
            if (diag.Ok())
                continue;

            ++refused;
            if (1 == refused)
                first_refusal = diag;
        }

        if (depth)
        {
            const graph::FrameDiag diag =
                RecordShadowAttachmentUse(cmd, depth, graph::ResourceUsage::Write);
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
#pragma once

/**
 * 管线用途登记门（c03-pipeline-use-registration）。
 *
 * 为什么需要单独一个门：`Pipeline` 不持自身句柄，`VKCommandBuffer::BindPipeline`
 * 也拿不到管理器，所以「这条管线被哪次绘制读」只能在**已经持有 `PipelineHandle`
 * 的调用点**登记。图形的句柄归各自 `RenderPass`（`HandleOfPipeline`），compute 的
 * 句柄归 `ShaderProgramManager`（`HandleOfComputePipeline`）。
 *
 * 登记失败（身份不可用 / 集合不在录制态 / 容量耗尽）必须让调用方**放弃本次绘制**：
 * 退休侧看不到这条流时，管线可能在命令仍在飞时被销毁。`Already`（同一命令单元
 * 已登记过同一身份）不算失败。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/log/Log.h>
#include <hgl/vk/VKCommandBuffer.h>
#include <hgl/vk/ResourceIdentity.h>

namespace hgl::ecs::detail
{
    /// 登记一条管线本体身份的 Read 用途；返回 false ⇒ 调用方必须放弃本次绘制/派发。
    ///
    /// 取 `VulkanCmdBuffer` 而不是 `RenderCmdBuffer`：图形与 compute 的绑定点都派生自它，
    /// 用途登记本身只依赖基类的 `RecordResourceUse`。
    inline bool RecordPipelineReadUse(graph::VulkanCmdBuffer *cmd,
                                      const PipelineHandle &handle,
                                      const char *what)
    {
        if (!cmd)
            return false;

        if (!handle.IsValid())
        {
            GLogError("[PipelineUse] %s 无可用本体身份，放弃本次绘制",
                      what ? what : "pipeline");
            return false;
        }

        const graph::ResourceIdentity identity = graph::MakeResourceIdentity(handle);

        if (!graph::IsUsableResourceIdentity(identity))
        {
            GLogError("[PipelineUse] %s 本体身份不可用，放弃本次绘制",
                      what ? what : "pipeline");
            return false;
        }

        graph::ResourceLease lease;
        const graph::FrameDiag diag =
            cmd->RecordResourceUse(identity, graph::ResourceUsage::Read, lease);

        if (!diag.Ok() && diag.status != graph::FrameSubmitStatus::Already)
        {
            GLogError("[PipelineUse] %s 用途登记被拒(%s)，放弃本次绘制",
                      what ? what : "pipeline",
                      diag.reason ? diag.reason : "unknown");
            return false;
        }

        return true;
    }
}//namespace hgl::ecs::detail

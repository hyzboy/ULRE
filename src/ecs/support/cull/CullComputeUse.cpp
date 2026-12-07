#include <hgl/ecs/support/cull/CullComputeUse.h>

#include <hgl/graph/module/BufferManager.h>
#include <hgl/vk/buffer/BufferOwner.h>

namespace hgl::ecs
{
    graph::FrameDiag RecordComputeUse(graph::RenderCmdBuffer *cmd,
                                      const graph::BufferOwner *owner,
                                      graph::ResourceUsage usage)
    {
        if(nullptr == cmd)
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"compute-use-cmd-null",0};

        if(nullptr == owner)
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"compute-use-owner-null",0};

        return cmd->RecordDispatchUse(owner->GetResourceKey(),usage);
    }

    graph::FrameDiag RecordComputeUse(graph::RenderCmdBuffer *cmd,
                                      graph::BufferManager *buffer_manager,
                                      const BufferHandle &handle,
                                      graph::ResourceUsage usage)
    {
        if(nullptr == buffer_manager)
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"compute-use-buffer-manager-null",0};

        // 借用只用于解析 owner，不跨调用持有：用途登记进命令单元后，
        // 生命周期由 use set 的用途保活接管（与借用租约无关）。
        graph::BufferBorrow borrow = buffer_manager->BorrowDeviceBuffer(handle);
        if(!borrow.IsValid())
            return graph::FrameDiag{graph::FrameSubmitStatus::Invalid,"compute-use-buffer-borrow-failed",0};

        return RecordComputeUse(cmd,borrow.Get(),usage);
    }
}//namespace hgl::ecs

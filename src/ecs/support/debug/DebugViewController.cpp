#include<hgl/ecs/support/debug/DebugViewController.h>
#include<hgl/ecs/support/debug/DebugViewPass.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::ecs
{
    bool DebugViewController::RequestMode(::hgl::mtl::DebugViewMode mode)
    {
        return DebugViewPass::RequestMode(mode);
    }

    ::hgl::mtl::DebugViewMode DebugViewController::GetRequestedMode()
    {
        return DebugViewPass::GetRequestedMode();
    }

    ::hgl::mtl::DebugViewMode DebugViewController::GetAppliedMode()
    {
        return DebugViewPass::GetAppliedMode();
    }

    bool DebugViewController::SetPolicy(::hgl::mtl::DebugViewPolicy policy)
    {
        return DebugViewPass::SetPolicy(policy);
    }

    ::hgl::mtl::DebugViewPolicy DebugViewController::GetPolicy()
    {
        return DebugViewPass::GetPolicy();
    }

    uint32 DebugViewController::GetTrackedCount()
    {
        return DebugViewPass::GetTrackedCount();
    }

    bool DebugViewController::Apply(ECSContext *)
    {
        return false;
    }

    void DebugViewController::Reset(ECSContext *world)
    {
        DebugViewPass::Reset(world);
    }
}

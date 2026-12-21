#include <hgl/render/vulkan/ResourceVersionAuthority.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::render;
using namespace hgl::scene;
using namespace hgl::render::vulkan;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestProfileSafeTerminal 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }
        return ok;
    }

    ResourceIdentity MakeKey(const uint32 slot, const uint32 generation = 1u)
    {
        static const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));
        const BufferObjectHandle handle = BufferObjectHandle::Make(
            domain, BufferObjectHandle::SlotRef{slot, generation});
        return MakeResourceIdentity(handle);
    }

    struct OpenSet
    {
        ResourceUseSet set;
        CommandOwner owner{};

        bool Open(ResourceUseIndex *index, const uint64 id, const char *label)
        {
            owner.id = id;
            owner.generation = 1u;
            ResourceUseSetOptions options;
            options.initial_reserve = 16u;
            options.hard_budget = 0u;
            if (!set.Open(owner, options, true, label))
                return false;
            set.BindUseIndex(index);
            return set.BeginRecording().Ok();
        }

        bool Discard()
        {
            return set.RequestDiscard("safe-terminal-discard").Ok() &&
                   set.ConfirmDiscard(owner, "safe-terminal-discard").Ok();
        }
    };
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestProfileSafeTerminal"));

    ResourceVersionAuthority authority;
    ResourceUseIndex index;
    ResourceUseIndex wrong_index;
    OpenSet holder;
    Check(holder.Open(&index, 90001u, "safe-terminal"), "holder set opens");

    ResourceIdentity members[2] = {MakeKey(91001u), MakeKey(91002u)};
    ResourceVersionCredential credential;
    Check(authority.BeginBuild(members, 2u, index, credential).Ok() &&
          authority.Publish(credential, index).Ok(),
          "version publishes");

    ResourceVersionCredential forged;
    Check(authority.ForceReclaimForTerminalClose(forged, index, true).status
              == FrameSubmitStatus::Invalid,
          "forged credential rejected");

    Check(authority.ForceReclaimForTerminalClose(credential, index).status
              == FrameSubmitStatus::Blocked,
          "ordinary close without terminal proof rejected");
    Check(authority.IsMemberSealed(members[0]) && authority.IsMemberSealed(members[1]),
          "rejected close keeps members sealed");

    Check(authority.ForceReclaimForTerminalClose(credential, wrong_index, true).status
              == FrameSubmitStatus::Rejected,
          "terminal proof against wrong index rejected");

    ResourceLease lease;
    Check(authority.AcquireUse(credential, holder.set, ResourceUsage::Read, lease).Ok(),
          "holder acquires live use");
    Check(authority.ForceReclaimForTerminalClose(credential, index, true).status
              == FrameSubmitStatus::Blocked,
          "terminal reclaim cannot remove live holder");
    Check(authority.IsMemberSealed(members[0]),
          "holder-blocked reclaim keeps member sealed");

    Check(holder.Discard(), "holder discards active use set");
    Check(authority.ForceReclaimForTerminalClose(credential, index, true).Ok(),
          "terminal reclaim succeeds after holder converges");
    Check(!authority.IsMemberSealed(members[0]) && !authority.IsMemberSealed(members[1]),
          "successful terminal reclaim unseals members");
    Check(authority.ForceReclaimForTerminalClose(credential, index, true).status
              == FrameSubmitStatus::Already,
          "repeated terminal reclaim is idempotent Already");

    if (g_failed != 0)
    {
        GLogError(u8"=== TestProfileSafeTerminal: %d failed / %d total ===",
                  g_failed, g_passed + g_failed);
        return 1;
    }
    GLogInfo(u8"=== TestProfileSafeTerminal: %d passed ===", g_passed);
    return 0;
}

#include <hgl/core/ProfileFrameCoordinator.h>
#include <hgl/log/Log.h>

using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileFrame: %s", what);
        return ok;
    }
}

int main()
{
    ProfileControl::ClearOverride();
    ProfilePolicy policy;
    policy.level = ProfileLevel::Summary;
    policy.budget.max_cpu_spans_per_frame = 8;
    policy.budget.max_values_per_frame = 8;
    policy.budget.max_pending_frames = 2;
    policy.budget.max_history_frames = 2;
    if (ProfileControl::IsCompiled())
        (void)ProfileControl::SetPolicy(policy);

    ProfileFrameCoordinator coordinator;
    bool ok = Check(!coordinator.IsActive() && !coordinator.Seal({1, 1}) && !coordinator.Seal({}),
                    "no active frame cannot be sealed");
    const FrameSource world_a{101, 7, 3};
    const FrameSource world_b{202, 7, 4};
    const FrameKey first = coordinator.BeginFrame(world_a);
    ok &= Check(first.IsValid() && coordinator.IsActive() && coordinator.CurrentKey() == first &&
                coordinator.CurrentSource().world == 101 && coordinator.CurrentSource().world_frame == 7 &&
                coordinator.CurrentSource().device_generation == 3,
                "frame key is issued with world metadata as attribution");
    const FrameKey rejected_begin = coordinator.BeginFrame(world_b);
    ok &= Check(!rejected_begin.IsValid() && coordinator.CurrentKey() == first,
                "nested logical frame begin is rejected without replacing the active key");
    ok &= Check(!coordinator.Seal({first.session, first.frame + 1}) && !coordinator.Abort({}),
                "wrong key cannot finish another frame");
    ok &= Check(coordinator.Seal(first) && !coordinator.Seal(first) && !coordinator.IsActive(),
                "seal closes exactly once");
    const FrameKey second = coordinator.BeginFrame(world_b);
    ok &= Check(second.IsValid() && second.session == first.session && second.frame > first.frame &&
                coordinator.CurrentSource().world == 202 && coordinator.CurrentSource().world_frame == 7,
                "another world with the same world frame receives a distinct session frame key");
    ok &= Check(coordinator.Abort(second) && !coordinator.IsActive(),
                "abort closes a frame without advancing an active frame");
    const FrameKey third = coordinator.BeginFrame(world_a);
    ok &= Check(third.IsValid() && third.frame > second.frame && coordinator.CurrentKey() == third,
                "aborted key is never reused and the next frame gets a fresh key");
    // Policy changes only affect frames begun afterwards; the active policy is a value.
    ProfilePolicy changed = policy;
    changed.level = ProfileLevel::Off;
    if (ProfileControl::IsCompiled())
        (void)ProfileControl::SetPolicy(changed);
    const ProfilePolicy active_policy = coordinator.CurrentPolicy();
    ok &= Check(coordinator.Seal(third), "third frame closes");
    const FrameKey fourth = coordinator.BeginFrame(world_a);
    ok &= Check(fourth.IsValid() && active_policy.level == ProfileLevel::Summary &&
                coordinator.CurrentPolicy().level == ProfileLevel::Off,
                "active frame keeps its frozen policy while the next frame sees the update");
    (void)coordinator.Abort(fourth);
    ProfileControl::ClearOverride();
    return ok ? 0 : 1;
}

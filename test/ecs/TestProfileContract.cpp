#include <hgl/core/ProfileContract.h>
#include <hgl/core/ProfilePolicy.h>
#include <hgl/log/Log.h>

using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileContract: %s", what);
        return ok;
    }

    bool TestFrameIdentity()
    {
        FrameKeySequence capture;
        FrameKeySequence other_capture;
        const auto first = capture.Next();
        const auto second = capture.Next();
        const auto other = other_capture.Next();

        bool ok = Check(first.IsValid() && second.IsValid() && other.IsValid(),
                        "issued frame keys must be valid");
        ok &= Check(first.session == second.session && first.frame < second.frame,
                    "one capture issues ordered, distinct keys for all frame sources");
        ok &= Check(first.frame == other.frame && !(first == other),
                    "same local serial in another capture must not alias");
        ok &= Check(!FrameKey{}.IsValid(), "zero key must not join records");
        return ok;
    }

    bool TestRegistry()
    {
        ProfileRegistry registry(2);
        const MetricDefinition duration{"Draw.Record", MetricKind::Duration,
                                        MetricUnit::Nanoseconds, MetricAggregate::Sum};
        const MetricDefinition resident{"Pool.Resident", MetricKind::Gauge,
                                        MetricUnit::Bytes, MetricAggregate::Last};
        const auto first = registry.Register(duration);
        const auto repeated = registry.Register(duration);
        const auto conflict = registry.Register({"Draw.Record"});
        const auto bad = registry.Register({"Pool.Invalid", MetricKind::Gauge,
                                            MetricUnit::Bytes, MetricAggregate::Sum});

        bool ok = Check(first.status == RegistrationStatus::Added && first.id != 0 &&
                        repeated.status == RegistrationStatus::Existing && repeated.id == first.id,
                        "stable ID for identical registrations");
        ok &= Check(conflict.status == RegistrationStatus::Conflict && conflict.id == 0 &&
                    bad.status == RegistrationStatus::Invalid &&
                    registry.Register({}).status == RegistrationStatus::Invalid &&
                    registry.GetCount() == 1, "invalid and conflicting definitions take no slots");
        const auto second = registry.Register(resident);
        ok &= Check(second.status == RegistrationStatus::Added && second.id != first.id &&
                    registry.Register({"Pool.Peak"}).status == RegistrationStatus::Full,
                    "capacity blocks new IDs");
        registry.Freeze();
        MetricDefinition description;
        MetricID resolved = 0;
        ok &= Check(registry.Describe(second.id, description) && description.name == resident.name &&
                    description.unit == MetricUnit::Bytes && description.aggregate == MetricAggregate::Last &&
                    !registry.Describe(0, description), "frozen dictionary remains readable by ID");
        ok &= Check(registry.IsFrozen() && registry.GetCapacity() == 2 &&
                    registry.Resolve(resident.name, resolved) && resolved == second.id &&
                    !registry.Resolve("Missing", resolved), "frozen dictionary resolves cold-path names");

        ProfileRegistry partial(2);
        const auto original = partial.Register(duration);
        partial.Freeze();
        ok &= Check(partial.Register(resident).status == RegistrationStatus::Frozen &&
                    partial.Register(duration).id == original.id && partial.GetCount() == 1,
                    "freeze permits idempotent lookup but prevents new definitions");
        return ok;
    }

    bool TestPolicy()
    {
        ProfileControl::ClearOverride();
        ProfilePolicy policy;
        policy.level = ProfileLevel::Detailed;
        policy.filter.module_mask = 1u << 3;
        policy.filter.element_mask = 1u << 2;
        policy.filter.stage_mask = 1u << 1;
        policy.filter.frame_begin = 10;
        policy.filter.frame_end = 20;
        policy.budget.max_cpu_spans_per_frame = 32;
        policy.budget.max_gpu_spans_per_frame = 8;
        policy.budget.max_values_per_frame = 64;
        policy.budget.max_pending_frames = 4;
        policy.budget.max_history_frames = 16;
        policy.dictionary_version = 7;

        const bool set_ok = ProfileControl::SetPolicy(policy);
        const ProfilePolicy frozen = ProfileControl::Freeze();
        ProfilePolicy changed = policy;
        changed.level = ProfileLevel::Summary;
        const bool changed_ok = ProfileControl::SetPolicy(changed);
        const ProfilePolicy next = ProfileControl::Freeze();
        bool ok = Check(set_ok == ProfileControl::IsCompiled(), "unsupported builds reject policy installation");
        ok &= Check((set_ok && changed_ok && frozen.dictionary_version == 7 &&
                     next.level == ProfileLevel::Summary) || (!set_ok && frozen.dictionary_version == 0),
                    "published policy changes only subsequent frames");
        ok &= Check(ProfilePolicy{}.IsDisabled(), "Off policy is disabled");
        ok &= Check(frozen.filter.AcceptsFrame(10) && frozen.filter.AcceptsFrame(20) &&
                    !frozen.filter.AcceptsFrame(9) && !frozen.filter.AcceptsFrame(21),
                    "frame filter is inclusive and ignores keys outside its range");
        ok &= Check(ProfileFilter::AcceptsBit(policy.filter.element_mask, 2) &&
                    !ProfileFilter::AcceptsBit(policy.filter.element_mask, 3),
                    "module and element masks select stable IDs");
        ok &= Check(policy.IsValid(), "bounded frame policy is valid");
        ProfilePolicy disabled = policy;
        disabled.budget = {};
        ok &= Check(disabled.IsDisabled() && disabled.IsValid(), "zero record budget explicitly disables sampling");
        ProfilePolicy oversized = policy;
        oversized.budget.max_cpu_spans_per_frame = kProfileMaxRecordsPerFrame;
        oversized.budget.max_gpu_spans_per_frame = 1;
        ProfilePolicy invalid_filter = policy;
        invalid_filter.filter.frame_begin = 21;
        invalid_filter.filter.cpu = invalid_filter.filter.gpu = invalid_filter.filter.resource = false;
        ok &= Check(!oversized.IsValid() && !invalid_filter.IsValid(), "overflow and empty filters are rejected");
        ProfileControl::ClearOverride();
        return ok;
    }
}

int main()
{
    const bool frame_ok = TestFrameIdentity();
    const bool registry_ok = TestRegistry();
    const bool policy_ok = TestPolicy();
    return frame_ok && registry_ok && policy_ok ? 0 : 1;
}

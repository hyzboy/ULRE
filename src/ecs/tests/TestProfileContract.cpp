#include <hgl/core/ProfileContract.h>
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
        ok &= Check(registry.Describe(second.id, description) && description.name == resident.name &&
                    description.unit == MetricUnit::Bytes && description.aggregate == MetricAggregate::Last &&
                    !registry.Describe(0, description), "frozen dictionary remains readable by ID");

        ProfileRegistry partial(2);
        const auto original = partial.Register(duration);
        partial.Freeze();
        ok &= Check(partial.Register(resident).status == RegistrationStatus::Frozen &&
                    partial.Register(duration).id == original.id && partial.GetCount() == 1,
                    "freeze permits idempotent lookup but prevents new definitions");
        return ok;
    }
}

int main()
{
    const bool frame_ok = TestFrameIdentity();
    const bool registry_ok = TestRegistry();
    return frame_ok && registry_ok ? 0 : 1;
}

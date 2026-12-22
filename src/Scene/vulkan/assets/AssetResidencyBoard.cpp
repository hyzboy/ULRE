#include <hgl/scene/vulkan/assets/AssetResidencyBoard.h>
#include <hgl/sync/Atomic.h>

#include <cstring>

namespace hgl::scene
{
    namespace
    {
        bool SameText(const AnsiString &a, const AnsiString &b)
        {
            return a.Length() == b.Length()
                && (a.Length() == 0
                    || std::memcmp(a.c_str(), b.c_str(), static_cast<size_t>(a.Length())) == 0);
        }

        bool MakeCpuResident(ResourceResidencyDesc &desc, uint64 version)
        {
            if (version == 0)
                return false;
            desc = ResourceResidencyDesc();
            desc.rebuild = RebuildCapability::FromSource;
            desc.has_source = true;
            desc.source_version = version;
            if (BeginCpuLoad(desc) != ResidencyOutcome::Ok)
                return false;
            return CompleteCpuLoad(desc, version) == ResidencyOutcome::Ok;
        }
    }

    uint64 AllocateAssetDeviceDomain() noexcept
    {
        static hgl::atom_uint64 next_domain{1};
        return next_domain++;
    }

    int AssetResidencyBoard::FindSlot(AssetResidencySlotId id) const
    {
        for (int i = 0; i < slots.GetCount(); ++i)
            if (slots[i]->id == id)
                return i;
        return -1;
    }

    int AssetResidencyBoard::FindSubscription(AssetResidencySubscriptionId id) const
    {
        for (int i = 0; i < subscriptions.GetCount(); ++i)
            if (subscriptions[i].id == id)
                return i;
        return -1;
    }

    int AssetResidencyBoard::FindShareableSlot(uint64 device_id, AssetResidencyKind kind,
                                               const AnsiString &identity,
                                               const AnsiString &variant,
                                               uint32_t format_version,
                                               uint64 content_version) const
    {
        for (int i = 0; i < slots.GetCount(); ++i)
        {
            const Slot *slot = slots[i];
            if (slot->state == AssetResidencyState::Retiring
                || slot->cancel_requested
                || slot->consumers <= 0)
                continue;
            if (slot->device_id == device_id
                && slot->kind == kind
                && slot->format_version == format_version
                && slot->content_version == content_version
                && SameText(slot->identity, identity)
                && SameText(slot->variant, variant))
                return i;
        }
        return -1;
    }

    void AssetResidencyBoard::RemoveSlotAt(int index)
    {
        if (index >= 0 && index < slots.GetCount())
            slots.DeleteAt(index);
    }

    void AssetResidencyBoard::Clear()
    {
        subscriptions.Clear();
        slots.Clear();
    }

    AssetResidencySubscriptionId AssetResidencyBoard::Subscribe(
        uint64 device_id, AssetResidencyKind kind,
        const AnsiString &identity, const AnsiString &variant,
        uint32_t format_version, uint64 content_version,
        AssetResidencySlotId *out_slot)
    {
        if (device_id == 0 || format_version == 0 || content_version == 0
            || identity.Length() <= 0)
            return 0;

        int index = FindShareableSlot(
            device_id, kind, identity, variant, format_version, content_version);
        if (index < 0)
        {
            Slot *slot = slots.Create();
            slot->id = next_slot_id++;
            slot->device_id = device_id;
            slot->kind = kind;
            slot->identity = identity;
            slot->variant = variant;
            slot->format_version = format_version;
            slot->content_version = content_version;
            if (!MakeCpuResident(slot->residency, content_version))
            {
                slots.DeleteAt(slots.GetCount() - 1);
                return 0;
            }
            index = slots.GetCount() - 1;
        }

        Slot *slot = slots[index];
        ++slot->consumers;

        Subscription sub;
        sub.id = next_subscription_id++;
        sub.slot_id = slot->id;
        subscriptions.Add(sub);

        if (out_slot)
            *out_slot = slot->id;
        return sub.id;
    }

    bool AssetResidencyBoard::Cancel(AssetResidencySubscriptionId subscription_id)
    {
        const int sub_index = FindSubscription(subscription_id);
        if (sub_index < 0)
            return false;

        const AssetResidencySlotId slot_id = subscriptions[sub_index].slot_id;
        subscriptions.Delete(sub_index);

        const int index = FindSlot(slot_id);
        if (index < 0)
            return true;

        Slot *slot = slots[index];
        if (slot->consumers > 0)
            --slot->consumers;
        if (slot->consumers > 0)
            return true;

        if (slot->state == AssetResidencyState::Uploading)
        {
            slot->cancel_requested = true;
            return true;
        }

        ResourceResidencyDesc retired = slot->residency;
        if (slot->state == AssetResidencyState::Resident)
        {
            const ResidencyOutcome begin = BeginGpuEvict(retired);
            if (begin != ResidencyOutcome::Ok
                || CompleteGpuEvict(retired) != ResidencyOutcome::Ok)
                return false;
        }

        RemoveSlotAt(index);
        return true;
    }

    bool AssetResidencyBoard::BeginUpload(AssetResidencySlotId slot_id, uint64 *out_generation)
    {
        const int index = FindSlot(slot_id);
        if (index < 0)
            return false;

        Slot *slot = slots[index];
        if (slot->consumers <= 0 || slot->cancel_requested
            || slot->state == AssetResidencyState::Retiring
            || slot->state == AssetResidencyState::Uploading)
            return false;

        if (BeginGpuUpload(slot->residency) != ResidencyOutcome::Ok)
            return false;

        ++slot->upload_generation;
        slot->state = AssetResidencyState::Uploading;
        if (out_generation)
            *out_generation = slot->upload_generation;
        return true;
    }

    bool AssetResidencyBoard::CompleteUpload(AssetResidencySlotId slot_id,
                                             uint64 generation, bool success)
    {
        const int index = FindSlot(slot_id);
        if (index < 0)
            return false;

        Slot *slot = slots[index];
        if (slot->state != AssetResidencyState::Uploading
            || slot->upload_generation != generation)
            return false;

        if (!success)
        {
            if (FailGpuUpload(slot->residency) != ResidencyOutcome::Ok)
                return false;
            if (slot->cancel_requested || slot->consumers <= 0)
            {
                RemoveSlotAt(index);
                return true;
            }
            slot->state = AssetResidencyState::Failed;
            return true;
        }

        if (CompleteGpuUpload(slot->residency, slot->content_version) != ResidencyOutcome::Ok)
            return false;

        if (slot->cancel_requested || slot->consumers <= 0)
        {
            slot->state = AssetResidencyState::Retiring;
            return true;
        }

        slot->state = AssetResidencyState::Resident;
        return true;
    }

    bool AssetResidencyBoard::ConfirmRetirement(AssetResidencySlotId slot_id,
                                                uint64 completion_evidence)
    {
        if (completion_evidence == 0)
            return false;

        const int index = FindSlot(slot_id);
        if (index < 0)
            return false;

        Slot *slot = slots[index];
        if (slot->state != AssetResidencyState::Retiring
            || slot->consumers > 0
            || slot->residency.gpu != GpuResidency::Resident)
            return false;

        ResourceResidencyDesc retired = slot->residency;
        if (BeginGpuEvict(retired) != ResidencyOutcome::Ok
            || CompleteGpuEvict(retired) != ResidencyOutcome::Ok)
            return false;

        RemoveSlotAt(index);
        return true;
    }

    bool AssetResidencyBoard::GetSlot(AssetResidencySlotId slot_id,
                                      AssetResidencySnapshot &out) const
    {
        const int index = FindSlot(slot_id);
        if (index < 0)
            return false;
        const Slot *slot = slots[index];
        out.id = slot->id;
        out.device_id = slot->device_id;
        out.kind = slot->kind;
        out.identity = slot->identity;
        out.variant = slot->variant;
        out.format_version = slot->format_version;
        out.content_version = slot->content_version;
        out.upload_generation = slot->upload_generation;
        out.state = slot->state;
        out.consumers = slot->consumers;
        out.cancel_requested = slot->cancel_requested;
        return true;
    }

    bool AssetResidencyBoard::GetSubscriptionSlot(AssetResidencySubscriptionId subscription_id,
                                                  AssetResidencySlotId &out_slot) const
    {
        const int index = FindSubscription(subscription_id);
        if (index < 0)
            return false;
        out_slot = subscriptions[index].slot_id;
        return true;
    }

    bool AssetResidencyBoard::GetResidency(AssetResidencySlotId slot_id,
                                           ResourceResidencyDesc &out) const
    {
        const int index = FindSlot(slot_id);
        if (index < 0)
            return false;
        out = slots[index]->residency;
        return true;
    }

    int AssetResidencyBoard::GetRetiringCount() const
    {
        int count = 0;
        for (int i = 0; i < slots.GetCount(); ++i)
            if (slots[i]->state == AssetResidencyState::Retiring)
                ++count;
        return count;
    }
}//namespace hgl::scene

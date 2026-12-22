#pragma once

#include <hgl/type/ManagedArray.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

#include <cstdint>

namespace hgl::scene
{
    enum class AssetResidencyKind : uint8_t
    {
        Geometry = 0,
        Texture,
        Material
    };

    enum class AssetResidencyState : uint8_t
    {
        Ready = 0,
        Uploading,
        Resident,
        Failed,
        Retiring
    };

    using AssetResidencySlotId = uint64;
    using AssetResidencySubscriptionId = uint64;

    /// Allocate a process-unique asset device domain. IDs are monotonic and never
    /// derived from context addresses, so address reuse cannot inherit residency.
    uint64 AllocateAssetDeviceDomain() noexcept;

    struct AssetResidencySnapshot
    {
        AssetResidencySlotId id = 0;
        uint64               device_id = 0;
        AssetResidencyKind   kind = AssetResidencyKind::Geometry;
        AnsiString           identity;
        AnsiString           variant;
        uint32_t             format_version = 0;
        uint64               content_version = 0;
        uint64               upload_generation = 0;
        AssetResidencyState  state = AssetResidencyState::Ready;
        int                  consumers = 0;
        bool                 cancel_requested = false;
    };

    /**
     * Subscription and completion-association ledger for geometry, texture and material
     * objects. It does not model CPU/GPU residency or evict resources itself.
     * A slot is shared only by the same device, kind, full identity, variant, format
     * and content version. Cancelling the last subscription removes an unsubmitted
     * slot; submitted/resident resources are retired only by the owning manager's
     * matching upload-generation confirmation.
     */
    class AssetResidencyBoard
    {
    private:
        struct Slot
        {
            AssetResidencySlotId id = 0;
            uint64               device_id = 0;
            AssetResidencyKind   kind = AssetResidencyKind::Geometry;
            AnsiString           identity;
            AnsiString           variant;
            uint32_t             format_version = 0;
            uint64               content_version = 0;
            uint64               upload_generation = 0;
            AssetResidencyState  state = AssetResidencyState::Ready;
            int                  consumers = 0;
            bool                 cancel_requested = false;
        };

        struct Subscription
        {
            AssetResidencySubscriptionId id = 0;
            AssetResidencySlotId         slot_id = 0;
            bool                         active = true;
        };

        ManagedArray<Slot> slots;
        ValueArray<Subscription> subscriptions;
        AssetResidencySlotId next_slot_id = 1;
        AssetResidencySubscriptionId next_subscription_id = 1;

        int FindSlot(AssetResidencySlotId id)const;
        int FindSubscription(AssetResidencySubscriptionId id)const;
        int FindShareableSlot(uint64 device_id, AssetResidencyKind kind,
                              const AnsiString &identity, const AnsiString &variant,
                              uint32_t format_version, uint64 content_version)const;
        void RemoveSlotAt(int index);

    public:
        AssetResidencyBoard() = default;
        AssetResidencyBoard(const AssetResidencyBoard &) = delete;
        AssetResidencyBoard &operator=(const AssetResidencyBoard &) = delete;

        void Clear();

        AssetResidencySubscriptionId Subscribe(uint64 device_id, AssetResidencyKind kind,
                                               const AnsiString &identity,
                                               const AnsiString &variant,
                                               uint32_t format_version,
                                               uint64 content_version,
                                               AssetResidencySlotId *out_slot = nullptr);
        bool Cancel(AssetResidencySubscriptionId subscription);
        bool BeginUpload(AssetResidencySlotId slot, uint64 *out_generation = nullptr);
        bool CompleteUpload(AssetResidencySlotId slot, uint64 generation, bool success);
        /// Manager-side release confirmation must carry the issued upload generation.
        bool ConfirmRetirement(AssetResidencySlotId slot, uint64 upload_generation);

        bool GetSlot(AssetResidencySlotId slot, AssetResidencySnapshot &out)const;
        bool GetSubscriptionSlot(AssetResidencySubscriptionId subscription,
                                 AssetResidencySlotId &out_slot)const;
        int GetSlotCount()const { return slots.GetCount(); }
        int GetSubscriptionCount()const;
        int GetRetiringCount()const;
    };
}//namespace hgl::scene

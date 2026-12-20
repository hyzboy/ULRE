#pragma once

#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/scene/impostor/ImpostorViews.h>
#include<hgl/type/Smart.h>

namespace hgl::scene::impostor
{
    inline constexpr uint32_t kImpostorReadyBitmapWordCount = 64u;
    inline constexpr uint32_t kImpostorReadyBitmapBitCount = kImpostorReadyBitmapWordCount * 32u;

    struct alignas(16) ImpostorReadyBitmap
    {
        uint32_t words[kImpostorReadyBitmapWordCount] = {};

        bool IsReady(uint32_t layer) const
        {
            if (layer >= kImpostorReadyBitmapBitCount)
                return false;
            return (words[layer >> 5] & (1u << (layer & 31u))) != 0u;
        }

        void SetReady(uint32_t layer, bool ready = true)
        {
            if (layer >= kImpostorReadyBitmapBitCount)
                return;
            const uint32_t mask = 1u << (layer & 31u);
            if (ready)
                words[layer >> 5] |= mask;
            else
                words[layer >> 5] &= ~mask;
        }

        uint32_t Count() const
        {
            uint32_t total = 0u;
            for (uint32_t i = 0u; i < kImpostorReadyBitmapWordCount; ++i)
            {
                uint32_t word = words[i];
                while (word)
                {
                    word &= word - 1u;
                    ++total;
                }
            }
            return total;
        }

        bool IsEmpty() const
        {
            for (uint32_t i = 0u; i < kImpostorReadyBitmapWordCount; ++i)
                if (words[i] != 0u)
                    return false;
            return true;
        }

        void Clear()
        {
            for (uint32_t i = 0u; i < kImpostorReadyBitmapWordCount; ++i)
                words[i] = 0u;
        }

        bool operator==(const ImpostorReadyBitmap &other) const
        {
            for (uint32_t i = 0u; i < kImpostorReadyBitmapWordCount; ++i)
                if (words[i] != other.words[i])
                    return false;
            return true;
        }
    };

    static_assert(sizeof(ImpostorReadyBitmap) == 256u, "ImpostorReadyBitmap must be 256 bytes");
    static_assert(alignof(ImpostorReadyBitmap) == 16u, "ImpostorReadyBitmap must be 16-byte aligned");

    /// Versioned direction layout and per-layer ready bitmap for one shared source.
    /// Cold start yields an all-zero bitmap. Snapshot publication only commits after
    /// the snapshot layout matches the generated layout and required channels are
    /// complete; failed publication leaves both versions and ready bits unchanged.
    class ImpostorDirectionState final
    {
    public:
        bool BuildCold(const ImpostorGenerateSpec &spec);
        bool PublishSnapshot(const SharedPtr<ImpostorSnapshot> &snapshot);
        bool PublishSnapshotViews(const ImpostorGenerateSpec &snapshot_spec,
                                  const ImpostorViewLayout &snapshot_layout,
                                  const ImpostorViewState *view_states,
                                  uint32_t view_state_count,
                                  bool required_channels_ready);

        bool HasLayout() const { return layout_version_ != 0u; }
        bool IsReady(uint32_t layer) const { return ready_.IsReady(layer); }
        uint32_t GetLayerCount() const { return static_cast<uint32_t>(layout_.views.GetCount()); }
        uint32_t GetReadyCount() const { return ready_.Count(); }
        uint64_t GetLayoutVersion() const { return layout_version_; }
        uint64_t GetReadyVersion() const { return ready_version_; }
        const ImpostorViewLayout &GetLayout() const { return layout_; }
        const ImpostorReadyBitmap &GetReadyBitmap() const { return ready_; }

    private:
        ImpostorViewLayout layout_;
        ImpostorReadyBitmap ready_;
        uint64_t layout_version_ = 0u;
        uint64_t ready_version_ = 0u;
    };
}

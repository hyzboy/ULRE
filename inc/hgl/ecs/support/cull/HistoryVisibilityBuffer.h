#pragma once

#include <hgl/ecs/support/cull/CullDiagnosticContract.h>
#include <hgl/type/ValueArray.h>
#include <hgl/CoreType.h>
#include <hgl/common/RenderOptions.h>
#include <cstdint>

namespace hgl::ecs
{
    class HistoryVisibilityBuffer
    {
    public:
        bool Publish(uint32_t world_id,
                     uint32_t frame_serial,
                     const hgl::ValueArray<CullDiagnosticIdentity> &visible,
                     bool coverage_complete,
                     uint32_t overflow_count);

        bool GetSeedSet(uint32_t world_id,
                        uint32_t current_frame_serial,
                        hgl::ValueArray<CullDiagnosticIdentity> &out_seed) const;

        bool BuildPartition(
            uint32_t world_id,
            uint32_t current_frame_serial,
            const hgl::ValueArray<CullDiagnosticIdentity> &candidates,
            hgl::ValueArray<CullDiagnosticIdentity> &out_early,
            hgl::ValueArray<CullDiagnosticIdentity> &out_residual) const;

        bool IsValid() const { return valid_; }
        uint32_t GetWorldID() const { return world_id_; }
        uint32_t GetFrameSerial() const { return frame_serial_; }
        uint32_t GetCount() const
        {
            return static_cast<uint32_t>(visible_.GetCount());
        }

        void Invalidate();

    private:
        bool Contains(const CullDiagnosticIdentity &identity) const;
        bool ContainsInRing(const uint32_t slot,
                            const CullDiagnosticIdentity &identity) const;
        uint32_t GetRingSlot(uint32_t frame_serial) const;

        hgl::ValueArray<CullDiagnosticIdentity> visible_;
        hgl::ValueArray<CullDiagnosticIdentity> ring_[HGL_FRAME_SLOT_TOTAL];
        uint32_t ring_world_[HGL_FRAME_SLOT_TOTAL] = {};
        uint32_t ring_frame_[HGL_FRAME_SLOT_TOTAL] = {};
        bool ring_valid_[HGL_FRAME_SLOT_TOTAL] = {};
        uint32_t world_id_ = 0u;
        uint32_t frame_serial_ = 0u;
        bool valid_ = false;
    };
}

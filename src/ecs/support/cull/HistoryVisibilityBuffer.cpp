#include <hgl/ecs/support/cull/HistoryVisibilityBuffer.h>

namespace hgl::ecs
{
    bool HistoryVisibilityBuffer::Publish(
        const uint32_t world_id,
        const uint32_t frame_serial,
        const hgl::ValueArray<CullDiagnosticIdentity> &visible,
        const bool coverage_complete,
        const uint32_t overflow_count)
    {
        Invalidate();
        if (world_id == 0u || frame_serial == 0u
            || !coverage_complete || overflow_count != 0u)
            return false;

        for (int i = 0; i < visible.GetCount(); ++i)
        {
            const CullDiagnosticIdentity &identity = visible[i];
            if (!identity.IsValid() || Contains(identity))
            {
                Invalidate();
                return false;
            }
            visible_.Add(identity);
        }

        world_id_ = world_id;
        frame_serial_ = frame_serial;
        valid_ = true;
        return true;
    }

    bool HistoryVisibilityBuffer::GetSeedSet(
        const uint32_t world_id,
        const uint32_t current_frame_serial,
        hgl::ValueArray<CullDiagnosticIdentity> &out_seed) const
    {
        out_seed.Clear();
        if (!valid_ || world_id == 0u || world_id != world_id_
            || current_frame_serial == 0u
            || current_frame_serial != frame_serial_ + 1u)
            return false;

        for (int i = 0; i < visible_.GetCount(); ++i)
            out_seed.Add(visible_[i]);
        return true;
    }

    bool HistoryVisibilityBuffer::BuildPartition(
        const uint32_t world_id,
        const uint32_t current_frame_serial,
        const hgl::ValueArray<CullDiagnosticIdentity> &candidates,
        hgl::ValueArray<CullDiagnosticIdentity> &out_early,
        hgl::ValueArray<CullDiagnosticIdentity> &out_residual) const
    {
        out_early.Clear();
        out_residual.Clear();

        hgl::ValueArray<CullDiagnosticIdentity> seed;
        if (!GetSeedSet(world_id, current_frame_serial, seed))
            return false;

        for (int i = 0; i < candidates.GetCount(); ++i)
        {
            const CullDiagnosticIdentity &candidate = candidates[i];
            if (!candidate.IsValid())
            {
                out_early.Clear();
                out_residual.Clear();
                return false;
            }

            for (int previous = 0; previous < i; ++previous)
                if (candidate == candidates[previous])
                {
                    out_early.Clear();
                    out_residual.Clear();
                    return false;
                }

            if (Contains(candidate))
                out_early.Add(candidate);
            else
                out_residual.Add(candidate);
        }

        return out_early.GetCount() + out_residual.GetCount()
            == candidates.GetCount();
    }

    void HistoryVisibilityBuffer::Invalidate()
    {
        visible_.Clear();
        world_id_ = 0u;
        frame_serial_ = 0u;
        valid_ = false;
    }

    bool HistoryVisibilityBuffer::Contains(
        const CullDiagnosticIdentity &identity) const
    {
        for (int i = 0; i < visible_.GetCount(); ++i)
            if (visible_[i] == identity)
                return true;
        return false;
    }
}

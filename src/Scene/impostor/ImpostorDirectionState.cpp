#include<hgl/scene/impostor/ImpostorDirectionState.h>

#include<cmath>

namespace hgl::scene::impostor
{
    namespace
    {
        bool SameDistributionSpec(const ImpostorViewDistributionSpec &a,
                                  const ImpostorViewDistributionSpec &b)
        {
            return a.distribution == b.distribution
                && a.azimuth_count == b.azimuth_count
                && a.elevation_count == b.elevation_count
                && a.base_elevation_deg == b.base_elevation_deg
                && a.min_elevation_deg == b.min_elevation_deg
                && a.max_elevation_deg == b.max_elevation_deg;
        }

        bool SameVec3(const glm::vec3 &a, const glm::vec3 &b)
        {
            return std::fabs(a.x - b.x) <= 1.0e-5f
                && std::fabs(a.y - b.y) <= 1.0e-5f
                && std::fabs(a.z - b.z) <= 1.0e-5f;
        }

        bool SameViewLayout(const ImpostorViewLayout &a, const ImpostorViewLayout &b)
        {
            if (!SameDistributionSpec(a.spec, b.spec)
             || a.ring_count != b.ring_count
             || a.atlas_grid_size != b.atlas_grid_size
             || a.views.GetCount() != b.views.GetCount())
                return false;
            for (int i = 0; i < a.views.GetCount(); ++i)
            {
                const ImpostorCaptureView &va = a.views[i];
                const ImpostorCaptureView &vb = b.views[i];
                if (va.layer != vb.layer
                 || va.azimuth_index != vb.azimuth_index
                 || va.elevation_index != vb.elevation_index
                 || va.pole != vb.pole
                 || std::fabs(va.azimuth_rad - vb.azimuth_rad) > 1.0e-5f
                 || std::fabs(va.elevation_rad - vb.elevation_rad) > 1.0e-5f
                 || !SameVec3(va.direction, vb.direction)
                 || !SameVec3(va.right, vb.right)
                 || !SameVec3(va.up, vb.up))
                    return false;
            }
            return true;
        }
    }

    bool ImpostorDirectionState::BuildCold(const ImpostorGenerateSpec &spec)
    {
        ImpostorViewLayout built;
        if (!BuildImpostorViewLayout(spec.views, built))
            return false;
        if (static_cast<uint32_t>(built.views.GetCount()) > kImpostorReadyBitmapBitCount)
            return false;
        ImpostorReadyBitmap empty;
        layout_ = built;
        ready_ = empty;
        ++layout_version_;
        ++ready_version_;
        return true;
    }

    bool ImpostorDirectionState::PublishSnapshotViews(const ImpostorGenerateSpec &snapshot_spec,
                                                      const ImpostorViewLayout &snapshot_layout,
                                                      const ImpostorViewState *view_states,
                                                      const uint32_t view_state_count,
                                                      const bool required_channels_ready)
    {
        if (!HasLayout() || !required_channels_ready)
            return false;
        if (!SameDistributionSpec(layout_.spec, snapshot_spec.views))
            return false;
        ImpostorViewLayout built_snapshot_layout;
        if (!BuildImpostorViewLayout(snapshot_spec.views, built_snapshot_layout)
         || !SameViewLayout(built_snapshot_layout, snapshot_layout)
         || !SameViewLayout(layout_, snapshot_layout))
            return false;
        const uint32_t layer_count = static_cast<uint32_t>(layout_.views.GetCount());
        if (layer_count == 0u || layer_count > kImpostorReadyBitmapBitCount)
            return false;

        ImpostorReadyBitmap next;
        for (uint32_t layer = 0u; layer < layer_count; ++layer)
        {
            const bool ready = view_state_count == 0u
                || (layer < view_state_count && view_states[layer] == ImpostorViewState::Ready);
            if (ready)
                next.SetReady(layer, true);
        }
        ready_ = next;
        ++ready_version_;
        return true;
    }

    bool ImpostorDirectionState::PublishSnapshot(const SharedPtr<ImpostorSnapshot> &snapshot)
    {
        if (!snapshot || !snapshot->IsValid())
            return false;
        const ImpostorViewState *states = snapshot->view_states.IsEmpty()
            ? nullptr : snapshot->view_states.GetData();
        return PublishSnapshotViews(snapshot->spec, snapshot->layout, states,
                                    static_cast<uint32_t>(snapshot->view_states.GetCount()),
                                    true);
    }
}

#include <hgl/ecs/support/spline/SplineCandidateChain.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>

namespace hgl::ecs
{
    SplineCandidateVersion::~SplineCandidateVersion()
    {
        if (draw.IsPrepared())
            draw.Shutdown(false);
    }

    bool SplineCandidateVersion::RecordPass(ECSContext &world,
                                            hgl::render::vulkan::RenderCmdBuffer *cmd,
                                            const SplineBatchDrawPassBinding &pass,
                                            SplineBatchDrawSink &sink,
                                            SplineBatchDrawExecutable *out_executable,
                                            const char **out_reason)
    {
        return draw.RecordPass(world, cmd, pass, sink, out_executable, out_reason);
    }

    bool SplineCandidateVersion::Shutdown(const bool proof_all)
    {
        if (!draw.Shutdown(proof_all))
            return false;
        lease_pairs.Clear();
        candidate = SplineRenderCandidate{};
        return true;
    }

    bool SplineCandidateWorld::Init(hgl::render::vulkan::Device *device,
                                    hgl::render::vulkan::SharedRangeLeaseManager *leases,
                                    hgl::render::vulkan::ArenaRangePool *curve_pool,
                                    hgl::render::vulkan::ArenaRangePool *section_pool)
    {
        if (!device || !leases || !curve_pool || !section_pool)
            return false;
        if (!residency_.Init(leases, curve_pool, section_pool))
            return false;
        device_ = device;
        return true;
    }

    bool SplineCandidateWorld::Publish(EntityID entity_id,
                                       const uint64_t mount_generation,
                                       const uint64_t revision,
                                       const SplineLocalCacheSnapshot &local_snapshot,
                                       const SplineBatchDrawSourceContract &source,
                                       hgl::SharedPtr<SplineCandidateVersion> &out_version,
                                       hgl::SharedPtr<SplineCandidateVersion> *out_previous,
                                       const char **out_reason)
    {
        out_version = nullptr;
        if (out_previous)
            *out_previous = nullptr;
        if (out_reason) *out_reason = "ok";
        if (!IsReady())
        {
            if (out_reason) *out_reason = "candidate-world-not-ready";
            return false;
        }
        if (!entity_id.IsValid() || mount_generation == 0u || revision == 0u)
        {
            if (out_reason) *out_reason = "publish-identity-invalid";
            return false;
        }

        Record *existing = records_.GetValuePointer(entity_id);
        if (existing)
        {
            if (mount_generation < existing->mount_generation)
            {
                if (out_reason) *out_reason = "stale-mount-generation";
                return false;
            }
            if (mount_generation == existing->mount_generation
                && revision <= existing->published_revision)
            {
                if (out_reason) *out_reason = "stale-revision";
                return false;
            }
        }

        hgl::SharedPtr<SplineCandidateVersion> version(new SplineCandidateVersion());
        if (!version)
        {
            if (out_reason) *out_reason = "version-allocation-failed";
            return false;
        }
        const char *build_reason = nullptr;
        if (!BuildSplineRenderCandidate(residency_, local_snapshot, version->candidate, &build_reason))
        {
            version->candidate = SplineRenderCandidate{};
            version->lease_pairs.Clear();
            if (out_reason) *out_reason = build_reason ? build_reason : "candidate-build-failed";
            return false;
        }
        for (int i = 0; i < version->candidate.residents.GetCount(); ++i)
        {
            const hgl::SharedPtr<SplineCurveResident> *slot = version->candidate.residents[i];
            if (!slot || !*slot)
            {
                if (out_reason) *out_reason = "resident-invalid";
                return false;
            }
            SplineBatchDrawLeasePair *pair = version->lease_pairs.Create();
            if (!pair)
            {
                if (out_reason) *out_reason = "lease-pair-allocation-failed";
                return false;
            }
            pair->curve_lease = (*slot)->curve_lease;
            pair->section_lease = (*slot)->section_lease;
        }

        const char *draw_reason = nullptr;
        if (!version->draw.Prepare(device_, version->candidate, version->lease_pairs,
                                   source, &draw_reason))
        {
            if (out_reason) *out_reason = draw_reason ? draw_reason : "draw-prepare-failed";
            return false;
        }
        if (out_reason) *out_reason = "ok";

        version->entity_id = entity_id;
        version->mount_generation = mount_generation;
        version->revision = revision;

        Record *record = existing;
        if (!record)
        {
            Record created;
            created.mount_generation = mount_generation;
            created.published_revision = revision;
            created.current = version;
            records_[entity_id] = created;
        }
        else
        {
            if (out_previous)
                *out_previous = record->current;
            record->current = version;
            record->mount_generation = mount_generation;
            record->published_revision = revision;
        }
        out_version = version;
        return true;
    }

    bool SplineCandidateWorld::Revoke(EntityID entity_id,
                                      const uint64_t expected_mount_generation,
                                      hgl::SharedPtr<SplineCandidateVersion> &out_previous,
                                      const char **out_reason)
    {
        out_previous = nullptr;
        if (out_reason) *out_reason = "ok";
        if (!entity_id.IsValid())
        {
            if (out_reason) *out_reason = "entity-invalid";
            return false;
        }
        Record *record = records_.GetValuePointer(entity_id);
        if (!record)
        {
            if (out_reason) *out_reason = "not-published";
            return false;
        }
        if (expected_mount_generation != 0u
            && expected_mount_generation != record->mount_generation)
        {
            if (out_reason) *out_reason = "stale-mount-generation";
            return false;
        }
        out_previous = record->current;
        record->current = nullptr;
        if (out_reason) *out_reason = "ok";
        return true;
    }

    hgl::SharedPtr<SplineCandidateVersion> SplineCandidateWorld::FindCurrent(EntityID entity_id) const
    {
        const Record *record = records_.GetValuePointer(entity_id);
        return record ? record->current : hgl::SharedPtr<SplineCandidateVersion>();
    }

    bool SplineCandidateWorld::GetPublishedRevision(EntityID entity_id,
                                                    uint64_t &out_revision,
                                                    uint64_t &out_mount_generation) const
    {
        out_revision = 0u;
        out_mount_generation = 0u;
        const Record *record = records_.GetValuePointer(entity_id);
        if (!record)
            return false;
        out_revision = record->published_revision;
        out_mount_generation = record->mount_generation;
        return true;
    }

    bool SplineCandidateWorld::ReleaseAll(const bool proof_all)
    {
        bool ok = true;
        for (const auto &pair : records_)
        {
            if (pair.second.current && !pair.second.current->Shutdown(proof_all))
                ok = false;
        }
        records_.Clear();
        return ok;
    }
}

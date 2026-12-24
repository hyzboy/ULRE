#pragma once

#include <hgl/ecs/support/spline/SplineRenderCandidate.h>
#include <hgl/ecs/support/spline/SplineRenderBatchDraw.h>
#include <hgl/ecs/core/entity/EntityHandle.h>
#include <hgl/type/Smart.h>
#include <hgl/type/UnorderedMap.h>

namespace hgl::ecs
{
    class ECSContext;

    /// One published candidate render version. The version owns the residency
    /// references, managed batch table/commands and draw contract until the
    /// caller proves no submission still references it and calls Shutdown.
    class SplineCandidateVersion final
    {
    public:
        SplineCandidateVersion() = default;
        ~SplineCandidateVersion();

        SplineCandidateVersion(const SplineCandidateVersion &) = delete;
        SplineCandidateVersion &operator=(const SplineCandidateVersion &) = delete;

        bool RecordPass(ECSContext &world,
                        hgl::render::vulkan::RenderCmdBuffer *cmd,
                        const SplineBatchDrawPassBinding &pass,
                        SplineBatchDrawSink &sink,
                        SplineBatchDrawExecutable *out_executable = nullptr,
                        const char **out_reason = nullptr);

        /// Releases draw resources and residency references after the caller has
        /// proved the device quiescent (or device lost) for this version.
        bool Shutdown(bool proof_all);

        EntityID entity_id{};
        uint64_t mount_generation = 0u;
        uint64_t revision = 0u;
        SplineRenderCandidate candidate;
        hgl::ManagedArray<SplineBatchDrawLeasePair> lease_pairs;
        SplineRenderBatchDraw draw;
    };

    /// World-scoped candidate publication/revocation coordinator. It reuses the
    /// production residency table (sc-sres) and managed draw assembly (sc-sdraw);
    /// collision publication remains owned by the independent collision path.
    class SplineCandidateWorld final
    {
    public:
        SplineCandidateWorld() = default;
        ~SplineCandidateWorld() = default;

        SplineCandidateWorld(const SplineCandidateWorld &) = delete;
        SplineCandidateWorld &operator=(const SplineCandidateWorld &) = delete;

        bool Init(hgl::render::vulkan::Device *device,
                  hgl::render::vulkan::SharedRangeLeaseManager *leases,
                  hgl::render::vulkan::ArenaRangePool *curve_pool,
                  hgl::render::vulkan::ArenaRangePool *section_pool);

        bool IsReady() const { return device_ != nullptr && residency_.IsReady(); }
        SplineCurveResidency *GetResidency() { return &residency_; }

        /// Publishes a new immutable render version for an entity/mount generation.
        /// Stale mount/revision requests are rejected; failed candidate/resource
        /// preparation leaves the previously published version untouched.
        bool Publish(EntityID entity_id,
                     uint64_t mount_generation,
                     uint64_t revision,
                     const SplineLocalCacheSnapshot &local_snapshot,
                     const SplineBatchDrawSourceContract &source,
                     hgl::SharedPtr<SplineCandidateVersion> &out_version,
                     hgl::SharedPtr<SplineCandidateVersion> *out_previous = nullptr,
                     const char **out_reason = nullptr);

        bool Revoke(EntityID entity_id,
                    uint64_t expected_mount_generation,
                    hgl::SharedPtr<SplineCandidateVersion> &out_previous,
                    const char **out_reason = nullptr);

        hgl::SharedPtr<SplineCandidateVersion> FindCurrent(EntityID entity_id) const;
        bool GetPublishedRevision(EntityID entity_id,
                                  uint64_t &out_revision,
                                  uint64_t &out_mount_generation) const;

        bool ReleaseAll(bool proof_all);

    private:
        struct Record
        {
            hgl::SharedPtr<SplineCandidateVersion> current;
            uint64_t mount_generation = 0u;
            uint64_t published_revision = 0u;
        };

        hgl::render::vulkan::Device *device_ = nullptr;
        SplineCurveResidency residency_;
        hgl::UnorderedMap<EntityID, Record> records_;
    };
}

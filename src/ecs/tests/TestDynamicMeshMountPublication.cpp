#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/DynamicMeshComponent.h>
#include<hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene;

namespace
{
    int checks = 0;
    int failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"[DynamicMeshMount] FAIL: %s", what);
        }
        return ok;
    }

    DynamicMeshVertex Vertex(float x, float y, float z)
    {
        DynamicMeshVertex v{};
        v.position[0] = x;
        v.position[1] = y;
        v.position[2] = z;
        v.color[0] = 1.0f;
        v.color[1] = 1.0f;
        v.color[2] = 1.0f;
        v.color[3] = 1.0f;
        return v;
    }

    DynamicMeshStatus SetTriangle(DynamicMeshComponent *component)
    {
        const DynamicMeshVertex vertices[3] = { Vertex(0, 0, 0), Vertex(1, 0, 0), Vertex(0, 1, 0) };
        const uint32_t indices[3] = { 0u, 1u, 2u };
        return component->Set(vertices, 3u, indices, 3u);
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestDynamicMeshMountPublication"));
    GLogInfo(u8"=== sc-dpub: mounted DynamicMesh publication state ===");

    {
        ECSContext world("DynamicMeshMountPublicationCPU");
        DynamicMeshRenderPipeline pipeline(&world);

        Entity *entity = world.CreateEntity<Entity>("MountedDynamic");
        DynamicMeshComponent *component = entity ? entity->AddComponent<DynamicMeshComponent>() : nullptr;
        Check(component != nullptr, "component created");
        if (!component)
            return 1;

        Check(SetTriangle(component) == DynamicMeshStatus::Ok, "initial triangle accepted");
        const ComponentRow::Identity identity = component->GetIdentity(ComponentType::DynamicMesh);
        Check(identity.IsValid(), "mount identity valid");
        Check(pipeline.ObserveMountedComponent(identity), "mount observed");

        DynamicMeshMountStats st{};
        Check(pipeline.GetMountStats(identity, st)
              && st.exists && st.mounted && st.enabled && st.visible
              && st.requested_revision == 2u && st.published_revision == 0u
              && st.pending_build && !st.drawable
              && st.cpu_vertex_count == 3u && st.cpu_index_count == 3u,
              "initial input is pending without a published version");

        pipeline.RunBuild();
        Check(pipeline.GetMountStats(identity, st)
              && st.build_attempts == 1u
              && st.last_failure == DynamicMeshMountFailure::NoInitialVersion
              && !st.last_sync_ok && st.retry_waiting && st.pending_build
              && st.published_revision == 0u && !st.drawable,
              "first initialization failure reports NoInitialVersion");

        pipeline.RunBuild();
        Check(pipeline.GetMountStats(identity, st) && st.build_attempts == 1u,
              "retryable failure does not busy retry without a state change");

        pipeline.NotifyGeometryResourceStateChanged();
        Check(pipeline.GetMountStats(identity, st) && !st.retry_waiting,
              "resource state change releases retry gate");
        pipeline.RunBuild();
        Check(pipeline.GetMountStats(identity, st)
              && st.build_attempts == 2u
              && st.last_failure == DynamicMeshMountFailure::NoInitialVersion,
              "state change retries the latest request once");

        // Disabled retains authoring input, cancels work, and re-enabling rebuilds.
        component->enabled = false;
        Check(pipeline.ObserveMountedComponent(identity), "disabled mount observed");
        Check(pipeline.GetMountStats(identity, st)
              && !st.enabled && !st.pending_build && !st.drawable
              && st.requested_revision == 2u && st.cpu_vertex_count == 3u,
              "disable retains input and stops pending work");
        pipeline.RunBuild();
        Check(pipeline.GetMountStats(identity, st) && st.build_attempts == 2u,
              "disabled record is skipped by build");

        component->enabled = true;
        Check(pipeline.ObserveMountedComponent(identity), "re-enabled mount observed");
        Check(pipeline.GetMountStats(identity, st)
              && st.enabled && st.pending_build && st.requested_revision == 2u
              && st.cpu_vertex_count == 3u,
              "re-enable preserves request and marks rebuild");
        pipeline.RunBuild();
        Check(pipeline.GetMountStats(identity, st) && st.build_attempts == 3u,
              "re-enabled input attempts latest request");

        // Hidden pauses presentation only; it does not clear input or mark clear.
        Check(pipeline.SetMountVisible(identity, false), "mount hidden");
        Check(pipeline.GetMountStats(identity, st)
              && !st.visible && !st.drawable && st.pending_build
              && st.cpu_vertex_count == 3u,
              "hidden pauses presentation but keeps pending geometry");
        pipeline.RunBuild();
        Check(pipeline.GetMountStats(identity, st) && st.build_attempts == 3u,
              "hide neither triggers a retry nor clears retry gating");
        pipeline.NotifyGeometryResourceStateChanged();
        pipeline.RunBuild();
        Check(pipeline.GetMountStats(identity, st)
              && st.build_attempts == 4u && !st.visible && st.pending_build,
              "hidden pending geometry builds on resource state change");
        Check(pipeline.SetMountVisible(identity, true), "mount shown");
        Check(pipeline.GetMountStats(identity, st) && st.visible, "show keeps record");

        // Full 64-bit request revisions are stored and compared without truncation.
        component->requested_revision = 0x100000005ull;
        Check(pipeline.ObserveMountedComponent(identity), "large 64-bit revision observed");
        Check(pipeline.GetMountStats(identity, st)
              && st.requested_revision == 0x100000005ull && st.pending_build,
              "requested revision above 32 bits preserved");
        component->requested_revision = 0x100000007ull;
        Check(pipeline.ObserveMountedComponent(identity), "second large revision observed");
        Check(pipeline.GetMountStats(identity, st)
              && st.requested_revision == 0x100000007ull
              && st.last_attempt_revision == 0u && st.pending_build,
              "revision change is exact equality, not size ordering");

        // Wraparound from 0xFFFFFFFF preserves the full increment and skips zero.
        component->requested_revision = 0xFFFFFFFFull;
        Check(pipeline.ObserveMountedComponent(identity), "pre-wrap revision observed");
        Check(SetTriangle(component) == DynamicMeshStatus::Ok, "wrap Set increments revision");
        Check(component->requested_revision == 0x100000000ull, "component wraps into bit 32 without zero");
        Check(pipeline.ObserveMountedComponent(identity), "post-wrap revision observed");
        Check(pipeline.GetMountStats(identity, st)
              && st.requested_revision == 0x100000000ull && st.pending_build,
              "post-wrap 64-bit revision preserved on mount record");

        // Legal clear revokes immediately and publishes the empty revision.
        Check(component->Clear() == DynamicMeshStatus::Ok, "clear accepted");
        const uint64_t clear_revision = component->requested_revision;
        Check(pipeline.ObserveMountedComponent(identity), "clear observed");
        Check(pipeline.GetMountStats(identity, st)
              && st.requested_revision == clear_revision
              && st.published_revision == clear_revision
              && !st.pending_build && !st.drawable
              && st.cpu_vertex_count == 0u && st.cpu_index_count == 0u
              && st.last_sync_ok && st.last_failure == DynamicMeshMountFailure::None,
              "legal clear revokes and publishes the empty revision immediately");

        // Invalid authoring keeps prior data/status without scheduling a retry.
        const DynamicMeshVertex vertices[3] = { Vertex(0, 0, 0), Vertex(1, 0, 0), Vertex(0, 1, 0) };
        const uint32_t bad_indices[3] = { 0u, 1u, 9u };
        Check(component->Set(vertices, 3u, bad_indices, 3u) == DynamicMeshStatus::IndexOutOfRange,
              "invalid authoring rejected by component");
        Check(pipeline.ObserveMountedComponent(identity), "invalid authoring observed");
        Check(pipeline.GetMountStats(identity, st)
              && st.last_failure == DynamicMeshMountFailure::InvalidInput
              && st.last_status == DynamicMeshStatus::IndexOutOfRange
              && !st.last_sync_ok && !st.pending_build && !st.retry_waiting
              && st.requested_revision == clear_revision,
              "invalid input reported without changing the retained request");
        const uint64_t attempts_before = st.build_attempts;
        pipeline.RunBuild();
        Check(pipeline.GetMountStats(identity, st) && st.build_attempts == attempts_before,
              "invalid input is not retried");

        Check(SetTriangle(component) == DynamicMeshStatus::Ok, "valid input after failure");
        Check(pipeline.ObserveMountedComponent(identity), "valid recovery observed");
        Check(pipeline.GetMountStats(identity, st)
              && st.last_failure == DynamicMeshMountFailure::None
              && st.pending_build && st.requested_revision == component->requested_revision,
              "new valid request clears failure and becomes pending");

        // Old manual records are isolated from mount records and from raw IDs.
        const uint32_t manual_id = pipeline.CreateMesh("LegacyManual");
        DynamicMeshData manual_data;
        const uint32_t good_indices[3] = { 0u, 1u, 2u };
        Check(manual_id != 0u
              && manual_data.Set(vertices, 3u, good_indices, 3u) == DynamicMeshStatus::Ok
              && pipeline.Publish(manual_id, manual_data),
              "legacy manual record still works");
        DynamicMeshStats legacy{};
        Check(pipeline.GetStats(manual_id, legacy) && legacy.exists && legacy.revision == 1u,
              "legacy stats addressed only by manual ID");
        Check(!pipeline.GetStats(manual_id + 100000u, legacy),
              "unknown raw ID cannot address a mount record");
        Check(pipeline.RemoveMesh(manual_id), "legacy manual record removed by its own ID");
        Check(!pipeline.GetStats(static_cast<uint32_t>(identity.generation), legacy),
              "mount generation numeric value cannot address legacy records after removal");
        Check(pipeline.GetMountStats(identity, st) && st.exists && st.mounted,
              "removing manual ID does not touch mount records");

        // Same-entity immediate remount and old invalidation never touch the new mount.
        const ComponentRow::Identity old_identity = identity;
        entity->RemoveComponent<DynamicMeshComponent>();
        DynamicMeshComponent *replacement = entity->AddComponent<DynamicMeshComponent>();
        Check(replacement != nullptr, "remounted component exists");
        const ComponentRow::Identity new_identity = replacement ? replacement->GetIdentity(ComponentType::DynamicMesh)
                                                                : ComponentRow::Identity{};
        Check(new_identity.IsValid() && !(new_identity == old_identity), "remount has new identity");
        if (replacement)
            SetTriangle(replacement);
        Check(pipeline.ObserveMountedComponent(new_identity), "new mount observed");
        Check(pipeline.HandleComponentMountInvalidated(old_identity),
              "old mount invalidation matched its own record");
        DynamicMeshMountStats old_stats{}, new_stats{};
        Check(!pipeline.GetMountStats(old_identity, old_stats), "old identity record removed");
        Check(pipeline.GetMountStats(new_identity, new_stats)
              && new_stats.exists && new_stats.mounted && new_stats.pending_build,
              "new mount unaffected by stale invalidation");
        Check(!pipeline.HandleComponentMountInvalidated(old_identity),
              "stale invalidation is not re-claimed by a newer mount");

        // Identity validation failure removes the record automatically.
        entity->DetachAllComponents();
        Check(!pipeline.ObserveMountedComponent(new_identity), "unmounted identity not observed");
        Check(!pipeline.GetMountStats(new_identity, new_stats), "unmounted record removed");
    }

    if (failed == 0)
    {
        GLogInfo(u8"=== TestDynamicMeshMountPublication: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestDynamicMeshMountPublication: %d checks, %d failed ===", checks, failed);
    return 1;
}

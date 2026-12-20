#include<hgl/app/AppFramework.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/scene/impostor/ImpostorDemandCoordinator.h>
#include<hgl/scene/impostor/ImpostorBillboard.h>
#include<hgl/scene/impostor/ImpostorExport.h>
#include<hgl/scene/mesh/LoadStaticMesh.h>
#include<hgl/scene/mesh/StaticMesh.h>
#include<hgl/scene/asset/AssetSourceMount.h>
#include<hgl/scene/asset/GeometryAssetRegistry.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/utf.h>
#include<glm/gtc/matrix_transform.hpp>
#include<hgl/vk/VKTexture.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::scene;
using namespace hgl::scene::impostor;

namespace
{
    bool Check(const bool ok, const char *what)
    {
        if (!ok) GLogError("[ImpostorJobGPU] %s", what);
        return ok;
    }

    ImpostorGenerateSpec MakeFlightSpec(const ImpostorMaterialMode mode, const uint32_t views, const char *name)
    {
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = name;
        spec.mode = mode;
        spec.depth = ImpostorDepthEncoding::Unorm8;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = views;
        spec.width = 64u;
        spec.height = 64u;
        spec.light_direction[0] = 0.2f;
        spec.light_direction[1] = 0.7f;
        spec.light_direction[2] = 0.68f;
        spec.light_color[0] = 1.0f; spec.light_color[1] = 0.98f; spec.light_color[2] = 0.94f;
        spec.ambient_color[0] = 0.22f; spec.ambient_color[1] = 0.24f; spec.ambient_color[2] = 0.28f;
        return spec;
    }

    ImpostorJobRequest MakeRequest(const ImpostorGenerateSpec &spec, const uint32_t views_per_step = 1u)
    {
        ImpostorJobRequest request;
        request.spec = spec;
        request.model_uri = "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model";
        request.views_per_step = views_per_step;
        request.max_bytes = 64ull * 1024ull * 1024ull;
        return request;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorJobGPU"));
    AppFramework app(OS_TEXT("TestImpostorJobGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning("[ImpostorJobGPU] no Vulkan device; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    GraphicsContext *gc = app.GetECSContext() ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    ok = Check(gc != nullptr, "graphics context") && ok;

    if (ok)
    {
        ImpostorJobManager manager(gc);
        manager.SetBudget(128ull * 1024ull * 1024ull, 2u);

        const ImpostorGenerateSpec fixed_spec = MakeFlightSpec(ImpostorMaterialMode::FixedColor, 4u, "JobFixed");
        ImpostorJobRequest fixed_request = MakeRequest(fixed_spec, 1u);
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        const uint64_t job = manager.Submit(fixed_request, &reason);
        ok = Check(job != 0u && reason == ImpostorStatusReason::None, "submit fixed-color job") && ok;
        ImpostorJobInfo info;
        ok = Check(manager.GetJob(job, info), "query submitted job") && ok;
        ok = Check(info.status == ImpostorStatus::Queued && info.total_views == 4u && info.completed_views == 0u, "job starts queued") && ok;
        ok = Check(!info.has_snapshot && !manager.HasPublishedSnapshot("JobFixed"), "no early snapshot") && ok;

        ok = Check(manager.Step() == 1u, "step advances active job") && ok;
        ok = Check(manager.GetJob(job, info), "query capturing job") && ok;
        ok = Check(info.status == ImpostorStatus::Capturing && info.completed_views == 1u, "progress after first step") && ok;
        ok = Check(!info.has_snapshot && !manager.HasPublishedSnapshot("JobFixed"), "no partial snapshot") && ok;

        ok = Check(manager.Cancel(job), "cancel active job") && ok;
        ok = Check(manager.GetJob(job, info), "query cancelled job") && ok;
        ok = Check(info.status == ImpostorStatus::Cancelled && info.reason == ImpostorStatusReason::Cancelled, "cancelled state") && ok;
        ok = Check(!info.has_snapshot && !manager.HasPublishedSnapshot("JobFixed"), "cancel does not publish") && ok;
        ok = Check(manager.Step() == 0u && manager.ActiveJobCount() == 0u, "cancelled job inactive") && ok;
        ok = Check(!manager.Cancel(job), "cannot cancel terminal job") && ok;

        uint64_t retry_job = 0u;
        ImpostorStatusReason retry_reason = ImpostorStatusReason::None;
        ok = Check(manager.Retry(job, &retry_job, &retry_reason) && retry_job != 0u, "retry cancelled job") && ok;
        for (int i = 0; i < 4 && ok; ++i)
            ok = Check(manager.Step() == 1u, "step retry job") && ok;
        ok = Check(manager.GetJob(retry_job, info), "query ready retry job") && ok;
        ok = Check(info.status == ImpostorStatus::Ready && info.reason == ImpostorStatusReason::None
                && info.completed_views == 4u && info.has_snapshot, "ready after all views") && ok;
        ok = Check(manager.ActiveJobCount() == 0u && manager.ActiveEstimatedBytes() == 0u, "budget released after completion") && ok;

        SharedPtr<ImpostorSnapshot> snapshot = manager.GetPublishedSnapshot("JobFixed");
        ok = Check(snapshot && snapshot->IsValid(), "published snapshot valid") && ok;
        if (snapshot)
        {
            ok = Check(snapshot->job_id == retry_job && snapshot->layout.views.GetCount() == 4, "snapshot identity") && ok;
            ok = Check(snapshot->HasChannel(ImpostorChannel::ShadedColor)
                    && snapshot->HasChannel(ImpostorChannel::Depth)
                    && !snapshot->HasChannel(ImpostorChannel::BaseColor), "fixed snapshot channels") && ok;
            vk::Texture2DArray *shaded = snapshot->GetChannelTexture(ImpostorChannel::ShadedColor);
            vk::Texture2DArray *depth = snapshot->GetChannelTexture(ImpostorChannel::Depth);
            ok = Check(shaded && depth, "snapshot channel textures") && ok;
            if (shaded)
                ok = Check(shaded->GetWidth() == 64u && shaded->GetHeight() == 64u && shaded->GetLayer() == 4u
                        && shaded->GetFormat() == PF_RGBA8UN, "shaded array metadata") && ok;
            if (depth)
                ok = Check(depth->GetLayer() == 4u && depth->GetFormat() == PF_RGBA8UN, "depth array metadata") && ok;
            ok = Check(snapshot->GetTextureBytes() == 64ull * 64ull * 4ull * 4ull * 2ull, "snapshot texture byte accounting") && ok;
        }

        // Replacing a published snapshot keeps old held snapshot valid.
        ImpostorGenerateSpec lit_spec = fixed_spec;
        lit_spec.light_color[0] = 0.2f; lit_spec.light_color[1] = 0.4f; lit_spec.light_color[2] = 1.0f;
        ImpostorJobRequest lit_request = MakeRequest(lit_spec, 2u);
        const uint64_t replace_job = manager.Submit(lit_request, &reason);
        ok = Check(replace_job != 0u, "submit replacement job") && ok;
        ok = Check(manager.GetPublishedSnapshot("JobFixed") == snapshot, "old snapshot remains published while capturing") && ok;
        ok = Check(manager.Step() == 1u, "replacement step 1") && ok;
        ok = Check(manager.GetPublishedSnapshot("JobFixed") == snapshot, "old snapshot remains during in-flight") && ok;
        ok = Check(manager.Step() == 1u, "replacement step 2") && ok;
        SharedPtr<ImpostorSnapshot> replacement = manager.GetPublishedSnapshot("JobFixed");
        ok = Check(replacement && replacement->IsValid() && replacement->snapshot_id != snapshot->snapshot_id, "replacement published atomically") && ok;
        ok = Check(snapshot->IsValid() && snapshot->GetChannelTexture(ImpostorChannel::ShadedColor) != nullptr, "old snapshot remains usable") && ok;

        // PBR job and two concurrent duplicate jobs with bounded active count.
        manager.SetBudget(256ull * 1024ull * 1024ull, 2u);
        const ImpostorGenerateSpec pbr_spec = MakeFlightSpec(ImpostorMaterialMode::PBRSurface, 2u, "JobPbr");
        ImpostorJobRequest pbr_request = MakeRequest(pbr_spec, 1u);
        pbr_request.spec.width = 32u; pbr_request.spec.height = 32u;
        const uint64_t pbr_job = manager.Submit(pbr_request, &reason);
        ok = Check(pbr_job != 0u, "submit PBR job") && ok;
        ok = Check(manager.Step() == 1u, "PBR step 1") && ok;
        ok = Check(manager.GetJob(pbr_job, info) && info.completed_views == 1u && !info.has_snapshot, "PBR partial") && ok;
        ok = Check(manager.Step() == 1u, "PBR step 2") && ok;
        ok = Check(manager.GetJob(pbr_job, info) && info.status == ImpostorStatus::Ready && info.has_snapshot, "PBR ready") && ok;
        SharedPtr<ImpostorSnapshot> pbr_snap = manager.GetPublishedSnapshot("JobPbr");
        ok = Check(pbr_snap && pbr_snap->IsValid()
                && pbr_snap->HasChannel(ImpostorChannel::BaseColor)
                && pbr_snap->HasChannel(ImpostorChannel::Normal)
                && pbr_snap->HasChannel(ImpostorChannel::Material)
                && pbr_snap->HasChannel(ImpostorChannel::Emissive)
                && pbr_snap->HasChannel(ImpostorChannel::Depth), "PBR snapshot channels") && ok;

        // Duplicate requests with independent identities and bounded active jobs.
        manager.SetBudget(256ull * 1024ull * 1024ull, 2u);
        ImpostorGenerateSpec dup_spec = pbr_spec;
        dup_spec.name = "JobDup";
        ImpostorJobRequest dup_request = MakeRequest(dup_spec, 2u);
        dup_request.spec.width = 32u; dup_request.spec.height = 32u;
        const uint64_t dup_a = manager.Submit(dup_request, &reason);
        const uint64_t dup_b = manager.Submit(dup_request, &reason);
        ok = Check(dup_a != 0u && dup_b != 0u && dup_a != dup_b, "duplicate requests get distinct jobs") && ok;
        const uint64_t dup_c = manager.Submit(dup_request, &reason);
        ok = Check(dup_c == 0u && reason == ImpostorStatusReason::OutOfMemory, "active job budget enforced") && ok;
        ok = Check(manager.Step() == 2u, "step advances both duplicate jobs") && ok;
        ok = Check(manager.GetJob(dup_a, info) && info.status == ImpostorStatus::Ready && info.has_snapshot, "duplicate A ready") && ok;
        ok = Check(manager.GetJob(dup_b, info) && info.status == ImpostorStatus::Ready && info.has_snapshot, "duplicate B ready") && ok;
        SharedPtr<ImpostorSnapshot> dup_snap = manager.GetPublishedSnapshot("JobDup");
        ok = Check(dup_snap && dup_snap->IsValid(), "duplicate latest snapshot valid") && ok;

        // Request validation and failure diagnostics.
        ImpostorJobRequest zero_step = MakeRequest(fixed_spec, 0u);
        ok = Check(manager.Submit(zero_step, &reason) == 0u && reason == ImpostorStatusReason::InvalidSpec, "zero views_per_step rejected") && ok;
        ImpostorJobRequest too_big = MakeRequest(fixed_spec, 1u);
        too_big.max_bytes = 16u;
        ok = Check(manager.Submit(too_big, &reason) == 0u && reason == ImpostorStatusReason::OutOfMemory, "per-job memory budget enforced") && ok;

        ImpostorGenerateSpec missing_spec = fixed_spec;
        missing_spec.name = "JobMissing";
        ImpostorJobRequest missing_request = MakeRequest(missing_spec, 1u);
        missing_request.model_uri = "pack(res):NoSuchModel.model";
        const uint64_t missing_job = manager.Submit(missing_request, &reason);
        ok = Check(missing_job != 0u, "submit missing-model job") && ok;
        ok = Check(manager.Step() == 1u, "advance missing-model job") && ok;
        ok = Check(manager.GetJob(missing_job, info), "query failed job") && ok;
        ok = Check(info.status == ImpostorStatus::Failed && info.reason == ImpostorStatusReason::IoFailed
                && !info.has_snapshot && !manager.HasPublishedSnapshot("JobMissing"), "missing model fails without publish") && ok;

        // ReleaseJob / PruneFinishedJobs / UnpublishSnapshot must release finished entries cleanly.
        ok = Check(manager.ReleaseJob(missing_job) && !manager.GetJob(missing_job, info), "ReleaseJob removes finished job") && ok;
        ok = Check(manager.PruneFinishedJobs() >= 1u && !manager.GetJob(dup_a, info), "PruneFinishedJobs clears finished history") && ok;
        ok = Check(manager.HasPublishedSnapshot("JobDup") && manager.UnpublishSnapshot("JobDup") && !manager.HasPublishedSnapshot("JobDup"), "UnpublishSnapshot removes published entry") && ok;

        // Multi-proxy capture source without model_uri (Prefab / posed proxy composition).
        {
            OSString resolved = ToOSString("pack(res):FlightHelmet.ModelAsset/FlightHelmet.model");
            OSString physical;
            if (scene::ResolveAssetPhysicalPath(resolved, physical) && !physical.IsEmpty())
                resolved = physical;
            const OSString model_dir = filesystem::GetParentPath(resolved, false);
            scene::SelfContainedModelMaterials mats;
            ManagedArray<scene::PrimitiveAsset> prims;
            ManagedArray<scene::StaticMeshNode> mesh_nodes;
            ValueArray<int32_t> mesh_roots;
            scene::GeometryVertexFormat gvf{
                { graph::VertexSemantic::Position, VF_V3F },
                { graph::VertexSemantic::TexCoord, VF_V2HF },
                { graph::VertexSemantic::Normal, VF_V2UN8 },
            };
            const bool loaded = scene::BuildSelfContainedModelMaterials(*gc, resolved, mats)
                             && !mats.HasErrors()
                             && gc->GetGeometryAssetRegistry()
                             && mats.fallback
                             && scene::LoadModelAsPrimitiveAssets(gc->GetDevice(), gc->GetGeometryAssetRegistry(),
                                                                  gvf, mats.fallback, resolved, model_dir,
                                                                  prims, mesh_nodes, mesh_roots,
                                                                  mats.table.data(), static_cast<uint32_t>(mats.table.size()));
            ok = Check(loaded && prims.GetCount() > 0 && !mats.recipes.empty(), "load proxies source") && ok;
            if (loaded && prims.GetCount() > 0 && !mats.recipes.empty())
            {
                SharedPtr<ManagedArray<ImpostorCaptureProxy>> proxies(new ManagedArray<ImpostorCaptureProxy>());
                ImpostorCaptureProxy *p0 = proxies->Create();
                p0->geometry = prims[0]->GetGeometry();
                const int32_t m0 = prims[0]->GetMaterialIndex();
                p0->recipe = mats.recipes[(m0 >= 0 && static_cast<size_t>(m0) < mats.recipes.size()) ? m0 : 0];
                p0->world_matrix = glm::mat4(1.0f);

                ImpostorJobRequest proxy_req;
                proxy_req.spec = fixed_spec;
                proxy_req.spec.name = "JobProxySource";
                proxy_req.proxies = proxies;
                proxy_req.views_per_step = 4u;
                const uint64_t proxy_job = manager.Submit(proxy_req, &reason);
                ok = Check(proxy_job != 0u && manager.Step() >= 1u, "proxy job submit & step") && ok;
                SharedPtr<ImpostorSnapshot> proxy_snap = manager.GetPublishedSnapshot("JobProxySource");
                ok = Check(proxy_snap && proxy_snap->IsValid(), "proxy job published valid snapshot") && ok;
            }
        }

        // I22A: On-demand view scheduling, shared deduplication, multi-camera union, cancellation, and step budget.
        {
            ImpostorGenerateSpec od_spec = MakeFlightSpec(ImpostorMaterialMode::FixedColor, 8u, "JobOnDemand");
            od_spec.strategy = ImpostorGenerationStrategy::OnDemand;
            od_spec.source_version = 1u;
            ImpostorJobRequest od_req = MakeRequest(od_spec, 4u);

            const uint64_t od_a = manager.FindOrSubmitOnDemand(od_req, &reason);
            const uint64_t od_b = manager.FindOrSubmitOnDemand(od_req, &reason);
            ok = Check(od_a != 0u && od_a == od_b, "compatible on-demand requests share job") && ok;
            ImpostorJobRequest od_alias_req = od_req;
            od_alias_req.spec.name = "JobOnDemandAlias";
            const uint64_t od_alias = manager.FindOrSubmitOnDemand(od_alias_req, &reason);
            ok = Check(od_alias == od_a, "renaming publication alias keeps shared source job") && ok;

            manager.SetBudget(256ull * 1024ull * 1024ull, 4u);
            ImpostorGenerateSpec od_proxy_spec = od_spec;
            od_proxy_spec.name = "ProxyIdentity";
            ImpostorJobRequest px_a = od_req;
            px_a.spec = od_proxy_spec;
            px_a.proxies = SharedPtr<ManagedArray<ImpostorCaptureProxy>>(new ManagedArray<ImpostorCaptureProxy>());
            ImpostorCaptureProxy *pa = px_a.proxies->Create();
            pa->source_identity = "material-v1";
            ImpostorJobRequest px_b = px_a;
            px_b.spec.name = "ProxyIdentityChanged";
            px_b.proxies = SharedPtr<ManagedArray<ImpostorCaptureProxy>>(new ManagedArray<ImpostorCaptureProxy>());
            ImpostorCaptureProxy *pb = px_b.proxies->Create();
            pb->source_identity = "material-v2";
            const uint64_t px_a_id = manager.FindOrSubmitOnDemand(px_a, &reason);
            ImpostorJobRequest px_diff = px_a;
            px_diff.spec.name = "ProxyIdentityRecipeChanged";
            px_diff.proxies = SharedPtr<ManagedArray<ImpostorCaptureProxy>>(new ManagedArray<ImpostorCaptureProxy>());
            ImpostorCaptureProxy *pd = px_diff.proxies->Create();
            pd->source_identity = "material-v1";
            pd->recipe.render_state_overrides.has_alpha_cutoff = true;
            pd->recipe.render_state_overrides.alpha_cutoff = 0.25f;
            const uint64_t px_diff_id = manager.FindOrSubmitOnDemand(px_diff, &reason);
            ok = Check(px_a_id != 0u && px_diff_id != 0u && px_diff_id != px_a_id,
                       "same proxy handle and name with different render state never shares a job") && ok;
            manager.Cancel(px_diff_id);
            manager.ReleaseJob(px_diff_id);
            manager.Cancel(px_a_id);
            manager.ReleaseJob(px_a_id);
            const uint64_t px_b_id = manager.FindOrSubmitOnDemand(px_b, &reason);
            ok = Check(px_a_id != 0u && px_b_id != 0u && px_a_id != px_b_id,
                       "different proxy source identity never shares a job") && ok;
            manager.Cancel(px_b_id);
            manager.ReleaseJob(px_b_id);
            manager.SetBudget(256ull * 1024ull * 1024ull, 2u);

            ImpostorJobRequest od_v2 = od_req;
            od_v2.spec.source_version = 2u;
            od_v2.spec.name = "JobOnDemandV2";
            const uint64_t od_c = manager.FindOrSubmitOnDemand(od_v2, &reason);
            ok = Check(od_c != 0u && od_c != od_a, "different source_version does not share job") && ok;
            manager.Cancel(od_c);
            manager.ReleaseJob(od_c);

            // Step with no requested views must perform 0 captures.
            ok = Check(manager.Step() >= 1u, "on-demand init step") && ok;
            ok = Check(manager.GetJob(od_a, info) && info.ready_views == 0u && info.capture_invocations == 0u,
                       "no captures without demand") && ok;

            // Two forest instances at same orientation -> 1 deduplicated direction.
            ImpostorBillboardCamera cam1{};
            cam1.position = glm::vec3(10.0f, 0.0f, 0.0f);
            const glm::mat4 forest[2] = {
                glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, 0.0f)),
                glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 2.0f, 0.0f)),
            };
            const float weights[2] = { 1.0f, 2.0f };
            ok = Check(manager.RequestViewsForScene(od_a, &cam1, 1u, forest, weights, 2u, ImpostorOutsidePolicy::NearestEdge) == 1u,
                       "same-direction forest instances deduplicated to 1 view") && ok;
            ok = Check(manager.Step() >= 1u && manager.GetJob(od_a, info)
                    && info.ready_views == 1u && info.capture_invocations == 1u,
                       "on-demand captures only requested view") && ok;
            ok = Check(manager.GetViewState(od_a, 0u) == ImpostorViewState::Ready
                    && manager.GetViewState(od_a, 4u) == ImpostorViewState::Missing,
                       "unrequested views remain Missing") && ok;

            // Duplicate request does not re-capture.
            ok = Check(manager.RequestViewsForScene(od_a, &cam1, 1u, forest, weights, 2u, ImpostorOutsidePolicy::NearestEdge) == 0u,
                       "duplicate demand does not re-queue") && ok;
            ok = Check(manager.Step() >= 1u && manager.GetJob(od_a, info) && info.capture_invocations == 1u,
                       "duplicate demand performs 0 extra captures") && ok;

            // Opposite instance + second camera + global capture budget limit = 1 per step.
            ImpostorBillboardCamera cams[2] = { cam1, cam1 };
            cams[1].position = glm::vec3(-10.0f, 0.0f, 0.0f);
            const glm::mat4 rotated = glm::rotate(glm::mat4(1.0f), 1.5707963f, glm::vec3(0.0f, 0.0f, 1.0f));
            ok = Check(manager.RequestViewsForScene(od_a, cams, 2u, &rotated, nullptr, 1u, ImpostorOutsidePolicy::NearestEdge) >= 1u,
                       "multi-camera rotated instance queues new views") && ok;
            manager.SetMaxCapturesPerStep(1u);
            ok = Check(manager.Step() >= 1u && manager.GetJob(od_a, info) && info.capture_invocations == 2u,
                       "global capture limit per step enforced") && ok;
            manager.SetMaxCapturesPerStep(0u);
            const uint32_t cancelled = manager.CancelQueuedViews(od_a, nullptr, 0u);
            ok = Check(cancelled >= 1u && manager.GetJob(od_a, info) && info.capture_invocations == 2u,
                       "CancelQueuedViews drops stale queued views") && ok;

            // I22B: Partial-view publication, fallback policies, and honest preallocated byte accounting.
            SharedPtr<ImpostorSnapshot> partial_snap = manager.GetPublishedSnapshot("JobOnDemand");
            ok = Check(partial_snap && partial_snap->IsValid() && partial_snap->GetReadyViewCount() == 2u,
                       "partial on-demand snapshot published safely") && ok;
            ok = Check(manager.ActiveJobCount() == 0u
                    && manager.ResidentEstimatedBytes() >= partial_snap->GetTextureBytes(),
                       "idle partial cache releases active slot but remains charged as resident") && ok;
            const SharedPtr<ImpostorSnapshot> alias_snap = manager.GetPublishedSnapshot("JobOnDemandAlias");
            ok = Check(alias_snap == partial_snap, "shared alias resolves the same published snapshot") && ok;
            if (partial_snap)
            {
                const uint64_t expected_prealloc = 64ull * 64ull * 8ull * 4ull * 2ull;
                ok = Check(partial_snap->GetTextureBytes() == expected_prealloc,
                           "on-demand reports full preallocated texture bytes") && ok;

                ImpostorBillboardQuad quad;
                ImpostorStatusReason qreason = ImpostorStatusReason::None;
                ImpostorBillboardCamera ready_cam{};
                ready_cam.position = glm::vec3(10.0f, 0.0f, 0.0f);
                ok = Check(BuildImpostorBillboardQuad(*partial_snap, glm::mat4(1.0f), ready_cam,
                                                      ImpostorOutsidePolicy::NearestEdge,
                                                      ImpostorMissingViewPolicy::FallbackToModel, 0.0f,
                                                      quad, &qreason)
                        && quad.draw_billboard && quad.layer == 0u,
                           "ready view renders billboard") && ok;

                ImpostorBillboardCamera missing_cam{};
                missing_cam.position = glm::vec3(0.0f, -10.0f, 0.0f); // layer 6 (unready)
                ok = Check(BuildImpostorBillboardQuad(*partial_snap, glm::mat4(1.0f), missing_cam,
                                                      ImpostorOutsidePolicy::NearestEdge,
                                                      ImpostorMissingViewPolicy::FallbackToModel, 0.0f,
                                                      quad, &qreason)
                        && !quad.draw_billboard && qreason == ImpostorStatusReason::ResourceNotReady,
                           "missing view defaults to model fallback") && ok;

                ImpostorBillboardCamera near_cam{};
                near_cam.position = glm::vec3(10.0f, 8.0f, 0.0f); // ~38.7 deg from layer 0 -> selects layer 1 (45 deg, unready)
                ok = Check(BuildImpostorBillboardQuad(*partial_snap, glm::mat4(1.0f), near_cam,
                                                      ImpostorOutsidePolicy::NearestEdge,
                                                      ImpostorMissingViewPolicy::NearestReadyWithinAngle, 45.0f,
                                                      quad, &qreason)
                        && quad.draw_billboard && quad.layer == 0u,
                           "NearestReadyWithinAngle uses bounded nearest ready view") && ok;
                ok = Check(BuildImpostorBillboardQuad(*partial_snap, glm::mat4(1.0f), near_cam,
                                                      ImpostorOutsidePolicy::NearestEdge,
                                                      ImpostorMissingViewPolicy::NearestReadyWithinAngle, 10.0f,
                                                      quad, &qreason)
                        && !quad.draw_billboard && qreason == ImpostorStatusReason::ResourceNotReady,
                           "NearestReadyWithinAngle falls back outside max angle") && ok;

                // I22C: Partial snapshot export must explicitly fail instead of masquerading as complete.
                ImpostorExportOptions incomplete_exp;
                incomplete_exp.output_directory = OS_TEXT("build/TestImpostorIncompleteTmp");
                ImpostorExportResult incomplete_res;
                ok = Check(!ExportImpostorSnapshot(gc, *partial_snap, incomplete_exp, incomplete_res)
                        && incomplete_res.reason == ImpostorExportReason::InvalidInput,
                           "incomplete on-demand snapshot export rejected") && ok;

                const uint64_t prealloc = partial_snap->GetTextureBytes();
                ok = Check(manager.Cancel(od_a) && manager.ReleaseJob(od_a)
                        && manager.PruneFinishedJobs()
                        && manager.UnpublishSnapshot("JobOnDemand")
                        && manager.UnpublishSnapshot("JobOnDemandAlias")
                        && !manager.HasPublishedSnapshot("JobOnDemand"),
                           "release/reset on-demand cache ownership") && ok;
                ok = Check(manager.ActiveJobCount() == 0u
                        && manager.ResidentEstimatedBytes() >= prealloc,
                           "externally retained snapshot remains charged after cache/job release") && ok;
            }
        }

        // I33: incremental submit/poll advances two busy on-demand jobs fairly with a bounded in-flight cap.
        {
            ImpostorJobManager incremental(gc);
            incremental.SetBudget(128ull * 1024ull * 1024ull, 4u);
            incremental.SetMaxInFlightCaptures(1u);
            ImpostorGenerateSpec inc_spec = fixed_spec;
            inc_spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
            inc_spec.views.azimuth_count = 4u;
            inc_spec.views.elevation_count = 1u;
            inc_spec.width = 32u;
            inc_spec.height = 32u;
            inc_spec.strategy = ImpostorGenerationStrategy::OnDemand;
            inc_spec.name = "IncrementalA";
            ImpostorJobRequest inc_req = MakeRequest(inc_spec, 2u);
            const uint64_t inc_a = incremental.Submit(inc_req, &reason);
            inc_spec.name = "IncrementalB";
            inc_req.spec = inc_spec;
            const uint64_t inc_b = incremental.Submit(inc_req, &reason);
            ok = Check(inc_a != 0u && inc_b != 0u, "submit incremental on-demand jobs") && ok;
            ok = Check(incremental.RequestView(inc_a, 0u, 1.0f)
                    && incremental.RequestView(inc_a, 1u, 1.0f)
                    && incremental.RequestView(inc_b, 0u, 1.0f),
                       "queue incremental directions") && ok;
            uint32_t ticks = 0u;
            ImpostorJobInfo inc_info_a, inc_info_b;
            bool saw_pending_before_ready = false;
            while (ticks < 20000u && ok)
            {
                ++ticks;
                incremental.StepIncremental();
                ok = Check(incremental.GetInFlightCaptureCount() <= 1u,
                           "in-flight capture cap respected") && ok;
                if (incremental.GetInFlightCaptureCount() == 1u)
                {
                    incremental.GetJob(inc_a, inc_info_a);
                    if (inc_info_a.ready_views == 0u)
                        saw_pending_before_ready = true;
                }
                const bool done_a = incremental.GetJob(inc_a, inc_info_a) && inc_info_a.ready_views == 2u;
                const bool done_b = incremental.GetJob(inc_b, inc_info_b) && inc_info_b.ready_views == 1u;
                if (done_a && done_b)
                    break;
            }
            ok = Check(saw_pending_before_ready && ticks < 20000u
                    && inc_info_a.ready_views == 2u && inc_info_b.ready_views == 1u
                    && incremental.GetInFlightCaptureCount() == 0u,
                       "incremental captures complete with pending state and no starvation") && ok;
            incremental.Cancel(inc_a);
            incremental.Cancel(inc_b);
        }

        // G5: one context-level coordinator aggregates multiple ticket
        // subscriptions to the same shared source/job and pumps once per host epoch.
        {
            ImpostorDemandCoordinator *coordinator = gc->GetImpostorDemandCoordinator();
            ImpostorGenerateSpec coord_spec = MakeFlightSpec(ImpostorMaterialMode::FixedColor, 4u, "CoordDemand");
            coord_spec.strategy = ImpostorGenerationStrategy::OnDemand;
            ImpostorJobRequest coord_request = MakeRequest(coord_spec, 1u);
            ImpostorSharedSourceRequest coord_source{};
            coord_source.kind = ImpostorSharedSourceKind::AutoGenerate;
            coord_source.generate = coord_request;
            ImpostorSharedSourceReason source_reason = ImpostorSharedSourceReason::None;
            const uint64_t shared_a = coordinator->Subscribe(
                1u, 1001u, coord_source, 4u, &source_reason);
            const uint64_t shared_b = coordinator->Subscribe(
                1u, 1002u, coord_source, 4u, &source_reason);
            const uint64_t job_a = coordinator->FindSubscriptionJob(1u, 1001u);
            const uint64_t job_b = coordinator->FindSubscriptionJob(1u, 1002u);
            // G6 shadow feedback: light-direction producer joins the same
            // ticket registry/job union and consumes the same single work budget.
            const uint64_t shared_shadow = coordinator->Subscribe(
                2u, 3001u, coord_source, 4u, &source_reason);
            const uint64_t job_shadow = coordinator->FindSubscriptionJob(2u, 3001u);
            ok = Check(shared_a != 0u && shared_a == shared_b
                    && shared_a == shared_shadow
                    && job_a != 0u && job_a == job_b && job_a == job_shadow
                    && coordinator->GetSubscriptionCount() == 3u,
                       "G5/G6 color and shadow subscriptions share one registry source and context job") && ok;

            ImpostorSharedSourceReason duplicate_reason = ImpostorSharedSourceReason::InvalidOwner;
            const uint64_t duplicate_shared = coordinator->Subscribe(
                1u, 1001u, coord_source, 4u, &duplicate_reason);
            ImpostorSharedSourceRequest conflicting_source = coord_source;
            conflicting_source.generate.model_uri =
                "pack(res):FlightHelmet.ModelAsset/Other.model";
            ImpostorSharedSourceReason source_conflict_reason = ImpostorSharedSourceReason::None;
            const uint64_t source_conflict = coordinator->Subscribe(
                1u, 1001u, conflicting_source, 4u, &source_conflict_reason);
            ImpostorSharedSourceReason layer_conflict_reason = ImpostorSharedSourceReason::None;
            const uint64_t layer_conflict = coordinator->Subscribe(
                1u, 1001u, coord_source, 2u, &layer_conflict_reason);
            ok = Check(duplicate_shared == shared_a
                    && duplicate_reason == ImpostorSharedSourceReason::None
                    && source_conflict == 0u
                    && source_conflict_reason == ImpostorSharedSourceReason::SubscriptionConflict
                    && layer_conflict == 0u
                    && layer_conflict_reason == ImpostorSharedSourceReason::SubscriptionConflict
                    && coordinator->GetSubscriptionCount() == 3u,
                       "R9 duplicate ticket accepts only identical normalized source and layer count") && ok;

            uint32_t words[kImpostorDemandWordCount] = {};
            words[0] = (1u << 0u) | (1u << 1u);
            ok = Check(coordinator->SetSubscriptionDemand(1u, 1001u, words, 4u),
                       "G5 subscription A demand update") && ok;
            words[0] = (1u << 2u) | (1u << 3u);
            ok = Check(coordinator->SetSubscriptionDemand(1u, 1002u, words, 4u),
                       "G5 subscription B demand update") && ok;
            words[0] = (1u << 1u);
            ok = Check(coordinator->SetSubscriptionChannelDemand(
                    2u, 3001u, ImpostorFeedbackChannel::ShadowDirection, words, 4u),
                       "G6 shadow-direction demand uses the same ticket") && ok;
            const bool channel_conflict_rejected = !coordinator->SetSubscriptionChannelDemand(
                1u, 1001u, ImpostorFeedbackChannel::ShadowDirection, words, 4u);
            ok = Check(coordinator->GetMaxCapturesPerStep() == 1u
                    && channel_conflict_rejected,
                       "R5 coordinator has non-zero default work budget and immutable ticket channel") && ok;
            ok = Check(coordinator->PumpImpostorFrame(1u)
                    && coordinator->GetLastPumpedEpoch() == 1u
                    && coordinator->GetLastRequestedViewCount() == 4u
                    && coordinator->GetLastUnionMissingCount() == 4u
                    && coordinator->GetLastShadowFeedbackSubscriptionCount() == 1u
                    && coordinator->GetLastAdvancedWork() == 1u,
                       "G5/G6 host epoch aggregates color+shadow union and one bounded work budget") && ok;
            ok = Check(!coordinator->PumpImpostorFrame(1u)
                    && coordinator->GetLastRequestedViewCount() == 0u
                    && coordinator->GetLastAdvancedWork() == 0u,
                       "G5 same host epoch is idempotent") && ok;

            ImpostorJobInfo coord_info{};
            bool coord_ready = false;
            bool budget_bounded = true;
            for (uint64_t epoch = 2u; epoch < 20000u && !coord_ready; ++epoch)
            {
                coordinator->PumpImpostorFrame(epoch);
                if (coordinator->GetLastAdvancedWork() > coordinator->GetMaxCapturesPerStep())
                    budget_bounded = false;
                coord_ready = coordinator->GetJobManager().GetJob(job_a, coord_info)
                    && coord_info.status == ImpostorStatus::Ready
                    && coord_info.ready_views == 4u;
            }
            ok = Check(budget_bounded, "R5 every pumped epoch stays within configured work budget") && ok;
            SharedPtr<ImpostorSnapshot> coord_snapshot =
                coordinator->GetSourceRegistry().AcquireSnapshot(shared_a);
            ok = Check(coord_ready && coord_info.has_snapshot
                    && coord_snapshot && coord_snapshot->IsValid()
                    && coord_snapshot->job_id == job_a,
                       "G5 pumped job publishes snapshot through shared source registry") && ok;
            ok = Check(coordinator->Unsubscribe(1u, 1001u)
                    && coordinator->GetSubscriptionCount() == 2u
                    && coordinator->FindSubscriptionJob(1u, 1001u) == 0u
                    && coordinator->FindSubscriptionJob(1u, 1002u) == job_b
                    && coordinator->FindSubscriptionJob(2u, 3001u) == job_shadow,
                       "G5 removing one ticket keeps sibling and shadow subscriptions alive") && ok;
            ok = Check(coordinator->Unsubscribe(1u, 1002u)
                    && coordinator->Unsubscribe(2u, 3001u)
                    && coordinator->GetSubscriptionCount() == 0u
                    && !coordinator->ClearSubscriptionDemand(1u, 1002u)
                    && !coordinator->ClearSubscriptionDemand(2u, 3001u),
                       "G5/G6 removing last tickets cancels only their queued demand") && ok;
            ok = Check(!coordinator->SetSubscriptionDemand(1u, 9999u, words, 4u),
                       "G5 unknown subscription demand rejected") && ok;

            // R6 context feedback ledger: one 16 x 320 B quota per host frame,
            // fair across producers, independent across contexts/ledgers.
            {
                ImpostorFeedbackLedger &ledger = coordinator->GetFeedbackLedger();
                ledger.Clear();
                const bool reg = ledger.RegisterProducer(11u, 201u)
                    && ledger.RegisterProducer(22u, 202u);
                ledger.BeginHostFrame(9001u);
                const uint32_t stale = ledger.Reserve(8999u, 11u, 201u, 1u);
                const bool stale_rejected_without_reset = stale == 0u
                    && ledger.GetHostFrameToken() == 9001u
                    && ledger.GetUsedPackets() == 0u;
                const uint32_t g1 = ledger.Reserve(9001u, 11u, 201u, 16u);
                const uint32_t g2 = ledger.Reserve(9001u, 22u, 202u, 16u);
                ledger.BeginHostFrame(9001u);
                const bool idempotent = ledger.GetUsedPackets() == 16u;
                ledger.BeginHostFrame(9002u);
                const uint32_t n1 = ledger.Reserve(9002u, 11u, 201u, 16u);
                const uint32_t n2 = ledger.Reserve(9002u, 22u, 202u, 16u);
                ledger.UnregisterProducer(22u, 202u);
                ledger.BeginHostFrame(9003u);
                const uint32_t solo = ledger.Reserve(9003u, 11u, 201u, 16u);
                const uint32_t solo_bytes = ledger.GetUsedBytes();
                ledger.UnregisterProducer(11u, 201u);
                ledger.BeginHostFrame(9004u);
                const uint32_t denied = ledger.Reserve(9004u, 11u, 201u, 1u);
                ImpostorFeedbackLedger second;
                const bool second_reg = second.RegisterProducer(11u, 201u);
                second.BeginHostFrame(9001u);
                const uint32_t second_grant = second.Reserve(9001u, 11u, 201u, 16u);
                GLogInfo("[ImpostorJobGPU] r6 ledger stale=%u g1=%u g2=%u used=%u bytes=%u bp=%llu denied=%llu next=%u/%u solo=%u second=%u",
                         stale, g1, g2, ledger.GetUsedPackets(), ledger.GetUsedBytes(),
                         (unsigned long long)ledger.GetBackpressureCount(),
                         (unsigned long long)ledger.GetDeniedPackets(),
                         n1, n2, solo, second_grant);
                ok = Check(reg && stale_rejected_without_reset
                        && g1 == 8u && g2 == 8u && idempotent
                        && n1 == 8u && n2 == 8u && solo == 16u && solo_bytes == 5120u
                        && denied == 0u && second_reg && second_grant == 16u,
                           "R6 feedback ledger enforces shared 16-packet quota and fair rotation") && ok;
                second.Clear();
                ledger.Clear();

                // R10: unregistering a producer must not refund budget already
                // granted in the same host frame.
                {
                    ImpostorFeedbackLedger no_refund;
                    const bool no_refund_reg = no_refund.RegisterProducer(11u, 201u)
                        && no_refund.RegisterProducer(22u, 202u);
                    no_refund.BeginHostFrame(9101u);
                    const uint32_t a_grant = no_refund.Reserve(9101u, 11u, 201u, 16u);
                    const uint32_t b_grant = no_refund.Reserve(9101u, 22u, 202u, 16u);
                    const bool unregistered = no_refund.UnregisterProducer(22u, 202u);
                    const bool used_retained = no_refund.GetUsedPackets() == 16u
                        && no_refund.GetUsedBytes() == 5120u;
                    const bool reregistered = no_refund.RegisterProducer(22u, 202u)
                        && no_refund.RegisterProducer(33u, 203u);
                    const uint32_t b_again = no_refund.Reserve(9101u, 22u, 202u, 16u);
                    const uint32_t c_grant = no_refund.Reserve(9101u, 33u, 203u, 16u);
                    GLogInfo("[ImpostorJobGPU] r10 no_refund a=%u b=%u used=%u a_again=%u c=%u",
                             a_grant, b_grant, no_refund.GetUsedPackets(), b_again, c_grant);
                    ok = Check(no_refund_reg && a_grant == 8u && b_grant == 8u
                            && unregistered && used_retained && reregistered
                            && b_again == 0u && c_grant == 0u
                            && no_refund.GetUsedPackets() == 16u,
                               "R10 unregister keeps granted frame budget charged") && ok;
                    no_refund.Clear();
                }

                const uint64_t host_token_a = gc->BeginImpostorHostFrame();
                const bool host_token_a_synced = host_token_a != 0u
                    && gc->GetImpostorHostFrameToken() == host_token_a
                    && coordinator->GetFeedbackLedger().GetHostFrameToken() == host_token_a;
                const uint64_t host_token_b = gc->BeginImpostorHostFrame();
                const bool host_token_b_synced = host_token_b != 0u
                    && host_token_b != host_token_a
                    && gc->GetImpostorHostFrameToken() == host_token_b
                    && coordinator->GetFeedbackLedger().GetHostFrameToken() == host_token_b;
                ok = Check(host_token_a_synced && host_token_b_synced,
                           "R8 GraphicsContext host frame token advances once and syncs coordinator ledger") && ok;
                ledger.Clear();
            }

            // R3 lifecycle: producer stop is non-blocking and rejects new
            // subscriptions/pumps; release clears registry-held references while
            // an external snapshot holder stays valid.
            SharedPtr<ImpostorSnapshot> external_hold = coord_snapshot;
            coordinator->StopProducers();
            ok = Check(coordinator->IsShutdown()
                    && !coordinator->SetSubscriptionDemand(1u, 1002u, words, 4u)
                    && !coordinator->PumpImpostorFrame(777u)
                    && coordinator->Subscribe(1u, 1003u, coord_source, 4u, &source_reason) == 0u
                    && coordinator->GetSubscriptionCount() == 0u
                    && external_hold && external_hold->IsValid(),
                       "R3 stop stops producers without invalidating external snapshot hold") && ok;
            coordinator->ReleaseAfterGpuQuiesce();
            ok = Check(!coordinator->GetSourceRegistry().AcquireSnapshot(shared_a)
                    && coordinator->GetSourceRegistry().GetSourceCount() == 0u
                    && external_hold && external_hold->IsValid(),
                       "R3 release clears registry references after GPU quiesce") && ok;
        }

        // Manager scope destruction with active work must not publish or leave dangling resources.
        {
            ImpostorJobManager scoped(gc);
            ImpostorGenerateSpec live_spec = fixed_spec;
            live_spec.name = "JobShutdown";
            ImpostorJobRequest live_request = MakeRequest(live_spec, 1u);
            const uint64_t live_job = scoped.Submit(live_request, &reason);
            ok = Check(live_job != 0u && scoped.Step() == 1u, "scoped job active") && ok;
            ok = Check(scoped.ActiveJobCount() == 1u, "scoped job still active") && ok;
        }
    }

    ok = Check(app.Close().IsTerminalSuccess(), "application close") && ok;
    GLogInfo(u8"[ImpostorJobGPU] %s", ok ? u8"PASSED" : u8"FAILED");
    return ok ? 0 : 1;
}

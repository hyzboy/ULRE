#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>
#include<hgl/core/ProfileFrameStore.h>
#include<hgl/core/ProfilePolicy.h>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::world;
using namespace hgl::render::vulkan;
namespace hp = hgl::profile;

namespace hgl::ecs
{
    struct DynamicMeshTestAccess
    {
        static bool SetVersionUseModeForTesting(DynamicMeshRenderPipeline &pipeline,
                                                const DynamicMeshRenderPipeline::VersionUseMode mode)
        {
            return pipeline.SetVersionUseModeForTesting(mode);
        }
    };
}

namespace
{
    int g_failed = 0;
    bool Check(bool ok, const char *what)
    {
        if (!ok) { ++g_failed; GLogError(u8"[F7Fixture] %s", what); }
        return ok;
    }

    DynamicMeshVertex Vertex(float x, float y, float z, float r, float g, float b)
    {
        DynamicMeshVertex v{};
        v.position[0] = x; v.position[1] = y; v.position[2] = z;
        v.color[0] = r; v.color[1] = g; v.color[2] = b; v.color[3] = 1.0f;
        return v;
    }
}

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(OS_TEXT("TestProfileF7Fixture"));
    hp::ProfilePolicy fixture_policy;
    fixture_policy.level = hp::ProfileLevel::Detailed;
    fixture_policy.budget.max_cpu_spans_per_frame = 4096;
    fixture_policy.budget.max_gpu_spans_per_frame = 256;
    fixture_policy.budget.max_values_per_frame = 4096;
    fixture_policy.budget.max_pending_frames = 4;
    fixture_policy.budget.max_history_frames = 16;
    if (hp::ProfileControl::IsCompiled())
        hp::ProfileControl::SetPolicy(fixture_policy);
    const bool use_composite = argc > 1 && AnsiString(argv[1]) == "composite";
    const AnsiString workload = argc > 2 ? AnsiString(argv[2]) : AnsiString();
    const bool stable_workload = workload == "stable";
    const bool rebuild_workload = workload == "rebuild";
    const bool reuse_workload = workload == "reuse";
    const bool flight_workload = workload == "flight";
    AppFramework app(OS_TEXT("TestProfileF7Fixture"));
    if (!app.Init(128, 128))
        return app.IsInitEnvironmentUnavailable() ? 77 : 1;

    bool ok = true;
    GraphicsContext *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
    OffscreenWorldDesc desc;
    desc.width = 128; desc.height = 128;
    desc.name = "F7Fixture"; desc.resource_prefix = "F7Fixture"; desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    ECSContext *world = host ? host->GetWorld() : nullptr;
    IRenderTarget *target = host ? host->GetRenderTarget() : nullptr;
    ok = Check(world && target, "offscreen world") && ok;

    DynamicMeshRenderPipeline *pipeline = nullptr;
    CameraComponent *camera = nullptr;
    TargetPassRequest req{};
    if (ok)
    {
        EnsureCoreEcsSystems(world, target);
        Entity *ce = world->CreateEntity<Entity>("F7Camera");
        camera = ce ? world->GetOrCreateCamera(ce) : nullptr;
        pipeline = dynamic_cast<DynamicMeshRenderPipeline *>(
            world->PipelineRegistry().Get(DynamicMeshRenderPipeline::kName));
        ok = Check(camera && pipeline, "camera and dynamic pipeline") && ok;
    }

    if (ok)
    {
        camera->control_mode = CameraControlMode::Free;
        camera->custom_matrices = true;
        camera->position = math::Vector3f(0.0f, 12.0f, 0.0f);
        camera->forward = math::Vector3f(0.0f, -1.0f, 0.0f);
        camera->right = math::Vector3f(-1.0f, 0.0f, 0.0f);
        camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->is_main_camera = true;
        camera->viewport_info = target->GetViewportInfo();
        camera->custom_view = math::LookAtMatrix(camera->position, math::Vector3f(0.0f, 0.0f, 0.0f),
                                                 camera->world_up);
        camera->custom_projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);
        req.target = target; req.camera = camera; req.delta_time = 0.016f;
        req.use_target_clear = false; req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
    }

    const DynamicMeshVertex tri[3] = {
        Vertex(-1.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
        Vertex( 1.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
        Vertex( 0.0f, 0.0f,  1.0f, 1.0f, 0.0f, 0.0f),
    };
    const uint32_t idx[3] = {0u, 1u, 2u};
    DynamicMeshPart part{};
    part.vertices = tri; part.vertex_count = 3u; part.indices = idx; part.index_count = 3u;

    if (ok)
    {
        const auto mode = use_composite
            ? DynamicMeshRenderPipeline::VersionUseMode::Composite
            : DynamicMeshRenderPipeline::VersionUseMode::PerItem;
        ok = Check(DynamicMeshTestAccess::SetVersionUseModeForTesting(*pipeline, mode),
                   "select fixture mode before initialization") && ok;
        const uint32_t mesh = pipeline->CreateMesh(use_composite ? "F7Composite" : "F7PerItem");
        ok = Check(mesh != 0u, "create fixture mesh") && ok;
        DynamicMeshPart five[5]{};
        for (uint32_t i = 0u; i < 5u; ++i)
            five[i] = part;
        ok = Check(pipeline->PublishMerged(mesh, five, 5u), "merge five parts") && ok;
        ok = Check(world->RenderTo(req), "render fixture frame") && ok;
        DynamicMeshStats stats{};
        ok = Check(pipeline->GetStats(mesh, stats) && stats.active && stats.drawable &&
                   stats.last_sync_ok && stats.draw_index_count == 15u,
                   "fixture renders published merged mesh") && ok;
        if (use_composite)
            ok = Check(stats.dirty == false, "composite fixture converged") && ok;

        if (hp::ProfileControl::IsCompiled())
        {
            const hp::ProfileFrameStore &store = world->Runner().GetProfileFrameStore();
            hp::FrameSnapshot snapshot{};
            const bool have_frame = store.HistoryCount() > 0 &&
                store.GetHistorySnapshot(store.HistoryCount() - 1, snapshot);
            const bool cpu_published = snapshot.source_status[static_cast<uint32>(hp::ProfileSource::Cpu)].state ==
                                       hp::SampleState::Complete &&
                snapshot.source_data[static_cast<uint32>(hp::ProfileSource::Cpu)].spans.GetCount() > 0;
            const hp::SampleState gpu_state =
                snapshot.source_status[static_cast<uint32>(hp::ProfileSource::Gpu)].state;
            const hp::SampleState resource_state =
                snapshot.source_status[static_cast<uint32>(hp::ProfileSource::Resource)].state;
            ok = Check(have_frame && snapshot.key.IsValid() && cpu_published &&
                       gpu_state != hp::SampleState::NotExecuted &&
                       resource_state == hp::SampleState::Complete,
                       "managed frame publishes CPU, GPU and resource sources under one key") && ok;
        }

        if (ok && (stable_workload || rebuild_workload || reuse_workload || flight_workload))
        {
            uint32_t stable_meshes[16]{};
            for (uint32_t m = 0u; m < 16u; ++m)
            {
                ValueArray<DynamicMeshVertex> verts;
                ValueArray<uint32_t> inds;
                verts.Reserve(3072);
                inds.Reserve(3072);
                for (uint32_t t = 0u; t < 1024u; ++t)
                {
                    const uint32_t base = verts.GetCount();
                    const float dx = static_cast<float>(t % 8u) * 0.01f;
                    verts.Add(Vertex(-1.0f + dx, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f));
                    verts.Add(Vertex( 1.0f + dx, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f));
                    verts.Add(Vertex( dx,        0.0f,  1.0f, 1.0f, 0.0f, 0.0f));
                    inds.Add(base); inds.Add(base + 1u); inds.Add(base + 2u);
                }
                DynamicMeshPart big{};
                big.vertices = verts.GetData(); big.vertex_count = 3072u;
                big.indices = inds.GetData(); big.index_count = 3072u;
                stable_meshes[m] = pipeline->CreateMesh("F7Stable");
                ok = Check(stable_meshes[m] != 0u &&
                           pipeline->PublishMerged(stable_meshes[m], &big, 1u),
                           "stable workload publishes 3072-index mesh") && ok;
            }
            ValueArray<DynamicMeshVertex> rebuild_verts;
            ValueArray<uint32_t> rebuild_inds;
            rebuild_verts.Reserve(3072);
            rebuild_inds.Reserve(3072);
            for (uint32_t t = 0u; t < 1024u; ++t)
            {
                const uint32_t base = rebuild_verts.GetCount();
                const float dx = static_cast<float>(t % 8u) * 0.01f + 0.005f;
                rebuild_verts.Add(Vertex(-1.0f + dx, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f));
                rebuild_verts.Add(Vertex( 1.0f + dx, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f));
                rebuild_verts.Add(Vertex( dx,        0.0f,  1.0f, 0.0f, 1.0f, 0.0f));
                rebuild_inds.Add(base); rebuild_inds.Add(base + 1u); rebuild_inds.Add(base + 2u);
            }
            DynamicMeshPart rebuilt_part{};
            rebuilt_part.vertices = rebuild_verts.GetData(); rebuilt_part.vertex_count = 3072u;
            rebuilt_part.indices = rebuild_inds.GetData(); rebuilt_part.index_count = 3072u;

            const uint32_t workload_frames = rebuild_workload ? 16u : reuse_workload ? 32u : 6u;
            uint32_t reuse_creations_before = 0u;
            if (reuse_workload)
            {
                DynamicMeshPipelineStats before{};
                pipeline->GetPipelineStats(before);
                reuse_creations_before = static_cast<uint32_t>(before.version_buffer_creations);
            }
            for (uint32_t f = 0u; f < workload_frames && ok; ++f)
            {
                if (rebuild_workload)
                {
                    const uint32_t mesh_index = f % 16u;
                    ok = Check(pipeline->PublishMerged(stable_meshes[mesh_index], &rebuilt_part, 1u),
                               "rebuild workload republishes rotated mesh") && ok;
                }
                else if (reuse_workload)
                {
                    ok = Check(pipeline->PublishMerged(stable_meshes[0], &rebuilt_part, 1u),
                               "reuse workload republishes fixed mesh slot") && ok;
                }
                else if (flight_workload)
                {
                    req.wait_for_fence = false;
                    if (f == 1u)
                        ok = Check(pipeline->PublishMerged(stable_meshes[0], &rebuilt_part, 1u),
                                   "flight workload replaces one mesh") && ok;
                    else if (f == 2u)
                        ok = Check(pipeline->RemoveMesh(stable_meshes[1]),
                                   "flight workload removes one mesh") && ok;
                }
                ok = Check(world->RenderTo(req), "load workload render") && ok;
                if (flight_workload)
                {
                    if (f < 2u)
                    {
                        for (uint32_t m = 0u; m < 16u && ok; ++m)
                        {
                            DynamicMeshStats s{};
                            ok = Check(pipeline->GetStats(stable_meshes[m], s) && s.active &&
                                       s.drawable && s.last_sync_ok && s.draw_index_count == 3072u &&
                                       s.revision == 1u,
                                       "flight workload mesh remains valid") && ok;
                        }
                    }
                    continue;
                }
                for (uint32_t m = 0u; m < 16u && ok; ++m)
                {
                    DynamicMeshStats s{};
                    const uint32_t expected_revision =
                        (rebuild_workload && m <= (f % 16u)) ? 2u + (f >= 16u ? f / 16u : 0u) :
                        (reuse_workload && m == 0u) ? 2u + f : 1u;
                    ok = Check(pipeline->GetStats(stable_meshes[m], s) &&
                               s.active && s.drawable && s.last_sync_ok &&
                               s.draw_index_count == 3072u &&
                               s.revision == expected_revision,
                               "load workload mesh converged with expected revision") && ok;
                }
            }
            if (flight_workload && ok)
            {
                target->WaitFence();
                req.wait_for_fence = true;
                ok = Check(world->RenderTo(req), "flight workload drain render") && ok;
                DynamicMeshStats replaced{};
                DynamicMeshStats removed{};
                const bool replaced_ok = pipeline->GetStats(stable_meshes[0], replaced) &&
                                         replaced.active && replaced.drawable && replaced.revision == 2u;
                const bool removed_ok = !pipeline->GetStats(stable_meshes[1], removed) || !removed.active;
                ok = Check(replaced_ok && removed_ok, "flight replacement and removal converge") && ok;
            }
            if (reuse_workload && ok)
            {
                target->WaitFence();
                DynamicMeshPipelineStats after{};
                pipeline->GetPipelineStats(after);
                ok = Check(after.pooled_buffers > 0u &&
                           after.version_buffer_creations <= reuse_creations_before + 1u,
                           "reuse workload recycles pooled buffers without growing creations") && ok;
            }
        }
    }

    if (ok && pipeline && world && target)
    {
        pipeline->Shutdown();
        for (uint32_t retry = 0u; retry < 8u && pipeline->IsShutdownDeferred(); ++retry)
        {
            req.wait_for_fence = true;
            world->RenderTo(req);
            pipeline->Shutdown();
        }
        ok = Check(!pipeline->IsShutdownDeferred(), "fixture pipeline shutdown converges") && ok;
    }

    AnsiString reason = "f7-fixture";
    if (host)
        host->DestroyDependents(reason);
    app.Close();
    if (g_failed != 0)
        return 1;
    GLogInfo(u8"[F7Fixture] per-item and composite bounded smoke passed");
    return ok ? 0 : 1;
}

#include<hgl/app/AppFramework.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/vk/VKRenderTarget.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::world;
using namespace hgl::vk;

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
    const bool use_composite = argc > 1 && AnsiString(argv[1]) == "composite";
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
    }

    AnsiString reason = "f7-fixture";
    host->DestroyDependents(reason);
    app.Close();
    if (g_failed != 0)
        return 1;
    GLogInfo(u8"[F7Fixture] per-item and composite bounded smoke passed");
    return ok ? 0 : 1;
}

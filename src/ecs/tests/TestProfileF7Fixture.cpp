#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/DynamicMeshComponent.h>
#include<hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/color/ColorDecode.h>
#include<hgl/color/ColorUtils.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>
#include<hgl/core/ProfileFrameStore.h>
#include<hgl/core/ProfilePolicy.h>
#include<cstring>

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

        static auto MountCurrentVersion(DynamicMeshRenderPipeline &pipeline,
                                        const ComponentRow::Identity &identity)
        {
            auto *record = pipeline.FindMountRecord(identity);
            return record ? record->current : nullptr;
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

    struct PixelStats
    {
        uint32_t dominant_red = 0u;
        uint32_t dominant_green = 0u;
    };

    bool DecodeRgb(const TextureReadbackInfo &info, const uint8_t *p, uint8_t rgb[3])
    {
        Color4f color;
        if (info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            uint32_t v = 0u;
            memcpy(&v, p, sizeof(v));
            color = DecodeUNormA2B10G10R10(v);
        }
        else if (info.format == VK_FORMAT_R8G8B8A8_UNORM || info.format == VK_FORMAT_R8G8B8A8_SRGB)
            color = DecodeUNormRGBA8(p);
        else if (info.format == VK_FORMAT_B8G8R8A8_UNORM || info.format == VK_FORMAT_B8G8R8A8_SRGB)
            color = DecodeUNormBGRA8(p);
        else
            return false;

        rgb[0] = ColorUNorm8(color.r);
        rgb[1] = ColorUNorm8(color.g);
        rgb[2] = ColorUNorm8(color.b);
        return true;
    }

    bool ScanPixels(IRenderTarget *target, PixelStats &out)
    {
        out = PixelStats{};
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info{};
        if (!ReadbackColorTarget(target, pixels, 0u, &info)
            || !info.valid || info.width != 128u || info.height != 128u || info.pixel_size < 3u
            || pixels.GetCount() < info.row_pitch * info.height)
            return false;

        const uint8_t *data = pixels.GetData();
        for (uint32_t y = 0u; y < info.height; ++y)
        {
            const uint8_t *row = data + static_cast<size_t>(y) * info.row_pitch;
            for (uint32_t x = 0u; x < info.width; ++x)
            {
                uint8_t rgb[3]{};
                if (!DecodeRgb(info, row + static_cast<size_t>(x) * info.pixel_size, rgb))
                    return false;
                const int r = rgb[0], g = rgb[1], b = rgb[2];
                if (r <= 8 && g <= 8 && b <= 8)
                    continue;
                if (r > g + 24 && r > b + 24)
                    ++out.dominant_red;
                if (g > r + 24 && g > b + 24)
                    ++out.dominant_green;
            }
        }
        return true;
    }

    DynamicMeshComponent *MountComponent(ECSContext *world, DynamicMeshRenderPipeline *pipeline,
                                         Entity *&out_entity, const AnsiString &name,
                                         const DynamicMeshPart *parts, const uint32_t part_count,
                                         ComponentRow::Identity &out_identity)
    {
        out_entity = world ? world->CreateEntity<Entity>(name) : nullptr;
        DynamicMeshComponent *component = out_entity
            ? out_entity->AddComponent<DynamicMeshComponent>() : nullptr;
        if (!component || component->Merge(parts, part_count) != DynamicMeshStatus::Ok)
            return nullptr;
        out_identity = component->GetIdentity(ComponentType::DynamicMesh);
        if (!pipeline || !pipeline->ObserveMountedComponent(out_identity))
            return nullptr;
        return component;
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
        ok = Check(EnsureSystemGroupSystems(world, SystemGroupID::DynamicMesh, target),
                   "dynamic mesh group install") && ok;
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
        const auto other_mode = use_composite
            ? DynamicMeshRenderPipeline::VersionUseMode::PerItem
            : DynamicMeshRenderPipeline::VersionUseMode::Composite;
        ok = Check(pipeline->GetVersionUseMode() == DynamicMeshRenderPipeline::VersionUseMode::PerItem
                   && !DynamicMeshRenderPipeline::IsVersionUseModeAvailable(
                          DynamicMeshRenderPipeline::VersionUseMode::Composite)
                   && !pipeline->SetVersionUseMode(DynamicMeshRenderPipeline::VersionUseMode::Composite),
                   "production entry remains isolated to PerItem") && ok;
        ok = Check(DynamicMeshTestAccess::SetVersionUseModeForTesting(*pipeline, mode)
                   && pipeline->GetVersionUseMode() == mode,
                   "select fixture mode before initialization") && ok;

        DynamicMeshPart five[5]{};
        for (uint32_t i = 0u; i < 5u; ++i)
            five[i] = part;
        Entity *fixture_entity = nullptr;
        ComponentRow::Identity fixture_id{};
        DynamicMeshComponent *fixture_component = MountComponent(
            world, pipeline, fixture_entity, use_composite ? "F7Composite" : "F7PerItem",
            five, 5u, fixture_id);
        ok = Check(fixture_component != nullptr, "create mounted fixture component") && ok;
        ok = Check(world->RenderTo(req), "render fixture frame") && ok;
        ok = Check(!DynamicMeshTestAccess::SetVersionUseModeForTesting(*pipeline, other_mode)
                   && pipeline->GetVersionUseMode() == mode,
                   "version use mode cannot switch after initialization") && ok;
        DynamicMeshMountStats stats{};
        ok = Check(pipeline->GetMountStats(fixture_id, stats)
                   && stats.mounted && stats.enabled && stats.visible && stats.drawable
                   && stats.last_sync_ok && stats.draw_index_count == 15u
                   && stats.requested_revision == 2u && stats.published_revision == 2u
                   && !stats.pending_build
                   && DynamicMeshTestAccess::MountCurrentVersion(*pipeline, fixture_id) != nullptr,
                   "fixture renders mounted merged mesh") && ok;
        PixelStats pixels{};
        ok = Check(ScanPixels(target, pixels) && pixels.dominant_red > 20u
                   && pixels.dominant_green == 0u,
                   "fixture first version renders red") && ok;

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

        // 真实几何换版 A/B：改顶点颜色并重建版本，读回像素必须切到新版本。
        const DynamicMeshVertex green_tri[3] = {
            Vertex(-1.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f),
            Vertex( 1.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f),
            Vertex( 0.0f, 0.0f,  1.0f, 0.0f, 1.0f, 0.0f),
        };
        if (ok)
            ok = Check(fixture_component->Set(green_tri, 3u, idx, 3u) == DynamicMeshStatus::Ok
                       && pipeline->ObserveMountedComponent(fixture_id),
                       "fixture geometry B accepted") && ok;
        if (ok)
            ok = Check(world->RenderTo(req), "fixture geometry B render") && ok;
        ok = Check(pipeline->GetMountStats(fixture_id, stats)
                   && stats.requested_revision == 3u && stats.published_revision == 3u
                   && stats.drawable && stats.draw_index_count == 3u && !stats.pending_build
                   && DynamicMeshTestAccess::MountCurrentVersion(*pipeline, fixture_id) != nullptr,
                   "fixture geometry B publishes a new version") && ok;
        if (ok)
            target->WaitFence();
        ok = Check(ScanPixels(target, pixels) && pixels.dominant_green > 20u
                   && pixels.dominant_red == 0u,
                   "fixture geometry B renders green") && ok;

        if (ok && (stable_workload || rebuild_workload || reuse_workload || flight_workload))
        {
            Entity *stable_entities[16]{};
            DynamicMeshComponent *stable_components[16]{};
            ComponentRow::Identity stable_ids[16]{};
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
                stable_components[m] = MountComponent(
                    world, pipeline, stable_entities[m], "F7Stable", &big, 1u, stable_ids[m]);
                ok = Check(stable_components[m] != nullptr,
                           "stable workload publishes 3072-index mesh") && ok;
            }
            // 首帧建立 16 个稳定版本的基线，之后的换版只能复用池化缓冲。
            if (ok)
                ok = Check(world->RenderTo(req), "stable workload initial render") && ok;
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
            uint64_t reuse_creations_after_warmup = 0u;
            if (reuse_workload)
            {
                DynamicMeshPipelineStats before{};
                pipeline->GetPipelineStats(before);
                reuse_creations_after_warmup = before.version_buffer_creations;
            }
            for (uint32_t f = 0u; f < workload_frames && ok; ++f)
            {
                if (reuse_workload && f == 16u)
                {
                    DynamicMeshPipelineStats warm{};
                    pipeline->GetPipelineStats(warm);
                    reuse_creations_after_warmup = warm.version_buffer_creations;
                }
                if (rebuild_workload)
                {
                    const uint32_t mesh_index = f % 16u;
                    ok = Check(stable_components[mesh_index]->Merge(&rebuilt_part, 1u) == DynamicMeshStatus::Ok
                               && pipeline->ObserveMountedComponent(stable_ids[mesh_index]),
                               "rebuild workload republishes rotated mesh") && ok;
                }
                else if (reuse_workload)
                {
                    const uint32_t mesh_index = f < 16u ? f : 0u;
                    ok = Check(stable_components[mesh_index]->Merge(&rebuilt_part, 1u) == DynamicMeshStatus::Ok
                               && pipeline->ObserveMountedComponent(stable_ids[mesh_index]),
                               "reuse workload republishes fixed mesh slot") && ok;
                }
                else if (flight_workload)
                {
                    req.wait_for_fence = false;
                    if (f == 1u)
                        ok = Check(stable_components[0]->Merge(&rebuilt_part, 1u) == DynamicMeshStatus::Ok
                                   && pipeline->ObserveMountedComponent(stable_ids[0]),
                                   "flight workload replaces one mesh") && ok;
                    else if (f == 2u)
                    {
                        world->DestroyEntity(stable_entities[1]);
                        stable_entities[1] = nullptr;
                        stable_components[1] = nullptr;
                    }
                }
                ok = Check(world->RenderTo(req), "load workload render") && ok;
                if (flight_workload)
                {
                    if (f < 2u)
                    {
                        for (uint32_t m = 0u; m < 16u && ok; ++m)
                        {
                            DynamicMeshMountStats s{};
                            ok = Check(pipeline->GetMountStats(stable_ids[m], s) && s.mounted
                                       && s.drawable && s.last_sync_ok && s.draw_index_count == 3072u
                                       && s.published_revision == stable_components[m]->requested_revision,
                                       "flight workload mesh remains valid") && ok;
                        }
                    }
                    continue;
                }
                for (uint32_t m = 0u; m < 16u && ok; ++m)
                {
                    DynamicMeshMountStats s{};
                    ok = Check(pipeline->GetMountStats(stable_ids[m], s) && s.mounted
                               && s.drawable && s.last_sync_ok && s.draw_index_count == 3072u
                               && s.requested_revision == stable_components[m]->requested_revision
                               && s.published_revision == stable_components[m]->requested_revision
                               && !s.pending_build,
                               "load workload mesh converged with expected revision") && ok;
                }
            }
            if (flight_workload && ok)
            {
                target->WaitFence();
                req.wait_for_fence = true;
                ok = Check(world->RenderTo(req), "flight workload drain render") && ok;
                DynamicMeshMountStats replaced{};
                DynamicMeshMountStats removed{};
                const bool replaced_ok = pipeline->GetMountStats(stable_ids[0], replaced)
                                         && replaced.mounted && replaced.drawable
                                         && replaced.published_revision == stable_components[0]->requested_revision;
                const bool removed_ok = !pipeline->GetMountStats(stable_ids[1], removed) || !removed.exists;
                ok = Check(replaced_ok && removed_ok, "flight replacement and removal converge") && ok;
            }
            if (reuse_workload && ok)
            {
                target->WaitFence();
                DynamicMeshPipelineStats after{};
                pipeline->GetPipelineStats(after);
                ok = Check(after.pooled_buffers > 0u && after.version_buffer_reuses > 0u &&
                           after.version_buffer_creations <= reuse_creations_after_warmup + 5u,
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

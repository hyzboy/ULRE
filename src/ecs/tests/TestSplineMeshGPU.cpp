#include<hgl/app/AppFramework.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/ModelCollisionProxyComponent.h>
#include<hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include<hgl/ecs/support/spline/SplineCollisionSystem.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/vk/VKRenderTarget.h>
#include<hgl/vk/VKTextureReadback.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>
#include<glm/glm.hpp>
#include<cmath>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::vk;
using namespace hgl::world;
using namespace hgl::curve;

namespace
{
    constexpr uint32_t kSize = 128u;
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool value, const char *message)
    {
        ++g_checks;
        if (!value)
        {
            ++g_failed;
            GLogError(u8"[SplineMeshGPU] %s", message);
        }
        return value;
    }

    struct PixelStats
    {
        uint32_t nonblack = 0u;
        uint32_t dominant_red = 0u;
        uint32_t dominant_green = 0u;
        uint32_t dominant_blue = 0u;
    };

    bool DecodeRgb(const TextureReadbackInfo &info, const uint8_t *p, uint8_t rgb[3])
    {
        if (info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            uint32_t v = 0u;
            memcpy(&v, p, sizeof(v));
            rgb[0] = static_cast<uint8_t>(((v & 1023u) * 255u) / 1023u);
            rgb[1] = static_cast<uint8_t>((((v >> 10u) & 1023u) * 255u) / 1023u);
            rgb[2] = static_cast<uint8_t>((((v >> 20u) & 1023u) * 255u) / 1023u);
            return true;
        }
        if (info.format == VK_FORMAT_R8G8B8A8_UNORM || info.format == VK_FORMAT_R8G8B8A8_SRGB)
        {
            rgb[0] = p[0]; rgb[1] = p[1]; rgb[2] = p[2];
            return true;
        }
        if (info.format == VK_FORMAT_B8G8R8A8_UNORM || info.format == VK_FORMAT_B8G8R8A8_SRGB)
        {
            rgb[0] = p[2]; rgb[1] = p[1]; rgb[2] = p[0];
            return true;
        }
        return false;
    }

    bool ScanPixels(IRenderTarget *target, PixelStats &out)
    {
        out = PixelStats{};
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackColorTarget(target, pixels, 0, &info), "颜色目标读回失败")
         || !Check(info.valid && info.width == kSize && info.height == kSize && info.pixel_size >= 3u
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "颜色目标读回尺寸/格式不合法"))
            return false;

        const uint8_t *data = pixels.GetData();
        for (uint32_t y = 0u; y < kSize; ++y)
        {
            const uint8_t *row = data + static_cast<size_t>(y) * info.row_pitch;
            for (uint32_t x = 0u; x < kSize; ++x)
            {
                uint8_t rgb[3]{};
                if (!DecodeRgb(info, row + static_cast<size_t>(x) * info.pixel_size, rgb))
                    return false;
                const int r = rgb[0];
                const int g = rgb[1];
                const int b = rgb[2];
                if (r <= 8 && g <= 8 && b <= 8)
                    continue;
                ++out.nonblack;
                if (r > g + 24 && r > b + 24)
                    ++out.dominant_red;
                if (g > r + 24 && g > b + 24)
                    ++out.dominant_green;
                if (b > r + 24 && b > g + 24)
                    ++out.dominant_blue;
            }
        }
        return true;
    }

    CurveData MakeSplineCurve(const float z_offset, const float y_offset, const float phase)
    {
        math::Vector3f pts[4];
        for (uint32_t i = 0u; i < 4u; ++i)
        {
            const float u = static_cast<float>(i) / 3.0f;
            const float x = -3.0f + 6.0f * u;
            const float y = y_offset + 0.45f * std::sin(phase + u * 3.0f);
            const float z = z_offset + 0.55f * std::sin(phase * 1.2f + u * 4.2f);
            pts[i] = math::Vector3f(x, y, z);
        }
        return MakeHermiteCurve(pts, 4u, false);
    }

    bool BuildSections(const CurveData &curve,
                       const uint32_t section_count,
                       const CurveFrameOptions &frame_options,
                       CurveArray<SplineMeshSection> &out)
    {
        CurveBakeOptions bake{};
        bake.tolerance = 0.02f;
        CurvePath path;
        if (BakeCurvePath(curve, bake, path) != CurveStatus::Ok)
            return false;
        return BuildSplineMeshSections(curve, path, section_count, frame_options, out) == CurveStatus::Ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSplineMeshGPU"));
    AppFramework app(OS_TEXT("TestSplineMeshGPU"));
    if (!app.Init(kSize, kSize))
    {
        const bool unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning(u8"[SplineMeshGPU] 无可用图形环境，跳过真机验收（unavailable=%d）", unavailable ? 1 : 0);
        (void)app.Close();
        return unavailable ? 77 : 1;
    }

    bool ok = true;
    GraphicsContext *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
    OffscreenWorldDesc desc;
    desc.width = kSize;
    desc.height = kSize;
    desc.name = "SplineMeshProbe";
    desc.resource_prefix = "SplineMeshProbe";
    desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "离屏世界创建失败") && ok;

    ECSContext *world = host ? host->GetWorld() : nullptr;
    IRenderTarget *target = host ? host->GetRenderTarget() : nullptr;
    SplineMeshRenderPipeline *pipeline = nullptr;
    CameraComponent *camera = nullptr;
    TargetPassRequest req{};

    if (ok)
    {
        EnsureCoreEcsSystems(world, target);
        Entity *camera_entity = world->CreateEntity<Entity>("SplineMeshCamera");
        camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        ok = Check(camera != nullptr, "相机创建失败") && ok;

        pipeline = dynamic_cast<SplineMeshRenderPipeline *>(
            world->PipelineRegistry().Get(SplineMeshRenderPipeline::kName));
        ok = Check(pipeline != nullptr, "默认核心系统必须注册 SplineMesh 管线") && ok;
    }

    auto RenderFrame = [&]() -> bool
    {
        if (!Check(world->RenderTo(req), "RenderTo 失败"))
            return false;
        return true;
    };

    if (ok && camera)
    {
        camera->control_mode = CameraControlMode::Free;
        camera->custom_matrices = true;
        camera->position = math::Vector3f(0.0f, -8.5f, 4.2f);
        camera->forward = math::Vector3f(0.0f, 0.90f, -0.44f);
        camera->right = math::Vector3f(1.0f, 0.0f, 0.0f);
        camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->custom_view = math::LookAtMatrix(camera->position, math::Vector3f(0.0f, 0.0f, 0.0f), camera->world_up);
        camera->custom_projection = math::PerspectiveMatrixReversedZ(50.0f, 1.0f, 0.1f, 100.0f);
        camera->is_main_camera = true;
        camera->viewport_info = target->GetViewportInfo();
        camera->matrix_dirty = true;

        req.target = target;
        req.camera = camera;
        req.delta_time = 0.016f;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
    }

    const CurveFrameOptions road_frames = []()
    {
        CurveFrameOptions fo{};
        fo.initial_up = math::Vector3f(0.0f, 1.0f, 0.0f);
        return fo;
    }();
    const CurveFrameOptions pipe_frames = []()
    {
        CurveFrameOptions fo{};
        fo.initial_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        return fo;
    }();

    SplineMeshSourceDesc road_desc{};
    road_desc.shape = SplineSourceShape::Plane;
    road_desc.length = 5.0f;
    road_desc.width = 2.4f;
    road_desc.thickness = 0.12f;
    road_desc.length_segments = 24u;
    road_desc.width_segments = 2u;

    SplineMeshSourceDesc pipe_desc{};
    pipe_desc.shape = SplineSourceShape::Tube;
    pipe_desc.length = 2.4f;
    pipe_desc.radius = 0.32f;
    pipe_desc.thickness = 0.10f;
    pipe_desc.length_segments = 24u;
    pipe_desc.radial_segments = 12u;

    SplineMeshSourceDesc cube_desc{};
    cube_desc.shape = SplineSourceShape::Cube;
    cube_desc.length = 2.2f;
    cube_desc.width = 0.8f;
    cube_desc.thickness = 0.8f;
    cube_desc.length_segments = 20u;

    if (ok)
    {
        const uint32_t road_source = pipeline->CreateSourceMesh(road_desc);
        const uint32_t pipe_source = pipeline->CreateSourceMesh(pipe_desc);
        const uint32_t cube_source = pipeline->CreateSourceMesh(cube_desc);
        ok = Check(road_source && pipe_source && cube_source, "创建内置 Cube/Tube/Plane 源几何失败") && ok;

        // ---- Plane -> 实时道路 ----
        const uint32_t road_id = pipeline->CreateMesh("Road", road_source, false, 1u);
        ok = Check(road_id != 0u, "创建 Plane 道路 SplineMesh 失败") && ok;
        CurveArray<SplineMeshSection> road_sections;
        ok = Check(BuildSections(MakeSplineCurve(0.0f, 0.0f, 0.0f), 16u, road_frames, road_sections),
                   "构建道路分段帧失败") && ok;
        SplineDeformParams road_params{};
        road_params.forward_axis = SplineForwardAxis::Y;
        road_params.local_axis_min = -road_desc.length * 0.5f;
        road_params.local_axis_max = road_desc.length * 0.5f;
        ok = Check(pipeline->PublishSections(road_id, road_sections, road_params), "发布 Plane 道路失败") && ok;
        if (ok)
            ok = RenderFrame() && ok;
        SplineMeshRecordStats road_stats{};
        ok = Check(pipeline->GetRecordStats(road_id, road_stats), "查询道路统计失败") && ok;
        ok = Check(road_stats.drawable && road_stats.published_revision >= 1u && road_stats.section_count == 16u,
                   "Plane 道路必须成功发布并可绘制") && ok;
        PixelStats pixels{};
        ok = Check(ScanPixels(target, pixels), "Plane 道路读回失败") && ok;
        ok = Check(pixels.nonblack > 150u, "Plane 道路必须产生可见变形像素") && ok;

        // 同容量连续更新：BufferRangePool 只预热一个 Block，运行期不继续创建新 Block。
        SplineMeshPipelineStats pipe{};
        pipeline->GetPipelineStats(pipe);
        const uint64_t blocks_before = pipe.range_stats.block_creations;
        ok = Check(ok && pipe.range_stats.block_count >= 1u, "分段帧必须使用 BufferRangePool 大 Block") && ok;
        for (uint32_t i = 0u; ok && i < 12u; ++i)
        {
            const float phase = static_cast<float>(i + 1u) * 0.3f;
            ok = Check(BuildSections(MakeSplineCurve(0.0f, 0.0f, phase), 16u, road_frames, road_sections),
                       "重建动态道路分段帧失败") && ok;
            if (ok)
                ok = Check(pipeline->PublishSections(road_id, road_sections, road_params), "更新动态道路失败") && ok;
            if (ok)
                ok = RenderFrame() && ok;
        }
        pipeline->GetPipelineStats(pipe);
        ok = Check(ok && pipe.range_stats.block_creations == blocks_before,
                   "稳态分段帧更新不得继续创建新的 Range Pool Block") && ok;
        ok = Check(ScanPixels(target, pixels), "动态道路更新后读回失败") && ok;
        ok = Check(pixels.nonblack > 150u, "动态道路更新后必须继续可见") && ok;

        // ---- Pipe (Tube) ----
        ok = Check(pipeline->RemoveMesh(road_id), "移除 Plane 道路失败") && ok;
        const uint32_t pipe_id = pipeline->CreateMesh("Pipe", pipe_source, false, 1u);
        CurveArray<SplineMeshSection> pipe_sections;
        ok = Check(pipe_id != 0u && BuildSections(MakeSplineCurve(0.0f, 0.0f, 0.6f), 14u, pipe_frames, pipe_sections),
                   "构建 Pipe 分段帧失败") && ok;
        SplineDeformParams pipe_params{};
        pipe_params.forward_axis = SplineForwardAxis::Z;
        pipe_params.local_axis_min = -pipe_desc.length * 0.5f;
        pipe_params.local_axis_max = pipe_desc.length * 0.5f;
        ok = Check(pipeline->PublishSections(pipe_id, pipe_sections, pipe_params), "发布 Pipe 失败") && ok;
        if (ok)
            ok = RenderFrame() && ok;
        SplineMeshRecordStats pipe_stats{};
        ok = Check(pipeline->GetRecordStats(pipe_id, pipe_stats), "查询 Pipe 统计失败") && ok;
        ok = Check(pipe_stats.drawable && pipe_stats.section_count == 14u, "Pipe 必须成功发布") && ok;
        ok = Check(ScanPixels(target, pixels) && pixels.nonblack > 80u, "Pipe 变形必须产生可见像素") && ok;

        // ---- Cube ----
        ok = Check(pipeline->RemoveMesh(pipe_id), "移除 Pipe 失败") && ok;
        const uint32_t cube_id = pipeline->CreateMesh("Cube", cube_source, false, 1u);
        CurveArray<SplineMeshSection> cube_sections;
        ok = Check(cube_id != 0u && BuildSections(MakeSplineCurve(0.0f, 0.0f, 1.0f), 14u, pipe_frames, cube_sections),
                   "构建 Cube 分段帧失败") && ok;
        SplineDeformParams cube_params{};
        cube_params.forward_axis = SplineForwardAxis::Y;
        cube_params.local_axis_min = -cube_desc.length * 0.5f;
        cube_params.local_axis_max = cube_desc.length * 0.5f;
        ok = Check(pipeline->PublishSections(cube_id, cube_sections, cube_params), "发布 Cube 失败") && ok;
        if (ok)
            ok = RenderFrame() && ok;
        SplineMeshRecordStats cube_stats{};
        ok = Check(pipeline->GetRecordStats(cube_id, cube_stats), "查询 Cube 统计失败") && ok;
        ok = Check(cube_stats.drawable && cube_stats.section_count == 14u, "Cube 必须成功发布") && ok;
        ok = Check(ScanPixels(target, pixels) && pixels.nonblack > 100u, "Cube 变形必须产生可见像素") && ok;

        // ---- InstancedSplineMesh ----
        ok = Check(pipeline->RemoveMesh(cube_id), "移除 Cube 失败") && ok;
        const uint32_t inst_id = pipeline->CreateMesh("InstancedCubes", cube_source, true, 3u);
        ok = Check(inst_id != 0u, "创建 InstancedSplineMesh 失败") && ok;
        for (uint32_t i = 0u; ok && i < 3u; ++i)
        {
            CurveArray<SplineMeshSection> inst_sections;
            const float z_off = -1.1f + static_cast<float>(i) * 1.1f;
            ok = Check(BuildSections(MakeSplineCurve(z_off, 0.0f, 0.4f + static_cast<float>(i)), 10u, pipe_frames, inst_sections),
                       "构建实例分段帧失败") && ok;
            if (ok)
                ok = Check(pipeline->SetInstanceSections(inst_id, i, inst_sections), "设置实例分段帧失败") && ok;
        }
        ok = Check(pipeline->CommitInstances(inst_id, cube_params), "提交实例批次失败") && ok;
        if (ok)
            ok = RenderFrame() && ok;
        SplineMeshRecordStats inst_stats{};
        ok = Check(pipeline->GetRecordStats(inst_id, inst_stats), "查询实例统计失败") && ok;
        ok = Check(inst_stats.drawable && inst_stats.instanced && inst_stats.instance_count == 3u
                   && inst_stats.section_count == 10u, "InstancedSplineMesh 必须按实例批量发布") && ok;
        ok = Check(ScanPixels(target, pixels) && pixels.nonblack > 250u, "InstancedSplineMesh 必须绘制多个实例") && ok;

        // ---- 物理分段代理（CPU 侧证据，不启动 Jolt） ----
        SplineCollisionSystem collision;
        Entity *surface = world->CreateEntity<Entity>("SplineCollisionProbe");
        ok = Check(surface != nullptr && collision.Bind(inst_id, surface), "绑定物理分段代理失败") && ok;
        ok = Check(collision.SyncAll(pipeline, nullptr) == 30u, "实例批次必须生成 3x10=30 个分段代理体") && ok;
        const ModelCollisionProxyComponent *proxy = GetModelCollisionProxy(surface);
        ok = Check(proxy != nullptr && proxy->GetBodyCount() == 30u, "碰撞代理体数量必须匹配分段数")
               && ok;
        if (proxy && proxy->GetBodyCount() > 0u)
            ok = Check(proxy->GetBody(0) && proxy->GetBody(0)->shape == ModelCollisionShape::ConvexHull
                       && proxy->GetBody(0)->hull_vertex_count == 8u, "分段代理应为 8 顶点定向凸包") && ok;

        // 移除全部网格并等待退休收敛。
        ok = Check(pipeline->RemoveMesh(inst_id), "移除实例批次失败") && ok;
        for (uint32_t frame = 0u; ok && frame < 12u; ++frame)
        {
            pipeline->GetPipelineStats(pipe);
            if (pipe.pending_retirement == 0u && pipe.live_versions == 0u)
                break;
            ok = RenderFrame() && ok;
        }
        pipeline->GetPipelineStats(pipe);
        ok = Check(ok && pipe.pending_retirement == 0u && pipe.live_versions == 0u && pipe.record_count == 0u,
                   "全部 SplineMesh 移除后版本/记录/Range 必须收敛") && ok;
    }

    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "PrepareClose 未通过") && ok;
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError(u8"[SplineMeshGPU] DestroyDependents 失败：%s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    ok = Check(app.Close().IsTerminalSuccess(), "应用关闭未达终态") && ok;

    if (ok && g_failed == 0)
    {
        GLogInfo(u8"=== TestSplineMeshGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }
    GLogError(u8"=== TestSplineMeshGPU: %d 项，%d 失败 ===", g_checks, g_failed);
    return 1;
}

#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/DynamicMeshComponent.h>
#include<hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/render/WorldDomainQuery.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/ecs/support/line/LineBufferCommon.h>
#include<hgl/time/Time.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/VKSubmitResult.h>
#include<hgl/render/vulkan/VKSubmissionToken.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>
#include<hgl/color/ColorDecode.h>
#include<hgl/color/ColorUtils.h>
#include<glm/glm.hpp>
#include<cmath>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace hgl::ecs
{
    struct DynamicMeshTestAccess
    {
        static auto CurrentVersion(DynamicMeshRenderPipeline &pipeline, const uint32_t id)
        {
            DynamicMeshRenderPipeline::Record *record = pipeline.FindRecord(id);
            return record ? record->current : nullptr;
        }

        static bool SetVersionUseModeForTesting(DynamicMeshRenderPipeline &pipeline,
                                                const DynamicMeshRenderPipeline::VersionUseMode mode)
        {
            return pipeline.SetVersionUseModeForTesting(mode);
        }

        static ::hgl::render::vulkan::Device *Device(DynamicMeshRenderPipeline &pipeline)
        {
            return pipeline.device_;
        }

        static ::hgl::render::vulkan::ResourceVersionAuthority &Authority(DynamicMeshRenderPipeline &pipeline)
        {
            return pipeline.version_authority_;
        }

        static void SetMountBeforePublishHook(DynamicMeshRenderPipeline &pipeline,
                                              void (*hook)(void *), void *context)
        {
            pipeline.mount_before_publish_hook_ = hook;
            pipeline.mount_before_publish_context_ = context;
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
    constexpr uint32_t kSize = 128u;

    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool value, const char *message)
    {
        ++g_checks;
        if (!value)
        {
            ++g_failed;
            GLogError(u8"[DynamicMeshGPU] %s", message);
        }
        return value;
    }

    DynamicMeshVertex MakeVertex(float x, float y, float z, float r, float g, float b)
    {
        DynamicMeshVertex v{};
        v.position[0] = x;
        v.position[1] = y;
        v.position[2] = z;
        v.color[0] = r;
        v.color[1] = g;
        v.color[2] = b;
        v.color[3] = 1.0f;
        return v;
    }

    void AppendTriangle(ValueArray<DynamicMeshVertex> &vertices, ValueArray<uint32_t> &indices,
                        const DynamicMeshVertex &a, const DynamicMeshVertex &b, const DynamicMeshVertex &c)
    {
        const uint32_t base = static_cast<uint32_t>(vertices.GetCount());
        vertices.Add(a);
        vertices.Add(b);
        vertices.Add(c);
        indices.Add(base);
        indices.Add(base + 1u);
        indices.Add(base + 2u);
    }

    DynamicMeshStatus SetMountTriangle(DynamicMeshComponent *component, const bool green)
    {
        const float r = green ? 0.0f : 1.0f;
        const float g = green ? 1.0f : 0.0f;
        const DynamicMeshVertex vertices[3] = {
            MakeVertex(-2.0f, 0.0f, -1.0f, r, g, 0.0f),
            MakeVertex( 0.0f, 0.0f, -1.0f, r, g, 0.0f),
            MakeVertex(-1.0f, 0.0f,  1.0f, r, g, 0.0f),
        };
        const uint32_t indices[3] = { 0u, 1u, 2u };
        return component ? component->Set(vertices, 3u, indices, 3u) : DynamicMeshStatus::NotValidated;
    }

    struct MountStaleHookState
    {
        DynamicMeshComponent *component = nullptr;
        DynamicMeshStatus status = DynamicMeshStatus::NotValidated;
    };

    void MutateMountRequestBeforePublish(void *context)
    {
        auto *state = static_cast<MountStaleHookState *>(context);
        if (state && state->component)
            state->status = SetMountTriangle(state->component, false);
    }

    struct PixelStats
    {
        uint32_t nonblack = 0u;
        uint32_t dominant_red = 0u;
        uint32_t dominant_green = 0u;
        uint32_t dominant_blue = 0u;
        uint32_t total = 0u;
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
        {
            color = DecodeUNormRGBA8(p);
        }
        else if (info.format == VK_FORMAT_B8G8R8A8_UNORM || info.format == VK_FORMAT_B8G8R8A8_SRGB)
        {
            color = DecodeUNormBGRA8(p);
        }
        else
        {
            return false;
        }

        rgb[0] = ColorUNorm8(color.r);
        rgb[1] = ColorUNorm8(color.g);
        rgb[2] = ColorUNorm8(color.b);
        return true;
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

                ++out.total;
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
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestDynamicMeshGPU"));

    AppFramework app(OS_TEXT("TestDynamicMeshGPU"));
    if (!app.Init(128, 128))
    {
        const bool unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning(u8"[DynamicMeshGPU] 无可用图形环境，跳过真机验收（unavailable=%d）", unavailable ? 1 : 0);
        (void)app.Close();
        return unavailable ? 77 : 1;
    }

    bool ok = true;
    GraphicsContext *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
    OffscreenWorldDesc desc;
    desc.width = kSize;
    desc.height = kSize;
    desc.name = "DynamicMeshProbe";
    desc.resource_prefix = "DynamicMeshProbe";
    desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    AutoDelete<OffscreenWorld> composite_host;
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "离屏世界创建失败") && ok;

    ECSContext *world = host ? host->GetWorld() : nullptr;
    IRenderTarget *target = host ? host->GetRenderTarget() : nullptr;
    DynamicMeshRenderPipeline *pipeline = nullptr;
    CameraComponent *camera = nullptr;
    TargetPassRequest req{};

    if (ok)
    {
        EnsureCoreEcsSystems(world, target);

        Entity *camera_entity = world->CreateEntity<Entity>("DynamicMeshCamera");
        camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        ok = Check(camera != nullptr, "相机创建失败") && ok;

        pipeline = dynamic_cast<DynamicMeshRenderPipeline *>(
            world->PipelineRegistry().Get(DynamicMeshRenderPipeline::kName));
        ok = Check(pipeline != nullptr, "默认核心系统必须注册 DynamicMesh 管线") && ok;
        ok = Check(pipeline && !pipeline->IsFrameTelemetryEnabled() &&
                   !pipeline->GetFrameTelemetry().enabled,
                   "生产默认不得开启逐帧遥测") && ok;
    }

    if (ok && camera)
    {
        const glm::vec3 camera_pos(0.0f, 12.0f, 0.0f);
        const glm::vec3 camera_up(0.0f, 0.0f, 1.0f);
        const glm::vec3 camera_forward(0.0f, -1.0f, 0.0f);

        camera->control_mode = CameraControlMode::Free;
        camera->custom_matrices = true;
        camera->position = math::Vector3f(camera_pos.x, camera_pos.y, camera_pos.z);
        camera->forward = math::Vector3f(camera_forward.x, camera_forward.y, camera_forward.z);
        camera->right = math::Vector3f(-1.0f, 0.0f, 0.0f);
        camera->world_up = math::Vector3f(camera_up.x, camera_up.y, camera_up.z);
        camera->yaw = -90.0f;
        camera->pitch = 0.0f;
        camera->is_main_camera = true;
        camera->viewport_info = target->GetViewportInfo();

        const glm::mat4 view = math::LookAtMatrix(camera->position,
                                                  math::Vector3f(0.0f, 0.0f, 0.0f),
                                                  camera->world_up);
        camera->custom_view = view;
        camera->custom_projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);

        req.target = target;
        req.camera = camera;
        req.delta_time = 0.016f;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);

        auto RenderFrame = [&]() -> bool
        {
            if (!Check(world->RenderTo(req), "RenderTo 失败"))
                return false;
            return true;
        };

        const uint32_t mesh_id = pipeline->CreateMesh("MergedProbe");
        ok = Check(mesh_id != 0u, "创建逻辑动态网格失败") && ok;

        // 两个同格式、同材质的常规三角形，各自平移后合并为一个模型空间网格。
        const DynamicMeshVertex part_a[3] = {
            MakeVertex(-2.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
            MakeVertex( 0.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
            MakeVertex(-1.0f, 0.0f,  1.0f, 1.0f, 0.0f, 0.0f),
        };
        const uint32_t part_a_indices[3] = { 0u, 1u, 2u };

        const DynamicMeshVertex part_b[3] = {
            MakeVertex(0.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f),
            MakeVertex(2.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f),
            MakeVertex(1.0f, 0.0f,  1.0f, 0.0f, 1.0f, 0.0f),
        };
        const uint32_t part_b_indices[3] = { 0u, 1u, 2u };

        DynamicMeshPart parts[2]{};
        parts[0].vertices = part_a;
        parts[0].vertex_count = 3u;
        parts[0].indices = part_a_indices;
        parts[0].index_count = 3u;

        parts[1].vertices = part_b;
        parts[1].vertex_count = 3u;
        parts[1].indices = part_b_indices;
        parts[1].index_count = 3u;

        ok = Check(pipeline->PublishMerged(mesh_id, parts, 2u), "首次合并发布失败") && ok;
        if (ok)
            ok = RenderFrame() && ok;

        if (ok)
        {
            const DynamicMeshFrameTelemetry disabled_telemetry = pipeline->GetFrameTelemetry();
            ok = Check(!disabled_telemetry.enabled && disabled_telemetry.draw_records == 0u &&
                       disabled_telemetry.use_requests == 0u && disabled_telemetry.shared_resources == 0u,
                       "关闭遥测时不得采集绘制、用途集合或共享资源计数") && ok;
            ok = Check(!pipeline->SetFrameTelemetryEnabled(true),
                       "已初始化流水线不得在运行期切换遥测策略") && ok;
        }

        DynamicMeshStats stats{};
        PixelStats pixels{};
        ok = Check(pipeline->GetStats(mesh_id, stats), "取得首次统计失败") && ok;
        ok = Check(stats.active && stats.drawable && !stats.dirty && stats.last_sync_ok, "首帧必须完成 CPU→GPU 同步") && ok;
        ok = Check(stats.draw_vertex_count == 6u && stats.draw_index_count == 6u && stats.draw_groups == 1u,
                   "合并后的有效数量与组数必须一致") && ok;
        ok = Check(stats.gpu_vertex_capacity >= 256u && stats.gpu_index_capacity >= 384u,
                   "首帧必须分配容量粒度的 GPU 资源") && ok;
        ok = Check(stats.revision == 1u && stats.published_revision == 1u, "首次发布版本必须一致") && ok;
        ok = Check(std::fabs(stats.bounds.aabb.GetMin().x + 2.0f) < 1e-5f
                   && std::fabs(stats.bounds.aabb.GetMax().y) < 1e-5f
                   && std::fabs(stats.bounds.aabb.GetMin().z + 1.0f) < 1e-5f
                   && std::fabs(stats.bounds.aabb.GetMax().z - 1.0f) < 1e-5f,
                   "动态网格统计的包围盒必须与合并数据一致") && ok;
        ok = Check(ScanPixels(target, pixels), "首次绘制读回失败") && ok;
        ok = Check(pixels.nonblack > 200u, "合并网格必须产生可见像素") && ok;
        ok = Check(pixels.dominant_red > 20u && pixels.dominant_green > 20u,
                   "两个部件的顶点颜色都必须可见") && ok;
        GLogInfo(u8"[DynamicMeshGPU] merged pixels nonblack=%u red=%u green=%u",
                 pixels.nonblack, pixels.dominant_red, pixels.dominant_green);

        // 同一容量内更新并缩小：只保留绿色部件，旧红色部件不得残留。
        if (ok)
            ok = Check(pipeline->PublishMerged(mesh_id, &parts[1], 1u), "同容量更新发布失败") && ok;
        if (ok)
            ok = RenderFrame();
        if (ok)
            ok = Check(pipeline->GetStats(mesh_id, stats), "取得更新后统计失败") && ok;
        ok = Check(stats.revision == 2u && stats.published_revision == 2u && stats.draw_index_count == 3u,
                   "同容量更新后版本和有效索引数必须更新") && ok;
        ok = Check(stats.gpu_index_capacity == 384u, "同容量版本保持既有容量粒度") && ok;
        ok = Check(stats.retirement_pending >= 1u, "版本切换后旧 GPU 版本必须进入待退休") && ok;
        ok = Check(ScanPixels(target, pixels), "更新后读回失败") && ok;
        ok = Check(pixels.nonblack > 80u && pixels.dominant_green > 20u && pixels.dominant_red == 0u,
                   "缩小更新后只能绘制新版本内容") && ok;

        // 空网格：不得残留上一版本图形。
        if (ok)
            ok = Check(pipeline->PublishMerged(mesh_id, nullptr, 0u), "发布空网格失败") && ok;
        if (ok)
            ok = RenderFrame();
        if (ok)
            ok = Check(pipeline->GetStats(mesh_id, stats), "取得空网格统计失败") && ok;
        ok = Check(stats.revision == 3u && stats.published_revision == 3u && !stats.drawable
                   && stats.draw_index_count == 0u && stats.draw_groups == 0u,
                   "空网格必须标明不可绘制并消费版本") && ok;
        ok = Check(ScanPixels(target, pixels), "空网格读回失败") && ok;
        ok = Check(pixels.nonblack == 0u, "空网格不得绘制旧几何") && ok;

        // 扩容：390 顶点 / 390 索引同时超过初始 256 / 384 容量。
        if (ok)
        {
            ValueArray<DynamicMeshVertex> many_vertices;
            ValueArray<uint32_t> many_indices;
            for (uint32_t i = 0u; i < 130u; ++i)
            {
                const float cell_x = -4.0f + static_cast<float>(i % 10u) * 0.8f;
                const float cell_z = -4.0f + static_cast<float>(i / 10u) * 0.8f;
                const bool red = (i & 1u) != 0u;
                const float r = red ? 1.0f : 0.0f;
                const float g = red ? 0.0f : 1.0f;
                AppendTriangle(many_vertices, many_indices,
                               MakeVertex(cell_x, 0.0f, cell_z, r, g, 0.0f),
                               MakeVertex(cell_x + 0.7f, 0.0f, cell_z, r, g, 0.0f),
                               MakeVertex(cell_x, 0.0f, cell_z + 0.7f, r, g, 0.0f));
            }

            DynamicMeshData big;
            ok = Check(big.Set(many_vertices.GetData(), static_cast<uint32_t>(many_vertices.GetCount()),
                               many_indices.GetData(), static_cast<uint32_t>(many_indices.GetCount()))
                       == DynamicMeshStatus::Ok, "构造大网格快照失败") && ok;
            if (ok)
                ok = Check(pipeline->Publish(mesh_id, big), "发布大网格失败") && ok;
            if (ok)
                ok = RenderFrame();
            if (ok)
                ok = Check(pipeline->GetStats(mesh_id, stats), "取得扩容后统计失败") && ok;
            ok = Check(stats.revision == 4u && stats.published_revision == 4u, "扩容版本必须一致") && ok;
            ok = Check(stats.gpu_vertex_capacity >= 512u && stats.gpu_index_capacity >= 768u,
                       "超容量发布必须扩容 GPU 缓冲") && ok;
            ok = Check(stats.draw_vertex_count == 390u && stats.draw_index_count == 390u
                       && stats.draw_groups == 3u && stats.drawable && stats.last_sync_ok,
                       "扩容后的有效数量与 192 组边界必须正确") && ok;
            ok = Check(stats.retirement_pending == 0u, "空版本后的新版本没有仍存活的旧 GPU 版本") && ok;
            ok = Check(ScanPixels(target, pixels), "扩容后读回失败") && ok;
            ok = Check(pixels.nonblack > 1000u, "扩容后的网格必须绘制") && ok;
            GLogInfo(u8"[DynamicMeshGPU] grown pixels nonblack=%u caps=(%u,%u) retired=%llu",
                     pixels.nonblack, stats.gpu_vertex_capacity, stats.gpu_index_capacity,
                     static_cast<unsigned long long>(stats.retirement_pending));
        }

        // 包围盒剔除使用新版本：旧包围盒在视野外，更新到原点内必须重新可见。
        if (ok)
        {
            const DynamicMeshVertex far_tri[3] = {
                MakeVertex(100.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
                MakeVertex(102.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
                MakeVertex(101.0f, 0.0f,  1.0f, 1.0f, 0.0f, 0.0f),
            };
            const uint32_t tri_indices[3] = { 0u, 1u, 2u };
            DynamicMeshPart far_part{};
            far_part.vertices = far_tri;
            far_part.vertex_count = 3u;
            far_part.indices = tri_indices;
            far_part.index_count = 3u;

            ok = Check(pipeline->PublishMerged(mesh_id, &far_part, 1u), "发布视野外网格失败") && ok;
            if (ok)
                ok = RenderFrame();
            if (ok)
                ok = Check(pipeline->GetStats(mesh_id, stats), "取得视野外统计失败") && ok;
            ok = Check(stats.drawable && stats.culled, "视野外网格必须按当前包围盒剔除") && ok;
            ok = Check(ScanPixels(target, pixels), "视野外读回失败") && ok;
            ok = Check(pixels.nonblack == 0u, "视野外网格不得产生像素") && ok;

            if (ok)
                ok = Check(pipeline->PublishMerged(mesh_id, &parts[1], 1u), "发布回到视野内的网格失败") && ok;
            if (ok)
                ok = RenderFrame();
            if (ok)
                ok = Check(pipeline->GetStats(mesh_id, stats), "取得回到视野内统计失败") && ok;
            ok = Check(stats.drawable && !stats.culled, "包围盒更新到视野内后必须重新可见") && ok;
            ok = Check(ScanPixels(target, pixels), "回到视野内读回失败") && ok;
            ok = Check(pixels.nonblack > 80u, "包围盒不得沿用旧范围误剔除新网格") && ok;
        }

        // 多条动态记录同时可绘制：每条都必须读到自己的 command 行（gl_DrawID==0），
        // 不能串用上一条记录的命令或越界。
        if (ok)
        {
            const uint32_t mesh_b = pipeline->CreateMesh("MultiRecordB");
            const uint32_t mesh_c = pipeline->CreateMesh("MultiRecordC");
            ok = Check(mesh_b != 0u && mesh_c != 0u && mesh_b != mesh_c && mesh_b != mesh_id,
                       "多条动态网格必须获得不同稳定ID") && ok;

            const DynamicMeshVertex red_tri[3] = {
                MakeVertex(-4.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
                MakeVertex(-2.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
                MakeVertex(-3.0f, 0.0f,  1.0f, 1.0f, 0.0f, 0.0f),
            };
            const DynamicMeshVertex blue_tri[3] = {
                MakeVertex(2.0f, 0.0f, -1.0f, 0.0f, 0.0f, 1.0f),
                MakeVertex(4.0f, 0.0f, -1.0f, 0.0f, 0.0f, 1.0f),
                MakeVertex(3.0f, 0.0f,  1.0f, 0.0f, 0.0f, 1.0f),
            };
            const uint32_t tri_idx[3] = { 0u, 1u, 2u };
            DynamicMeshPart red_part{};
            red_part.vertices = red_tri;
            red_part.vertex_count = 3u;
            red_part.indices = tri_idx;
            red_part.index_count = 3u;
            DynamicMeshPart blue_part = red_part;
            blue_part.vertices = blue_tri;

            ok = Check(pipeline->PublishMerged(mesh_b, &red_part, 1u)
                    && pipeline->PublishMerged(mesh_c, &blue_part, 1u),
                       "发布多条动态网格失败") && ok;
            if (ok)
                ok = RenderFrame();
            DynamicMeshStats stats_b{}, stats_c{};
            ok = Check(pipeline->GetStats(mesh_b, stats_b) && pipeline->GetStats(mesh_c, stats_c),
                       "取得多条动态网格统计失败") && ok;
            ok = Check(stats_b.drawable && stats_c.drawable && stats_b.draw_groups == 1u && stats_c.draw_groups == 1u
                       && stats_b.published_revision == 1u && stats_c.published_revision == 1u,
                       "多条动态网格必须在同一帧各自完成同步") && ok;
            ok = Check(ScanPixels(target, pixels), "多条动态网格读回失败") && ok;
            ok = Check(pixels.dominant_red > 20u && pixels.dominant_green > 20u && pixels.dominant_blue > 20u,
                       "同帧三条动态网格必须分别显示自己的颜色与命令") && ok;

            ok = Check(pipeline->RemoveMesh(mesh_b) && pipeline->RemoveMesh(mesh_c), "移除多条动态网格失败") && ok;
            if (ok)
                ok = Check(pipeline->GetStats(mesh_b, stats_b) && pipeline->GetStats(mesh_c, stats_c),
                           "取得多条移除后待退休统计失败") && ok;
            ok = Check(!stats_b.active && !stats_c.active && stats_b.drawable == false && stats_c.drawable == false
                       && stats_b.retirement_pending >= 1u && stats_c.retirement_pending >= 1u,
                       "移除的多条动态网格立即不可绘制并等待退休") && ok;
            if (ok)
                ok = RenderFrame();
            if (ok)
                ok = Check(!pipeline->GetStats(mesh_b, stats_b) && !pipeline->GetStats(mesh_c, stats_c),
                           "退休完成后多条移除记录必须消失") && ok;
            ok = Check(ScanPixels(target, pixels), "移除多条动态网格后读回失败") && ok;
            ok = Check(pixels.dominant_red == 0u && pixels.dominant_blue == 0u && pixels.dominant_green > 20u,
                       "移除两条记录后仅保留未移除的绿色动态网格") && ok;
            ok = Check(pipeline->GetStats(mesh_id, stats), "取得保留网格退休统计失败") && ok;
            for (uint32_t frame = 0u; frame < 8u && stats.retirement_pending != 0u; ++frame)
            {
                ok = RenderFrame() && ok;
                ok = pipeline->GetStats(mesh_id, stats) && ok;
            }
            ok = Check(stats.retirement_pending == 0u, "后续帧证明完成后扩容旧资源应已退出退休队列") && ok;
        }

        // 同容量更新的组边界：192 个索引恰为 1 组，195 个索引为 2 组，且不得重分配。
        if (ok)
        {
            const uint32_t mesh_d = pipeline->CreateMesh("GroupBoundary");
            ok = Check(mesh_d != 0u, "创建组边界探测网格失败") && ok;

            DynamicMeshVertex tri_vertices[3] = {
                MakeVertex(-1.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
                MakeVertex( 1.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
                MakeVertex( 0.0f, 0.0f,  1.0f, 1.0f, 0.0f, 0.0f),
            };
            ValueArray<DynamicMeshVertex> verts;
            ValueArray<uint32_t> inds;
            for (uint32_t i = 0u; i < 65u; ++i)
                AppendTriangle(verts, inds, tri_vertices[0], tri_vertices[1], tri_vertices[2]);

            ValueArray<uint32_t> exact;
            exact.Resize(192);
            for (uint32_t i = 0u; i < 192u; ++i)
                exact[i] = inds[i];
            DynamicMeshData boundary_189;
            ok = Check(boundary_189.Set(verts.GetData(), 189u, inds.GetData(), 189u) == DynamicMeshStatus::Ok,
                       "构造189索引边界快照失败") && ok;
            if (ok)
                ok = Check(pipeline->Publish(mesh_d, boundary_189), "发布189索引边界失败") && ok;
            if (ok)
                ok = RenderFrame();
            DynamicMeshStats stats_d{};
            ok = Check(pipeline->GetStats(mesh_d, stats_d), "取得189索引统计失败") && ok;
            ok = Check(stats_d.drawable && stats_d.draw_groups == 1u && stats_d.draw_index_count == 189u
                       && stats_d.gpu_vertex_capacity == 256u && stats_d.gpu_index_capacity == 384u,
                       "189个索引必须为1组且不扩容") && ok;

            DynamicMeshData boundary_data;
            ok = Check(boundary_data.Set(verts.GetData(), 195u, exact.GetData(), 192u) == DynamicMeshStatus::Ok,
                       "构造192索引边界快照失败") && ok;
            if (ok)
                ok = Check(pipeline->Publish(mesh_d, boundary_data), "发布192索引边界失败") && ok;
            if (ok)
                ok = RenderFrame();
            ok = Check(pipeline->GetStats(mesh_d, stats_d), "取得192索引统计失败") && ok;
            ok = Check(stats_d.drawable && stats_d.draw_groups == 1u && stats_d.draw_index_count == 192u
                       && stats_d.gpu_vertex_capacity == 256u && stats_d.gpu_index_capacity == 384u,
                       "恰好192个索引必须为1组且不扩容") && ok;
            const uint32_t vcap_before = stats_d.gpu_vertex_capacity;
            const uint32_t icap_before = stats_d.gpu_index_capacity;

            DynamicMeshData boundary_plus;
            ok = Check(boundary_plus.Set(verts.GetData(), 195u, inds.GetData(), 195u) == DynamicMeshStatus::Ok,
                       "构造195索引边界快照失败") && ok;
            if (ok)
                ok = Check(pipeline->Publish(mesh_d, boundary_plus), "发布195索引边界失败") && ok;
            if (ok)
                ok = RenderFrame();
            ok = Check(pipeline->GetStats(mesh_d, stats_d), "取得195索引统计失败") && ok;
            ok = Check(stats_d.drawable && stats_d.draw_groups == 2u && stats_d.draw_index_count == 195u
                       && stats_d.draw_vertex_count == 195u && stats_d.revision == 3u
                       && stats_d.published_revision == 3u
                       && stats_d.gpu_vertex_capacity == vcap_before && stats_d.gpu_index_capacity == icap_before,
                       "超出192一个索引必须变为2组且保持同容量") && ok;
            ok = Check(ScanPixels(target, pixels), "组边界网格读回失败") && ok;
            ok = Check(pixels.dominant_red > 20u, "组边界网格必须绘制") && ok;
            ok = Check(pipeline->RemoveMesh(mesh_d), "移除组边界网格失败") && ok;
            if (ok)
                ok = Check(pipeline->GetStats(mesh_d, stats_d), "移除待退休期间仍可查询其状态") && ok;
            if (ok)
                ok = Check(!stats_d.active && !stats_d.drawable && stats_d.draw_index_count == 0u
                           && stats_d.retirement_pending >= 1u,
                           "移除后立即停止绘制，等待 GPU 用途证据收敛") && ok;
            if (ok)
                ok = RenderFrame();
            if (ok)
                ok = Check(!pipeline->GetStats(mesh_d, stats_d), "退休完成后移除记录不得继续存在") && ok;
            if (ok)
                ok = Check(ScanPixels(target, pixels), "移除组边界网格后读回失败") && ok;
            ok = Check(pixels.dominant_red == 0u && pixels.dominant_green > 20u,
                       "移除组边界网格后不得残留红色绘制") && ok;
        }

        // 非法发布：应被拒绝，CPU 版本、GPU 有效绘制与上一版本保持一致。
        if (ok)
        {
            uint64_t revision_before = stats.revision;
            uint32_t draw_before = stats.draw_index_count;
            const uint32_t bad_indices[3] = { 0u, 1u, 7u };
            DynamicMeshPart bad_part = parts[1];
            bad_part.indices = bad_indices;
            ok = Check(!pipeline->PublishMerged(mesh_id, &bad_part, 1u), "非法合并必须被拒绝") && ok;
            if (ok)
                ok = RenderFrame();
            if (ok)
                ok = Check(pipeline->GetStats(mesh_id, stats), "取得非法发布后统计失败") && ok;
            ok = Check(stats.last_status == DynamicMeshStatus::IndexOutOfRange, "非法发布应记录索引越界") && ok;
            ok = Check(stats.revision == revision_before && stats.published_revision == revision_before
                       && stats.draw_index_count == draw_before && stats.drawable,
                       "非法发布必须保持上一有效版本") && ok;
            ok = Check(ScanPixels(target, pixels), "非法发布后读回失败") && ok;
            ok = Check(pixels.nonblack > 80u && pixels.dominant_green > 20u && pixels.dominant_red == 0u,
                       "非法发布后仍绘制上一有效版本") && ok;
        }

        // 逻辑移除：立即不再绘制，重复移除拒绝。
        if (ok)
            ok = Check(pipeline->RemoveMesh(mesh_id), "移除动态网格失败") && ok;
        if (ok)
            ok = Check(pipeline->GetStats(mesh_id, stats), "移除后立即查询待退休记录失败") && ok;
        ok = Check(!stats.active && !stats.drawable && stats.draw_index_count == 0u
                   && stats.retirement_pending >= 1u,
                   "移除后不得再可绘制，并保留待退休证据") && ok;
        ok = Check(!pipeline->PublishMerged(mesh_id, &parts[1], 1u), "已移除网格不得再发布") && ok;
        if (ok)
            ok = RenderFrame();
        if (ok)
            ok = Check(!pipeline->GetStats(mesh_id, stats), "退休完成后移除记录不得继续存在") && ok;
        if (ok)
            ok = Check(ScanPixels(target, pixels), "移除后读回失败") && ok;
        ok = Check(pixels.nonblack == 0u, "移除后必须停止绘制") && ok;
        DynamicMeshPipelineStats pipe{};
        if (pipeline)
            pipeline->GetPipelineStats(pipe);
        for (uint32_t frame = 0u; frame < 8u && pipe.pending_retirement != 0u; ++frame)
        {
            ok = RenderFrame() && ok;
            if (pipeline)
                pipeline->GetPipelineStats(pipe);
        }
        ok = Check(ok && pipe.pending_retirement == 0u, "全部旧版本必须在用途证据收敛后退出退休队列") && ok;
        ok = Check(pipe.active_records == 0u && pipe.live_versions == 0u && pipe.record_count == 0u,
                   "退休后的移除记录及活动版本必须回收") && ok;

        // 多轮创建/发布/移除：CPU 记录、版本对象与参数行都必须复用收敛，不能随移除次数累积。
        const uint32_t rows_before_cycles = pipe.owned_rows;
        for (uint32_t cycle = 0u; ok && cycle < 16u; ++cycle)
        {
            const uint32_t cycle_id = pipeline->CreateMesh("ReclaimCycle");
            ok = Check(cycle_id != 0u && pipeline->PublishMerged(cycle_id, &parts[1], 1u),
                       "多轮回收测试创建并发布失败") && ok;
            if (ok)
                ok = RenderFrame();
            if (ok)
                ok = Check(pipeline->RemoveMesh(cycle_id), "多轮回收测试移除失败") && ok;
            if (ok)
                ok = RenderFrame();
            if (ok)
                ok = Check(!pipeline->GetStats(cycle_id, stats), "回收完成后循环网格记录必须消失") && ok;
        }
        pipeline->GetPipelineStats(pipe);
        ok = Check(ok && pipe.pending_retirement == 0u && pipe.live_versions == 0u
                   && pipe.record_count == 0u && pipe.active_records == 0u,
                   "多轮移除后不得残留记录、版本或待退休项") && ok;
        ok = Check(pipe.owned_rows <= rows_before_cycles + 1u,
                   "多轮移除后参数行必须复用而不得线性增长") && ok;

        // 稳态同容量更新：退休版本的 GPU 缓冲必须回到复用池，不得逐帧重新创建。
        if (ok)
        {
            const uint32_t reuse_id = pipeline->CreateMesh("BufferReuseProbe");
            ok = Check(reuse_id != 0u, "缓冲复用测试创建失败") && ok;

            for (uint32_t i = 0u; ok && i < 24u; ++i)
            {
                ok = Check(pipeline->PublishMerged(reuse_id, &parts[i & 1u], 1u),
                           "缓冲复用预热发布失败") && ok;
                if (ok)
                    ok = RenderFrame() && ok;
            }

            pipeline->GetPipelineStats(pipe);
            const uint64_t creations_before = pipe.version_buffer_creations;
            ok = Check(ok && pipe.pooled_buffers > 0u,
                       "预热后退休版本缓冲必须进入复用池") && ok;

            for (uint32_t i = 0u; ok && i < 24u; ++i)
            {
                ok = Check(pipeline->PublishMerged(reuse_id, &parts[i & 1u], 1u),
                           "缓冲复用更新发布失败") && ok;
                if (ok)
                    ok = RenderFrame() && ok;
            }

            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.version_buffer_creations == creations_before,
                       "稳态同容量更新不得继续创建新的版本 GPU 缓冲") && ok;
            ok = Check(ScanPixels(target, pixels), "缓冲复用后读回失败") && ok;
            ok = Check(pixels.nonblack > 80u && pixels.dominant_green > 20u && pixels.dominant_red == 0u,
                       "复用缓冲后必须绘制最新版本内容且不残留旧颜色") && ok;

            ok = Check(pipeline->RemoveMesh(reuse_id), "缓冲复用测试移除失败") && ok;
            for (uint32_t frame = 0u; ok && frame < 8u; ++frame)
            {
                pipeline->GetPipelineStats(pipe);
                if (pipe.pending_retirement == 0u)
                    break;
                ok = RenderFrame() && ok;
            }
            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.pending_retirement == 0u && !pipeline->GetStats(reuse_id, stats),
                       "缓冲复用测试移除后必须正常退休回收") && ok;
        }

        // 已录制未提交的命令仍引用旧版本：不得提前退休，证据收敛后才释放。
        if (ok)
        {
            const uint32_t hold_id = pipeline->CreateMesh("RecordedUseHold");
            ok = Check(hold_id != 0u && pipeline->PublishMerged(hold_id, &parts[1], 1u),
                       "证据保留测试创建失败") && ok;
            if (ok)
                ok = RenderFrame();
            auto *held = DynamicMeshTestAccess::CurrentVersion(*pipeline, hold_id);
            ok = Check(held != nullptr && held->command_buffer != nullptr, "证据保留测试未生成版本") && ok;

            ::hgl::render::vulkan::Device *vk_device = graphics ? graphics->GetDevice() : nullptr;
            ::hgl::render::vulkan::RenderCmdBuffer *hold_cmd = vk_device
                ? vk_device->CreateRenderCommandBuffer(::hgl::render::vulkan::ObjectNameBuilder("DynamicEvidenceHoldCmd")) : nullptr;
            ::hgl::render::vulkan::Queue *hold_queue = vk_device
                ? vk_device->CreateQueue(::hgl::render::vulkan::ObjectNameBuilder("DynamicEvidenceHoldQueue"), 4u) : nullptr;
            ok = Check(hold_cmd != nullptr && hold_queue != nullptr, "证据保留测试命令单元创建失败") && ok;

            bool recorded = false;
            if (ok && held)
                recorded = hold_cmd->Begin()
                    && ecs::detail::RecordBufferReadUse(hold_cmd, held->command_buffer->GetResourceIdentity(),
                                                        "DynamicMesh:hold-test")
                    && hold_cmd->End();
            ok = Check(recorded, "已录制命令必须能登记旧版本读取用途") && ok;

            if (ok)
                ok = Check(pipeline->RemoveMesh(hold_id), "证据保留测试移除失败") && ok;
            if (ok)
                ok = RenderFrame();
            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.pending_retirement >= 1u
                       && pipeline->GetStats(hold_id, stats) && !stats.active && stats.retirement_pending >= 1u,
                       "仍有已录制未提交读取时旧版本及移除记录必须保留") && ok;
            if (ok)
                ok = Check(ScanPixels(target, pixels), "证据保留测试读回失败") && ok;
            ok = Check(pixels.nonblack == 0u, "移除后即使旧版本保活也不得继续绘制") && ok;

            bool proven = false;
            if (ok && hold_cmd && hold_queue)
            {
                ::hgl::render::vulkan::SubmitResult submitted = hold_queue->SubmitDetailed(hold_cmd, nullptr, 0, nullptr, 0);
                ok = Check(submitted.IsSubmitted(), "证据保留测试命令提交失败") && ok;
                for (uint32_t attempt = 0u; ok && attempt < 500u && submitted.IsSubmitted(); ++attempt)
                {
                    if (hold_queue->IsSubmissionComplete(submitted.token))
                    {
                        proven = true;
                        break;
                    }
                    SleepSecond(0.01);
                }
                ok = Check(proven, "证据保留测试命令未取得完成证明") && ok;
            }

            if (ok && hold_cmd)
            {
                ok = Check(hold_cmd->Begin() && hold_cmd->End(), "完成后的命令单元重置失败") && ok;
                ok = Check(hold_cmd->RequestUseDiscard("dynamic-hold-complete").Ok()
                           && hold_cmd->ConfirmUseDiscard("dynamic-hold-complete").Ok(),
                           "完成后的命令用途释放失败") && ok;
            }
            if (hold_queue)
                delete hold_queue;
            if (hold_cmd)
                delete hold_cmd;

            for (uint32_t frame = 0u; ok && frame < 8u; ++frame)
            {
                pipeline->GetPipelineStats(pipe);
                if (pipe.pending_retirement == 0u)
                    break;
                ok = RenderFrame() && ok;
            }
            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.pending_retirement == 0u && !pipeline->GetStats(hold_id, stats),
                       "已录制用途提交并证明完成后旧版本必须退休且记录消失") && ok;
        }

        // 版本准备故障注入：任一阶段失败都必须保留旧 GPU 版本，下一次 Build 可重试。
        if (ok)
        {
            const uint32_t fault_id = pipeline->CreateMesh("VersionFaultProbe");
            ok = Check(fault_id != 0u && pipeline->PublishMerged(fault_id, &parts[1], 1u),
                       "故障注入测试创建失败") && ok;
            if (ok)
                ok = RenderFrame();
            uint64_t expected_revision = 1u;
            bool expect_green = true;
            const DynamicMeshRenderPipeline::FaultInjection faults[3] = {
                DynamicMeshRenderPipeline::FaultInjection::AfterBufferAllocation,
                DynamicMeshRenderPipeline::FaultInjection::AfterRowAcquisition,
                DynamicMeshRenderPipeline::FaultInjection::CoverageDeclaration
            };
            for (uint32_t i = 0u; ok && i < 3u; ++i)
            {
                const bool next_green = !expect_green;
                ok = Check(pipeline->PublishMerged(fault_id, &parts[next_green ? 1u : 0u], 1u),
                           "故障注入测试发布新版本失败") && ok;
                const uint64_t requested_revision = expected_revision + 1u;
                pipeline->InjectNextVersionFaultForTesting(faults[i]);
                if (ok)
                    ok = RenderFrame();
                if (ok)
                    ok = Check(pipeline->GetStats(fault_id, stats) && stats.revision == requested_revision
                               && stats.published_revision == expected_revision && stats.dirty
                               && !stats.last_sync_ok && stats.last_status == DynamicMeshStatus::NotValidated,
                               "候选版本准备失败必须保留旧发布版本与 dirty 重试状态") && ok;
                if (ok)
                    ok = Check(ScanPixels(target, pixels), "故障注入失败后读回失败") && ok;
                ok = Check(expect_green ? (pixels.dominant_green > 20u && pixels.dominant_red == 0u)
                                        : (pixels.dominant_red > 20u && pixels.dominant_green == 0u),
                           "候选版本失败后必须继续绘制上一有效版本") && ok;
                if (ok)
                    ok = RenderFrame();
                if (ok)
                    ok = Check(pipeline->GetStats(fault_id, stats) && stats.published_revision == requested_revision
                               && !stats.dirty && stats.last_sync_ok && stats.last_status == DynamicMeshStatus::Ok,
                               "故障仅消费一次，下一帧重试必须成功") && ok;
                if (ok)
                    ok = Check(ScanPixels(target, pixels), "故障恢复后读回失败") && ok;
                ok = Check(next_green ? (pixels.dominant_green > 20u && pixels.dominant_red == 0u)
                                      : (pixels.dominant_red > 20u && pixels.dominant_green == 0u),
                           "重试成功后必须切换到新版本画面") && ok;
                expected_revision = requested_revision;
                expect_green = next_green;
            }
            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.owned_rows <= rows_before_cycles + 1u,
                       "故障回滚不得泄漏版本参数行") && ok;
            if (ok)
                ok = Check(pipeline->RemoveMesh(fault_id), "故障注入测试移除失败") && ok;
            if (ok)
                ok = RenderFrame();
            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.pending_retirement == 0u && pipe.live_versions == 0u
                       && !pipeline->GetStats(fault_id, stats) && pipe.record_count == 0u,
                       "故障注入测试退休后不得残留资源或记录") && ok;
        }

        // dpub：挂载记录独立于旧手工记录；旧完整版本保留，过时候选不写回，清空/禁用可恢复。
        if (ok)
        {
            GLogInfo(u8"[DynamicMeshGPU] begin sc-dpub mount publication checks");
            Entity *mounted_entity = world->CreateEntity<Entity>("DynamicMeshMountGPU");
            DynamicMeshComponent *mounted = mounted_entity
                ? mounted_entity->AddComponent<DynamicMeshComponent>() : nullptr;
            ok = Check(mounted != nullptr, "挂载组件创建失败") && ok;
            const ComponentRow::Identity mount_id = mounted
                ? mounted->GetIdentity(ComponentType::DynamicMesh) : ComponentRow::Identity{};
            const TransformID mount_transform_id = mounted_entity
                ? world->Spatial().CreateTransform(mounted_entity->GetEntityID(), Mobility::Movable)
                : INVALID_TRANSFORM_ID;
            TransformAccessor mount_transform = world->Spatial().GetTransform(mount_transform_id);
            ok = Check(IsValidTransformID(mount_transform_id) && mount_transform.IsValid(),
                       "挂载宿主变换创建失败") && ok;
            ok = Check(mounted && SetMountTriangle(mounted, false) == DynamicMeshStatus::Ok
                       && pipeline->ObserveMountedComponent(mount_id),
                       "挂载动态网格输入失败") && ok;

            if (ok)
                ok = RenderFrame() && ok;
            DynamicMeshMountStats mstats{};
            auto *first_mount_version = DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id);
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && mstats.published_revision == 2u && mstats.requested_revision == 2u
                       && mstats.drawable && mstats.transform_bound && mstats.last_sync_ok
                       && mstats.build_attempts == 1u && first_mount_version != nullptr,
                       "挂载记录首版发布失败") && ok;
            if (ok)
                ok = Check(ScanPixels(target, pixels), "挂载首帧读回失败") && ok;
            ok = Check(pixels.dominant_red > 20u && pixels.dominant_green == 0u,
                       "挂载首版必须绘制红色三角形") && ok;

            DomainMountStatus domain_status = world->QueryDomainMount(
                mounted_entity->GetEntityID(), ComponentType::DynamicMesh);
            ok = Check(domain_status.state == DomainMountState::Published
                       && domain_status.reason == DomainQueryReason::None
                       && domain_status.record_exists && domain_status.drawable
                       && !domain_status.dirty
                       && domain_status.requested_revision == 2u
                       && domain_status.published_revision == 2u
                       && domain_status.pipeline_revision == 2u,
                       "域查询必须读取同代真实挂载记录") && ok;

            // 移动只更新变换绑定与剔除，不得重建几何五成员或上传新版本。
            DynamicMeshPipelineStats pipe_before_move{};
            pipeline->GetPipelineStats(pipe_before_move);
            const uint64_t geometry_creations_before_move = pipe_before_move.version_buffer_creations;
            const uint64_t geometry_attempts_before_move = mstats.build_attempts;
            mount_transform.SetLocalPosition(glm::vec3(20.0f, 0.0f, 0.0f));
            if (ok)
                ok = RenderFrame() && ok;
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && mstats.culled && mstats.drawable && mstats.transform_bound
                       && DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id) == first_mount_version
                       && mstats.build_attempts == geometry_attempts_before_move,
                       "宿主移动必须更新逐视图剔除且保留同版本") && ok;
            pipeline->GetPipelineStats(pipe_before_move);
            ok = Check(pipe_before_move.version_buffer_creations == geometry_creations_before_move,
                       "宿主移动不得创建/上传几何成员") && ok;

            mount_transform.SetLocalPosition(glm::vec3(0.0f, 0.0f, 0.0f));
            if (ok)
                ok = RenderFrame() && ok;
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && !mstats.culled && mstats.drawable
                       && DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id) == first_mount_version
                       && mstats.build_attempts == geometry_attempts_before_move,
                       "移动回视锥只恢复可见性不得重建版本") && ok;

            // 父级隐藏继承到挂载；隐藏/恢复只撤销或恢复呈现，不触碰几何版本。
            Entity *parent_entity = world->CreateEntity<Entity>("DynamicMeshMountParent");
            const TransformID parent_transform_id = parent_entity
                ? world->Spatial().CreateTransform(parent_entity->GetEntityID(), Mobility::Static)
                : INVALID_TRANSFORM_ID;
            ok = Check(parent_entity && IsValidTransformID(parent_transform_id),
                       "挂载宿主父实体创建失败") && ok;
            if (ok)
                mount_transform.SetParent(parent_transform_id);
            if (ok)
                ok = RenderFrame() && ok;
            if (ok)
            {
                world->Spatial().SetEntityVisible(parent_entity->GetEntityID(), false);
                ok = RenderFrame() && ok;
            }
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && !mstats.visible && !mstats.drawable
                       && DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id) == first_mount_version
                       && mstats.build_attempts == geometry_attempts_before_move,
                       "父级隐藏必须暂停挂载呈现且不重建几何") && ok;
            domain_status = world->QueryDomainMount(
                mounted_entity->GetEntityID(), ComponentType::DynamicMesh);
            ok = Check(domain_status.state == DomainMountState::Published
                       && domain_status.record_exists && !domain_status.drawable
                       && !domain_status.dirty
                       && domain_status.published_revision == 2u,
                       "隐藏只影响旧版 drawable，不影响已完成请求状态") && ok;
            if (ok)
            {
                world->Spatial().SetEntityVisible(parent_entity->GetEntityID(), true);
                ok = RenderFrame() && ok;
            }
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && mstats.visible && mstats.drawable
                       && DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id) == first_mount_version
                       && mstats.build_attempts == geometry_attempts_before_move,
                       "父级恢复可见必须恢复挂载呈现且不重建几何") && ok;
            pipeline->GetPipelineStats(pipe_before_move);
            ok = Check(pipe_before_move.version_buffer_creations == geometry_creations_before_move,
                       "隐藏恢复不得创建/上传几何成员") && ok;

            // 资源失败保留旧完整版本与最新失败原因；无状态变化不重复重试。
            if (ok)
                ok = Check(SetMountTriangle(mounted, true) == DynamicMeshStatus::Ok,
                           "挂载新请求构造失败") && ok;
            const uint64_t new_request_revision = mounted ? mounted->requested_revision : 0u;
            if (ok)
                ok = Check(pipeline->ObserveMountedComponent(mount_id), "挂载更新观测失败") && ok;
            pipeline->InjectNextVersionFaultForTesting(
                DynamicMeshRenderPipeline::FaultInjection::AfterBufferAllocation);
            if (ok)
                ok = RenderFrame() && ok;
            auto *retained_version = DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id);
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && mstats.requested_revision == new_request_revision
                       && mstats.published_revision == 2u
                       && mstats.last_failure == DynamicMeshMountFailure::ResourceUnavailable
                       && mstats.retry_waiting && mstats.build_attempts == 2u
                       && mstats.drawable && retained_version == first_mount_version,
                       "资源失败必须保留旧完整版本与失败原因") && ok;
            if (ok)
                ok = Check(ScanPixels(target, pixels), "资源失败后读回失败") && ok;
            ok = Check(pixels.dominant_red > 20u && pixels.dominant_green == 0u,
                       "候选失败期间继续绘制旧红色版本") && ok;
            pipeline->RunBuild();
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && mstats.build_attempts == 2u,
                       "无状态变化不得自行重试挂载失败") && ok;

            pipeline->NotifyGeometryResourceStateChanged();
            if (ok)
                ok = RenderFrame() && ok;
            auto *second_mount_version = DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id);
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && mstats.published_revision == new_request_revision
                       && mstats.last_failure == DynamicMeshMountFailure::None
                       && mstats.last_sync_ok && mstats.drawable && mstats.build_attempts == 3u
                       && second_mount_version != nullptr && second_mount_version != first_mount_version,
                       "资源状态变化后重试最新请求并切换新版本") && ok;
            if (ok)
                ok = Check(ScanPixels(target, pixels), "资源恢复后读回失败") && ok;
            ok = Check(pixels.dominant_green > 20u && pixels.dominant_red == 0u,
                       "重试成功后必须切换到绿色新版本") && ok;

            // 过时候选：Prepare 后宿主请求改变，Publish 必须丢弃，不得写回旧请求。
            if (ok)
                ok = Check(SetMountTriangle(mounted, false) == DynamicMeshStatus::Ok,
                           "过时测试请求构造失败") && ok;
            const uint64_t stale_request_revision = mounted ? mounted->requested_revision : 0u;
            if (ok)
                ok = Check(pipeline->ObserveMountedComponent(mount_id), "过时测试观测失败") && ok;
            MountStaleHookState hook_state{};
            hook_state.component = mounted;
            DynamicMeshTestAccess::SetMountBeforePublishHook(*pipeline, MutateMountRequestBeforePublish, &hook_state);
            pipeline->RunBuild();
            DynamicMeshTestAccess::SetMountBeforePublishHook(*pipeline, nullptr, nullptr);
            auto *after_stale = DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id);
            ok = Check(hook_state.status == DynamicMeshStatus::Ok
                       && pipeline->GetMountStats(mount_id, mstats)
                       && mstats.requested_revision == stale_request_revision
                       && mstats.published_revision == new_request_revision
                       && mstats.pending_build && after_stale == second_mount_version,
                       "过时候选不得写回记录或替换旧版本") && ok;

            const uint64_t newest_request_revision = mounted ? mounted->requested_revision : 0u;
            pipeline->RunBuild();
            auto *third_mount_version = DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id);
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && mstats.requested_revision == newest_request_revision
                       && mstats.published_revision == newest_request_revision
                       && mstats.requested_revision == stale_request_revision + 1u
                       && mstats.last_failure == DynamicMeshMountFailure::None
                       && third_mount_version != nullptr && third_mount_version != second_mount_version,
                       "丢弃过时候选后下一轮只发布最新请求") && ok;

            // 清空立即撤销并退休旧版；禁用保留输入，恢复后重建同一请求。
            if (ok)
                ok = Check(mounted->Clear() == DynamicMeshStatus::Ok, "挂载清空失败") && ok;
            const uint64_t clear_revision = mounted ? mounted->requested_revision : 0u;
            if (ok)
                ok = Check(pipeline->ObserveMountedComponent(mount_id), "挂载清空观测失败") && ok;
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && mstats.requested_revision == clear_revision
                       && mstats.published_revision == clear_revision
                       && !mstats.drawable && mstats.cpu_vertex_count == 0u
                       && DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id) == nullptr,
                       "合法清空必须立即撤销挂载呈现") && ok;
            domain_status = world->QueryDomainMount(
                mounted_entity->GetEntityID(), ComponentType::DynamicMesh);
            ok = Check(domain_status.state == DomainMountState::Published
                       && domain_status.reason == DomainQueryReason::EmptyInput
                       && domain_status.record_exists && !domain_status.drawable
                       && !domain_status.dirty
                       && domain_status.published_revision == clear_revision,
                       "空集必须报告 EmptyInput 且不可绘制") && ok;
            for (uint32_t frame = 0u; ok && frame < 8u; ++frame)
            {
                if (!RenderFrame())
                    ok = false;
                if (pipeline->GetMountStats(mount_id, mstats) && mstats.retirement_pending == 0u)
                    break;
            }

            if (ok)
                ok = Check(SetMountTriangle(mounted, true) == DynamicMeshStatus::Ok,
                           "禁用保留测试构造失败") && ok;
            const uint64_t retain_revision = mounted ? mounted->requested_revision : 0u;
            if (ok)
                ok = RenderFrame() && ok;
            if (ok)
                ok = Check(pipeline->GetMountStats(mount_id, mstats)
                           && mstats.published_revision == retain_revision && mstats.drawable,
                           "禁用前版本发布失败") && ok;
            if (ok)
            {
                mounted->enabled = false;
                ok = Check(pipeline->ObserveMountedComponent(mount_id), "禁用观测失败") && ok;
            }
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && !mstats.enabled && !mstats.drawable && mstats.cpu_vertex_count == 3u
                       && mstats.requested_revision == retain_revision
                       && DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id) == nullptr,
                       "禁用必须撤销呈现并保留作者输入") && ok;
            domain_status = world->QueryDomainMount(
                mounted_entity->GetEntityID(), ComponentType::DynamicMesh);
            ok = Check(domain_status.state == DomainMountState::Disabled
                       && domain_status.reason == DomainQueryReason::Disabled
                       && !domain_status.drawable,
                       "禁用挂载在域查询中报告 Disabled") && ok;
            if (ok)
            {
                mounted->enabled = true;
                ok = Check(pipeline->ObserveMountedComponent(mount_id), "恢复观测失败") && ok;
            }
            if (ok)
                ok = RenderFrame() && ok;
            ok = Check(pipeline->GetMountStats(mount_id, mstats)
                       && mstats.enabled && mstats.published_revision == retain_revision
                       && mstats.drawable && mstats.build_attempts >= 2u
                       && DynamicMeshTestAccess::MountCurrentVersion(*pipeline, mount_id) != nullptr,
                       "禁用保留输入恢复后必须重建可绘制版本") && ok;
            domain_status = world->QueryDomainMount(
                mounted_entity->GetEntityID(), ComponentType::DynamicMesh);
            ok = Check(domain_status.state == DomainMountState::Published
                       && domain_status.record_exists && domain_status.drawable
                       && !domain_status.dirty
                       && domain_status.published_revision == retain_revision,
                       "恢复后域查询必须反映真实发布记录") && ok;

            // 卸载撤销全部挂载状态并归还 GPU 版本。
            if (mounted)
                mounted_entity->RemoveComponent<DynamicMeshComponent>();
            ok = Check(!pipeline->ObserveMountedComponent(mount_id), "卸载后旧身份必须失效") && ok;
            ok = Check(!pipeline->GetMountStats(mount_id, mstats), "卸载后挂载记录必须消失") && ok;
            for (uint32_t frame = 0u; ok && frame < 8u; ++frame)
            {
                ok = RenderFrame() && ok;
                pipeline->GetPipelineStats(pipe);
                if (pipe.pending_retirement == 0u && pipe.live_versions == 0u)
                    break;
            }
            ok = Check(pipe.pending_retirement == 0u && pipe.live_versions == 0u,
                       "挂载版本退休后不得残留 GPU 版本") && ok;
        }

        // Shutdown 不得仅凭 WaitIdle 销毁仍被已录制未提交命令引用的版本。
        if (ok)
        {
            const uint32_t shutdown_id = pipeline->CreateMesh("ShutdownRecordedUse");
            ok = Check(shutdown_id != 0u && pipeline->PublishMerged(shutdown_id, &parts[1], 1u),
                       "关闭证据测试创建失败") && ok;
            if (ok)
                ok = RenderFrame();
            auto *held = DynamicMeshTestAccess::CurrentVersion(*pipeline, shutdown_id);
            ok = Check(held != nullptr && held->command_buffer != nullptr,
                       "关闭证据测试未生成版本") && ok;

            ::hgl::render::vulkan::Device *vk_device = graphics ? graphics->GetDevice() : nullptr;
            ::hgl::render::vulkan::RenderCmdBuffer *cmd = vk_device
                ? vk_device->CreateRenderCommandBuffer(::hgl::render::vulkan::ObjectNameBuilder("DynamicShutdownHoldCmd")) : nullptr;
            ok = Check(cmd != nullptr, "关闭证据测试命令单元创建失败") && ok;

            bool recorded = false;
            if (ok && held)
                recorded = cmd->Begin()
                    && ecs::detail::RecordBufferReadUse(cmd, held->command_buffer->GetResourceIdentity(),
                                                        "DynamicMesh:shutdown-hold")
                    && cmd->End();
            ok = Check(recorded, "关闭前必须成功录制对版本缓冲的读取用途") && ok;

            if (ok)
                pipeline->Shutdown();
            ok = Check(pipeline->IsShutdownDeferred(),
                       "仅等待已提交工作不得放行已录制未提交命令的资源退休") && ok;
            pipeline->GetPipelineStats(pipe);
            ok = Check(pipe.live_versions >= 1u && held && held->command_buffer != nullptr,
                       "关闭推迟后版本及其 GPU 缓冲必须保留") && ok;

            if (cmd)
            {
                ok = Check(cmd->ConfirmUseReset("dynamic-shutdown-complete").Ok(),
                           "关闭证据测试命令用途释放失败") && ok;
                delete cmd;
            }
            // 让渲染目标各槽命令单元也完成回收；已关闭的版本会拒绝新用途，只推进证据收敛。
            for (uint32_t frame = 0u; ok && frame < 8u; ++frame)
                ok = RenderFrame() && ok;
            if (ok)
                pipeline->Shutdown();
            ok = Check(!pipeline->IsShutdownDeferred(), "录制用途释放后重试关闭必须成功") && ok;
        }
    }

    // ── F6 复合模式受控真机验收：公开入口拒绝，测试友元入口可运行完整生命周期 ──
    if (ok)
    {
        OffscreenWorldDesc cdesc;
        cdesc.width = kSize;
        cdesc.height = kSize;
        cdesc.name = "DynamicMeshCompositeProbe";
        cdesc.resource_prefix = "DynamicMeshCompositeProbe";
        cdesc.has_depth = true;
        composite_host = OffscreenWorld::Create(graphics, app.GetECSContext(), cdesc).release();

        ECSContext *cworld = composite_host ? composite_host->GetWorld() : nullptr;
        IRenderTarget *ctarget = composite_host ? composite_host->GetRenderTarget() : nullptr;
        ok = Check(cworld && ctarget, "复合模式离屏世界创建失败") && ok;

        DynamicMeshRenderPipeline *cpipeline = nullptr;
        CameraComponent *ccamera = nullptr;
        if (ok)
        {
            EnsureCoreEcsSystems(cworld, ctarget);
            Entity *ce = cworld->CreateEntity<Entity>("DynamicMeshCompositeCamera");
            ccamera = ce ? cworld->GetOrCreateCamera(ce) : nullptr;
            cpipeline = dynamic_cast<DynamicMeshRenderPipeline *>(
                cworld->PipelineRegistry().Get(DynamicMeshRenderPipeline::kName));
            ok = Check(ccamera != nullptr && cpipeline != nullptr, "复合模式相机或管线创建失败") && ok;
        }

        if (ok && ccamera && cpipeline)
        {
            ok = Check(!cpipeline->SetVersionUseMode(DynamicMeshRenderPipeline::VersionUseMode::Composite),
                       "复合模式公开入口在受控验收前必须继续拒绝") && ok;
            ok = Check(DynamicMeshTestAccess::SetVersionUseModeForTesting(
                           *cpipeline, DynamicMeshRenderPipeline::VersionUseMode::Composite)
                       && cpipeline->GetVersionUseMode() == DynamicMeshRenderPipeline::VersionUseMode::Composite,
                       "测试受控入口必须可在发布前设置复合模式") && ok;

            TargetPassRequest creq{};
            ccamera->control_mode = CameraControlMode::Free;
            ccamera->custom_matrices = true;
            ccamera->position = math::Vector3f(0.0f, 12.0f, 0.0f);
            ccamera->forward = math::Vector3f(0.0f, -1.0f, 0.0f);
            ccamera->right = math::Vector3f(-1.0f, 0.0f, 0.0f);
            ccamera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
            ccamera->yaw = -90.0f;
            ccamera->pitch = 0.0f;
            ccamera->is_main_camera = true;
            ccamera->viewport_info = ctarget->GetViewportInfo();
            ccamera->custom_view = math::LookAtMatrix(
                ccamera->position, math::Vector3f(0.0f, 0.0f, 0.0f), ccamera->world_up);
            ccamera->custom_projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);
            creq.target = ctarget;
            creq.camera = ccamera;
            creq.delta_time = 0.016f;
            creq.use_target_clear = false;
            creq.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);

            auto RenderCompositeFrame = [&]() -> bool
            {
                return Check(cworld->RenderTo(creq), "复合模式 RenderTo 失败");
            };

            const uint32_t cmesh = cpipeline->CreateMesh("CompositeProbe");
            ok = Check(cmesh != 0u, "复合模式创建网格失败") && ok;

            const DynamicMeshVertex red_v[3] = {
                MakeVertex(-1.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
                MakeVertex( 1.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f),
                MakeVertex( 0.0f, 0.0f,  1.0f, 1.0f, 0.0f, 0.0f),
            };
            const uint32_t ci[3] = { 0u, 1u, 2u };
            DynamicMeshPart red_part{};
            red_part.vertices = red_v;
            red_part.vertex_count = 3u;
            red_part.indices = ci;
            red_part.index_count = 3u;

            ok = Check(cpipeline->PublishMerged(cmesh, &red_part, 1u), "复合模式首次发布失败") && ok;
            if (ok)
                ok = RenderCompositeFrame() && ok;
            auto *cver = DynamicMeshTestAccess::CurrentVersion(*cpipeline, cmesh);
            ok = Check(cver != nullptr && cver->composite && cver->version_credential.IsValid(),
                       "复合模式必须生成带真实凭据的复合版本") && ok;
            ::hgl::render::vulkan::ResourceVersionCredential old_credential;
            if (cver)
                old_credential = cver->version_credential;
            PixelStats cp{};
            ok = Check(ScanPixels(ctarget, cp), "复合模式首帧读回失败") && ok;
            ok = Check(cp.dominant_red > 20u, "复合模式首帧必须绘制红色几何") && ok;

            const DynamicMeshVertex green_v[3] = {
                MakeVertex(-1.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f),
                MakeVertex( 1.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f),
                MakeVertex( 0.0f, 0.0f,  1.0f, 0.0f, 1.0f, 0.0f),
            };
            DynamicMeshPart green_part = red_part;
            green_part.vertices = green_v;
            ok = Check(cpipeline->PublishMerged(cmesh, &green_part, 1u), "复合模式更新发布失败") && ok;
            if (ok)
                ok = RenderCompositeFrame() && ok;
            DynamicMeshStats cstats{};
            ok = Check(cpipeline->GetStats(cmesh, cstats) && cstats.retirement_pending >= 1u,
                       "复合模式切换后旧版本必须进入待退休") && ok;
            ok = Check(ScanPixels(ctarget, cp), "复合模式更新后读回失败") && ok;
            ok = Check(cp.dominant_green > 20u && cp.dominant_red == 0u,
                       "复合模式必须绘制最新绿色版本") && ok;

            DynamicMeshPipelineStats cpipe{};
            for (uint32_t frame = 0u; ok && frame < 8u; ++frame)
            {
                cpipeline->GetPipelineStats(cpipe);
                if (cpipe.pending_retirement == 0u)
                    break;
                ok = RenderCompositeFrame() && ok;
            }
            cpipeline->GetPipelineStats(cpipe);
            ok = Check(cpipe.pending_retirement == 0u && cpipe.live_versions == 1u,
                       "复合模式旧版本必须在证据收敛后回收") && ok;

            // 回池后旧版本凭据必须失效。
            ::hgl::render::vulkan::Device *cdevice = DynamicMeshTestAccess::Device(*cpipeline);
            if (cdevice)
            {
                ::hgl::render::vulkan::ResourceUseIndexAccess cindex = cdevice->GetDevAttr()->AcquireUseIndexForRetirement();
                if (Check(cindex.Get() != nullptr, "复合模式必须取得设备用途索引"))
                {
                    ResourceUseSet probe_set;
                    CommandOwner probe_owner{};
                    probe_owner.id = 18881u;
                    probe_owner.generation = 1u;
                    ResourceUseSetOptions probe_opts;
                    probe_opts.initial_reserve = 8u;
                    probe_opts.hard_budget = 0u;
                    Check(probe_set.Open(probe_owner, probe_opts, true, "composite-cred-probe")
                          && probe_set.BeginRecording().Ok(), "复合模式凭据探针集合必须打开");
                    probe_set.BindUseIndex(cindex.Get());
                    ResourceLease stale_lease;
                    const FrameDiag stale = DynamicMeshTestAccess::Authority(*cpipeline).AcquireUse(
                        old_credential, probe_set, ResourceUsage::Read, stale_lease);
                    ok = Check(stale.status == FrameSubmitStatus::Invalid && !stale_lease.IsValid(),
                               "复合模式回收后旧版本凭据必须失效") && ok;
                    probe_set.RequestDiscard("composite-cred-probe");
                    probe_set.ConfirmDiscard(probe_owner, "composite-cred-probe");
                }
            }

            ok = Check(cpipeline->RemoveMesh(cmesh), "复合模式移除网格失败") && ok;
            for (uint32_t frame = 0u; ok && frame < 8u; ++frame)
            {
                ok = RenderCompositeFrame() && ok;
                cpipeline->GetPipelineStats(cpipe);
                if (cpipe.pending_retirement == 0u && cpipe.live_versions == 0u)
                    break;
            }
            ok = Check(cpipe.pending_retirement == 0u && cpipe.live_versions == 0u,
                       "复合模式移除后版本必须回收") && ok;
            ok = Check(ScanPixels(ctarget, cp), "复合模式移除后读回失败") && ok;
            ok = Check(cp.nonblack == 0u, "复合模式移除后不得继续绘制") && ok;

            // 池复用：同容量新版本应复用回池缓冲并取得新凭据。
            const uint64_t creations_before_reuse = cpipe.version_buffer_creations;
            const uint32_t reuse_id = cpipeline->CreateMesh("CompositeReuse");
            ok = Check(reuse_id != 0u && cpipeline->PublishMerged(reuse_id, &red_part, 1u),
                       "复合模式回池复用创建失败") && ok;
            if (ok)
                ok = RenderCompositeFrame() && ok;
            auto *reuse_version = DynamicMeshTestAccess::CurrentVersion(*cpipeline, reuse_id);
            ok = Check(reuse_version != nullptr && reuse_version->composite
                       && reuse_version->version_credential.IsValid(),
                       "复合模式回池复用必须生成新复合版本与有效凭据") && ok;
            if (ok)
            {
                cpipeline->GetPipelineStats(cpipe);
                ok = Check(cpipe.version_buffer_creations == creations_before_reuse,
                           "复合模式回池复用不得重新创建同容量 GPU 缓冲") && ok;
                ok = Check(cpipeline->RemoveMesh(reuse_id), "复合模式复用网格移除失败") && ok;
                for (uint32_t frame = 0u; ok && frame < 8u; ++frame)
                {
                    ok = RenderCompositeFrame() && ok;
                    cpipeline->GetPipelineStats(cpipe);
                    if (cpipe.pending_retirement == 0u && cpipe.live_versions == 0u)
                        break;
                }
                ok = Check(cpipe.pending_retirement == 0u && cpipe.live_versions == 0u,
                           "复合模式复用版本必须正常回收") && ok;
            }

            cpipeline->Shutdown();
            ok = Check(!cpipeline->IsShutdownDeferred(), "复合模式 Shutdown 不得推迟") && ok;
        }
    }

    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "PrepareClose 未通过") && ok;
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError(u8"[DynamicMeshGPU] DestroyDependents 失败：%s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    if (composite_host)
    {
        AnsiString reason;
        if (!composite_host->DestroyDependents(reason))
        {
            GLogError(u8"[DynamicMeshGPU] 复合世界 DestroyDependents 失败：%s", reason.c_str());
            composite_host.Discard();
            ok = false;
        }
    }
    ok = Check(app.Close().IsTerminalSuccess(), "应用关闭未达终态") && ok;

    if (ok && g_failed == 0)
    {
        GLogInfo(u8"=== TestDynamicMeshGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestDynamicMeshGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}

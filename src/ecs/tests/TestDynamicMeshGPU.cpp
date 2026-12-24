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

    struct MountedProbe
    {
        ECSContext *world = nullptr;
        DynamicMeshRenderPipeline *pipeline = nullptr;
        Entity *entity = nullptr;
        DynamicMeshComponent *component = nullptr;
        ComponentRow::Identity id{};

        bool Create(ECSContext *in_world, DynamicMeshRenderPipeline *in_pipeline, const char *name)
        {
            world = in_world;
            pipeline = in_pipeline;
            entity = world ? world->CreateEntity<Entity>(name) : nullptr;
            component = entity ? entity->AddComponent<DynamicMeshComponent>() : nullptr;
            if (!component)
                return false;
            id = component->GetIdentity(ComponentType::DynamicMesh);
            return pipeline && pipeline->ObserveMountedComponent(id);
        }

        bool PublishMerged(const DynamicMeshPart *parts, const uint32_t count)
        {
            return component && pipeline
                && component->Merge(parts, count) == DynamicMeshStatus::Ok
                && pipeline->ObserveMountedComponent(id);
        }

        bool PublishData(const DynamicMeshData &data)
        {
            return component && pipeline
                && component->Set(data.GetVertices(), data.GetVertexCount(),
                                  data.GetIndices(), data.GetIndexCount()) == DynamicMeshStatus::Ok
                && pipeline->ObserveMountedComponent(id);
        }

        bool Remove()
        {
            if (!world || !entity)
                return false;
            world->DestroyEntity(entity);
            entity = nullptr;
            component = nullptr;
            return true;
        }

        bool GetStats(DynamicMeshMountStats &out) const
        {
            return pipeline && pipeline->GetMountStats(id, out);
        }

        auto CurrentVersion() const
        {
            return pipeline ? DynamicMeshTestAccess::MountCurrentVersion(*pipeline, id) : nullptr;
        }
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
        ok = Check(EnsureSystemGroupSystems(world, SystemGroupID::DynamicMesh, target),
                   "DynamicMesh 系统组按需安装失败") && ok;

        Entity *camera_entity = world->CreateEntity<Entity>("DynamicMeshCamera");
        camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        ok = Check(camera != nullptr, "相机创建失败") && ok;

        pipeline = dynamic_cast<DynamicMeshRenderPipeline *>(
            world->PipelineRegistry().Get(DynamicMeshRenderPipeline::kName));
        ok = Check(pipeline != nullptr, "按需安装 DynamicMesh 组后管线必须注册") && ok;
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

        MountedProbe probe;
        DynamicMeshPipelineStats pipe{};
        ok = Check(probe.Create(world, pipeline, "MergedProbe"), "创建挂载动态网格失败") && ok;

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
        parts[0] = { part_a, 3u, part_a_indices, 3u };
        parts[1] = { part_b, 3u, part_b_indices, 3u };

        ok = Check(probe.PublishMerged(parts, 2u), "首次合并发布失败") && ok;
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

        DynamicMeshMountStats stats{};
        PixelStats pixels{};
        ok = Check(probe.GetStats(stats) && stats.mounted && stats.drawable && !stats.pending_build
                   && stats.last_sync_ok && stats.transform_bound,
                   "首帧必须完成 CPU→GPU 同步") && ok;
        ok = Check(stats.draw_vertex_count == 6u && stats.draw_index_count == 6u && stats.draw_groups == 1u,
                   "合并后的有效数量与组数必须一致") && ok;
        ok = Check(stats.gpu_vertex_capacity >= 256u && stats.gpu_index_capacity >= 384u,
                   "首帧必须分配容量粒度的 GPU 资源") && ok;
        ok = Check(stats.requested_revision == 2u && stats.published_revision == 2u,
                   "首次发布版本必须一致") && ok;
        ok = Check(probe.CurrentVersion() != nullptr, "首帧必须创建不可变版本") && ok;
        ok = Check(std::fabs(stats.bounds.aabb.GetMin().x + 2.0f) < 1e-5f
                   && std::fabs(stats.bounds.aabb.GetMax().y) < 1e-5f
                   && std::fabs(stats.bounds.aabb.GetMin().z + 1.0f) < 1e-5f
                   && std::fabs(stats.bounds.aabb.GetMax().z - 1.0f) < 1e-5f,
                   "动态网格统计的包围盒必须与合并数据一致") && ok;
        ok = Check(ScanPixels(target, pixels), "首次绘制读回失败") && ok;
        ok = Check(pixels.nonblack > 200u && pixels.dominant_red > 20u && pixels.dominant_green > 20u,
                   "两个部件的顶点颜色都必须可见") && ok;
        GLogInfo(u8"[DynamicMeshGPU] merged pixels nonblack=%u red=%u green=%u",
                 pixels.nonblack, pixels.dominant_red, pixels.dominant_green);

        // 同一容量内更新并缩小：只保留绿色部件，旧红色部件不得残留。
        if (ok)
            ok = Check(probe.PublishMerged(&parts[1], 1u), "同容量更新发布失败") && ok;
        if (ok)
            ok = RenderFrame();
        if (ok)
            ok = Check(probe.GetStats(stats), "取得更新后统计失败") && ok;
        ok = Check(stats.published_revision == 3u && stats.draw_index_count == 3u,
                   "同容量更新后版本和有效索引数必须更新") && ok;
        ok = Check(stats.gpu_index_capacity == 384u && stats.retirement_pending >= 1u,
                   "同容量版本保持既有容量粒度并保留旧版本退休责任") && ok;
        ok = Check(ScanPixels(target, pixels), "更新后读回失败") && ok;
        ok = Check(pixels.nonblack > 80u && pixels.dominant_green > 20u && pixels.dominant_red == 0u,
                   "缩小更新后只能绘制新版本内容") && ok;

        // 空网格：立即撤销呈现，不得残留上一版本图形。
        if (ok)
            ok = Check(probe.PublishMerged(nullptr, 0u), "发布空网格失败") && ok;
        if (ok)
            ok = RenderFrame();
        if (ok)
            ok = Check(probe.GetStats(stats), "取得空网格统计失败") && ok;
        ok = Check(stats.published_revision == 4u && !stats.drawable && stats.draw_index_count == 0u
                   && stats.draw_groups == 0u, "空网格必须标明不可绘制并消费版本") && ok;
        if (ok)
        {
            ok = Check(ScanPixels(target, pixels), "空网格读回失败") && ok;
            ok = Check(pixels.nonblack == 0u, "空网格不得绘制旧几何") && ok;
        }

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
                ok = Check(probe.PublishData(big), "发布大网格失败") && ok;
            if (ok)
                ok = RenderFrame();
            if (ok)
                ok = Check(probe.GetStats(stats), "取得扩容后统计失败") && ok;
            ok = Check(stats.published_revision == 5u && stats.gpu_vertex_capacity >= 512u
                       && stats.gpu_index_capacity >= 768u, "超容量发布必须扩容 GPU 缓冲") && ok;
            ok = Check(stats.draw_vertex_count == 390u && stats.draw_index_count == 390u
                       && stats.draw_groups == 3u && stats.drawable && stats.last_sync_ok,
                       "扩容后的有效数量与 192 组边界必须正确") && ok;
            ok = Check(ScanPixels(target, pixels) && pixels.nonblack > 1000u,
                       "扩容后的网格必须绘制") && ok;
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
            DynamicMeshPart far_part{ far_tri, 3u, tri_indices, 3u };
            ok = Check(probe.PublishMerged(&far_part, 1u), "发布视野外网格失败") && ok;
            if (ok)
                ok = RenderFrame();
            if (ok)
                ok = Check(probe.GetStats(stats), "取得视野外统计失败") && ok;
            ok = Check(stats.drawable && stats.culled, "视野外网格必须按当前包围盒剔除") && ok;
            ok = Check(ScanPixels(target, pixels) && pixels.nonblack == 0u,
                       "视野外网格不得产生像素") && ok;

            if (ok)
                ok = Check(probe.PublishMerged(&parts[1], 1u), "发布回到视野内的网格失败") && ok;
            if (ok)
                ok = RenderFrame();
            if (ok)
                ok = Check(probe.GetStats(stats), "取得回到视野内统计失败") && ok;
            ok = Check(stats.drawable && !stats.culled, "包围盒更新到视野内后必须重新可见") && ok;
            ok = Check(ScanPixels(target, pixels) && pixels.nonblack > 80u,
                       "包围盒不得沿用旧范围误剔除新网格") && ok;
        }

        // 多条动态挂载同时可绘制：每条都必须读到自己的 command 行（gl_DrawID==0）。
        if (ok)
        {
            MountedProbe probe_b, probe_c;
            ok = Check(probe_b.Create(world, pipeline, "MultiRecordB")
                       && probe_c.Create(world, pipeline, "MultiRecordC"), "多条动态网格创建失败") && ok;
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
            DynamicMeshPart red_part{ red_tri, 3u, tri_idx, 3u };
            DynamicMeshPart blue_part{ blue_tri, 3u, tri_idx, 3u };
            ok = Check(probe_b.PublishMerged(&red_part, 1u)
                       && probe_c.PublishMerged(&blue_part, 1u), "发布多条动态网格失败") && ok;
            if (ok)
                ok = RenderFrame();
            DynamicMeshMountStats stats_b{}, stats_c{};
            ok = Check(probe_b.GetStats(stats_b) && probe_c.GetStats(stats_c),
                       "取得多条动态网格统计失败") && ok;
            ok = Check(stats_b.drawable && stats_c.drawable && stats_b.draw_groups == 1u
                       && stats_c.draw_groups == 1u && stats_b.published_revision == 2u
                       && stats_c.published_revision == 2u,
                       "多条动态网格必须在同一帧各自完成同步") && ok;
            ok = Check(ScanPixels(target, pixels)
                       && pixels.dominant_red > 20u && pixels.dominant_green > 20u
                       && pixels.dominant_blue > 20u,
                       "同帧三条动态网格必须分别显示自己的颜色与命令") && ok;

            ok = Check(probe_b.Remove() && probe_c.Remove(), "移除多条动态网格失败") && ok;
            ok = Check(!probe_b.GetStats(stats_b) && !probe_c.GetStats(stats_c),
                       "移除后挂载记录必须立即消失") && ok;
            pipeline->GetPipelineStats(pipe);
            ok = Check(pipe.pending_retirement >= 1u, "移除后旧版本必须等待用途证据退休") && ok;
            if (ok)
                ok = RenderFrame();
            ok = Check(ScanPixels(target, pixels)
                       && pixels.dominant_red == 0u && pixels.dominant_blue == 0u
                       && pixels.dominant_green > 20u,
                       "移除两条记录后仅保留未移除的绿色动态网格") && ok;
            for (uint32_t frame = 0u; frame < 8u && pipe.pending_retirement != 0u; ++frame)
            {
                ok = RenderFrame() && ok;
                pipeline->GetPipelineStats(pipe);
            }
            ok = Check(pipe.pending_retirement == 0u, "后续帧证明完成后旧资源应已退出退休队列") && ok;
        }

        // 组边界：189/192/195 个索引的组数与容量。
        if (ok)
        {
            MountedProbe probe_d;
            ok = Check(probe_d.Create(world, pipeline, "GroupBoundary"), "创建组边界探测网格失败") && ok;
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
            DynamicMeshData boundary_189, boundary_192, boundary_195;
            ok = Check(boundary_189.Set(verts.GetData(), 189u, inds.GetData(), 189u) == DynamicMeshStatus::Ok
                       && boundary_192.Set(verts.GetData(), 195u, exact.GetData(), 192u) == DynamicMeshStatus::Ok
                       && boundary_195.Set(verts.GetData(), 195u, inds.GetData(), 195u) == DynamicMeshStatus::Ok,
                       "构造边界快照失败") && ok;
            if (ok) ok = Check(probe_d.PublishData(boundary_189), "发布189索引边界失败") && ok;
            if (ok) ok = RenderFrame() && ok;
            DynamicMeshMountStats stats_d{};
            ok = Check(probe_d.GetStats(stats_d) && stats_d.drawable && stats_d.draw_groups == 1u
                       && stats_d.draw_index_count == 189u && stats_d.gpu_vertex_capacity == 256u
                       && stats_d.gpu_index_capacity == 384u,
                       "189个索引必须为1组且不扩容") && ok;
            if (ok) ok = Check(probe_d.PublishData(boundary_192), "发布192索引边界失败") && ok;
            if (ok) ok = RenderFrame() && ok;
            ok = Check(probe_d.GetStats(stats_d) && stats_d.drawable && stats_d.draw_groups == 1u
                       && stats_d.draw_index_count == 192u && stats_d.gpu_vertex_capacity == 256u
                       && stats_d.gpu_index_capacity == 384u,
                       "恰好192个索引必须为1组且不扩容") && ok;
            const uint32_t vcap_before = stats_d.gpu_vertex_capacity;
            const uint32_t icap_before = stats_d.gpu_index_capacity;
            if (ok) ok = Check(probe_d.PublishData(boundary_195), "发布195索引边界失败") && ok;
            if (ok) ok = RenderFrame() && ok;
            ok = Check(probe_d.GetStats(stats_d) && stats_d.drawable && stats_d.draw_groups == 2u
                       && stats_d.draw_index_count == 195u && stats_d.draw_vertex_count == 195u
                       && stats_d.published_revision == 4u
                       && stats_d.gpu_vertex_capacity == vcap_before
                       && stats_d.gpu_index_capacity == icap_before,
                       "超出192一个索引必须变为2组且保持同容量") && ok;
            ok = Check(ScanPixels(target, pixels) && pixels.dominant_red > 20u,
                       "组边界网格必须绘制") && ok;
            ok = Check(probe_d.Remove(), "移除组边界网格失败") && ok;
            if (ok)
                ok = RenderFrame() && ok;
            ok = Check(ScanPixels(target, pixels) && pixels.dominant_red == 0u
                       && pixels.dominant_green > 20u,
                       "移除组边界网格后不得残留红色绘制") && ok;
        }

        // 非法输入：应被拒绝，CPU 版本、GPU 有效绘制与上一版本保持一致。
        if (ok)
        {
            uint64_t revision_before = stats.requested_revision;
            if (ok) ok = Check(probe.GetStats(stats), "读取当前版本失败") && ok;
            revision_before = stats.requested_revision;
            uint32_t draw_before = stats.draw_index_count;
            const uint32_t bad_indices[3] = { 0u, 1u, 7u };
            DynamicMeshPart bad_part = parts[1];
            bad_part.indices = bad_indices;
            ok = Check(!probe.PublishMerged(&bad_part, 1u), "非法合并必须被拒绝") && ok;
            if (ok) ok = RenderFrame() && ok;
            ok = Check(probe.GetStats(stats), "取得非法发布后统计失败") && ok;
            ok = Check(stats.last_status == DynamicMeshStatus::IndexOutOfRange, "非法发布应记录索引越界") && ok;
            ok = Check(stats.requested_revision == revision_before
                       && stats.published_revision == revision_before
                       && stats.draw_index_count == draw_before && stats.drawable,
                       "非法发布必须保持上一有效版本") && ok;
            ok = Check(ScanPixels(target, pixels) && pixels.nonblack > 80u
                       && pixels.dominant_green > 20u && pixels.dominant_red == 0u,
                       "非法发布后仍绘制上一有效版本") && ok;
        }

        // 逻辑移除：挂载记录立即失效，旧版本等待用途证据退休。
        if (ok)
            ok = Check(probe.Remove(), "移除动态网格失败") && ok;
        ok = Check(!probe.GetStats(stats), "移除后挂载记录必须立即失效") && ok;
        if (ok)
            ok = RenderFrame() && ok;
        ok = Check(ScanPixels(target, pixels) && pixels.nonblack == 0u, "移除后必须停止绘制") && ok;
        pipeline->GetPipelineStats(pipe);
        for (uint32_t frame = 0u; frame < 8u && pipe.pending_retirement != 0u; ++frame)
        {
            ok = RenderFrame() && ok;
            pipeline->GetPipelineStats(pipe);
        }
        ok = Check(ok && pipe.pending_retirement == 0u, "全部旧版本必须在用途证据收敛后退出退休队列") && ok;
        ok = Check(pipe.live_versions == 0u, "退休后不得残留活动版本") && ok;

        // 多轮同实体重挂/移除：参数行与版本对象复用收敛，旧身份不得伤新挂载。
        const uint64_t rows_before_cycles = pipe.owned_rows;
        Entity *remount_entity = world->CreateEntity<Entity>("RemountCycle");
        for (uint32_t cycle = 0u; ok && cycle < 16u; ++cycle)
        {
            DynamicMeshComponent *component = remount_entity
                ? remount_entity->AddComponent<DynamicMeshComponent>() : nullptr;
            ok = Check(component != nullptr, "同实体重挂组件失败") && ok;
            if (!ok)
                break;
            const ComponentRow::Identity cycle_id = component->GetIdentity(ComponentType::DynamicMesh);
            const uint32_t idx = cycle & 1u;
            ok = Check(component->Set(parts[idx].vertices, 3u, parts[idx].indices, 3u) == DynamicMeshStatus::Ok
                       && pipeline->ObserveMountedComponent(cycle_id), "重挂发布失败") && ok;
            if (!ok)
                break;
            ok = RenderFrame() && ok;
            auto *version = DynamicMeshTestAccess::MountCurrentVersion(*pipeline, cycle_id);
            ok = Check(version != nullptr, "重挂未生成版本") && ok;
            const ComponentRow::Identity old_id = cycle_id;
            remount_entity->RemoveComponent<DynamicMeshComponent>();
            ok = Check(!pipeline->GetMountStats(old_id, stats), "重挂卸载后旧身份必须失效") && ok;
            ok = Check(!pipeline->HandleComponentMountInvalidated(old_id),
                       "旧身份失效通知不得命中已卸载挂载") && ok;
            ok = RenderFrame() && ok;
        }
        if (remount_entity)
            world->DestroyEntity(remount_entity);
        for (uint32_t frame = 0u; frame < 8u; ++frame)
        {
            pipeline->GetPipelineStats(pipe);
            if (pipe.pending_retirement == 0u)
                break;
            ok = RenderFrame() && ok;
        }
        pipeline->GetPipelineStats(pipe);
        ok = Check(ok && pipe.pending_retirement == 0u && pipe.live_versions == 0u
                   && pipe.owned_rows <= rows_before_cycles + 1u,
                   "多轮重挂/移除后不得残留版本且参数行必须复用") && ok;

        // 稳态同容量更新：退休版本 GPU 缓冲回到复用池。
        if (ok)
        {
            MountedProbe reuse;
            ok = Check(reuse.Create(world, pipeline, "BufferReuseProbe"), "缓冲复用测试创建失败") && ok;
            for (uint32_t i = 0u; ok && i < 24u; ++i)
            {
                ok = Check(reuse.PublishMerged(&parts[i & 1u], 1u),
                           "缓冲复用预热发布失败") && ok;
                if (ok) ok = RenderFrame() && ok;
            }
            pipeline->GetPipelineStats(pipe);
            const uint64_t creations_before = pipe.version_buffer_creations;
            ok = Check(ok && pipe.pooled_buffers > 0u,
                       "预热后退休版本缓冲必须进入复用池") && ok;
            for (uint32_t i = 0u; ok && i < 24u; ++i)
            {
                ok = Check(reuse.PublishMerged(&parts[i & 1u], 1u),
                           "缓冲复用更新发布失败") && ok;
                if (ok) ok = RenderFrame() && ok;
            }
            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.version_buffer_creations == creations_before,
                       "稳态同容量更新不得继续创建新的版本 GPU 缓冲") && ok;
            ok = Check(ScanPixels(target, pixels) && pixels.nonblack > 80u
                       && pixels.dominant_green > 20u && pixels.dominant_red == 0u,
                       "复用缓冲后必须绘制最新版本内容且不残留旧颜色") && ok;
            ok = Check(reuse.Remove(), "缓冲复用测试移除失败") && ok;
            for (uint32_t frame = 0u; ok && frame < 8u; ++frame)
            {
                pipeline->GetPipelineStats(pipe);
                if (pipe.pending_retirement == 0u)
                    break;
                ok = RenderFrame() && ok;
            }
            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.pending_retirement == 0u, "缓冲复用测试移除后必须正常退休回收") && ok;
        }

        // 已录制未提交的命令仍引用旧版本：不得提前退休，证据收敛后才释放。
        if (ok)
        {
            MountedProbe hold;
            ok = Check(hold.Create(world, pipeline, "RecordedUseHold")
                       && hold.PublishMerged(&parts[1], 1u), "证据保留测试创建失败") && ok;
            if (ok) ok = RenderFrame() && ok;
            auto *held = hold.CurrentVersion();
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
            if (ok) ok = Check(hold.Remove(), "证据保留测试移除失败") && ok;
            if (ok) ok = RenderFrame() && ok;
            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.pending_retirement >= 1u,
                       "仍有已录制未提交读取时旧版本必须保留") && ok;
            ok = Check(ScanPixels(target, pixels) && pixels.nonblack == 0u,
                       "移除后即使旧版本保活也不得继续绘制") && ok;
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
            if (hold_queue) delete hold_queue;
            if (hold_cmd) delete hold_cmd;
            for (uint32_t frame = 0u; ok && frame < 8u; ++frame)
            {
                pipeline->GetPipelineStats(pipe);
                if (pipe.pending_retirement == 0u)
                    break;
                ok = RenderFrame() && ok;
            }
            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.pending_retirement == 0u,
                       "已录制用途提交并证明完成后旧版本必须退休") && ok;
        }

        // 三阶段版本准备故障注入：任一阶段失败保留旧版本，状态变化后重试成功。
        if (ok)
        {
            MountedProbe fault;
            ok = Check(fault.Create(world, pipeline, "VersionFaultProbe")
                       && fault.PublishMerged(&parts[1], 1u), "故障注入测试创建失败") && ok;
            if (ok) ok = RenderFrame() && ok;
            uint64_t expected_revision = 2u;
            bool expect_green = true;
            const DynamicMeshRenderPipeline::FaultInjection faults[3] = {
                DynamicMeshRenderPipeline::FaultInjection::AfterBufferAllocation,
                DynamicMeshRenderPipeline::FaultInjection::AfterRowAcquisition,
                DynamicMeshRenderPipeline::FaultInjection::CoverageDeclaration
            };
            for (uint32_t i = 0u; ok && i < 3u; ++i)
            {
                const bool next_green = !expect_green;
                ok = Check(fault.PublishMerged(&parts[next_green ? 1u : 0u], 1u),
                           "故障注入测试发布新版本失败") && ok;
                const uint64_t requested_revision = expected_revision + 1u;
                pipeline->InjectNextVersionFaultForTesting(faults[i]);
                if (ok) ok = RenderFrame() && ok;
                ok = Check(fault.GetStats(stats) && stats.requested_revision == requested_revision
                           && stats.published_revision == expected_revision && stats.pending_build
                           && !stats.last_sync_ok && stats.last_status == DynamicMeshStatus::NotValidated
                           && stats.last_failure == DynamicMeshMountFailure::ResourceUnavailable,
                           "候选版本准备失败必须保留旧发布版本与可重试失败原因") && ok;
                ok = Check(ScanPixels(target, pixels)
                           && (expect_green ? (pixels.dominant_green > 20u && pixels.dominant_red == 0u)
                                            : (pixels.dominant_red > 20u && pixels.dominant_green == 0u)),
                           "候选版本失败后必须继续绘制上一有效版本") && ok;
                pipeline->NotifyGeometryResourceStateChanged();
                if (ok) ok = RenderFrame() && ok;
                ok = Check(fault.GetStats(stats) && stats.published_revision == requested_revision
                           && !stats.pending_build && stats.last_sync_ok
                           && stats.last_status == DynamicMeshStatus::Ok
                           && stats.last_failure == DynamicMeshMountFailure::None,
                           "资源状态变化后重试必须成功") && ok;
                ok = Check(ScanPixels(target, pixels)
                           && (next_green ? (pixels.dominant_green > 20u && pixels.dominant_red == 0u)
                                          : (pixels.dominant_red > 20u && pixels.dominant_green == 0u)),
                           "重试成功后必须切换到新版本画面") && ok;
                expected_revision = requested_revision;
                expect_green = next_green;
            }
            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.owned_rows <= rows_before_cycles + 1u,
                       "故障回滚不得泄漏版本参数行") && ok;
            if (ok) ok = Check(fault.Remove(), "故障注入测试移除失败") && ok;
            for (uint32_t frame = 0u; ok && frame < 8u; ++frame)
            {
                pipeline->GetPipelineStats(pipe);
                if (pipe.pending_retirement == 0u)
                    break;
                ok = RenderFrame() && ok;
            }
            pipeline->GetPipelineStats(pipe);
            ok = Check(ok && pipe.pending_retirement == 0u && pipe.live_versions == 0u,
                       "故障注入测试退休后不得残留资源或版本") && ok;
        }

        // dpub：挂载记录完整发布语义；旧完整版本保留，过时候选不写回，清空/禁用可恢复。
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
            MountedProbe shutdown_probe;
            ok = Check(shutdown_probe.Create(world, pipeline, "ShutdownRecordedUse")
                       && shutdown_probe.PublishMerged(&parts[1], 1u),
                       "关闭证据测试创建失败") && ok;
            if (ok)
                ok = RenderFrame();
            auto *held = shutdown_probe.CurrentVersion();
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
            ok = Check(EnsureSystemGroupSystems(cworld, SystemGroupID::DynamicMesh, ctarget),
                       "复合模式 DynamicMesh 组按需安装失败") && ok;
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

            MountedProbe cprobe;
            ok = Check(cprobe.Create(cworld, cpipeline, "CompositeProbe"),
                       "复合模式创建网格失败") && ok;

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

            ok = Check(cprobe.PublishMerged(&red_part, 1u), "复合模式首次发布失败") && ok;
            if (ok)
                ok = RenderCompositeFrame() && ok;
            auto *cver = cprobe.CurrentVersion();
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
            ok = Check(cprobe.PublishMerged(&green_part, 1u), "复合模式更新发布失败") && ok;
            if (ok)
                ok = RenderCompositeFrame() && ok;
            DynamicMeshMountStats cstats{};
            ok = Check(cprobe.GetStats(cstats) && cstats.retirement_pending >= 1u,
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

            ok = Check(cprobe.Remove(), "复合模式移除网格失败") && ok;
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
            MountedProbe reuse_probe;
            ok = Check(reuse_probe.Create(cworld, cpipeline, "CompositeReuse")
                       && reuse_probe.PublishMerged(&red_part, 1u),
                       "复合模式回池复用创建失败") && ok;
            if (ok)
                ok = RenderCompositeFrame() && ok;
            auto *reuse_version = reuse_probe.CurrentVersion();
            ok = Check(reuse_version != nullptr && reuse_version->composite
                       && reuse_version->version_credential.IsValid(),
                       "复合模式回池复用必须生成新复合版本与有效凭据") && ok;
            if (ok)
            {
                cpipeline->GetPipelineStats(cpipe);
                ok = Check(cpipe.version_buffer_creations == creations_before_reuse,
                           "复合模式回池复用不得重新创建同容量 GPU 缓冲") && ok;
                ok = Check(reuse_probe.Remove(), "复合模式复用网格移除失败") && ok;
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

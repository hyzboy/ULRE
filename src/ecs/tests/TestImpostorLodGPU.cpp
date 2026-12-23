#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/ShadowProxy.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/ecs/support/impostor/ImpostorLod.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/RectScope.h>
#include<glm/gtc/matrix_transform.hpp>
#include<cmath>
#include<cstdio>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::scene::impostor;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace
{
    constexpr uint32_t kSize = 128u;
    constexpr uint32_t kTexSize = 16u;
    constexpr uint32_t kMargin = 2u;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
            GLogError("[ImpostorLodGPU] %s", what);
        return ok;
    }

    bool Nearf(const float a, const float b, const float eps = 1.0e-4f)
    {
        return std::fabs(a - b) <= eps;
    }

    bool NearV3(const glm::vec3 &a, const glm::vec3 &b, const float eps = 1.0e-4f)
    {
        return Nearf(a.x, b.x, eps) && Nearf(a.y, b.y, eps) && Nearf(a.z, b.z, eps);
    }

    void LayerColor(const uint32_t layer, uint8_t &r, uint8_t &g, uint8_t &b)
    {
        r = static_cast<uint8_t>(40u + 40u * layer);
        g = static_cast<uint8_t>(200u - 30u * layer);
        b = static_cast<uint8_t>(60u + 20u * layer);
    }

    SharedPtr<ImpostorSnapshot> MakeSyntheticSnapshot(TextureManager *tm, ImpostorViewLayout &out_layout)
    {
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = "LodSynthetic";
        spec.mode = ImpostorMaterialMode::FixedColor;
        spec.depth = ImpostorDepthEncoding::None;
        spec.width = kTexSize;
        spec.height = kTexSize;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = 4u;

        out_layout = ImpostorViewLayout();
        if (!BuildImpostorViewLayout(spec.views, out_layout))
            return SharedPtr<ImpostorSnapshot>();

        ImpostorBounds bounds;
        bounds.min = glm::vec3(-1.0f, -1.0f, -1.0f);
        bounds.max = glm::vec3(1.0f, 1.0f, 1.0f);

        SharedPtr<ImpostorSnapshot> snapshot(new ImpostorSnapshot());
        snapshot->snapshot_id = 200u;
        snapshot->job_id = 200u;
        snapshot->spec = spec;
        snapshot->layout = out_layout;
        snapshot->bounds = bounds;
        snapshot->resolved_model_path = "synthetic:Lod";
        snapshot->owner = tm;

        for (int i = 0; i < out_layout.views.GetCount(); ++i)
        {
            ImpostorViewFraming framing;
            if (!ComputeImpostorViewFraming(out_layout.views[i], bounds, framing))
                return SharedPtr<ImpostorSnapshot>();
            snapshot->framings.Add(framing);
        }

        const int layers = out_layout.views.GetCount();
        ValueArray<uint8_t> texels;
        texels.Reserve(static_cast<int>(kTexSize * kTexSize * static_cast<uint32_t>(layers) * 4u));
        for (int layer = 0; layer < layers; ++layer)
        {
            uint8_t rgb[3] = {0u, 0u, 0u};
            LayerColor(static_cast<uint32_t>(layer), rgb[0], rgb[1], rgb[2]);
            for (uint32_t y = 0u; y < kTexSize; ++y)
            {
                for (uint32_t x = 0u; x < kTexSize; ++x)
                {
                    uint8_t rgba[4] = {0u, 0u, 0u, 0u};
                    if (x >= kMargin && x < kTexSize - kMargin
                     && y >= kMargin && y < kTexSize - kMargin)
                    {
                        rgba[0] = rgb[0]; rgba[1] = rgb[1]; rgba[2] = rgb[2]; rgba[3] = 255u;
                    }
                    texels.Add(rgba, 4u);
                }
            }
        }

        Texture2DArray *array = tm->CreateTexture2DArray(
            "ImpostorLodTest", kTexSize, kTexSize,
            static_cast<uint32_t>(layers), PF_RGBA8UN, 1u);
        if (!array)
            return SharedPtr<ImpostorSnapshot>();
        snapshot->channels[static_cast<uint32_t>(ImpostorChannel::ShadedColor)] = array;

        BufferAutoDelete<Buffer> staging(
            tm->CreateTransferSourceBuffer(static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData()));
        if (!staging)
            return SharedPtr<ImpostorSnapshot>();
        RectScope2ui scope;
        scope.Width = kTexSize;
        scope.Height = kTexSize;
        if (!tm->ChangeTexture2DArray(array, staging, scope, 0u, static_cast<uint32_t>(layers),
                                      VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT))
            return SharedPtr<ImpostorSnapshot>();
        array->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

        return snapshot->IsValid() ? snapshot : SharedPtr<ImpostorSnapshot>();
    }

    struct Readback
    {
        ValueArray<uint8_t> color;
        TextureReadbackInfo info;
        bool valid = false;
    };

    bool ReadColor(IRenderTarget *target, Readback &out)
    {
        out = Readback();
        if (!ReadbackColorTarget(target, out.color, 0u, &out.info))
            return false;
        out.valid = out.info.valid && out.info.width == kSize && out.info.height == kSize
                 && out.info.pixel_size >= 3u
                 && out.color.GetCount() >= static_cast<int>(out.info.row_pitch * out.info.height);
        return out.valid;
    }

    void DecodeColor(const Readback &rb, const uint32_t x, const uint32_t y,
                     uint8_t &r, uint8_t &g, uint8_t &b)
    {
        const uint8_t *p = rb.color.GetData() + size_t(y) * rb.info.row_pitch
                         + size_t(x) * rb.info.pixel_size;
        if (rb.info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            const uint32_t packed = uint32_t(p[0]) | (uint32_t(p[1]) << 8)
                                  | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
            r = static_cast<uint8_t>(((packed & 0x3FFu) * 255u + 511u) / 1023u);
            g = static_cast<uint8_t>((((packed >> 10) & 0x3FFu) * 255u + 511u) / 1023u);
            b = static_cast<uint8_t>((((packed >> 20) & 0x3FFu) * 255u + 511u) / 1023u);
        }
        else if (rb.info.format == VK_FORMAT_B8G8R8A8_UNORM || rb.info.format == VK_FORMAT_B8G8R8A8_SRGB
              || rb.info.format == VK_FORMAT_B8G8R8_UNORM || rb.info.format == VK_FORMAT_B8G8R8_SRGB)
        {
            b = p[0]; g = p[1]; r = p[2];
        }
        else
        {
            r = p[0]; g = p[1]; b = p[2];
        }
    }

    bool PixelIsBackground(const Readback &rb, const uint32_t x, const uint32_t y)
    {
        uint8_t r = 0u, g = 0u, b = 0u;
        DecodeColor(rb, x, y, r, g, b);
        return r <= 4u && g <= 4u && b <= 4u;
    }

    void ConfigureCamera(CameraComponent *camera, IRenderTarget *target,
                         const glm::vec3 &position, const glm::vec3 &target_pos,
                         const glm::vec3 &up, const glm::vec3 &forward,
                         const glm::mat4 &projection)
    {
        const glm::vec3 right = glm::normalize(glm::cross(forward, up));
        camera->control_mode = CameraControlMode::Free;
        camera->custom_matrices = true;
        camera->position = math::Vector3f(position.x, position.y, position.z);
        camera->forward = math::Vector3f(forward.x, forward.y, forward.z);
        camera->right = math::Vector3f(right.x, right.y, right.z);
        camera->world_up = math::Vector3f(up.x, up.y, up.z);
        camera->yaw = glm::degrees(std::atan2(forward.y, forward.x));
        camera->pitch = glm::degrees(std::asin(glm::clamp(forward.z, -1.0f, 1.0f)));
        camera->is_main_camera = true;
        camera->viewport_info = target->GetViewportInfo();
        camera->custom_view = math::LookAtMatrix(camera->position,
            math::Vector3f(target_pos.x, target_pos.y, target_pos.z), camera->world_up);
        camera->custom_projection = projection;
        camera->matrix_dirty = true;
    }

    bool RenderRead(ECSContext *world, CameraComponent *camera, IRenderTarget *target, Readback &out)
    {
        TargetPassRequest req{};
        req.target = target;
        req.camera = camera;
        req.delta_time = 0.016f;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
        for (uint32_t frame = 0u; frame < 2u; ++frame)
        {
            camera->matrix_dirty = true;
            if (!world->RenderTo(req))
                return false;
        }
        return ReadColor(target, out);
    }

    bool TestLodController(GraphicsContext *graphics, ECSContext *world, IRenderTarget *target,
                           InstanceRenderPipeline *pipeline, CameraComponent *camera)
    {
        bool ok = true;
        TextureManager *tm = graphics ? graphics->GetTextureManager() : nullptr;
        ok = Check(tm != nullptr, "texture manager missing") && ok;
        if (!tm)
            return false;

        ImpostorViewLayout layout;
        SharedPtr<ImpostorSnapshot> snapshot = MakeSyntheticSnapshot(tm, layout);
        ok = Check(snapshot && snapshot->IsValid(), "synthetic snapshot failed") && ok;
        if (!ok || layout.views.GetCount() <= 0)
            return false;

        ImpostorBillboardBatch batch(graphics, pipeline, snapshot, "ImpostorLodSynthetic", 1u);
        ok = Check(batch.IsValid() && batch.GetBatchIndex() != UINT32_MAX, "batch init failed") && ok;
        const glm::mat4 model = glm::scale(glm::mat4(1.0f), glm::vec3(1.0f));
        ok = Check(batch.AddInstance(model) == 0u, "add billboard instance") && ok;
        ok = Check(!batch.IsPipelineBatchCastShadow(batch.GetBatchIndex()),
                   "fixed billboard batch must not cast shadow") && ok;

        Entity *model_entity = world->CreateEntity<Entity>("LodOriginalModel");
        ShadowProxy *shadow = model_entity ? model_entity->AddComponent<ShadowProxy>() : nullptr;
        ok = Check(model_entity && shadow, "create model entity and ShadowProxy") && ok;
        if (!model_entity || !shadow)
            return false;
        const EntityID model_id = model_entity->GetEntityID();

        ImpostorLodConfig config;
        config.enter_screen_ratio = 0.25f;
        config.exit_screen_ratio = 0.35f;

        const ImpostorCaptureView &view0 = layout.views[0];
        const ImpostorViewFraming &framing0 = snapshot->framings[0];
        const glm::vec3 bounds_center = (snapshot->bounds.min + snapshot->bounds.max) * 0.5f;
        const glm::vec3 world_center = glm::vec3(model * glm::vec4(bounds_center, 1.0f));
        const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 100.0f);

        {
            ImpostorLodController controller(world, &batch, 0u, model_id, config);
            ok = Check(controller.IsValid(), "controller invalid") && ok;
            if (!ok)
                return false;

            auto update_at = [&](const float distance, const char *label) -> bool
            {
                const glm::vec3 cam_pos = world_center + view0.direction * distance;
                const glm::vec3 cam_fwd = -view0.direction;
                ImpostorBillboardCamera billboard_camera;
                billboard_camera.position = cam_pos;
                billboard_camera.forward = cam_fwd;
                billboard_camera.orthographic = false;
                ConfigureCamera(camera, target, cam_pos, world_center, view0.up, cam_fwd, projection);
                const glm::mat4 vp = projection * math::LookAtMatrix(
                    math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
                    math::Vector3f(world_center.x, world_center.y, world_center.z),
                    math::Vector3f(view0.up.x, view0.up.y, view0.up.z));
                const bool updated = controller.Update(billboard_camera, vp, kSize, kSize);
                if (!Check(updated, label))
                    return false;
                return true;
            };

            // 初始 band 内（ratio≈0.345）保持原模型可见，Billboard 隐藏。
            ok = update_at(8.0f, "update band model") && ok;
            const ImpostorLodDecision &d8 = controller.GetDecision();
            ok = Check(!d8.use_impostor && d8.model_color_visible && d8.in_hysteresis_band
                    && d8.screen_ratio > config.enter_screen_ratio
                    && d8.screen_ratio < config.exit_screen_ratio
                    && !world->Spatial().IsEntityMainPassSuppressed(model_id)
                    && world->Spatial().IsEntityVisible(model_id)
                    && !batch.IsInstanceEnabled(0u),
                    "band start keeps model and hides billboard") && ok;
            Readback rb;
            ok = Check(RenderRead(world, camera, target, rb) && PixelIsBackground(rb, kSize / 2u, kSize / 2u),
                       "model state renders no billboard pixel") && ok;

            // <=enter 切入 Impostor；中心/尺度/朝向与快照 framing 匹配；原模型仅主颜色抑制。
            ok = update_at(12.0f, "update enter impostor") && ok;
            const ImpostorLodDecision &d12 = controller.GetDecision();
            ok = Check(d12.use_impostor && !d12.model_color_visible && d12.model_shadow_visible
                    && !d12.in_hysteresis_band && d12.screen_ratio <= config.enter_screen_ratio
                    && world->Spatial().IsEntityMainPassSuppressed(model_id)
                    && world->Spatial().IsEntityVisible(model_id)
                    && shadow->IsCastShadowEnabled()
                    && batch.IsInstanceEnabled(0u)
                    && d12.quad.draw_billboard && d12.quad.layer == 0u
                    && NearV3(d12.quad.world_center, world_center, 1.0e-3f)
                    && Nearf(d12.quad.world_half_extent, framing0.half_extent, 1.0e-3f)
                    && NearV3(d12.quad.world_right, view0.right, 1.0e-3f)
                    && NearV3(d12.quad.world_up, view0.up, 1.0e-3f)
                    && NearV3(d12.quad.world_direction, view0.direction, 1.0e-3f),
                    "enter threshold switches to matched billboard and keeps model shadow") && ok;
            ok = Check(RenderRead(world, camera, target, rb), "render impostor readback") && ok;
            if (rb.valid)
            {
                uint8_t er = 0u, eg = 0u, eb = 0u;
                LayerColor(0u, er, eg, eb);
                uint8_t r = 0u, g = 0u, b = 0u;
                DecodeColor(rb, kSize / 2u, kSize / 2u, r, g, b);
                ok = Check(std::fabs(float(r) - er) <= 12.0f
                        && std::fabs(float(g) - eg) <= 12.0f
                        && std::fabs(float(b) - eb) <= 12.0f,
                           "impostor billboard rendered expected layer color") && ok;
            }

            // 距离往返穿过阈值带：Impostor 在 band 内保持，不会在 enter 附近抖动。
            for (int i = 0; i < 4 && ok; ++i)
            {
                ok = update_at(i % 2 == 0 ? 9.0f : 8.6f, "update band hold impostor") && ok;
                const ImpostorLodDecision &band = controller.GetDecision();
                ok = Check(band.use_impostor && band.in_hysteresis_band
                        && world->Spatial().IsEntityMainPassSuppressed(model_id)
                        && batch.IsInstanceEnabled(0u),
                        "hysteresis holds impostor across threshold band") && ok;
            }

            // >=exit 恢复原模型与 Billboard 隐藏。
            ok = update_at(5.0f, "update exit to model") && ok;
            const ImpostorLodDecision &d5 = controller.GetDecision();
            ok = Check(!d5.use_impostor && d5.model_color_visible && d5.model_shadow_visible
                    && !d5.in_hysteresis_band && d5.screen_ratio >= config.exit_screen_ratio
                    && !world->Spatial().IsEntityMainPassSuppressed(model_id)
                    && world->Spatial().IsEntityVisible(model_id)
                    && !batch.IsInstanceEnabled(0u),
                    "exit threshold restores model color and hides billboard") && ok;
            ok = Check(RenderRead(world, camera, target, rb) && PixelIsBackground(rb, kSize / 2u, kSize / 2u),
                       "restored model state renders no billboard pixel") && ok;

            // 模型侧 threshold 附近往返：band 内持续保持模型；<=enter 再进入。
            ok = update_at(9.0f, "update band hold model") && ok;
            ok = Check(!controller.GetDecision().use_impostor
                    && controller.GetDecision().in_hysteresis_band
                    && !world->Spatial().IsEntityMainPassSuppressed(model_id),
                    "model holds in band after return") && ok;
            ok = update_at(12.0f, "update re-enter impostor") && ok;
            ok = Check(controller.GetDecision().use_impostor, "re-enter impostor at enter threshold") && ok;

            // 显式关闭投影属性：控制器只报告并保留该语义，不改变阴影组件。
            shadow->SetCastShadow(false);
            ok = update_at(12.0f, "update shadow disabled") && ok;
            ok = Check(!controller.GetDecision().model_shadow_visible,
                       "shadow flag follows ShadowProxy configuration") && ok;
            shadow->SetCastShadow(true);

            // Reset 回到原模型并隐藏 Billboard。
            controller.Reset();
            ok = Check(controller.GetDecision().state == ImpostorLodState::Model
                    && !world->Spatial().IsEntityMainPassSuppressed(model_id)
                    && world->Spatial().IsEntityVisible(model_id)
                    && !batch.IsInstanceEnabled(0u),
                    "Reset restores model state") && ok;

            // 无效配置拒绝进入，但不影响原模型。
            ImpostorLodConfig bad = config;
            bad.exit_screen_ratio = bad.enter_screen_ratio;
            ImpostorLodController invalid_controller(world, &batch, 0u, model_id, bad);
            ok = Check(!invalid_controller.IsValid()
                    && invalid_controller.Update(ImpostorBillboardCamera{}, glm::mat4(1.0f), kSize, kSize) == false
                    && !world->Spatial().IsEntityMainPassSuppressed(model_id)
                    && invalid_controller.GetDecision().model_color_visible,
                    "invalid config falls back to model") && ok;
        }
        return ok;
    }

    bool TestLodSystemBatch(GraphicsContext *graphics, ECSContext *world, InstanceRenderPipeline *pipeline)
    {
        bool ok = true;
        TextureManager *tm = graphics->GetTextureManager();
        ImpostorViewLayout layout;
        SharedPtr<ImpostorSnapshot> snap = MakeSyntheticSnapshot(tm, layout);
        ok = Check(snap && snap->IsValid(), "LodSystem snapshot valid") && ok;
        if (!snap)
            return false;

        constexpr uint32_t kCount = 8u;
        ImpostorBillboardBatch batch(graphics, pipeline, snap, "LodSystemBatch", kCount);
        ok = Check(batch.IsValid(), "LodSystem batch valid") && ok;
        ImpostorLodSystem sys(world);
        ImpostorLodConfig cfg;
        cfg.enter_screen_ratio = 0.15f;
        cfg.exit_screen_ratio = 0.30f;
        cfg.enable_dither_crossfade = true;

        ValueArray<EntityID> entities;
        for (uint32_t i = 0u; i < kCount; ++i)
        {
            Entity *ent = world->CreateEntity<Entity>(AnsiString("LodSysEnt_") + AnsiString::numberOf(static_cast<int>(i)));
            ok = Check(ent != nullptr, "create LodSystem entity") && ok;
            if (!ent) return false;
            entities.Add(ent->GetEntityID());
            const glm::mat4 m2w = (i == kCount - 1u)
                ? glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 2.5f, 1.0f)) // non-uniform fallback case
                : glm::mat4(1.0f);
            const uint32_t inst = batch.AddInstance(m2w, ImpostorOutsidePolicy::NearestEdge);
            ok = Check(inst == i && sys.AddBinding(&batch, inst, ent->GetEntityID(), cfg) == i,
                       "add LodSystem binding") && ok;
        }

        const glm::mat4 proj = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 200.0f);
        const glm::vec3 cam_up(0.0f, 0.0f, 1.0f);
        // Far distance -> small ratio <= enter (0.15) -> Impostor active (except non-uniform last).
        const glm::vec3 far_pos(0.0f, 40.0f, 0.0f);
        const glm::mat4 far_vp = proj * math::LookAtMatrix(math::Vector3f(far_pos.x, far_pos.y, far_pos.z),
                                                            math::Vector3f(0.0f), math::Vector3f(cam_up.x, cam_up.y, cam_up.z));
        ImpostorBillboardCamera bb{};
        bb.position = far_pos;
        ok = Check(sys.UpdateAll(bb, far_vp, kSize, kSize) == kCount, "LodSystem UpdateAll far") && ok;
        const ImpostorLodDecision *d0 = sys.GetDecision(0u);
        const ImpostorLodDecision *d_nonuniform = sys.GetDecision(kCount - 1u);
        ok = Check(d0 && d0->use_impostor && d0->crossfade_alpha >= 0.99f, "far instance switched to impostor") && ok;
        ok = Check(d_nonuniform && !d_nonuniform->use_impostor && d_nonuniform->model_color_visible,
                   "non-uniform instance safely falls back to model") && ok;

        // Mid distance -> ratio in (0.15, 0.30) -> crossfade band!
        const glm::vec3 mid_pos(0.0f, 11.0f, 0.0f);
        const glm::mat4 mid_vp = proj * math::LookAtMatrix(math::Vector3f(mid_pos.x, mid_pos.y, mid_pos.z),
                                                            math::Vector3f(0.0f), math::Vector3f(cam_up.x, cam_up.y, cam_up.z));
        bb.position = mid_pos;
        ok = Check(sys.UpdateAll(bb, mid_vp, kSize, kSize) == kCount, "LodSystem UpdateAll mid") && ok;
        d0 = sys.GetDecision(0u);
        ok = Check(d0 && d0->in_hysteresis_band && d0->crossfade_alpha > 0.0f && d0->crossfade_alpha < 1.0f
                && d0->model_color_visible && batch.IsInstanceEnabled(0u),
                   "crossfade band computes fractional alpha and keeps both visible") && ok;

        sys.Clear();
        for (int i = 0; i < entities.GetCount(); ++i)
            world->DestroyEntity(entities[i]);
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorLodGPU"));
    AppFramework app(OS_TEXT("TestImpostorLodGPU"));
    if (!app.Init(kSize, kSize))
    {
        const bool env_unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning("[ImpostorLodGPU] no graphics session/Vulkan device; %s",
                    env_unavailable ? "skipping" : "init failed");
        (void)app.Close();
        return env_unavailable ? 77 : 1;
    }

    bool ok = true;
    GraphicsContext *graphics = app.GetECSContext()
        ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    ok = Check(graphics != nullptr, "graphics context unavailable") && ok;

    OffscreenWorldDesc desc;
    desc.width = kSize;
    desc.height = kSize;
    desc.name = "ImpostorLodProbe";
    desc.resource_prefix = "ImpostorLodProbe";
    desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "offscreen world creation failed") && ok;

    if (ok && host)
    {
        ECSContext *world = host->GetWorld();
        IRenderTarget *target = host->GetRenderTarget();
        EnsureCoreEcsSystems(world, target);
        Entity *camera_entity = world->CreateEntity<Entity>("ImpostorLodCamera");
        CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        InstanceRenderPipeline *pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        ok = Check(camera && pipeline, "camera or instance pipeline missing") && ok;
        if (ok)
        {
            ok = TestLodController(graphics, world, target, pipeline, camera) && ok;
            ok = TestLodSystemBatch(graphics, world, pipeline) && ok;
        }
    }

    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "prepare close failed") && ok;
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError("[ImpostorLodGPU] DestroyDependents failed: %s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    ok = Check(app.Close().IsTerminalSuccess(), "close failed") && ok;
    if (ok)
        GLogInfo(u8"=== TestImpostorLodGPU passed ===");
    return ok ? 0 : 1;
}

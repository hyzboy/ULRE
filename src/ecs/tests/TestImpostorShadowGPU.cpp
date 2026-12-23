#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/scene/render/shadow/CascadedShadowController.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/type/RectScope.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<glm/gtc/matrix_transform.hpp>
#include<cmath>
#include<cstring>
#include<functional>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::scene::impostor;
using namespace hgl::render::vulkan;

namespace
{
    constexpr uint32_t kTexSize = 16u;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
            GLogError("[ImpostorShadowGPU] %s", what);
        return ok;
    }

    bool ReadDepthCount(IRenderTarget *target, const uint32_t width, const uint32_t height, uint32_t &count)
    {
        count = 0u;
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!ReadbackDepthTarget(target, pixels, &info) || !info.valid
         || info.width != width || info.height != height
         || pixels.GetCount() < info.row_pitch * info.height)
            return false;
        for (uint32_t y = 0u; y < height; ++y)
            for (uint32_t x = 0u; x < width; ++x)
            {
                const uint8_t *src = pixels.GetData() + size_t(y) * info.row_pitch + size_t(x) * info.pixel_size;
                float depth = 0.0f;
                if (info.pixel_size >= sizeof(float))
                {
                    std::memcpy(&depth, src, sizeof(float));
                    if (depth > 1.0e-5f)
                        ++count;
                }
            }
        return true;
    }

    SharedPtr<ImpostorSnapshot> MakeSnapshot(TextureManager *tm)
    {
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = "ImpostorShadowFixed";
        spec.mode = ImpostorMaterialMode::FixedColor;
        spec.depth = ImpostorDepthEncoding::None;
        spec.width = kTexSize;
        spec.height = kTexSize;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = 4u;

        ImpostorViewLayout layout;
        if (!BuildImpostorViewLayout(spec.views, layout))
            return SharedPtr<ImpostorSnapshot>();
        ImpostorBounds bounds;
        bounds.min = glm::vec3(-1.0f);
        bounds.max = glm::vec3(1.0f);
        SharedPtr<ImpostorSnapshot> snapshot(new ImpostorSnapshot());
        snapshot->snapshot_id = 500u;
        snapshot->job_id = 500u;
        snapshot->spec = spec;
        snapshot->layout = layout;
        snapshot->bounds = bounds;
        snapshot->owner = tm;
        for (int i = 0; i < layout.views.GetCount(); ++i)
        {
            ImpostorViewFraming framing;
            if (!ComputeImpostorViewFraming(layout.views[i], bounds, framing))
                return SharedPtr<ImpostorSnapshot>();
            snapshot->framings.Add(framing);
        }

        // 每层使用不同的不透明轮廓，使选层差异可以直接反映到阴影深度像素数。
        ValueArray<uint8_t> texels;
        const int layers = layout.views.GetCount();
        texels.Reserve(static_cast<int>(kTexSize * kTexSize * static_cast<uint32_t>(layers) * 4u));
        for (int layer = 0; layer < layers; ++layer)
            for (uint32_t y = 0u; y < kTexSize; ++y)
                for (uint32_t x = 0u; x < kTexSize; ++x)
                {
                    bool opaque = false;
                    switch (layer % 4)
                    {
                    case 0: opaque = x >= 2u && x < 14u && y >= 2u && y < 14u; break;   // 大方形
                    case 1: opaque = x >= 2u && x < 8u && y >= 2u && y < 14u; break;    // 左半条
                    case 2: opaque = x >= 5u && x < 11u && y >= 5u && y < 11u; break;   // 中心小方块
                    default: opaque = x >= 2u && x < 14u && y >= 2u && y < 6u; break;   // 顶部横条
                    }
                    uint8_t rgba[4] = { 0u, 0u, 0u, 0u };
                    if (opaque)
                    {
                        rgba[0] = 255u; rgba[1] = 80u; rgba[2] = 40u; rgba[3] = 255u;
                    }
                    texels.Add(rgba, 4u);
                }
        Texture2DArray *array = tm->CreateTexture2DArray("ImpostorShadowArray", kTexSize, kTexSize,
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
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorShadowGPU"));
    AppFramework app(OS_TEXT("TestImpostorShadowGPU"));
    if (!app.Init(128, 128))
    {
        const bool unavailable = app.IsInitEnvironmentUnavailable();
        (void)app.Close();
        return unavailable ? 77 : 1;
    }

    bool ok = true;
    ECSContext *world = app.GetECSContext();
    EnsureCoreEcsSystems(world, world->Environment().GetRenderTarget());
    world->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);
    MainLightShadowSystem *shadow = world->GetSystem<MainLightShadowSystem>().get();
    LightSystem *light = world->GetSystem<LightSystem>().get();
    InstanceRenderPipeline *pipeline = dynamic_cast<InstanceRenderPipeline *>(
        world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
    GraphicsContext *graphics = world->Environment().GetGraphicsContext();
    ok = Check(shadow && light && pipeline && graphics, "shadow fixture systems missing") && ok;

    scene::LightRow row;
    row.flags = scene::kLightFlagEnabled;
    row.direction_intensity = math::Vector4f(0.3f, -0.4f, 1.0f, 1.0f);
    row.color_angle = math::Vector4f(1.0f, 1.0f, 1.0f, 8.0f);
    if (ok) light->SetMainLight(row);
    scene::CascadedShadowConfig cfg;
    cfg.cascade_count = 1u;
    cfg.shadow_map_size = 256.0f;
    ok = Check(shadow->EnableMainLightShadow(cfg, 256u), "enable main light shadow") && ok;

    Entity *camera_entity = world->CreateEntity<Entity>("ImpostorShadowCamera");
    CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
    if (camera)
    {
        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance = 8.0f;
        camera->yaw = 0.0f;
        camera->pitch = -15.0f;
        camera->is_main_camera = true;
        camera->matrix_dirty = true;
        camera->viewport_info = world->Environment().GetRenderTarget()->GetViewportInfo();
    }
    ok = Check(camera != nullptr, "camera missing") && ok;

    SharedPtr<ImpostorSnapshot> snapshot = graphics ? MakeSnapshot(graphics->GetTextureManager())
                                                     : SharedPtr<ImpostorSnapshot>();
    ok = Check(snapshot && snapshot->IsValid(), "fixed snapshot creation") && ok;
    if (ok)
    {
        ImpostorBillboardBatch billboard(graphics, pipeline, snapshot, "ImpostorShadowBillboard", 1u);
        ok = Check(billboard.IsValid() && billboard.AddInstance(
                        glm::scale(glm::mat4(1.0f), glm::vec3(2.0f))) == 0u,
                    "billboard setup") && ok;
        ok = Check(!billboard.GetCastShadow(), "impostor shadow defaults off") && ok;
        const ImpostorCaptureView &view0 = snapshot->layout.views[0];
        ImpostorBillboardCamera billboard_camera;
        billboard_camera.position = view0.direction * 8.0f;
        billboard_camera.forward = -view0.direction;
        ok = Check(billboard.UpdateForCamera(billboard_camera), "billboard camera update") && ok;
        ok = Check(!billboard.GetInstanceState(0u) || !billboard.GetInstanceState(0u)->fallback_to_model,
                   "billboard built from supplied observation direction") && ok;
        uint32_t shadow_batch = billboard.GetShadowBatchIndex();
        ok = Check(billboard.SetCastShadow(true) && billboard.GetCastShadow()
                && (shadow_batch = billboard.GetShadowBatchIndex()) != UINT32_MAX
                && shadow_batch != billboard.GetBatchIndex()
                && billboard.IsPipelineBatchImpostorShadow(shadow_batch)
                && billboard.IsPipelineBatchShadowProjectionOnly(shadow_batch)
                && !billboard.IsPipelineBatchCastShadow(billboard.GetBatchIndex()),
                   "world-size impostor accepts explicit shadow projection through a shadow-only batch") && ok;

        IRenderTarget *cascade = shadow ? shadow->GetCascadeRenderTarget(0) : nullptr;
        ok = Check(cascade != nullptr, "cascade target missing") && ok;
        auto make_light_camera = [&](const glm::vec3 &to_light) -> ImpostorBillboardCamera
        {
            ImpostorBillboardCamera cam;
            const glm::vec3 n = glm::normalize(to_light);
            cam.position = n * 10.0f;
            cam.forward = -n;
            cam.orthographic = true;
            return cam;
        };
        auto set_light_direction = [&](const glm::vec3 &to_light)
        {
            row.direction_intensity = math::Vector4f(to_light.x, to_light.y, to_light.z, 1.0f);
            light->SetMainLight(row);
        };
        auto count_depth = [&](uint32_t &out) -> bool
        {
            return ReadDepthCount(cascade, 256u, 256u, out);
        };

        uint32_t depth_a = 0u, depth_b = 0u;
        if (ok)
        {
            const glm::vec3 light_dir_a = snapshot->layout.views[1].direction;
            const glm::vec3 light_dir_b = snapshot->layout.views[3].direction;
            ImpostorBillboardCamera light_camera_a = make_light_camera(light_dir_a);
            ImpostorBillboardCamera light_camera_b = make_light_camera(light_dir_b);
            set_light_direction(light_dir_a);
            billboard.SetInstanceShadowEnabled(0u, true);

            auto frame = [&]()
            {
                world->Tick(0.016f);
                billboard.UpdateForCamera(billboard_camera);
                world->Render(0.016f, std::function<void(float)>());
            };

            // 光源方向 A：选择 views[1]；主相机颜色视图保持自己的选层。
            const ImpostorBillboardBatch::InstanceState *before_color = billboard.GetInstanceState(0u);
            const uint32_t color_layer_before = before_color ? before_color->quad.selection.layer : UINT32_MAX;
            const uint64_t outer_epoch_before = world->Runner().GetOuterFrameEpoch();
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                billboard.UpdateShadowForCamera(light_camera_a);
                frame();
            }
            const uint64_t outer_epoch_after = world->Runner().GetOuterFrameEpoch();
            ok = Check(outer_epoch_after == outer_epoch_before + 4u
                    && !world->Runner().WasObserverViewportChanged(),
                       "nested CSM passes do not invalidate or advance the outer observer frame") && ok;
            const ImpostorBillboardBatch::InstanceState *shadow_a = billboard.GetShadowInstanceState(0u);
            const ImpostorBillboardBatch::InstanceState *color_after_a = billboard.GetInstanceState(0u);
            ok = Check(shadow_a && !shadow_a->fallback_to_model
                    && shadow_a->quad.selection.layer == 1u,
                       "shadow view selects the layer matching the light direction") && ok;
            ok = Check(color_after_a && color_after_a->quad.selection.layer == color_layer_before,
                       "shadow view update does not overwrite the main-camera colour view") && ok;
            ok = Check(count_depth(depth_a) && depth_a > 16u,
                       "impostor shadow pass wrote real light-direction depth") && ok;

            // 光源方向 B：选择 views[3]（顶部横条轮廓），深度像素数应变化。
            set_light_direction(light_dir_b);
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                billboard.UpdateShadowForCamera(light_camera_b);
                frame();
            }
            const ImpostorBillboardBatch::InstanceState *shadow_b = billboard.GetShadowInstanceState(0u);
            ok = Check(shadow_b && !shadow_b->fallback_to_model
                    && shadow_b->quad.selection.layer == 3u,
                       "rotated light selects the opposite ring view") && ok;
            ok = Check(count_depth(depth_b) && depth_b > 16u && depth_b != depth_a,
                       "light rotation changed the projected impostor silhouette") && ok;
            GLogInfo("[ImpostorShadowGPU] depth pixels a=%u b=%u", depth_a, depth_b);

            // 旋转主相机：颜色选层改变，但阴影仍由光源方向决定（层与深度不变）。
            camera->yaw += 90.0f;
            camera->matrix_dirty = true;
            billboard_camera.position = snapshot->layout.views[2].direction * 8.0f;
            billboard_camera.forward = -snapshot->layout.views[2].direction;
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                billboard.UpdateShadowForCamera(light_camera_b);
                frame();
            }
            const ImpostorBillboardBatch::InstanceState *color_after_yaw = billboard.GetInstanceState(0u);
            const ImpostorBillboardBatch::InstanceState *shadow_after_yaw = billboard.GetShadowInstanceState(0u);
            uint32_t depth_after_yaw = 0u;
            ok = Check(color_after_yaw && color_after_yaw->quad.selection.layer != color_layer_before,
                       "main camera rotation changed the colour view selection") && ok;
            ok = Check(shadow_after_yaw && shadow_after_yaw->quad.selection.layer == 3u
                    && count_depth(depth_after_yaw) && depth_after_yaw == depth_b,
                       "light-direction shadow is independent of the main camera direction") && ok;

            // 光源方向不在快照视角域内（水平环 + 垂直向下）：安全隐藏阴影行并标记回退。
            set_light_direction(glm::vec3(0.0f, 0.0f, 1.0f));
            const ImpostorBillboardCamera light_down = make_light_camera(glm::vec3(0.0f, 0.0f, 1.0f));
            for (uint32_t i = 0u; i < 4u; ++i)
            {
                billboard.UpdateShadowForCamera(light_down);
                frame();
            }
            const ImpostorBillboardBatch::InstanceState *missing = billboard.GetShadowInstanceState(0u);
            uint32_t depth_missing = 0u;
            ok = Check(missing && missing->fallback_to_model
                    && count_depth(depth_missing) && depth_missing == 0u,
                       "missing light-direction view hides the shadow row without stale depth") && ok;

            // 关闭后无残留。
            billboard.SetCastShadow(false);
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            uint32_t depth_off = 0u;
            ok = Check(count_depth(depth_off) && depth_off == 0u,
                       "disabled impostor shadow leaves no stale depth") && ok;

            // F2: per-cascade shadow slots own independent rows/commands and
            // select layers from their own light direction without cross-talk.
            ImpostorBillboardBatch cascade_billboard(graphics, pipeline, snapshot,
                                                      "ImpostorCascadeSlots", 1u);
            const bool cascade_setup = cascade_billboard.IsValid()
                && cascade_billboard.AddInstance(glm::scale(glm::mat4(1.0f), glm::vec3(2.0f))) == 0u
                && cascade_billboard.SetInstanceShadowEnabled(0u, true)
                && cascade_billboard.SetCastShadow(true)
                && cascade_billboard.SetActiveShadowSlot(0u)
                && cascade_billboard.UpdateShadowForCamera(0u, light_camera_a)
                && cascade_billboard.SetActiveShadowSlot(1u)
                && cascade_billboard.UpdateShadowForCamera(1u, light_camera_b);
            const uint32_t slot0_batch = cascade_billboard.GetShadowBatchIndex(0u);
            const uint32_t slot1_batch = cascade_billboard.GetShadowBatchIndex(1u);
            const auto *slot0_state = cascade_billboard.GetShadowInstanceState(0u, 0u);
            const auto *slot1_state = cascade_billboard.GetShadowInstanceState(1u, 0u);
            ok = Check(cascade_setup
                    && slot0_batch != UINT32_MAX && slot1_batch != UINT32_MAX
                    && slot0_batch != slot1_batch
                    && cascade_billboard.IsPipelineBatchImpostorShadow(slot0_batch)
                    && cascade_billboard.IsPipelineBatchImpostorShadow(slot1_batch)
                    && cascade_billboard.IsPipelineBatchShadowProjectionOnly(slot0_batch)
                    && cascade_billboard.IsPipelineBatchShadowProjectionOnly(slot1_batch)
                    && slot0_state && !slot0_state->fallback_to_model
                    && slot0_state->quad.selection.layer == 1u
                    && slot1_state && !slot1_state->fallback_to_model
                    && slot1_state->quad.selection.layer == 3u,
                       "F2 cascade shadow slots keep independent light-direction layers and shadow-only rows") && ok;

            // Rebuild slot 1 with a missing light direction: only slot 1 falls
            // back to the real model; slot 0 keeps its previously built row.
            const ImpostorBillboardCamera slot1_light_down = make_light_camera(glm::vec3(0.0f, 0.0f, 1.0f));
            ok = Check(cascade_billboard.SetActiveShadowSlot(1u)
                    && cascade_billboard.UpdateShadowForCamera(1u, slot1_light_down),
                       "F2 missing light direction rebuilds slot 1 hidden rows") && ok;
            const auto *slot0_after = cascade_billboard.GetShadowInstanceState(0u, 0u);
            const auto *slot1_after = cascade_billboard.GetShadowInstanceState(1u, 0u);
            ok = Check(slot0_after && !slot0_after->fallback_to_model
                    && slot0_after->quad.selection.layer == 1u
                    && slot1_after && slot1_after->fallback_to_model,
                       "F2 missing light-direction layer falls back only its cascade without stale proxy") && ok;
            cascade_billboard.SetCastShadow(false);
        }
    }

    snapshot = nullptr;
    if (shadow)
        shadow->DisableMainLightShadow();
    ok = Check(app.Close().IsTerminalSuccess(), "application close") && ok;
    return ok ? 0 : 1;
}

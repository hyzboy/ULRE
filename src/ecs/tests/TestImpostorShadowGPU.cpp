#include<hgl/app/AppFramework.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/scene/render/shadow/CascadedShadowController.h>
#include<hgl/vk/VKRenderTarget.h>
#include<hgl/vk/VKTextureReadback.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/vk/Device.h>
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
using namespace hgl::vk;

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

        ValueArray<uint8_t> texels;
        const int layers = layout.views.GetCount();
        texels.Reserve(static_cast<int>(kTexSize * kTexSize * static_cast<uint32_t>(layers) * 4u));
        for (int layer = 0; layer < layers; ++layer)
            for (uint32_t y = 0u; y < kTexSize; ++y)
                for (uint32_t x = 0u; x < kTexSize; ++x)
                {
                    uint8_t rgba[4] = { 0u, 0u, 0u, 0u };
                    if (x >= 2u && x < kTexSize - 2u && y >= 2u && y < kTexSize - 2u)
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
        ok = Check(billboard.SetCastShadow(true) && billboard.GetCastShadow()
                && pipeline->GetBatchCastShadow(billboard.GetBatchIndex()),
                   "world-size impostor accepts explicit shadow projection") && ok;

        IRenderTarget *cascade = shadow ? shadow->GetCascadeRenderTarget(0) : nullptr;
        ok = Check(cascade != nullptr, "cascade target missing") && ok;
        uint32_t depth_a = 0u, depth_b = 0u;
        if (ok)
        {
            auto frame = [&]()
            {
                world->Tick(0.016f);
                billboard.UpdateForCamera(billboard_camera);
                world->Render(0.016f, std::function<void(float)>());
            };
            for (uint32_t i = 0u; i < 4u; ++i)
                frame();
            ok = Check(ReadDepthCount(cascade, 256u, 256u, depth_a) && depth_a > 16u,
                       "impostor shadow pass wrote real depth") && ok;
            row.direction_intensity = math::Vector4f(-0.5f, 0.4f, 1.0f, 1.0f);
            light->SetMainLight(row);
            for (uint32_t i = 0u; i < 4u; ++i)
                frame();
            ok = Check(ReadDepthCount(cascade, 256u, 256u, depth_b) && depth_b > 16u && depth_b != depth_a,
                       "light rotation changed impostor shadow depth") && ok;
            GLogInfo("[ImpostorShadowGPU] depth pixels a=%u b=%u", depth_a, depth_b);
            billboard.SetCastShadow(false);
            for (uint32_t i = 0u; i < 4u; ++i)
                frame();
            uint32_t depth_off = 0u;
            ok = Check(ReadDepthCount(cascade, 256u, 256u, depth_off) && depth_off == 0u,
                       "disabled impostor shadow leaves no stale depth") && ok;
        }
    }

    snapshot = nullptr;
    if (shadow)
        shadow->DisableMainLightShadow();
    ok = Check(app.Close().IsTerminalSuccess(), "application close") && ok;
    return ok ? 0 : 1;
}

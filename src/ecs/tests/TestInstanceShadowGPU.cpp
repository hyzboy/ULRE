#include <hgl/app/AppFramework.h>
#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include <hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include <hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include <hgl/scene/render/shadow/CascadedShadowController.h>
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/vk/VKRenderTarget.h>
#include <hgl/vk/VKTextureReadback.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/Smart.h>
#include <cmath>
#include <cstring>
#include <functional>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::vk;

namespace
{
    bool Check(bool value, const char *message)
    {
        if (!value)
            GLogError("[InstanceShadowGPU] %s", message);
        return value;
    }

    bool CountShadowDepth(IRenderTarget *target, uint32_t width, uint32_t height, bool expect_positive)
    {
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackDepthTarget(target, pixels, &info), "depth readback failed")
         || !Check(info.valid && info.width == width && info.height == height
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "unexpected depth readback dimensions"))
            return false;

        uint32_t non_zero = 0;
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                float depth = 0.0f;
                const uint8_t *src = pixels.GetData() + y * info.row_pitch + x * info.pixel_size;
                if (info.pixel_size >= sizeof(float))
                {
                    memcpy(&depth, src, sizeof(float));
                    if (depth > 1.0e-5f)
                        ++non_zero;
                }
            }

        if (expect_positive)
            return Check(non_zero > 16u, "instance did not write shadow depth");
        return Check(non_zero == 0u, "stale instance shadow depth remained after disabling");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestInstanceShadowGPU"));
    AppFramework app(OS_TEXT("TestInstanceShadowGPU"));
    if (!app.Init(192, 192))
    {
        GLogWarning("[InstanceShadowGPU] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    ECSContext *world = app.GetECSContext();
    MainLightShadowSystem *shadow = nullptr;
    LightSystem *light = nullptr;
    InstanceRenderPipeline *pipeline = nullptr;
    uint32_t batch_index = UINT32_MAX;
    IRenderTarget *cascade = nullptr;

    if (Check(world != nullptr, "world missing"))
    {
        EnsureCoreEcsSystems(world, world->Environment().GetRenderTarget());
        world->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);
        shadow = world->GetSystem<MainLightShadowSystem>().get();
        light = world->GetSystem<LightSystem>().get();
        pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        ok = Check(shadow && light && pipeline, "instance shadow systems missing") && ok;
    }

    if (ok)
    {
        scene::LightRow row;
        row.flags = scene::kLightFlagEnabled;
        row.direction_intensity = math::Vector4f(0.3f, -0.4f, 1.0f, 1.0f);
        row.color_angle = math::Vector4f(1.0f, 1.0f, 1.0f, 8.0f);
        light->SetMainLight(row);

        scene::CascadedShadowConfig cfg;
        cfg.cascade_count = 2u;
        cfg.shadow_map_size = 256.0f;
        ok = Check(shadow->EnableMainLightShadow(cfg, 256u), "enable main light shadow failed") && ok;

        Entity *camera_entity = world->CreateEntity<Entity>("InstanceShadowCamera");
        auto *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        ok = Check(camera != nullptr, "camera creation failed") && ok;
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

        ssbo::InstanceTransformBatchConfig config;
        config.orientation = ssbo::InstanceOrientationMode::World;
        config.size = ssbo::InstanceSizeMode::World;
        config.mobility = ssbo::InstanceBatchMobility::Static;
        batch_index = pipeline ? pipeline->CreateBatch(config, 1, "InstanceShadowProbe",
                                                       true, InstancePrimitiveType::Cube) : UINT32_MAX;
        InstanceBatch *batch = pipeline ? pipeline->GetBatch(batch_index) : nullptr;
        ssbo::InstanceTransformRow instance;
        instance.scale[0] = instance.scale[1] = instance.scale[2] = 1.0f;
        ok = Check(batch && batch->AddInstance(instance) != InstanceBatch::InvalidInstanceIndex,
                   "instance batch creation failed") && ok;
    }

    auto frame = [&]() {
        world->Tick(0.016f);
        world->Render(0.016f, std::function<void(float)>());
    };

    if (ok)
    {
        cascade = shadow->GetCascadeRenderTarget(0);
        ok = Check(cascade != nullptr, "cascade target missing") && ok;
    }

    if (ok)
    {
        for (uint32_t i = 0; i < 4; ++i)
            frame();
        ok = Check(CountShadowDepth(cascade, 256, 256, true), "initial shadow depth missing") && ok;

        pipeline->SetBatchEnabled(batch_index, false);
        for (uint32_t i = 0; i < 3; ++i)
            frame();
        ok = Check(CountShadowDepth(cascade, 256, 256, false),
                   "shadow depth remained after disabling static instance") && ok;

        pipeline->SetBatchEnabled(batch_index, true);
        for (uint32_t i = 0; i < 3; ++i)
            frame();
        ok = Check(CountShadowDepth(cascade, 256, 256, true),
                   "shadow depth did not return after re-enabling") && ok;

        InstanceRenderPipeline::SmallObjectCullingConfig cull;
        cull.shadow_enabled = true;
        cull.shadow_min_shadow_pixels = 40.0f;
        ok = Check(pipeline->SetSmallObjectCulling(cull), "shadow culling config rejected") && ok;
        pipeline->ResetCullingStats();
        for (uint32_t i = 0; i < 3; ++i)
            frame();
        const auto stats = pipeline->GetCullingStats();
        ok = Check(stats.shadow_passes > 0u && stats.instances_culled > 0u
                && stats.instances_submitted == 0u,
                   "shadow culling statistics unexpected")
          && Check(CountShadowDepth(cascade, 256, 256, false),
                   "small shadow caster was not culled from shadow depth") && ok;

        ok = Check(pipeline->SetSmallObjectCulling(InstanceRenderPipeline::SmallObjectCullingConfig{}),
                   "reset culling config failed") && ok;
        for (uint32_t i = 0; i < 3; ++i)
            frame();
        ok = Check(CountShadowDepth(cascade, 256, 256, true),
                   "shadow depth did not return after disabling culling") && ok;
    }

    if (shadow)
        shadow->DisableMainLightShadow();
    ok = Check(app.Close().IsTerminalSuccess(), "application close failed") && ok;
    return ok ? 0 : 1;
}

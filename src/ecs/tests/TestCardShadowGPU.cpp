#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/components/ShadowProxy.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include "InstanceTestSupport.h"
#include <hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include <hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include <hgl/scene/render/shadow/CascadedShadowController.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/Smart.h>
#include <functional>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::render::vulkan;

namespace
{
    bool Check(bool value, const char *message)
    {
        if (!value)
            GLogError("[CardShadowGPU] %s", message);
        return value;
    }

    bool CountShadowPixels(IRenderTarget *target, uint32_t width, uint32_t height, uint32_t &non_zero)
    {
        non_zero = 0u;
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackDepthTarget(target, pixels, &info), "depth readback failed")
         || !Check(info.valid && info.width == width && info.height == height
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "unexpected depth readback dimensions"))
            return false;
        for (uint32_t y = 0u; y < height; ++y)
            for (uint32_t x = 0u; x < width; ++x)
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
        return true;
    }

    bool ExpectShadow(IRenderTarget *target, bool expected, const char *message)
    {
        uint32_t count = 0u;
        if (!CountShadowPixels(target, 256u, 256u, count))
            return false;
        const bool ok = expected ? count > 16u : count == 0u;
        if (!ok)
            GLogError("[CardShadowGPU] %s (pixels=%u expected=%d)", message, count, expected ? 1 : 0);
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCardShadowGPU"));
    AppFramework app(OS_TEXT("TestCardShadowGPU"));
    if (!app.Init(192, 192))
    {
        GLogWarning("[CardShadowGPU] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    ECSContext *world = app.GetECSContext();
    MainLightShadowSystem *shadow = nullptr;
    LightSystem *light = nullptr;
    InstanceRenderPipeline *pipeline = nullptr;
    instance_test::Harness test_batches;
    if (Check(world != nullptr, "world missing"))
    {
        EnsureCoreEcsSystems(world, world->Environment().GetRenderTarget());
        world->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);
        shadow = world->GetSystem<MainLightShadowSystem>().get();
        light = world->GetSystem<LightSystem>().get();
        pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
    test_batches.Bind(pipeline);
        ok = Check(shadow && light && pipeline, "card shadow systems missing") && ok;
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
        cfg.split_distances[0] = 20.0f;
        cfg.split_distances[1] = 80.0f;
        ok = Check(shadow->EnableMainLightShadow(cfg, 256u), "enable main light shadow failed") && ok;

        Entity *camera_entity = world->CreateEntity<Entity>("CardShadowCamera");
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
    }

    auto *gc = world ? world->Environment().GetGraphicsContext() : nullptr;
    auto *tex_mgr = gc ? gc->GetTextureManager() : nullptr;
    ::hgl::render::vulkan::Texture2DArray *array = tex_mgr
        ? tex_mgr->CreateTexture2DArray(AnsiString("CardShadowProbeArray"), 4u, 4u, 2u, PF_RGBA8UN, 1u)
        : nullptr;
    TextureHandle array_handle = array ? tex_mgr->WrapTextureAsset(array) : TextureHandle{};
    ok = Check(array && array_handle.IsValid(), "card texture array creation failed") && ok;
    if (ok)
    {
        ValueArray<uint8_t> texels;
        for (uint32_t layer = 0u; layer < 2u; ++layer)
            for (uint32_t i = 0u; i < 4u * 4u; ++i)
            {
                const uint8_t pixel[4] = { 255u, 255u, 255u,
                                           static_cast<uint8_t>(layer == 0u ? 0u : 255u) };
                texels.Add(pixel, 4);
            }
        ::hgl::render::vulkan::Buffer *upload = app.GetDevice()->CreateSSBO(
            AnsiString("CardShadowArrayUpload"),
            static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData(),
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive,
            ::hgl::render::vulkan::BufferUpdateClass::Default);
        RectScope2ui scope;
        scope.Width = 4u;
        scope.Height = 4u;
        ok = Check(upload && tex_mgr->ChangeTexture2DArray(array, upload, scope, 0u, 2u),
                   "card texture upload failed") && ok;
        if (upload)
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload);
    }

    uint32_t batch_index = UINT32_MAX;
    const InstanceBatch *batch = nullptr;
    scene::render::CardShadowProxyConfig card;
    if (ok)
    {
        ssbo::InstanceTransformBatchConfig config;
        // Color is a view-dependent 2D billboard; the shadow card remains a
        // world vertical-axis card and must not inherit a camera-facing basis.
        config.orientation = ssbo::InstanceOrientationMode::AxisLocked;
        config.size = ssbo::InstanceSizeMode::World;
        config.mobility = ssbo::InstanceBatchMobility::Static;
        batch_index = test_batches.CreateBatch(config, 2u, "CardShadowProbe", true,
                                            InstancePrimitiveType::Square);
        batch = test_batches.GetBatch(batch_index);
        ok = Check(batch && test_batches.SetBatchTextureArray(batch_index, array_handle),
                   "card batch setup failed") && ok;
        ssbo::InstanceTransformRow instance;
        instance.position[2] = 2.0f;
        // Deliberately huge body scale: the card must use its configured width/height.
        instance.scale[0] = instance.scale[1] = instance.scale[2] = 50.0f;
        instance.texture_layer = 1u;
        ok = Check(batch && test_batches.AddBatchInstance(batch_index, instance) == 0u, "card instance add failed") && ok;

        card.selection = scene::render::CardShadowSelection::SunFacingCard;
        card.exclude_self = true;
        card.anchor_local[2] = -2.0f;
        card.width = 4.0f;
        card.height = 4.0f;
        card.alpha_cutoff = 0.5f;
        card.texture = array_handle;
        ok = Check(test_batches.SetBatchCardShadowProxy(batch_index, card),
                   "public exclude_self=true must be accepted") && ok;
        card.exclude_self = false;
        ok = Check(test_batches.SetBatchCardShadowProxy(batch_index, card), "card config rejected") && ok;
    }

    auto frame = [&]() {
        world->Tick(0.016f);
        world->Render(0.016f, std::function<void(float)>());
    };

    if (ok)
    {
        IRenderTarget *cascade = shadow->GetCascadeRenderTarget(0u);
        ok = Check(cascade != nullptr, "cascade target missing") && ok;
        if (ok)
        {
            for (uint32_t i = 0u; i < 4u; ++i)
                frame();
            ok = ExpectShadow(cascade, true, "card did not write shadow depth") && ok;

            ssbo::InstanceTransformRow row = *batch->GetInstance(0u);
            row.texture_layer = 0u;
            ok = Check(test_batches.SetBatchInstance(batch_index, 0u, row), "transparent layer switch failed") && ok;
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = ExpectShadow(cascade, false, "transparent card layer wrote shadow depth") && ok;

            row.texture_layer = 1u;
            ok = Check(test_batches.SetBatchInstance(batch_index, 0u, row), "opaque layer switch failed") && ok;
            card.selection = scene::render::CardShadowSelection::Disabled;
            ok = Check(test_batches.SetBatchCardShadowProxy(batch_index, card), "disable card failed") && ok;
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = ExpectShadow(cascade, false, "disabled card left stale shadow depth") && ok;

            card.selection = scene::render::CardShadowSelection::SunFacingCard;
            ok = Check(test_batches.SetBatchCardShadowProxy(batch_index, card), "re-enable card failed") && ok;
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = ExpectShadow(cascade, true, "re-enabled card did not write shadow depth") && ok;

            // Entity-owned card proxy path: no per-instance API call, only the
            // scene element's ShadowProxy selection and world transform.
            test_batches.SetBatchEnabled(batch_index, false);
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = ExpectShadow(cascade, false, "instance card remained after disable") && ok;

            Entity *card_entity = world->CreateEntity<Entity>("EntityCardShadowProbe");
            ShadowProxy *entity_proxy = card_entity ? card_entity->AddComponent<ShadowProxy>() : nullptr;
            if (card_entity)
                world->Spatial().CreateTransform(card_entity->GetEntityID(), Mobility::Static);
            if (card_entity)
                world->Spatial().GetTransformByEntity(card_entity->GetEntityID())
                    .SetLocalPosition(glm::vec3(0.0f, 0.0f, 2.0f));
            card.anchor_local[2] = -2.0f;
            card.texture_layer = 1u;
            ok = Check(entity_proxy && entity_proxy->SetCardShadowProxy(card),
                       "entity card config rejected") && ok;
            for (uint32_t i = 0u; i < 4u; ++i)
                frame();
            ok = ExpectShadow(cascade, true, "entity card proxy did not write shadow depth") && ok;

            // Changing only texture_layer on entity card proxy must update the shadow row.
            card.texture_layer = 0u;
            ok = Check(entity_proxy && entity_proxy->SetCardShadowProxy(card),
                       "entity layer 0 config rejected") && ok;
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = ExpectShadow(cascade, false, "entity transparent layer 0 wrote shadow") && ok;

            card.texture_layer = 1u;
            ok = Check(entity_proxy && entity_proxy->SetCardShadowProxy(card),
                       "entity layer 1 config rejected") && ok;
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = ExpectShadow(cascade, true, "entity opaque layer 1 did not restore shadow") && ok;

            entity_proxy->SetCastShadow(false);
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = ExpectShadow(cascade, false, "disabled entity card proxy left stale shadow") && ok;

            // Multi-entity binding reuse must not steal an active entity's slot.
            Entity *entity_b = world->CreateEntity<Entity>("EntityCardShadowProbeB");
            ShadowProxy *proxy_b = entity_b ? entity_b->AddComponent<ShadowProxy>() : nullptr;
            if (entity_b)
            {
                world->Spatial().CreateTransform(entity_b->GetEntityID(), Mobility::Static);
                world->Spatial().GetTransformByEntity(entity_b->GetEntityID())
                    .SetLocalPosition(glm::vec3(0.0f, 0.0f, 2.0f));
            }
            Entity *entity_c = world->CreateEntity<Entity>("EntityCardShadowProbeC");
            ShadowProxy *proxy_c = entity_c ? entity_c->AddComponent<ShadowProxy>() : nullptr;
            if (entity_c)
            {
                world->Spatial().CreateTransform(entity_c->GetEntityID(), Mobility::Static);
                world->Spatial().GetTransformByEntity(entity_c->GetEntityID())
                    .SetLocalPosition(glm::vec3(10.0f, 0.0f, 2.0f));
            }
            card.texture_layer = 1u;
            ok = Check(proxy_b && proxy_b->SetCardShadowProxy(card), "entity B config rejected") && ok;
            ok = Check(proxy_c && proxy_c->SetCardShadowProxy(card), "entity C config rejected") && ok;
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = ExpectShadow(cascade, true, "multi-entity reuse broke active entity B shadow") && ok;
            if (proxy_b)
                proxy_b->SetCastShadow(false);
            if (proxy_c)
                proxy_c->SetCastShadow(false);
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = ExpectShadow(cascade, false, "multi-entity disable left stale shadow") && ok;

            // Cube body batch with SunFacingCard + custom alpha_cutoff (0.25f).
            ssbo::InstanceTransformBatchConfig cube_cfg;
            cube_cfg.orientation = ssbo::InstanceOrientationMode::World;
            cube_cfg.size = ssbo::InstanceSizeMode::World;
            cube_cfg.mobility = ssbo::InstanceBatchMobility::Static;
            const uint32_t cube_batch_idx = test_batches.CreateBatch(
                cube_cfg, 1u, "CubeCardShadowProbe", true, InstancePrimitiveType::Cube);
            const InstanceBatch *cube_batch = test_batches.GetBatch(cube_batch_idx);
            ssbo::InstanceTransformRow cube_row;
            cube_row.position[2] = 2.0f;
            cube_row.texture_layer = 1u;
            ok = Check(cube_batch && test_batches.AddBatchInstance(cube_batch_idx, cube_row) == 0u,
                       "cube batch instance add failed") && ok;
            scene::render::CardShadowProxyConfig cube_card;
            cube_card.selection = scene::render::CardShadowSelection::SunFacingCard;
            cube_card.exclude_self = false;
            cube_card.anchor_local[2] = -2.0f;
            cube_card.width = 4.0f;
            cube_card.height = 4.0f;
            cube_card.alpha_cutoff = 0.25f;
            cube_card.texture = array_handle;
            cube_card.texture_layer = 1u;
            ok = Check(test_batches.SetBatchCardShadowProxy(cube_batch_idx, cube_card),
                       "cube card config rejected") && ok;
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = ExpectShadow(cascade, true, "cube batch card proxy did not write shadow depth") && ok;
            test_batches.SetBatchEnabled(cube_batch_idx, false);
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();

            // Multi-cascade & mobility routing: Static entity writes static cascade 1;
            // Movable entity writes dynamic cascade 0 and must not enter static cascade 1.
            IRenderTarget *static_cascade = shadow->GetCascadeRenderTarget(1u);
            ok = Check(static_cascade != nullptr, "static cascade 1 missing") && ok;
            if (static_cascade)
            {
                if (proxy_b)
                    proxy_b->SetCastShadow(true);
                for (uint32_t i = 0u; i < 3u; ++i)
                    frame();
                ok = ExpectShadow(static_cascade, true, "static entity card did not write static cascade 1") && ok;
                if (proxy_b)
                    proxy_b->SetCastShadow(false);
                for (uint32_t i = 0u; i < 3u; ++i)
                    frame();
                ok = ExpectShadow(static_cascade, false, "disabled static entity card left stale cascade 1") && ok;

                Entity *movable_entity = world->CreateEntity<Entity>("MovableEntityCardProbe");
                ShadowProxy *movable_proxy = movable_entity ? movable_entity->AddComponent<ShadowProxy>() : nullptr;
                if (movable_entity)
                {
                    world->Spatial().CreateTransform(movable_entity->GetEntityID(), Mobility::Movable);
                    world->Spatial().GetTransformByEntity(movable_entity->GetEntityID())
                        .SetLocalPosition(glm::vec3(0.0f, 0.0f, 2.0f));
                }
                ok = Check(movable_proxy && movable_proxy->SetCardShadowProxy(card),
                           "movable entity card config rejected") && ok;
                for (uint32_t i = 0u; i < 3u; ++i)
                    frame();
                ok = ExpectShadow(cascade, true, "movable entity card did not write dynamic cascade 0") && ok;
                ok = ExpectShadow(static_cascade, false, "movable entity card leaked into static cascade 1") && ok;
                if (movable_proxy)
                    movable_proxy->SetCastShadow(false);
            }
        }
    }

    if (shadow)
        shadow->DisableMainLightShadow();
    ok = Check(app.Close().IsTerminalSuccess(), "application close failed") && ok;
    GLogInfo(u8"[CardShadowGPU] %s", ok ? u8"PASSED" : u8"FAILED");
    return ok ? 0 : 1;
}

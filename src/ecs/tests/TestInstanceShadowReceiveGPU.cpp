// P2C: explicit textured instance billboard shadow-receiving variant.
// Verifies default unlit output is unchanged, the enabled variant consumes
// production CSM through per-instance rows, alpha coverage is preserved, and
// compaction does not disturb the variant path.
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
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/render/shadow/CascadedShadowController.h>
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/world/assembly/OffscreenWorld.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/Smart.h>
#include <cmath>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace
{
    bool Check(bool value, const char *message)
    {
        if (!value)
            GLogError("[InstanceShadowReceiveGPU] %s", message);
        return value;
    }

    bool DecodeRgb(const TextureReadbackInfo &info, const uint8_t *p, float rgb[3])
    {
        if (info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            uint32_t v = 0u;
            memcpy(&v, p, sizeof(v));
            rgb[0] = static_cast<float>(v & 1023u) / 1023.0f;
            rgb[1] = static_cast<float>((v >> 10u) & 1023u) / 1023.0f;
            rgb[2] = static_cast<float>((v >> 20u) & 1023u) / 1023.0f;
            return true;
        }
        if (info.format == VK_FORMAT_R8G8B8A8_UNORM || info.format == VK_FORMAT_R8G8B8A8_SRGB)
        {
            rgb[0] = static_cast<float>(p[0]) / 255.0f;
            rgb[1] = static_cast<float>(p[1]) / 255.0f;
            rgb[2] = static_cast<float>(p[2]) / 255.0f;
            return true;
        }
        if (info.format == VK_FORMAT_B8G8R8A8_UNORM || info.format == VK_FORMAT_B8G8R8A8_SRGB)
        {
            rgb[0] = static_cast<float>(p[2]) / 255.0f;
            rgb[1] = static_cast<float>(p[1]) / 255.0f;
            rgb[2] = static_cast<float>(p[0]) / 255.0f;
            return true;
        }
        return false;
    }

    bool SampleCenterMean(IRenderTarget *target, uint32_t width, uint32_t height, float &out)
    {
        out = 0.0f;
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackColorTarget(target, pixels, 0, &info), "color readback failed")
         || !Check(info.valid && info.width == width && info.height == height
                   && info.pixel_size >= 4u
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "unexpected color readback dimensions"))
            return false;

        float sum = 0.0f;
        uint32_t count = 0u;
        for (uint32_t y = height / 2u - 16u; y < height / 2u + 16u; ++y)
            for (uint32_t x = width / 2u - 16u; x < width / 2u + 16u; ++x)
            {
                const uint8_t *p = pixels.GetData() + y * info.row_pitch + x * info.pixel_size;
                float rgb[3]{};
                if (!Check(DecodeRgb(info, p, rgb), "unsupported readback color format"))
                    return false;
                sum += (rgb[0] + rgb[1] + rgb[2]) / 3.0f;
                ++count;
            }
        out = sum / static_cast<float>(count);
        return true;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestInstanceShadowReceiveGPU"));
    AppFramework app(OS_TEXT("TestInstanceShadowReceiveGPU"));
    if (!app.Init(128, 128))
    {
        GLogWarning("[InstanceShadowReceiveGPU] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    {
        auto *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
        OffscreenWorldDesc desc;
        desc.width = 128u;
        desc.height = 128u;
        desc.name = "InstanceShadowReceiveProbe";
        desc.resource_prefix = "InstanceShadowReceiveProbe";
        desc.has_depth = true;
        desc.clear_color = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
        AutoDelete<OffscreenWorld> offscreen(
            OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
        ok = Check(offscreen && offscreen->GetRenderTarget(), "offscreen world creation failed");

        ECSContext *world = offscreen ? offscreen->GetWorld() : nullptr;
        IRenderTarget *rt = offscreen ? offscreen->GetRenderTarget() : nullptr;
        MainLightShadowSystem *shadow = nullptr;
        LightSystem *light = nullptr;
        InstanceRenderPipeline *pipeline = nullptr;
    instance_test::Harness test_batches;
        uint32_t billboard_index = UINT32_MAX;
        const InstanceBatch *billboard_batch = nullptr;
        TextureHandle array_handle{};

        if (ok)
        {
            EnsureCoreEcsSystems(world, rt);
            world->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);
            shadow = world->GetSystem<MainLightShadowSystem>().get();
            light = world->GetSystem<LightSystem>().get();
            pipeline = dynamic_cast<InstanceRenderPipeline *>(
                world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
    test_batches.Bind(pipeline);
            ok = Check(shadow && light && pipeline, "shadow systems or instance pipeline missing");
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
            ok = Check(shadow->EnableMainLightShadow(cfg, 256u), "enable main light shadow failed");

            Entity *camera_entity = world->CreateEntity<Entity>("ShadowReceiveCamera");
            auto *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
            ok = Check(camera != nullptr, "camera creation failed") && ok;
            if (camera)
            {
                camera->control_mode = CameraControlMode::Free;
                camera->custom_matrices = true;
                camera->position = math::Vector3f(0.0f, -10.0f, 0.0f);
                camera->forward = math::Vector3f(0.0f, 1.0f, 0.0f);
                camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
                camera->custom_view = math::LookAtMatrix(camera->position,
                                                         math::Vector3f(0.0f, 0.0f, 0.0f),
                                                         camera->world_up);
                camera->custom_projection = math::OrthoMatrix(-4.0f, 4.0f, -4.0f, 4.0f, 0.1f, 100.0f);
                camera->is_main_camera = true;
                camera->matrix_dirty = true;
                camera->viewport_info = rt->GetViewportInfo();
            }
        }

        auto *tex_mgr = graphics ? graphics->GetTextureManager() : nullptr;
        ::hgl::render::vulkan::Texture2DArray *array = tex_mgr
            ? tex_mgr->CreateTexture2DArray(AnsiString("ShadowReceiveBillboardArray"), 4u, 4u, 2u, PF_RGBA8UN, 1u)
            : nullptr;
        array_handle = array ? tex_mgr->WrapTextureAsset(array) : TextureHandle{};
        ok = Check(array && array_handle.IsValid(), "billboard texture array creation failed") && ok;
        if (ok)
        {
            ValueArray<uint8_t> texels;
            for (uint32_t layer = 0u; layer < 2u; ++layer)
                for (uint32_t i = 0u; i < 4u * 4u; ++i)
                {
                    const uint8_t pixel[4] = {
                        static_cast<uint8_t>(layer == 0u ? 0u : 255u),
                        static_cast<uint8_t>(layer == 0u ? 0u : 128u),
                        static_cast<uint8_t>(layer == 0u ? 0u : 0u),
                        static_cast<uint8_t>(layer == 0u ? 0u : 255u) };
                    texels.Add(pixel, 4);
                }
            ::hgl::render::vulkan::Buffer *upload = app.GetDevice()->CreateSSBO(
                AnsiString("ShadowReceiveBillboardUpload"),
                static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive,
                ::hgl::render::vulkan::BufferUpdateClass::Default);
            RectScope2ui scope;
            scope.Width = 4u;
            scope.Height = 4u;
            ok = Check(upload && tex_mgr->ChangeTexture2DArray(array, upload, scope, 0u, 2u),
                       "billboard texture upload failed") && ok;
            if (upload)
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload);
        }

        // Shadow-only sun-facing card caster positioned between the billboard
        // and the main light. Its owner row is the entity identity.
        if (ok)
        {
            Entity *card_entity = world->CreateEntity<Entity>("ShadowReceiveCaster");
            ShadowProxy *proxy = card_entity ? card_entity->AddComponent<ShadowProxy>() : nullptr;
            if (card_entity)
                world->Spatial().CreateTransform(card_entity->GetEntityID(), Mobility::Static);
            if (card_entity)
                world->Spatial().GetTransformByEntity(card_entity->GetEntityID())
                    .SetLocalPosition(glm::vec3(0.45f, -0.6f, 1.5f));
            scene::render::CardShadowProxyConfig card;
            card.selection = scene::render::CardShadowSelection::SunFacingCard;
            card.exclude_self = false;
            card.width = 4.0f;
            card.height = 4.0f;
            card.alpha_cutoff = 0.5f;
            card.texture = array_handle;
            card.texture_layer = 1u;
            ok = Check(proxy && proxy->SetCardShadowProxy(card),
                       "shadow caster card setup failed") && ok;
        }

        if (ok)
        {
            ssbo::InstanceTransformBatchConfig config;
            // World-space textured billboard, rotated to face the fixed camera;
            // World/World is also the existing color-culling/compaction path.
            config.orientation = ssbo::InstanceOrientationMode::World;
            config.size = ssbo::InstanceSizeMode::World;
            config.mobility = ssbo::InstanceBatchMobility::Static;
            billboard_index = test_batches.CreateBatch(config, 4u, "ShadowReceiveBillboard", true,
                                                     InstancePrimitiveType::Square);
            billboard_batch = test_batches.GetBatch(billboard_index);
            ok = Check(billboard_batch != nullptr, "billboard batch creation failed") && ok;
            ok = Check(!test_batches.SetBatchShadowReceive(billboard_index, true),
                       "shadow receive accepted without texture") && ok;
            ok = Check(!test_batches.SetBatchShadowReceive(9999u, true),
                       "invalid batch accepted shadow receive") && ok;
            ok = Check(test_batches.SetBatchTextureArray(billboard_index, array_handle),
                       "billboard texture bind failed") && ok;
            ok = Check(!test_batches.GetBatchShadowReceive(billboard_index),
                       "shadow receive must default to disabled") && ok;
            scene::render::CardShadowProxyConfig no_cast;
            no_cast.selection = scene::render::CardShadowSelection::Disabled;
            ok = Check(test_batches.SetBatchCardShadowProxy(billboard_index, no_cast),
                       "billboard cast disable failed") && ok;

            // Tiny first row is culled to exercise compaction of the surviving row.
            ssbo::InstanceTransformRow tiny;
            tiny.position[0] = 3.0f;
            tiny.rotation[0] = 1.0f;
            tiny.rotation[3] = 0.0f;
            tiny.scale[0] = tiny.scale[1] = tiny.scale[2] = 0.04f;
            tiny.texture_layer = 1u;
            ssbo::InstanceTransformRow main_row;
            main_row.position[0] = 0.0f;
            main_row.position[1] = 0.0f;
            main_row.position[2] = 0.0f;
            main_row.rotation[0] = 1.0f;
            main_row.rotation[3] = 0.0f;
            main_row.scale[0] = main_row.scale[1] = main_row.scale[2] = 2.2f;
            main_row.texture_layer = 1u;
            ok = Check(test_batches.AddBatchInstance(billboard_index, tiny) == 0u
                    && test_batches.AddBatchInstance(billboard_index, main_row) == 1u,
                       "billboard instance setup failed") && ok;
        }

        auto frame = [&]() {
            // Offscreen RenderTo does not acquire a swapchain, so drive the real
            // scene CSM prepass explicitly before the offscreen color pass.
            world->Tick(0.016f);
            world->Runner().ExecuteScenePrePassWorkflow(0.016f);
            offscreen->Render(0.016f);
        };
        auto sample = [&](float &out, const char *) -> bool {
            return SampleCenterMean(rt, 128u, 128u, out);
        };

        float default_mean = 0.0f;
        float receive_mean = 0.0f;
        float disabled_again_mean = 0.0f;
        float transparent_mean = 0.0f;
        if (ok)
        {
            for (uint32_t i = 0u; i < 4u; ++i)
                frame();
            ok = Check(sample(default_mean, "default") && default_mean > 0.35f,
                       "default unlit billboard color missing") && ok;

            ok = Check(test_batches.SetBatchShadowReceive(billboard_index, true)
                    && test_batches.GetBatchShadowReceive(billboard_index),
                       "enable shadow receive failed") && ok;

            InstanceRenderPipeline::SmallObjectCullingConfig cull;
            cull.color_enabled = true;
            cull.color_min_projected_pixels = 10.0f;
            ok = Check(pipeline->SetSmallObjectCulling(cull),
                       "color compaction threshold rejected") && ok;
            pipeline->ResetCullingStats();

            for (uint32_t i = 0u; i < 5u; ++i)
                frame();
            ok = Check(sample(receive_mean, "receive"), "shadow receive readback failed") && ok;
            const auto &stats = pipeline->GetCullingStats();
            ok = Check(stats.instances_culled >= 1u && stats.instances_submitted >= 1u,
                       "compaction did not cull the tiny row") && ok;
            ok = Check(receive_mean > 0.02f && receive_mean < default_mean * 0.35f,
                       "shadow-receiving billboard was not darkened by production CSM") && ok;

            ok = Check(!test_batches.SetBatchTextureArray(billboard_index, TextureHandle{}),
                       "shadow-receiving billboard accepted clearing its texture") && ok;
            test_batches.ClearBatchTextureArray(billboard_index);
            ok = Check(test_batches.GetBatchShadowReceive(billboard_index),
                       "rejected clear reset shadow receive or texture") && ok;
            float retained_receive_mean = 0.0f;
            for (uint32_t i = 0u; i < 2u; ++i)
                frame();
            ok = Check(sample(retained_receive_mean, "retained receive")
                    && std::fabs(retained_receive_mean - receive_mean) < 0.02f,
                       "rejected clear changed shadow-receiving output") && ok;

            // Alpha-test coverage must survive valid texture replacement and
            // still discard transparent texels in the receiving variant.
            ok = Check(test_batches.SetBatchCoverage(billboard_index,
                        InstanceRenderPipeline::InstanceCoverageMode::AlphaTest)
                    && test_batches.SetBatchTextureArray(billboard_index, array_handle)
                    && test_batches.GetBatchShadowReceive(billboard_index),
                       "alpha-test coverage or shadow receive was lost on texture replacement") && ok;
            ok = Check(!test_batches.SetBatchTextureArray(billboard_index, TextureHandle{}),
                       "shadow-receiving alpha-tested billboard accepted clear") && ok;
            ssbo::InstanceTransformRow row = *billboard_batch->GetInstance(1u);
            row.texture_layer = 0u;
            ok = Check(test_batches.SetBatchInstance(billboard_index, 1u, row),
                       "transparent layer switch failed") && ok;
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = Check(sample(transparent_mean, "transparent") && transparent_mean < 0.005f,
                       "alpha-tested transparent billboard was not discarded") && ok;

            row.texture_layer = 1u;
            ok = Check(test_batches.SetBatchInstance(billboard_index, 1u, row),
                       "opaque layer restore failed") && ok;
            ok = Check(test_batches.SetBatchCoverage(billboard_index,
                        InstanceRenderPipeline::InstanceCoverageMode::Opaque),
                       "coverage restore failed") && ok;

            ok = Check(test_batches.SetBatchShadowReceive(billboard_index, false),
                       "disable shadow receive failed") && ok;
            for (uint32_t i = 0u; i < 3u; ++i)
                frame();
            ok = Check(sample(disabled_again_mean, "disabled")
                    && std::fabs(disabled_again_mean - default_mean) < 0.02f,
                       "disabling shadow receive did not restore default unlit output") && ok;
        }

        const auto prepared = app.PrepareClose();
        ok = Check(prepared.status == DeviceCloseStatus::GatePrepared,
                   "application failed to prove quiescence") && ok;
        if (offscreen)
        {
            AnsiString reason;
            if (!offscreen->DestroyDependents(reason))
            {
                GLogError("[InstanceShadowReceiveGPU] close failed: %s", reason.c_str());
                offscreen.Discard();
                ok = false;
            }
        }
    }

    ok = Check(app.Close().IsTerminalSuccess(), "application close failed") && ok;
    if (ok)
        GLogInfo("[InstanceShadowReceiveGPU] PASSED");
    return ok ? 0 : 1;
}

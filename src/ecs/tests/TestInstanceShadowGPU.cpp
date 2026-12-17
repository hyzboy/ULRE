#include <hgl/app/AppFramework.h>
#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include <hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include <hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include <hgl/scene/render/shadow/CascadedShadowController.h>
#include <hgl/scene/core/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/vk/buffer/Buffer.h>
#include <hgl/vk/Device.h>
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

    bool ReadShadowDepthCount(IRenderTarget *target, uint32_t width, uint32_t height, uint32_t &non_zero)
    {
        non_zero = 0u;
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackDepthTarget(target, pixels, &info), "depth readback failed")
         || !Check(info.valid && info.width == width && info.height == height
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "unexpected depth readback dimensions"))
            return false;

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
        return true;
    }

    bool CountShadowDepth(IRenderTarget *target, uint32_t width, uint32_t height, bool expect_positive)
    {
        uint32_t non_zero = 0u;
        if (!ReadShadowDepthCount(target, width, height, non_zero))
            return false;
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
    CameraComponent *camera = nullptr;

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
        camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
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

        // Masked texture-array caster: each layer has a different alpha profile.
        pipeline->SetBatchEnabled(batch_index, false);
        ok = Check(!pipeline->SetBatchCoverage(batch_index, InstanceRenderPipeline::InstanceCoverageMode::AlphaTest),
                   "untextured batch accepted masked coverage") && ok;

        auto *tex_mgr = app.GetECSContext()->Environment().GetGraphicsContext()->GetTextureManager();
        vk::Texture2DArray *array = tex_mgr
            ? tex_mgr->CreateTexture2DArray(AnsiString("InstanceMaskedProbeArray"), 4u, 4u, 2u, PF_RGBA8UN, 1u)
            : nullptr;
        TextureHandle array_handle = array ? tex_mgr->WrapTextureAsset(array) : TextureHandle{};
        ok = Check(array && array_handle.IsValid(), "masked texture array creation failed") && ok;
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
            vk::Buffer *upload = app.GetDevice()->CreateSSBO(
                AnsiString("InstanceMaskedArrayUpload"),
                static_cast<VkDeviceSize>(texels.GetCount()),
                texels.GetData(), vk::BufferAllocPolicy::Auto, vk::SharingMode::Exclusive,
                vk::BufferUpdateClass::Default);
            RectScope2ui scope;
            scope.Width = 4u;
            scope.Height = 4u;
            ok = Check(upload && tex_mgr->ChangeTexture2DArray(array, upload, scope, 0u, 2u),
                       "masked texture array upload failed") && ok;
            if (upload)
                vk::BufferLifecycleAccess::Destroy(upload);
        }

        uint32_t masked_index = UINT32_MAX;
        InstanceBatch *masked_batch = nullptr;
        if (ok)
        {
            ssbo::InstanceTransformBatchConfig masked_cfg;
            masked_cfg.orientation = ssbo::InstanceOrientationMode::World;
            masked_cfg.size = ssbo::InstanceSizeMode::World;
            masked_cfg.mobility = ssbo::InstanceBatchMobility::Static;
            masked_index = pipeline->CreateBatch(masked_cfg, 1, "MaskedShadowProbe", true,
                                                 InstancePrimitiveType::Cube);
            masked_batch = pipeline->GetBatch(masked_index);
            ok = Check(masked_batch && pipeline->SetBatchTextureArray(masked_index, array_handle),
                       "masked instance batch setup failed") && ok;
            ssbo::InstanceTransformRow row;
            row.scale[0] = row.scale[1] = row.scale[2] = 1.0f;
            row.texture_layer = 0u;
            ok = Check(masked_batch && masked_batch->AddInstance(row) == 0u,
                       "masked instance add failed") && ok;
            ok = Check(pipeline->SetBatchCoverage(masked_index,
                        InstanceRenderPipeline::InstanceCoverageMode::AlphaTest),
                       "alpha-test coverage rejected") && ok;
            ok = Check(!pipeline->SetBatchTextureArray(masked_index, TextureHandle{}),
                       "alpha-tested batch accepted clearing its texture") && ok;
            pipeline->ClearBatchTextureArray(masked_index);
            ok = Check(pipeline->SetBatchTextureArray(masked_index, array_handle),
                       "alpha-tested batch could not replace texture") && ok;
        }

        if (ok)
        {
            for (uint32_t i = 0; i < 3; ++i)
                frame();
            ok = Check(CountShadowDepth(cascade, 256, 256, false),
                       "transparent layer 0 wrote alpha-tested shadow depth") && ok;

            ssbo::InstanceTransformRow opaqueRow = *masked_batch->GetInstance(0);
            opaqueRow.texture_layer = 1u;
            ok = Check(masked_batch->SetInstance(0u, opaqueRow), "opaque layer switch failed") && ok;
            for (uint32_t i = 0; i < 3; ++i)
                frame();
            ok = Check(CountShadowDepth(cascade, 256, 256, true),
                       "opaque layer 1 did not write alpha-tested shadow depth") && ok;

            uint32_t opaque_pixels = 0u;
            uint32_t dither_pixels = 0u;
            ok = Check(ReadShadowDepthCount(cascade, 256, 256, opaque_pixels), "opaque count failed") && ok;
            ssbo::InstanceTransformRow clearRow = *masked_batch->GetInstance(0);
            clearRow.texture_layer = 0u;
            ok = Check(pipeline->SetBatchCoverage(masked_index,
                        InstanceRenderPipeline::InstanceCoverageMode::Dither)
                    && pipeline->SetBatchTextureArray(masked_index, array_handle),
                       "dither coverage or texture replacement failed") && ok;
            ok = Check(masked_batch->SetInstance(0u, clearRow), "dither layer switch failed") && ok;
            for (uint32_t i = 0; i < 3; ++i)
                frame();
            ok = Check(ReadShadowDepthCount(cascade, 256, 256, dither_pixels), "dither count failed") && ok;
            ok = Check(opaque_pixels > 16u && dither_pixels < opaque_pixels,
                       "dither did not reduce transparent layer coverage") && ok;
        }

        // Static cascade 1 resource-state and content-revision coverage.
        auto upload_layer_alpha = [&](const uint32_t layer, const uint8_t alpha) -> bool {
            if (!tex_mgr || !array)
                return false;
            ValueArray<uint8_t> texels;
            for (uint32_t i = 0u; i < 4u * 4u; ++i)
            {
                const uint8_t pixel[4] = { 255u, 255u, 255u, alpha };
                texels.Add(pixel, 4);
            }
            vk::Buffer *upload = app.GetDevice()->CreateSSBO(
                AnsiString("InstanceStaticCascadeUpload"),
                static_cast<VkDeviceSize>(texels.GetCount()),
                texels.GetData(), vk::BufferAllocPolicy::Auto, vk::SharingMode::Exclusive,
                vk::BufferUpdateClass::Default);
            RectScope2ui scope;
            scope.Width = 4u;
            scope.Height = 4u;
            const bool changed = upload && tex_mgr->ChangeTexture2DArray(array, upload, scope, layer, 1u);
            if (upload)
                vk::BufferLifecycleAccess::Destroy(upload);
            return changed;
        };

        IRenderTarget *cascade1 = shadow ? shadow->GetCascadeRenderTarget(1) : nullptr;
        scene::CascadedShadowController *controller = shadow ? shadow->GetShadowController() : nullptr;
        ok = Check(cascade1 && controller, "static cascade target/controller unavailable") && ok;

        uint32_t c1_index = UINT32_MAX;
        InstanceBatch *c1_batch = nullptr;
        if (ok)
        {
            ssbo::InstanceTransformBatchConfig c1_cfg;
            c1_cfg.orientation = ssbo::InstanceOrientationMode::World;
            c1_cfg.size = ssbo::InstanceSizeMode::World;
            c1_cfg.mobility = ssbo::InstanceBatchMobility::Static;
            c1_index = pipeline->CreateBatch(c1_cfg, 1, "StaticCascadeOneProbe", true,
                                             InstancePrimitiveType::Cube);
            c1_batch = pipeline->GetBatch(c1_index);
            ssbo::InstanceTransformRow row;
            row.position[0] = 15.0f;
            row.scale[0] = row.scale[1] = row.scale[2] = 1.5f;
            row.texture_layer = 1u;
            ok = Check(c1_batch && c1_batch->AddInstance(row) == 0u
                    && pipeline->SetBatchTextureArray(c1_index, array_handle)
                    && pipeline->SetBatchCoverage(c1_index,
                           InstanceRenderPipeline::InstanceCoverageMode::AlphaTest),
                       "cascade 1 static probe setup failed") && ok;
        }

        if (ok)
        {
            for (uint32_t i = 0; i < 4; ++i)
                frame();
            ok = Check(CountShadowDepth(cascade1, 256, 256, true),
                       "static caster missing from cascade 1") && ok;

            const uint32_t inv_stable = controller->GetInvalidateCallCount();
            const uint32_t full_stable = controller->GetFullUpdateCallCount(1);
            for (uint32_t i = 0; i < 3; ++i)
                frame();
            ok = Check(controller->GetInvalidateCallCount() == inv_stable
                    && controller->GetFullUpdateCallCount(1) == full_stable,
                       "stable static cascade kept invalidating") && ok;

            TextureAsset *array_asset = tex_mgr ? tex_mgr->ResolveTextureAsset(array_handle) : nullptr;
            ok = Check(array_asset != nullptr, "texture array asset unavailable") && ok;
            if (array_asset)
            {
                array_asset->FailAsyncLoad("static cascade readiness probe");
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(controller->GetInvalidateCallCount() == inv_stable + 1u,
                           "unavailable texture did not invalidate static cascade once") && ok;
                ok = Check(CountShadowDepth(cascade1, 256, 256, false),
                           "stale shadow remained while texture unavailable") && ok;

                ok = Check(array_asset->CommitAsyncTexture(array), "texture readiness restore failed") && ok;
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(controller->GetInvalidateCallCount() == inv_stable + 2u,
                           "texture readiness did not invalidate static cascade once") && ok;
                ok = Check(CountShadowDepth(cascade1, 256, 256, true),
                           "shadow did not return after texture became ready") && ok;

                const uint32_t inv_ready = controller->GetInvalidateCallCount();
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(controller->GetInvalidateCallCount() == inv_ready,
                           "ready texture kept invalidating static cascade") && ok;

                ssbo::InstanceTransformRow row = *c1_batch->GetInstance(0);
                row.texture_layer = 0u;
                ok = Check(c1_batch->SetInstance(0u, row), "static layer switch failed") && ok;
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(controller->GetInvalidateCallCount() == inv_ready + 1u
                        && CountShadowDepth(cascade1, 256, 256, false),
                           "static layer switch did not clear cascade 1 depth") && ok;

                const uint32_t inv_layer = controller->GetInvalidateCallCount();
                ok = Check(upload_layer_alpha(0u, 255u), "opaque layer content upload failed") && ok;
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(controller->GetInvalidateCallCount() == inv_layer + 1u,
                           "alpha content rewrite did not invalidate static cascade") && ok;
                ok = Check(CountShadowDepth(cascade1, 256, 256, true),
                           "rewritten opaque layer did not restore cascade 1 depth") && ok;

                const uint32_t inv_opaque = controller->GetInvalidateCallCount();
                ok = Check(upload_layer_alpha(0u, 0u), "transparent layer content upload failed") && ok;
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(controller->GetInvalidateCallCount() == inv_opaque + 1u
                        && CountShadowDepth(cascade1, 256, 256, false),
                           "rewritten transparent layer left stale cascade 1 depth") && ok;

                ok = Check(pipeline->SetBatchCoverage(c1_index, InstanceRenderPipeline::InstanceCoverageMode::Opaque),
                           "static coverage switch failed") && ok;
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(controller->GetInvalidateCallCount() == inv_opaque + 2u
                        && CountShadowDepth(cascade1, 256, 256, true),
                           "coverage switch did not update static cascade") && ok;

                row.texture_layer = 1u;
                ok = Check(c1_batch->SetInstance(0u, row)
                        && pipeline->SetBatchCoverage(c1_index, InstanceRenderPipeline::InstanceCoverageMode::AlphaTest),
                           "static probe restore failed") && ok;
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(CountShadowDepth(cascade1, 256, 256, true),
                           "restored static cascade probe missing") && ok;
            }
        }

        // Dynamic instance edits and color-only culling must not invalidate the
        // static cascade cache or replace its depth.
        if (ok && cascade1 && controller && c1_batch)
        {
            ssbo::InstanceTransformBatchConfig dyn_cfg;
            dyn_cfg.orientation = ssbo::InstanceOrientationMode::World;
            dyn_cfg.size = ssbo::InstanceSizeMode::World;
            dyn_cfg.mobility = ssbo::InstanceBatchMobility::Dynamic;
            const uint32_t dyn_index = pipeline->CreateBatch(dyn_cfg, 1, "DynamicShadowIsolationProbe",
                                                              true, InstancePrimitiveType::Cube);
            InstanceBatch *dyn_batch = pipeline->GetBatch(dyn_index);
            ssbo::InstanceTransformRow dyn_row;
            dyn_row.position[0] = 4.0f;
            dyn_row.scale[0] = dyn_row.scale[1] = dyn_row.scale[2] = 1.0f;
            ok = Check(dyn_batch && dyn_batch->AddInstance(dyn_row) == 0u,
                       "dynamic shadow isolation batch setup failed") && ok;
            for (uint32_t i = 0; i < 3; ++i)
                frame();

            uint32_t static_pixels = 0u;
            uint32_t dyn_pixels = 0u;
            ok = Check(ReadShadowDepthCount(cascade1, 256, 256, static_pixels)
                    && CountShadowDepth(cascade1, 256, 256, true),
                       "static cascade baseline missing") && ok;
            const uint32_t inv_base = controller->GetInvalidateCallCount();
            const uint32_t full_base = controller->GetFullUpdateCallCount(1);
            const uint32_t hit_base = controller->GetHitUpdateCallCount(1);

            for (uint32_t step = 0u; step < 5u && dyn_batch; ++step)
            {
                ssbo::InstanceTransformRow moving = *dyn_batch->GetInstance(0);
                moving.position[0] = 4.0f + static_cast<float>(step) * 0.75f;
                moving.position[2] = static_cast<float>(step % 2u) * 0.5f;
                ok = Check(dyn_batch->SetInstance(0u, moving), "dynamic instance edit failed") && ok;
                frame();
                ok = Check(controller->GetInvalidateCallCount() == inv_base
                        && controller->GetFullUpdateCallCount(1) == full_base
                        && ReadShadowDepthCount(cascade1, 256, 256, dyn_pixels)
                        && dyn_pixels == static_pixels,
                           "dynamic instance edit invalidated or changed static cascade") && ok;
            }
            ok = Check(controller->GetHitUpdateCallCount(1) > hit_base,
                       "static cascade did not reuse its cache after dynamic edits") && ok;

            pipeline->SetBatchEnabled(dyn_index, false);
            for (uint32_t i = 0; i < 2; ++i)
                frame();
            ok = Check(controller->GetInvalidateCallCount() == inv_base
                    && controller->GetFullUpdateCallCount(1) == full_base
                    && ReadShadowDepthCount(cascade1, 256, 256, dyn_pixels)
                    && dyn_pixels == static_pixels,
                       "disabling dynamic batch invalidated static cascade") && ok;

            pipeline->SetBatchEnabled(dyn_index, true);
            for (uint32_t i = 0; i < 2; ++i)
                frame();
            ok = Check(controller->GetInvalidateCallCount() == inv_base
                    && controller->GetFullUpdateCallCount(1) == full_base
                    && ReadShadowDepthCount(cascade1, 256, 256, dyn_pixels)
                    && dyn_pixels == static_pixels,
                       "enabling dynamic batch invalidated static cascade") && ok;

            InstanceRenderPipeline::SmallObjectCullingConfig color_cull;
            color_cull.color_enabled = true;
            color_cull.color_min_projected_pixels = 40.0f;
            ok = Check(pipeline->SetSmallObjectCulling(color_cull),
                       "color-only culling setup failed") && ok;
            for (uint32_t i = 0; i < 2; ++i)
                frame();
            ok = Check(controller->GetInvalidateCallCount() == inv_base
                    && controller->GetFullUpdateCallCount(1) == full_base
                    && ReadShadowDepthCount(cascade1, 256, 256, dyn_pixels)
                    && dyn_pixels == static_pixels,
                       "color-only culling invalidated static cascade") && ok;

            ok = Check(pipeline->SetSmallObjectCulling(InstanceRenderPipeline::SmallObjectCullingConfig{}),
                       "color-only culling reset failed") && ok;
            for (uint32_t i = 0; i < 2; ++i)
                frame();
            ok = Check(controller->GetInvalidateCallCount() == inv_base
                    && controller->GetFullUpdateCallCount(1) == full_base
                    && CountShadowDepth(cascade1, 256, 256, true),
                       "color culling reset invalidated or changed cascade 1") && ok;
        }

        // View-dependent World-size caster uses the reference observation camera
        // for orientation while the active shadow camera still projects the depth.
        if (ok && cascade && camera)
        {
            for (uint32_t i = 0u; i < pipeline->GetBatchCount(); ++i)
                pipeline->SetBatchEnabled(i, false);

            ssbo::InstanceTransformBatchConfig view_cfg;
            view_cfg.orientation = ssbo::InstanceOrientationMode::FaceCameraLocalY;
            view_cfg.size = ssbo::InstanceSizeMode::World;
            view_cfg.mobility = ssbo::InstanceBatchMobility::Dynamic;
            const uint32_t view_index = pipeline->CreateBatch(view_cfg, 1u, "ReferenceViewBillboardProbe",
                                                               true, InstancePrimitiveType::Cube);
            InstanceBatch *view_batch = pipeline->GetBatch(view_index);
            ssbo::InstanceTransformRow view_row;
            view_row.position[0] = -3.0f;
            view_row.position[2] = 1.0f;
            view_row.scale[0] = 1.8f;
            view_row.scale[1] = 0.45f;
            view_row.scale[2] = 0.9f;
            ok = Check(view_batch && view_batch->AddInstance(view_row) == 0u
                    && pipeline->GetBatchCastShadow(view_index) == false
                    && pipeline->SetBatchCastShadow(view_index, true)
                    && pipeline->GetBatchCastShadow(view_index),
                       "view-dependent World-size shadow opt-in failed") && ok;

            for (uint32_t i = 0; i < 3; ++i)
                frame();
            uint32_t view_pixels_a = 0u;
            uint32_t view_pixels_b = 0u;
            ok = Check(ReadShadowDepthCount(cascade, 256, 256, view_pixels_a)
                    && view_pixels_a > 16u,
                       "view-dependent billboard did not write shadow depth") && ok;

            camera->yaw = 75.0f;
            camera->matrix_dirty = true;
            for (uint32_t i = 0; i < 3; ++i)
                frame();
            ok = Check(ReadShadowDepthCount(cascade, 256, 256, view_pixels_b)
                    && view_pixels_b > 16u,
                       "view-dependent billboard vanished after reference camera rotation") && ok;
            GLogInfo("[InstanceShadowGPU] reference view billboard pixels yaw0=%u yaw75=%u",
                     view_pixels_a, view_pixels_b);
            ok = Check(view_pixels_a != view_pixels_b,
                       "reference camera rotation did not change billboard shadow silhouette") && ok;

            pipeline->SetBatchEnabled(view_index, false);
            ssbo::InstanceTransformBatchConfig fixed_cfg = view_cfg;
            fixed_cfg.orientation = ssbo::InstanceOrientationMode::FaceCameraLocalY;
            fixed_cfg.size = ssbo::InstanceSizeMode::FixedPixelSize;
            const uint32_t fixed_index = pipeline->CreateBatch(fixed_cfg, 1u, "FixedPixelNeverCasts",
                                                                true, InstancePrimitiveType::Cube);
            InstanceBatch *fixed_batch = pipeline->GetBatch(fixed_index);
            ok = Check(fixed_batch && fixed_batch->AddInstance(view_row) == 0u
                    && !pipeline->SetBatchCastShadow(fixed_index, true)
                    && !pipeline->GetBatchCastShadow(fixed_index),
                       "FixedPixelSize accepted shadow casting opt-in") && ok;
            for (uint32_t i = 0; i < 3; ++i)
                frame();
            ok = Check(CountShadowDepth(cascade, 256, 256, false),
                       "FixedPixelSize billboard produced shadow depth") && ok;

            // Static view-dependent casters invalidate the rolling cache when the
            // reference camera changes, and stay stable while it is unchanged.
            IRenderTarget *view_cascade1 = shadow->GetCascadeRenderTarget(1);
            scene::CascadedShadowController *view_controller = shadow->GetShadowController();
            ok = Check(view_cascade1 && view_controller,
                       "cascade 1 shadow cache probe unavailable") && ok;
            if (view_cascade1 && view_controller)
            {
                view_cfg.mobility = ssbo::InstanceBatchMobility::Static;
                const uint32_t static_view_index = pipeline->CreateBatch(
                    view_cfg, 1u, "StaticReferenceViewShadowProbe", true, InstancePrimitiveType::Cube);
                InstanceBatch *static_view_batch = pipeline->GetBatch(static_view_index);
                ssbo::InstanceTransformRow static_row = view_row;
                static_row.position[0] = 15.0f;
                ok = Check(static_view_batch && static_view_batch->AddInstance(static_row) == 0u
                        && pipeline->SetBatchCastShadow(static_view_index, true),
                           "static reference-view shadow probe setup failed") && ok;
                for (uint32_t i = 0; i < 3; ++i)
                    frame();
                ok = Check(CountShadowDepth(view_cascade1, 256, 256, true),
                           "static reference-view caster missing from cascade 1") && ok;
                const uint32_t inv_view_stable = view_controller->GetInvalidateCallCount();
                for (uint32_t i = 0; i < 3; ++i)
                    frame();
                ok = Check(view_controller->GetInvalidateCallCount() == inv_view_stable,
                           "static reference-view caster invalidated while reference camera was unchanged") && ok;

                camera->yaw = 150.0f;
                camera->matrix_dirty = true;
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(view_controller->GetInvalidateCallCount() == inv_view_stable + 1u,
                           "reference camera rotation did not invalidate the static shadow cache") && ok;
                const uint32_t inv_view_rotated = view_controller->GetInvalidateCallCount();
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(view_controller->GetInvalidateCallCount() == inv_view_rotated
                        && CountShadowDepth(view_cascade1, 256, 256, true),
                           "static reference-view cache did not settle after camera rotation") && ok;

                pipeline->SetBatchEnabled(static_view_index, false);
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(view_controller->GetInvalidateCallCount() == inv_view_rotated + 1u
                        && CountShadowDepth(view_cascade1, 256, 256, false),
                           "disabling static reference-view caster left stale cascade depth") && ok;
                const uint32_t inv_fixed_only = view_controller->GetInvalidateCallCount();
                camera->yaw = 30.0f;
                camera->matrix_dirty = true;
                for (uint32_t i = 0; i < 2; ++i)
                    frame();
                ok = Check(view_controller->GetInvalidateCallCount() == inv_fixed_only,
                           "reference camera rotation invalidated cache with only FixedPixelSize remaining") && ok;

                // Per-instance Texture2DArray coverage on the same view-dependent caster.
                ok = Check(array && array_handle.IsValid(),
                           "masked texture array unavailable for view-dependent coverage") && ok;
                if (ok)
                {
                    ok = Check(pipeline->SetBatchTextureArray(static_view_index, array_handle)
                            && pipeline->SetBatchCoverage(static_view_index,
                                   InstanceRenderPipeline::InstanceCoverageMode::AlphaTest),
                               "view-dependent masked coverage setup failed") && ok;
                    ssbo::InstanceTransformRow masked_row = *static_view_batch->GetInstance(0u);
                    masked_row.texture_layer = 0u;
                    ok = Check(static_view_batch->SetInstance(0u, masked_row),
                               "view-dependent transparent layer switch failed") && ok;
                    pipeline->SetBatchEnabled(static_view_index, true);
                    for (uint32_t i = 0; i < 3; ++i)
                        frame();
                    ok = Check(CountShadowDepth(view_cascade1, 256, 256, false),
                               "view-dependent AlphaTest transparent layer wrote shadow depth") && ok;

                    masked_row.texture_layer = 1u;
                    ok = Check(static_view_batch->SetInstance(0u, masked_row),
                               "view-dependent opaque layer switch failed") && ok;
                    for (uint32_t i = 0; i < 3; ++i)
                        frame();
                    uint32_t view_opaque_pixels = 0u;
                    uint32_t view_dither_pixels = 0u;
                    ok = Check(ReadShadowDepthCount(view_cascade1, 256, 256, view_opaque_pixels)
                            && view_opaque_pixels > 16u,
                               "view-dependent AlphaTest opaque layer wrote no shadow depth") && ok;

                    masked_row.texture_layer = 0u;
                    ok = Check(static_view_batch->SetInstance(0u, masked_row)
                            && pipeline->SetBatchCoverage(static_view_index,
                                   InstanceRenderPipeline::InstanceCoverageMode::Dither),
                               "view-dependent Dither setup failed") && ok;
                    for (uint32_t i = 0; i < 3; ++i)
                        frame();
                    ok = Check(ReadShadowDepthCount(view_cascade1, 256, 256, view_dither_pixels)
                            && view_dither_pixels < view_opaque_pixels,
                               "view-dependent Dither did not approximate transparent coverage") && ok;

                    ok = Check(!pipeline->SetBatchCoverage(static_view_index,
                                   InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend),
                               "AlphaBlend accepted while explicit view shadow casting was enabled") && ok;
                    ok = Check(pipeline->SetBatchCastShadow(static_view_index, false)
                            && pipeline->SetBatchCoverage(static_view_index,
                                   InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend)
                            && !pipeline->SetBatchCastShadow(static_view_index, true),
                               "AlphaBlend accepted view-dependent shadow casting") && ok;
                    for (uint32_t i = 0; i < 3; ++i)
                        frame();
                    ok = Check(CountShadowDepth(view_cascade1, 256, 256, false),
                               "AlphaBlend view-dependent billboard leaked into shadow map") && ok;
                }
            }
        }

        // FixedPixelSize card proxies must not render through CSM or owner layers,
        // and reconfiguring a cached static World card batch must invalidate it.
        if (ok && shadow && cascade && tex_mgr && array_handle.IsValid())
        {
            auto *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
            auto *buffer_mgr = graphics ? graphics->GetBufferManager() : nullptr;
            auto *controller = shadow->GetShadowController();
            for (uint32_t i = 0u; i < pipeline->GetBatchCount(); ++i)
                pipeline->SetBatchEnabled(i, false);

            ssbo::InstanceTransformBatchConfig card_cfg;
            card_cfg.orientation = ssbo::InstanceOrientationMode::AxisLocked;
            card_cfg.size = ssbo::InstanceSizeMode::World;
            card_cfg.mobility = ssbo::InstanceBatchMobility::Static;
            const uint32_t card_index = pipeline->CreateBatch(
                card_cfg, 1u, "StaticWorldCardFixedProxyProbe", true, InstancePrimitiveType::Square);
            InstanceBatch *card_batch = pipeline->GetBatch(card_index);
            scene::render::CardShadowProxyConfig card_proxy{};
            card_proxy.selection = scene::render::CardShadowSelection::SunFacingCard;
            card_proxy.exclude_self = true;
            card_proxy.width = 3.0f;
            card_proxy.height = 3.0f;
            card_proxy.texture = array_handle;
            card_proxy.texture_layer = 1u;
            ssbo::InstanceTransformRow card_row;
            card_row.position[2] = 1.0f;
            card_row.rotation[3] = 1.0f;
            card_row.scale[0] = card_row.scale[1] = card_row.scale[2] = 1.0f;
            card_row.texture_layer = 1u;
            card_row.pixel_size[0] = 56.0f;
            card_row.pixel_size[1] = 38.0f;
            ok = Check(card_batch
                    && pipeline->SetBatchTextureArray(card_index, array_handle)
                    && pipeline->SetBatchCardShadowProxy(card_index, card_proxy)
                    && card_batch->AddInstance(card_row) == 0u,
                       "static World card proxy setup failed") && ok;
            if (ok && buffer_mgr && controller)
            {
                for (uint32_t i = 0u; i < 3u; ++i)
                    frame();
                const scene::render::CardShadowLayerTargets *targets =
                    shadow->GetCardShadowLayerTargets(0u);
                IRenderTarget *layer = targets ? targets->GetTarget(1u) : nullptr;
                uint32_t layer_depth = 0u;
                ok = Check(shadow->GetCardShadowPartitionPublishedMask() == 3u
                        && CountShadowDepth(cascade, 256, 256, false)
                        && layer && ReadShadowDepthCount(layer, 256, 256, layer_depth)
                        && layer_depth > 16u,
                           "World static card proxy did not populate owner layers only") && ok;

                const uint32_t inv_before = controller->GetInvalidateCallCount();
                ssbo::InstanceTransformBatchConfig fixed_card_cfg = card_cfg;
                fixed_card_cfg.size = ssbo::InstanceSizeMode::FixedPixelSize;
                ok = Check(card_batch->ReleaseGPU(buffer_mgr, "fixed card CSM probe")
                        && card_batch->Configure(fixed_card_cfg, 1u)
                        && card_batch->AddInstance(card_row) == 0u,
                           "cached card batch reconfigure to FixedPixelSize failed") && ok;
                for (uint32_t i = 0u; i < 3u; ++i)
                    frame();
                ok = Check(controller->GetInvalidateCallCount() > inv_before
                        && shadow->GetCardShadowPartitionPublishedMask() == 0u
                        && CountShadowDepth(cascade, 256, 256, false),
                           "FixedPixelSize reconfigured card proxy was not excluded or invalidated") && ok;

                const uint32_t inv_fixed = controller->GetInvalidateCallCount();
                ok = Check(card_batch->ReleaseGPU(buffer_mgr, "world card CSM restore")
                        && card_batch->Configure(card_cfg, 1u)
                        && card_batch->AddInstance(card_row) == 0u,
                           "cached card batch restore to World failed") && ok;
                for (uint32_t i = 0u; i < 3u; ++i)
                    frame();
                const scene::render::CardShadowLayerTargets *restored_targets =
                    shadow->GetCardShadowLayerTargets(0u);
                IRenderTarget *restored_layer = restored_targets ? restored_targets->GetTarget(1u) : nullptr;
                uint32_t restored_depth = 0u;
                ok = Check(controller->GetInvalidateCallCount() > inv_fixed
                        && shadow->GetCardShadowPartitionPublishedMask() == 3u
                        && restored_layer && ReadShadowDepthCount(restored_layer, 256, 256, restored_depth)
                        && restored_depth > 16u,
                           "World-size card proxy did not recover after reconfigure") && ok;
                GLogInfo("[InstanceShadowGPU] card proxy layer depth=%u restored=%u",
                         layer_depth, restored_depth);
                pipeline->SetBatchEnabled(card_index, false);
                for (uint32_t i = 0u; i < 2u; ++i)
                    frame();
                ok = Check(shadow->GetCardShadowPartitionPublishedMask() == 0u
                        && CountShadowDepth(cascade, 256, 256, false),
                           "disabled card proxy left partition or ordinary shadow depth") && ok;
            }
        }

        // World+World AlphaBlend stays transparent and out of the shadow pass
        // after switching to a different valid texture array.
        if (ok && shadow && cascade && tex_mgr && array_handle.IsValid())
        {
            vk::Texture2DArray *replacement = tex_mgr->CreateTexture2DArray(
                AnsiString("InstanceShadow.ReplacementArray"), 4u, 4u, 1u, PF_RGBA8UN, 1u);
            TextureHandle replacement_handle = replacement
                ? tex_mgr->WrapTextureAsset(replacement) : TextureHandle{};
            ok = Check(replacement && replacement_handle.IsValid(),
                       "replacement texture array creation failed") && ok;
            if (ok && app.GetDevice())
            {
                ValueArray<uint8_t> texels;
                for (uint32_t i = 0u; i < 4u * 4u; ++i)
                {
                    const uint8_t pixel[4] = { 255u, 255u, 255u, 128u };
                    texels.Add(pixel, 4);
                }
                vk::Buffer *upload = app.GetDevice()->CreateSSBO(
                    AnsiString("InstanceShadow.ReplacementUpload"),
                    static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData(),
                    vk::BufferAllocPolicy::Auto, vk::SharingMode::Exclusive,
                    vk::BufferUpdateClass::Default);
                RectScope2ui scope;
                scope.Width = 4u;
                scope.Height = 4u;
                ok = Check(upload && tex_mgr->ChangeTexture2DArray(
                               replacement, upload, scope, 0u, 1u),
                           "replacement texture upload failed") && ok;
                if (upload)
                    vk::BufferLifecycleAccess::Destroy(upload);
            }

            ssbo::InstanceTransformBatchConfig alpha_cfg;
            alpha_cfg.orientation = ssbo::InstanceOrientationMode::World;
            alpha_cfg.size = ssbo::InstanceSizeMode::World;
            alpha_cfg.mobility = ssbo::InstanceBatchMobility::Static;
            const uint32_t alpha_index = pipeline->CreateBatch(
                alpha_cfg, 1u, "WorldAlphaNeverCastsProbe", true, InstancePrimitiveType::Square);
            InstanceBatch *alpha_batch = pipeline->GetBatch(alpha_index);
            ssbo::InstanceTransformRow alpha_row;
            alpha_row.position[2] = 1.0f;
            alpha_row.rotation[3] = 1.0f;
            alpha_row.scale[0] = alpha_row.scale[1] = alpha_row.scale[2] = 2.0f;
            alpha_row.texture_layer = 0u;
            ok = Check(alpha_batch
                    && pipeline->SetBatchTextureArray(alpha_index, array_handle)
                    && pipeline->SetBatchCoverage(alpha_index,
                           InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend)
                    && alpha_batch->AddInstance(alpha_row) == 0u,
                       "World AlphaBlend shadow exclusion probe setup failed") && ok;
            for (uint32_t i = 0u; i < 2u; ++i)
                frame();
            ok = Check(CountShadowDepth(cascade, 256, 256, false)
                    && !pipeline->SetBatchCastShadow(alpha_index, true),
                       "World AlphaBlend wrote shadow depth before replacement") && ok;

            ok = Check(pipeline->SetBatchTextureArray(alpha_index, replacement_handle)
                    && !pipeline->SetBatchShadowReceive(alpha_index, true),
                       "valid texture replacement reset AlphaBlend shadow state") && ok;
            for (uint32_t i = 0u; i < 2u; ++i)
                frame();
            ok = Check(CountShadowDepth(cascade, 256, 256, false),
                       "World AlphaBlend wrote shadow depth after replacement") && ok;
            pipeline->SetBatchEnabled(alpha_index, false);
        }
    }

    if (shadow)
        shadow->DisableMainLightShadow();
    ok = Check(app.Close().IsTerminalSuccess(), "application close failed") && ok;
    return ok ? 0 : 1;
}

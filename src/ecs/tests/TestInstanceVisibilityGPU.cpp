#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include "InstanceTestSupport.h"
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/world/assembly/OffscreenWorld.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/Smart.h>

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
            GLogError("[InstanceVisibilityGPU] %s", message);
        return value;
    }

    struct HalfCounts
    {
        uint32_t left = 0u;
        uint32_t right = 0u;
    };

    bool CountChangedHalves(IRenderTarget *target, uint32_t width, uint32_t height, HalfCounts &out)
    {
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackColorTarget(target, pixels, 0, &info), "color readback failed")
         || !Check(info.valid && info.width == width && info.height == height
                   && info.pixel_size >= 3
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "unexpected readback dimensions"))
            return false;

        const uint8_t *data = pixels.GetData();
        const uint8_t *bg = data;
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                const uint8_t *p = data + y * info.row_pitch + x * info.pixel_size;
                if (p[0] == bg[0] && p[1] == bg[1] && p[2] == bg[2])
                    continue;
                if (x < width / 2)
                    ++out.left;
                else
                    ++out.right;
            }
        return true;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestInstanceVisibilityGPU"));
    AppFramework app(OS_TEXT("TestInstanceVisibilityGPU"));
    if (!app.Init(128, 128))
    {
        GLogWarning("[InstanceVisibilityGPU] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    {
        auto *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
        OffscreenWorldDesc desc;
        desc.width = 128;
        desc.height = 128;
        desc.name = "InstanceVisibilityProbe";
        desc.resource_prefix = "InstanceVisibilityProbe";
        desc.has_depth = false;
        AutoDelete<OffscreenWorld> offscreen(
            OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
        ok = Check(offscreen && offscreen->GetRenderTarget(), "offscreen world creation failed");

        InstanceRenderPipeline *pipeline = nullptr;
    instance_test::Harness test_batches;
        uint32_t batch_index = UINT32_MAX;
        if (ok)
        {
            ECSContext *world = offscreen->GetWorld();
            IRenderTarget *rt = offscreen->GetRenderTarget();
            EnsureCoreEcsSystems(world, rt);
            Entity *entity = world->CreateEntity<Entity>("VisibilityCamera");
            auto *camera = entity ? world->GetOrCreateCamera(entity) : nullptr;
            ok = Check(camera != nullptr, "camera creation failed");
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
                camera->custom_projection = math::OrthoMatrix(-5.0f, 5.0f, -5.0f, 5.0f, 0.1f, 100.0f);
                camera->is_main_camera = true;
                camera->matrix_dirty = true;
                camera->viewport_info = rt->GetViewportInfo();
            }

            pipeline = dynamic_cast<InstanceRenderPipeline *>(
                world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
    test_batches.Bind(pipeline);
            ok = Check(pipeline != nullptr, "instance pipeline missing") && ok;
            if (pipeline)
            {
                ssbo::InstanceTransformBatchConfig config;
                config.orientation = ssbo::InstanceOrientationMode::World;
                config.size = ssbo::InstanceSizeMode::World;
                batch_index = test_batches.CreateBatch(config, 2, "VisibilityProbe");
                const InstanceBatch *batch = test_batches.GetBatch(batch_index);
                ssbo::InstanceTransformRow tiny;
                tiny.position[0] = -2.0f;
                tiny.scale[0] = tiny.scale[1] = tiny.scale[2] = 0.3f;
                ssbo::InstanceTransformRow large;
                large.position[0] = 2.0f;
                large.scale[0] = large.scale[1] = large.scale[2] = 1.5f;
                ok = Check(batch
                        && test_batches.AddBatchInstance(batch_index, tiny) == 0u
                        && test_batches.AddBatchInstance(batch_index, large) == 1u,
                        "instance batch creation failed") && ok;
            }
        }

        if (ok)
        {
            const auto &initial = pipeline->GetSmallObjectCulling();
            ok = Check(!initial.color_enabled && !initial.shadow_enabled,
                       "culling must be disabled by default") && ok;

            InstanceRenderPipeline::SmallObjectCullingConfig cull;
            cull.color_enabled = true;
            cull.color_min_projected_pixels = 15.0f;
            ok = Check(pipeline->SetSmallObjectCulling(cull), "valid culling config rejected") && ok;

            InstanceRenderPipeline::SmallObjectCullingConfig invalid = cull;
            invalid.color_min_projected_pixels = 0.0f;
            ok = Check(!pipeline->SetSmallObjectCulling(invalid), "zero threshold accepted") && ok;
            invalid = cull;
            invalid.shadow_enabled = true;
            invalid.shadow_min_shadow_pixels = NAN;
            ok = Check(!pipeline->SetSmallObjectCulling(invalid), "NaN shadow threshold accepted") && ok;

            for (uint32_t i = 0; i < 3; ++i)
                offscreen->Render(0.016f);
            HalfCounts filtered;
            ok = Check(CountChangedHalves(offscreen->GetRenderTarget(), 128, 128, filtered),
                       "filtered readback failed") && ok;
            ok = Check(filtered.left == 0u && filtered.right > 32u,
                       "threshold did not remove only the non-contiguous tiny source instance") && ok;

            pipeline->SetHISMEnabled(false);
            pipeline->ResetCullingStats();
            offscreen->Render(0.016f);
            const auto linear_stats = pipeline->GetCullingStats();
            ok = Check(linear_stats.linear_instance_tests == 2u
                    && linear_stats.leaf_instance_tests == 0u
                    && linear_stats.instances_culled == 1u
                    && linear_stats.instances_submitted == 1u,
                       "linear reference statistics unexpected") && ok;
            HalfCounts linear_pixels;
            ok = Check(CountChangedHalves(offscreen->GetRenderTarget(), 128, 128, linear_pixels),
                       "linear readback failed")
              && Check(linear_pixels.left == filtered.left && linear_pixels.right == filtered.right,
                       "linear output changed unexpectedly") && ok;

            pipeline->SetHISMEnabled(true);
            pipeline->ResetCullingStats();
            offscreen->Render(0.016f);
            const auto hism_stats = pipeline->GetCullingStats();
            ok = Check(hism_stats.nodes_visited > 0u
                    && hism_stats.leaf_instance_tests == 2u
                    && hism_stats.linear_instance_tests == 0u
                    && hism_stats.instances_culled == 1u
                    && hism_stats.instances_submitted == 1u,
                       "HISM statistics unexpected") && ok;
            HalfCounts hism_pixels;
            ok = Check(CountChangedHalves(offscreen->GetRenderTarget(), 128, 128, hism_pixels),
                       "HISM readback failed")
              && Check(hism_pixels.left == linear_pixels.left && hism_pixels.right == linear_pixels.right,
                       "HISM output diverged from linear reference") && ok;

            const InstanceBatch *batch = test_batches.GetBatch(batch_index);
            ssbo::InstanceTransformRow moved = *batch->GetInstance(1);
            moved.position[0] = 2.5f;
            ok = Check(batch && test_batches.SetBatchInstance(batch_index, 1u, moved), "instance edit failed") && ok;
            pipeline->ResetCullingStats();
            offscreen->Render(0.016f);
            ok = Check(pipeline->GetCullingStats().hierarchy_rebuilds >= 1u,
                       "HISM did not rebuild after low-frequency instance edit") && ok;

            test_batches.SetBatchEnabled(batch_index, false);
            ssbo::InstanceTransformBatchConfig sparse_cfg;
            sparse_cfg.mobility = ssbo::InstanceBatchMobility::Static;
            const uint32_t sparse_index = test_batches.CreateBatch(sparse_cfg, 40, "VisibilitySparse");
            const InstanceBatch *sparse_batch = test_batches.GetBatch(sparse_index);
            for (uint32_t i = 0u; i < 40u; ++i)
            {
                ssbo::InstanceTransformRow r;
                r.position[0] = -4.0f + static_cast<float>(i) * 0.05f;
                r.position[2] = static_cast<float>(i % 2u) * 0.05f;
                r.scale[0] = r.scale[1] = r.scale[2] = 0.05f;
                ok = Check(sparse_batch
                        && test_batches.AddBatchInstance(sparse_index, r) != InstanceBatch::InvalidInstanceIndex,
                           "sparse instance add failed") && ok;
            }
            cull.color_min_projected_pixels = 40.0f;
            ok = Check(pipeline->SetSmallObjectCulling(cull), "sparse cull config rejected") && ok;
            pipeline->SetHISMEnabled(false);
            pipeline->ResetCullingStats();
            offscreen->Render(0.016f);
            ok = Check(pipeline->GetCullingStats().linear_instance_tests == 40u
                    && pipeline->GetCullingStats().instances_culled == 40u,
                       "sparse linear work stats unexpected") && ok;
            pipeline->SetHISMEnabled(true);
            pipeline->ResetCullingStats();
            offscreen->Render(0.016f);
            const auto sparse_stats = pipeline->GetCullingStats();
            ok = Check(sparse_stats.nodes_visited == 1u
                    && sparse_stats.leaf_instance_tests == 0u
                    && sparse_stats.linear_instance_tests == 0u
                    && sparse_stats.instances_culled == 40u
                    && sparse_stats.instances_submitted == 0u,
                       "HISM node rejection did not reduce leaf work") && ok;
            test_batches.SetBatchEnabled(sparse_index, false);
            test_batches.SetBatchEnabled(batch_index, true);
            cull.color_min_projected_pixels = 15.0f;
            ok = Check(pipeline->SetSmallObjectCulling(cull), "restore cull config rejected") && ok;

            test_batches.SetBatchEnabled(batch_index, false);
            ssbo::InstanceTransformBatchConfig dynamic_cfg;
            dynamic_cfg.mobility = ssbo::InstanceBatchMobility::Dynamic;
            const uint32_t dynamic_index = test_batches.CreateBatch(dynamic_cfg, 1, "VisibilityDynamic");
            const InstanceBatch *dynamic_batch = test_batches.GetBatch(dynamic_index);
            ssbo::InstanceTransformRow dynamic_row;
            dynamic_row.position[0] = 0.0f;
            dynamic_row.scale[0] = dynamic_row.scale[1] = dynamic_row.scale[2] = 0.3f;
            ok = Check(dynamic_batch && test_batches.AddBatchInstance(dynamic_index, dynamic_row) == 0u,
                       "dynamic batch creation failed") && ok;
            pipeline->ResetCullingStats();
            offscreen->Render(0.016f);
            const auto dynamic_stats = pipeline->GetCullingStats();
            ok = Check(dynamic_stats.linear_instance_tests >= 1u
                    && dynamic_stats.leaf_instance_tests == 0u,
                       "dynamic batch did not use linear fallback") && ok;
            test_batches.SetBatchEnabled(dynamic_index, false);
            test_batches.SetBatchEnabled(batch_index, true);

            cull.color_enabled = false;
            cull.shadow_enabled = true;
            cull.shadow_min_shadow_pixels = 100.0f;
            ok = Check(pipeline->SetSmallObjectCulling(cull), "shadow-only config rejected") && ok;
            offscreen->Render(0.016f);
            HalfCounts color_unaffected;
            ok = Check(CountChangedHalves(offscreen->GetRenderTarget(), 128, 128, color_unaffected),
                       "unfiltered readback failed")
              && Check(color_unaffected.left > 32u && color_unaffected.right > 32u,
                       "shadow threshold affected color visibility") && ok;

            // Forward masked coverage path (texture array layer alpha in color pass).
            test_batches.SetBatchEnabled(batch_index, false);
            auto *tex_mgr = graphics->GetTextureManager();
            ::hgl::render::vulkan::Texture2DArray *array = tex_mgr
                ? tex_mgr->CreateTexture2DArray(AnsiString("InstanceVisibilityMaskedArray"), 4u, 4u, 2u, PF_RGBA8UN, 1u)
                : nullptr;
            TextureHandle array_handle = array ? tex_mgr->WrapTextureAsset(array) : TextureHandle{};
            ok = Check(array && array_handle.IsValid(), "masked color array creation failed") && ok;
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
                    AnsiString("InstanceVisibilityMaskedUpload"),
                    static_cast<VkDeviceSize>(texels.GetCount()),
                    texels.GetData(), ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive,
                    ::hgl::render::vulkan::BufferUpdateClass::Default);
                RectScope2ui scope;
                scope.Width = 4u;
                scope.Height = 4u;
                ok = Check(upload && tex_mgr->ChangeTexture2DArray(array, upload, scope, 0u, 2u),
                           "masked color array upload failed") && ok;
                if (upload)
                    ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload);
            }

            if (ok)
            {
                ssbo::InstanceTransformBatchConfig mask_cfg;
                mask_cfg.orientation = ssbo::InstanceOrientationMode::World;
                mask_cfg.size = ssbo::InstanceSizeMode::World;
                const uint32_t mask_index = test_batches.CreateBatch(mask_cfg, 1, "VisibilityMaskedColor");
                const InstanceBatch *mask_batch = test_batches.GetBatch(mask_index);
                ssbo::InstanceTransformRow row;
                row.scale[0] = row.scale[1] = row.scale[2] = 1.5f;
                row.texture_layer = 0u;
                ok = Check(mask_batch && test_batches.AddBatchInstance(mask_index, row) == 0u
                        && test_batches.SetBatchTextureArray(mask_index, array_handle)
                        && test_batches.SetBatchCoverage(mask_index,
                              InstanceRenderPipeline::InstanceCoverageMode::AlphaTest),
                           "masked color batch setup failed") && ok;
                for (uint32_t i = 0; i < 3; ++i)
                    offscreen->Render(0.016f);
                HalfCounts transparent;
                ok = Check(CountChangedHalves(offscreen->GetRenderTarget(), 128, 128, transparent),
                           "masked color transparent readback failed")
                  && Check(transparent.left == 0u && transparent.right == 0u,
                           "transparent color layer was not discarded") && ok;

                ssbo::InstanceTransformRow opaque_row = *mask_batch->GetInstance(0);
                opaque_row.texture_layer = 1u;
                ok = Check(test_batches.SetBatchInstance(mask_index, 0u, opaque_row), "masked color layer switch failed") && ok;
                for (uint32_t i = 0; i < 3; ++i)
                    offscreen->Render(0.016f);
                HalfCounts opaque;
                ok = Check(CountChangedHalves(offscreen->GetRenderTarget(), 128, 128, opaque),
                           "masked color opaque readback failed")
                  && Check(opaque.left > 32u && opaque.right > 32u,
                           "opaque color layer was not rendered") && ok;
            }
        }

        const auto prepared = app.PrepareClose();
        ok = Check(prepared.status == DeviceCloseStatus::GatePrepared,
                   "application failed to prove quiescence") && ok;
        if (offscreen)
        {
            AnsiString reason;
            if (!offscreen->DestroyDependents(reason))
            {
                GLogError("[InstanceVisibilityGPU] close failed: %s", reason.c_str());
                offscreen.Discard();
                ok = false;
            }
        }
    }

    ok = Check(app.Close().IsTerminalSuccess(), "application close failed") && ok;
    return ok ? 0 : 1;
}

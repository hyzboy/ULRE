#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include "InstanceTestSupport.h"
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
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
            GLogError("[OffscreenColorOnly] %s", message);
        return value;
    }

    bool CheckImage(IRenderTarget *target, uint32_t width, uint32_t height, bool expect_instance)
    {
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackColorTarget(target, pixels, 0, &info), "color readback failed")
         || !Check(info.valid && info.width == width && info.height == height
                   && info.pixel_size >= 3
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "unexpected readback dimensions or format"))
            return false;

        const uint8_t *data = pixels.GetData();
        const uint8_t *corner = data;
        uint32_t changed = 0;
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                const uint8_t *pixel = data + y * info.row_pitch + x * info.pixel_size;
                if (pixel[0] != corner[0] || pixel[1] != corner[1] || pixel[2] != corner[2])
                    ++changed;
            }
        return expect_instance
            ? Check(changed > 32, "instance did not produce visible color pixels")
            : Check(changed == 0, "disabled instance changed the clear image");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestOffscreenColorOnlyGPU"));
    AppFramework app(OS_TEXT("TestOffscreenColorOnlyGPU"));
    if (!app.Init(128, 128))
    {
        GLogWarning("[OffscreenColorOnly] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    {
        auto *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
        InstanceRenderPipeline *pipeline = nullptr;
    instance_test::Harness test_batches;
        uint32_t batch_index = UINT32_MAX;
        OffscreenWorldDesc desc;
        desc.width = 128;
        desc.height = 128;
        desc.name = "ColorOnlyProbe";
        desc.resource_prefix = "ColorOnlyProbe";
        desc.has_depth = false;

        AutoDelete<OffscreenWorld> offscreen(
            OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
        ok = Check(offscreen && offscreen->GetRenderTarget(), "color-only world creation failed");

        if (ok)
        {
            IRenderTarget *target = offscreen->GetRenderTarget();
            ok = Check(target->GetColorCount() == 1 && target->GetColorTexture(0)
                       && !target->hasDepth() && !target->GetDepthTexture(),
                       "color-only target has unexpected attachments");
        }

        if (ok)
        {
            ECSContext *world = offscreen->GetWorld();
            EnsureCoreEcsSystems(world, offscreen->GetRenderTarget());
            Entity *entity = world->CreateEntity<Entity>("ColorOnlyCamera");
            auto *camera = entity ? world->GetOrCreateCamera(entity) : nullptr;
            ok = Check(camera != nullptr, "camera creation failed");
            if (ok)
            {
                camera->control_mode = CameraControlMode::ViewModel;
                camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
                camera->distance = 6.0f;
                camera->yaw = 0.0f;
                camera->pitch = 0.0f;
                camera->is_main_camera = true;
                camera->matrix_dirty = true;
                camera->viewport_info = offscreen->GetRenderTarget()->GetViewportInfo();

                pipeline = dynamic_cast<InstanceRenderPipeline *>(
                    world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
    test_batches.Bind(pipeline);
                ok = Check(pipeline != nullptr, "instance pipeline missing");
                if (ok)
                {
                    ssbo::InstanceTransformBatchConfig config;
                    config.orientation = ssbo::InstanceOrientationMode::ScreenParallel;
                    batch_index = test_batches.CreateBatch(config, 1, "ColorOnlyProbe");
                    const InstanceBatch *batch = test_batches.GetBatch(batch_index);
                    ssbo::InstanceTransformRow row;
                    ok = Check(batch && test_batches.AddBatchInstance(batch_index, row) != InstanceBatch::InvalidInstanceIndex,
                               "instance batch creation failed");
                }
            }
        }

        if (ok)
        {
            for (uint32_t i = 0; i < 4; ++i)
                offscreen->Render(0.016f);
            ok = CheckImage(offscreen->GetRenderTarget(), 128, 128, true);
        }
        if (ok)
        {
            test_batches.SetBatchEnabled(batch_index, false);
            offscreen->Render(0.016f);
            ok = CheckImage(offscreen->GetRenderTarget(), 128, 128, false);
            test_batches.SetBatchEnabled(batch_index, true);
        }
        if (ok)
        {
            ok = Check(offscreen->Resize(96, 80), "resize failed")
              && Check(!offscreen->GetDepthTexture(), "resize unexpectedly added depth");
            if (ok)
            {
                for (uint32_t i = 0; i < 4; ++i)
                    offscreen->Render(0.016f);
                ok = CheckImage(offscreen->GetRenderTarget(), 96, 80, true);
            }
        }

        desc.depth_only = true;
        ok = Check(!OffscreenWorld::Create(graphics, app.GetECSContext(), desc),
                   "conflicting attachment request was accepted") && ok;
        desc.depth_only = false;
        desc.depth_format = VK_FORMAT_D32_SFLOAT;
        ok = Check(!OffscreenWorld::Create(graphics, app.GetECSContext(), desc),
                   "depth format without depth was accepted") && ok;

        const auto prepared = app.PrepareClose();
        ok = Check(prepared.status == DeviceCloseStatus::GatePrepared,
                   "application failed to prove quiescence") && ok;
        if (offscreen)
        {
            ::hgl::render::vulkan::Queue *target_queue = offscreen->GetRenderTarget()->GetQueue();
            AnsiString reason;
            if (!offscreen->DestroyDependents(reason))
            {
                GLogError("[OffscreenColorOnly] close failed: %s", reason.c_str());
                offscreen.Discard();
                ok = false;
            }
            else
            {
                ok = Check(graphics->GetTextureManager()->GetRetireClockQueue() != target_queue,
                           "texture retirement clock retained a destroyed queue") && ok;
                ok = Check(graphics->GetGeometryManager()->GetRetireClockQueue() != target_queue,
                           "geometry retirement clock retained a destroyed queue") && ok;
                ok = Check(graphics->GetGeometryAssetRegistry()->GetRetireClockQueue() != target_queue,
                           "geometry asset retirement clock retained a destroyed queue") && ok;
            }
        }
    }

    ok = Check(app.Close().IsTerminalSuccess(), "application close failed") && ok;
    return ok ? 0 : 1;
}

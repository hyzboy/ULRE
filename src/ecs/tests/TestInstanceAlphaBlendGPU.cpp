#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include "InstanceTestSupport.h"
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<glm/glm.hpp>
#include<cmath>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace
{
    constexpr uint32_t kSize = 128u;
    bool Check(bool value, const char *message)
    {
        if (!value)
            GLogError("[InstanceAlphaBlendGPU] %s", message);
        return value;
    }

    bool DecodeRgb(const TextureReadbackInfo &info, const uint8_t *p, float rgb[3])
    {
        if (info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            uint32_t v = 0u;
            memcpy(&v, p, sizeof(v));
            rgb[0] = float(v & 1023u) / 1023.0f;
            rgb[1] = float((v >> 10u) & 1023u) / 1023.0f;
            rgb[2] = float((v >> 20u) & 1023u) / 1023.0f;
            return true;
        }
        if (info.format == VK_FORMAT_R8G8B8A8_UNORM || info.format == VK_FORMAT_R8G8B8A8_SRGB)
        {
            rgb[0] = float(p[0]) / 255.0f;
            rgb[1] = float(p[1]) / 255.0f;
            rgb[2] = float(p[2]) / 255.0f;
            return true;
        }
        if (info.format == VK_FORMAT_B8G8R8A8_UNORM || info.format == VK_FORMAT_B8G8R8A8_SRGB)
        {
            rgb[0] = float(p[2]) / 255.0f;
            rgb[1] = float(p[1]) / 255.0f;
            rgb[2] = float(p[0]) / 255.0f;
            return true;
        }
        return false;
    }

    bool ReadPixel(IRenderTarget *target, uint32_t x, uint32_t y, float rgb[3])
    {
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackColorTarget(target, pixels, 0, &info), "color readback failed")
         || !Check(info.valid && info.width == kSize && info.height == kSize
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "unexpected readback dimensions"))
            return false;
        const uint8_t *p = pixels.GetData() + y * info.row_pitch + x * info.pixel_size;
        if (!Check(DecodeRgb(info, p, rgb), "unsupported readback format"))
            return false;
        return true;
    }

    bool NearRgb(const float rgb[3], float r, float g, float b, float eps = 0.065f)
    {
        return std::fabs(rgb[0] - r) <= eps && std::fabs(rgb[1] - g) <= eps
            && std::fabs(rgb[2] - b) <= eps;
    }

    bool UploadTexture(Device *device, TextureManager *tex_mgr, Texture2DArray *array,
                       const bool replacement = false)
    {
        if (!device || !tex_mgr || !array)
            return false;
        const uint8_t original[3][4] = {
            { 255u, 0u, 0u, 128u },   // far red, half alpha
            { 0u, 0u, 255u, 128u },   // near blue, half alpha
            { 0u, 255u, 0u, 255u }    // opaque green occluder
        };
        const uint8_t alternate[3][4] = {
            { 0u, 255u, 0u, 128u },   // far green, half alpha
            { 255u, 0u, 255u, 128u }, // near magenta, half alpha
            { 255u, 255u, 255u, 255u }
        };
        const uint8_t (&layers)[3][4] = replacement ? alternate : original;
        ValueArray<uint8_t> texels;
        for (uint32_t layer = 0u; layer < 3u; ++layer)
            for (uint32_t i = 0u; i < 2u * 2u; ++i)
                texels.Add(layers[layer], 4u);
        Buffer *upload = device->CreateSSBO("AlphaBlendTextureUpload",
            static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData(),
            BufferAllocPolicy::Auto, SharingMode::Exclusive, BufferUpdateClass::Default);
        if (!upload)
            return false;
        RectScope2ui scope;
        scope.Width = 2u;
        scope.Height = 2u;
        const bool ok = tex_mgr->ChangeTexture2DArray(array, upload, scope, 0u, 3u);
        BufferLifecycleAccess::Destroy(upload);
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestInstanceAlphaBlendGPU"));
    AppFramework app(OS_TEXT("TestInstanceAlphaBlendGPU"));
    if (!app.Init(64, 64))
    {
        const bool unavailable = app.IsInitEnvironmentUnavailable();
        (void)app.Close();
        return unavailable ? 77 : 1;
    }

    bool ok = true;
    auto *host_graphics = app.GetECSContext()->Environment().GetGraphicsContext();
    OffscreenWorldDesc desc;
    desc.width = kSize;
    desc.height = kSize;
    desc.name = "AlphaBlendProbe";
    desc.resource_prefix = "AlphaBlendProbe";
    desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(
        OffscreenWorld::Create(host_graphics, app.GetECSContext(), desc).release());
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "offscreen creation failed");

    ECSContext *world = host ? host->GetWorld() : nullptr;
    IRenderTarget *target = host ? host->GetRenderTarget() : nullptr;
    if (ok)
    {
        EnsureCoreEcsSystems(world, target);
        auto *camera = world->GetOrCreateCamera(world->CreateEntity<Entity>("AlphaCamera"));
        auto *pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
    instance_test::Harness test_batches(pipeline);
        auto *tex_mgr = host_graphics ? host_graphics->GetTextureManager() : nullptr;
        ok = Check(camera && pipeline && tex_mgr && app.GetDevice(), "camera/pipeline/device missing");

        auto *array = ok ? tex_mgr->CreateTexture2DArray("AlphaPatterns", 2u, 2u, 3u, PF_RGBA8UN, 1u) : nullptr;
        TextureHandle pattern = array ? tex_mgr->WrapTextureAsset(array) : TextureHandle{};
        auto *replacement_array = ok
            ? tex_mgr->CreateTexture2DArray("AlphaPatternsReplacement", 2u, 2u, 3u, PF_RGBA8UN, 1u)
            : nullptr;
        TextureHandle replacement_pattern = replacement_array
            ? tex_mgr->WrapTextureAsset(replacement_array) : TextureHandle{};
        ok = Check(array && pattern.IsValid() && UploadTexture(app.GetDevice(), tex_mgr, array)
                && replacement_array && replacement_pattern.IsValid()
                && UploadTexture(app.GetDevice(), tex_mgr, replacement_array, true),
                   "pattern texture upload failed") && ok;

        if (ok)
        {
            camera->control_mode = CameraControlMode::Free;
            camera->custom_matrices = true;
            camera->position = math::Vector3f(0.0f, 20.0f, 0.0f);
            camera->yaw = -90.0f;
            camera->pitch = 0.0f;
            camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
            camera->is_main_camera = true;
            camera->viewport_info = target->GetViewportInfo();
            camera->custom_view = math::LookAtMatrix(camera->position, math::Vector3f(0.0f), camera->world_up);
            camera->custom_projection = math::OrthoMatrixReversedZ(-4.0f, 4.0f, -4.0f, 4.0f, 0.1f, 100.0f);
            camera->matrix_dirty = true;

            ssbo::InstanceTransformBatchConfig cfg;
            cfg.orientation = ssbo::InstanceOrientationMode::World;
            cfg.size = ssbo::InstanceSizeMode::World;

            const uint32_t alpha_batch = test_batches.CreateBatch(cfg, 2u, "AlphaBlend");
            const InstanceBatch *alpha_instances = test_batches.GetBatch(alpha_batch);
            ok = Check(alpha_instances && test_batches.SetBatchTextureArray(alpha_batch, pattern),
                       "alpha batch setup failed") && ok;
            ssbo::InstanceTransformRow red;
            red.position[0] = 0.0f; red.position[1] = 0.0f; red.position[2] = 0.0f;
            red.scale[0] = red.scale[1] = red.scale[2] = 0.8f;
            red.texture_layer = 0u;
            ssbo::InstanceTransformRow blue = red;
            blue.position[1] = 4.0f;
            blue.texture_layer = 1u;
            ok = Check(alpha_instances && test_batches.AddBatchInstance(alpha_batch, red) == 0u
                    && test_batches.AddBatchInstance(alpha_batch, blue) == 1u, "alpha instance setup failed") && ok;
            ok = Check(test_batches.SetBatchCoverage(alpha_batch,
                        InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend),
                       "AlphaBlend coverage rejected for textured batch") && ok;
            ok = Check(!test_batches.SetBatchShadowReceive(alpha_batch, true),
                       "AlphaBlend accepted shadow receive") && ok;
            scene::render::CardShadowProxyConfig proxy;
            proxy.selection = scene::render::CardShadowSelection::SunFacingCard;
            proxy.width = 1.0f; proxy.height = 1.0f;
            proxy.texture = pattern;
            ok = Check(!test_batches.SetBatchCardShadowProxy(alpha_batch, proxy),
                       "AlphaBlend accepted SunFacingCard proxy") && ok;
            scene::render::CardShadowProxyConfig body_proxy = proxy;
            body_proxy.selection = scene::render::CardShadowSelection::Body;
            ok = Check(!test_batches.SetBatchTextureArray(alpha_batch, TextureHandle{}),
                       "AlphaBlend accepted clearing its bound texture") && ok;
            test_batches.ClearBatchTextureArray(alpha_batch);
            ok = Check(!test_batches.SetBatchShadowReceive(alpha_batch, true)
                    && !test_batches.SetBatchCardShadowProxy(alpha_batch, body_proxy),
                       "rejected clear changed AlphaBlend state") && ok;

            const uint32_t opaque_batch = test_batches.CreateBatch(cfg, 1u, "OpaqueOccluder");
            const InstanceBatch *opaque_instances = test_batches.GetBatch(opaque_batch);
            ssbo::InstanceTransformRow green;
            green.position[0] = 0.0f; green.position[1] = 8.0f; green.position[2] = 0.0f;
            green.scale[0] = green.scale[1] = green.scale[2] = 0.35f;
            green.texture_layer = 2u;
            ok = Check(opaque_instances && test_batches.SetBatchTextureArray(opaque_batch, pattern)
                    && test_batches.AddBatchInstance(opaque_batch, green) == 0u, "opaque occluder setup failed") && ok;
            test_batches.SetBatchEnabled(opaque_batch, false);

            TargetPassRequest req{};
            req.target = target;
            req.camera = camera;
            req.delta_time = 0.016f;
            req.use_target_clear = false;
            req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
            const auto render = [&]()
            {
                for (uint32_t frame = 0u; frame < 2u; ++frame)
                {
                    camera->matrix_dirty = true;
                    ok = Check(world->RenderTo(req), "RenderTo failed") && ok;
                }
            };

            float rgb[3] = {};
            render();
            ok = Check(ReadPixel(target, 64u, 64u, rgb), "first blend read failed") && ok;
            ok = Check(NearRgb(rgb, 0.251f, 0.0f, 0.502f),
                       "far red -> near blue blend mismatch") && ok;
            if (!NearRgb(rgb, 0.251f, 0.0f, 0.502f))
                GLogError("[InstanceAlphaBlendGPU] first rgb=(%.3f,%.3f,%.3f)", rgb[0], rgb[1], rgb[2]);

            test_batches.SetBatchEnabled(opaque_batch, true);
            render();
            ok = Check(ReadPixel(target, 64u, 64u, rgb), "occluded read failed") && ok;
            ok = Check(NearRgb(rgb, 0.0f, 1.0f, 0.0f), "opaque front object was blended/overwritten") && ok;
            if (!NearRgb(rgb, 0.0f, 1.0f, 0.0f))
                GLogError("[InstanceAlphaBlendGPU] occluded rgb=(%.3f,%.3f,%.3f)", rgb[0], rgb[1], rgb[2]);
            ok = Check(ReadPixel(target, 74u, 64u, rgb), "blend beside occluder read failed") && ok;
            ok = Check(NearRgb(rgb, 0.251f, 0.0f, 0.502f),
                       "opaque depth did not isolate transparent region") && ok;

            test_batches.SetBatchEnabled(opaque_batch, false);
            camera->position = math::Vector3f(0.0f, -20.0f, 0.0f);
            camera->yaw = 90.0f;
            camera->pitch = 0.0f;
            camera->custom_view = math::LookAtMatrix(camera->position, math::Vector3f(0.0f), camera->world_up);
            camera->matrix_dirty = true;
            render();
            ok = Check(ReadPixel(target, 64u, 64u, rgb), "reversed blend read failed") && ok;
            ok = Check(NearRgb(rgb, 0.502f, 0.0f, 0.251f),
                       "far blue -> near red blend mismatch after camera reversal") && ok;
            if (!NearRgb(rgb, 0.502f, 0.0f, 0.251f))
                GLogError("[InstanceAlphaBlendGPU] reversed rgb=(%.3f,%.3f,%.3f)", rgb[0], rgb[1], rgb[2]);

            // Replacing the texture must keep AlphaBlend active and use the new layers:
            // camera from -Y sees green layer 0 near and magenta layer 1 far.
            ok = Check(test_batches.SetBatchTextureArray(alpha_batch, replacement_pattern),
                       "AlphaBlend rejected replacement texture") && ok;
            render();
            ok = Check(ReadPixel(target, 64u, 64u, rgb), "replacement blend read failed") && ok;
            ok = Check(NearRgb(rgb, 0.251f, 0.502f, 0.251f),
                       "replacement broke AlphaBlend coverage or retained stale texture") && ok;
            if (!NearRgb(rgb, 0.251f, 0.502f, 0.251f))
                GLogError("[InstanceAlphaBlendGPU] replacement rgb=(%.3f,%.3f,%.3f)", rgb[0], rgb[1], rgb[2]);
            ok = Check(!test_batches.SetBatchShadowReceive(alpha_batch, true)
                    && !test_batches.SetBatchCardShadowProxy(alpha_batch, body_proxy),
                       "valid texture replacement reset AlphaBlend coverage") && ok;

            // Clearing requires explicit Opaque and receive-off preconditions.
            ok = Check(test_batches.SetBatchCoverage(alpha_batch,
                        InstanceRenderPipeline::InstanceCoverageMode::Opaque)
                    && test_batches.SetBatchShadowReceive(alpha_batch, true),
                       "opaque receiver setup before clear failed") && ok;
            ok = Check(!test_batches.SetBatchTextureArray(alpha_batch, TextureHandle{}),
                       "shadow-receiving batch accepted clearing its texture") && ok;
            test_batches.ClearBatchTextureArray(alpha_batch);
            ok = Check(test_batches.GetBatchShadowReceive(alpha_batch),
                       "rejected clear reset shadow receive or texture state") && ok;
            ok = Check(test_batches.SetBatchShadowReceive(alpha_batch, false)
                    && test_batches.SetBatchTextureArray(alpha_batch, TextureHandle{}),
                       "unreferenced opaque batch rejected clear") && ok;
            ok = Check(!test_batches.SetBatchCoverage(alpha_batch,
                        InstanceRenderPipeline::InstanceCoverageMode::AlphaTest),
                       "cleared batch still exposed a bound texture") && ok;

            const uint32_t untextured = test_batches.CreateBatch(cfg, 1u, "UntexturedAlpha");
            ok = Check(untextured != UINT32_MAX && !test_batches.SetBatchCoverage(untextured,
                        InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend),
                       "untextured batch accepted AlphaBlend") && ok;
        }
    }

    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "prepare close failed") && ok;
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError("[InstanceAlphaBlendGPU] DestroyDependents failed: %s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    ok = Check(app.Close().IsTerminalSuccess(), "close failed") && ok;
    if (ok)
        GLogInfo(u8"=== TestInstanceAlphaBlendGPU passed ===");
    return ok ? 0 : 1;
}

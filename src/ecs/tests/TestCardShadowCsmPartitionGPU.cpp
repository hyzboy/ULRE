// P3C: CSM card-layer integration (internal partition path).
// Verifies complete group publication into ShadowInfo, real per-cascade target
// readback, same-proxy single projection (ordinary depth excludes card proxies),
// no-card path schedules no card layers, and failure/fallback fail-closed rules.
#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraComponent.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include "InstanceTestSupport.h"
#include <hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include <hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include <hgl/scene/render/shadow/CascadedShadowController.h>
#include <hgl/ecs/support/render/WorldGPUResources.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/render/CardShadowLayerTargets.h>
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/StructView.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/math/Projection.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cmath>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::scene::render;
using namespace hgl::render::vulkan;

namespace hgl::ecs
{
    struct MainLightShadowSystemTestAccess
    {
        static void SetForcedCardPartitionFailureMask(MainLightShadowSystem *shadow, uint32_t mask)
        {
            if (shadow)
                shadow->forced_card_partition_failure_mask = mask;
        }
    };
}

namespace
{
    constexpr uint32_t kMapSize = 128u;

    bool Check(bool value, const char *message)
    {
        if (!value)
            GLogError("[CardShadowCsmPartitionGPU] %s", message);
        return value;
    }

    bool Vec4Equal(const math::Vector4u &a, const math::Vector4u &b)
    {
        return a.x == b.x && a.y == b.y && a.z == b.z && a.w == b.w;
    }

    bool CountDepthPixels(IRenderTarget *rt, uint32_t &out_count)
    {
        out_count = 0u;
        if (!rt)
            return false;
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackDepthTarget(rt, pixels, &info), "depth readback failed")
         || !Check(info.valid && pixels.GetCount() >= info.row_pitch * info.height,
                   "depth readback metadata invalid"))
            return false;
        for (uint32_t y = 0u; y < info.height; ++y)
            for (uint32_t x = 0u; x < info.width; ++x)
            {
                float depth = 0.0f;
                memcpy(&depth, pixels.GetData() + y * info.row_pitch + x * info.pixel_size, sizeof(float));
                if (depth > 1.0e-5f)
                    ++out_count;
            }
        return true;
    }

    struct LayerStats
    {
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t nonzero_owners = 0u;
        uint32_t nonzero_depths = 0u;
    };

    bool ReadLayerStats(const CardShadowLayerTargets &targets, uint32_t layer, LayerStats &out)
    {
        out = LayerStats{};
        IRenderTarget *rt = const_cast<CardShadowLayerTargets &>(targets).GetTarget(layer);
        if (!rt)
            return false;

        ValueArray<uint8_t> color;
        TextureReadbackInfo ci;
        if (!Check(ReadbackColorTarget(rt, color, 0, &ci), "card owner readback failed")
         || !Check(ci.valid && ci.format == VK_FORMAT_R32G32B32A32_SFLOAT
                   && color.GetCount() >= ci.row_pitch * ci.height,
                   "card owner readback format invalid"))
            return false;

        out.width = ci.width;
        out.height = ci.height;
        for (uint32_t y = 0u; y < ci.height; ++y)
            for (uint32_t x = 0u; x < ci.width; ++x)
            {
                const float *p = reinterpret_cast<const float *>(
                    color.GetData() + y * ci.row_pitch + x * ci.pixel_size);
                const uint64_t lo = static_cast<uint64_t>(static_cast<uint32_t>(p[0] + 0.5f))
                                  | (static_cast<uint64_t>(static_cast<uint32_t>(p[1] + 0.5f)) << 16u);
                const uint64_t hi = static_cast<uint64_t>(static_cast<uint32_t>(p[2] + 0.5f))
                                  | (static_cast<uint64_t>(static_cast<uint32_t>(p[3] + 0.5f)) << 16u);
                if (lo != 0u || hi != 0u)
                    ++out.nonzero_owners;
            }

        ValueArray<uint8_t> depth;
        TextureReadbackInfo di;
        if (!Check(ReadbackDepthTarget(rt, depth, &di), "card depth readback failed")
         || !Check(di.valid && di.width == ci.width && di.height == ci.height
                   && depth.GetCount() >= di.row_pitch * di.height,
                   "card depth readback metadata invalid"))
            return false;
        for (uint32_t y = 0u; y < di.height; ++y)
            for (uint32_t x = 0u; x < di.width; ++x)
            {
                float d = 0.0f;
                memcpy(&d, depth.GetData() + y * di.row_pitch + x * di.pixel_size, sizeof(float));
                if (d > 1.0e-5f)
                    ++out.nonzero_depths;
            }
        return true;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCardShadowCsmPartitionGPU"));
    AppFramework app(OS_TEXT("TestCardShadowCsmPartitionGPU"));
    if (!app.Init(192, 192))
    {
        GLogWarning("[CardShadowCsmPartitionGPU] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    ECSContext *world = app.GetECSContext();
    if (!Check(world != nullptr, "world missing"))
    {
        (void)app.Close();
        return 1;
    }
    EnsureCoreEcsSystems(world, world->Environment().GetRenderTarget());
    world->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);

    auto *shadow = world->GetSystem<MainLightShadowSystem>().get();
    auto *light = world->GetSystem<LightSystem>().get();
    auto *pipeline = dynamic_cast<InstanceRenderPipeline *>(
        world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
    instance_test::Harness test_batches(pipeline);
    auto *gc = world->Environment().GetGraphicsContext();
    auto *tex_mgr = gc ? gc->GetTextureManager() : nullptr;
    ok = Check(shadow && light && pipeline && gc && tex_mgr, "core systems missing") && ok;

    if (ok)
    {
        scene::LightRow row;
        row.flags = scene::kLightFlagEnabled;
        row.direction_intensity = math::Vector4f(0.0f, 1.0f, 0.0f, 1.0f);
        row.color_angle = math::Vector4f(1.0f, 1.0f, 1.0f, 8.0f);
        light->SetMainLight(row);

        scene::CascadedShadowConfig cfg;
        cfg.cascade_count = 2u;
        cfg.shadow_map_size = static_cast<float>(kMapSize);
        cfg.split_distances[0] = 15.0f;
        cfg.split_distances[1] = 80.0f;
        ok = Check(shadow->EnableMainLightShadow(cfg, kMapSize), "enable CSM failed") && ok;
        ok = Check(!shadow->IsInternalCardShadowPartitionEnabled(),
                   "internal partition must default off") && ok;

        Entity *camera_entity = world->CreateEntity<Entity>("CardPartitionCamera");
        CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        ok = Check(camera != nullptr, "camera missing") && ok;
        if (camera)
        {
            camera->control_mode = CameraControlMode::Free;
            camera->position = math::Vector3f(0.0f, -30.0f, 0.0f);
            camera->forward = math::Vector3f(0.0f, 1.0f, 0.0f);
            camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
            camera->fov = 60.0f;
            camera->near_plane = 0.1f;
            camera->far_plane = 100.0f;
            camera->custom_matrices = true;
            camera->custom_view = math::LookAtMatrix(camera->position,
                                                     camera->position + camera->forward,
                                                     camera->world_up);
            camera->viewport_info = world->Environment().GetRenderTarget()->GetViewportInfo();
            const float aspect = camera->viewport_info
                ? camera->viewport_info->GetAspectRatio() : 1.0f;
            camera->custom_projection = math::PerspectiveMatrix(60.0f, aspect, 0.1f, 100.0f);
            camera->is_main_camera = true;
            camera->matrix_dirty = true;
        }
    }

    ::hgl::render::vulkan::Texture2DArray *array = tex_mgr
        ? tex_mgr->CreateTexture2DArray(AnsiString("CsmPartitionCardArray"), 8u, 8u, 1u, PF_RGBA8UN, 1u)
        : nullptr;
    TextureHandle array_handle = array ? tex_mgr->WrapTextureAsset(array) : TextureHandle{};
    ok = Check(array && array_handle.IsValid(), "card texture array creation failed") && ok;
    if (ok)
    {
        ValueArray<uint8_t> texels;
        for (uint32_t i = 0u; i < 8u * 8u; ++i)
        {
            const uint8_t pixel[4] = { 255u, 255u, 255u, 255u };
            texels.Add(pixel, 4);
        }
        ::hgl::render::vulkan::Buffer *upload = app.GetDevice()->CreateSSBO(
            AnsiString("CsmPartitionCardUpload"),
            static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData(),
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive,
            ::hgl::render::vulkan::BufferUpdateClass::Default);
        RectScope2ui scope;
        scope.Width = 8u;
        scope.Height = 8u;
        ok = Check(upload && tex_mgr->ChangeTexture2DArray(array, upload, scope, 0u, 1u),
                   "card texture upload failed") && ok;
        if (upload)
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload);
    }

    uint32_t card_batch = UINT32_MAX;
    CardShadowProxyConfig card_cfg{};
    if (ok)
    {
        ssbo::InstanceTransformBatchConfig cfg;
        cfg.orientation = ssbo::InstanceOrientationMode::AxisLocked;
        cfg.size = ssbo::InstanceSizeMode::World;
        cfg.mobility = ssbo::InstanceBatchMobility::Static;
        card_batch = test_batches.CreateBatch(cfg, 4u, "CsmPartitionCardBatch", true,
                                           InstancePrimitiveType::Square);
        const InstanceBatch *batch = test_batches.GetBatch(card_batch);
        ok = Check(batch && test_batches.SetBatchTextureArray(card_batch, array_handle),
                   "card batch setup failed") && ok;
        if (ok)
        {
            ssbo::InstanceTransformRow near_row;
            near_row.position[0] = 0.0f;
            near_row.position[1] = -20.0f;
            near_row.position[2] = 0.0f;
            near_row.rotation[3] = 1.0f;
            near_row.scale[0] = near_row.scale[1] = near_row.scale[2] = 1.0f;
            near_row.texture_layer = 0u;
            ssbo::InstanceTransformRow far_row = near_row;
            far_row.position[1] = 5.0f;
            ok = Check(test_batches.AddBatchInstance(card_batch, near_row) == 0u
                    && test_batches.AddBatchInstance(card_batch, far_row) == 1u,
                       "card instances add failed") && ok;
        }

        card_cfg.selection = CardShadowSelection::SunFacingCard;
        card_cfg.exclude_self = false;
        card_cfg.width = 4.0f;
        card_cfg.height = 4.0f;
        card_cfg.alpha_cutoff = 0.5f;
        card_cfg.texture = array_handle;
        card_cfg.texture_layer = 0u;
        ok = Check(test_batches.SetBatchCardShadowProxy(card_batch, card_cfg),
                   "public card config rejected") && ok;

        CardShadowProxyConfig accepted_cfg = card_cfg;
        accepted_cfg.exclude_self = true;
        ok = Check(test_batches.SetBatchCardShadowProxy(card_batch, accepted_cfg),
                   "public exclude_self=true must be accepted") && ok;
        ok = Check(test_batches.SetBatchCardShadowProxy(card_batch, card_cfg),
                   "restore public card config failed") && ok;
    }

    auto frame = [&]()
    {
        world->Tick(0.016f);
        world->Render(0.016f, std::function<void(float)>());
    };

    uint32_t cascade0_depth_legacy = 0u;
    if (ok)
    {
        for (uint32_t i = 0u; i < 3u; ++i)
            frame();
        ok = Check(CountDepthPixels(shadow->GetCascadeRenderTarget(0u), cascade0_depth_legacy),
                   "legacy cascade depth readback failed") && ok;
        ok = Check(cascade0_depth_legacy > 0u,
                   "legacy default path did not render card into ordinary cascade") && ok;
        const scene::ShadowInfo *si = shadow->EditShadow();
        ok = Check(si
                && Vec4Equal(si->cascades[0].card_depth_tex, math::Vector4u(0))
                && Vec4Equal(si->cascades[0].card_owner_tex, math::Vector4u(0))
                && shadow->GetCardShadowPartitionPublishedMask() == 0u
                && !shadow->GetCardShadowLayerTargets(0u)->IsValid(),
                   "legacy default unexpectedly created/published card layers") && ok;
    }

    if (ok)
    {
        shadow->SetInternalCardShadowPartitionEnabled(true);
        ok = Check(shadow->IsInternalCardShadowPartitionEnabled(), "partition enable failed") && ok;
        for (uint32_t i = 0u; i < 3u; ++i)
            frame();

        ok = Check(shadow->GetCardShadowPartitionPublishedMask() == 3u
                && shadow->GetCardShadowPartitionFallbackMask() == 0u
                && shadow->GetCardShadowPartitionUnavailableMask() == 0u,
                   "partition did not publish both cascades") && ok;

        auto *si_cpu = shadow->EditShadow();
        auto *gpu_view = world->GPUResources().GetShadowInfoView();
        const scene::ShadowInfo *si_gpu = gpu_view ? gpu_view->Data() : nullptr;
        ok = Check(si_cpu && si_gpu, "ShadowInfo CPU/GPU view missing") && ok;
        if (ok)
        {
            for (uint32_t c = 0u; c < 2u; ++c)
            {
                const auto *targets = shadow->GetCardShadowLayerTargets(c);
                ok = Check(targets && targets->IsValid()
                        && targets->GetWidth() == kMapSize
                        && targets->GetHeight() == kMapSize,
                           "card target invalid") && ok;
                if (!ok || !targets)
                    break;
                const math::Vector4u expected_depth(
                    targets->GetDepthHandle(1u), targets->GetDepthHandle(2u), 0u, 0u);
                const math::Vector4u expected_owner(
                    targets->GetOwnerHandle(1u), targets->GetOwnerHandle(2u), 0u, 0u);
                ok = Check(Vec4Equal(si_cpu->cascades[c].card_depth_tex, expected_depth)
                        && Vec4Equal(si_cpu->cascades[c].card_owner_tex, expected_owner)
                        && Vec4Equal(si_gpu->cascades[c].card_depth_tex, expected_depth)
                        && Vec4Equal(si_gpu->cascades[c].card_owner_tex, expected_owner)
                        && si_cpu->cascades[c].shadow_tex.x != 0u
                        && si_gpu->cascades[c].shadow_tex.x == si_cpu->cascades[c].shadow_tex.x
                        && si_gpu->cascades[c].shadow_tex.x != 0u,
                           "ShadowInfo did not publish complete card handle group") && ok;

                LayerStats l1, l2;
                ok = Check(ReadLayerStats(*targets, 1u, l1)
                        && ReadLayerStats(*targets, 2u, l2),
                           "card layer readback failed") && ok;
                if (ok)
                {
                    ok = Check(l1.nonzero_owners > 0u && l1.nonzero_depths > 0u,
                               "cascade Layer1 did not rasterize card owner/depth") && ok;
                    // Two instances with distinct owners overlap along the light
                    // axis; Layer2 may legitimately carry the second owner, but
                    // must never exceed Layer1 coverage or disagree with depth.
                    ok = Check(l2.nonzero_owners == l2.nonzero_depths
                            && l2.nonzero_owners <= l1.nonzero_owners,
                               "cascade Layer2 owner/depth mismatch") && ok;
                }

                uint32_t ordinary_depth = 0u;
                ok = Check(CountDepthPixels(shadow->GetCascadeRenderTarget(c), ordinary_depth),
                           "partition ordinary depth readback failed") && ok;
                ok = Check(ordinary_depth == 0u,
                           "card proxy leaked into ordinary cascade depth in partition mode") && ok;
            }
        }

        const uint64_t pass_count_before = shadow->GetCardShadowLayerPassCount();
        // P4A reattached cache reuse: cascade 0 stays full per frame while
        // unchanged static cascade 1 hits cache after the first full rebuild.
        ok = Check(pass_count_before >= 8u,
                   "card layer passes were not actually scheduled") && ok;

        // No card casters: no card layer dispatch, all-zero handles, ordinary
        // legacy graph stays complete.
        test_batches.SetBatchEnabled(card_batch, false);
        frame();
        ok = Check(shadow->GetCardShadowPartitionPublishedMask() == 0u
                && shadow->GetCardShadowPartitionFallbackMask() == 0u
                && shadow->GetCardShadowPartitionUnavailableMask() == 0u
                && shadow->GetCardShadowLayerPassCount() == pass_count_before,
                   "no-card path scheduled card layers or left published handles") && ok;
        if (auto *si = shadow->EditShadow())
        {
            for (uint32_t c = 0u; c < 2u; ++c)
                ok = Check(Vec4Equal(si->cascades[c].card_depth_tex, math::Vector4u(0))
                        && Vec4Equal(si->cascades[c].card_owner_tex, math::Vector4u(0)),
                           "no-card path left card handles") && ok;
        }
        test_batches.SetBatchEnabled(card_batch, true);
        frame();
        ok = Check(shadow->GetCardShadowPartitionPublishedMask() == 3u,
                   "re-enabled card did not republish") && ok;

        // Fault: Layer2 fails after Layer1; only a freshly re-rendered complete
        // legacy map (with card included) may publish, with all-zero card handles.
        MainLightShadowSystemTestAccess::SetForcedCardPartitionFailureMask(shadow, 2u);
        frame();
        ok = Check(shadow->GetCardShadowPartitionPublishedMask() == 0u
                && shadow->GetCardShadowPartitionFallbackMask() == 3u
                && shadow->GetCardShadowPartitionUnavailableMask() == 0u,
                   "partition failure did not fall back to complete legacy map") && ok;
        if (auto *si = shadow->EditShadow())
            for (uint32_t c = 0u; c < 2u; ++c)
                ok = Check(Vec4Equal(si->cascades[c].card_depth_tex, math::Vector4u(0))
                        && Vec4Equal(si->cascades[c].card_owner_tex, math::Vector4u(0)),
                           "fallback published non-zero card handles") && ok;
        uint32_t fallback_depth = 0u;
        ok = Check(CountDepthPixels(shadow->GetCascadeRenderTarget(0u), fallback_depth)
                && fallback_depth > 0u,
                   "legacy fallback did not include card projection") && ok;

        // Fault: Layer2 failure plus legacy re-render failure must not publish
        // ordinary-only zero handles; it emits an incomplete fail-closed marker.
        MainLightShadowSystemTestAccess::SetForcedCardPartitionFailureMask(shadow, 2u | 4u);
        frame();
        ok = Check(shadow->GetCardShadowPartitionPublishedMask() == 0u
                && shadow->GetCardShadowPartitionFallbackMask() == 0u
                && shadow->GetCardShadowPartitionUnavailableMask() == 3u,
                   "unavailable partition was not reported fail-closed") && ok;
        if (auto *si = shadow->EditShadow())
        {
            for (uint32_t c = 0u; c < 2u; ++c)
                ok = Check(si->cascades[c].shadow_tex.x != 0u
                        && Vec4Equal(si->cascades[c].card_depth_tex,
                                     math::Vector4u(1u, 0u, 0u, 0u))
                        && Vec4Equal(si->cascades[c].card_owner_tex, math::Vector4u(0)),
                           "unavailable partition published zero/ordinary-only handles") && ok;
        }

        MainLightShadowSystemTestAccess::SetForcedCardPartitionFailureMask(shadow, 0u);
        frame();
        ok = Check(shadow->GetCardShadowPartitionPublishedMask() == 3u,
                   "partition did not recover after fault clear") && ok;

        shadow->SetInternalCardShadowPartitionEnabled(false);
        frame();
        ok = Check(shadow->GetCardShadowPartitionPublishedMask() == 0u
                && shadow->GetCardShadowPartitionFallbackMask() == 0u
                && shadow->GetCardShadowPartitionUnavailableMask() == 0u
                && !shadow->GetCardShadowLayerTargets(0u)->IsValid(),
                   "internal partition disable did not restore clean legacy state") && ok;
        uint32_t restored_depth = 0u;
        ok = Check(CountDepthPixels(shadow->GetCascadeRenderTarget(0u), restored_depth)
                && restored_depth > 0u,
                   "legacy card path did not restore after partition disable") && ok;
    }

    if (ok)
        GLogInfo("[CardShadowCsmPartitionGPU] PASSED");
    (void)app.Close();
    return ok ? 0 : 1;
}

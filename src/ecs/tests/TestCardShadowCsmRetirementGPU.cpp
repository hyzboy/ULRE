// P4B: CSM card-layer target retirement and lifecycle acceptance.
// Verifies deferred credential retirement on disable/rebuild, resource baseline,
// non-reuse while retirement is pending, rejected resize, failure/recovery and
// repeated cycles without adding a device-wide WaitIdle.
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
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/RenderTargetManager.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/render/CardShadowLayerTargets.h>
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/ecs/core/render/TargetPassRequest.h>
#include <hgl/ecs/support/cull/GPUCullSystem.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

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
            GLogError("[CardShadowCsmRetirementGPU] %s", message);
        return value;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCardShadowCsmRetirementGPU"));
    AppFramework app(OS_TEXT("TestCardShadowCsmRetirementGPU"));
    if (!app.Init(192, 192))
    {
        GLogWarning("[CardShadowCsmRetirementGPU] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    ECSContext *world = app.GetECSContext();
    CameraComponent *main_camera = nullptr;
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
    auto *rtm = gc ? gc->GetRenderTargetManager() : nullptr;
    ok = Check(shadow && light && pipeline && gc && tex_mgr && rtm, "core systems missing") && ok;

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

        Entity *camera_entity = world->CreateEntity<Entity>("RetireCamera");
        CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        ok = ok && Check(camera != nullptr, "camera missing");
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
            main_camera = camera;
        }
    }

    ::hgl::render::vulkan::Texture2DArray *array = tex_mgr
        ? tex_mgr->CreateTexture2DArray(AnsiString("RetireCardArray"), 8u, 8u, 1u, PF_RGBA8UN, 1u)
        : nullptr;
    TextureHandle array_handle = array ? tex_mgr->WrapTextureAsset(array) : TextureHandle{};
    ok = Check(array && array_handle.IsValid(), "card array creation failed") && ok;
    if (ok)
    {
        ValueArray<uint8_t> texels;
        for (uint32_t i = 0u; i < 8u * 8u; ++i)
        {
            const uint8_t pixel[4] = { 255u, 255u, 255u, 255u };
            texels.Add(pixel, 4);
        }
        ::hgl::render::vulkan::Buffer *upload = app.GetDevice()->CreateSSBO(
            AnsiString("RetireCardUpload"),
            static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData(),
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive,
            ::hgl::render::vulkan::BufferUpdateClass::Default);
        RectScope2ui scope;
        scope.Width = 8u;
        scope.Height = 8u;
        ok = Check(upload && tex_mgr->ChangeTexture2DArray(array, upload, scope, 0u, 1u),
                   "card array upload failed") && ok;
        if (upload)
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload);
    }

    if (ok)
    {
        ssbo::InstanceTransformBatchConfig cfg;
        cfg.orientation = ssbo::InstanceOrientationMode::AxisLocked;
        cfg.size = ssbo::InstanceSizeMode::World;
        cfg.mobility = ssbo::InstanceBatchMobility::Static;
        const uint32_t card_batch = test_batches.CreateBatch(
            cfg, 4u, "RetireCardBatch", true, InstancePrimitiveType::Square);
        const InstanceBatch *batch = test_batches.GetBatch(card_batch);
        ok = Check(batch && test_batches.SetBatchTextureArray(card_batch, array_handle),
                   "card batch setup failed") && ok;
        if (ok)
        {
            ssbo::InstanceTransformRow row;
            row.position[0] = 0.0f;
            row.position[1] = -20.0f;
            row.position[2] = 0.0f;
            row.rotation[3] = 1.0f;
            row.scale[0] = row.scale[1] = row.scale[2] = 1.0f;
            row.texture_layer = 0u;
            ok = ok && Check(test_batches.AddBatchInstance(card_batch, row) == 0u, "card instance add failed");
        }
        CardShadowProxyConfig card_cfg{};
        card_cfg.selection = CardShadowSelection::SunFacingCard;
        card_cfg.exclude_self = false;
        card_cfg.width = 4.0f;
        card_cfg.height = 4.0f;
        card_cfg.alpha_cutoff = 0.5f;
        card_cfg.texture = array_handle;
        card_cfg.texture_layer = 0u;
        ok = ok && Check(test_batches.SetBatchCardShadowProxy(card_batch, card_cfg),
                         "card config rejected");
    }

    auto frame = [&]()
    {
        world->Tick(0.016f);
        world->Render(0.016f, std::function<void(float)>());
    };
    auto pumpRetirement = [&]() -> uint32
    {
        uint32 total = 0u;
        for (uint32_t i = 0u; i < 8u; ++i)
        {
            total += gc->PumpAssetRetirement();
            if (rtm->PendingRenderTargetRetirementCount() == 0u
             && rtm->RetireRequestedCount() == 0u)
                break;
            frame();
        }
        return total;
    };

    if (ok)
    {
        for (uint32_t i = 0u; i < 2u; ++i)
            frame();
        pumpRetirement();
        const uint32 alive_without_card = rtm->GetAliveCount();

        shadow->SetInternalCardShadowPartitionEnabled(true);
        const uint32 alive_with_card = rtm->GetAliveCount();
        ok = ok && Check(alive_with_card == alive_without_card + 4u,
                         "card targets did not add 4 managed render targets");
        frame();
        frame();
        ok = ok && Check(shadow->GetCardShadowPartitionPublishedMask() == 3u,
                         "partition not published before retirement test");
        uint32 old_owner1 = 0u, old_owner2 = 0u, old_depth1 = 0u, old_depth2 = 0u;
        if (const auto *targets = shadow->GetCardShadowLayerTargets(0u))
        {
            old_owner1 = targets->GetOwnerHandle(1u);
            old_owner2 = targets->GetOwnerHandle(2u);
            old_depth1 = targets->GetDepthHandle(1u);
            old_depth2 = targets->GetDepthHandle(2u);
            ok = ok && Check(old_owner1 != 0u && old_owner2 != 0u
                          && old_depth1 != 0u && old_depth2 != 0u,
                             "card handles invalid");
            ok = ok && Check(!rtm->Resize(targets->GetTarget(1u), 64u, 64u),
                             "card target unexpectedly accepted resize");
            ok = ok && Check(targets->GetWidth() == kMapSize
                          && targets->GetHeight() == kMapSize,
                             "rejected resize mutated card target");
        }

        // Failure injection still leaves managed targets intact and recoverable.
        MainLightShadowSystemTestAccess::SetForcedCardPartitionFailureMask(shadow, 2u);
        frame();
        ok = ok && Check(shadow->GetCardShadowPartitionPublishedMask() == 0u
                      && shadow->GetCardShadowPartitionFallbackMask() == 3u,
                         "failure injection did not fallback");
        MainLightShadowSystemTestAccess::SetForcedCardPartitionFailureMask(shadow, 0u);
        frame();
        ok = ok && Check(shadow->GetCardShadowPartitionPublishedMask() == 3u,
                         "partition did not recover after fault clear");

        // Real queue-submit fault injection on the production card layer target.
        // Disable GPU cull submission during the probe so the injected fault lands
        // on the card target's own SubmitDetailed call (not an unrelated queue).
        auto inject_layer_submit_fault = [&](const CardShadowLayerTargets *layer_targets,
                                             uint32_t bit,
                                             SyncSubmitStatus expected,
                                             const char *label) -> bool
        {
            if (!layer_targets || !layer_targets->IsValid() || !main_camera)
                return false;
            pipeline->SetCardShadowLayerInputOwner(layer_targets->GetOwnerHandle(1u),
                                                   layer_targets->GetOwnerTexture(1u));
            TargetPassRequest req;
            req.target = layer_targets->GetTarget(1u);
            req.camera = main_camera;
            req.route = RenderPassRoute::CardShadowLayer1;
            req.cull_mode = CullMode::None;
            req.delta_time = 0.016f;
            auto *cull_system = world->GetSystem<GPUCullSystem>().get();
            const bool cull_was_enabled = cull_system && cull_system->IsEnabled();
            if (cull_system)
                cull_system->SetEnabled(false);
            SubmissionFaults::Arm(bit, 1u);
            const bool rendered = world->RenderTo(req);
            const uint32_t hits = SubmissionFaults::Hits(bit);
            const SyncSubmitStatus status = req.target->LastQueueSubmitStatus();
            const bool valid_token = req.target->HasValidQueueSubmission();
            if (cull_system)
                cull_system->SetEnabled(cull_was_enabled);
            SubmissionFaults::Clear();
            GLogInfo("[CardShadowCsmRetirementGPU] submit fault %s bit=%u hits=%u rendered=%d status=%s",
                     label, bit, hits, rendered ? 1 : 0, SubmitStatusName(status));
            return !rendered && hits == 1u && status == expected && !valid_token;
        };

        // NotSubmitted is a deterministic pre-driver result: the same target slot
        // is not frozen and the next full update must redraw and republish.
        ok = ok && Check(inject_layer_submit_fault(shadow->GetCardShadowLayerTargets(0u),
                                                   kSubmissionFaultReserveOOM,
                                                   SyncSubmitStatus::NotSubmitted,
                                                   "NotSubmitted"),
                         "NotSubmitted submit fault was not observed") && ok;
        shadow->InvalidateMainLightStaticShadowCache();
        frame();
        ok = ok && Check(shadow->GetCardShadowPartitionPublishedMask() == 3u,
                         "NotSubmitted did not recover via full redraw") && ok;

        // Disable: target reset must submit deferred retirement, not WaitIdle.
        shadow->SetInternalCardShadowPartitionEnabled(false);
        ok = ok && Check(rtm->PendingRenderTargetRetirementCount() > 0u
                      || rtm->RetireRequestedCount() > 0u,
                         "target reset did not submit deferred retirement");
        frame();
        pumpRetirement();
        ok = ok && Check(rtm->GetAliveCount() == alive_without_card
                      && rtm->PendingRenderTargetRetirementCount() == 0u
                      && rtm->RetireRequestedCount() == 0u,
                         "card targets did not return to resource baseline");

        // Re-enable and render immediately; new targets must not alias old identities.
        shadow->SetInternalCardShadowPartitionEnabled(true);
        frame();
        const auto *second = shadow->GetCardShadowLayerTargets(0u);
        ok = ok && Check(second && second->IsValid(), "second partition targets invalid");
        if (second)
        {
            ok = ok && Check(second->GetOwnerHandle(1u) != old_owner1
                          && second->GetOwnerHandle(2u) != old_owner2
                          && second->GetDepthHandle(1u) != old_depth1
                          && second->GetDepthHandle(2u) != old_depth2,
                             "re-created targets reused old handles");
        }

        // Disable again while old cycle still pending; then cycle repeatedly.
        for (uint32_t cycle = 0u; cycle < 3u && ok; ++cycle)
        {
            shadow->SetInternalCardShadowPartitionEnabled(false);
            frame();
            pumpRetirement();
            ok = ok && Check(rtm->GetAliveCount() == alive_without_card,
                             "cycle disable did not restore target baseline");
            shadow->SetInternalCardShadowPartitionEnabled(true);
            frame();
            ok = ok && Check(rtm->GetAliveCount() == alive_with_card,
                             "cycle enable did not restore target count");
        }
        shadow->SetInternalCardShadowPartitionEnabled(false);
        frame();
        pumpRetirement();
        ok = ok && Check(rtm->GetAliveCount() == alive_without_card
                      && rtm->PendingRenderTargetRetirementCount() == 0u
                      && rtm->RetireRequestedCount() == 0u,
                         "repeated cycles left retirement residual");

        // CSM disable/rebuild with partition active retires cascade and card targets.
        shadow->SetInternalCardShadowPartitionEnabled(true);
        frame();
        const uint32 alive_all = rtm->GetAliveCount();
        shadow->DisableMainLightShadow();
        ok = ok && Check(rtm->PendingRenderTargetRetirementCount() > 0u
                      || rtm->RetireRequestedCount() > 0u,
                         "CSM disable did not submit retirement");
        frame();
        pumpRetirement();
        ok = ok && Check(rtm->GetAliveCount() < alive_all,
                         "CSM disable did not retire cascade/card targets");
        scene::CascadedShadowConfig rebuild_cfg;
        rebuild_cfg.cascade_count = 2u;
        rebuild_cfg.shadow_map_size = static_cast<float>(kMapSize);
        rebuild_cfg.split_distances[0] = 15.0f;
        rebuild_cfg.split_distances[1] = 80.0f;
        ok = ok && Check(shadow->EnableMainLightShadow(rebuild_cfg, kMapSize),
                         "CSM re-enable failed");
        frame();
        shadow->SetInternalCardShadowPartitionEnabled(false);
        frame();
        pumpRetirement();
        ok = ok && Check(rtm->PendingRenderTargetRetirementCount() == 0u
                      && rtm->RetireRequestedCount() == 0u,
                         "CSM rebuild left retirement residual");

        // Failed / Unknown are possibly-issued submits. The old card target slot
        // is frozen and must fail closed to the complete legacy map; disabling must
        // retain its resources, and re-enable must allocate new handles instead of
        // aliasing the unresolved target. Close quiescence is the only release proof.
        if (ok)
        {
            const uint32 alive_clean = rtm->GetAliveCount();
            shadow->SetInternalCardShadowPartitionEnabled(true);
            frame();
            const auto *failed_layer = shadow->GetCardShadowLayerTargets(0u);
            IRenderTarget *failed_target = failed_layer
                ? const_cast<CardShadowLayerTargets *>(failed_layer)->GetTarget(1u) : nullptr;
            const uint32 failed_owner1 = failed_layer ? failed_layer->GetOwnerHandle(1u) : 0u;
            const uint32 failed_owner2 = failed_layer ? failed_layer->GetOwnerHandle(2u) : 0u;
            const uint32 failed_depth1 = failed_layer ? failed_layer->GetDepthHandle(1u) : 0u;
            const uint32 failed_depth2 = failed_layer ? failed_layer->GetDepthHandle(2u) : 0u;
            ok = ok && Check(failed_target && failed_owner1 && failed_owner2
                          && failed_depth1 && failed_depth2,
                             "pre-failed targets missing") && ok;
            if (ok)
            {
                ok = ok && Check(inject_layer_submit_fault(failed_layer,
                                                           kSubmissionFaultSubmitDriverFail,
                                                           SyncSubmitStatus::Failed,
                                                           "Failed"),
                                 "Failed submit fault was not observed") && ok;
                shadow->InvalidateMainLightStaticShadowCache();
                frame();
                ok = ok && Check((shadow->GetCardShadowPartitionPublishedMask() & 1u) == 0u
                              && (shadow->GetCardShadowPartitionFallbackMask() & 1u) != 0u,
                                 "Failed card update did not fail closed to complete legacy") && ok;

                shadow->SetInternalCardShadowPartitionEnabled(false);
                for (uint32_t i = 0u; i < 4u; ++i)
                {
                    frame();
                    gc->PumpAssetRetirement();
                }
                ok = ok && Check(rtm->IsRetirePending(failed_target),
                                 "Failed target was released without completion proof") && ok;
                ok = ok && Check(rtm->GetAliveCount() >= alive_clean + 1u,
                                 "Failed target/runtime resources were reused too early") && ok;

                shadow->SetInternalCardShadowPartitionEnabled(true);
                frame();
                const auto *new_layer = shadow->GetCardShadowLayerTargets(0u);
                ok = ok && Check(new_layer && new_layer->IsValid()
                              && new_layer->GetOwnerHandle(1u) != failed_owner1
                              && new_layer->GetOwnerHandle(2u) != failed_owner2
                              && new_layer->GetDepthHandle(1u) != failed_depth1
                              && new_layer->GetDepthHandle(2u) != failed_depth2,
                                 "new targets aliased failed handles") && ok;
                ok = ok && Check(shadow->GetCardShadowPartitionPublishedMask() == 3u
                              && rtm->GetAliveCount() >= alive_clean + 5u,
                                 "new partition did not publish beside retained failed target") && ok;
            }

            if (ok)
            {
                const auto *unknown_layer = shadow->GetCardShadowLayerTargets(1u);
                IRenderTarget *unknown_target = unknown_layer
                    ? const_cast<CardShadowLayerTargets *>(unknown_layer)->GetTarget(1u) : nullptr;
                const uint32 unknown_owner1 = unknown_layer ? unknown_layer->GetOwnerHandle(1u) : 0u;
                const uint32 unknown_owner2 = unknown_layer ? unknown_layer->GetOwnerHandle(2u) : 0u;
                const uint32 unknown_depth1 = unknown_layer ? unknown_layer->GetDepthHandle(1u) : 0u;
                const uint32 unknown_depth2 = unknown_layer ? unknown_layer->GetDepthHandle(2u) : 0u;
                ok = ok && Check(unknown_target && unknown_owner1 && unknown_owner2
                              && unknown_depth1 && unknown_depth2,
                                 "pre-unknown targets missing") && ok;
                if (ok)
                {
                    ok = ok && Check(inject_layer_submit_fault(unknown_layer,
                                                               kSubmissionFaultSubmitUnknown,
                                                               SyncSubmitStatus::Unknown,
                                                               "Unknown"),
                                     "Unknown submit fault was not observed") && ok;
                    shadow->InvalidateMainLightStaticShadowCache();
                    frame();
                    ok = ok && Check((shadow->GetCardShadowPartitionPublishedMask() & 2u) == 0u
                                  && (shadow->GetCardShadowPartitionFallbackMask() & 2u) != 0u,
                                     "Unknown card update did not fail closed to complete legacy") && ok;

                    shadow->SetInternalCardShadowPartitionEnabled(false);
                    for (uint32_t i = 0u; i < 4u; ++i)
                    {
                        frame();
                        gc->PumpAssetRetirement();
                    }
                    ok = ok && Check(rtm->IsRetirePending(failed_target)
                                  && rtm->IsRetirePending(unknown_target),
                                     "Failed/Unknown targets were released without proof") && ok;
                    ok = ok && Check(rtm->GetAliveCount() >= alive_clean + 2u,
                                     "Failed/Unknown resources were reused too early") && ok;

                    shadow->SetInternalCardShadowPartitionEnabled(true);
                    frame();
                    const auto *final_layer = shadow->GetCardShadowLayerTargets(1u);
                    ok = ok && Check(final_layer && final_layer->IsValid()
                                  && final_layer->GetOwnerHandle(1u) != unknown_owner1
                                  && final_layer->GetOwnerHandle(2u) != unknown_owner2
                                  && final_layer->GetDepthHandle(1u) != unknown_depth1
                                  && final_layer->GetDepthHandle(2u) != unknown_depth2,
                                     "recreated cascade1 targets aliased unknown handles") && ok;
                    ok = ok && Check(shadow->GetCardShadowPartitionPublishedMask() == 3u
                                  && rtm->GetAliveCount() >= alive_clean + 6u,
                                     "new partition did not publish beside failed/unknown targets") && ok;
                }
            }
        }
    }

    const auto close_result = app.Close();
    ok = Check(close_result.IsTerminalSuccess(), "application close failed") && ok;
    if (ok)
        GLogInfo("[CardShadowCsmRetirementGPU] PASSED");
    return ok ? 0 : 1;
}






#include<hgl/app/AppFramework.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/render/CardShadowProxyContract.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/vk/Device.h>
#include<hgl/vk/VKRenderTarget.h>
#include<hgl/vk/VKTextureReadback.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/ValueArray.h>
#include<glm/glm.hpp>
#include<cmath>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::scene::render;
using namespace hgl::scene::ssbo;
using namespace hgl::vk;

namespace
{
    constexpr uint32_t kMapSize = 192u;

    bool Check(const bool condition, const char *message)
    {
        if (!condition)
            GLogError("[BillboardReferenceShadowGPU] %s", message);
        return condition;
    }

    bool ReadShadowDepthCount(IRenderTarget *target, uint32_t &non_zero)
    {
        non_zero = 0u;
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackDepthTarget(target, pixels, &info), "depth readback failed")
         || !Check(info.valid && info.width == kMapSize && info.height == kMapSize
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "unexpected depth readback dimensions"))
            return false;
        for (uint32_t y = 0u; y < kMapSize; ++y)
            for (uint32_t x = 0u; x < kMapSize; ++x)
            {
                float depth = 0.0f;
                const uint8_t *src = pixels.GetData() + size_t(y) * info.row_pitch
                                                       + size_t(x) * info.pixel_size;
                if (info.pixel_size >= sizeof(float))
                {
                    memcpy(&depth, src, sizeof(float));
                    if (depth > 1.0e-5f)
                        ++non_zero;
                }
            }
        return true;
    }

    bool CountDepth(IRenderTarget *target, const bool expect_positive, const char *message)
    {
        uint32_t pixels = 0u;
        if (!ReadShadowDepthCount(target, pixels))
            return false;
        if (expect_positive)
            return Check(pixels > 16u, message);
        return Check(pixels == 0u, message);
    }

    math::Vector3f ForwardFromYawPitch(const float yaw, const float pitch)
    {
        const float yaw_rad = glm::radians(yaw);
        const float pitch_rad = glm::radians(pitch);
        return math::Vector3f(cosf(pitch_rad) * cosf(yaw_rad),
                              cosf(pitch_rad) * sinf(yaw_rad),
                              sinf(pitch_rad));
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBillboardReferenceShadowGPU"));
    AppFramework app(OS_TEXT("TestBillboardReferenceShadowGPU"));
    if (!app.Init(kMapSize, kMapSize))
    {
        const bool unavailable = app.IsInitEnvironmentUnavailable();
        if (unavailable)
        {
            GLogWarning("[BillboardReferenceShadowGPU] no Vulkan device or window; skipping");
        }
        else
        {
            GLogError("[BillboardReferenceShadowGPU] application initialization failed");
        }
        (void)app.Close();
        return unavailable ? 77 : 1;
    }

    bool ok = true;
    {
        ECSContext *world = app.GetECSContext();
        EnsureCoreEcsSystems(world, world->Environment().GetRenderTarget());
        InstanceRenderPipeline *pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        auto *graphics = world ? world->Environment().GetGraphicsContext() : nullptr;
        auto *rtm = graphics ? graphics->GetRenderTargetManager() : nullptr;
        auto *camera_system = world ? world->GetSystem<CameraSystem>().get() : nullptr;
        ok = Check(world && pipeline && graphics && rtm && camera_system,
                   "core systems unavailable") && ok;

        TextureManager *tex_mgr = graphics ? graphics->GetTextureManager() : nullptr;
        vk::Texture2DArray *card_array = tex_mgr
            ? tex_mgr->CreateTexture2DArray(AnsiString("ReferenceShadowCardArray"),
                                            4u, 4u, 1u, PF_RGBA8UN, 1u) : nullptr;
        TextureHandle card_texture = card_array ? tex_mgr->WrapTextureAsset(card_array) : TextureHandle{};
        ok = Check(card_array && card_texture.IsValid(), "card texture array setup failed") && ok;
        if (ok)
        {
            ValueArray<uint8_t> texels;
            for (uint32_t i = 0u; i < 4u * 4u; ++i)
            {
                const uint8_t pixel[4] = { 255u, 255u, 255u, 255u };
                texels.Add(pixel, 4);
            }
            vk::Buffer *upload = app.GetDevice()->CreateSSBO(
                AnsiString("ReferenceShadowCardUpload"),
                static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData(),
                vk::BufferAllocPolicy::Auto, vk::SharingMode::Exclusive,
                vk::BufferUpdateClass::Default);
            RectScope2ui scope;
            scope.Width = 4u;
            scope.Height = 4u;
            ok = Check(upload && tex_mgr->ChangeTexture2DArray(card_array, upload, scope, 0u, 1u),
                       "card texture upload failed") && ok;
            if (upload)
                vk::BufferLifecycleAccess::Destroy(upload);
        }

        RenderTargetOwnership depth_owner;
        IRenderTarget *depth_target = nullptr;
        if (ok)
        {
            RenderTargetDesc desc = RenderTargetDesc::OffscreenDepthOnly(
                kMapSize, kMapSize, "BillboardReferenceShadow.Probe", VK_FORMAT_D32_SFLOAT);
            depth_owner = rtm->Create(desc);
            depth_target = depth_owner.get();
            ok = Check(depth_target != nullptr, "depth target creation failed") && ok;
        }

        CameraComponent *reference = nullptr;
        CameraComponent *light_camera = nullptr;
        if (ok)
        {
            Entity *reference_entity = world->CreateEntity<Entity>("ReferenceObservationCamera");
            reference = reference_entity ? world->GetOrCreateCamera(reference_entity) : nullptr;
            Entity *light_entity = world->CreateEntity<Entity>("ProbeLightCamera");
            light_camera = light_entity ? world->GetOrCreateCamera(light_entity) : nullptr;
            ok = Check(reference && light_camera, "probe cameras unavailable") && ok;
        }

        if (ok)
        {
            reference->control_mode = CameraControlMode::Free;
            reference->is_main_camera = true;
            reference->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
            reference->position = math::Vector3f(0.0f, -8.0f, 1.0f);
            reference->yaw = 90.0f;
            reference->pitch = 0.0f;
            reference->fov = 55.0f;
            reference->near_plane = 0.1f;
            reference->far_plane = 100.0f;
            reference->viewport_info = depth_target->GetViewportInfo();
            reference->matrix_dirty = true;

            light_camera->control_mode = CameraControlMode::Free;
            light_camera->is_main_camera = false;
            light_camera->position = math::Vector3f(6.0f, -8.0f, 10.0f);
            const math::Vector3f light_forward = glm::normalize(-light_camera->position);
            light_camera->yaw = glm::degrees(atan2f(light_forward.y, light_forward.x));
            light_camera->pitch = glm::degrees(asinf(light_forward.z));
            light_camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
            light_camera->custom_matrices = true;
            light_camera->custom_view = math::LookAtMatrix(light_camera->position,
                                                            math::Vector3f(0.0f),
                                                            light_camera->world_up);
            light_camera->custom_projection = math::OrthoMatrixReversedZ(
                -10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 50.0f);
            light_camera->viewport_info = depth_target->GetViewportInfo();
            light_camera->matrix_dirty = true;
        }

        auto update_reference_row = [&]() -> bool
        {
            reference->matrix_dirty = true;
            light_camera->matrix_dirty = true;
            world->Tick(0.016f);
            camera_system->PublishCamera(reference, world->Runner().GetFrameIndex());
            return true;
        };

        auto render_shadow = [&](CameraComponent *reference_camera) -> bool
        {
            TargetPassRequest req{};
            req.target = depth_target;
            req.camera = light_camera;
            req.route = RenderPassRoute::ShadowMap;
            req.is_shadow_pass = true;
            req.cull_mode = CullMode::None;
            req.load_depth = false;
            req.delta_time = 0.016f;
            req.shadow_reference_camera = reference_camera;
            req.pass_name = "probe:billboard-reference-shadow";
            return Check(world->RenderTo(req), "shadow RenderTo failed");
        };

        uint32_t world_batches[5] = {};
        uint32_t fixed_batches[5] = {};
        InstanceBatch *face_batch = nullptr;
        uint32_t face_index = UINT32_MAX;
        if (ok)
        {
            InstanceTransformRow row;
            row.position[0] = 0.5f;
            row.position[1] = 0.5f;
            row.position[2] = 1.0f;
            row.scale[0] = 1.8f;
            row.scale[1] = 0.35f;
            row.scale[2] = 0.9f;
            row.rotation[0] = 0.35f;
            row.rotation[1] = 1.0f;
            row.rotation[2] = 0.25f;
            row.pixel_size[0] = 56.0f;
            row.pixel_size[1] = 38.0f;

            for (uint32_t oi = 0u; oi < 5u; ++oi)
            {
                InstanceTransformBatchConfig world_cfg;
                world_cfg.orientation = static_cast<InstanceOrientationMode>(oi);
                world_cfg.size = InstanceSizeMode::World;
                world_cfg.mobility = InstanceBatchMobility::Dynamic;
                world_batches[oi] = pipeline->CreateBatch(world_cfg, 1u, "ReferenceShadow.World",
                                                           false, InstancePrimitiveType::Cube);
                InstanceBatch *world_batch = pipeline->GetBatch(world_batches[oi]);
                InstanceTransformBatchConfig fixed_cfg = world_cfg;
                fixed_cfg.size = InstanceSizeMode::FixedPixelSize;
                fixed_batches[oi] = pipeline->CreateBatch(fixed_cfg, 1u, "ReferenceShadow.Fixed",
                                                           false, InstancePrimitiveType::Cube);
                InstanceBatch *fixed_batch = pipeline->GetBatch(fixed_batches[oi]);
                ok = Check(world_batch && fixed_batch
                        && world_batch->AddInstance(row) == 0u
                        && fixed_batch->AddInstance(row) == 0u,
                           "instance batch setup failed") && ok;
            }
            face_index = world_batches[1];
            face_batch = pipeline->GetBatch(face_index);
            ok = Check(face_batch && pipeline->SetBatchCastShadow(face_index, true),
                       "FaceCamera world-size opt-in failed") && ok;
        }

        if (ok)
        {
            update_reference_row();
            pipeline->SetBatchEnabled(face_index, true);
            ok = Check(render_shadow(reference), "initial valid reference render failed") && ok;
            ok = CountDepth(depth_target, true,
                            "valid FaceCamera reference shadow was not drawn") && ok;
        }

        // Perspective: moving or rotating the reference camera changes the
        // per-instance facing ray while the active light camera stays fixed.
        uint32_t perspective_a = 0u;
        uint32_t perspective_b = 0u;
        uint32_t perspective_c = 0u;
        if (ok)
        {
            ReadShadowDepthCount(depth_target, perspective_a);
            reference->position = math::Vector3f(3.5f, -8.0f, 1.0f);
            update_reference_row();
            ok = Check(render_shadow(reference), "perspective translated render failed") && ok;
            ok = Check(ReadShadowDepthCount(depth_target, perspective_b) && perspective_b > 16u,
                       "perspective reference translation lost shadow") && ok;
            ok = Check(perspective_a != perspective_b,
                       "perspective reference translation did not change billboard shadow") && ok;

            reference->yaw = 55.0f;
            reference->pitch = -12.0f;
            update_reference_row();
            ok = Check(render_shadow(reference), "perspective rotated render failed") && ok;
            ok = Check(ReadShadowDepthCount(depth_target, perspective_c) && perspective_c > 16u,
                       "perspective reference rotation lost shadow") && ok;
            ok = Check(perspective_c != perspective_b,
                       "perspective reference rotation did not change billboard shadow") && ok;
            GLogInfo("[BillboardReferenceShadowGPU] perspective counts start=%u translated=%u rotated=%u",
                     perspective_a, perspective_b, perspective_c);
        }

        // Orthographic: translation with fixed view direction keeps a World-size
        // billboard's orientation fixed; rotation still changes it.
        uint32_t ortho_a = 0u;
        uint32_t ortho_b = 0u;
        uint32_t ortho_c = 0u;
        if (ok)
        {
            reference->custom_matrices = true;
            reference->custom_projection = math::OrthoMatrixReversedZ(
                -8.0f, 8.0f, -8.0f, 8.0f, 0.1f, 50.0f);
            reference->position = math::Vector3f(-2.0f, -8.0f, 1.0f);
            reference->yaw = 90.0f;
            reference->pitch = 0.0f;
            reference->custom_view = math::LookAtMatrix(
                reference->position,
                reference->position + ForwardFromYawPitch(reference->yaw, reference->pitch),
                reference->world_up);
            update_reference_row();
            ok = Check(render_shadow(reference), "orthographic render failed") && ok;
            ok = Check(ReadShadowDepthCount(depth_target, ortho_a) && ortho_a > 16u,
                       "orthographic reference shadow was not drawn") && ok;

            reference->position = math::Vector3f(3.0f, -8.0f, 1.0f);
            reference->custom_view = math::LookAtMatrix(
                reference->position,
                reference->position + ForwardFromYawPitch(reference->yaw, reference->pitch),
                reference->world_up);
            update_reference_row();
            ok = Check(render_shadow(reference), "orthographic translated render failed") && ok;
            ok = Check(ReadShadowDepthCount(depth_target, ortho_b) && ortho_b > 16u,
                       "orthographic reference translation lost shadow") && ok;
            ok = Check(ortho_b == ortho_a,
                       "orthographic reference translation changed world-size billboard orientation") && ok;

            reference->yaw = 50.0f;
            reference->pitch = 0.0f;
            reference->custom_view = math::LookAtMatrix(
                reference->position,
                reference->position + ForwardFromYawPitch(reference->yaw, reference->pitch),
                reference->world_up);
            update_reference_row();
            ok = Check(render_shadow(reference), "orthographic rotated render failed") && ok;
            ok = Check(ReadShadowDepthCount(depth_target, ortho_c) && ortho_c > 16u,
                       "orthographic reference rotation lost shadow") && ok;
            ok = Check(ortho_c != ortho_b,
                       "orthographic reference rotation did not change billboard shadow") && ok;
            GLogInfo("[BillboardReferenceShadowGPU] orthographic counts start=%u translated=%u rotated=%u",
                     ortho_a, ortho_b, ortho_c);
        }

        // Return to a perspective reference for orientation eligibility checks.
        if (ok)
        {
            pipeline->SetBatchEnabled(face_index, false);
            pipeline->SetBatchCastShadow(face_index, false);
            reference->custom_matrices = false;
            reference->position = math::Vector3f(0.0f, -8.0f, 1.0f);
            reference->yaw = 90.0f;
            reference->pitch = 0.0f;
            update_reference_row();
        }

        if (ok)
        {
            // Every view-dependent World-size orientation is off by default and
            // casts only after explicit opt-in.
            for (uint32_t oi = 1u; oi < 5u && ok; ++oi)
            {
                const uint32_t index = world_batches[oi];
                pipeline->SetBatchEnabled(index, true);
                ok = Check(render_shadow(reference), "orientation default render failed") && ok;
                ok = CountDepth(depth_target, false,
                                "view-dependent World-size caster was enabled by default") && ok;
                ok = Check(pipeline->SetBatchCastShadow(index, true),
                           "view-dependent World-size orientation rejected opt-in") && ok;
                ok = Check(render_shadow(reference), "orientation enabled render failed") && ok;
                ok = CountDepth(depth_target, true,
                                "view-dependent World-size orientation wrote no shadow") && ok;
                ok = Check(pipeline->SetBatchCastShadow(index, false),
                           "view-dependent caster did not disable") && ok;
                ok = Check(render_shadow(reference), "orientation disabled render failed") && ok;
                ok = CountDepth(depth_target, false,
                                "disabled view-dependent World-size caster still cast") && ok;
                pipeline->SetBatchEnabled(index, false);
            }

            // FixedPixelSize never probes or writes shadow depth, for every
            // orientation including World. The explicit card proxy path must
            // reject the same combination and retain the previous selection.
            CardShadowProxyConfig fixed_card{};
            fixed_card.selection = CardShadowSelection::SunFacingCard;
            fixed_card.width = 2.0f;
            fixed_card.height = 2.0f;
            fixed_card.texture = card_texture;
            CardShadowProxyConfig disabled_card{};
            disabled_card.selection = CardShadowSelection::Disabled;
            for (uint32_t oi = 0u; oi < 5u && ok; ++oi)
            {
                const uint32_t index = fixed_batches[oi];
                CardShadowProxyConfig actual{};
                ok = Check(!pipeline->SetBatchCastShadow(index, true),
                           "FixedPixelSize accepted caster opt-in") && ok;
                ok = Check(!pipeline->SetBatchCardShadowProxy(index, fixed_card)
                        && pipeline->GetBatchCardShadowProxy(index, actual)
                        && actual.selection == CardShadowSelection::Inherit,
                           "FixedPixelSize accepted SunFacingCard proxy or changed initial config") && ok;
                ok = Check(pipeline->SetBatchCardShadowProxy(index, disabled_card)
                        && !pipeline->SetBatchCardShadowProxy(index, fixed_card)
                        && pipeline->GetBatchCardShadowProxy(index, actual)
                        && actual.selection == CardShadowSelection::Disabled,
                           "rejected FixedPixelSize proxy did not retain previous config") && ok;
                pipeline->SetBatchEnabled(index, true);
                ok = Check(render_shadow(reference), "fixed-pixel render failed") && ok;
                ok = CountDepth(depth_target, false,
                                "FixedPixelSize billboard wrote shadow depth") && ok;
                pipeline->SetBatchEnabled(index, false);
            }
        }

        // A batch configured directly through InstanceBatch::Configure must not
        // bypass the eligibility check while its stored proxy remains SunFacingCard.
        if (ok)
        {
            InstanceTransformBatchConfig card_cfg;
            card_cfg.orientation = InstanceOrientationMode::AxisLocked;
            card_cfg.size = InstanceSizeMode::World;
            card_cfg.mobility = InstanceBatchMobility::Dynamic;
            const uint32_t card_index = pipeline->CreateBatch(
                card_cfg, 1u, "FixedPixelProxyConfigureProbe", true, InstancePrimitiveType::Square);
            InstanceBatch *card_batch = pipeline->GetBatch(card_index);
            CardShadowProxyConfig card_proxy{};
            card_proxy.selection = CardShadowSelection::SunFacingCard;
            card_proxy.width = 3.0f;
            card_proxy.height = 3.0f;
            card_proxy.texture = card_texture;
            InstanceTransformRow card_row;
            card_row.position[2] = 1.0f;
            card_row.rotation[3] = 1.0f;
            card_row.scale[0] = card_row.scale[1] = card_row.scale[2] = 1.5f;
            card_row.pixel_size[0] = 56.0f;
            card_row.pixel_size[1] = 38.0f;
            ok = Check(card_batch && card_batch->AddInstance(card_row) == 0u
                    && pipeline->SetBatchCardShadowProxy(card_index, card_proxy),
                       "World-size card proxy probe setup failed") && ok;
            if (ok)
            {
                ok = Check(render_shadow(reference), "World card proxy render failed") && ok;
                ok = CountDepth(depth_target, true,
                                "World-size card proxy did not write shadow depth") && ok;

                InstanceTransformBatchConfig fixed_card_cfg = card_cfg;
                fixed_card_cfg.size = InstanceSizeMode::FixedPixelSize;
                ok = Check(card_batch->ReleaseGPU(graphics->GetBufferManager(), "fixed card configure probe")
                        && card_batch->Configure(fixed_card_cfg, 1u)
                        && card_batch->AddInstance(card_row) == 0u,
                           "card batch reconfiguration to FixedPixelSize failed") && ok;
                ok = Check(render_shadow(reference), "reconfigured fixed card render failed") && ok;
                ok = CountDepth(depth_target, false,
                                "reconfigured FixedPixelSize card proxy wrote shadow depth") && ok;

                ok = Check(card_batch->ReleaseGPU(graphics->GetBufferManager(), "world card restore probe")
                        && card_batch->Configure(card_cfg, 1u)
                        && card_batch->AddInstance(card_row) == 0u,
                           "card batch restore to World failed") && ok;
                ok = Check(render_shadow(reference), "restored World card render failed") && ok;
                ok = CountDepth(depth_target, true,
                                "restored World-size card proxy did not write shadow depth") && ok;
                pipeline->SetBatchEnabled(card_index, false);
            }
        }

        // Missing or invalid reference rows skip the view-dependent caster and
        // never borrow the active light camera as a fallback.
        if (ok)
        {
            pipeline->SetBatchEnabled(face_index, true);
            ok = Check(pipeline->SetBatchCastShadow(face_index, true),
                       "reference fallback probe opt-in failed") && ok;
            ok = Check(render_shadow(nullptr), "render without reference failed") && ok;
            ok = CountDepth(depth_target, false,
                            "missing reference camera fell back to active light camera") && ok;

            CameraComponent unclaimed;
            unclaimed.position = math::Vector3f(0.0f, -8.0f, 1.0f);
            unclaimed.world_owner = reinterpret_cast<const void *>(1);
            ok = Check(render_shadow(&unclaimed), "render with invalid reference failed") && ok;
            ok = CountDepth(depth_target, false,
                            "foreign or unclaimed reference camera was accepted") && ok;

            ok = Check(render_shadow(reference), "valid reference did not recover") && ok;
            ok = CountDepth(depth_target, true,
                            "view-dependent shadow did not recover after valid reference") && ok;
        }

        depth_owner.reset();
    }

    ok = Check(app.Close().IsTerminalSuccess(), "application close failed") && ok;
    return ok ? 0 : 1;
}

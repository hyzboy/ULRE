// P4A: CSM card layers share cache state / scrolling strips with ordinary depth.
// Verifies cache hit avoids card layer draws, strip updates clear/redraw owner+depth
// pairs with matching scissor, cached output matches forced full-redraw baseline,
// and light/proxy invalidation rebuilds all layers together.
#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraComponent.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/components/ShadowProxy.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include <hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/render/shadow/CascadedShadowController.h>
#include <hgl/scene/ssbo/MaterialDataRows.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/world/assembly/OffscreenWorld.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/Smart.h>
#include <cmath>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::scene::render;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace
{
    constexpr uint32_t kW = 128u;
    constexpr uint32_t kH = 128u;
    constexpr uint32_t kMapSize = 128u;

    bool Check(bool value, const char *message)
    {
        if (!value)
            GLogError("[CardShadowCsmCacheLifeGPU] %s", message);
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
        return false;
    }

    struct Image
    {
        TextureReadbackInfo info{};
        ValueArray<uint8_t> pixels;
    };

    bool Capture(IRenderTarget *rt, Image &out)
    {
        out.pixels.Clear();
        out.info = TextureReadbackInfo{};
        return Check(ReadbackColorTarget(rt, out.pixels, 0, &out.info)
                  && out.info.valid && out.info.width == kW && out.info.height == kH
                  && out.info.pixel_size >= 4u
                  && out.pixels.GetCount() >= out.info.row_pitch * out.info.height,
                     "color capture failed");
    }

    double MeanAbsDiff(const Image &a, const Image &b, uint32_t &out_big)
    {
        double sum = 0.0;
        uint32_t big = 0u;
        for (uint32_t y = 0u; y < kH; ++y)
            for (uint32_t x = 0u; x < kW; ++x)
            {
                float ra[3]{}, rb[3]{};
                const uint8_t *pa = a.pixels.GetData() + y * a.info.row_pitch + x * a.info.pixel_size;
                const uint8_t *pb = b.pixels.GetData() + y * b.info.row_pitch + x * b.info.pixel_size;
                if (!DecodeRgb(a.info, pa, ra) || !DecodeRgb(b.info, pb, rb))
                    return 1.0;
                const double d = (std::fabs(ra[0] - rb[0])
                                + std::fabs(ra[1] - rb[1])
                                + std::fabs(ra[2] - rb[2])) / 3.0;
                sum += d;
                if (d > 0.05)
                    ++big;
            }
        out_big = big;
        return sum / static_cast<double>(kW * kH);
    }

    bool CompareImages(const Image &a, const Image &b)
    {
        uint32_t big = 0u;
        const double mean = MeanAbsDiff(a, b, big);
        GLogInfo("[CardShadowCsmCacheLifeGPU] cached-vs-full mean_abs=%.6f big_pixels=%u",
                 mean, big);
        return Check(mean < 0.002 && big <= 8u,
                     "cached strip output diverged from full-redraw baseline");
    }

    double MeanLuminance(const Image &img)
    {
        double sum = 0.0;
        for (uint32_t y = 0u; y < kH; ++y)
            for (uint32_t x = 0u; x < kW; ++x)
            {
                float rgb[3]{};
                const uint8_t *p = img.pixels.GetData() + y * img.info.row_pitch + x * img.info.pixel_size;
                if (!DecodeRgb(img.info, p, rgb))
                    return 0.0;
                sum += (rgb[0] + rgb[1] + rgb[2]) / 3.0;
            }
        return sum / static_cast<double>(kW * kH);
    }

    Geometry *CreateRuntimeMesh(AppFramework &app, GraphicsContext *gc,
                                const char *name, const float *positions,
                                const float *normals, const float *uvs,
                                uint32_t vertex_count)
    {
        auto *device = app.GetDevice();
        auto *buffer_manager = gc ? gc->GetBufferManager() : nullptr;
        auto *registry = gc ? gc->GetGeometryAssetRegistry() : nullptr;
        if (!device || !buffer_manager || !registry)
            return nullptr;
        const GeometryVertexFormat format{
            {::hgl::render::VertexSemantic::Position, VF_V3F},
            {::hgl::render::VertexSemantic::Normal,   VF_V3F},
            {::hgl::render::VertexSemantic::TexCoord, VF_V2F},
        };
        GeometryCreater creater(device, format, buffer_manager);
        if (!creater.Init(AnsiString(name), vertex_count)
         || !creater.WriteVertexAttribBuffer(::hgl::render::VertexSemantic::Position, VF_V3F, positions)
         || !creater.WriteVertexAttribBuffer(::hgl::render::VertexSemantic::Normal, VF_V3F, normals)
         || !creater.WriteVertexAttribBuffer(::hgl::render::VertexSemantic::TexCoord, VF_V2F, uvs))
            return nullptr;
        Geometry *geometry = creater.Create();
        return geometry
            ? registry->AdoptRuntimeGeometry(
                geometry, ToU8String(AnsiString("runtime:P4A.") + AnsiString(name)),
                "[CardShadowCsmCacheLifeGPU]")
            : nullptr;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCardShadowCsmCacheLifeGPU"));
    AppFramework app(OS_TEXT("TestCardShadowCsmCacheLifeGPU"));
    if (!app.Init(192, 192))
    {
        GLogWarning("[CardShadowCsmCacheLifeGPU] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    {
        auto *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
        OffscreenWorldDesc desc;
        desc.width = kW;
        desc.height = kH;
        desc.name = "P4ACacheProbe";
        desc.resource_prefix = "P4ACacheProbe";
        desc.has_depth = true;
        desc.clear_color = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
        AutoDelete<OffscreenWorld> offscreen(
            OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
        ok = Check(offscreen && offscreen->GetRenderTarget(), "offscreen world creation failed");

        ECSContext *world = offscreen ? offscreen->GetWorld() : nullptr;
        IRenderTarget *rt = offscreen ? offscreen->GetRenderTarget() : nullptr;
        MainLightShadowSystem *shadow = nullptr;
        LightSystem *light = nullptr;
        auto *tex_mgr = graphics ? graphics->GetTextureManager() : nullptr;
        auto *ssbo_registry = graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        CameraComponent *camera = nullptr;
        ShadowProxy *ground_proxy = nullptr;
        Entity *ground_entity = nullptr;
        scene::GlobalSSBODataAccessor pbr_accessor;
        ::hgl::mtl::MaterialRecipe std_recipe{};
        PrimitiveAsset ground_asset{};

        if (ok)
        {
            EnsureCoreEcsSystems(world, rt);
            world->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);
            shadow = world->GetSystem<MainLightShadowSystem>().get();
            light = world->GetSystem<LightSystem>().get();
            ok = Check(shadow && light && tex_mgr && ssbo_registry, "core missing");
        }

        if (ok)
        {
            scene::LightRow row;
            row.flags = scene::kLightFlagEnabled;
            row.direction_intensity = math::Vector4f(0.0f, 0.45f, 0.893f, 3.0f);
            row.color_angle = math::Vector4f(1.0f, 1.0f, 1.0f, 8.0f);
            light->SetMainLight(row);

            scene::CascadedShadowConfig cfg;
            cfg.cascade_count = 2u;
            cfg.shadow_map_size = static_cast<float>(kMapSize);
            cfg.split_distances[0] = 10.0f;
            cfg.split_distances[1] = 12.0f;
            cfg.max_distance = 12.0f;
            cfg.use_custom_splits = true;
            cfg.c0_dynamic_overlay = true;
            cfg.cache_anchor_step = 8.0f;
            cfg.cache_scroll_band_texels[0] = 0u;
            cfg.cache_scroll_band_texels[1] = 4u;
            cfg.pcf_radius = 1.0f;
            cfg.darkness = 0.12f;
            ok = Check(shadow->EnableMainLightShadow(cfg, kMapSize), "enable CSM failed") && ok;
            shadow->SetInternalCardShadowPartitionEnabled(true);

            Entity *camera_entity = world->CreateEntity<Entity>("P4ACamera");
            camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
            ok = Check(camera != nullptr, "camera missing") && ok;
            if (camera)
            {
                camera->control_mode = CameraControlMode::Free;
                camera->position = math::Vector3f(0.0f, -5.0f, 3.0f);
                // Fixed view direction (0, 4.3, -2.8) via Free yaw/pitch.
                camera->yaw = 90.0f;
                camera->pitch = -33.08f;
                camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
                camera->fov = 50.0f;
                camera->near_plane = 0.1f;
                camera->far_plane = 50.0f;
                camera->is_main_camera = true;
                camera->matrix_dirty = true;
                camera->viewport_info = rt->GetViewportInfo();
            }
        }

        // StandardOpaque receiver setup with a static card proxy caster.
        ::hgl::render::vulkan::Texture2DArray *array = tex_mgr
            ? tex_mgr->CreateTexture2DArray(AnsiString("P4ACardArray"), 8u, 8u, 1u, PF_RGBA8UN, 1u)
            : nullptr;
        TextureHandle array_handle = array ? tex_mgr->WrapTextureAsset(array) : TextureHandle{};
        ok = Check(array && array_handle.IsValid(), "card array failed") && ok;
        if (ok)
        {
            ValueArray<uint8_t> texels;
            for (uint32_t i = 0u; i < 8u * 8u; ++i)
            {
                const uint8_t pixel[4] = { 255u, 255u, 255u, 255u };
                texels.Add(pixel, 4);
            }
            ::hgl::render::vulkan::Buffer *upload = app.GetDevice()->CreateSSBO(
                AnsiString("P4ACardUpload"),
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

        const ::hgl::mtl::MaterialRecipe *loaded = graphics
            ? graphics->FindOrLoadMaterialRecipe("DualWorldShadows.Lit") : nullptr;
        ok = Check(loaded != nullptr, "StandardOpaque recipe missing") && ok;
        if (loaded)
            std_recipe = *loaded;
        if (ok)
        {
            pbr_accessor = ssbo_registry->GetAccessor<scene::ssbo::PBRSurfaceRow>();
            ok = Check(bool(pbr_accessor), "PBR accessor failed") && ok;
            if (ok)
            {
                scene::ssbo::PBRSurfaceRow pbr{};
                pbr.base_color = Color4f(1.0f, 1.0f, 1.0f, 1.0f);
                pbr.roughness = 0.9f;
                pbr.normal_scale = 0.0f;
                ok = Check(pbr_accessor.Write(pbr), "PBR row write failed") && ok;
            }
        }

        Geometry *ground_geo = nullptr;
        if (ok)
        {
            const float p_flat[6][3] = {
                {-3,-3,0}, {3,-3,0}, {3,3,0},
                {-3,-3,0}, {3,3,0}, {-3,3,0}
            };
            const float n[3] = { 0.0f, 0.0f, 1.0f };
            float gp[18], gn[18], guv[12];
            const float q_uv[6][2] = { {0,0},{1,0},{1,1},{0,0},{1,1},{0,1} };
            for (uint32_t i = 0u; i < 6u; ++i)
            {
                gp[i * 3 + 0] = p_flat[i][0];
                gp[i * 3 + 1] = p_flat[i][1];
                gp[i * 3 + 2] = p_flat[i][2];
                gn[i * 3 + 0] = n[0];
                gn[i * 3 + 1] = n[1];
                gn[i * 3 + 2] = n[2];
                guv[i * 2 + 0] = q_uv[i][0];
                guv[i * 2 + 1] = q_uv[i][1];
            }
            ground_geo = CreateRuntimeMesh(app, graphics, "Ground", gp, gn, guv, 6u);
            ok = Check(ground_geo != nullptr, "ground geometry failed") && ok;
        }

        if (ok)
        {
            ground_asset = PrimitiveAsset(ground_geo, &std_recipe, PrimitiveType::Triangles);
            ground_entity = world->CreateEntity<Entity>("P4ASelfGround");
            ok = Check(ground_asset.IsValid() && ground_entity, "ground asset/entity failed") && ok;
            if (ok)
            {
                const TransformID tid = world->Spatial().CreateTransform(
                    ground_entity->GetEntityID(), Mobility::Static);
                world->Spatial().GetTransform(tid).SetLocalPosition(glm::vec3(0.0f));
                auto *geometry_data = world->GetOrCreateGeometryData(ground_entity);
                auto *material_data = world->RenderData().GetOrCreateMaterialData(ground_entity);
                ok = Check(geometry_data && material_data, "ground material components failed") && ok;
                if (ok)
                {
                    geometry_data->SetPrimitiveAsset(&ground_asset);
                    MaterialData::MaterialDataAuthoringResource res{};
                    res = pbr_accessor.GetGlobalSSBOBinding();
                    ok = Check(material_data->SetDataResource(res),
                               "ground material resource failed") && ok;
                }
                ground_proxy = ground_entity->AddComponent<ShadowProxy>();
                ok = Check(ground_proxy != nullptr, "ground ShadowProxy missing") && ok;
                if (ground_proxy)
                {
                    CardShadowProxyConfig card;
                    card.selection = CardShadowSelection::SunFacingCard;
                    card.exclude_self = false;
                    card.anchor_local[2] = 1.5f;
                    card.width = 2.4f;
                    card.height = 2.4f;
                    card.alpha_cutoff = 0.5f;
                    card.texture = array_handle;
                    card.texture_layer = 0u;
                    ok = Check(ground_proxy->SetCardShadowProxy(card),
                               "ground card config failed") && ok;
                }
            }
        }

        auto frame = [&]() {
            world->Tick(0.016f);
            world->Runner().ExecuteScenePrePassWorkflow(0.016f);
            offscreen->Render(0.016f);
        };

        if (ok)
        {
            for (uint32_t i = 0u; i < 4u; ++i) frame();
            auto *controller = shadow->GetShadowController();
            ok = Check(controller != nullptr, "controller missing") && ok;
            ok = Check(shadow->GetCardShadowPartitionPublishedMask() & 2u,
                       "static card cascade not published") && ok;

            // Cache hit frame on unchanged static cascade 1 should not schedule card layers.
            const uint64_t passes_before_hit = shadow->GetCardShadowLayerPassCount();
            frame();
            const uint64_t hit_delta = shadow->GetCardShadowLayerPassCount() - passes_before_hit;
            ok = Check(hit_delta == 0u && controller->GetUpdateStats(1u).cache_hit,
                       "static cache hit still scheduled card layer passes") && ok;

            // Move camera laterally until static cascade 1 scrolls in strips.
            bool saw_strip = false;
            uint64_t strip_pass_delta = 0u;
            uint32_t strip_rect_count = 0u;
            for (uint32_t i = 0u; i < 30u && !saw_strip && camera; ++i)
            {
                const float x = static_cast<float>(i + 1u) * 0.04f;
                camera->position = math::Vector3f(x, -5.0f, 3.0f);
                camera->matrix_dirty = true;
                const uint64_t before = shadow->GetCardShadowLayerPassCount();
                frame();
                const auto &stats = controller->GetUpdateStats(1u);
                if (!stats.full_update && stats.strip_count > 0u)
                {
                    saw_strip = true;
                    strip_pass_delta = shadow->GetCardShadowLayerPassCount() - before;
                    strip_rect_count = stats.strip_count;
                }
            }
            ok = Check(saw_strip, "camera motion did not produce strip update") && ok;
            ok = Check(controller->GetStripUpdateCallCount(1u) > 0u
                    && (controller->GetCacheState(1u).scroll_offset.x != 0u
                        || controller->GetCacheState(1u).scroll_offset.y != 0u),
                       "scroll offset/strip diagnostic missing") && ok;
            ok = Check(strip_pass_delta == 2ull * strip_rect_count,
                       "card owner layers did not follow strip redraw rectangles") && ok;

            // Freeze camera; capture cached frame, then force full redraw and compare.
            frame();
            Image cached;
            ok = Capture(rt, cached) && ok;
            const double cached_mean = MeanLuminance(cached);
            ok = Check(cached_mean > 0.01, "cached receiver image is black") && ok;
            const uint32_t full_before = controller->GetFullUpdateCallCount(1u);
            shadow->InvalidateMainLightStaticShadowCache();
            frame();
            Image full;
            ok = Capture(rt, full) && ok;
            GLogInfo("[CardShadowCsmCacheLifeGPU] capture mean cached=%.6f full=%.6f",
                     cached_mean, MeanLuminance(full));
            ok = Check(controller->GetFullUpdateCallCount(1u) > full_before,
                       "invalidate did not force full cascade 1 redraw") && ok;
            ok = CompareImages(cached, full) && ok;

            // Prove the cached image actually contains card occlusion.
            ground_proxy->SetCastShadow(false);
            frame();
            Image no_shadow;
            ok = Capture(rt, no_shadow) && ok;
            uint32_t shadow_big = 0u;
            const double shadow_diff = MeanAbsDiff(cached, no_shadow, shadow_big);
            GLogInfo("[CardShadowCsmCacheLifeGPU] cached-with-shadow vs no-card mean=%.6f big=%u",
                     shadow_diff, shadow_big);
            ok = Check(shadow_diff > 0.001,
                       "cached frame contained no visible card shadow") && ok;
            ground_proxy->SetCastShadow(true);
            frame();

            // Light direction change invalidates static cache and card layers with it.
            const uint32_t light_full_before = controller->GetFullUpdateCallCount(1u);
            scene::LightRow changed = *light->GetMainLight();
            changed.direction_intensity = math::Vector4f(0.15f, 0.45f, 0.88f, 3.0f);
            light->SetMainLight(changed);
            frame();
            ok = Check(controller->GetFullUpdateCallCount(1u) > light_full_before,
                       "light direction change did not invalidate static card cache") && ok;

            // Texture content version change also invalidates static card cache.
            {
                const uint32_t tex_full_before = controller->GetFullUpdateCallCount(1u);
                ValueArray<uint8_t> texels;
                for (uint32_t i = 0u; i < 8u * 8u; ++i)
                {
                    const uint8_t pixel[4] = { 255u, 255u, 255u, 255u };
                    texels.Add(pixel, 4);
                }
                ::hgl::render::vulkan::Buffer *upload2 = app.GetDevice()->CreateSSBO(
                    AnsiString("P4ACardUpload2"),
                    static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData(),
                    ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive,
                    ::hgl::render::vulkan::BufferUpdateClass::Default);
                RectScope2ui scope2;
                scope2.Width = 8u;
                scope2.Height = 8u;
                ok = Check(upload2 && tex_mgr->ChangeTexture2DArray(array, upload2, scope2, 0u, 1u),
                           "card texture content update failed") && ok;
                if (upload2)
                    ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload2);
                frame();
                ok = Check(controller->GetFullUpdateCallCount(1u) > tex_full_before,
                           "texture content change did not invalidate static card cache") && ok;
            }

            // Proxy config change invalidates static cache and republishes complete group.
            if (ground_proxy)
            {
                const uint32_t proxy_full_before = controller->GetFullUpdateCallCount(1u);
                CardShadowProxyConfig card = ground_proxy->GetCardShadowProxy();
                card.width = 2.2f;
                ok = Check(ground_proxy->SetCardShadowProxy(card),
                           "proxy width change rejected") && ok;
                frame();
                ok = Check(controller->GetFullUpdateCallCount(1u) > proxy_full_before,
                           "proxy config change did not invalidate static card cache") && ok;
                ok = Check((shadow->GetCardShadowPartitionPublishedMask() & 2u) != 0u,
                           "proxy config change did not republish card group") && ok;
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
                GLogError("[CardShadowCsmCacheLifeGPU] close failed: %s", reason.c_str());
                offscreen.Discard();
                ok = false;
            }
        }
    }

    ok = Check(app.Close().IsTerminalSuccess(), "application close failed") && ok;
    if (ok)
        GLogInfo("[CardShadowCsmCacheLifeGPU] PASSED");
    return ok ? 0 : 1;
}

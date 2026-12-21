// P3D: production GPU occlusion acceptance gate (internal entry, public policy unchanged).
// Real CSM partition passes, StandardOpaque ground model, entity card proxies with
// internal receiver exclusion request, ordinary model caster, alpha card layer,
// equal-depth distinct owners, and final pixel readback.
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
#include <hgl/scene/ssbo/InstanceTransform.h>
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
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtx/quaternion.hpp>
#include <cmath>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::scene::render;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace hgl::ecs
{
    struct InstanceRenderPipelineTestAccess
    {
        static void SetBatchShadowExcludeSelf(InstanceRenderPipeline *pipeline,
                                              uint32_t index,
                                              bool enabled)
        {
            if (!pipeline || index >= static_cast<uint32_t>(pipeline->batches_.GetCount()))
                return;
            pipeline->EnsureShadowState(*pipeline->batches_[index]).shadow_exclude_self = enabled;
        }

        static void SetBatchShadowOnlyEntityOwner(InstanceRenderPipeline *pipeline,
                                                  uint32_t index,
                                                  scene::render::ShadowOwnerId owner)
        {
            if (!pipeline || index >= static_cast<uint32_t>(pipeline->batches_.GetCount()))
                return;
            auto &shadow = pipeline->EnsureShadowState(*pipeline->batches_[index]);
            shadow.shadow_only = true;
            shadow.entity_card_owner = owner;
        }
    };
}

namespace
{
    constexpr uint32_t kW = 160u;
    constexpr uint32_t kH = 160u;
    constexpr uint32_t kMapSize = 256u;

    bool Check(bool value, const char *message)
    {
        if (!value)
            GLogError("[CardShadowProductionGpuGate] %s", message);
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

    bool SampleRegionMean(IRenderTarget *rt, uint32_t x0, uint32_t y0,
                          uint32_t x1, uint32_t y1, float &out)
    {
        out = 0.0f;
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackColorTarget(rt, pixels, 0, &info), "color readback failed")
         || !Check(info.valid && info.width == kW && info.height == kH
                   && info.pixel_size >= 4u
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "unexpected color readback dimensions"))
            return false;
        float sum = 0.0f;
        uint32_t count = 0u;
        for (uint32_t y = y0; y < y1; ++y)
            for (uint32_t x = x0; x < x1; ++x)
            {
                const uint8_t *p = pixels.GetData() + y * info.row_pitch + x * info.pixel_size;
                float rgb[3]{};
                if (!Check(DecodeRgb(info, p, rgb), "unsupported color format"))
                    return false;
                sum += (rgb[0] + rgb[1] + rgb[2]) / 3.0f;
                ++count;
            }
        out = count ? sum / static_cast<float>(count) : 0.0f;
        return true;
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
        if (!geometry)
            return nullptr;
        return registry->AdoptRuntimeGeometry(
            geometry,
            ToU8String(AnsiString("runtime:P3D.") + AnsiString(name)),
            "[CardShadowProductionGpuGate]");
    }

    void AppendQuad(float *pos, float *normal, float *uv, uint32_t base,
                    const float p[4][3], const float n[3])
    {
        const uint32_t order[6] = { 0, 1, 2, 0, 2, 3 };
        const float q_uv[4][2] = { {0,0}, {1,0}, {1,1}, {0,1} };
        for (uint32_t i = 0u; i < 6u; ++i)
        {
            const uint32_t k = base + i;
            const uint32_t c = order[i];
            pos[k * 3 + 0] = p[c][0];
            pos[k * 3 + 1] = p[c][1];
            pos[k * 3 + 2] = p[c][2];
            normal[k * 3 + 0] = n[0];
            normal[k * 3 + 1] = n[1];
            normal[k * 3 + 2] = n[2];
            uv[k * 2 + 0] = q_uv[c][0];
            uv[k * 2 + 1] = q_uv[c][1];
        }
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCardShadowProductionGpuGate"));
    AppFramework app(OS_TEXT("TestCardShadowProductionGpuGate"));
    if (!app.Init(192, 192))
    {
        GLogWarning("[CardShadowProductionGpuGate] no Vulkan device or window; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    {
        auto *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
        OffscreenWorldDesc desc;
        desc.width = kW;
        desc.height = kH;
        desc.name = "P3DGateProbe";
        desc.resource_prefix = "P3DGateProbe";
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
        auto *tex_mgr = graphics ? graphics->GetTextureManager() : nullptr;
        auto *ssbo_registry = graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;

        if (ok)
        {
            EnsureCoreEcsSystems(world, rt);
            world->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);
            shadow = world->GetSystem<MainLightShadowSystem>().get();
            light = world->GetSystem<LightSystem>().get();
            pipeline = dynamic_cast<InstanceRenderPipeline *>(
                world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
            ok = Check(shadow && light && pipeline && tex_mgr && ssbo_registry,
                       "core systems missing");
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
            cfg.split_distances[0] = 5.0f;
            cfg.split_distances[1] = 40.0f;
            cfg.max_distance = 40.0f;
            cfg.use_custom_splits = true;
            cfg.c0_dynamic_overlay = false;
            cfg.pcf_radius = 1.0f;
            cfg.darkness = 0.12f;
            ok = Check(shadow->EnableMainLightShadow(cfg, kMapSize), "enable CSM failed") && ok;
            shadow->SetInternalCardShadowPartitionEnabled(true);

            Entity *camera_entity = world->CreateEntity<Entity>("P3DCamera");
            auto *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
            ok = Check(camera != nullptr, "camera missing") && ok;
            if (camera)
            {
                camera->control_mode = CameraControlMode::LookAt;
                camera->position = math::Vector3f(0.0f, -5.0f, 3.0f);
                camera->target = math::Vector3f(0.0f, -0.7f, 0.2f);
                camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
                camera->fov = 50.0f;
                camera->near_plane = 0.1f;
                camera->far_plane = 50.0f;
                camera->is_main_camera = true;
                camera->matrix_dirty = true;
                camera->viewport_info = rt->GetViewportInfo();
            }
        }

        // Card texture array: layer0 opaque, layer1 fully transparent.
        ::hgl::render::vulkan::Texture2DArray *array = tex_mgr
            ? tex_mgr->CreateTexture2DArray(AnsiString("P3DCardArray"), 8u, 8u, 2u, PF_RGBA8UN, 1u)
            : nullptr;
        TextureHandle array_handle = array ? tex_mgr->WrapTextureAsset(array) : TextureHandle{};
        ok = Check(array && array_handle.IsValid(), "card texture array creation failed") && ok;
        if (ok)
        {
            ValueArray<uint8_t> texels;
            for (uint32_t layer = 0u; layer < 2u; ++layer)
                for (uint32_t i = 0u; i < 8u * 8u; ++i)
                {
                    const uint8_t pixel[4] = {
                        255u, 255u, 255u,
                        static_cast<uint8_t>(layer == 0u ? 255u : 0u) };
                    texels.Add(pixel, 4);
                }
            ::hgl::render::vulkan::Buffer *upload = app.GetDevice()->CreateSSBO(
                AnsiString("P3DCardUpload"),
                static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive,
                ::hgl::render::vulkan::BufferUpdateClass::Default);
            RectScope2ui scope;
            scope.Width = 8u;
            scope.Height = 8u;
            ok = Check(upload && tex_mgr->ChangeTexture2DArray(array, upload, scope, 0u, 2u),
                       "card texture upload failed") && ok;
            if (upload)
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload);
        }

        // Material row / recipe for StandardOpaque model receivers.
        const ::hgl::mtl::MaterialRecipe *loaded_recipe = graphics
            ? graphics->FindOrLoadMaterialRecipe("DualWorldShadows.Lit") : nullptr;
        ok = Check(loaded_recipe != nullptr, "StandardOpaque recipe not found") && ok;
        ::hgl::mtl::MaterialRecipe std_recipe = loaded_recipe ? *loaded_recipe : ::hgl::mtl::MaterialRecipe{};
        scene::GlobalSSBODataAccessor pbr_accessor;
        if (ok)
        {
            pbr_accessor = ssbo_registry->GetAccessor<scene::ssbo::PBRSurfaceRow>();
            ok = Check(bool(pbr_accessor), "PBRSurface accessor failed") && ok;
            if (ok)
            {
                scene::ssbo::PBRSurfaceRow pbr{};
                pbr.base_color = Color4f(1.0f, 1.0f, 1.0f, 1.0f);
                pbr.metallic = 0.0f;
                pbr.roughness = 0.9f;
                pbr.normal_scale = 0.0f;
                pbr.fresnel = 0.04f;
                ok = Check(pbr_accessor.Write(pbr), "PBRSurface row write failed") && ok;
            }
        }

        // Ground quad ±3 in XY at z=0, normal +Z.
        Geometry *ground_geo = nullptr;
        Geometry *cube_geo = nullptr;
        if (ok)
        {
            const float p[4][3] = {
                {-3,-3,0}, {3,-3,0}, {3,3,0}, {-3,3,0}
            };
            const float ground_normal[3] = { 0.0f, 0.0f, 1.0f };
            float gp[18], gn[18], guv[12];
            AppendQuad(gp, gn, guv, 0u, p, ground_normal);
            ground_geo = CreateRuntimeMesh(app, graphics, "GroundQuad", gp, gn, guv, 6u);
            ok = Check(ground_geo != nullptr, "ground geometry creation failed") && ok;

            // Closed cube [-0.6,0.6]^3 for ordinary body caster.
            float cp[36 * 3], cn[36 * 3], cuv[36 * 2];
            const float c = 0.6f;
            const float faces[6][4][3] = {
                {{-c,-c,-c},{-c,c,-c},{c,c,-c},{c,-c,-c}}, // -Z
                {{-c,-c,c},{c,-c,c},{c,c,c},{-c,c,c}},     // +Z
                {{-c,-c,-c},{c,-c,-c},{c,-c,c},{-c,-c,c}}, // -Y
                {{-c,c,-c},{-c,c,c},{c,c,c},{c,c,-c}},     // +Y
                {{-c,-c,-c},{-c,-c,c},{-c,c,c},{-c,c,-c}}, // -X
                {{c,-c,-c},{c,c,-c},{c,c,c},{c,-c,c}},     // +X
            };
            const float fn[6][3] = {
                {0,0,-1},{0,0,1},{0,-1,0},{0,1,0},{-1,0,0},{1,0,0}
            };
            for (uint32_t f = 0u; f < 6u; ++f)
                AppendQuad(cp, cn, cuv, f * 6u, faces[f], fn[f]);
            cube_geo = CreateRuntimeMesh(app, graphics, "CasterCube", cp, cn, cuv, 36u);
            ok = Check(cube_geo != nullptr, "cube geometry creation failed") && ok;
        }

        PrimitiveAsset ground_asset{};
        PrimitiveAsset cube_asset{};
        Entity *ground_entity = nullptr;
        ShadowProxy *ground_proxy = nullptr;
        Entity *other_entity = nullptr;
        ShadowProxy *other_proxy = nullptr;
        Entity *ordinary_entity = nullptr;
        ShadowProxy *ordinary_proxy = nullptr;
        uint32_t ordinary_card_batch = UINT32_MAX;
        uint32_t api_entity_batch_count_before = pipeline ? pipeline->GetBatchCount() : 0u;

        CardShadowProxyConfig card_cfg{};
        card_cfg.selection = CardShadowSelection::SunFacingCard;
        card_cfg.exclude_self = false;
        card_cfg.anchor_local[2] = 1.5f;
        card_cfg.width = 2.4f;
        card_cfg.height = 2.4f;
        card_cfg.alpha_cutoff = 0.5f;
        card_cfg.texture = array_handle;
        card_cfg.texture_layer = 0u;

        if (ok)
        {
            auto setup_material = [&](Entity *entity, PrimitiveAsset &asset) -> bool
            {
                auto *geometry_data = world->GetOrCreateGeometryData(entity);
                auto *material_data = world->RenderData().GetOrCreateMaterialData(entity);
                if (!geometry_data || !material_data)
                    return false;
                geometry_data->SetPrimitiveAsset(&asset);
                MaterialData::MaterialDataAuthoringResource row_resource{};
                row_resource = pbr_accessor.GetGlobalSSBOBinding();
                return material_data->SetDataResource(row_resource);
            };

            ground_asset = PrimitiveAsset(ground_geo, &std_recipe, PrimitiveType::Triangles);
            ground_entity = world->CreateEntity<Entity>("P3DSelfGround");
            ok = Check(ground_asset.IsValid() && ground_entity, "ground asset/entity failed") && ok;
            if (ok)
            {
                const TransformID tid = world->Spatial().CreateTransform(
                    ground_entity->GetEntityID(), Mobility::Static);
                world->Spatial().GetTransform(tid).SetLocalPosition(glm::vec3(0.0f));
                ok = Check(setup_material(ground_entity, ground_asset), "ground material setup failed") && ok;
                ground_proxy = ground_entity->AddComponent<ShadowProxy>();
                ok = Check(ground_proxy != nullptr, "ground ShadowProxy missing") && ok;
                if (ground_proxy)
                {
                    ground_proxy->SetReceiveShadow(true);
                    ground_proxy->SetCastShadow(true);
                    ok = Check(ground_proxy->SetCardShadowProxy(card_cfg),
                               "ground card proxy config rejected") && ok;
                    CardShadowProxyConfig accepted = card_cfg;
                    accepted.exclude_self = true;
                    ok = Check(ground_proxy->SetCardShadowProxy(accepted),
                               "public exclude_self=true must be accepted") && ok;
                    ok = Check(ground_proxy->SetCardShadowProxy(card_cfg),
                               "restore public card config failed") && ok;
                }
            }

            cube_asset = PrimitiveAsset(cube_geo, &std_recipe, PrimitiveType::Triangles);
            ordinary_entity = world->CreateEntity<Entity>("P3DOrdinaryCaster");
            ok = Check(cube_asset.IsValid() && ordinary_entity, "ordinary caster asset/entity failed") && ok;
            if (ok)
            {
                const TransformID tid = world->Spatial().CreateTransform(
                    ordinary_entity->GetEntityID(), Mobility::Static);
                world->Spatial().GetTransform(tid).SetLocalPosition(glm::vec3(0.0f, 0.0f, 1.5f));
                ok = Check(setup_material(ordinary_entity, cube_asset),
                           "ordinary caster material setup failed") && ok;
                ordinary_proxy = ordinary_entity->AddComponent<ShadowProxy>();
                ok = Check(ordinary_proxy != nullptr, "ordinary caster ShadowProxy missing") && ok;
                if (ordinary_proxy)
                {
                    ordinary_proxy->SetReceiveShadow(false);
                    ordinary_proxy->SetCastShadow(false);
                }
            }

            other_entity = world->CreateEntity<Entity>("P3DOtherCardCaster");
            ok = Check(other_entity != nullptr, "other card entity failed") && ok;
            if (ok)
            {
                const TransformID tid = world->Spatial().CreateTransform(
                    other_entity->GetEntityID(), Mobility::Static);
                world->Spatial().GetTransform(tid).SetLocalPosition(glm::vec3(0.0f));
                other_proxy = other_entity->AddComponent<ShadowProxy>();
                ok = Check(other_proxy != nullptr, "other card ShadowProxy missing") && ok;
                if (other_proxy)
                {
                    ok = Check(other_proxy->SetCardShadowProxy(card_cfg),
                               "other card config rejected") && ok;
                    other_proxy->SetCastShadow(false);
                }
            }
        }

        auto frame = [&]() {
            world->Tick(0.016f);
            world->Runner().ExecuteScenePrePassWorkflow(0.016f);
            offscreen->Render(0.016f);
        };
        auto sample = [&](float &out) -> bool {
            return SampleRegionMean(rt, 48u, 42u, 112u, 112u, out);
        };

        float lit = 0.0f;
        float self_shadow = 0.0f;
        float self_excluded = 0.0f;
        float other_shadow = 0.0f;
        float ordinary_shadow = 0.0f;
        float transparent = 0.0f;
        float restored = 0.0f;
        if (ok)
        {
            // Baseline: ground visible, no card/ordinary shadow casters.
            if (ground_proxy) ground_proxy->SetCastShadow(false);
            if (other_proxy) other_proxy->SetCastShadow(false);
            if (ordinary_proxy) ordinary_proxy->SetCastShadow(false);
            for (uint32_t i = 0u; i < 4u; ++i) frame();
            ok = Check(sample(lit) && lit > 0.01f, "baseline StandardOpaque ground not lit") && ok;

            // Own card casts; receiver exclusion not requested -> self shadow darkens ground.
            ground_proxy->SetCastShadow(true);
            for (uint32_t i = 0u; i < 4u; ++i) frame();
            ok = Check(sample(self_shadow), "self shadow sample failed") && ok;
            ok = Check(self_shadow < lit * 0.95f,
                       "own card shadow did not darken Standard model ground") && ok;
            ok = Check(shadow->GetCardShadowPartitionPublishedMask() == 3u,
                       "production partition did not publish both cascades") && ok;

            // Internal receiver exclusion request only (public config unchanged).
            ground_proxy->SetInternalShadowExcludeSelf(true);
            for (uint32_t i = 0u; i < 4u; ++i) frame();
            ok = Check(sample(self_excluded), "self excluded sample failed") && ok;
            ok = Check(self_excluded > self_shadow * 1.08f,
                       "internal self exclusion did not remove own card shadow") && ok;
            if (const EntityGPU *row = world->EntityRenderState().EntityGPU().Row(
                    ground_entity->GetEntityID()))
                ok = Check(row->shadow_receive == 3u,
                           "internal exclude bit did not reach EntityGPU shadow fact") && ok;
            else
                ok = Check(false, "ground EntityGPU row missing") && ok;

            // Equal-depth distinct owner caster: exclusion removes only self, other remains.
            other_proxy->SetCastShadow(true);
            for (uint32_t i = 0u; i < 4u; ++i) frame();
            ok = Check(sample(other_shadow), "other owner sample failed") && ok;
            ok = Check(other_shadow < self_excluded * 0.95f,
                       "other-owner equal-depth card failed to shadow excluded receiver") && ok;

            // Disable other card; enable ordinary Standard model caster.
            other_proxy->SetCastShadow(false);
            ordinary_proxy->SetCastShadow(true);
            for (uint32_t i = 0u; i < 4u; ++i) frame();
            ok = Check(sample(ordinary_shadow), "ordinary caster sample failed") && ok;
            ok = Check(ordinary_shadow < self_excluded * 0.95f,
                       "ordinary model caster did not shadow receiver in partition mode") && ok;

            // Alpha card: self card layer1 transparent -> no self or ordinary? disable ordinary.
            ordinary_proxy->SetCastShadow(false);
            ground_proxy->SetInternalShadowExcludeSelf(false);
            // switch ground card config to transparent layer1
            CardShadowProxyConfig alpha_cfg = card_cfg;
            alpha_cfg.texture_layer = 1u;
            ok = Check(ground_proxy->SetCardShadowProxy(alpha_cfg),
                       "alpha card config failed") && ok;
            for (uint32_t i = 0u; i < 4u; ++i) frame();
            ok = Check(sample(transparent), "alpha card sample failed") && ok;
            ok = Check(transparent > self_shadow * 1.08f,
                       "transparent alpha card layer still cast shadow") && ok;

            // Restore opaque card and disable self cast; returns to baseline.
            ground_proxy->SetCardShadowProxy(card_cfg);
            ground_proxy->SetCastShadow(false);
            for (uint32_t i = 0u; i < 4u; ++i) frame();
            ok = Check(sample(restored), "restored baseline sample failed") && ok;
            ok = Check(restored > self_shadow * 1.08f,
                       "restored ground did not return to lit baseline") && ok;
        }

        float bill_lit = 0.0f;
        float bill_self_shadow = 0.0f;
        float bill_excluded = 0.0f;
        float bill_other = 0.0f;
        if (ok)
        {
            // Optional receivable Billboard: internal exclude request on its
            // material rows, card caster owner matched via test entry.
            if (ground_entity)
                world->Spatial().SetEntityVisible(ground_entity->GetEntityID(), false);
            if (ordinary_entity)
                world->Spatial().SetEntityVisible(ordinary_entity->GetEntityID(), false);
            if (ground_proxy) ground_proxy->SetCastShadow(false);
            if (other_proxy) other_proxy->SetCastShadow(false);
            if (ordinary_proxy) ordinary_proxy->SetCastShadow(false);

            ::hgl::render::vulkan::Texture2DArray *bill_array = tex_mgr
                ? tex_mgr->CreateTexture2DArray(AnsiString("P3DBillboardArray"), 4u, 4u, 1u, PF_RGBA8UN, 1u)
                : nullptr;
            TextureHandle bill_handle = bill_array ? tex_mgr->WrapTextureAsset(bill_array) : TextureHandle{};
            ok = Check(bill_array && bill_handle.IsValid(), "billboard texture creation failed") && ok;
            if (ok)
            {
                ValueArray<uint8_t> texels;
                for (uint32_t i = 0u; i < 4u * 4u; ++i)
                {
                    const uint8_t pixel[4] = { 255u, 204u, 102u, 255u };
                    texels.Add(pixel, 4);
                }
                ::hgl::render::vulkan::Buffer *upload = app.GetDevice()->CreateSSBO(
                    AnsiString("P3DBillboardUpload"),
                    static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData(),
                    ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive,
                    ::hgl::render::vulkan::BufferUpdateClass::Default);
                RectScope2ui scope;
                scope.Width = 4u;
                scope.Height = 4u;
                ok = Check(upload && tex_mgr->ChangeTexture2DArray(bill_array, upload, scope, 0u, 1u),
                           "billboard texture upload failed") && ok;
                if (upload)
                    ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload);
            }

            ssbo::InstanceTransformBatchConfig bill_cfg;
            bill_cfg.orientation = ssbo::InstanceOrientationMode::World;
            bill_cfg.size = ssbo::InstanceSizeMode::World;
            bill_cfg.mobility = ssbo::InstanceBatchMobility::Static;
            const uint32_t bill_batch = ok
                ? pipeline->CreateBatch(bill_cfg, 2u, "P3DReceivingBillboard", true, InstancePrimitiveType::Square)
                : UINT32_MAX;
            const InstanceBatch *bill_inst = pipeline->GetBatch(bill_batch);
            ok = Check(bill_inst && pipeline->SetBatchTextureArray(bill_batch, bill_handle)
                    && pipeline->SetBatchShadowReceive(bill_batch, true),
                       "billboard batch setup failed") && ok;
            const glm::vec3 bill_pos(0.0f, -2.0f, 1.2f);
            if (ok)
            {
                CardShadowProxyConfig no_cast{};
                no_cast.selection = CardShadowSelection::Disabled;
                ok = Check(pipeline->SetBatchCardShadowProxy(bill_batch, no_cast),
                           "billboard cast disable failed") && ok;
                // Face the fixed camera.
                const glm::vec3 cam_pos(0.0f, -5.0f, 3.0f);
                const glm::vec3 normal = glm::normalize(cam_pos - bill_pos);
                const glm::quat rot = glm::rotation(glm::vec3(0.0f, 1.0f, 0.0f), normal);
                ssbo::InstanceTransformRow row;
                row.position[0] = bill_pos.x;
                row.position[1] = bill_pos.y;
                row.position[2] = bill_pos.z;
                row.rotation[0] = rot.x;
                row.rotation[1] = rot.y;
                row.rotation[2] = rot.z;
                row.rotation[3] = rot.w;
                row.scale[0] = row.scale[1] = row.scale[2] = 2.0f;
                row.texture_layer = 0u;
                ok = Check(pipeline->AddBatchInstance(bill_batch, row) == 0u, "billboard instance add failed") && ok;
            }

            // Shadow-only card caster owning the billboard's instance identity.
            ssbo::InstanceTransformBatchConfig caster_cfg;
            caster_cfg.orientation = ssbo::InstanceOrientationMode::AxisLocked;
            caster_cfg.size = ssbo::InstanceSizeMode::World;
            caster_cfg.mobility = ssbo::InstanceBatchMobility::Static;
            const uint32_t self_card_batch = ok
                ? pipeline->CreateBatch(caster_cfg, 1u, "P3DBillboardSelfCard", true, InstancePrimitiveType::Square)
                : UINT32_MAX;
            const InstanceBatch *self_card_inst = pipeline->GetBatch(self_card_batch);
            CardShadowProxyConfig bill_card = card_cfg;
            bill_card.anchor_local[0] = bill_card.anchor_local[1] = bill_card.anchor_local[2] = 0.0f;
            bill_card.width = 2.0f;
            bill_card.height = 2.0f;
            ok = Check(self_card_inst && pipeline->SetBatchTextureArray(self_card_batch, array_handle)
                    && pipeline->SetBatchCardShadowProxy(self_card_batch, bill_card),
                       "billboard self card setup failed") && ok;
            if (ok)
            {
                const glm::vec3 to_light = glm::normalize(glm::vec3(0.0f, 0.45f, 0.893f));
                const glm::vec3 card_pos = bill_pos + to_light * 0.55f;
                ssbo::InstanceTransformRow row;
                row.position[0] = card_pos.x;
                row.position[1] = card_pos.y;
                row.position[2] = card_pos.z;
                row.rotation[3] = 1.0f;
                row.scale[0] = row.scale[1] = row.scale[2] = 1.0f;
                row.texture_layer = 0u;
                ok = Check(pipeline->AddBatchInstance(self_card_batch, row) == 0u,
                           "billboard self card instance failed") && ok;
                const scene::render::ShadowOwnerId bill_owner = bill_inst
                    ? bill_inst->GetInstanceShadowOwner(0u) : scene::render::kInvalidShadowOwnerId;
                ok = Check(bill_owner != scene::render::kInvalidShadowOwnerId,
                           "billboard owner invalid") && ok;
                InstanceRenderPipelineTestAccess::SetBatchShadowOnlyEntityOwner(
                    pipeline, self_card_batch, bill_owner);
                pipeline->SetBatchEnabled(self_card_batch, false);
            }

            for (uint32_t i = 0u; i < 4u; ++i) frame();
            ok = Check(sample(bill_lit) && bill_lit > 0.05f,
                       "billboard baseline color missing") && ok;

            pipeline->SetBatchEnabled(self_card_batch, true);
            for (uint32_t i = 0u; i < 4u; ++i) frame();
            ok = Check(sample(bill_self_shadow) && bill_self_shadow < bill_lit * 0.95f,
                       "billboard own card shadow did not darken it") && ok;

            InstanceRenderPipelineTestAccess::SetBatchShadowExcludeSelf(pipeline, bill_batch, true);
            for (uint32_t i = 0u; i < 4u; ++i) frame();
            ok = Check(sample(bill_excluded) && bill_excluded > bill_self_shadow * 1.08f,
                       "billboard internal self exclusion did not clear own card shadow") && ok;

            // Change caster owner to a different identity -> exclusion must not clear it.
            InstanceRenderPipelineTestAccess::SetBatchShadowOnlyEntityOwner(
                pipeline, self_card_batch, 0x4000000000000099ull);
            // Direct test-entry owner mutation bypasses entity identity revision.
            shadow->InvalidateMainLightStaticShadowCache();
            for (uint32_t i = 0u; i < 4u; ++i) frame();
            ok = Check(sample(bill_other) && bill_other < bill_excluded * 0.95f,
                       "billboard other-owner card did not shadow excluded receiver") && ok;
        }

        GLogInfo("[CardShadowProductionGpuGate] lit=%.4f self=%.4f excluded=%.4f other=%.4f ordinary=%.4f alpha=%.4f restored=%.4f bill_lit=%.4f bill_self=%.4f bill_excl=%.4f bill_other=%.4f",
                 lit, self_shadow, self_excluded, other_shadow, ordinary_shadow, transparent, restored,
                 bill_lit, bill_self_shadow, bill_excluded, bill_other);

        const auto prepared = app.PrepareClose();
        ok = Check(prepared.status == DeviceCloseStatus::GatePrepared,
                   "application failed to prove quiescence") && ok;
        if (offscreen)
        {
            AnsiString reason;
            if (!offscreen->DestroyDependents(reason))
            {
                GLogError("[CardShadowProductionGpuGate] close failed: %s", reason.c_str());
                ok = false;
            }
        }
    }

    ok = Check(app.Close().IsTerminalSuccess(), "application close failed") && ok;
    if (ok)
        GLogInfo("[CardShadowProductionGpuGate] PASSED");
    return ok ? 0 : 1;
}

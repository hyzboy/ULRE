// CardShadowSelfExclusion —— 竖轴卡片阴影代理公开 exclude_self 有限帧综合示例。
//
// 同场内容：
//   · 标准 3D 模型：地面与立方体（StandardOpaque + PBR 材质行）
//   · 2D Billboard 实例批次（显式阴影接收变体 + 公共 SunFacingCard 卡片代理）
//   · 其他普通 3D 模型 caster、地面受影、高太阳角退化方向
//
// 交互：1 切换地面模型阴影选择（本体/卡片/禁用），2 切换地面 exclude_self，
//       3 切换 Billboard 阴影选择，4 切换 Billboard exclude_self，5 高太阳角，6 其他 caster。
// 自动相位 0..6：相位 6 使用 AlphaTest 镂空图层展示颜色/阴影遮罩。
// 环境变量：CSSE_FRAMES=N 有界帧退出；CSSE_AUTO=1 固定相位自动演示；
//           CSSE_DUMP=<tag> 经示例基类指定帧落盘；CSSE_PHASE_DUMP=<prefix> 逐相位原始读回落盘；
//           CSSE_GPU=1 输出 GpuQueryProfiler 实测逐 pass GPU 时间/计数；CSSE_PHASE_PIN=N 固定某一相位采样。

#include<hgl/app/WorkManager.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/scene/render/shadow/CascadedShadowController.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/core/render/ScenePipelineMode.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/ShadowProxy.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/components/InstanceBatchComponent.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/support/pipeline/PrimitiveState.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/ecs/support/debug/ProfOverlaySystem.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/render/vulkan/VKQueryProfiler.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/util/hash/FNV1a.h>
#include<hgl/log/Log.h>
#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<glm/gtx/quaternion.hpp>
#include<cmath>
#include<cstdlib>

#include "../Shared/ExampleAppBase.h"

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::scene;
using namespace hgl::scene::render;
using namespace hgl::ecs;

namespace
{
    constexpr uint32_t kMapSize = 256u;
    constexpr uint32_t kPhaseCount = 7u;
    constexpr uint32_t kPhaseFrames = 6u;
    constexpr const char *kGroundMaterialRecipe = "DualWorldShadows.Lit";
    constexpr const char *kGroundMaterialDataURI =
        "mtldata:pack(ShaderLibrary):asset/material_data/alpha_test_shadow";

    const char *SelectionName(const CardShadowSelection selection)
    {
        switch (selection)
        {
        case CardShadowSelection::Inherit: return "Inherit";
        case CardShadowSelection::Body: return "Body";
        case CardShadowSelection::Disabled: return "Disabled";
        case CardShadowSelection::SunFacingCard: return "SunFacingCard";
        default: return "?";
        }
    }

    GeometryVertexFormat MeshFormat()
    {
        return GeometryVertexFormat{
            {::hgl::render::VertexSemantic::Position, VF_V3F},
            {::hgl::render::VertexSemantic::Normal, VF_V3F},
            {::hgl::render::VertexSemantic::TexCoord, VF_V2F},
        };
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

    Geometry *CreateRuntimeMesh(Device *device, GraphicsContext *gc, const char *name,
                                const float *positions, const float *normals,
                                const float *uvs, uint32_t vertex_count)
    {
        auto *buffer_manager = gc ? gc->GetBufferManager() : nullptr;
        auto *registry = gc ? gc->GetGeometryAssetRegistry() : nullptr;
        if (!device || !buffer_manager || !registry)
            return nullptr;
        const GeometryVertexFormat format = MeshFormat();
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
            ToU8String(AnsiString("runtime:CSSE.") + AnsiString(name)),
            "[CardShadowSelfExclusion]");
    }

    float DecodeLuma(const TextureReadbackInfo &info, const uint8_t *p)
    {
        if (info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            uint32_t v = 0u;
            memcpy(&v, p, sizeof(v));
            const float r = static_cast<float>(v & 1023u) / 1023.0f;
            const float g = static_cast<float>((v >> 10u) & 1023u) / 1023.0f;
            const float b = static_cast<float>((v >> 20u) & 1023u) / 1023.0f;
            return (r + g + b) / 3.0f;
        }
        if (info.format == VK_FORMAT_R8G8B8A8_UNORM || info.format == VK_FORMAT_R8G8B8A8_SRGB)
            return (static_cast<float>(p[0]) + p[1] + p[2]) / (3.0f * 255.0f);
        if (info.format == VK_FORMAT_B8G8R8A8_UNORM || info.format == VK_FORMAT_B8G8R8A8_SRGB)
            return (static_cast<float>(p[2]) + p[1] + p[0]) / (3.0f * 255.0f);
        return static_cast<float>(p[0]) / 255.0f;
    }
}

class CardShadowSelfExclusionApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_context = nullptr;
    GraphicsContext *graphics = nullptr;
    TextureManager *tex_mgr = nullptr;
    InstanceRenderPipeline *pipeline = nullptr;
    LightSystem *light_system = nullptr;
    MainLightShadowSystem *shadow_system = nullptr;

    Texture2DArray *card_array = nullptr;
    TextureHandle card_handle{};
    Texture2DArray *bill_array = nullptr;
    TextureHandle bill_handle{};

    ::hgl::mtl::MaterialRecipe std_recipe{};
    scene::GlobalSSBOBinding material_binding{};
    PrimitiveAsset ground_asset{};
    PrimitiveAsset cube_asset{};
    Entity *ground_entity = nullptr;
    Entity *ordinary_entity = nullptr;
    ShadowProxy *ground_proxy = nullptr;
    ShadowProxy *ordinary_proxy = nullptr;

    Entity *bill_entity = nullptr;
    InstanceBatchComponent *bill_component = nullptr;
    CardShadowProxyConfig card_cfg{};
    CardShadowProxyConfig bill_card{};
    CardShadowProxyConfig bill_disabled{};
    CardShadowProxyConfig bill_body{};

    bool auto_demo = false;
    bool gpu_sample = false;
    bool gpu_printed = false;
    uint32_t gpu_at = 24u;
    uint32_t gpu_sample_frames = 8u;
    int phase_pin = -1;
    AnsiString phase_dump_prefix;
    uint32_t applied_phase = UINT32_MAX;
    bool high_sun = false;
    bool ordinary_enabled = true;
    CardShadowSelection ground_selection = CardShadowSelection::SunFacingCard;
    bool ground_exclude = false;
    CardShadowSelection bill_selection = CardShadowSelection::SunFacingCard;
    bool bill_exclude = false;
    bool masked_layer = false;
    bool failed = false;

    bool prev_1 = false, prev_2 = false, prev_3 = false;
    bool prev_4 = false, prev_5 = false, prev_6 = false;

    bool UploadArray(Texture2DArray *array, const uint32_t width, const uint32_t height,
                     const uint32_t layers, const uint8_t base[4])
    {
        if (!array || !tex_mgr || !GetDevice())
            return false;
        ValueArray<uint8_t> texels;
        const uint32_t border = width >= 8u ? 2u : 1u;
        for (uint32_t layer = 0u; layer < layers; ++layer)
        {
            for (uint32_t y = 0u; y < height; ++y)
                for (uint32_t x = 0u; x < width; ++x)
                {
                    const bool covered = layer == 0u || x < border || y < border
                                      || x >= width - border || y >= height - border;
                    const uint8_t pixel[4] = {
                        base[0], base[1], base[2],
                        static_cast<uint8_t>(covered ? base[3] : 0u) };
                    texels.Add(pixel, 4);
                }
        }
        const char *reason = nullptr;
        if (!tex_mgr->RegisterProgramTextureArray(array, texels.GetData(),
                                                  static_cast<uint64_t>(texels.GetCount()), &reason))
        {
            GLogError(u8"[CSSE] 程序纹理数组登记失败：%s", reason ? reason : "unknown");
            return false;
        }
        const uint64_t upload_id = tex_mgr->BeginProgramTextureArrayInitialUpload(array, 0u, &reason);
        if (upload_id == 0u
            || tex_mgr->SubmitTextureCandidateUpload(upload_id, &reason)
                != TextureCandidateSubmitOutcome::Submitted
            || !tex_mgr->WaitTextureQueue())
            return false;
        const TextureCandidateState state = tex_mgr->PollTextureCandidateUpload(upload_id);
        if (state != TextureCandidateState::Published)
            return false;
        return tex_mgr->ReleaseTextureCandidateUpload(upload_id);
    }

    bool InitScene()
    {
        ecs_context = GetECSContext();
        graphics = GetGraphicsContext();
        tex_mgr = graphics ? graphics->GetTextureManager() : nullptr;
        if (!ecs_context || !graphics || !tex_mgr)
        {
            GLogError(u8"[CSSE] core graphics context missing");
            return false;
        }

        ecs_context->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);
        if (!ecs_context->EnsureCameraSystem())
            return false;
        if (!ecs_context->GetSystem<LightSystem>())
            ecs_context->RegisterSystem<LightSystem>();
        if (!ecs_context->GetSystem<MainLightShadowSystem>())
            ecs_context->RegisterSystem<MainLightShadowSystem>();
        light_system = ecs_context->GetSystem<LightSystem>().get();
        shadow_system = ecs_context->GetSystem<MainLightShadowSystem>().get();
        pipeline = dynamic_cast<InstanceRenderPipeline *>(
            ecs_context->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        if (!light_system || !shadow_system || !pipeline)
        {
            GLogError(u8"[CSSE] systems missing");
            return false;
        }

        Entity *camera_entity = ecs_context->CreateEntity<Entity>("CSSECamera");
        auto *camera = camera_entity ? ecs_context->GetOrCreateCamera(camera_entity) : nullptr;
        if (!camera)
            return false;
        camera->control_mode = CameraControlMode::Free;
        camera->position = math::Vector3f(0.0f, -7.0f, 4.0f);
        camera->yaw = 90.0f;
        camera->pitch = -25.0f;
        camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->fov = 50.0f;
        camera->near_plane = 0.1f;
        camera->far_plane = 50.0f;
        camera->is_main_camera = true;
        camera->matrix_dirty = true;
        camera->viewport_info = GetViewportInfo();

        scene::LightRow row;
        row.flags = scene::kLightFlagEnabled;
        row.direction_intensity = math::Vector4f(0.0f, 0.45f, 0.893f, 3.0f);
        row.color_angle = math::Vector4f(1.0f, 1.0f, 1.0f, 8.0f);
        light_system->SetMainLight(row);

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
        if (!shadow_system->EnableMainLightShadow(cfg, kMapSize))
            return false;

        card_array = tex_mgr->CreateTexture2DArray(
            AnsiString("CSSECardArray"), 8u, 8u, 2u, PF_RGBA8UN, 1u);
        card_handle = card_array ? tex_mgr->WrapTextureAsset(card_array) : TextureHandle{};
        if (!card_array || !card_handle.IsValid())
            return false;
        const uint8_t card_pixel[4] = { 255u, 255u, 255u, 255u };
        if (!UploadArray(card_array, 8u, 8u, 2u, card_pixel))
            return false;

        bill_array = tex_mgr->CreateTexture2DArray(
            AnsiString("CSSEBillboardArray"), 4u, 4u, 2u, PF_RGBA8UN, 1u);
        bill_handle = bill_array ? tex_mgr->WrapTextureAsset(bill_array) : TextureHandle{};
        if (!bill_array || !bill_handle.IsValid())
            return false;
        const uint8_t bill_pixel[4] = { 255u, 204u, 102u, 255u };
        if (!UploadArray(bill_array, 4u, 4u, 2u, bill_pixel))
            return false;

        const ::hgl::mtl::MaterialRecipe *loaded = graphics->FindOrLoadMaterialRecipe(kGroundMaterialRecipe);
        if (!loaded)
        {
            GLogError(u8"[CSSE] recipe %s missing", kGroundMaterialRecipe);
            return false;
        }
        if (!GetMaterialDataBinding(kGroundMaterialDataURI, 0u, material_binding))
        {
            GLogError(u8"[CSSE] material data binding missing: %s", kGroundMaterialDataURI);
            return false;
        }
        std_recipe = *loaded;

        const float ground_p[4][3] = {
            {-6.0f, -6.0f, 0.0f}, {6.0f, -6.0f, 0.0f},
            {6.0f, 6.0f, 0.0f}, {-6.0f, 6.0f, 0.0f}
        };
        const float ground_n[3] = { 0.0f, 0.0f, 1.0f };
        float gp[18], gn[18], guv[12];
        AppendQuad(gp, gn, guv, 0u, ground_p, ground_n);
        Geometry *ground_geo = CreateRuntimeMesh(GetDevice(), graphics, "GroundQuad",
                                                 gp, gn, guv, 6u);

        float cp[36 * 3], cn[36 * 3], cuv[36 * 2];
        const float c = 0.6f;
        const float faces[6][4][3] = {
            {{-c,-c,-c},{-c,c,-c},{c,c,-c},{c,-c,-c}},
            {{-c,-c,c},{c,-c,c},{c,c,c},{-c,c,c}},
            {{-c,-c,-c},{c,-c,-c},{c,-c,c},{-c,-c,c}},
            {{-c,c,-c},{-c,c,c},{c,c,c},{c,c,-c}},
            {{-c,-c,-c},{-c,-c,c},{-c,c,c},{-c,c,-c}},
            {{c,-c,-c},{c,c,-c},{c,c,c},{c,-c,c}},
        };
        const float fn[6][3] = {
            {0,0,-1},{0,0,1},{0,-1,0},{0,1,0},{-1,0,0},{1,0,0}
        };
        for (uint32_t f = 0u; f < 6u; ++f)
            AppendQuad(cp, cn, cuv, f * 6u, faces[f], fn[f]);
        Geometry *cube_geo = CreateRuntimeMesh(GetDevice(), graphics, "CasterCube",
                                               cp, cn, cuv, 36u);
        if (!ground_geo || !cube_geo)
        {
            GLogError(u8"[CSSE] runtime geometry creation failed");
            return false;
        }

        auto setup_material = [&](Entity *entity, PrimitiveAsset &asset) -> bool
        {
            auto *geometry_data = ecs_context->GetOrCreateGeometryData(entity);
            auto *material_data = ecs_context->RenderData().GetOrCreateMaterialData(entity);
            if (!geometry_data || !material_data)
                return false;
            geometry_data->SetPrimitiveAsset(&asset);
            MaterialData::MaterialDataAuthoringResource row_resource{};
            row_resource = material_binding;
            return material_data->SetDataResource(row_resource);
        };

        ground_asset = PrimitiveAsset(ground_geo, &std_recipe, PrimitiveType::Triangles);
        ground_entity = ecs_context->CreateEntity<Entity>("CSSEGround");
        ordinary_entity = ecs_context->CreateEntity<Entity>("CSSEOrdinaryCaster");
        if (!ground_entity || !ordinary_entity || !ground_asset.IsValid())
            return false;
        TransformAccessor ground_tf = ecs_context->Spatial().GetTransform(
            ecs_context->Spatial().CreateTransform(ground_entity->GetEntityID(), Mobility::Static));
        ground_tf.SetLocalPosition(glm::vec3(0.0f));
        if (!setup_material(ground_entity, ground_asset))
            return false;
        ground_proxy = ground_entity->AddComponent<ShadowProxy>();
        if (!ground_proxy)
            return false;
        ground_proxy->SetReceiveShadow(true);
        ground_proxy->SetCastShadow(true);

        cube_asset = PrimitiveAsset(cube_geo, &std_recipe, PrimitiveType::Triangles);
        if (!cube_asset.IsValid())
            return false;
        TransformAccessor ordinary_tf = ecs_context->Spatial().GetTransform(
            ecs_context->Spatial().CreateTransform(ordinary_entity->GetEntityID(), Mobility::Static));
        ordinary_tf.SetLocalPosition(glm::vec3(1.5f, 0.4f, 0.6f));
        if (!setup_material(ordinary_entity, cube_asset))
            return false;
        ordinary_proxy = ordinary_entity->AddComponent<ShadowProxy>();
        if (!ordinary_proxy)
            return false;
        ordinary_proxy->SetCastShadow(true);
        ordinary_proxy->SetReceiveShadow(false);

        card_cfg.selection = CardShadowSelection::SunFacingCard;
        card_cfg.exclude_self = false;
        card_cfg.anchor_local[2] = 1.5f;
        card_cfg.width = 2.4f;
        card_cfg.height = 2.4f;
        card_cfg.alpha_cutoff = 0.5f;
        card_cfg.texture = card_handle;
        card_cfg.texture_layer = 0u;

        bill_entity = ecs_context->CreateEntity<Entity>("CSSEPublicBillboard");
        if (!bill_entity)
            return false;
        const TransformAccessor bill_transform = ecs_context->Spatial().GetTransform(
            ecs_context->Spatial().CreateTransform(bill_entity->GetEntityID(), Mobility::Static));
        if (bill_transform.IsValid())
            bill_transform.SetLocalTRS(glm::vec3(0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));
        bill_component = bill_entity->AddComponent<InstanceBatchComponent>();
        if (!bill_component)
            return false;
        bill_component->primitive = InstanceBatchPrimitive::Square;
        bill_component->coverage = InstanceBatchCoverage::Opaque;
        bill_component->config.orientation = ssbo::InstanceOrientationMode::World;
        bill_component->config.size = ssbo::InstanceSizeMode::World;
        bill_component->config.mobility = ssbo::InstanceBatchMobility::Static;
        bill_component->capacity = 2u;
        bill_component->texture_handle = bill_handle;
        bill_component->cast_shadow = false;
        bill_component->receive_shadow = true;
        bill_component->enabled = true;

        const glm::vec3 bill_pos(-1.5f, -0.8f, 1.3f);
        const glm::vec3 cam_pos(0.0f, -7.0f, 4.0f);
        const glm::vec3 normal = glm::normalize(cam_pos - bill_pos);
        const glm::quat rot = glm::rotation(glm::vec3(0.0f, 1.0f, 0.0f), normal);
        const glm::vec3 to_light = glm::normalize(glm::vec3(0.0f, 0.45f, 0.893f));
        const glm::vec3 local_anchor = glm::inverse(rot) * (to_light * 0.55f);
        bill_card.selection = CardShadowSelection::SunFacingCard;
        bill_card.exclude_self = false;
        bill_card.anchor_local[0] = local_anchor.x;
        bill_card.anchor_local[1] = local_anchor.y;
        bill_card.anchor_local[2] = local_anchor.z;
        bill_card.width = 2.0f;
        bill_card.height = 2.0f;
        bill_card.alpha_cutoff = 0.5f;
        bill_card.texture = card_handle;
        bill_card.texture_layer = 0u;
        bill_disabled = bill_card;
        bill_disabled.selection = CardShadowSelection::Disabled;
        bill_body = bill_card;
        bill_body.selection = CardShadowSelection::Body;
        bill_component->card_shadow_proxy = bill_disabled;

        ssbo::InstanceTransformRow bill_row;
        bill_row.position[0] = bill_pos.x;
        bill_row.position[1] = bill_pos.y;
        bill_row.position[2] = bill_pos.z;
        bill_row.rotation[0] = rot.x;
        bill_row.rotation[1] = rot.y;
        bill_row.rotation[2] = rot.z;
        bill_row.rotation[3] = rot.w;
        bill_row.scale[0] = bill_row.scale[1] = bill_row.scale[2] = 1.0f;
        bill_row.texture_layer = 0u;
        bill_component->SetRows(&bill_row, 1u);
        bill_component->capacity = 2u;
        return true;
    }

    CardShadowProxyConfig GroundConfig() const
    {
        CardShadowProxyConfig config = card_cfg;
        config.selection = ground_selection;
        config.exclude_self = ground_exclude;
        config.texture_layer = masked_layer ? 1u : 0u;
        return config;
    }

    CardShadowProxyConfig BillboardConfig() const
    {
        CardShadowProxyConfig config = bill_card;
        config.selection = bill_selection;
        config.exclude_self = bill_exclude;
        if (bill_selection == CardShadowSelection::Disabled)
            config = bill_disabled;
        else if (bill_selection == CardShadowSelection::Body)
            config = bill_body;
        config.exclude_self = bill_exclude;
        config.texture_layer = masked_layer ? 1u : 0u;
        return config;
    }

    bool ApplyState()
    {
        if (!ground_proxy || !pipeline)
            return false;
        if (!ground_proxy->SetCardShadowProxy(GroundConfig()))
        {
            GLogError(u8"[CSSE] ground card config rejected");
            return false;
        }
        if (!bill_component)
            return false;
        bill_component->SetCardShadowProxy(BillboardConfig());
        if (bill_component->rows.GetCount() <= 0)
            return false;
        scene::ssbo::InstanceTransformRow updated = bill_component->rows[0];
        updated.texture_layer = masked_layer ? 1u : 0u;
        if (!bill_component->SetRow(0u, updated))
            return false;
        if (ordinary_proxy)
        {
            ordinary_proxy->SetCastShadow(ordinary_enabled);
            ordinary_proxy->SetReceiveShadow(false);
        }
        if (light_system)
        {
            scene::LightRow row;
            row.flags = scene::kLightFlagEnabled;
            row.direction_intensity = high_sun
                ? math::Vector4f(0.0f, 0.08f, 0.9968f, 3.0f)
                : math::Vector4f(0.0f, 0.45f, 0.893f, 3.0f);
            row.color_angle = math::Vector4f(1.0f, 1.0f, 1.0f, 8.0f);
            light_system->SetMainLight(row);
        }
        return true;
    }

    void ApplyPhase(const uint32_t phase)
    {
        if (phase == applied_phase)
            return;
        applied_phase = phase;
        masked_layer = phase == 6u;
        switch (phase)
        {
        case 0:
            ground_selection = CardShadowSelection::SunFacingCard; ground_exclude = false;
            bill_selection = CardShadowSelection::Disabled; bill_exclude = false;
            high_sun = false; ordinary_enabled = false;
            break;
        case 1:
            ground_selection = CardShadowSelection::SunFacingCard; ground_exclude = true;
            bill_selection = CardShadowSelection::Disabled; bill_exclude = false;
            high_sun = false; ordinary_enabled = false;
            break;
        case 2:
            ground_selection = CardShadowSelection::Disabled; ground_exclude = false;
            bill_selection = CardShadowSelection::Disabled; bill_exclude = false;
            high_sun = false; ordinary_enabled = false;
            break;
        case 3:
            ground_selection = CardShadowSelection::Inherit; ground_exclude = false;
            bill_selection = CardShadowSelection::Body; bill_exclude = false;
            high_sun = false; ordinary_enabled = true;
            break;
        case 4:
            ground_selection = CardShadowSelection::SunFacingCard; ground_exclude = false;
            bill_selection = CardShadowSelection::SunFacingCard; bill_exclude = false;
            high_sun = true; ordinary_enabled = true;
            break;
        case 5:
            ground_selection = CardShadowSelection::SunFacingCard; ground_exclude = true;
            bill_selection = CardShadowSelection::SunFacingCard; bill_exclude = true;
            high_sun = true; ordinary_enabled = true;
            break;
        default:
            ground_selection = CardShadowSelection::SunFacingCard; ground_exclude = true;
            bill_selection = CardShadowSelection::SunFacingCard; bill_exclude = true;
            high_sun = false; ordinary_enabled = true;
            break;
        }
        if (!ApplyState())
            failed = true;
        GLogInfo(u8"[CSSE][PHASE] %u ground=%s exclude=%d billboard=%s exclude=%d sun=%s ordinary=%s layer=%u",
                 phase, SelectionName(ground_selection), ground_exclude ? 1 : 0,
                 SelectionName(bill_selection), bill_exclude ? 1 : 0,
                 high_sun ? "high" : "normal", ordinary_enabled ? "on" : "off",
                 masked_layer ? 1u : 0u);
    }

    void LogGpuSample(const uint32_t sample)
    {
#if ULRE_ENABLE_PROFILING
        GpuQueryProfiler *profiler = GpuQueryProfiler::GetActive();
        GpuQueryProfiler::FrameMetric history[GpuQueryProfiler::kHistoryFrames]{};
        const uint32_t count = profiler
            ? profiler->GetHistorySnapshot(history, GpuQueryProfiler::kHistoryFrames)
            : 0u;
        struct PassSum
        {
            char name[48]{};
            double gpu_ms = 0.0;
            uint64_t fragments = 0u;
            uint64_t compute = 0u;
            uint64_t task = 0u;
            uint64_t mesh = 0u;
            uint32_t samples = 0u;
            bool has_stats = false;
        };
        PassSum sums[GpuQueryProfiler::kMaxPassesPerFrame]{};
        uint32_t pass_count = 0u;
        uint32_t complete = 0u;
        uint32_t partial = 0u;
        uint32_t dropped = 0u;
        double total_gpu_ms = 0.0;
        const uint32_t start = count > sample ? count - sample : 0u;
        for (uint32_t i = start; i < count; ++i)
        {
            const GpuQueryProfiler::FrameMetric &frame = history[i];
            if (frame.partial || frame.dropped_pass_count != 0u)
            {
                if (frame.partial)
                    ++partial;
                dropped += frame.dropped_pass_count;
                continue;
            }
            ++complete;
            total_gpu_ms += frame.total_gpu_ms;
            for (uint32_t p = 0u; p < frame.pass_count; ++p)
            {
                const GpuQueryProfiler::PassMetric &metric = frame.passes[p];
                uint32_t index = 0u;
                for (; index < pass_count; ++index)
                    if (hgl::strcmp(sums[index].name, metric.name.c_str()) == 0)
                        break;
                if (index == pass_count)
                {
                    if (pass_count >= GpuQueryProfiler::kMaxPassesPerFrame)
                        continue;
                    hgl::strcpy(sums[index].name, static_cast<int>(sizeof(sums[index].name)),
                                metric.name.c_str());
                    ++pass_count;
                }
                PassSum &sum = sums[index];
                if (metric.gpu_ms >= 0.0)
                {
                    sum.gpu_ms += metric.gpu_ms;
                    ++sum.samples;
                }
                if (metric.has_stats)
                {
                    sum.has_stats = true;
                    sum.fragments += metric.stats[GpuQueryProfiler::StatFragmentShaderInvocations];
                    sum.compute += metric.stats[GpuQueryProfiler::StatComputeShaderInvocations];
                    sum.task += metric.stats[GpuQueryProfiler::StatTaskShaderInvocations];
                    sum.mesh += metric.stats[GpuQueryProfiler::StatMeshShaderInvocations];
                }
            }
        }
        if (complete == 0u)
        {
            GLogWarning(u8"[CSSE][GPU] unavailable complete=0 history=%u partial=%u dropped=%u",
                        count, partial, dropped);
            return;
        }
        GLogInfo(u8"[CSSE][GPU] phase=%u pin=%d device=\"%s\" ts_period_ns=%.3f frames=%u complete=%u partial=%u dropped=%u total_gpu_ms=%.4f passes=%u",
                 applied_phase == UINT32_MAX ? 0u : applied_phase, phase_pin,
                 profiler ? profiler->GetDeviceName() : "?",
                 profiler ? profiler->GetTimestampPeriodNs() : 0.0,
                 sample, complete, partial, dropped, total_gpu_ms / static_cast<double>(complete),
                 pass_count);
        for (uint32_t i = 0u; i < pass_count; ++i)
        {
            const PassSum &sum = sums[i];
            const double ms = sum.samples ? sum.gpu_ms / static_cast<double>(complete) : -1.0;
            GLogInfo(u8"[CSSE][GPU] pass=%s gpu_ms=%.4f occurrences_per_frame=%.2f valid=%u fragments=%llu compute=%llu task=%llu mesh=%llu stats=%d",
                     sum.name, ms,
                     static_cast<double>(sum.samples) / static_cast<double>(complete),
                     sum.samples,
                     static_cast<unsigned long long>(sum.fragments / complete),
                     static_cast<unsigned long long>(sum.compute / complete),
                     static_cast<unsigned long long>(sum.task / complete),
                     static_cast<unsigned long long>(sum.mesh / complete),
                     sum.has_stats ? 1 : 0);
        }
#else
        (void)sample;
        GLogWarning(u8"[CSSE][GPU] unavailable: ULRE_ENABLE_PROFILING=OFF");
#endif
    }

    void LogResources(const char *tag)
    {
        auto *rtm = graphics ? graphics->GetRenderTargetManager() : nullptr;
        auto *tm = graphics ? graphics->GetTextureManager() : nullptr;
        uint32_t card_targets = 0u;
        uint32_t card_cascades = 0u;
        uint64_t card_bytes = 0u;
        if (shadow_system)
        {
            for (uint32_t c = 0u; c < hgl::scene::kMaxShadowCascades; ++c)
            {
                const scene::render::CardShadowLayerTargets *targets =
                    shadow_system->GetCardShadowLayerTargets(c);
                if (!targets || !targets->IsValid())
                    continue;
                ++card_cascades;
                for (uint32_t layer = 1u; layer <= 2u; ++layer)
                {
                    ++card_targets;
                    ::hgl::render::vulkan::Texture2D *owner = targets->GetOwnerTexture(layer);
                    ::hgl::render::vulkan::Texture2D *depth = targets->GetDepthTexture(layer);
                    if (owner && owner->GetMemory())
                        card_bytes += owner->GetMemory()->GetSize();
                    if (depth && depth->GetMemory())
                        card_bytes += depth->GetMemory()->GetSize();
                }
            }
        }
        GLogInfo(u8"[CSSE][RES] %s frame=%u rt_alive=%u rt_live=%u rt_retire_pending=%u rt_retire_req=%u tex_live_shares=%u tex_assets=%d card_cascades=%u card_targets=%u card_tex_bytes=%llu",
                 tag, example_frame_seen,
                 rtm ? rtm->GetAliveCount() : 0u,
                 rtm ? rtm->GetLiveIdentityCount() : 0u,
                 rtm ? rtm->PendingRenderTargetRetirementCount() : 0u,
                 rtm ? rtm->RetireRequestedCount() : 0u,
                 tm ? tm->GetTextureLiveShareCount() : 0u,
                 tm ? tm->GetTextureAssetCount() : 0,
                 card_cascades, card_targets,
                 static_cast<unsigned long long>(card_bytes));
    }

    void RequestPhaseReadback(const uint32_t phase, const uint32_t frame)
    {
        auto *sc_rt = dynamic_cast<SwapchainRenderTarget *>(GetActiveRenderTarget());
        if (!sc_rt)
        {
            GLogWarning(u8"[CSSE] active target is not swapchain; readback skipped");
            return;
        }
        const AnsiString prefix = phase_dump_prefix;
        sc_rt->SetInFrameReadbackHook([this, sc_rt, phase, frame, prefix]()
        {
            ValueArray<uint8_t> pixels;
            TextureReadbackInfo info;
            if (!ReadbackColorTarget(sc_rt, pixels, 0, &info) || pixels.IsEmpty())
            {
                GLogError(u8"[CSSE][READBACK] failed phase=%u", phase);
                failed = true;
                return;
            }
            double sum = 0.0;
            double center_sum = 0.0;
            uint32_t center_count = 0u;
            uint32_t distinct[256]{};
            uint32_t distinct_count = 0u;
            const uint32_t pixel_count = info.width * info.height;
            const uint32_t cx0 = info.width * 3u / 10u;
            const uint32_t cx1 = info.width * 7u / 10u;
            const uint32_t cy0 = info.height / 4u;
            const uint32_t cy1 = info.height * 7u / 10u;
            for (uint32_t y = 0u; y < info.height; ++y)
                for (uint32_t x = 0u; x < info.width; ++x)
                {
                    const uint8_t *p = pixels.GetData() + y * info.row_pitch + x * info.pixel_size;
                    const float luma = DecodeLuma(info, p);
                    sum += luma;
                    if (x >= cx0 && x < cx1 && y >= cy0 && y < cy1)
                    {
                        center_sum += luma;
                        ++center_count;
                    }
                }
            for (uint8_t b : pixels)
                if (!distinct[b])
                {
                    distinct[b] = 1u;
                    ++distinct_count;
                }
            hgl::hash::FNV1aHasher64 hasher;
            hasher.AppendBytes(pixels.GetData(), pixels.size());
            const uint64_t digest = hasher;
            GLogInfo(u8"[CSSE][READBACK] phase=%u frame=%u size=%ux%u format=%s mean_luma=%.4f center_luma=%.4f distinct=%u digest=%016llx",
                     phase, frame, info.width, info.height,
                     GetVulkanFormatName(info.format),
                     pixel_count ? sum / static_cast<double>(pixel_count) : 0.0,
                     center_count ? center_sum / static_cast<double>(center_count) : 0.0,
                     distinct_count, static_cast<unsigned long long>(digest));
            if (!prefix.IsEmpty())
            {
                const AnsiString path = prefix + "_p" + AnsiString::numberOf(phase)
                    + "_" + AnsiString::numberOf(info.width) + "x" + AnsiString::numberOf(info.height)
                    + "_" + AnsiString(GetVulkanFormatName(info.format)) + ".raw";
                if (hgl::filesystem::SaveMemoryToFile(hgl::ToOSString(path), pixels.GetData(), pixels.size())
                    != static_cast<hgl::int64>(pixels.size()))
                {
                    GLogWarning(u8"[CSSE] phase dump failed: %s", path.c_str());
                }
                else
                {
                    GLogInfo(u8"[CSSE][DUMP] saved %s (%u bytes)", path.c_str(),
                             static_cast<unsigned>(pixels.size()));
                }
            }
        });
    }

    bool Edge(const bool down, bool &previous)
    {
        const bool pressed = down && !previous;
        previous = down;
        return pressed;
    }

    void PollControls()
    {
        auto input = ecs_context ? ecs_context->GetSystem<InputSystem>() : nullptr;
        if (!input)
            return;
        bool changed = false;
        if (Edge(input->IsKeyDown(io::KeyboardButton::_1), prev_1))
        {
            ground_selection = ground_selection == CardShadowSelection::Inherit
                ? CardShadowSelection::SunFacingCard
                : (ground_selection == CardShadowSelection::SunFacingCard
                    ? CardShadowSelection::Disabled : CardShadowSelection::Inherit);
            changed = true;
        }
        if (Edge(input->IsKeyDown(io::KeyboardButton::_2), prev_2))
        {
            ground_exclude = !ground_exclude;
            changed = true;
        }
        if (Edge(input->IsKeyDown(io::KeyboardButton::_3), prev_3))
        {
            bill_selection = bill_selection == CardShadowSelection::Inherit
                ? CardShadowSelection::SunFacingCard
                : (bill_selection == CardShadowSelection::SunFacingCard
                    ? CardShadowSelection::Disabled : CardShadowSelection::Inherit);
            changed = true;
        }
        if (Edge(input->IsKeyDown(io::KeyboardButton::_4), prev_4))
        {
            bill_exclude = !bill_exclude;
            changed = true;
        }
        if (Edge(input->IsKeyDown(io::KeyboardButton::_5), prev_5))
        {
            high_sun = !high_sun;
            changed = true;
        }
        if (Edge(input->IsKeyDown(io::KeyboardButton::_6), prev_6))
        {
            ordinary_enabled = !ordinary_enabled;
            changed = true;
        }
        if (changed && ApplyState())
        {
            GLogInfo(u8"[CSSE] ground=%s exclude=%d billboard=%s exclude=%d sun=%s ordinary=%s",
                     SelectionName(ground_selection), ground_exclude ? 1 : 0,
                     SelectionName(bill_selection), bill_exclude ? 1 : 0,
                     high_sun ? "high" : "normal", ordinary_enabled ? "on" : "off");
        }
    }

public:
    CardShadowSelfExclusionApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "CSSE";
        cfg.selfcheck_frame = 12u;
        cfg.dump_frame = 12u;
        SetupExampleConfig(cfg);
    }

    bool OnInit() override
    {
        if (const char *v = getenv("CSSE_AUTO"))
            auto_demo = atoi(v) != 0;
        if (const char *v = getenv("CSSE_GPU"))
            gpu_sample = atoi(v) != 0;
        if (const char *v = getenv("CSSE_GPU_AT"))
        {
            const int at = atoi(v);
            if (at > 0)
                gpu_at = static_cast<uint32_t>(at);
        }
        if (const char *v = getenv("CSSE_GPU_SAMPLE"))
        {
            const int frames = atoi(v);
            if (frames > 0 && frames <= static_cast<int>(GpuQueryProfiler::kHistoryFrames))
                gpu_sample_frames = static_cast<uint32_t>(frames);
        }
        if (const char *v = getenv("CSSE_PHASE_PIN"))
        {
            phase_pin = atoi(v);
            if (phase_pin < 0 || phase_pin >= static_cast<int>(kPhaseCount))
                phase_pin = -1;
        }
        if (const char *v = getenv("CSSE_PHASE_DUMP"))
            phase_dump_prefix = v;
        SetClearColor(Color4f(0.055f, 0.075f, 0.11f, 1.0f));
        if (!InitScene())
        {
            GLogError(u8"[CSSE] init failed");
            return false;
        }
#if ULRE_ENABLE_PROFILING
        if (auto overlay = ecs_context->GetSystem<ProfOverlaySystem>())
            overlay->Disable();
#endif
        if (!auto_demo)
        {
            ground_selection = CardShadowSelection::Inherit;
            bill_selection = CardShadowSelection::Disabled;
            ApplyState();
        }
        GLogInfo(u8"[CSSE] ready: 1=ground selection 2=ground exclude 3=billboard selection 4=billboard exclude 5=high sun 6=ordinary");
        return true;
    }

    void OnPreTick(double delta_time) override
    {
        (void)delta_time;
        if (!auto_demo)
        {
            PollControls();
            return;
        }
        const uint32_t next_frame = example_frame_seen + 1u;
        const uint32_t computed = (next_frame <= 0u ? 0u : (next_frame - 1u) / kPhaseFrames);
        const uint32_t phase = phase_pin >= 0
            ? static_cast<uint32_t>(phase_pin)
            : (computed < kPhaseCount ? computed : (kPhaseCount - 1u));
        ApplyPhase(phase);
        if (next_frame >= kPhaseFrames && (next_frame % kPhaseFrames) == 0u)
            RequestPhaseReadback(phase, next_frame);
    }

    void OnTick(double delta_time) override
    {
        (void)delta_time;
        if (gpu_sample && !gpu_printed && example_frame_seen >= gpu_at)
        {
            gpu_printed = true;
            LogGpuSample(gpu_sample_frames);
        }
        if (example_frame_seen == 1u || (example_frame_seen % 6u) == 0u)
            LogResources("phase");
        if (example_frame_seen == 1u || (example_frame_seen % 12u) == 0u)
        {
            const uint32_t published = shadow_system ? shadow_system->GetCardShadowPartitionPublishedMask() : 0u;
            const uint32_t fallback = shadow_system ? shadow_system->GetCardShadowPartitionFallbackMask() : 0u;
            const uint32_t unavailable = shadow_system ? shadow_system->GetCardShadowPartitionUnavailableMask() : 0u;
            uint32_t receive_fact = 0u;
            if (ground_entity)
                if (const EntityGPU *row = ecs_context->EntityRenderState().EntityGPU().Row(
                        ground_entity->GetEntityID()))
                    receive_fact = row->shadow_receive;
            GLogInfo(u8"[CSSE] frame=%u partition published=%u fallback=%u unavailable=%u ground_exclude=%d receive=%u request=%d",
                     example_frame_seen, published, fallback, unavailable,
                     ground_proxy && ground_proxy->GetCardShadowProxy().exclude_self ? 1 : 0,
                     receive_fact,
                     ground_entity && GetShadowExcludeSelfRequest(ground_entity) ? 1 : 0);
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<CardShadowSelfExclusionApp>(
        OS_TEXT("Card Shadow Self Exclusion (public exclude_self finite-frame example)"),
        argc, argv, 1280, 720);
}

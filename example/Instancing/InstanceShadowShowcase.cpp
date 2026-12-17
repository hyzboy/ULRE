// InstanceShadowShowcase —— 实例遮罩阴影、静态缓存与可见性剔除综合示例。
//
// 场景内容：
//   · 地面接收 CSM 阴影；左到右依次是 Opaque、AlphaTest、Dither 三组静态立方体。
//   · 每种遮罩使用同一张运行时 Texture2DArray 的不同层：纯色、棋盘、溶解渐变、圆点。
//   · 前景散布 36 个尺寸递减的小立方体，用来观察颜色与阴影小物体剔除的独立阈值。
//   · 中央一个 Dynamic 实例持续移动/旋转，只进入动态级联，不应触发静态级联重建。
//   · 运行时直接改写数组层内容（T）会发布纹理内容修订号，静态阴影随即更新。
//
// 交互：
//   H — 开关 HISM（静态 BVH 层级加速）；关闭后使用线性可见性遍历
//   C — 开关颜色小物体剔除
//   S — 开关阴影小物体剔除（独立于颜色）
//   M — 切换 AlphaTest 批次覆盖模式：AlphaTest → Dither → Opaque
//   T — 改写棋盘遮罩层，观察阴影随纹理内容更新
//
// 环境变量（ExampleAppBase）：
//   ISS_FRAMES=N   有界运行 N 帧后正常退出
//   ISS_DUMP=...   定帧图像落盘（由示例基类处理）
//   ISS_HISM=0/1           初始 HISM 开关
//   ISS_COLORCULL=0/1      初始颜色小物体剔除
//   ISS_SHADOWCULL=0/1     初始阴影小物体剔除
//   ISS_ALPHA_MODE=0/1/2   0=Opaque 1=AlphaTest 2=Dither（用于有界回归）
//   ISS_AUTO=1             在固定帧自动演示 HISM/Coverage/纹理内容切换（配合 ISS_FRAMES 无交互运行）

#include<hgl/app/WorkManager.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/asset/TextureAsset.h>
#include<hgl/scene/asset/PrimitiveAsset.h>
#include<hgl/scene/asset/GeometryPreset.h>
#include<hgl/scene/geo/VertexDataManager.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/render/shadow/CascadedShadowController.h>
#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/core/render/ScenePipelineMode.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/ShadowProxy.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/vk/Device.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/color/Color.h>
#include<hgl/log/Log.h>
#include<hgl/type/ValueArray.h>
#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cmath>
#include<cstdlib>

#include "../Shared/ExampleAppBase.h"

using namespace hgl;
using namespace hgl::app;
using namespace hgl::graph;
using namespace hgl::vk;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    constexpr uint32_t kMaskSize = 64u;
    constexpr uint32_t kMaskLayers = 4u;
    constexpr uint32_t kDetailCount = 36u;
    constexpr uint32_t kShadowMapSize = 1024u;
    constexpr float kColorCullPixels = 18.0f;
    constexpr float kShadowCullPixels = 24.0f;
    constexpr char kGroundMaterialURI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/alpha_test_shadow";

    GeometryVertexFormat GroundVertexFormat()
    {
        return GeometryVertexFormat{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2F},
            {VertexSemantic::Normal,   VF_V3F},
        };
    }

    ssbo::InstanceTransformRow CubeRow(const float x, const float y, const float z,
                                       const float scale, const uint32_t layer)
    {
        ssbo::InstanceTransformRow row;
        row.position[0] = x;
        row.position[1] = y;
        row.position[2] = z;
        row.scale[0] = scale;
        row.scale[1] = scale;
        row.scale[2] = scale;
        row.texture_layer = layer;
        return row;
    }

    const char *CoverageName(const InstanceRenderPipeline::InstanceCoverageMode mode)
    {
        switch (mode)
        {
        case InstanceRenderPipeline::InstanceCoverageMode::AlphaTest: return "AlphaTest";
        case InstanceRenderPipeline::InstanceCoverageMode::Dither:    return "Dither";
        default:                                                     return "Opaque";
        }
    }
}

class InstanceShadowShowcaseApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_context = nullptr;
    InstanceRenderPipeline *pipeline = nullptr;
    LightSystem *light_system = nullptr;
    MainLightShadowSystem *shadow_system = nullptr;
    CameraComponent *main_camera = nullptr;

    VertexDataManager *vdm = nullptr;
    Geometry *ground_geometry = nullptr;
    PrimitiveAsset ground_primitive{};
    ::hgl::mtl::MaterialRecipe ground_recipe{};
    GlobalSSBOBinding material_accessor{};

    Texture2DArray *mask_array = nullptr;
    TextureHandle mask_handle{};

    uint32_t opaque_batch_index = UINT32_MAX;
    uint32_t alpha_batch_index = UINT32_MAX;
    uint32_t dither_batch_index = UINT32_MAX;
    uint32_t detail_batch_index = UINT32_MAX;
    uint32_t dynamic_batch_index = UINT32_MAX;
    InstanceBatch *dynamic_batch = nullptr;
    uint32_t view_cast_index = UINT32_MAX;
    uint32_t view_nocast_index = UINT32_MAX;
    uint32_t view_fixed_index = UINT32_MAX;
    bool view_shadow_mode = false;

    InstanceRenderPipeline::InstanceCoverageMode alpha_mode =
        InstanceRenderPipeline::InstanceCoverageMode::AlphaTest;
    bool color_cull_enabled = false;
    bool shadow_cull_enabled = false;
    bool checker_inverted = false;
    bool prev_h = false;
    bool prev_c = false;
    bool prev_s = false;
    bool prev_m = false;
    bool prev_t = false;
    bool auto_demo = false;
    double animation_time = 0.0;
    uint32_t stats_serial = 0u;

    bool InitSystems()
    {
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
            return false;

        Entity *camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        main_camera = ecs_context->GetOrCreateCamera(camera_entity);
        if (!main_camera)
            return false;
        main_camera->is_main_camera = true;
        main_camera->control_mode = view_shadow_mode ? CameraControlMode::Free
                                                     : CameraControlMode::LookAt;
        main_camera->position = math::Vector3f(0.0f, -7.5f, 5.5f);
        main_camera->target = math::Vector3f(0.0f, 0.0f, 1.2f);
        main_camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        main_camera->yaw = 90.0f;
        main_camera->pitch = -22.0f;
        main_camera->fov = 55.0f;
        main_camera->near_plane = 0.1f;
        main_camera->far_plane = 200.0f;
        main_camera->viewport_info = GetViewportInfo();
        main_camera->matrix_dirty = true;

        light_system->SetMainLightTime(10, 0, 0);

        CascadedShadowConfig cfg;
        cfg.cascade_count = 2u;
        cfg.split_distances[0] = 20.0f;
        cfg.split_distances[1] = 40.0f;
        cfg.max_distance = 40.0f;
        cfg.use_custom_splits = true;
        cfg.c0_dynamic_overlay = true;
        cfg.shadow_map_size = static_cast<float>(kShadowMapSize);
        cfg.caster_depth_margin = 30.0f;
        cfg.bias_world = -0.10f;
        cfg.normal_offset_world = 0.0f;
        cfg.pcf_radius = 1.0f;
        cfg.darkness = 0.15f;
        return shadow_system->EnableMainLightShadow(cfg, kShadowMapSize);
    }

    bool InitGround()
    {
        auto *geometry_manager = GetManager<GeometryManager>();
        if (!geometry_manager)
            return false;
        vdm = geometry_manager->CreateVertexDataManager(GroundVertexFormat());
        if (!vdm || !vdm->Init(HGL_SIZE_1MB * 2u, HGL_SIZE_1MB * 2u, IndexType::U32))
            return false;

        const ::hgl::mtl::MaterialRecipe *loaded =
            GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Shadow/AlphaTestShadow.Ground");
        if (!loaded || !GetMaterialDataBinding(kGroundMaterialURI, 0u, material_accessor))
            return false;
        ground_recipe = *loaded;
        ground_recipe.material_ssbo_binding = material_accessor;
        if (!ground_recipe.material_ssbo_binding.IsValid())
            return false;

        GeometryCreater creator(vdm);
        SharedCreaterScope scope(GetGeometryAssetRegistry(), &creator);
        ground_geometry = GetGeometry("geo:builtin:plane_square");
        if (!ground_geometry)
            return false;

        ground_primitive = PrimitiveAsset(ground_geometry, &ground_recipe, PrimitiveType::Triangles);
        if (!ground_primitive.IsValid())
            return false;

        Entity *ground = ecs_context->CreateEntity<Entity>("Ground");
        if (!ground)
            return false;
        auto tf = ecs_context->Spatial().GetTransform(
            ecs_context->Spatial().CreateTransform(ground->GetEntityID(), Mobility::Static));
        tf.SetLocalPosition(glm::vec3(0.0f));
        tf.SetLocalScale(glm::vec3(40.0f));

        auto *shadow_proxy = ground->AddComponent<ShadowProxy>();
        shadow_proxy->SetCastShadow(false);

        auto *geometry_data = ecs_context->GetOrCreateGeometryData(ground);
        ecs_context->GetOrCreateGeometryData(geometry_data->GetOwnerID())
            ->SetPrimitiveAsset(&ground_primitive);
        ecs_context->RenderData().GetOrCreateMaterialData(ground)->SetDataResource(material_accessor);
        return true;
    }

    bool UploadMaskLayer(const uint32_t layer)
    {
        auto *tex_manager = GetGraphicsContext() ? GetGraphicsContext()->GetTextureManager() : nullptr;
        if (!tex_manager || !mask_array || layer >= kMaskLayers)
            return false;

        ValueArray<uint8_t> pixels;
        for (uint32_t y = 0u; y < kMaskSize; ++y)
        {
            for (uint32_t x = 0u; x < kMaskSize; ++x)
            {
                uint32_t alpha = 255u;
                uint8_t r = 255u;
                uint8_t g = 255u;
                uint8_t b = 255u;

                if (layer == 1u)
                {
                    const uint32_t cell = (x / 8u + y / 8u + (checker_inverted ? 1u : 0u)) & 1u;
                    alpha = cell == 0u ? 255u : 0u;
                    r = 148u; g = 224u; b = 255u;
                }
                else if (layer == 2u)
                {
                    alpha = (x * 255u) / (kMaskSize - 1u);
                    r = 255u; g = 186u; b = 96u;
                }
                else if (layer == 3u)
                {
                    const int dx = static_cast<int>(x % 16u) - 7;
                    const int dy = static_cast<int>(y % 16u) - 7;
                    alpha = (dx * dx + dy * dy) <= 28 ? 255u : 0u;
                    r = 255u; g = 122u; b = 106u;
                }
                else
                {
                    r = 255u; g = 235u; b = 204u;
                }

                const uint8_t pixel[4] = { r, g, b, static_cast<uint8_t>(alpha) };
                pixels.Add(pixel, 4);
            }
        }

        vk::Buffer *upload = GetDevice()->CreateSSBO(
            AnsiString("ISSMaskUpload"), static_cast<VkDeviceSize>(pixels.GetCount()),
            pixels.GetData(), vk::BufferAllocPolicy::Auto, vk::SharingMode::Exclusive,
            vk::BufferUpdateClass::Default);
        if (!upload)
            return false;

        RectScope2ui scope;
        scope.Width = kMaskSize;
        scope.Height = kMaskSize;
        const bool changed = tex_manager->ChangeTexture2DArray(mask_array, upload, scope, layer, 1u);
        vk::BufferLifecycleAccess::Destroy(upload);
        return changed;
    }

    bool InitMaskTexture()
    {
        auto *tex_manager = GetGraphicsContext() ? GetGraphicsContext()->GetTextureManager() : nullptr;
        if (!tex_manager)
            return false;

        mask_array = tex_manager->CreateTexture2DArray("InstanceShadowShowcase.MaskArray",
                                                        kMaskSize, kMaskSize, kMaskLayers,
                                                        PF_RGBA8UN, 1u);
        if (!mask_array)
            return false;

        for (uint32_t layer = 0u; layer < kMaskLayers; ++layer)
        {
            if (!UploadMaskLayer(layer))
            {
                GLogError(u8"[ISS] 运行时数组第 %u 层上传失败", layer);
                return false;
            }
        }

        mask_handle = tex_manager->WrapTextureAsset(mask_array);
        return mask_handle.IsValid();
    }

    uint32_t CreateTexturedCubeBatch(const char *name,
                                     const ssbo::InstanceBatchMobility mobility,
                                     const uint32_t capacity,
                                     const InstanceRenderPipeline::InstanceCoverageMode coverage)
    {
        ssbo::InstanceTransformBatchConfig config;
        config.orientation = ssbo::InstanceOrientationMode::World;
        config.size = ssbo::InstanceSizeMode::World;
        config.mobility = mobility;
        const uint32_t index = pipeline->CreateBatch(config, capacity, name, true,
                                                     InstancePrimitiveType::Cube);
        if (index == UINT32_MAX || !pipeline->SetBatchTextureArray(index, mask_handle))
            return UINT32_MAX;
        if (coverage != InstanceRenderPipeline::InstanceCoverageMode::Opaque
         && !pipeline->SetBatchCoverage(index, coverage))
            return UINT32_MAX;
        return index;
    }

    bool InitViewShadowBatches()
    {
        const auto make_batch = [&](const char *name, const ssbo::InstanceOrientationMode orientation,
                                    const ssbo::InstanceSizeMode size, const InstancePrimitiveType primitive,
                                    const ssbo::InstanceTransformRow &row) -> uint32_t
        {
            ssbo::InstanceTransformBatchConfig config;
            config.orientation = orientation;
            config.size = size;
            config.mobility = ssbo::InstanceBatchMobility::Static;
            const uint32_t index = pipeline->CreateBatch(config, 1u, name, true, primitive);
            InstanceBatch *batch = pipeline->GetBatch(index);
            if (index == UINT32_MAX || !batch || !pipeline->SetBatchTextureArray(index, mask_handle)
             || batch->AddInstance(row) == InstanceBatch::InvalidInstanceIndex)
                return UINT32_MAX;
            return index;
        };

        ssbo::InstanceTransformRow cast_row;
        cast_row.position[0] = -2.3f;
        cast_row.position[1] = 0.2f;
        cast_row.position[2] = 1.35f;
        cast_row.scale[0] = 0.95f;
        cast_row.scale[1] = 0.42f;
        cast_row.scale[2] = 0.85f;
        cast_row.texture_layer = 0u;
        view_cast_index = make_batch("View.World.FaceCamera.Cast",
            ssbo::InstanceOrientationMode::FaceCameraLocalY, ssbo::InstanceSizeMode::World,
            InstancePrimitiveType::Cube, cast_row);
        if (view_cast_index == UINT32_MAX || !pipeline->SetBatchCastShadow(view_cast_index, true))
            return false;

        ssbo::InstanceTransformRow nocast_row = cast_row;
        nocast_row.position[0] = 0.0f;
        nocast_row.texture_layer = 2u;
        view_nocast_index = make_batch("View.World.FaceCamera.NoCast",
            ssbo::InstanceOrientationMode::FaceCameraLocalY, ssbo::InstanceSizeMode::World,
            InstancePrimitiveType::Cube, nocast_row);
        if (view_nocast_index == UINT32_MAX
         || !pipeline->SetBatchCastShadow(view_nocast_index, false))
            return false;

        ssbo::InstanceTransformRow fixed_row;
        fixed_row.position[0] = 2.35f;
        fixed_row.position[1] = 0.0f;
        fixed_row.position[2] = 1.35f;
        fixed_row.scale[0] = fixed_row.scale[1] = fixed_row.scale[2] = 1.0f;
        fixed_row.pixel_size[0] = 104.0f;
        fixed_row.pixel_size[1] = 78.0f;
        fixed_row.texture_layer = 0u;
        view_fixed_index = make_batch("View.Fixed.FaceCamera.NoCast",
            ssbo::InstanceOrientationMode::FaceCameraLocalY, ssbo::InstanceSizeMode::FixedPixelSize,
            InstancePrimitiveType::Circle, fixed_row);
        if (view_fixed_index == UINT32_MAX)
            return false;
        const bool fixed_cast_rejected = !pipeline->SetBatchCastShadow(view_fixed_index, true);
        GLogInfo(u8"[ISS][VIEW] World FaceCamera cast=%s, World FaceCamera cast-disabled, FixedPixelSize cast-rejected=%s",
                 pipeline->GetBatchCastShadow(view_cast_index) ? "on" : "off",
                 fixed_cast_rejected ? "yes" : "NO");
        return fixed_cast_rejected && pipeline->GetBatchCastShadow(view_cast_index)
            && !pipeline->GetBatchCastShadow(view_nocast_index);
    }

    bool InitBatches()
    {
        if (view_shadow_mode)
            return InitViewShadowBatches();

        opaque_batch_index = CreateTexturedCubeBatch("ISS.Opaque", ssbo::InstanceBatchMobility::Static, 2u,
                                                     InstanceRenderPipeline::InstanceCoverageMode::Opaque);
        alpha_batch_index = CreateTexturedCubeBatch("ISS.AlphaTest", ssbo::InstanceBatchMobility::Static, 3u,
                                                    alpha_mode);
        dither_batch_index = CreateTexturedCubeBatch("ISS.Dither", ssbo::InstanceBatchMobility::Static, 2u,
                                                     InstanceRenderPipeline::InstanceCoverageMode::Dither);
        detail_batch_index = CreateTexturedCubeBatch("ISS.MicroDetails", ssbo::InstanceBatchMobility::Static,
                                                     kDetailCount, InstanceRenderPipeline::InstanceCoverageMode::Opaque);
        dynamic_batch_index = CreateTexturedCubeBatch("ISS.Dynamic", ssbo::InstanceBatchMobility::Dynamic, 1u,
                                                      InstanceRenderPipeline::InstanceCoverageMode::Dither);
        if (opaque_batch_index == UINT32_MAX || alpha_batch_index == UINT32_MAX
         || dither_batch_index == UINT32_MAX || detail_batch_index == UINT32_MAX
         || dynamic_batch_index == UINT32_MAX)
            return false;

        InstanceBatch *opaque = pipeline->GetBatch(opaque_batch_index);
        InstanceBatch *alpha = pipeline->GetBatch(alpha_batch_index);
        InstanceBatch *dither = pipeline->GetBatch(dither_batch_index);
        InstanceBatch *details = pipeline->GetBatch(detail_batch_index);
        dynamic_batch = pipeline->GetBatch(dynamic_batch_index);
        if (!opaque || !alpha || !dither || !details || !dynamic_batch)
            return false;

        opaque->AddInstance(CubeRow(-5.0f,  0.2f, 1.55f, 0.75f, 0u));
        opaque->AddInstance(CubeRow(-3.4f, -0.2f, 1.55f, 0.75f, 0u));

        alpha->AddInstance(CubeRow(-1.9f,  0.1f, 1.85f, 0.85f, 1u));
        alpha->AddInstance(CubeRow(-0.3f, -0.4f, 1.70f, 0.80f, 3u));
        alpha->AddInstance(CubeRow( 1.3f,  0.25f, 1.85f, 0.85f, 1u));

        dither->AddInstance(CubeRow(3.0f, -0.1f, 1.55f, 0.75f, 2u));
        dither->AddInstance(CubeRow(4.6f,  0.2f, 1.55f, 0.75f, 2u));

        for (uint32_t i = 0u; i < kDetailCount; ++i)
        {
            const uint32_t col = i % 18u;
            const float x = -5.4f + static_cast<float>(col) * 0.63f;
            const float y = -2.1f - static_cast<float>((i / 18u) & 1u) * 0.75f;
            const float z = 0.70f + static_cast<float>((i * 7u) % 11u) * 0.08f;
            const float scale = 0.055f + static_cast<float>(i % 7u) * 0.026f;
            if (details->AddInstance(CubeRow(x, y, z, scale, 0u)) == InstanceBatch::InvalidInstanceIndex)
                return false;
        }

        if (dynamic_batch->AddInstance(CubeRow(0.0f, 0.4f, 4.2f, 0.55f, 2u))
            == InstanceBatch::InvalidInstanceIndex)
            return false;

        ApplyCullingConfig();
        return true;
    }

    void ApplyCullingConfig()
    {
        InstanceRenderPipeline::SmallObjectCullingConfig config;
        config.color_enabled = color_cull_enabled;
        config.color_min_projected_pixels = kColorCullPixels;
        config.shadow_enabled = shadow_cull_enabled;
        config.shadow_min_shadow_pixels = kShadowCullPixels;
        if (!pipeline->SetSmallObjectCulling(config))
        {
            GLogError(u8"[ISS] 小物体剔除配置被拒绝");
            return;
        }
        pipeline->ResetCullingStats();
        ++stats_serial;
        GLogInfo(u8"[ISS] HISM=%s colorCull=%s(%.1fpx) shadowCull=%s(%.1fpx)",
                 pipeline->IsHISMEnabled() ? "on" : "off",
                 color_cull_enabled ? "on" : "off", kColorCullPixels,
                 shadow_cull_enabled ? "on" : "off", kShadowCullPixels);
    }

    void AnimateDynamic(const double delta_time)
    {
        if (!dynamic_batch)
            return;
        animation_time += delta_time;
        if (dynamic_batch->GetInstanceCount() == 0u)
            return;

        const float t = static_cast<float>(animation_time);
        ssbo::InstanceTransformRow row = *dynamic_batch->GetInstance(0);
        row.position[0] = -0.2f + std::cos(t * 0.9f) * 2.5f;
        row.position[1] = 0.5f + std::sin(t * 0.9f) * 0.65f;
        row.position[2] = 4.25f + std::sin(t * 1.8f) * 0.30f;
        const glm::quat rotation = glm::angleAxis(t * 0.8f, glm::vec3(0.3f, 0.4f, 1.0f));
        row.rotation[0] = rotation.x;
        row.rotation[1] = rotation.y;
        row.rotation[2] = rotation.z;
        row.rotation[3] = rotation.w;
        dynamic_batch->SetInstance(0u, row);
    }

    bool Edge(const bool down, bool &previous)
    {
        const bool pressed = down && !previous;
        previous = down;
        return pressed;
    }

    void PollControls()
    {
        auto input = ecs_context->GetSystem<InputSystem>();
        if (!input)
            return;

        if (Edge(input->IsKeyDown(io::KeyboardButton::H), prev_h))
        {
            pipeline->SetHISMEnabled(!pipeline->IsHISMEnabled());
            pipeline->ResetCullingStats();
            GLogInfo(u8"[ISS] HISM=%s", pipeline->IsHISMEnabled() ? "on" : "off");
        }
        if (Edge(input->IsKeyDown(io::KeyboardButton::C), prev_c))
        {
            color_cull_enabled = !color_cull_enabled;
            ApplyCullingConfig();
        }
        if (Edge(input->IsKeyDown(io::KeyboardButton::S), prev_s))
        {
            shadow_cull_enabled = !shadow_cull_enabled;
            ApplyCullingConfig();
        }
        if (Edge(input->IsKeyDown(io::KeyboardButton::M), prev_m))
        {
            alpha_mode = alpha_mode == InstanceRenderPipeline::InstanceCoverageMode::AlphaTest
                ? InstanceRenderPipeline::InstanceCoverageMode::Dither
                : (alpha_mode == InstanceRenderPipeline::InstanceCoverageMode::Dither
                    ? InstanceRenderPipeline::InstanceCoverageMode::Opaque
                    : InstanceRenderPipeline::InstanceCoverageMode::AlphaTest);
            if (pipeline->SetBatchCoverage(alpha_batch_index, alpha_mode))
                GLogInfo(u8"[ISS] AlphaTest 批次覆盖模式 = %s", CoverageName(alpha_mode));
        }
        if (Edge(input->IsKeyDown(io::KeyboardButton::T), prev_t))
        {
            checker_inverted = !checker_inverted;
            const bool uploaded = UploadMaskLayer(1u);
            GLogInfo(u8"[ISS] 棋盘遮罩层改写%s checker_inverted=%d",
                     uploaded ? u8"成功" : u8"失败", checker_inverted ? 1 : 0);
        }
    }

public:
    InstanceShadowShowcaseApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "ISS";
        cfg.selfcheck_frame = 10u;
        cfg.dump_frame = 10u;
        SetupExampleConfig(cfg);
    }

    void ParseShowcaseEnv()
    {
        if (const char *value = getenv("ISS_HISM"))
            pipeline->SetHISMEnabled(atoi(value) != 0);
        if (const char *value = getenv("ISS_COLORCULL"))
            color_cull_enabled = atoi(value) != 0;
        if (const char *value = getenv("ISS_SHADOWCULL"))
            shadow_cull_enabled = atoi(value) != 0;
        if (const char *value = getenv("ISS_AUTO"))
            auto_demo = atoi(value) != 0;
        if (const char *value = getenv("ISS_ALPHA_MODE"))
        {
            const int requested = atoi(value);
            alpha_mode = requested == 0 ? InstanceRenderPipeline::InstanceCoverageMode::Opaque
                       : (requested == 2 ? InstanceRenderPipeline::InstanceCoverageMode::Dither
                                         : InstanceRenderPipeline::InstanceCoverageMode::AlphaTest);
        }
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.055f, 0.075f, 0.11f, 1.0f));
        ecs_context = GetECSContext();
        if (!ecs_context)
            return false;

        if (const char *value = getenv("ISS_VIEWSHADOW"))
            view_shadow_mode = atoi(value) != 0;

        if (!InitSystems())
            return false;
        ParseShowcaseEnv();
        if (!InitGround() || !InitMaskTexture() || !InitBatches())
        {
            GLogError(u8"[ISS] 初始化失败");
            return false;
        }

        if (view_shadow_mode)
        {
            GLogInfo(u8"[ISS][VIEW] 专用场景：左侧世界尺寸 FaceCamera 投影，中间显式关闭投影，右侧 FixedPixelSize 永不投影；固定主光并绕场景移动参考相机");
        }
        else
        {
            GLogInfo(u8"[ISS] 已启动：H=HISM C=颜色剔除 S=阴影剔除 M=覆盖模式 T=改写棋盘遮罩");
        }
        return true;
    }

    void RunAutoDemo()
    {
        if (!auto_demo || !pipeline)
            return;
        switch (example_frame_seen)
        {
        case 3u:
            pipeline->SetHISMEnabled(false);
            GLogInfo(u8"[ISS][AUTO] HISM=off (linear traversal)");
            break;
        case 5u:
            pipeline->SetHISMEnabled(true);
            GLogInfo(u8"[ISS][AUTO] HISM=on (static BVH)");
            break;
        case 7u:
            checker_inverted = !checker_inverted;
            GLogInfo(u8"[ISS][AUTO] rewrite checker texture layer: %s",
                     UploadMaskLayer(1u) ? u8"ok" : u8"failed");
            break;
        case 9u:
            if (pipeline->SetBatchCoverage(alpha_batch_index,
                    InstanceRenderPipeline::InstanceCoverageMode::Dither))
                GLogInfo(u8"[ISS][AUTO] alpha batch coverage = Dither");
            break;
        case 11u:
            if (pipeline->SetBatchCoverage(alpha_batch_index,
                    InstanceRenderPipeline::InstanceCoverageMode::AlphaTest))
                GLogInfo(u8"[ISS][AUTO] alpha batch coverage = AlphaTest");
            break;
        default:
            break;
        }
    }

    void OnPreTick(double delta_time) override
    {
        if (view_shadow_mode)
        {
            if (main_camera)
            {
                const float theta = static_cast<float>(example_frame_seen) * 0.035f;
                const math::Vector3f target(0.0f, 0.0f, 1.0f);
                main_camera->position = math::Vector3f(sinf(theta) * 7.5f,
                                                       -cosf(theta) * 7.5f, 5.5f);
                const math::Vector3f direction = glm::normalize(target - main_camera->position);
                main_camera->target = target;
                main_camera->yaw = glm::degrees(atan2f(direction.y, direction.x));
                main_camera->pitch = glm::degrees(asinf(direction.z));
                main_camera->matrix_dirty = true;
            }
            return;
        }
        PollControls();
        RunAutoDemo();
        AnimateDynamic(delta_time);
    }

    void OnTick(double delta_time) override
    {
        (void)delta_time;
        if (pipeline && example_frame_seen % 120u == 0u)
        {
            const auto &stats = pipeline->GetCullingStats();
            GLogInfo(u8"[ISS] frame=%u serialize=%u shadow_passes=%llu nodes=%llu leaf_tests=%llu "
                     u8"linear_tests=%llu culled=%llu submitted=%llu builds=%llu rebuilds=%llu fallbacks=%llu",
                     example_frame_seen, stats_serial,
                     static_cast<unsigned long long>(stats.shadow_passes),
                     static_cast<unsigned long long>(stats.nodes_visited),
                     static_cast<unsigned long long>(stats.leaf_instance_tests),
                     static_cast<unsigned long long>(stats.linear_instance_tests),
                     static_cast<unsigned long long>(stats.instances_culled),
                     static_cast<unsigned long long>(stats.instances_submitted),
                     static_cast<unsigned long long>(stats.hierarchy_builds),
                     static_cast<unsigned long long>(stats.hierarchy_rebuilds),
                     static_cast<unsigned long long>(stats.hierarchy_fallbacks));
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<InstanceShadowShowcaseApp>(
        OS_TEXT("Instance Shadow Showcase (masks / HISM / culling / cache revisions)"),
        argc, argv, 1280, 720);
}

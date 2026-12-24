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
//   ISS_VIEWSHADOW=1       世界尺寸 FaceCamera 本体投影专用演示（与 ISS_PARTICLES 互斥）
//   ISS_PARTICLES=1        80 个静态批量粒子的参考视图阴影演示（与 ISS_VIEWSHADOW 互斥）

#include<hgl/app/WorkManager.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/vulkan/assets/TextureAsset.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/assets/GeometryPreset.h>
#include<hgl/scene/geo/GeometryBufferPool.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/render/shadow/CascadedShadowController.h>
#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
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
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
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
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    constexpr uint32_t kMaskSize = 64u;
    constexpr uint32_t kMaskLayers = 5u;
    constexpr uint32_t kDetailCount = 36u;
    constexpr uint32_t kParticleCount = 80u;
    constexpr uint32_t kParticleBatchSize = 16u;
    constexpr uint32_t kParticleBatchCount = 5u;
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

    float ParticleRandom01(uint32_t &state)
    {
        state = state * 1664525u + 1013904223u;
        return static_cast<float>(state >> 8) * (1.0f / 16777216.0f);
    }

    struct ParticleGroupSpec
    {
        const char *name;
        ssbo::InstanceOrientationMode orientation;
        ssbo::InstanceSizeMode size;
        InstancePrimitiveType primitive;
        InstanceRenderPipeline::InstanceCoverageMode coverage;
        uint32_t seed;
        uint32_t layer_primary;
        uint32_t layer_alternate;
        float center[3];
        float extent[3];
        float world_scale_min;
        float world_scale_max;
        float pixel_min;
        float pixel_max;
        bool cast_shadow;
    };
}

class InstanceShadowShowcaseApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_context = nullptr;
    InstanceRenderPipeline *pipeline = nullptr;
    LightSystem *light_system = nullptr;
    MainLightShadowSystem *shadow_system = nullptr;
    CameraComponent *main_camera = nullptr;

    GeometryBufferPool *pool = nullptr;
    Geometry *ground_geometry = nullptr;
    PrimitiveAsset ground_primitive{};
    ::hgl::mtl::MaterialRecipe ground_recipe{};
    GlobalSSBOBinding material_accessor{};

    Texture2DArray *mask_array = nullptr;
    TextureHandle mask_handle{};

    InstanceBatchComponent *opaque_batch = nullptr;
    InstanceBatchComponent *alpha_batch = nullptr;
    InstanceBatchComponent *dither_batch = nullptr;
    InstanceBatchComponent *detail_batch = nullptr;
    InstanceBatchComponent *dynamic_batch = nullptr;
    InstanceBatchComponent *view_cast_batch = nullptr;
    InstanceBatchComponent *view_nocast_batch = nullptr;
    InstanceBatchComponent *view_fixed_batch = nullptr;
    InstanceBatchComponent *particle_batches[kParticleBatchCount] = { nullptr, nullptr, nullptr, nullptr, nullptr };
    bool view_qualification_checked = false;
    bool view_shadow_mode = false;
    bool particle_mode = false;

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
        main_camera->control_mode = (view_shadow_mode || particle_mode) ? CameraControlMode::Free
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
        pool = geometry_manager->CreateGeometryBufferPool(GroundVertexFormat());
        if (!pool || !pool->Init(HGL_SIZE_1MB * 2u, HGL_SIZE_1MB * 2u, IndexType::U32))
            return false;

        const ::hgl::mtl::MaterialRecipe *loaded =
            GetRecipe("rcp:pack(res):asset/recipe/Examples/Shadow/AlphaTestShadow.Ground");
        if (!loaded || !GetMaterialDataBinding(kGroundMaterialURI, 0u, material_accessor))
            return false;
        ground_recipe = *loaded;
        if (!(material_accessor).IsValid())
            return false;

        GeometryCreater creator(pool);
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

    bool BuildMaskLayerPixels(const uint32_t layer, ValueArray<uint8_t> &pixels) const
    {
        if (layer >= kMaskLayers)
            return false;
        pixels.Clear();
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
                else if (layer == 4u)
                {
                    const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(kMaskSize) * 2.0f - 1.0f;
                    const float v = (static_cast<float>(y) + 0.5f) / static_cast<float>(kMaskSize) * 2.0f - 1.0f;
                    const float radius = std::sqrt(u * u + v * v);
                    const float falloff = radius < 0.95f ? 1.0f - radius / 0.95f : 0.0f;
                    alpha = static_cast<uint8_t>(falloff * 170.0f);
                    r = 142u; g = 104u; b = 255u;
                }
                else
                {
                    r = 255u; g = 235u; b = 204u;
                }

                const uint8_t pixel[4] = { r, g, b, static_cast<uint8_t>(alpha) };
                pixels.Add(pixel, 4);
            }
        }
        return true;
    }

    bool CommitProgramArrayUpload(TextureManager *tex_manager, const uint64_t upload_id)
    {
        if (!tex_manager || upload_id == 0u)
            return false;
        const char *reason = nullptr;
        if (tex_manager->SubmitTextureCandidateUpload(upload_id, &reason)
            != TextureCandidateSubmitOutcome::Submitted)
            return false;
        if (!tex_manager->WaitTextureQueue())
            return false;
        const TextureCandidateState state = tex_manager->PollTextureCandidateUpload(upload_id);
        if (state != TextureCandidateState::Published)
            return false;
        return tex_manager->ReleaseTextureCandidateUpload(upload_id);
    }

    bool UploadMaskLayer(const uint32_t layer)
    {
        auto *tex_manager = GetGraphicsContext() ? GetGraphicsContext()->GetTextureManager() : nullptr;
        if (!tex_manager || !mask_array)
            return false;

        ValueArray<uint8_t> pixels;
        if (!BuildMaskLayerPixels(layer, pixels))
            return false;
        ProgramTextureArrayInfo info{};
        if (!tex_manager->GetProgramTextureArrayInfo(mask_array, info))
            return false;
        ProgramTextureArrayWrite write{};
        write.layer = layer;
        write.mip = 0u;
        write.data = pixels.GetData();
        write.size = static_cast<uint64_t>(pixels.GetCount());
        const char *reason = nullptr;
        const uint64_t upload_id = tex_manager->BeginProgramTextureArrayUpdate(
            mask_array, info.revision, &write, 1u, &reason);
        if (upload_id == 0u)
        {
            GLogError(u8"[ISS] 遮罩层候选准备失败：%s", reason ? reason : "unknown");
            return false;
        }
        return CommitProgramArrayUpload(tex_manager, upload_id);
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

        ValueArray<uint8_t> snapshot;
        ValueArray<uint8_t> layer_pixels;
        for (uint32_t layer = 0u; layer < kMaskLayers; ++layer)
        {
            if (!BuildMaskLayerPixels(layer, layer_pixels))
                return false;
            snapshot.Add(layer_pixels.GetData(), static_cast<int>(layer_pixels.GetCount()));
        }
        const char *reason = nullptr;
        if (!tex_manager->RegisterProgramTextureArray(mask_array, snapshot.GetData(),
                                                      static_cast<uint64_t>(snapshot.GetCount()), &reason))
        {
            GLogError(u8"[ISS] 程序纹理数组登记失败：%s", reason ? reason : "unknown");
            return false;
        }
        const uint64_t upload_id = tex_manager->BeginProgramTextureArrayInitialUpload(
            mask_array, 0u, &reason);
        if (!CommitProgramArrayUpload(tex_manager, upload_id))
        {
            GLogError(u8"[ISS] 初始整图候选上传失败：%s", reason ? reason : "unknown");
            return false;
        }

        mask_handle = tex_manager->WrapTextureAsset(mask_array);
        return mask_handle.IsValid();
    }

    InstanceBatchComponent *CreateBatchComponent(const char *name,
                                                 const ssbo::InstanceOrientationMode orientation,
                                                 const ssbo::InstanceSizeMode size,
                                                 const ssbo::InstanceBatchMobility mobility,
                                                 const InstancePrimitiveType primitive,
                                                 const uint32_t capacity,
                                                 const InstanceBatchCoverage coverage,
                                                 const bool cast_shadow,
                                                 const bool receive_shadow)
    {
        Entity *entity = ecs_context->CreateEntity<Entity>(name);
        if (!entity)
            return nullptr;
        const TransformAccessor transform = ecs_context->Spatial().GetTransform(
            ecs_context->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
        if (transform.IsValid())
            transform.SetLocalTRS(glm::vec3(0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));
        InstanceBatchComponent *component = entity->AddComponent<InstanceBatchComponent>();
        if (!component)
            return nullptr;
        component->primitive = primitive == InstancePrimitiveType::Circle
            ? InstanceBatchPrimitive::Circle
            : (primitive == InstancePrimitiveType::Cube ? InstanceBatchPrimitive::Cube : InstanceBatchPrimitive::Square);
        component->coverage = coverage;
        component->config.orientation = orientation;
        component->config.size = size;
        component->config.mobility = mobility;
        component->capacity = capacity;
        component->texture_handle = mask_handle;
        component->cast_shadow = cast_shadow;
        component->receive_shadow = receive_shadow;
        component->enabled = true;
        return component;
    }

    InstanceBatchComponent *CreateTexturedCubeBatch(const char *name,
                                                    const ssbo::InstanceBatchMobility mobility,
                                                    const uint32_t capacity,
                                                    const InstanceRenderPipeline::InstanceCoverageMode coverage)
    {
        const InstanceBatchCoverage mapped = coverage == InstanceRenderPipeline::InstanceCoverageMode::AlphaTest
            ? InstanceBatchCoverage::AlphaTest
            : (coverage == InstanceRenderPipeline::InstanceCoverageMode::Dither
                ? InstanceBatchCoverage::Dither
                : (coverage == InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend
                    ? InstanceBatchCoverage::AlphaBlend : InstanceBatchCoverage::Opaque));
        return CreateBatchComponent(name, ssbo::InstanceOrientationMode::World, ssbo::InstanceSizeMode::World,
                                    mobility, InstancePrimitiveType::Cube, capacity, mapped, false, false);
    }

    bool InitViewShadowBatches()
    {
        const auto make_batch = [&](const char *name, const ssbo::InstanceOrientationMode orientation,
                                    const ssbo::InstanceSizeMode size, const InstancePrimitiveType primitive,
                                    const ssbo::InstanceTransformRow &row, const bool cast_shadow) -> InstanceBatchComponent *
        {
            InstanceBatchComponent *component = CreateBatchComponent(
                name, orientation, size, ssbo::InstanceBatchMobility::Static,
                primitive, 1u, InstanceBatchCoverage::Opaque, cast_shadow, false);
            if (!component)
                return nullptr;
            component->SetRows(&row, 1u);
            return component;
        };

        ssbo::InstanceTransformRow cast_row;
        cast_row.position[0] = -2.3f;
        cast_row.position[1] = 0.2f;
        cast_row.position[2] = 1.35f;
        cast_row.scale[0] = 0.95f;
        cast_row.scale[1] = 0.42f;
        cast_row.scale[2] = 0.85f;
        cast_row.texture_layer = 0u;
        view_cast_batch = make_batch("View.World.FaceCamera.Cast",
            ssbo::InstanceOrientationMode::FaceCameraLocalY, ssbo::InstanceSizeMode::World,
            InstancePrimitiveType::Cube, cast_row, true);
        if (!view_cast_batch)
            return false;

        ssbo::InstanceTransformRow nocast_row = cast_row;
        nocast_row.position[0] = 0.0f;
        nocast_row.texture_layer = 2u;
        view_nocast_batch = make_batch("View.World.FaceCamera.NoCast",
            ssbo::InstanceOrientationMode::FaceCameraLocalY, ssbo::InstanceSizeMode::World,
            InstancePrimitiveType::Cube, nocast_row, false);
        if (!view_nocast_batch)
            return false;

        ssbo::InstanceTransformRow fixed_row;
        fixed_row.position[0] = 2.35f;
        fixed_row.position[1] = 0.0f;
        fixed_row.position[2] = 1.35f;
        fixed_row.scale[0] = fixed_row.scale[1] = fixed_row.scale[2] = 1.0f;
        fixed_row.pixel_size[0] = 104.0f;
        fixed_row.pixel_size[1] = 78.0f;
        fixed_row.texture_layer = 0u;
        view_fixed_batch = make_batch("View.Fixed.FaceCamera.NoCast",
            ssbo::InstanceOrientationMode::FaceCameraLocalY, ssbo::InstanceSizeMode::FixedPixelSize,
            InstancePrimitiveType::Circle, fixed_row, true);
        if (!view_fixed_batch)
            return false;

        const bool fixed_cast_rejected = !InstanceRenderPipeline::SupportsReferenceViewShadowCasting(view_fixed_batch->config);
        GLogInfo(u8"[ISS][VIEW] World FaceCamera cast=on, World FaceCamera cast-disabled, FixedPixelSize cast-rejected=%s",
                 fixed_cast_rejected ? "yes" : "NO");
        return fixed_cast_rejected;
    }

    bool InitParticleBatches()
    {
        using O = ssbo::InstanceOrientationMode;
        using S = ssbo::InstanceSizeMode;
        using C = InstanceRenderPipeline::InstanceCoverageMode;
        const ParticleGroupSpec specs[kParticleBatchCount] = {
            { "Particles.Opaque.FaceCamera.World", O::FaceCameraLocalY, S::World,
              InstancePrimitiveType::Circle, C::Opaque, 0x13579BDFu, 0u, UINT32_MAX,
              { -3.05f, 0.15f, 1.75f }, { 1.30f, 1.00f, 0.85f }, 0.34f, 0.60f, 24.0f, 48.0f, true },
            { "Particles.AlphaTest.FaceCamera.World", O::FaceCameraLocalY, S::World,
              InstancePrimitiveType::Square, C::AlphaTest, 0x2468ACE1u, 1u, 3u,
              { 0.00f, 0.10f, 1.85f }, { 1.30f, 1.05f, 0.90f }, 0.34f, 0.66f, 24.0f, 48.0f, true },
            { "Particles.Dither.ScreenParallel.World", O::ScreenParallel, S::World,
              InstancePrimitiveType::Circle, C::Dither, 0x31415927u, 2u, UINT32_MAX,
              { 3.05f, 0.15f, 1.75f }, { 1.30f, 1.00f, 0.85f }, 0.34f, 0.62f, 24.0f, 48.0f, true },
            { "Particles.Fixed.FaceCamera", O::FaceCameraLocalY, S::FixedPixelSize,
              InstancePrimitiveType::Circle, C::Opaque, 0x27182818u, 0u, UINT32_MAX,
              { 0.00f, -2.05f, 2.35f }, { 4.15f, 0.45f, 0.85f }, 0.40f, 0.40f, 20.0f, 44.0f, false },
            { "Particles.AlphaBlend.FaceCamera.World", O::FaceCameraLocalY, S::World,
              InstancePrimitiveType::Square, C::AlphaBlend, 0x16180339u, 4u, UINT32_MAX,
              { 0.00f, 2.05f, 2.15f }, { 4.00f, 0.45f, 0.85f }, 0.42f, 0.72f, 24.0f, 48.0f, false },
        };

        uint32_t total = 0u;
        for (uint32_t bi = 0u; bi < kParticleBatchCount; ++bi)
        {
            const ParticleGroupSpec &spec = specs[bi];
            ssbo::InstanceTransformBatchConfig config;
            config.orientation = spec.orientation;
            config.size = spec.size;
            config.mobility = ssbo::InstanceBatchMobility::Static;
            const InstanceBatchCoverage mapped = spec.coverage == C::AlphaTest
                ? InstanceBatchCoverage::AlphaTest
                : (spec.coverage == C::Dither
                    ? InstanceBatchCoverage::Dither
                    : (spec.coverage == C::AlphaBlend
                        ? InstanceBatchCoverage::AlphaBlend : InstanceBatchCoverage::Opaque));
            InstanceBatchComponent *component = CreateBatchComponent(
                spec.name, spec.orientation, spec.size, ssbo::InstanceBatchMobility::Static,
                spec.primitive, kParticleBatchSize, mapped, spec.cast_shadow, false);
            if (!component)
                return false;
            particle_batches[bi] = component;
            ValueArray<ssbo::InstanceTransformRow> rows;
            rows.Reserve(static_cast<int>(kParticleBatchSize));

            uint32_t state = spec.seed;
            for (uint32_t i = 0u; i < kParticleBatchSize; ++i)
            {
                ssbo::InstanceTransformRow row;
                row.position[0] = spec.center[0] + (ParticleRandom01(state) * 2.0f - 1.0f) * spec.extent[0];
                row.position[1] = spec.center[1] + (ParticleRandom01(state) * 2.0f - 1.0f) * spec.extent[1];
                row.position[2] = spec.center[2] + (ParticleRandom01(state) * 2.0f - 1.0f) * spec.extent[2];
                const float scale = spec.world_scale_min
                    + (spec.world_scale_max - spec.world_scale_min) * ParticleRandom01(state);
                row.scale[0] = row.scale[1] = row.scale[2] = scale;
                row.pixel_size[0] = spec.pixel_min
                    + (spec.pixel_max - spec.pixel_min) * ParticleRandom01(state);
                row.pixel_size[1] = spec.pixel_min
                    + (spec.pixel_max - spec.pixel_min) * ParticleRandom01(state);
                row.texture_layer = (spec.layer_alternate != UINT32_MAX && (i & 1u) != 0u)
                    ? spec.layer_alternate : spec.layer_primary;
                if (row.texture_layer >= kMaskLayers)
                    return false;
                rows.Add(row);
                ++total;
            }
            component->SetRows(rows.GetData(), static_cast<uint32_t>(rows.GetCount()));
        }

        uint32_t cast_enabled = 0u;
        uint32_t cast_rejected = 0u;
        uint32_t fixed_rejected = 0u;
        uint32_t alpha_blend_rejected = 0u;
        for (uint32_t bi = 0u; bi < kParticleBatchCount; ++bi)
        {
            const ParticleGroupSpec &spec = specs[bi];
            InstanceBatchComponent *component = particle_batches[bi];
            if (!component)
            {
                GLogError(u8"[ISS][PARTICLES] 批次组件缺失：%s", spec.name);
                return false;
            }
            ssbo::InstanceTransformBatchConfig config;
            config.orientation = spec.orientation;
            config.size = spec.size;
            const bool eligible = InstanceRenderPipeline::SupportsReferenceViewShadowCasting(config)
                && spec.coverage != C::AlphaBlend;
            if (spec.cast_shadow)
            {
                if (!eligible)
                {
                    GLogError(u8"[ISS][PARTICLES] 投影批次资格不符合预期：%s", spec.name);
                    return false;
                }
                ++cast_enabled;
                continue;
            }

            if (eligible)
            {
                GLogError(u8"[ISS][PARTICLES] 非投影批次错误获得投影资格：%s", spec.name);
                return false;
            }
            ++cast_rejected;
            if (spec.size == S::FixedPixelSize)
                ++fixed_rejected;
            if (spec.coverage == C::AlphaBlend)
                ++alpha_blend_rejected;
        }
        if (cast_enabled != 3u || cast_rejected != 2u
         || fixed_rejected != 1u || alpha_blend_rejected != 1u)
        {
            GLogError(u8"[ISS][PARTICLES] 投影资格矩阵不符合预期：enabled=%u rejected=%u fixed=%u alphaBlend=%u",
                      cast_enabled, cast_rejected, fixed_rejected, alpha_blend_rejected);
            return false;
        }

        GLogInfo(u8"[ISS][PARTICLES] static seed layout: instances=%u batches=%u layers=%u castEnabled=%u castRejected=%u fixedRejected=%u alphaBlendRejected=%u",
                 total, kParticleBatchCount, kMaskLayers,
                 cast_enabled, cast_rejected, fixed_rejected, alpha_blend_rejected);
        return total == kParticleCount;
    }

    bool InitBatches()
    {
        if (view_shadow_mode)
            return InitViewShadowBatches();
        if (particle_mode)
            return InitParticleBatches();

        opaque_batch = CreateTexturedCubeBatch("ISS.Opaque", ssbo::InstanceBatchMobility::Static, 2u,
                                               InstanceRenderPipeline::InstanceCoverageMode::Opaque);
        const InstanceBatchCoverage alpha_coverage = alpha_mode == InstanceRenderPipeline::InstanceCoverageMode::AlphaTest
            ? InstanceBatchCoverage::AlphaTest
            : (alpha_mode == InstanceRenderPipeline::InstanceCoverageMode::Dither
                ? InstanceBatchCoverage::Dither
                : (alpha_mode == InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend
                    ? InstanceBatchCoverage::AlphaBlend : InstanceBatchCoverage::Opaque));
        alpha_batch = CreateBatchComponent("ISS.AlphaTest", ssbo::InstanceOrientationMode::World,
            ssbo::InstanceSizeMode::World, ssbo::InstanceBatchMobility::Static,
            InstancePrimitiveType::Cube, 3u, alpha_coverage, false, false);
        dither_batch = CreateTexturedCubeBatch("ISS.Dither", ssbo::InstanceBatchMobility::Static, 2u,
                                               InstanceRenderPipeline::InstanceCoverageMode::Dither);
        detail_batch = CreateTexturedCubeBatch("ISS.MicroDetails", ssbo::InstanceBatchMobility::Static,
                                               kDetailCount, InstanceRenderPipeline::InstanceCoverageMode::Opaque);
        dynamic_batch = CreateTexturedCubeBatch("ISS.Dynamic", ssbo::InstanceBatchMobility::Dynamic, 1u,
                                                InstanceRenderPipeline::InstanceCoverageMode::Dither);
        if (!opaque_batch || !alpha_batch || !dither_batch || !detail_batch || !dynamic_batch)
            return false;

        ValueArray<ssbo::InstanceTransformRow> rows;
        rows.Add(CubeRow(-5.0f,  0.2f, 1.55f, 0.75f, 0u));
        rows.Add(CubeRow(-3.4f, -0.2f, 1.55f, 0.75f, 0u));
        opaque_batch->SetRows(rows.GetData(), static_cast<uint32_t>(rows.GetCount()));

        rows.Clear();
        rows.Add(CubeRow(-1.9f,  0.1f, 1.85f, 0.85f, 1u));
        rows.Add(CubeRow(-0.3f, -0.4f, 1.70f, 0.80f, 3u));
        rows.Add(CubeRow( 1.3f,  0.25f, 1.85f, 0.85f, 1u));
        alpha_batch->SetRows(rows.GetData(), static_cast<uint32_t>(rows.GetCount()));

        rows.Clear();
        rows.Add(CubeRow(3.0f, -0.1f, 1.55f, 0.75f, 2u));
        rows.Add(CubeRow(4.6f,  0.2f, 1.55f, 0.75f, 2u));
        dither_batch->SetRows(rows.GetData(), static_cast<uint32_t>(rows.GetCount()));

        rows.Clear();
        for (uint32_t i = 0u; i < kDetailCount; ++i)
        {
            const uint32_t col = i % 18u;
            const float x = -5.4f + static_cast<float>(col) * 0.63f;
            const float y = -2.1f - static_cast<float>((i / 18u) & 1u) * 0.75f;
            const float z = 0.70f + static_cast<float>((i * 7u) % 11u) * 0.08f;
            const float scale = 0.055f + static_cast<float>(i % 7u) * 0.026f;
            rows.Add(CubeRow(x, y, z, scale, 0u));
        }
        detail_batch->SetRows(rows.GetData(), static_cast<uint32_t>(rows.GetCount()));

        const ssbo::InstanceTransformRow dynamic_row = CubeRow(0.0f, 0.4f, 4.2f, 0.55f, 2u);
        dynamic_batch->SetRows(&dynamic_row, 1u);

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
        InstanceWorldPolicy &policy = ecs_context->RenderData().InstancePolicy();
        if (!policy.SetSmallObjectCulling(config))
        {
            GLogError(u8"[ISS] 小物体剔除配置被拒绝");
            return;
        }
        policy.ResetCullingStats();
        ++stats_serial;
        GLogInfo(u8"[ISS] HISM=%s colorCull=%s(%.1fpx) shadowCull=%s(%.1fpx)",
                 policy.IsHISMEnabled() ? "on" : "off",
                 color_cull_enabled ? "on" : "off", kColorCullPixels,
                 shadow_cull_enabled ? "on" : "off", kShadowCullPixels);
    }

    void AnimateDynamic(const double delta_time)
    {
        if (!dynamic_batch)
            return;
        animation_time += delta_time;
        if (dynamic_batch->rows.GetCount() <= 0)
            return;

        const float t = static_cast<float>(animation_time);
        ssbo::InstanceTransformRow row = dynamic_batch->rows[0];
        row.position[0] = -0.2f + std::cos(t * 0.9f) * 2.5f;
        row.position[1] = 0.5f + std::sin(t * 0.9f) * 0.65f;
        row.position[2] = 4.25f + std::sin(t * 1.8f) * 0.30f;
        const glm::quat rotation = glm::angleAxis(t * 0.8f, glm::vec3(0.3f, 0.4f, 1.0f));
        row.rotation[0] = rotation.x;
        row.rotation[1] = rotation.y;
        row.rotation[2] = rotation.z;
        row.rotation[3] = rotation.w;
        dynamic_batch->SetRow(0u, row);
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
            InstanceWorldPolicy &policy = ecs_context->RenderData().InstancePolicy();
            policy.SetHISMEnabled(!policy.IsHISMEnabled());
            policy.ResetCullingStats();
            GLogInfo(u8"[ISS] HISM=%s", policy.IsHISMEnabled() ? "on" : "off");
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
            if (alpha_batch)
            {
                alpha_batch->coverage = alpha_mode == InstanceRenderPipeline::InstanceCoverageMode::Dither
                    ? InstanceBatchCoverage::Dither
                    : (alpha_mode == InstanceRenderPipeline::InstanceCoverageMode::AlphaTest
                        ? InstanceBatchCoverage::AlphaTest
                        : (alpha_mode == InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend
                            ? InstanceBatchCoverage::AlphaBlend : InstanceBatchCoverage::Opaque));
                alpha_batch->MarkDirty();
                GLogInfo(u8"[ISS] AlphaTest 批次覆盖模式 = %s", CoverageName(alpha_mode));
            }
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
            ecs_context->RenderData().InstancePolicy().SetHISMEnabled(atoi(value) != 0);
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
        if (const char *value = getenv("ISS_PARTICLES"))
            particle_mode = atoi(value) != 0;
        if (view_shadow_mode && particle_mode)
        {
            GLogError(u8"[ISS] ISS_VIEWSHADOW 与 ISS_PARTICLES 互斥，不能同时启用");
            return false;
        }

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
        else if (particle_mode)
        {
            GLogInfo(u8"[ISS][PARTICLES] 静态批量粒子场景：80 个固定种子实例，5 个批次共用纹理数组；"
                            u8"世界尺寸 Opaque/AlphaTest/Dither 显式投影，FixedPixelSize/AlphaBlend 仅可见；绕场景移动参考相机");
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
            ecs_context->RenderData().InstancePolicy().SetHISMEnabled(false);
            GLogInfo(u8"[ISS][AUTO] HISM=off (linear traversal)");
            break;
        case 5u:
            ecs_context->RenderData().InstancePolicy().SetHISMEnabled(true);
            GLogInfo(u8"[ISS][AUTO] HISM=on (static BVH)");
            break;
        case 7u:
            checker_inverted = !checker_inverted;
            GLogInfo(u8"[ISS][AUTO] rewrite checker texture layer: %s",
                     UploadMaskLayer(1u) ? u8"ok" : u8"failed");
            break;
        case 9u:
            if (alpha_batch)
            {
                alpha_batch->coverage = InstanceBatchCoverage::Dither;
                alpha_batch->MarkDirty();
                GLogInfo(u8"[ISS][AUTO] alpha batch coverage = Dither");
            }
            break;
        case 11u:
            if (alpha_batch)
            {
                alpha_batch->coverage = InstanceBatchCoverage::AlphaTest;
                alpha_batch->MarkDirty();
                GLogInfo(u8"[ISS][AUTO] alpha batch coverage = AlphaTest");
            }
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
        if (particle_mode)
        {
            if (main_camera)
            {
                const float theta = static_cast<float>(example_frame_seen) * 0.028f;
                const math::Vector3f target(0.0f, 0.0f, 1.15f);
                main_camera->position = math::Vector3f(sinf(theta) * 10.5f,
                                                       -cosf(theta) * 10.5f, 6.0f);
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
            const auto &stats = ecs_context->RenderData().InstancePolicy().GetCullingStats();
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

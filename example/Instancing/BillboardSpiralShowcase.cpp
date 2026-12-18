// BillboardSpiralShowcase —— 50 个图标纹理流式写入一张 Texture2DArray，
// 并以 6 个以世界 Z 轴为中心、平铺在 XY 平面上的螺旋（蚊香）排列 ScreenParallel billboard 群，
// 面片竖立在 plane grid 地板上：
//   左侧 3 群 NonFixed（World 尺寸，无固定屏幕空间尺寸）：Opaque / Dither / AlphaBlend；
//   右侧 3 群 FixedPixel（FixedPixelSize，固定屏幕空间像素尺寸）：Opaque / Dither / AlphaBlend。
// 相机采用 ViewModel 手动轨道控制（左键旋转 / 右键平移 / 滚轮缩放 / F 聚焦），
// 便于移动观察 NonFixed 群的近大远小与 FixedPixel 群的屏幕尺寸不变。
//
// 环境变量：
//   BSS_FRAMES=N   有界运行帧数（未设置时交互运行）
//   BSS_DUMP=tag   导出指定帧原始图像（配合 BSS_DUMP_FRAME）
//   BSS_DIST / BSS_YAW / BSS_PITCH / BSS_TARGET_X/Y/Z  覆盖初始相机参数（便于留证）

#include<hgl/app/WorkManager.h>
#include<hgl/asset/LoadedFileManager.h>
#include<hgl/filesystem/Filename.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/TextureLoadCommitter.h>
#include<hgl/scene/asset/TextureAsset.h>
#include<hgl/scene/asset/AssetSourceMount.h>
#include<hgl/scene/asset/TextureURI.h>
#include<hgl/scene/asset/PrimitiveAsset.h>
#include<hgl/scene/asset/GeometryAssetRegistry.h>
#include<hgl/io/LoadStringList.h>
#include<hgl/utf.h>
#include<hgl/log/Log.h>

#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/color/Color.h>

#include "../Shared/ExampleAppBase.h"

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cstdlib>
#include<cmath>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::graph;
using namespace hgl::mtl;
using namespace hgl::vk;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    constexpr uint32_t kIconCount = 50u;
    constexpr uint32_t kIconSize  = 512u;
    constexpr int      kPumpPerFrame = 2;

    constexpr const os_char *kIconDirName  = OS_TEXT("pack(res):image/icon/freepik");
    constexpr const os_char *kIconListFile = OS_TEXT("pack(res):image/icon/freepik/list.txt");

    // 6 个螺旋群沿 X 一字排在 plane grid 地板上：左侧 3 群 World 尺寸（无固定屏幕尺寸），
    // 右侧 3 群 FixedPixelSize（固定屏幕像素尺寸），各群覆盖模式同为 Opaque/Dither/AlphaBlend。
    constexpr uint32_t kGroupCount        = 6u;
    constexpr uint32_t kSizeModeGroupCount = 3u;
    constexpr float    kGroupCenterX[kGroupCount] = { -18.5f, -11.1f, -3.7f, 3.7f, 11.1f, 18.5f };
    constexpr float    kGroupCenterY = 0.0f;

    // 蚊香（阿基米德螺旋）以世界 Z 轴为螺旋中心，平铺在 XY 平面：
    // 3 圈，50 个图标按等弧长分布，弧长间距约 0.73 世界单位，
    // 图标边长 0.68（Square 本地 [-1,1]，scale=0.34）刚好留出间隙。
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kSpiralTurns       = 3.0f;
    constexpr float kSpiralInnerRadius = 0.48f;
    constexpr float kSpiralOuterRadius = 3.30f;
    constexpr float kIconHalfSize      = 0.34f;
    // Billboard 面片竖立在地板上（ScreenParallel 面向屏幕），中心高度取图标半高使底边落在 z=0。
    constexpr float kGroupHeight       = kIconHalfSize;

    // FixedPixelSize 群的每实例像素边长：在初始视距下与 World 群的图标屏幕尺寸（约 23px）一致，
    // 拉近/拉远时仅 World 群缩放，FixedPixel 群保持 24px。
    constexpr float kFixedPixelSize = 24.0f;

    // 透视相机（ViewModel 手动控制）初始取景：从斜上方俯视整排 6 个 XY 平面螺旋，露出地板。
    constexpr float kCameraTargetX = 0.0f;
    constexpr float kCameraTargetY = 0.0f;
    constexpr float kCameraTargetZ = 0.4f;
    constexpr float kCameraDistance = 32.0f;
    constexpr float kCameraYaw      = 90.0f;
    constexpr float kCameraPitch    = -65.0f;
    constexpr float kFovY         = 42.0f;

    // 平面网格地板：世界 Z=0 的 XY 平面；内置 plane_grid_pick 几何跨度 [-16,16]²。
    // scale=2.1 使网格宽 67.2、深 67.2，居中 Y=-21.6 时远边在 y=12、近边延伸到相机身后，
    // 保证画面下方完全被地板铺满。
    constexpr float kGridPositionY = -21.6f;
    constexpr float kGridScale     = 2.1f;

    constexpr char kGridRecipeURI[] =
        "rcp:pack(ShaderLibrary):asset/recipe/Examples/Interaction/RayPicking.PlaneGrid";
    constexpr char kGridMaterialDataURI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/ray_picking";
    constexpr uint32_t kGridMaterialDataRow = 0u;

    const char *kGroupName[kGroupCount] = {
        "NonFixed.Opaque",
        "NonFixed.Dither",
        "NonFixed.AlphaBlend",
        "FixedPixel.Opaque",
        "FixedPixel.Dither",
        "FixedPixel.AlphaBlend"
    };

    const InstanceRenderPipeline::InstanceCoverageMode kGroupCoverage[kGroupCount] = {
        InstanceRenderPipeline::InstanceCoverageMode::Opaque,
        InstanceRenderPipeline::InstanceCoverageMode::Dither,
        InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend,
        InstanceRenderPipeline::InstanceCoverageMode::Opaque,
        InstanceRenderPipeline::InstanceCoverageMode::Dither,
        InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend
    };

    GeometryVertexFormat CreateGridVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position,  VF_V2F},
            {VertexSemantic::Luminance, VF_V1UN8},
        };
        return gvf;
    }
}

class BillboardSpiralShowcaseApp;

class IconLoadHandler : public LoadedFileHandler
{
public:
    BillboardSpiralShowcaseApp *app = nullptr;
    uint32_t layer = 0u;
    U8String icon_name;
    bool loaded = false;
    bool failed = false;

    void OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file) override;
    void OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error) override;
    void OnFileCancelled(const FileLoadTicket &ticket) override;
};

class BillboardSpiralShowcaseApp final : public ulre_example::ExampleAppBase
{
    friend class IconLoadHandler;

    ECSContext *ecs_context = nullptr;
    InstanceRenderPipeline *pipeline = nullptr;
    CameraComponent *camera = nullptr;

    uint32_t batch_indices[kGroupCount] = { UINT32_MAX, UINT32_MAX, UINT32_MAX,
                                           UINT32_MAX, UINT32_MAX, UINT32_MAX };
    float spiral_x[kIconCount]{};
    float spiral_y[kIconCount]{};

    // 纹理数组与异步加载
    Texture2DArray *icon_array = nullptr;
    TextureHandle icon_handle{};
    U8StringList icon_names;
    LoadedFileManager load_manager;
    TextureLoadCommitter committer;
    IconLoadHandler handlers[kIconCount];
    bool request_sent[kIconCount]{};
    uint32_t submitted_count = 0u;
    uint32_t loaded_count = 0u;
    uint32_t failed_count = 0u;
    bool finished = false;
    bool reported = false;

    // 平面网格地面（普通 ECS 线框几何）
    Geometry *geom_plane_grid = nullptr;
    MaterialRecipe plane_recipe{};
    PrimitiveAsset plane_asset{};
    GlobalSSBOBinding plane_material_data_accessor{};

    bool InitIconList()
    {
        OSString list_path = kIconListFile;
        OSString folded;
        if (ResolveAssetPhysicalPath(list_path, folded))
            list_path = folded;

        const int count = LoadStringListFromTextFile(icon_names, list_path);
        if (count < int(kIconCount))
        {
            GLogError(u8"[BSS] list.txt 读取失败或条目不足：count=%d need=%u", count, kIconCount);
            return false;
        }

        GLogInfo(u8"[BSS] list.txt 共 %d 项，使用前 %u 个图标", count, kIconCount);
        return true;
    }

    bool InitTextureArray()
    {
        auto *tex_manager = GetManager<TextureManager>();
        if (!tex_manager)
            return false;

        icon_array = tex_manager->CreateTexture2DArray("BSS.IconArray",
                                                       kIconSize, kIconSize, kIconCount,
                                                       PF_BC7UN, 1);
        if (!icon_array)
            return false;

        icon_handle = tex_manager->WrapTextureAsset(icon_array);
        if (!icon_handle.IsValid())
            return false;

        GLogInfo(u8"[BSS] Texture2DArray=%ux%u x %u layers PF_BC7UN", kIconSize, kIconSize, kIconCount);
        return true;
    }

    static float GetEnvFloat(const char *name, float fallback)
    {
        const char *value = getenv(name);
        return (value && value[0] != '\0') ? static_cast<float>(atof(value)) : fallback;
    }

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        Entity *camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        camera = camera_entity ? ecs_context->GetOrCreateCamera(camera_entity) : nullptr;
        if (!camera)
            return false;

        // ViewModel 轨道相机：左键旋转、右键平移、滚轮/键盘缩放、F 重新聚焦。
        camera->control_mode = CameraControlMode::ViewModel;
        camera->is_main_camera = true;
        camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->fov = kFovY;
        camera->near_plane = 0.1f;
        camera->far_plane = 300.0f;
        camera->target = math::Vector3f(GetEnvFloat("BSS_TARGET_X", kCameraTargetX),
                                        GetEnvFloat("BSS_TARGET_Y", kCameraTargetY),
                                        GetEnvFloat("BSS_TARGET_Z", kCameraTargetZ));
        camera->distance = GetEnvFloat("BSS_DIST", kCameraDistance);
        camera->yaw = GetEnvFloat("BSS_YAW", kCameraYaw);
        camera->pitch = GetEnvFloat("BSS_PITCH", kCameraPitch);
        camera->min_distance = 1.0f;
        camera->max_distance = 300.0f;
        camera->rotation_sensitivity = 0.2f;
        camera->zoom_sensitivity = 0.1f;
        camera->move_speed = 10.0f;
        camera->viewport_info = GetViewportInfo();
        camera->focus_center = math::Vector3f(0.0f, 0.0f, kGroupHeight);
        camera->focus_radius = 22.0f;
        camera->matrix_dirty = true;
        return true;
    }

    void InitSpiralLayout()
    {
        // 按等弧长把 50 个图标分布到 XY 平面上、以 Z 轴为中心的阿基米德螺旋
        // r = r_inner + b*theta 上，避免等角度采样造成内圈图标严重重叠。
        constexpr int kSamples = 2048;
        const float total_theta = kSpiralTurns * 2.0f * kPi;
        const float b = (kSpiralOuterRadius - kSpiralInnerRadius) / total_theta;

        float s_table[kSamples + 1];
        s_table[0] = 0.0f;
        float prev_theta = 0.0f;
        for (int k = 1; k <= kSamples; ++k)
        {
            const float theta = total_theta * float(k) / float(kSamples);
            const float mid_theta = 0.5f * (prev_theta + theta);
            const float mid_r = kSpiralInnerRadius + b * mid_theta;
            s_table[k] = s_table[k - 1]
                       + std::sqrt(mid_r * mid_r + b * b) * (theta - prev_theta);
            prev_theta = theta;
        }

        const float total_length = s_table[kSamples];
        int cursor = 0;
        for (uint32_t i = 0u; i < kIconCount; ++i)
        {
            const float target = total_length * float(i) / float(kIconCount - 1u);
            while (cursor < kSamples && s_table[cursor + 1] < target)
                ++cursor;

            const float s0 = s_table[cursor];
            const float s1 = s_table[cursor + 1];
            const float frac = (s1 > s0) ? (target - s0) / (s1 - s0) : 0.0f;
            const float theta = total_theta * (float(cursor) + frac) / float(kSamples);
            const float radius = kSpiralInnerRadius + b * theta;

            spiral_x[i] = radius * std::cos(theta);
            spiral_y[i] = radius * std::sin(theta);
        }
    }

    bool InitBatches()
    {
        for (uint32_t g = 0u; g < kGroupCount; ++g)
        {
            ssbo::InstanceTransformBatchConfig config{};
            config.orientation = ssbo::InstanceOrientationMode::ScreenParallel;
            config.size = (g < kSizeModeGroupCount)
                ? ssbo::InstanceSizeMode::World
                : ssbo::InstanceSizeMode::FixedPixelSize;
            config.mobility = ssbo::InstanceBatchMobility::Static;

            const uint32_t index = pipeline->CreateBatch(config, kIconCount, kGroupName[g], true,
                                                         InstancePrimitiveType::Square);
            if (index == UINT32_MAX)
            {
                GLogError(u8"[BSS] 创建批次失败：%s", kGroupName[g]);
                return false;
            }
            batch_indices[g] = index;

            if (!pipeline->SetBatchTextureArray(index, icon_handle)
             || !pipeline->SetBatchCoverage(index, kGroupCoverage[g]))
            {
                GLogError(u8"[BSS] 批次纹理/覆盖模式设置失败：%s", kGroupName[g]);
                return false;
            }
        }
        return true;
    }

    bool InitPlaneGrid()
    {
        const MaterialRecipe *loaded_recipe = GetRecipe(kGridRecipeURI);
        if (!loaded_recipe)
            return false;
        plane_recipe = *loaded_recipe;

        if (!GetMaterialDataBinding(kGridMaterialDataURI, kGridMaterialDataRow, plane_material_data_accessor))
            return false;

        plane_recipe.material_ssbo_binding = plane_material_data_accessor;
        if (!plane_recipe.material_ssbo_binding.IsValid())
            return false;

        const GeometryVertexFormat plane_format = CreateGridVertexFormat();
        geom_plane_grid = GetGeometry("geo:builtin:plane_grid_pick", &plane_format);
        if (!geom_plane_grid)
            return false;

        plane_asset = PrimitiveAsset(geom_plane_grid, &plane_recipe, PrimitiveType::Lines);

        Entity *grid_entity = ecs_context->CreateEntity<Entity>("PlaneGrid");
        if (!grid_entity)
            return false;

        auto transform = ecs_context->Spatial().GetTransform(
            ecs_context->Spatial().CreateTransform(grid_entity->GetEntityID(), Mobility::Static));
        transform.SetLocalPosition(glm::vec3(0.0f, kGridPositionY, 0.0f));
        transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        transform.SetLocalScale(glm::vec3(kGridScale, kGridScale, 1.0f));

        auto *primitive_comp = grid_entity->GetContextAs<ECSContext>()->GetOrCreateGeometryData(grid_entity);
        MaterialData *material_data_comp =
            grid_entity->GetContextAs<ECSContext>()->RenderData().GetOrCreateMaterialData(grid_entity);
        primitive_comp->GetOwner()->GetContextAs<ECSContext>()
            ->GetOrCreateGeometryData(primitive_comp->GetOwnerID())->SetPrimitiveAsset(&plane_asset);

        MaterialData::MaterialDataAuthoringResource grid_struct{};
        grid_struct = plane_material_data_accessor;
        material_data_comp->SetDataResource(grid_struct);

        return true;
    }

    int SubmitMore(uint32 budget)
    {
        int submitted_now = 0;
        while (submitted_count < kIconCount && (budget == 0 || submitted_now < budget))
        {
            const uint32_t index = submitted_count;
            if (request_sent[index])
            {
                ++submitted_count;
                continue;
            }

            const OSString filename = ProbeTextureURI(
                filesystem::JoinPathWithFilename(kIconDirName, ToOSString(icon_names[index])));
            OSString submit_path;
            if (!ResolveAssetPhysicalPath(filename, submit_path))
                submit_path = filename;

            IconLoadHandler &handler = handlers[index];
            handler.app = this;
            handler.layer = index;
            handler.icon_name = icon_names[index];

            const io::AsyncFilePriority priority = (index < 10u)
                ? io::AsyncFilePriority::High
                : (index < 20u) ? io::AsyncFilePriority::Normal
                                : io::AsyncFilePriority::Low;

            if (load_manager.Submit(submit_path, &handler, priority) == 0)
            {
                GLogError(u8"[BSS] 第 %u 个图标提交失败", index);
                ++failed_count;
                request_sent[index] = true;
                ++submitted_count;
                continue;
            }

            request_sent[index] = true;
            ++submitted_count;
            ++submitted_now;
            if (submitted_count >= kIconCount)
                break;
        }
        return submitted_now;
    }

    ssbo::InstanceTransformRow MakeSpiralRow(uint32_t group, uint32_t layer) const
    {
        ssbo::InstanceTransformRow row{};
        // 螺旋以 Z 轴为中心：在 XY 平面展开，所有 Billboard 面片中心同高、竖立在地板上。
        row.position[0] = kGroupCenterX[group] + spiral_x[layer];
        row.position[1] = kGroupCenterY + spiral_y[layer];
        row.position[2] = kGroupHeight;
        // ScreenParallel 下朝向由相机决定；仅开朝向。
        // 基 [X,F,U] 中本地 +X 落在屏幕左侧，取负 X 缩放抵消纹理水平镜像
        // （FixedPixelSize 下 scale 不决定尺寸，仅用 scale[0] 的符号做水平镜像）。
        row.scale[0] = -kIconHalfSize;
        row.scale[1] = kIconHalfSize;
        row.scale[2] = kIconHalfSize;
        row.pixel_size[0] = kFixedPixelSize;
        row.pixel_size[1] = kFixedPixelSize;
        row.texture_layer = layer;
        return row;
    }

    bool CommitIconLayer(LoadedFile *file, uint32_t layer, const U8String &icon_name)
    {
        if (!file || !icon_array || !pipeline)
            return false;

        if (!committer.CommitTexture2DArrayLayer(file, icon_array, layer))
        {
            GLogError(u8"[BSS] 第 %u 层写入失败：%s", layer, icon_name.c_str());
            return false;
        }

        for (uint32_t g = 0u; g < kGroupCount; ++g)
        {
            const ssbo::InstanceTransformRow row = MakeSpiralRow(g, layer);
            if (pipeline->AddBatchInstance(batch_indices[g], row) == InstanceBatch::InvalidInstanceIndex)
            {
                GLogError(u8"[BSS] 第 %u 层加入批次 %s 失败", layer, kGroupName[g]);
                return false;
            }
        }

        ++loaded_count;
        if ((loaded_count % 10u) == 0u || loaded_count == kIconCount)
            GLogInfo(u8"[BSS] 已加载图标 %u/%u（每层同时加入 %u 个螺旋群）",
                     loaded_count, kIconCount, kGroupCount);
        return true;
    }

public:
    BillboardSpiralShowcaseApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "BSS";
        cfg.selfcheck_frame = 60u;
        cfg.dump_frame = 60u;
        SetupExampleConfig(cfg);
    }

    ~BillboardSpiralShowcaseApp() override
    {
        load_manager.Stop(thread::ShutdownMode::Drain);
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.14f, 0.18f, 0.24f, 1.0f));

        ecs_context = GetECSContext();
        if (!ecs_context)
            return false;

        // 本场景只有实例化 Billboard 与单条线框网格，没有可被 Hi-Z 剔除的实体；
        // 关闭 HZB 归约避免其附加派发在 6 个实例批次的 ForwardPass 用途集合上触顶（48 项硬上限）。
        if (auto cull_system = ecs_context->GetSystem<GPUCullSystem>())
            cull_system->SetHZBCullingEnabled(false);

        pipeline = dynamic_cast<InstanceRenderPipeline *>(
            ecs_context->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        if (!pipeline)
        {
            GLogError(u8"[BSS] InstanceRenderPipeline 未注册");
            return false;
        }

        InitSpiralLayout();
        if (!InitIconList() || !InitTextureArray() || !InitCamera() || !InitBatches() || !InitPlaneGrid())
        {
            GLogError(u8"[BSS] 示例初始化失败");
            return false;
        }

        auto *tex_manager = GetManager<TextureManager>();
        if (!tex_manager)
            return false;
        committer.SetTextureManager(tex_manager);

        if (!load_manager.Start())
        {
            GLogError(u8"[BSS] IO 线程池启动失败");
            return false;
        }

        GLogInfo(u8"[BSS] 六群就绪：NonFixed(World) ×3 与 FixedPixelSize ×3，均 ScreenParallel+Opaque/Dither/AlphaBlend，"
                 u8"竖立于 plane grid 地板(z=0)；相机 ViewModel 手动控制 (dist=%.1f)",
                 camera ? camera->distance : 0.0f);
        SubmitMore(kPumpPerFrame * 4);
        return true;
    }

    void OnTick(double /*delta_time*/) override
    {
        if (finished)
            return;

        SubmitMore(kPumpPerFrame);
        load_manager.Pump(kPumpPerFrame);
        load_manager.Collect();

        if (!reported && loaded_count + failed_count >= kIconCount)
        {
            reported = true;
            finished = true;

            GLogInfo(u8"[BSS] 全部完成：成功 %u / 失败 %u，共 %u 个 billboard（%u 群 × %u）",
                     loaded_count, failed_count, loaded_count * kGroupCount, kGroupCount, kIconCount);
        }
    }

    void OnIconFailed(uint32_t layer, const U8String &icon_name, io::AsyncFileLoadError error)
    {
        ++failed_count;
        GLogError(u8"[BSS] 第 %u 层读取失败（err=%d）：%s",
                  layer, static_cast<int>(error), icon_name.c_str());
    }
};

void IconLoadHandler::OnFileLoaded(const FileLoadTicket &, LoadedFile *file)
{
    loaded = true;
    if (app && !app->CommitIconLayer(file, layer, icon_name))
        app->OnIconFailed(layer, icon_name, io::AsyncFileLoadError::None);
}

void IconLoadHandler::OnFileFailed(const FileLoadTicket &, io::AsyncFileLoadError error)
{
    failed = true;
    if (app)
        app->OnIconFailed(layer, icon_name, error);
}

void IconLoadHandler::OnFileCancelled(const FileLoadTicket &)
{
    if (app)
        app->OnIconFailed(layer, icon_name, io::AsyncFileLoadError::None);
}

int os_main(int argc, os_char **argv)
{
    return RunFramework<BillboardSpiralShowcaseApp>(
        OS_TEXT("Billboard Spiral Showcase (6 spirals on plane grid, World vs FixedPixel, manual camera)"),
        argc, argv, 1600, 800);
}

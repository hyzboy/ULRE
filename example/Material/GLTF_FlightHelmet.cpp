// GLTF_FlightHelmet —— khronos glTF-Sample-Models 的 FlightHelmet 多材质 PBR 演示。
//
// 资产管线：res/model/FlightHelmet/glTF → GLTFConvert --no-meshlet → res/FlightHelmet.ModelAsset。
// 自包含目录：scene / geometry / recipe / material_data / tex2d 全部住在模型目录内，
// 严禁跨目录查找。6 个 glTF 材质全 OPAQUE，每材质一个配方（HoseMat 与 RubberWoodMat
// 贴图/因子相同但配方独立，按 pack 材质名自匹配）。
// 贴图已是 glTF ORM 口径（_OcclusionRoughMetal.png：R=AO G=rough B=metal），
// StandardOpaque 原生解包，无需像 DamagedHelmet 那样离线重打包。
//
// 材质数值唯一来源：FlightHelmet.material_data.toml（6 行 PBRSurface，
// 行序 = material_index，全为 glTF 缺省因子口径）。
//
// 自检台架（与 LoadModel/PBRMatrix/DamagedHelmet 同款，共用 example/Shared/FrameDigest.h）：
//   FHF_SELFCHECK=1  第 8 帧冻结回读 → {尺寸, distinct 下限, FNV-1a64} 比对内联常量；
//   FHF_FRAMES=N     定帧退出（性能/冒烟）；
//   FHF_DUMP=<tag>   第 8 帧回读落盘后退出（像素判据用）；
//   FHF_DIST / FHF_YAW / FHF_PITCH  相机覆盖（敏感性对照）。

#include<hgl/app/WorkManager.h>
#include<hgl/scene/geo/GeometryBufferPool.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/scene/mesh/StaticMesh.h>
#include<hgl/scene/mesh/LoadStaticMesh.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/ecs/support/assembly/StaticMeshModelInstance.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/color/Color.h>
#include<hgl/type/StdString.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include "../Shared/ExampleAppBase.h"
#include<hgl/ecs/support/cull/GPUCullSystem.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>

#include<glm/glm.hpp>

#include<cstdlib>
#include<cstdio>
#include<filesystem>
#include<memory>
#include<string>
#include<vector>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;

using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    // 自装配：scene/recipe/material_data/tex2d 全部取自 pack 所在目录，无任何硬编码 URI。
    const std::string &ModelPackPath()
    {
        static const std::string path = []
        {
            const char *scene_env = getenv("FHF_SCENE");
            return std::string(scene_env ? scene_env
                                         : "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model");
        }();
        return path;
    }

    // 统一天空资产：与 LoadModel / DamagedHelmet 同一份 sky_34，本示例选 CubeMap 档
    constexpr os_char kEnvAssetDirectory[] = OS_TEXT("ShaderLibrary/asset/environment");
    constexpr os_char kSky34URI[] = OS_TEXT("env:@Sky34");

    GeometryVertexFormat CreateStandardGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2HF},   // UV RG16F（与棋件/头盔场景同口径）
            {VertexSemantic::Normal,   VF_V2UN8},
        };
        return gvf;
    }

    // 帧摘要判据常量：冻结相机 + 定帧，实跑记录。
    // 异步纹理流式加载在**第 10 帧**之后才稳定（实测第 8~9 帧 luma=0.7240，第 10 帧起恒为
    // luma=0.7093 且 `FRAMEDIGEST_PERFRAME` 到 199 帧无变化）⇒ 判据帧设为第 40 帧，与
    // DamagedHelmet 同口径，避免把「驻留尚未完成的首帧画面」当成基线。
    // ⚠ 改渲染结果（配方/数据行/相机）必须复核并重录（FrameDigest.h 台架规矩）。
    constexpr uint32_t kSelfCheckFrame  = 40;
    constexpr uint32_t kSelfW           = 1280;
    constexpr uint32_t kSelfH           = 720;
    constexpr uint32_t kSelfMinDistinct = 2;      // 不空转守卫（恒定图会 FAIL）
    constexpr uint64_t kSelfFNV         = 0x64581532AE1A0E6Bull;  // 实跑记录（默认相机 2.2/45/-15，第 40 帧；
                                                                  // 2026-12 R7 重录：判据帧由第 8 帧后移到第 40 帧
                                                                  // （第 8~9 帧尚未驻留完成），跨两次独立进程实测同值；
                                                                  // 旧常量 0xC419F5C2A0796C8B 是第 8 帧口径下未重录的陈旧基线）
}

class GLTFFlightHelmetApp : public ulre_example::ExampleAppBase
{
public:
    GLTFFlightHelmetApp()
    {
        SetupExampleConfig({
            "FHF",
            "fhfdump",
            "FHFSELF",
            kSelfCheckFrame,
            8,
            { kSelfW, kSelfH, 0, kSelfMinDistinct, kSelfFNV }
        });
    }

private:
    hgl::ecs::ECSContext * ecs_context   = nullptr;
    hgl::ecs::Entity *     camera_entity = nullptr;

    GeometryVertexFormat     geometry_vertex_format;
    SelfContainedModelMaterials scene_materials_;

    std::shared_ptr<hgl::ecs::EnvironmentSystem> environment_system;
    std::shared_ptr<hgl::ecs::LightSystem>       light_system;

    std::vector<PrimitiveAsset>  scene_assets_;
    std::vector<StaticMeshNode>  scene_nodes_;
    std::vector<int32_t>         scene_root_nodes_;
    StaticMeshModelInstance      model_instance_;

public:
    ~GLTFFlightHelmetApp() override
    {
        model_instance_.Release();
        scene_assets_.clear();
        scene_nodes_.clear();
        scene_root_nodes_.clear();
    }

private:
    bool InitMaterial()
    {
        geometry_vertex_format = CreateStandardGeometryVertexFormat();
        if (geometry_vertex_format.GetCount() == 0)
        {
            GLogError(u8"GLTF_FlightHelmet: 顶点格式创建失败");
            return false;
        }

        auto *graphics = GetGraphicsContext();
        if (!graphics)
        {
            GLogError(u8"GLTF_FlightHelmet: 无 GraphicsContext");
            return false;
        }

        // 自装配：材质名来自 pack 的 MaterialTable，配方/数据块来自模型目录
        if (!BuildSelfContainedModelMaterials(
                *graphics, hgl::ToOSString(ModelPackPath()), scene_materials_))
        {
            GLogError(u8"GLTF_FlightHelmet: 自包含材质装配失败");
            return false;
        }
        return true;
    }

    bool TryLoadModel()
    {
        using std::filesystem::exists;
        using std::filesystem::path;

        // 请求串可以是裸路径或包裹 URI：先经挂载索引反查成物理路径，再上盘核验存在性
        hgl::OSString resolved;
        if (!hgl::scene::ResolveAssetPhysicalPath(hgl::ToOSString(ModelPackPath()), resolved) || resolved.IsEmpty())
        {
            AnsiString p = AnsiString(ModelPackPath().c_str());
            GLogError(u8"GLTF_FlightHelmet: 场景资产不存在：%s", p.c_str());
            return false;
        }

        const path scene_path(hgl::ToStdString(resolved));
        if (!exists(scene_path))
        {
            AnsiString p = AnsiString(scene_path.string().c_str());
            GLogError(u8"GLTF_FlightHelmet: 场景资产不存在：%s", p.c_str());
            return false;
        }

        auto * device  = GetDevice();
        auto * geo_registry = GetGeometryAssetRegistry();
        if (!device || !geo_registry)
        {
            GLogError(u8"GLTF_FlightHelmet: 无 Device/GeometryAssetRegistry");
            return false;
        }

        const OSString pack_path = hgl::ToOSString(scene_path.string());
        const OSString base_dir  = hgl::ToOSString(scene_path.parent_path().string());

        return LoadModelAsPrimitiveAssets(
            device,
            geo_registry,
            geometry_vertex_format,
            scene_materials_.fallback,
            pack_path,
            base_dir,
            scene_assets_,
            scene_nodes_,
            scene_root_nodes_,
            scene_materials_.table.data(),
            static_cast<uint32_t>(scene_materials_.table.size()));
    }

    bool InitScene()
    {
        if (!ecs_context || scene_nodes_.empty())
            return false;

        StaticMeshModelInstance::Options options;
        options.mobility             = hgl::ecs::Mobility::Static;
        options.material_rows        = scene_materials_.bindings.data();
        options.material_row_count   = static_cast<uint32_t>(scene_materials_.bindings.size());
        // 行序即 glTF 材质下标 ⇒ 按 material_index 选行
        options.rows_by_material_index = true;

        if (!model_instance_.Instantiate(ecs_context, scene_assets_, scene_nodes_,
                                         scene_root_nodes_, options))
        {
            GLogError(u8"GLTF_FlightHelmet: 场景实例化失败");
            return false;
        }

        // 实例已自持资产副本 ⇒ 装载缓冲即刻释放
        scene_assets_.clear();
        scene_nodes_.clear();
        scene_root_nodes_.clear();
        return true;
    }

    bool InitCamera()
    {
        if (!ecs_context->EnsureCameraSystem())
        {
            GLogError(u8"GLTF_FlightHelmet: CameraSystem 创建失败");
            return false;
        }

        camera_entity = ecs_context->CreateEntity<hgl::ecs::Entity>("MainCamera");
        auto * camera = ecs_context->GetOrCreateCamera(camera_entity);

        // 场景 AABB z∈[0,0.716]（含支架）⇒ 目标取高度中点；距离过近会钻进模型（DamagedHelmet 踩坑）
        camera->control_mode = hgl::ecs::CameraControlMode::ViewModel;
        camera->target       = math::Vector3f(0.0f, 0.0f, 0.36f);
        camera->distance     = 2.2f;
        camera->yaw          = 45.0f;
        camera->pitch        = -15.0f;

        if (const char * v = getenv("FHF_DIST"))  camera->distance = (float)atof(v);
        if (const char * v = getenv("FHF_YAW"))   camera->yaw      = (float)atof(v);
        if (const char * v = getenv("FHF_PITCH")) camera->pitch    = (float)atof(v);

        camera->is_main_camera = true;
        camera->matrix_dirty   = true;
        camera->viewport_info  = GetViewportInfo();
        return true;
    }

    // 主光方向 + 天光 IBL（与 LoadModel PBR 模式同配置口径）
    bool InitEnvironmentControl()
    {
        if (!ecs_context)
            return false;

        environment_system = ecs_context->GetSystem<hgl::ecs::EnvironmentSystem>();
        if (!environment_system)
            environment_system = ecs_context->RegisterSystem<hgl::ecs::EnvironmentSystem>();
        if (!environment_system)
            return false;

        light_system = ecs_context->GetSystem<hgl::ecs::LightSystem>();
        if (!light_system)
            light_system = ecs_context->RegisterSystem<hgl::ecs::LightSystem>();
        if (!light_system)
            return false;

        // 太阳方向必须在天空托管**之前**写进光源行 0：天光调制按当时太阳现算
        light_system->SetMainLightDirection(math::Vector3f(0.2f, 0.7f, 0.68f));

        // 统一天空资产 `env:@Sky34` 的 `[cubemap]` 段与旧内联拼装逐项同值
        //（recipe `IBLEnvironment.Sky`、texcube: 烘焙图、LDR on/2.5/1.0/0.05、
        // scale 1.0、track_camera）。先扫一次目录注册 `env:@Name`。
        static bool s_dir_loaded = false;

        if (!s_dir_loaded)
        {
            int loaded = 0;
            int errors = 0;

            if (!environment_system->LoadEnvironmentDirectory(kEnvAssetDirectory, &loaded, &errors)
                || loaded < 1 || errors > 0)
            {
                GLogError(u8"[GLTF_FlightHelmet] 环境预设目录加载失败：%ls", kEnvAssetDirectory);
                return false;
            }

            s_dir_loaded = true;
        }

        return environment_system->SetupSkyEnvironment(kSky34URI, hgl::ecs::SkyTechnique::CubeMap);
    }

    bool InitCull()
    {
        auto gpu_cull = ecs_context ? ecs_context->GetSystem<hgl::ecs::GPUCullSystem>() : nullptr;
        if (!gpu_cull)
        {
            GLogError(u8"GLTF_FlightHelmet: GPUCullSystem 未注册");
            return false;
        }
        return true;
    }

    bool InitECS()
    {
        ecs_context = GetECSContext();
        if (!ecs_context)
        {
            GLogError(u8"GLTF_FlightHelmet: 无 ECSContext");
            return false;
        }

        if (!InitScene())  return false;
        if (!InitCamera()) return false;
        return true;
    }

public:
    bool OnInit() override
    {
        SetClearColor(Color4f(0.08f, 0.08f, 0.08f, 1.0f));

        if (!InitMaterial())           return false;
        if (!TryLoadModel()) return false;

        if (!InitECS())                return false;
        if (!InitEnvironmentControl()) return false;
        if (!InitCull())               return false;
        return true;
    }
};

int os_main(int argc, os_char ** argv)
{
    return RunFramework<GLTFFlightHelmetApp>(
        OS_TEXT("GLTF FlightHelmet - Multi-Material PBR + IBL"), argc, argv, 1280, 720);
}

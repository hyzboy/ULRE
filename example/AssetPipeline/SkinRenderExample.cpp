// SkinRenderExample —— AssetPipeline 渲染基线示例（从静态渲染开始，逐步接入骨骼动画/蒙皮）
//
// 环境变量：
//   SKR_SCENE=<pack URI 或物理路径>  默认 pack(res):model/CesiumMan.ModelAsset/CesiumMan.model
//   SKR_FRAMES=N                     定帧退出（N 帧后自动退出）
//   SKR_DUMP=<tag>                   第 8 帧落盘原始 RT 后退出
//   SKR_DIST / SKR_YAW / SKR_PITCH   相机覆盖
//   SKR_INSTANCES=2                  同屏双实例（第二实例平移并错开半周期）
//   SKR_NO_LINES=1                   关闭骨架调试线
//   SKR_SELFCHECK=1                  第 20 帧冻结帧摘要比对
// 渲染链路：模型装载 → ECS 实例化 → 骨架/动画采样 → CPU 调色板上传 → GPU 剔除发布蒙皮偏移
// → 顶点着色器 LBS（stream_skin）→ 引擎标准 PBR/阴影管线。
#include "AssetProbe.h"

#include <hgl/app/WorkManager.h>
#include <hgl/scene/geo/VertexDataManager.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/ssbo/MaterialDataRows.h>
#include <hgl/scene/mesh/StaticMesh.h>
#include <hgl/scene/mesh/LoadStaticMesh.h>
#include <hgl/scene/asset/AssetSourceMount.h>
#include <hgl/ecs/support/assembly/StaticMeshModelInstance.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/support/cull/GPUCullSystem.h>
#include <hgl/ecs/support/camera/CameraFraming.h>
#include <hgl/ecs/components/SkeletonAnimationComponent.h>
#include <hgl/ecs/components/SimpleLinesComponent.h>
#include <hgl/ecs/systems/tick/SkeletalAnimationSystem.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/color/Color.h>
#include <hgl/type/StdString.h>
#include <hgl/log/Log.h>
#include <hgl/vk/VKRenderTarget.h>
#include <hgl/vk/VKTextureReadback.h>

#include "../Shared/ExampleAppBase.h"

#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include <hgl/ecs/systems/render/light_shadow/LightSystem.h>

#include <glm/glm.hpp>
#include <cstdlib>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

using namespace hgl::app;
using namespace hgl::graph;
using namespace hgl::vk;
using namespace hgl::mtl;
using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    const char *ModelPackPath()
    {
        const char *scene_env = getenv("SKR_SCENE");
        return scene_env && scene_env[0]
            ? scene_env
            : "pack(res):model/CesiumMan.ModelAsset/CesiumMan.model";
    }

    constexpr os_char kEnvAssetDirectory[] = OS_TEXT("ShaderLibrary/asset/environment");
    constexpr os_char kSky34URI[] = OS_TEXT("env:@Sky34");

    GeometryVertexFormat CreateStandardGeometryVertexFormat()
    {
        return GeometryVertexFormat{
            { VertexSemantic::Position, VF_V3F },
            { VertexSemantic::TexCoord, VF_V2HF },
            { VertexSemantic::Normal,   VF_V2UN8 },
        };
    }

    constexpr uint32_t kSelfCheckFrame = 20;
    constexpr uint32_t kSelfCheckW = 1280;
    constexpr uint32_t kSelfCheckH = 720;
    constexpr uint32_t kSelfCheckMinDistinct = 2;
    constexpr uint64_t kSelfCheckFNV = 0x2811B432EDDF3468ULL;
}

class SkinRenderApp : public ulre_example::ExampleAppBase
{
public:
    SkinRenderApp()
    {
        SetupExampleConfig({
            "SKR",
            "skrdump",
            "SKRSELF",
            kSelfCheckFrame,
            8,
            { kSelfCheckW, kSelfCheckH, 0, kSelfCheckMinDistinct, kSelfCheckFNV }
        });
    }

private:
    ECSContext *ecs_context = nullptr;
    Entity *camera_entity = nullptr;

    GeometryVertexFormat geometry_vertex_format;
    SelfContainedModelMaterials scene_materials_;

    std::shared_ptr<EnvironmentSystem> environment_system;
    std::shared_ptr<LightSystem> light_system;

    std::vector<PrimitiveAsset> scene_assets_;
    std::vector<StaticMeshNode> scene_nodes_;
    std::vector<int32_t> scene_root_nodes_;
    StaticMeshModelInstance model_instance_;
    StaticMeshModelInstance model_instance2_;
    uint32_t instance_count_ = 1;
    ModelMeta model_meta_;
    math::BoundingVolumes model_bounds_;
    bool model_bounds_valid_ = false;

    SkeletonAnimationComponent *skeleton_anim_ = nullptr;
    SkeletonAnimationComponent *skeleton_anim2_ = nullptr;
    SimpleLinesComponent *skeleton_lines_ = nullptr;
    Entity *skeleton_lines_entity_ = nullptr;
    math::Matrix4f skin_mesh_world_{1.0f};
    bool skin_mesh_world_valid_ = false;

public:
    ~SkinRenderApp() override
    {
        model_instance2_.Release();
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
            GLogError(u8"SkinRenderExample: 顶点格式创建失败");
            return false;
        }

        auto *graphics = GetGraphicsContext();
        if (!graphics)
        {
            GLogError(u8"SkinRenderExample: 无 GraphicsContext");
            return false;
        }

        if (!BuildSelfContainedModelMaterials(
                *graphics, hgl::ToOSString(ModelPackPath()), scene_materials_))
        {
            GLogError(u8"SkinRenderExample: 自包含材质装配失败");
            return false;
        }
        return true;
    }

    bool TryLoadModel()
    {
        hgl::OSString resolved;
        if (!hgl::scene::ResolveAssetPhysicalPath(hgl::ToOSString(ModelPackPath()), resolved) || resolved.IsEmpty())
        {
            GLogError(u8"SkinRenderExample: 场景资产不存在：%s", ModelPackPath());
            return false;
        }

        auto *device = GetDevice();
        auto *geo_registry = GetGeometryAssetRegistry();
        if (!device || !geo_registry)
        {
            GLogError(u8"SkinRenderExample: 无 Device/GeometryAssetRegistry");
            return false;
        }

        const OSString pack_path = resolved;
        const std::string path_str(hgl::ToStdString(resolved));
        const size_t slash = path_str.find_last_of("/\\");
        const OSString base_dir = slash == std::string::npos
            ? OSString()
            : hgl::ToOSString(path_str.substr(0, slash));

        if (!LoadModelAsPrimitiveAssets(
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
                static_cast<uint32_t>(scene_materials_.table.size()),
                &model_meta_))
        {
            GLogError(u8"SkinRenderExample: 模型装载失败");
            return false;
        }

        model_bounds_valid_ = model_meta_.bounds.valid;
        if (model_bounds_valid_)
        {
            model_bounds_.SetFromAABB(model_meta_.bounds.aabb);
        }
        // 骨架调试线需要与蒙皮网格共用同一模型节点变换（骨骼世界矩阵相对模型根）。
        skin_mesh_world_ = math::Matrix4f(1.0f);
        skin_mesh_world_valid_ = false;
        for (const StaticMeshNode &node : scene_nodes_)
        {
            if (!node.primitiveIndices.empty())
            {
                skin_mesh_world_ = node.worldMatrix;
                skin_mesh_world_valid_ = true;
                break;
            }
        }
        GLogInfo(u8"SkinRenderExample: loaded %s primitives=%d bounds=%d",
                 ModelPackPath(), static_cast<int>(scene_assets_.size()), model_bounds_valid_ ? 1 : 0);
        return true;
    }

    bool InitScene()
    {
        if (!ecs_context || scene_nodes_.empty())
            return false;

        StaticMeshModelInstance::Options options;
        options.mobility = hgl::ecs::Mobility::Static;
        options.material_rows = scene_materials_.bindings.data();
        options.material_row_count = static_cast<uint32_t>(scene_materials_.bindings.size());
        options.rows_by_material_index = true;

        if (!model_instance_.Instantiate(ecs_context, scene_assets_, scene_nodes_,
                                         scene_root_nodes_, options))
        {
            GLogError(u8"SkinRenderExample: 场景实例化失败");
            return false;
        }

        instance_count_ = 1;
        if (const char *v = getenv("SKR_INSTANCES"))
        {
            const int n = atoi(v);
            if (n > 1) instance_count_ = 2;
        }
        if (instance_count_ > 1)
        {
            StaticMeshModelInstance::Options options2 = options;
            options2.mobility = hgl::ecs::Mobility::Movable;
            if (!model_instance2_.Instantiate(ecs_context, scene_assets_, scene_nodes_,
                                              scene_root_nodes_, options2))
            {
                GLogError(u8"SkinRenderExample: 第二实例创建失败");
                return false;
            }
            ecs::TransformAccessor xform =
                ecs_context->Spatial().GetTransform(model_instance2_.GetRootTransform());
            if (xform.IsValid())
                xform.SetLocalPosition(glm::vec3(-1.0f, 1.0f, 0.0f));
        }

        scene_assets_.clear();
        scene_nodes_.clear();
        scene_root_nodes_.clear();
        return true;
    }

    bool TryInitSkeletonAnimation()
    {
        if (!ecs_context)
            return false;

        std::string dir;
        std::string stem;
        {
            hgl::OSString resolved;
            hgl::scene::ResolveAssetPhysicalPath(hgl::ToOSString(ModelPackPath()), resolved);
            const std::string physical(hgl::ToStdString(resolved));
            const size_t slash = physical.find_last_of("/\\");
            dir = slash == std::string::npos ? std::string() : physical.substr(0, slash);
            std::string filename = slash == std::string::npos ? physical : physical.substr(slash + 1);
            const size_t dot = filename.rfind('.');
            stem = dot == std::string::npos ? filename : filename.substr(0, dot);
        }

        OSString skeleton_path;
        OSString anim_path;
        {
            const std::string rel = dir + "/" + stem + ".Armature.skeleton";
            if (!asset_example::ResolveAssetPath(rel.c_str(), skeleton_path) &&
                !hgl::filesystem::FileExist(skeleton_path))
                return false;
        }
        {
            const std::string rel = dir + "/" + stem + ".anim0.anim";
            if (!asset_example::ResolveAssetPath(rel.c_str(), anim_path) &&
                !hgl::filesystem::FileExist(anim_path))
                return false;
        }

        if (!ecs_context->GetSystem<SkeletalAnimationSystem>())
        {
            if (!ecs_context->RegisterSystem<SkeletalAnimationSystem>())
            {
                GLogError(u8"SkinRenderExample: SkeletalAnimationSystem 注册失败");
                return false;
            }
        }

        const EntityID root_id = model_instance_.GetRootEntity();
        Entity *root = ecs_context->GetEntity(root_id);
        if (!root)
        {
            GLogError(u8"SkinRenderExample: 找不到模型根实体");
            return false;
        }

        skeleton_anim_ = root->AddComponent<SkeletonAnimationComponent>();
        if (!skeleton_anim_)
        {
            GLogError(u8"SkinRenderExample: SkeletonAnimationComponent 挂载失败");
            return false;
        }

        AnsiString err;
        if (!skeleton_anim_->InitializeFromFiles(skeleton_path, anim_path, &err))
        {
            GLogError(u8"SkinRenderExample: 骨架/动画加载失败: %s", err.c_str());
            skeleton_anim_ = nullptr;
            return false;
        }
        // 自检必须帧摘要可复现：冻结在固定动画相位，避免真实帧间隔导致姿态漂移。
        if (IsSelfCheckEnabled())
        {
            skeleton_anim_->playing = false;
            skeleton_anim_->current_time = skeleton_anim_->clip_duration * 0.25f;
            skeleton_anim_->UpdatePose();
        }

        if (instance_count_ > 1 && model_instance2_.GetRootEntity().IsValid())
        {
            Entity *root2 = ecs_context->GetEntity(model_instance2_.GetRootEntity());
            if (root2)
            {
                skeleton_anim2_ = root2->AddComponent<SkeletonAnimationComponent>();
                if (skeleton_anim2_ && skeleton_anim2_->InitializeFromFiles(skeleton_path, anim_path, &err))
                {
                    // 第二实例错开半个周期，验证调色板按实例独立且互不串扰。
                    if (IsSelfCheckEnabled())
                        skeleton_anim2_->playing = false;
                    skeleton_anim2_->current_time = skeleton_anim2_->clip_duration * 0.5f;
                    skeleton_anim2_->UpdatePose();
                }
                else
                {
                    GLogError(u8"SkinRenderExample: 第二实例骨架/动画加载失败");
                    skeleton_anim2_ = nullptr;
                }
            }
        }

        if (!getenv("SKR_NO_LINES"))
        {
            skeleton_lines_entity_ = ecs_context->CreateEntity<Entity>("SkeletonDebugLines");
            if (skeleton_lines_entity_)
                skeleton_lines_ = skeleton_lines_entity_->AddComponent<SimpleLinesComponent>();
        }

        return true;
    }

    void UpdateSkeletonDebugLines()
    {
        if (!skeleton_anim_ || !skeleton_lines_)
            return;

        skeleton_lines_->ClearLines();
        const ValueArray<float> &world = skeleton_anim_->joint_world_matrices;
        const int joints = skeleton_anim_->JointCount();
        if (world.GetCount() < joints * 16)
            return;

        const auto to_world = [this](const float *m)
        {
            const glm::vec4 p(m[12], m[13], m[14], 1.0f);
            const glm::vec4 q = skin_mesh_world_valid_
                ? skin_mesh_world_ * p
                : p;
            return math::Vector3f(q.x, q.y, q.z);
        };

        for (int j = 0; j < joints; ++j)
        {
            const int parent = skeleton_anim_->animator.GetJointParent(j);
            if (parent < 0 || parent >= joints)
                continue;

            const float *pj = world.GetData() + j * 16;
            const float *pp = world.GetData() + parent * 16;
            skeleton_lines_->AddLine(to_world(pp), to_world(pj), 3);
        }
        skeleton_lines_->RecalculateLocalBounds();
    }

    bool InitCamera()
    {
        if (!ecs_context->EnsureCameraSystem())
        {
            GLogError(u8"SkinRenderExample: CameraSystem 创建失败");
            return false;
        }

        camera_entity = ecs_context->CreateEntity<hgl::ecs::Entity>("MainCamera");
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);

        camera->control_mode = hgl::ecs::CameraControlMode::ViewModel;
        camera->yaw = 45.0f;
        camera->pitch = -15.0f;
        camera->viewport_info = GetViewportInfo();

        if (model_bounds_valid_)
        {
            hgl::ecs::CameraFraming::FocusCameraOnSphere(
                camera,
                model_bounds_.bsphere.center,
                model_bounds_.bsphere.radius > 0.0f ? model_bounds_.bsphere.radius : 1.0f);
        }
        else
        {
            camera->target = math::Vector3f(0.0f, 0.0f, 0.5f);
            camera->distance = 3.0f;
        }

        if (const char *v = getenv("SKR_DIST")) camera->distance = static_cast<float>(atof(v));
        if (const char *v = getenv("SKR_YAW")) camera->yaw = static_cast<float>(atof(v));
        if (const char *v = getenv("SKR_PITCH")) camera->pitch = static_cast<float>(atof(v));

        camera->is_main_camera = true;
        camera->matrix_dirty = true;
        return true;
    }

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

        light_system->SetMainLightDirection(math::Vector3f(0.2f, 0.7f, 0.68f));

        static bool s_dir_loaded = false;
        if (!s_dir_loaded)
        {
            int loaded = 0;
            int errors = 0;
            if (!environment_system->LoadEnvironmentDirectory(kEnvAssetDirectory, &loaded, &errors)
                || loaded < 1 || errors > 0)
            {
                GLogError(u8"SkinRenderExample: 环境预设目录加载失败：%ls", kEnvAssetDirectory);
                return false;
            }
            s_dir_loaded = true;
        }

        return environment_system->SetupSkyEnvironment(kSky34URI, hgl::ecs::SkyTechnique::CubeMap);
    }

    bool InitECS()
    {
        ecs_context = GetECSContext();
        if (!ecs_context)
        {
            GLogError(u8"SkinRenderExample: 无 ECSContext");
            return false;
        }

        if (!InitScene()) return false;
        if (!InitCamera()) return false;
        return true;
    }

public:
    bool OnInit() override
    {
        SetClearColor(Color4f(0.08f, 0.08f, 0.08f, 1.0f));

        if (!InitMaterial()) return false;
        if (!TryLoadModel()) return false;

        if (!InitECS()) return false;
        TryInitSkeletonAnimation();
        if (!InitEnvironmentControl()) return false;

        auto gpu_cull = ecs_context->GetSystem<GPUCullSystem>();
        if (!gpu_cull)
        {
            GLogError(u8"SkinRenderExample: GPUCullSystem 未注册");
            return false;
        }
        return true;
    }

    void OnTick(double delta_time) override
    {
        UpdateSkeletonDebugLines();
        (void)delta_time;
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<SkinRenderApp>(
        OS_TEXT("Skin Render - AssetPipeline"), argc, argv, 1280, 720);
}

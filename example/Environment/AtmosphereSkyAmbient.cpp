// AtmosphereSkyAmbient — 同一个 sky light 算法双用途演示
// ① 天空球向内显示（SkyMinimal——Position 方向即法线）
// ② 低画质间接光 ambient：物体世界法线采样同一算法（EvalSkyAtmosphere）
//    ——无 GI/IBL 探针时 sky ambient 参与 PBR 计算（indirect_sky_ambient）
//
// 天空实体与天光 provider 都**不再在此手工装配**：一句
// `EnvironmentSystem::SetupSkyEnvironment(OS_TEXT("env:@Sky34"), SkyTechnique::Atmosphere)`
// 就够了 —— 配方、几何体、顶点流、实体、provider 槽、SH9 兜底全由环境系统按
// 统一天空资产的 `[atmosphere]` 段决定。本示例因此只保留"要哪个档位 / 放哪些物体"这一层。
#include<hgl/app/WorkManager.h>
#include "../Shared/ExampleBoundedRun.h"
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/assets/GeometryPreset.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/ssbo/LitMaterialData.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/vulkan/assets/TextureAsset.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MaterialResolver.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<glm/gtx/quaternion.hpp>

#include<memory>
#include<vector>
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::mtl;


using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    // 材质数据行的唯一来源：一个 URI + 一个行号，材质数值全部在块文件里
    constexpr char   MATERIAL_DATA_URI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/atmosphere_sky_ambient";
    constexpr uint32 MATERIAL_DATA_ROW = 0;
}

namespace
{
    /// 统一天空资产（与 IBLEnvironment / showcase 同一份 sky_34）：本示例选
    /// Atmosphere 档，解析大气配方 `AtmosphereSkyAmbient.Sky` 配在资产
    /// `[atmosphere]` 段里，不再在示例代码中手工拼 `SkyEnvironmentConfig`。
    constexpr os_char kEnvAssetDirectory[] = OS_TEXT("ShaderLibrary/asset/environment");
    constexpr os_char kSky34URI[] = OS_TEXT("env:@Sky34");
}

namespace
{
    // 物体：发行矩阵（Position V3F + UV RG16F + Normal RG8——无切线）
    GeometryVertexFormat CreateMeshGeometryVertexFormat()
    {
        return GeometryVertexFormat{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2HF},
            {VertexSemantic::Normal,   VF_V2UN8},
        };
    }
}

class AtmosphereSkyAmbientApp : public WorkObject
{
private:

    ulre_example::BoundedRun bounded_run_{"ASA"};

    void Tick(double delta) override
    {
        bounded_run_.TickFrame();
        WorkObject::Tick(delta);
    }

    const bool IsDestroy() const override
    {
        return bounded_run_.ShouldExit() || WorkObject::IsDestroy();
    }

    ECSContext* ecs_context = nullptr;
    Entity* camera_entity = nullptr;

    struct MeshEntry
    {
        Geometry* geometry = nullptr;
        PrimitiveAsset asset{};
    };

    ::hgl::mtl::MaterialRecipe mesh_recipe{};
    scene::GlobalSSBOBinding material_data_ssbo_accessor{};

    std::shared_ptr<EnvironmentSystem> environment_system;   ///< 天空实体 + 天光 provider 的唯一装配者

    std::vector<std::unique_ptr<MeshEntry>> meshes;

private:

    bool InitMaterial()
    {
        if (!material_data_ssbo_accessor.IsValid())
            return false;

        const ::hgl::mtl::MaterialRecipe *loaded_recipe = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Environment/AtmosphereSkyAmbient.Lit");
        if (!loaded_recipe)
            return false;
        mesh_recipe = *loaded_recipe;
        if (!(mesh_recipe.material_ssbo_binding = material_data_ssbo_accessor).IsValid())
            return false;

        return true;
    }

    bool InitMaterialDataSSBO()
    {
        return GetMaterialDataBinding(MATERIAL_DATA_URI, MATERIAL_DATA_ROW, material_data_ssbo_accessor);
    }

    bool CreateRenderObjects()
    {
        using namespace inline_geometry;

        // ── 物体群（Lit——sky ambient 间接光）：私有缓冲 + 各自统一布局 ──
        //  天空球不在这里建：它由 `SetupSkyEnvironment()` 按 `SkyMode` 选几何体与顶点流。

        static const GeometryVertexFormat mesh_format = CreateMeshGeometryVertexFormat();

        static const char *mesh_uri[] =
        {
            "geo:builtin:sphere_48",
            "geo:builtin:cube",
            "geo:builtin:cone_low",
            "geo:builtin:torus_low",
            "geo:builtin:capsule",
        };

        static constexpr int mesh_count = int(sizeof(mesh_uri) / sizeof(mesh_uri[0]));

        for (int i = 0; i < mesh_count; ++i)
        {
            Geometry *geom = GetGeometry(mesh_uri[i], &mesh_format);
            if (!geom)
                return false;

            auto mesh = std::make_unique<MeshEntry>();
            mesh->geometry = geom;
            mesh->asset = PrimitiveAsset(geom, &mesh_recipe, PrimitiveType::Triangles);
            meshes.push_back(std::move(mesh));
        }

        return true;
    }

    /**
     * 天空 + 天光一行托管：`env:@Sky34` 的 Atmosphere 档。
     *
     * `[atmosphere]` 段给出解析大气配方（不吃任何贴图）⇒ 视觉天空走
     * `surface_sky_minimal`，天光 provider 自动选 `ambient_light_sky`
     * （同一算法采样世界法线）；SH9 由资产 `[sh9]` 段现算 —— 即使以后把
     * provider 热切到 `ambient_light_sh`，也已经有与太阳方向一致的系数，不会黑。
     */
    bool InitSkyEnvironment()
    {
        static bool s_dir_loaded = false;

        if (!s_dir_loaded)
        {
            int loaded = 0;
            int errors = 0;

            if (!environment_system->LoadEnvironmentDirectory(kEnvAssetDirectory, &loaded, &errors)
                || loaded < 1 || errors > 0)
            {
                GLogError(u8"[AtmosphereSkyAmbient] 环境预设目录加载失败：%ls", kEnvAssetDirectory);
                return false;
            }

            s_dir_loaded = true;
        }

        return environment_system->SetupSkyEnvironment(kSky34URI, SkyTechnique::Atmosphere);
    }

    bool InitSceneEntities()
    {
        // 天空球已由 `SetupSkyEnvironment()` 建成 `SkyEnvironment` 实体（含几何体与材质）

        // 物体群（环绕分布——法线方向各不相同 → sky ambient 方向采样差异可见）
        const size_t count = meshes.size();
        size_t index = 0;

        for (auto& mesh_ptr : meshes)
        {
            auto* rm = mesh_ptr.get();

            auto* entity = ecs_context->CreateEntity<Entity>("Mesh_" + std::to_string(index));
            auto transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
            auto primitive_comp = entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(entity);
            hgl::ecs::MaterialData *material_data_comp = entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(entity);

            float angle = glm::radians(360.0f * static_cast<float>(index) / static_cast<float>(count));
            // 水平环绕（xz 平面圆上 5 点）+ 高度 1.0——位置互不重叠；
            // 绕 y 轴旋转（法线方向各不相同 → sky ambient 方向采样差异可见）
            glm::quat rotation = glm::angleAxis(-angle, glm::vec3(0.0f, 1.0f, 0.0f));
            glm::vec3 pos = glm::vec3(4.5f * glm::cos(angle), 1.0f, 4.5f * glm::sin(angle));

            transform.SetLocalPosition(pos);
            transform.SetLocalRotation(rotation);
            transform.SetLocalScale(glm::vec3(1.0f));
            transform.SetMobility(Mobility::Static);

            primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(primitive_comp->GetOwnerID())->SetPrimitiveAsset(&rm->asset);
            // 纹理已由配方声明（mesh_recipe.AddTexture），实体端不再重复绑定

            hgl::ecs::MaterialData::MaterialDataAuthoringResource mesh_struct{};
            mesh_struct = material_data_ssbo_accessor;
            material_data_comp->SetDataResource(mesh_struct);
            // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删

            ++index;
        }

        return true;
    }

    bool InitECS()
    {
        ecs_context = GetECSContext();
        if (!ecs_context)
            return false;

        environment_system = ecs_context->GetSystem<EnvironmentSystem>();
        if (!environment_system)
            environment_system = ecs_context->RegisterSystem<EnvironmentSystem>();
        if (!environment_system)
            return false;

        auto light_system = ecs_context->GetSystem<LightSystem>();
        if (!light_system)
            light_system = ecs_context->RegisterSystem<LightSystem>();
        if (!light_system)
            return false;

        // T6b：光源 = **世界私有光源行 0** —— sky dome 显示与物体 ambient 采样都从这一行取光
        //（天空只留外观：底色/光晕色，走本世界的 env profile）。
        {
            const glm::vec3 sun_dir = glm::normalize(glm::vec3(0.35f, 0.55f, 0.76f));
            light_system->SetMainLightDirection(math::Vector3f(sun_dir.x, sun_dir.y, sun_dir.z));
        }

        if (!InitSkyEnvironment())
            return false;

        if (!InitSceneEntities())
            return false;

        return true;
    }

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        // 相机 = **世界级资源**：经世界访问器创建/取回（实体只是宿主），不直取组件
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);

        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f);
        camera->distance = 10.0f;   // 在天空球（半径 256）内——看到物体 + 天空背景
        camera->yaw = 30.0f;
        camera->pitch = -15.0f;
        camera->is_main_camera = true;
        camera->matrix_dirty = true;

        camera->viewport_info = GetViewportInfo();

        return true;
    }

public:

    ~AtmosphereSkyAmbientApp()
    {
        // 只放弃示例侧观察引用；几何由 GeometryAssetRegistry 统一清理。
        meshes.clear();
    }

    bool Init() override
    {
        if (!InitMaterialDataSSBO())
            return false;

        if (!InitMaterial())
            return false;

        if (!CreateRenderObjects())
            return false;

        ecs_context = GetECSContext();
        if (!ecs_context)
            return false;

        if (!InitECS())
            return false;

        if (!InitCamera())
            return false;

        return true;
    }
};

int os_main(int argc, os_char** argv)
{
    return RunFramework<AtmosphereSkyAmbientApp>(OS_TEXT("AtmosphereSkyAmbient"), argc, argv, 1280, 720);
}

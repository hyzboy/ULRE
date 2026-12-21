#include<hgl/app/WorkManager.h>
#include "../Shared/ExampleBoundedRun.h"
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/assets/GeometryPreset.h>
#include<hgl/scene/geo/GeometryBufferPool.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/scene/ssbo/LitMaterialData.h>
#include<hgl/scene/vulkan/assets/TextureAsset.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<glm/gtx/quaternion.hpp>

#include<vector>
#include<memory>
#include<cstring>
#include<string>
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
        "mtldata:pack(ShaderLibrary):asset/material_data/full_precision_lit_meshes";
    constexpr uint32 MATERIAL_DATA_ROW = 0;
}

namespace
{
    GeometryVertexFormat CreateStandardGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2F},
            {VertexSemantic::Normal,   VF_V3F},
        };
        return gvf;
    }
}

class FullPrecisionLitMeshesApp : public WorkObject
{
private:

    struct MeshEntry
    {
        Geometry* geometry = nullptr;
        // Geometry 由 GeometryAssetRegistry 唯一持有，本结构只做观察（勿在此 delete）
        PrimitiveAsset asset{};
    };

    ECSContext* ecs_context = nullptr;
    Entity* camera_entity = nullptr;

    ::hgl::mtl::MaterialRecipe mesh_recipe{};
    scene::GlobalSSBOBinding material_data_ssbo_accessor{};
    GeometryBufferPool* mesh_pool = nullptr;

    MeshEntry* floor_mesh = nullptr;

    std::vector<std::unique_ptr<MeshEntry>> meshes;

    ulre_example::BoundedRun bounded_run_{"FPLM"};

    void Tick(double delta) override
    {
        bounded_run_.TickFrame();
        WorkObject::Tick(delta);
    }

    const bool IsDestroy() const override
    {
        return bounded_run_.ShouldExit() || WorkObject::IsDestroy();
    }

private:

    bool InitMaterial()
    {
        if (!material_data_ssbo_accessor)
            return false;
        const ::hgl::mtl::MaterialRecipe *loaded_recipe = GetRecipe("rcp:pack(res):asset/recipe/Examples/Material/06c.FullPrecisionLit.Lit");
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

    bool InitGeometryBufferPool()
    {
        auto *geometry_manager = GetManager<GeometryManager>();
        if (!geometry_manager)
            return false;

        // 借用设备级共享顶点池：关闭时先清几何资产，再由 GeometryManager 释放池。
        mesh_pool = geometry_manager->CreateGeometryBufferPool(
            CreateStandardGeometryVertexFormat());
        if (!mesh_pool)
            return false;

        if (!mesh_pool->Init(HGL_SIZE_1MB, HGL_SIZE_1MB, IndexType::U32))
            return false;

        return true;
    }

    MeshEntry* CreateMeshEntry(Geometry* geometry)
    {
        if (!geometry)
            return nullptr;

        auto mesh = std::make_unique<MeshEntry>();
        mesh->geometry = geometry;
        mesh->asset = PrimitiveAsset(geometry, &mesh_recipe, PrimitiveType::Triangles);

        MeshEntry* result = mesh.get();
        meshes.push_back(std::move(mesh));

        return result;
    }

    bool CreateGeometryMesh()
    {
        using namespace inline_geometry;

        // 共享顶点池：一批几何写进同一个 GeometryBufferPool
        GeometryCreater pc(mesh_pool);
        SharedCreaterScope scope(GetGeometryAssetRegistry(), &pc);

        {
            auto geom = GetGeometry("geo:builtin:plane_square");
            if (!geom)
                return false;

            floor_mesh = CreateMeshEntry(geom);
            if (!floor_mesh)
                return false;
        }

        {
            auto geom = GetGeometry("geo:builtin:sphere_64");
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }

        {
            auto geom = GetGeometry("geo:builtin:dome_64");
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }

        {

            auto geom = GetGeometry("geo:builtin:cone");
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }

        {

            auto geom = GetGeometry("geo:builtin:cylinder_big");
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }

        {

            auto geom = GetGeometry("geo:builtin:torus_ring");
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }

        {

            auto geom = GetGeometry("geo:builtin:hollow_cylinder_big");
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }

        {

            auto geom = GetGeometry("geo:builtin:hex_sphere");
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }

        {

            auto geom = GetGeometry("geo:builtin:capsule");
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }

        {

            auto geom = GetGeometry("geo:builtin:tapered_capsule");
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }

        {

            auto geom = GetGeometry("geo:builtin:cube");
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }

        {

            auto geom = GetGeometry("geo:builtin:frustum");
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }

#if 0    // Arrow is not part of the *.geo.toml shape schema yet
        {

            auto geom = create_geometry([&](GeometryCreater* pc)
            {
                return CreateArrow(pc, &aci);
            });
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }
#endif

#if 0    // PipeElbow is not part of the *.geo.toml shape schema yet
        {

            auto geom = create_geometry([&](GeometryCreater* pc)
            {
                return CreatePipeElbow(pc, &peci);
            });
            if (!geom || !CreateMeshEntry(geom))
                return false;
        }
#endif

        return true;
    }

    bool InitSceneEntities()
    {
        if (!ecs_context || !floor_mesh)
            return false;

        {
            auto* entity = ecs_context->CreateEntity<Entity>("Floor");
            auto transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
            auto primitive_comp = entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(entity);
            hgl::ecs::MaterialData *material_data_comp = entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(entity);

            transform.SetLocalPosition(glm::vec3(0.0f, 0.0f, 0.0f));
            transform.SetLocalRotation(glm::angleAxis(glm::radians(45.0f), glm::vec3(0.0f, 0.0f, 1.0f)));
            transform.SetLocalScale(glm::vec3(1.0f, 1.0f, 1.0f));
            transform.SetMobility(Mobility::Static);

            primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(primitive_comp->GetOwnerID())->SetPrimitiveAsset(&floor_mesh->asset);
            // 纹理已由配方声明（mesh_recipe.AddTexture），实体端不再重复绑定
            hgl::ecs::MaterialData::MaterialDataAuthoringResource floor_struct{};
            floor_struct = material_data_ssbo_accessor;
            material_data_comp->SetDataResource(floor_struct);
            // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删
        }

        const size_t total = meshes.size();
        const size_t mesh_count = total > 1 ? (total - 1) : 1;
        size_t index = 0;

        for (auto& mesh_ptr : meshes)
        {
            auto* rm = mesh_ptr.get();
            if (!rm || rm == floor_mesh)
                continue;

            auto* entity = ecs_context->CreateEntity<Entity>("Mesh_" + std::to_string(index));
            auto transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
            auto primitive_comp = entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(entity);
            hgl::ecs::MaterialData *material_data_comp = entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(entity);

            float angle = glm::radians(360.0f * static_cast<float>(index) / static_cast<float>(mesh_count));
            glm::quat rotation = glm::angleAxis(angle, glm::vec3(0.0f, 0.0f, 1.0f));
            glm::vec3 pos = glm::rotate(rotation, glm::vec3(6.5f, 0.0f, 0.0f));

            transform.SetLocalPosition(pos);
            transform.SetLocalRotation(rotation);
            transform.SetLocalScale(glm::vec3(1.0f, 1.0f, 1.0f));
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

    bool InitScene()
    {
        ecs_context = GetECSContext();
        if (!ecs_context)
            return false;

        if (!InitGeometryBufferPool())
            return false;

        if (!CreateGeometryMesh())
            return false;

        return InitSceneEntities();
    }

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        // 相机 = **世界级资源**：经世界访问器创建/取回（实体只是宿主），不直取组件
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);

        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance = 14.0f;
        camera->yaw = 45.0f;
        camera->pitch = -20.0f;
        camera->is_main_camera = true;
        camera->matrix_dirty = true;

        camera->viewport_info = GetViewportInfo();

        return true;
    }

public:
    bool Init() override
    {
        SetClearColor(Color4f(0.18f, 0.18f, 0.20f, 1.0f));

        if (!InitMaterialDataSSBO())
            return false;

        if (!InitMaterial())
            return false;

        if (!InitScene())
            return false;

        if (!InitCamera())
            return false;

        return true;
    }
};

int os_main(int argc, os_char** argv)
{
    return RunFramework<FullPrecisionLitMeshesApp>(OS_TEXT("Standard Meshes (Full Precision Vertex Format)"), argc, argv, 1280, 720);
}

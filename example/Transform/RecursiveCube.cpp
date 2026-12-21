// Recursive Cube (ECS)
//
// This example places a base cube at origin and spawns 6 independent chains.
// Each chain moves outward along a face normal by the parent cube size,
// then places a child cube with 0.9x scale. Repeats for 10 layers.

#include<hgl/app/WorkManager.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/color/Color.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>

#include<memory>
#include<cstring>
#include<random>
#include<vector>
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
        "mtldata:pack(ShaderLibrary):asset/material_data/recursive_cube";
    constexpr uint32 MATERIAL_DATA_ROW = 0;
}

namespace
{
    GeometryVertexFormat CreateGizmo3DGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::Normal,   VF_V3F},
        };
        return gvf;
    }
}

class RecursiveCubeApp:public WorkObject
{
private:
    ECSContext *ecs_context = nullptr;
    Entity *camera_entity = nullptr;

    ::hgl::mtl::MaterialRecipe cube_recipe{};
    PrimitiveAsset             cube_asset{};
    scene::GlobalSSBOBinding mtl_data_ssbo_accessor{};

    Geometry *geometry = nullptr;
    struct CubeNode
    {
        hgl::ecs::TransformAccessor transform;
        glm::vec3 axis{0.0f, 1.0f, 0.0f};
        float max_angle_deg = 0.0f;
        float angle_deg = 0.0f;
        float speed_deg = 0.0f;
        int dir = 1;
    };
    std::vector<CubeNode> nodes;

    static constexpr int kMaxDepth = 20;
    static constexpr float kChildScale = 0.99f;
    static constexpr float kMinAngleDeg = 18.0f;
    static constexpr float kMaxAngleDeg = 55.0f;
    static constexpr float kMinSpeed = 2.0f;
    static constexpr float kMaxSpeed = 4.0f;
    static constexpr float kStepScale = 1.1f;

    std::mt19937 rng{std::random_device{}()};
    std::uniform_real_distribution<float> unit_dist{0.0f, 1.0f};

private:
    glm::vec3 RandomAxis()
    {
        glm::vec3 v(unit_dist(rng) * 2.0f - 1.0f, unit_dist(rng) * 2.0f - 1.0f, unit_dist(rng) * 2.0f - 1.0f);
        float len2 = glm::dot(v, v);
        if (len2 < 1e-6f)
            return glm::vec3(0.0f, 1.0f, 0.0f);
        return glm::normalize(v);
    }

    float RandomAngleDeg()
    {
        return kMinAngleDeg + (kMaxAngleDeg - kMinAngleDeg) * unit_dist(rng);
    }

    float RandomSpeed()
    {
        return kMinSpeed + (kMaxSpeed - kMinSpeed) * unit_dist(rng);
    }

    void RandomizeNode(CubeNode &node)
    {
        node.axis = RandomAxis();
        node.max_angle_deg = RandomAngleDeg();
        node.speed_deg = RandomSpeed();
        node.angle_deg = 0.0f;
        node.dir = 1;
    }

private:
    bool InitMaterial()
    {
        if (!geometry)
            return false;

        if (!GetMaterialDataBinding(MATERIAL_DATA_URI, MATERIAL_DATA_ROW, mtl_data_ssbo_accessor))
            return false;

        const ::hgl::mtl::MaterialRecipe *loaded_recipe = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Transform/RecursiveCube.DebugNormalColor");
        if (!loaded_recipe)
            return false;
        cube_recipe = *loaded_recipe;
        cube_recipe.material_ssbo_binding = mtl_data_ssbo_accessor;

        cube_asset = PrimitiveAsset(geometry, &cube_recipe, PrimitiveType::Triangles);

        return true;
    }
    bool CreateCubeGeometry()
    {
        using namespace inline_geometry;

        auto *device = GetDevice();
        if (!device)
            return false;

        const GeometryVertexFormat geometry_vertex_format = CreateGizmo3DGeometryVertexFormat();
        geometry = GetGeometry("geo:builtin:cube", &geometry_vertex_format);
        if (!geometry)
            return false;

        return true;
    }

    Entity *CreateCubeEntity(const glm::vec3 &local_pos,
                             float scale,
                             const char *name,
                             bool animate,
                             EntityID parent_id)
    {
        if (!ecs_context || !geometry)
            return nullptr;

        auto *entity = ecs_context->CreateEntity<Entity>(name);
        auto transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
        if (parent_id.IsValid())
            transform.SetParent(ecs_context->Spatial().GetTransformID(parent_id));
        transform.SetLocalPosition(local_pos);
        transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        transform.SetLocalScale(glm::vec3(scale, scale, scale));
        transform.SetMobility(animate ? Mobility::Movable : Mobility::Static);

        auto primitive_comp = entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(entity);
        hgl::ecs::MaterialData *material_data_comp = entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(entity);
        primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(primitive_comp->GetOwnerID())->SetPrimitiveAsset(&cube_asset);
        if (mtl_data_ssbo_accessor.IsValid())
        {
            hgl::ecs::MaterialData::MaterialDataAuthoringResource cube_struct{};
            cube_struct = mtl_data_ssbo_accessor;
            material_data_comp->SetDataResource(cube_struct);
        }
        // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删

        if (animate)
        {
            CubeNode node;
            node.transform = transform;
            RandomizeNode(node);
            nodes.push_back(node);
        }

        return entity;
    }

    bool SpawnChain(const glm::vec3 &dir,
                    int depth,
                    Entity *parent,
                    float size,
                    const std::string &name_prefix)
    {
        if (depth <= 0)
            return true;

        float child_size = size * kChildScale;
        glm::vec3 local_pos = dir * (size * kStepScale);

        std::string name = name_prefix + "_" + std::to_string(depth);
        EntityID parent_id = parent ? parent->GetEntityID() : EntityID();
        Entity *child = CreateCubeEntity(local_pos, child_size, name.c_str(), true, parent_id);
        if (!child)
            return false;

        return SpawnChain(dir, depth - 1, child, child_size, name_prefix);
    }

    bool InitECS()
    {
        ecs_context = GetECSContext();

        if (!ecs_context)
            return false;

        // Base cube at origin
        Entity *root = CreateCubeEntity(glm::vec3(0.0f, 0.0f, 0.0f), 1.0f, "RootCube", false, EntityID());
        if (!root)
            return false;

        const glm::vec3 dirs[6] = {
            glm::vec3(1.0f, 0.0f, 0.0f),
            glm::vec3(-1.0f, 0.0f, 0.0f),
            glm::vec3(0.0f, 1.0f, 0.0f),
            glm::vec3(0.0f, -1.0f, 0.0f),
            glm::vec3(0.0f, 0.0f, 1.0f),
            glm::vec3(0.0f, 0.0f, -1.0f),
        };

        const char *names[6] = {"PosX", "NegX", "PosY", "NegY", "PosZ", "NegZ"};

        for (int i = 0; i < 6; ++i)
        {
            if (!SpawnChain(dirs[i], kMaxDepth, root, 1.0f, names[i]))
                return false;
        }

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
        camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance = 18.0f;
        camera->yaw = 45.0f;
        camera->pitch = -25.0f;
        camera->is_main_camera = true;
        camera->matrix_dirty = true;

        camera->viewport_info = GetViewportInfo();

        return true;
    }

public:
    ~RecursiveCubeApp()
    {
        // geometry 由 GeometryAssetRegistry 持有，此处不再 delete，也不交给 GeometryManager。
    }

    bool Init() override
    {
        SetClearColor(Color4f(0.1f, 0.1f, 0.1f, 1.0f));

        if (!CreateCubeGeometry())
            return false;

        if (!InitMaterial())
            return false;

        if (!InitECS())
            return false;

        if (!InitCamera())
            return false;

        return true;
    }

    void Tick(double delta_time) override
    {
        if(delta_time>10)        //第一次时间会超大
        {
            delta_time=1;
        }

        for (auto &node : nodes)
        {
            if (!node.transform.IsValid())
                continue;

            node.angle_deg += node.dir * node.speed_deg * static_cast<float>(delta_time);
            if (node.angle_deg >= node.max_angle_deg)
            {
                node.angle_deg = node.max_angle_deg;
                node.dir = -1;
            }
            else if (node.angle_deg <= 0.0f)
            {
                node.angle_deg = 0.0f;
                RandomizeNode(node);
            }

            const float angle_rad = glm::radians(node.angle_deg);
            node.transform.SetLocalRotation(glm::angleAxis(angle_rad, node.axis));
        }

        WorkObject::Tick(delta_time);
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<RecursiveCubeApp>(OS_TEXT("Recursive Cube"), argc, argv, 1280, 720);
}

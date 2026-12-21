// 该范例主要演示使用ECS架构，在一个材质下使用不同结构体行传递颜色参数绘制三角形
// 并依赖RenderCollector中的自动合并功能，让同一材质下所有不同颜色的对象一次渲染完成
// This example demonstrates using different material rows under one material with ECS architecture
//
// 本范例展示了：
// 1. 使用ECS架构创建多个实体
// 2. 每个实体使用不同的结构体行（不同颜色）
// 3. 所有实体共享同一个Geometry（顶点数据）
// 4. RenderCollector自动合并相同Material的不同结构体行进行批量渲染
// 5. 示例通过多个材质数据访问器保留不同的 EmissiveSurface 行

#include<hgl/app/WorkManager.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/color/Color.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>

#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>

// 引入几何创建器
#include<hgl/scene/geo/GeometryCreater.h>

// 引入ECS相关头文件
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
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
    GeometryVertexFormat CreateAutoMergeGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V2F},
        };
        return gvf;
    }
}

constexpr uint32_t VERTEX_COUNT=3;

constexpr float position_data[VERTEX_COUNT*2]=
{
     0.0,  0.0,
    -0.1,  0.9,
     0.1,  0.9
};

constexpr uint DRAW_OBJECT_COUNT=12;
constexpr double TRI_ROTATE_ANGLE=360.0/DRAW_OBJECT_COUNT;

namespace
{
    // 材质数据行的唯一来源：一个 URI + 行号，材质数值全部在块文件里
    constexpr char MATERIAL_DATA_URI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/auto_merge_material_instance";
    constexpr uint32_t MATERIAL_DATA_ROW = 0;
}

//#define USE_MATERIAL_FILE   true        //是否使用材质文件

class AutoMergeMaterialInstanceApp:public WorkObject
{
private:

    // ECS组件
    ECSContext* ecs_world = nullptr;   // 由默认 ECSContext 统一维护

    // 传统渲染资源
    Geometry* geometry = nullptr;
    ::hgl::mtl::MaterialRecipe triangle_recipe{};
    PrimitiveAsset triangle_asset{};

    // MI 结构体 SSBO：每行来自数据块文件，代码里只有基行 + 序号
    scene::GlobalSSBOBinding triangle_data_accessors[DRAW_OBJECT_COUNT]{};

    // 每个三角形的数据
    struct TriangleData
    {
        Entity* entity;
    };

    TriangleData triangles[DRAW_OBJECT_COUNT];

private:
    bool InitRecipe()
    {
        if (!geometry
         || !triangle_data_accessors[0])
            return false;

        const ::hgl::mtl::MaterialRecipe *loaded_recipe =
            GetRecipe("rcp:pack(res):asset/recipe/Examples/Instancing/AutoMergeMaterialData.PureColor");
        if (!loaded_recipe)
            return false;
        triangle_recipe = *loaded_recipe;
        if (!(triangle_recipe.material_ssbo_binding = triangle_data_accessors[0]).IsValid())
            return false;

        triangle_asset = PrimitiveAsset(geometry, &triangle_recipe, PrimitiveType::Triangles);


        return true;
    }

    bool CreateGeometry()
    {
        auto* device = GetDevice();
        auto* buffer_manager = GetManager<BufferManager>();
        auto* geometry_registry = GetGeometryAssetRegistry();
        if (!device || !buffer_manager || !geometry_registry)
            return false;

        GeometryCreater pc(device, CreateAutoMergeGeometryVertexFormat(), buffer_manager);
        pc.Init("Triangle", VERTEX_COUNT);   // 非索引几何：无 IBO（gl_VertexIndex 直通）
        if (!pc.WriteVertexAttribBuffer(VAN::Position, VF_V2F, position_data))
            return false;

        geometry = pc.Create();

        if (!geometry)
        {
            std::cout << "[AutoMergeMaterialInstanceApp::InitGeometry] ERROR: Failed to create geometry!" << std::endl;
            return false;
        }

        std::cout << "[AutoMergeMaterialInstanceApp::InitGeometry] Created geometry: " << (void*)geometry << std::endl;

        geometry = geometry_registry->AdoptRuntimeGeometry(geometry, U8String(u8"runtime:AutoMergeMaterialInstance"), "[AutoMergeMaterialInstance]");
        if (!geometry) return false;

        return true;
    }

    bool InitECS()
    {
        // === 步骤1: 获取ECS世界 ===
        ecs_world = GetECSContext();
        if (!ecs_world)
        {
            std::cout << "[AutoMergeMaterialInstanceApp::InitECS] ERROR: Failed to get ECS context!" << std::endl;
            return false;
        }

        std::cout << "[AutoMergeMaterialInstanceApp::InitECS] Got ECS context: " << (void*)ecs_world << std::endl;

        // === 步骤2: 创建12个三角形实体，每个使用不同的结构体行 ===
        for (uint i = 0; i < DRAW_OBJECT_COUNT; i++)
        {
            // 创建实体
            triangles[i].entity = ecs_world->CreateEntity<Entity>("ColoredTriangle_" + std::to_string(i));

            // === 步骤3: 添加变换（Transform） ===
            // 每个三角形有不同的旋转角度
            auto transform = ecs_world->Spatial().GetTransform(ecs_world->Spatial().CreateTransform(triangles[i].entity->GetEntityID(), Mobility::Static));

            // 计算旋转角度
            double rad = deg2rad(TRI_ROTATE_ANGLE * i);

            // 使用四元数设置旋转（绕Z轴）
            glm::quat rotation = glm::angleAxis((float)rad, glm::vec3(0.0f, 0.0f, 1.0f));

            transform.SetLocalPosition(glm::vec3(0.0f, 0.0f, 0.0f));
            transform.SetLocalRotation(rotation);
            transform.SetLocalScale(glm::vec3(1.0f, 1.0f, 1.0f));

            // 设置为静态对象
            transform.SetMobility(Mobility::Static);

            std::cout << "[AutoMergeMaterialInstanceApp::InitECS] Entity[" << i << "] rotation angle: " << (TRI_ROTATE_ANGLE * i) << " degrees" << std::endl;

            // === 步骤4: 建几何资产组件 GeometryData ===
            // 每个实体共享同一 PrimitiveAsset，颜色来自不同结构体行
            auto primitive_comp = triangles[i].entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(triangles[i].entity);
            hgl::ecs::MaterialData *material_data_comp = triangles[i].entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(triangles[i].entity);
            primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(primitive_comp->GetOwnerID())->SetPrimitiveAsset(&triangle_asset);
            hgl::ecs::MaterialData::MaterialDataAuthoringResource tri_struct{};
            tri_struct = triangle_data_accessors[i];
            material_data_comp->SetDataResource(tri_struct);
            // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删

            std::cout << "[AutoMergeMaterialInstanceApp::InitECS] Entity[" << i << "] setup complete" << std::endl;
        }

        std::cout << "[AutoMergeMaterialInstanceApp::InitECS] === ECS Setup Complete ===" << std::endl;
        std::cout << "[AutoMergeMaterialInstanceApp::InitECS] Created " << DRAW_OBJECT_COUNT << " entities" << std::endl;
        std::cout << "[AutoMergeMaterialInstanceApp::InitECS] Each entity uses a different struct row (different color)" << std::endl;
        std::cout << "[AutoMergeMaterialInstanceApp::InitECS] RenderCollector will automatically merge them into batches" << std::endl;
        std::cout << "[AutoMergeMaterialInstanceApp::InitECS] ShaderProgram index tables are bound by strict SSBOType+ssbo_id routing" << std::endl;

        return true;
    }

    /**
     * 从数据块文件取 EmissiveSurface 行（块内相邻行 = 基行 + 序号）。
     */
    bool InitMISSBO()
    {
        if (!ecs_world)
            ecs_world = GetECSContext();
        if (!ecs_world)
            return false;

        scene::GlobalSSBOBinding first{};
        if (!GetMaterialDataBinding(MATERIAL_DATA_URI, MATERIAL_DATA_ROW, first))
            return false;

        for (uint i = 0; i < DRAW_OBJECT_COUNT; i++)
        {
            triangle_data_accessors[i] = first.RowOffset(i);
            triangles[i].entity = nullptr;
        }

        return true;
    }

public:
    bool Init() override
    {
        SetClearColor(Color4f(0.2f, 0.2f, 0.2f, 1.0f));

        std::cout << "[AutoMergeMaterialInstanceApp::Init] === Initializing Application ===" << std::endl;

        if (!CreateGeometry())
        {
            std::cout << "[AutoMergeMaterialInstanceApp::Init] ERROR: InitGeometry failed!" << std::endl;
            return false;
        }

        if (!InitMISSBO())
        {
            std::cout << "[AutoMergeMaterialInstanceApp::Init] ERROR: InitMISSBO failed!" << std::endl;
            return false;
        }

        if (!InitRecipe())
        {
            std::cout << "[AutoMergeMaterialInstanceApp::Init] ERROR: InitRecipe failed!" << std::endl;
            return false;
        }

        if (!InitECS())
        {
            std::cout << "[AutoMergeMaterialInstanceApp::Init] ERROR: InitECS failed!" << std::endl;
            return false;
        }

        std::cout << "[AutoMergeMaterialInstanceApp::Init] === Initialization Complete ===" << std::endl;

        return true;
    }

    ~AutoMergeMaterialInstanceApp()
    {
    }
};//class AutoMergeMaterialInstanceApp:public WorkObject

int os_main(int argc, os_char** argv)
{
    return RunFramework<AutoMergeMaterialInstanceApp>(OS_TEXT("Auto Merge ShaderProgram Instance"), argc, argv, 1024, 1024);
}

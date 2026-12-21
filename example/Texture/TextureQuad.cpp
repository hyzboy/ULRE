// 画一个带纹理的四边形 (ECS)
#include<hgl/app/WorkManager.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/ecs/support/pipeline/RenderableBuilder.h>

// ECS headers
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<memory>

#include "../Shared/ExampleBoundedRun.h"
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
    GeometryVertexFormat CreatePureTexture2DGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V2F},
            {VertexSemantic::TexCoord, VF_V2F},
        };
        return gvf;
    }
}

constexpr uint32_t VERTEX_COUNT=4;
constexpr uint32_t INDEX_COUNT=6;

constexpr float position_data[VERTEX_COUNT][2]=
{
    {-1, -1},
    { 1, -1},
    { 1,  1},
    {-1,  1},
};

constexpr float tex_coord_data[VERTEX_COUNT][2]=
{
    {0,0},
    {1,0},
    {1,1},
    {0,1}
};

// 两个三角形（绕序与原 Fan 装配一致——(0,1,2),(0,2,3)，顶点复用）
constexpr uint16_t index_data[INDEX_COUNT]=
{
    0, 1, 2,
    0, 2, 3,
};

class TextureQuadApp:public WorkObject
{
private:

    ECSContext *        ecs_world           = nullptr;
    Entity *            quad_entity         = nullptr;

    const ::hgl::mtl::MaterialRecipe *quad_recipe = nullptr;
    PrimitiveAsset      quad_asset{};

private:

    bool InitMaterial()
    {
        quad_recipe = GetRecipe("rcp:pack(res):asset/recipe/TextureQuad");
        return quad_recipe != nullptr;
    }

    bool InitVBO()
    {
        auto* device = GetDevice();
        auto* buffer_manager = GetManager<BufferManager>();
        auto* geometry_registry = GetGeometryAssetRegistry();
        if (!device || !buffer_manager || !geometry_registry)
            return false;

        GeometryCreater pc(device, CreatePureTexture2DGeometryVertexFormat(), buffer_manager);
        pc.Init("TextureQuad", VERTEX_COUNT, INDEX_COUNT);
        if (!pc.WriteVertexAttribBuffer(VAN::Position, VF_V2F, position_data) ||
            !pc.WriteVertexAttribBuffer(VAN::TexCoord, VF_V2F, tex_coord_data) ||
            !pc.WriteIBO(index_data))
            return false;

        auto* geometry = pc.Create();
        if (!geometry)
            return false;
        geometry = geometry_registry->AdoptRuntimeGeometry(geometry, U8String(u8"runtime:TextureQuad"), "[TextureQuad]");
        if (!geometry) return false;
        quad_asset = PrimitiveAsset(geometry, quad_recipe, PrimitiveType::Triangles);

        return(true);
    }

    bool InitECS()
    {
        ecs_world = GetECSContext();
        if(!ecs_world)
            return false;

        quad_entity = RenderableBuilder(ecs_world, "TextureQuad")
            .WithTransform(glm::vec3(0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f),
                           glm::vec3(1.0f), Mobility::Static)
            .WithPrimitiveAsset(&quad_asset)
            .Build();
        if (!quad_entity)
            return false;

        // 纹理与渲染配置来自 TextureQuad.recipe.toml；实体端无需重复绑定。
        // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删

        return true;
    }

public:
    bool Init() override
    {
        if(!InitMaterial())
            return(false);

        if(!InitVBO())
            return(false);

        if(!InitECS())
            return(false);

        return(true);
    }

    /// 定帧退出（冒烟/CI 用）：`TQ_FRAMES` 或全局 `ULRE_EXAMPLE_FRAMES`。
    /// 只提交退出意图，帧循环由 `WorkManager::Run` 在安全帧边界结束，之后照常走
    /// `PrepareClose → 析构 → Close` 的完整关闭仲裁（绝不在此终结进程）。
    void Tick(double delta_time) override
    {
        WorkObject::Tick(delta_time);

        bounded_run_.TickFrame();

        if (bounded_run_.ShouldExit())
            RequestExit(0);
    }

private:

    ulre_example::BoundedRun bounded_run_{"TQ"};
};//class TextureQuadApp:public WorkObject

int os_main(int argc,os_char **argv)
{
    return RunFramework<TextureQuadApp>(OS_TEXT("Draw a quad with texture"),argc,argv,256,256);
}

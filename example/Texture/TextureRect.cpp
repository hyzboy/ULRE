// 画一个带纹理的矩形，2D模式专用 (ECS)

#include<hgl/app/WorkManager.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/mtl/MaterialResolver.h>

// ECS headers
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<memory>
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
    GeometryVertexFormat CreateRectTexture2DGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V2F},
            {VertexSemantic::TexCoord, VF_V2F},
        };
        return gvf;
    }
}

constexpr float position_data[12]=
{
    0,0,
    0,1,
    1,0,
    1,0,
    0,1,
    1,1
};

constexpr float tex_coord_data[12]=
{
    0,0,
    0,1,
    1,0,
    1,0,
    0,1,
    1,1
};

class TextureRectApp:public WorkObject
{
private:

    ECSContext *        ecs_world           = nullptr;
    Entity *            rect_entity         = nullptr;

    ::hgl::mtl::MaterialRecipe rect_recipe{};
    PrimitiveAsset      rect_asset{};

private:

    bool InitVBO()
    {
        auto* device = GetDevice();
        auto* buffer_manager = GetManager<BufferManager>();
        auto* geometry_registry = GetGeometryAssetRegistry();
        if (!device || !buffer_manager || !geometry_registry)
            return false;

        GeometryCreater pc(device, CreateRectTexture2DGeometryVertexFormat(), buffer_manager);
        pc.Init("TextureRect", 6);
        if (!pc.WriteVertexAttribBuffer(VAN::Position, VF_V2F, position_data) ||
            !pc.WriteVertexAttribBuffer(VAN::TexCoord, VF_V2F, tex_coord_data))
            return false;

        auto* geometry = pc.Create();
        if (!geometry)
            return false;
        geometry = geometry_registry->AdoptRuntimeGeometry(geometry, U8String(u8"runtime:TextureRect"), "[TextureRect]");
        if (!geometry) return false;
        const ::hgl::mtl::MaterialRecipe *loaded_recipe = GetRecipe("rcp:pack(res):asset/recipe/Examples/Texture/TextureRect.UnlitTexture");
        if (!loaded_recipe)
            return false;
        rect_recipe = *loaded_recipe;

        // 纹理由配方文件的 `[[textures]]` 声明（`file:res/image/lena.Tex2D`）；
        // 采样器由 Bindless 预设统一管理，材质侧不再持有。
        rect_asset = PrimitiveAsset(geometry, &rect_recipe, PrimitiveType::Triangles);

        return(true);
    }

    bool InitECS()
    {
        ecs_world = GetECSContext();
        if(!ecs_world)
            return false;

        rect_entity = ecs_world->CreateEntity<Entity>("TextureRect");
        auto rect_transform = ecs_world->Spatial().GetTransform(ecs_world->Spatial().CreateTransform(rect_entity->GetEntityID(), Mobility::Static));
        auto rect_primitive = rect_entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(rect_entity);
        // 材质授权记录（配方/绑定/行号的承载者，世界级旁表条目而非组件）——本示例的纹理绑定需要它存在
        rect_entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(rect_entity);

        rect_transform.SetLocalPosition(glm::vec3(0.0f, 0.0f, 0.0f));
        rect_transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        rect_transform.SetLocalScale(glm::vec3(1.0f, 1.0f, 1.0f));
        rect_transform.SetMobility(Mobility::Static);

        rect_primitive->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(rect_primitive->GetOwnerID())->SetPrimitiveAsset(&rect_asset);
        // 纹理已由配方文件声明（[[textures]] base_color），实体端不再重复绑定
        // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删

        return true;
    }

public:
    bool Init() override
    {
        if(!InitVBO())
            return(false);

        if(!InitECS())
            return(false);

        return(true);
    }
};//class TextureRectApp:public WorkObject

int os_main(int argc,os_char **argv)
{
    return RunFramework<TextureRectApp>(OS_TEXT("Draw a rectangle with texture"),argc,argv,256,256);
}

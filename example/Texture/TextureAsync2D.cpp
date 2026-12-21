// 全异步 2D 纹理展示：业务只声明 TextureHandle，读取/上传/就绪由 TextureStreamingSystem 自动驱动。

#include <hgl/app/WorkManager.h>
#include "../Shared/ExampleAppBase.h"
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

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
    GeometryVertexFormat MakeQuadFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V2F},
            {VertexSemantic::TexCoord, VF_V2F},
        };
        return gvf;
    }

    constexpr float kQuadPosition[12] = {0,0, 0,1, 1,0, 1,0, 0,1, 1,1};
    constexpr float kQuadTexCoord[12] = {0,0, 0,1, 1,0, 1,0, 0,1, 1,1};
}

class TextureAsync2DApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_world = nullptr;
    MaterialRecipe recipe{};
    PrimitiveAsset quad_asset{};
    TextureHandle texture_handle;
    bool logged_ready = false;
    bool logged_failed = false;

public:
    TextureAsync2DApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "TA2D";
        cfg.selfcheck_frame = 30u;
        cfg.dump_frame = 30u;
        SetupExampleConfig(cfg);
        if (example_perf_frames == 0u)
            example_perf_frames = 90u;
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.05f, 0.06f, 0.08f, 1.0f));

        auto *device = GetDevice();
        auto *buffer_manager = GetManager<BufferManager>();
        auto *geometry_registry = GetGeometryAssetRegistry();
        auto *tex_manager = GetManager<TextureManager>();
        ecs_world = GetECSContext();
        if (!device || !buffer_manager || !geometry_registry || !tex_manager || !ecs_world)
            return false;

        GeometryCreater pc(device, MakeQuadFormat(), buffer_manager);
        pc.Init("TextureAsync2DQuad", 6);
        if (!pc.WriteVertexAttribBuffer(VAN::Position, VF_V2F, kQuadPosition)
         || !pc.WriteVertexAttribBuffer(VAN::TexCoord, VF_V2F, kQuadTexCoord))
            return false;

        Geometry *geometry = geometry_registry->AdoptRuntimeGeometry(
            pc.Create(), U8String(u8"runtime:TextureAsync2D"), "[TextureAsync2D]");
        if (!geometry)
            return false;

        const MaterialRecipe *loaded = GetRecipe(
            "rcp:pack(res):asset/recipe/Examples/Texture/TextureRect.UnlitTexture");
        if (!loaded)
            return false;
        recipe = *loaded;

        // 业务只提交句柄，不读盘、不 Pump、不销毁受管纹理。
        texture_handle = tex_manager->CreateTextureAsset(
            OS_TEXT("tex2d:pack(res):image/lena"), true);
        if (!texture_handle.IsValid())
            return false;

        quad_asset = PrimitiveAsset(geometry, &recipe, PrimitiveType::Triangles);

        Entity *entity = ecs_world->CreateEntity<Entity>("TextureAsync2D");
        auto transform = ecs_world->Spatial().GetTransform(
            ecs_world->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
        auto primitive = entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(entity);
        MaterialData *material = entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(entity);
        if (!primitive || !material)
            return false;

        transform.SetLocalPosition(glm::vec3(0.0f));
        transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        transform.SetLocalScale(glm::vec3(1.0f));
        transform.SetMobility(Mobility::Static);
        primitive->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(primitive->GetOwnerID())->SetPrimitiveAsset(&quad_asset);
        material->SetRecipe(recipe);
        if (!material->SetTextureResource("base_color", texture_handle,
                                          MaterialTextureResourceKind::Texture2D, 0, true))
            return false;

        GLogInfo(u8"[TextureAsync2D] 已声明纹理句柄，等待自动异步加载");
        return true;
    }

    void OnTick(double) override
    {
        auto *tex_manager = GetManager<TextureManager>();
        if (!tex_manager || !texture_handle.IsValid() || (logged_ready || logged_failed))
            return;

        TextureAsset *asset = tex_manager->ResolveTextureAsset(texture_handle);
        if (!asset)
            return;

        if (asset->IsReady())
        {
            logged_ready = true;
            GLogInfo(u8"[TextureAsync2D] Resident: texture=%p", static_cast<void *>(asset->GetTexture()));
        }
        else if (asset->GetPayloadState() == PayloadState::LoadFailed)
        {
            logged_failed = true;
            GLogError(u8"[TextureAsync2D] 加载失败（不自动重试）");
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<TextureAsync2DApp>(OS_TEXT("Texture Async 2D"), argc, argv, 1024, 768);
}



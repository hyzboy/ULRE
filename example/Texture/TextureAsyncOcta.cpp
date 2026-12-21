// 全异步立方纹理展示：TextureHandle 自动完成六面/mip 读取与 GPU 上传，材质就绪门控后绘制。

#include <hgl/app/WorkManager.h>
#include "../Shared/ExampleAppBase.h"
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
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

class TextureAsyncOctaApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_world = nullptr;
    MaterialRecipe recipe{};
    PrimitiveAsset sphere_asset{};
    TextureHandle status_handle;
    bool logged_ready = false;
    bool logged_failed = false;

public:
    TextureAsyncOctaApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "TAOCTA";
        cfg.selfcheck_frame = 45u;
        cfg.dump_frame = 45u;
        SetupExampleConfig(cfg);
        if (example_perf_frames == 0u)
            example_perf_frames = 120u;
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.05f, 0.06f, 0.08f, 1.0f));

        ecs_world = GetECSContext();
        auto *tex_manager = GetManager<TextureManager>();
        if (!ecs_world || !tex_manager)
            return false;

        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2F},
        };
        Geometry *sphere = GetGeometry("geo:builtin:sphere_64", &gvf);
        if (!sphere)
            return false;

        const MaterialRecipe *loaded = GetRecipe(
            "rcp:pack(ShaderLibrary):asset/recipe/Examples/Environment/SkyCubeSphereOct.Unlit");
        if (!loaded)
            return false;
        recipe = *loaded;

        // 素材由配方以 cubefile 声明；旧同步 SetupFromFilename 已改为 MetaOnly 自动加载。
        // 这里再按同一 URI 取句柄只为观察异步进度（表内会合并到同一资产）。
        status_handle = tex_manager->CreateTextureAsset(
            OS_TEXT("texoct:pack(res):image/Environments/sky_34_2k/sky_34_cubemap_2k/sky_34_cubemap_2k"), false);
        if (!status_handle.IsValid())
            return false;

        sphere_asset = PrimitiveAsset(sphere, &recipe, PrimitiveType::Triangles);

        Entity *entity = ecs_world->CreateEntity<Entity>("TextureAsyncOctaSphere");
        auto transform = ecs_world->Spatial().GetTransform(
            ecs_world->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
        auto primitive = entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(entity);
        if (!primitive)
            return false;

        transform.SetLocalPosition(glm::vec3(0.0f));
        transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        transform.SetLocalScale(glm::vec3(4.0f));
        transform.SetMobility(Mobility::Static);
        primitive->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(primitive->GetOwnerID())->SetPrimitiveAsset(&sphere_asset);

        if (!ecs_world->EnsureCameraSystem())
            return false;
        Entity *camera_entity = ecs_world->CreateEntity<Entity>("MainCamera");
        auto *camera = ecs_world->GetOrCreateCamera(camera_entity);
        if (!camera)
            return false;
        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f);
        camera->distance = 16.0f;
        camera->yaw = 45.0f;
        camera->pitch = -10.0f;
        camera->is_main_camera = true;
        camera->matrix_dirty = true;
        camera->viewport_info = GetViewportInfo();

        GLogInfo(u8"[TextureAsyncOcta] 已声明 Octa 句柄，等待自动异步加载");
        return true;
    }

    void OnTick(double) override
    {
        auto *tex_manager = GetManager<TextureManager>();
        if (!tex_manager || !status_handle.IsValid() || (logged_ready || logged_failed))
            return;

        TextureAsset *asset = tex_manager->ResolveTextureAsset(status_handle);
        if (!asset)
            return;

        if (asset->IsReady())
        {
            logged_ready = true;
            GLogInfo(u8"[TextureAsyncOcta] Resident: texture=%p", static_cast<void *>(asset->GetTexture()));
        }
        else if (asset->GetPayloadState() == PayloadState::LoadFailed)
        {
            logged_failed = true;
            GLogError(u8"[TextureAsyncOcta] 加载失败（不自动重试）");
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<TextureAsyncOctaApp>(OS_TEXT("Texture Async Octa"), argc, argv, 1280, 720);
}




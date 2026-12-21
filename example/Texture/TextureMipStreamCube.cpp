// Cube Mip 流送展示：完整六面 Mip 链，固定分配 128，低清 32 首显后细化到 128。
#include <hgl/app/WorkManager.h>
#include "../Shared/ExampleAppBase.h"
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/module/TextureMipStreamer.h>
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

namespace
{
    GeometryVertexFormat MakeQuadFormat()
    {
        GeometryVertexFormat gvf{{VertexSemantic::Position, VF_V2F}, {VertexSemantic::TexCoord, VF_V2F}};
        return gvf;
    }
    constexpr float kQuadPosition[12] = {0,0, 0,1, 1,0, 1,0, 0,1, 1,1};
    constexpr float kQuadTexCoord[12] = {0,0, 0,1, 1,0, 1,0, 0,1, 1,1};
}

class TextureMipStreamCubeApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_world = nullptr;
    MaterialRecipe recipe{};
    PrimitiveAsset quad_asset{};
    TextureHandle stream_handle;
    int tick_count = 0;
    int stage = 0;
    int last_base = -1;
    bool logged_failed = false;

public:
    TextureMipStreamCubeApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "TMCUBE";
        cfg.selfcheck_frame = 40u;
        cfg.dump_frame = 60u;
        SetupExampleConfig(cfg);
        if (example_perf_frames == 0u) example_perf_frames = 120u;
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.05f, 0.06f, 0.08f, 1.0f));
        auto *device = GetDevice();
        auto *buffer_manager = GetManager<BufferManager>();
        auto *geometry_registry = GetGeometryAssetRegistry();
        auto *tex_manager = GetManager<TextureManager>();
        ecs_world = GetECSContext();
        if (!device || !buffer_manager || !geometry_registry || !tex_manager || !ecs_world) return false;

        GeometryVertexFormat gvf{{VertexSemantic::Position, VF_V3F}, {VertexSemantic::TexCoord, VF_V2F}};
        Geometry *geometry = GetGeometry("geo:builtin:sphere_64", &gvf);
        if (!geometry) return false;

        const MaterialRecipe *loaded = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Environment/SkyCubeSphere.Unlit");
        if (!loaded) return false;
        recipe = *loaded;

        TextureMipPolicy policy;
        policy.max_dimension = 128;
        policy.initial_mip_limit = 32;
        stream_handle = tex_manager->CreateMipStreamingTextureAsset(
            OS_TEXT("texcube:example/Texture/assets/texmip_cube_rgba8_128.TexCube"), policy);
        if (!stream_handle.IsValid()) return false;
        TextureMipStreamer *streamer = tex_manager->GetMipStreamer();
        if (!streamer) return false;
        TextureMipStreamBudget budget;
        budget.io_bytes_per_frame = 40u * 1024u;
        budget.upload_bytes_per_frame = 40u * 1024u;
        budget.max_inflight_bytes = 64u * 1024u;
        budget.max_requests_per_frame = 2u;
        budget.max_upload_tasks_per_frame = 1u;
        streamer->SetBudget(budget);
        streamer->SetDemand(stream_handle, 32, true);

        quad_asset = PrimitiveAsset(geometry, &recipe, PrimitiveType::Triangles);
        Entity *entity = ecs_world->CreateEntity<Entity>("TextureMipStreamCube");
        auto transform = ecs_world->Spatial().GetTransform(
            ecs_world->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
        auto primitive = entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(entity);
        MaterialData *material = entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(entity);
        if (!primitive || !material) return false;
        transform.SetLocalPosition(glm::vec3(0.0f));
        transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        transform.SetLocalScale(glm::vec3(4.0f));
        if (!ecs_world->EnsureCameraSystem()) return false;
        Entity *camera_entity = ecs_world->CreateEntity<Entity>("MainCamera");
        auto *camera = ecs_world->GetOrCreateCamera(camera_entity);
        if (!camera) return false;
        camera->control_mode = CameraControlMode::ViewModel; camera->target = math::Vector3f(0.0f);
        camera->distance = 16.0f; camera->yaw = 45.0f; camera->pitch = -10.0f;
        camera->is_main_camera = true; camera->matrix_dirty = true; camera->viewport_info = GetViewportInfo();
        transform.SetMobility(Mobility::Static);
        primitive->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(primitive->GetOwnerID())->SetPrimitiveAsset(&quad_asset);
        material->SetRecipe(recipe);
        if (!material->SetTextureResource("base_color", stream_handle, MaterialTextureResourceKind::Texture2D, 0, true)) return false;
        GLogInfo(u8"[TextureMipStreamCube] 源128立方体六面完整Mip链，预计算分配128，初始需求32");
        return true;
    }

    void OnTick(double) override
    {
        auto *tex_manager = GetManager<TextureManager>();
        auto *streamer = tex_manager ? tex_manager->GetMipStreamer() : nullptr;
        if (!streamer || !stream_handle.IsValid()) return;
        TextureMipStreamStatus status{};
        if (!streamer->GetStreamStatus(stream_handle, status)) return;
        ++tick_count;
        if (status.phase == TextureMipStreamPhase::Failed)
        {
            if (!logged_failed)
            {
                logged_failed = true;
                GLogError(u8"[TextureMipStreamCube] 严格资产失败 code=%d（不生成/缩放/整读兜底）", (int)status.error);
            }
            return;
        }
        if ((int)status.published_mip_count != last_base && status.published_base_mip != last_base)
        {
            last_base = (int)status.published_base_mip;
            if (status.published_mip_count)
                GLogInfo(u8"[TextureMipStreamCube] published baseMip=%u count=%u allocated=%ux%u mips=%u io=%llu upload=%llu",
                    status.published_base_mip, status.published_mip_count, status.allocated_width, status.allocated_height,
                    status.allocated_mipmaps, (unsigned long long)status.io_bytes, (unsigned long long)status.uploaded_bytes);
        }
        if (stage == 0 && status.published_mip_count && status.published_base_mip == 2)
        {
            stage = 1;
            GLogInfo(u8"[TextureMipStreamCube] 六面低清32已整级发布，提升需求128");
            streamer->SetDemand(stream_handle, 128, true);
        }
        else if (stage == 1 && status.phase == TextureMipStreamPhase::Complete)
        {
            stage = 2;
            GLogInfo(u8"[TextureMipStreamCube] 六面完整驻留 allocated=%ux%u baseMip=%u io=%llu upload=%llu",
                status.allocated_width, status.allocated_height, status.published_base_mip,
                (unsigned long long)status.io_bytes, (unsigned long long)status.uploaded_bytes);
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<TextureMipStreamCubeApp>(OS_TEXT("Texture Mip Stream 2D"), argc, argv, 1024, 768);
}


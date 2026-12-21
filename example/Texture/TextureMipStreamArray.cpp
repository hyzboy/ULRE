// 2D Mip 流送展示：固定分配上限为 256；先显示 64 低清尾部，再按需求细化，
// 在 128 发布后撤销需求以展示暂停（不缩容、不补齐），随后重入完成 256。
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

class TextureMipStreamArrayApp final : public ulre_example::ExampleAppBase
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
    TextureMipStreamArrayApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "TMARRAY";
        cfg.selfcheck_frame = 40u;
        cfg.dump_frame = 65u;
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

        GeometryCreater pc(device, MakeQuadFormat(), buffer_manager);
        pc.Init("TextureMipStreamArrayQuad", 6);
        if (!pc.WriteVertexAttribBuffer(VAN::Position, VF_V2F, kQuadPosition)
         || !pc.WriteVertexAttribBuffer(VAN::TexCoord, VF_V2F, kQuadTexCoord)) return false;
        Geometry *geometry = geometry_registry->AdoptRuntimeGeometry(pc.Create(), U8String(u8"runtime:TextureMipStreamArray"), "[TextureMipStreamArray]");
        if (!geometry) return false;

        const MaterialRecipe *loaded = GetRecipe("rcp:pack(res):asset/recipe/Examples/Texture/TextureAsyncArray.UnlitTexture");
        if (!loaded) return false;
        recipe = *loaded;

        TextureMipPolicy policy;
        policy.max_dimension = 256;
        policy.initial_mip_limit = 64;
        stream_handle = tex_manager->CreateMipStreamingTextureAsset(
            OS_TEXT("texarray:file:example/Texture/assets/mip_stream_2x512.texarray.toml"), policy);
        if (!stream_handle.IsValid()) return false;
        TextureMipStreamer *streamer = tex_manager->GetMipStreamer();
        if (!streamer) return false;
        TextureMipStreamBudget budget;
        budget.io_bytes_per_frame = 128u * 1024u;
        budget.upload_bytes_per_frame = 128u * 1024u;
        budget.max_inflight_bytes = 256u * 1024u;
        budget.max_requests_per_frame = 2u;
        budget.max_upload_tasks_per_frame = 1u;
        streamer->SetBudget(budget);
        streamer->SetDemand(stream_handle, 64, true);

        quad_asset = PrimitiveAsset(geometry, &recipe, PrimitiveType::Triangles);
        Entity *entity = ecs_world->CreateEntity<Entity>("TextureMipStreamArray");
        auto transform = ecs_world->Spatial().GetTransform(
            ecs_world->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
        auto primitive = entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(entity);
        MaterialData *material = entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(entity);
        if (!primitive || !material) return false;
        transform.SetLocalPosition(glm::vec3(0.0f));
        transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        transform.SetLocalScale(glm::vec3(1.0f));
        transform.SetMobility(Mobility::Static);
        primitive->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(primitive->GetOwnerID())->SetPrimitiveAsset(&quad_asset);
        material->SetRecipe(recipe);
        MaterialTextureAuthoringResource resource;
        resource.texture = stream_handle; resource.kind = MaterialTextureResourceKind::Texture2DArray;
        resource.array_layer = 0; resource.required = true; resource.per_layer_ready = false;
        if (!material->SetTextureResource("base_color", resource)) return false;
        GLogInfo(u8"[TextureMipStreamArray] 2x512层共同尾部流送，预计算分配256，初始共同低清64");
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
                GLogError(u8"[TextureMipStreamArray] 严格资产失败 code=%d（不生成/缩放/整读兜底）", (int)status.error);
            }
            return;
        }
        if ((int)status.published_mip_count != last_base && status.published_base_mip != last_base)
        {
            last_base = (int)status.published_base_mip;
            if (status.published_mip_count)
                GLogInfo(u8"[TextureMipStreamArray] published baseMip=%u count=%u allocated=%ux%u mips=%u io=%llu upload=%llu",
                    status.published_base_mip, status.published_mip_count, status.allocated_width, status.allocated_height,
                    status.allocated_mipmaps, (unsigned long long)status.io_bytes, (unsigned long long)status.uploaded_bytes);
        }
        if (stage == 0 && status.published_mip_count && status.published_base_mip == 2)
        {
            stage = 1;
            GLogInfo(u8"[TextureMipStreamArray] 两层共同64尾部完整发布，提升需求256");
            streamer->SetDemand(stream_handle, 256, true);
        }
        else if (stage == 1 && status.published_mip_count && status.published_base_mip == 1)
        {
            stage = 2;
            GLogInfo(u8"[TextureMipStreamArray] 两层共同128已发布，撤销需求暂停，不缩容");
            streamer->ClearDemand(stream_handle);
        }
        else if (stage == 2 && tick_count > 0 && (tick_count % 80) == 0)
        {
            stage = 3;
            GLogInfo(u8"[TextureMipStreamArray] 重入需求256：两层共同补齐剩余级别");
            streamer->SetDemand(stream_handle, 256, true);
        }
        else if (stage == 3 && status.phase == TextureMipStreamPhase::Complete)
        {
            stage = 4;
            GLogInfo(u8"[TextureMipStreamArray] Array完整驻留：allocated=%ux%u baseMip=%u io=%llu upload=%llu",
                status.allocated_width, status.allocated_height, status.published_base_mip,
                (unsigned long long)status.io_bytes, (unsigned long long)status.uploaded_bytes);
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<TextureMipStreamArrayApp>(OS_TEXT("Texture Mip Stream 2D"), argc, argv, 1024, 768);
}



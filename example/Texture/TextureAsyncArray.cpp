// 全异步纹理数组展示：50 层资产由 TextureStreamingSystem 自动读规格、逐层读取/上传。
// 左半屏层 0..24 使用显式逐层模式（层 Ready 即显示），右半屏层 25..49 使用普通材质
// （必须等整组 Resident 才允许渲染）。

#include <hgl/app/WorkManager.h>
#include "../Shared/ExampleAppBase.h"
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>
#include <hgl/scene/assets/TextureURI.h>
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
    constexpr uint32_t kCols = 10;
    constexpr uint32_t kRows = 5;
    constexpr uint32_t kLayerCount = kCols * kRows;
    constexpr float kCellW = 1.0f / float(kCols);
    constexpr float kCellH = 1.0f / float(kRows);

    constexpr float kQuadPosition[12] = {0,0, 0,1, 1,0, 1,0, 0,1, 1,1};
    constexpr float kQuadTexCoord[12] = {0,0, 0,1, 1,0, 1,0, 0,1, 1,1};

    float CellPosX(uint32_t col) { return 0.2f * float(col) - 0.9f; }
    float CellPosY(uint32_t row) { return 0.4f * float(row) - 0.8f; }

    GeometryVertexFormat MakeQuadFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V2F},
            {VertexSemantic::TexCoord, VF_V2F},
        };
        return gvf;
    }
}

class TextureAsyncArrayApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_world = nullptr;
    MaterialRecipe recipe{};
    PrimitiveAsset cell_asset{};
    TextureHandle array_handle;
    bool logged_all_ready = false;
    bool logged_failed = false;
    uint32_t last_ready_logged = 0;

public:
    TextureAsyncArrayApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "TAA";
        cfg.selfcheck_frame = 60u;
        cfg.dump_frame = 60u;
        SetupExampleConfig(cfg);
        if (example_perf_frames == 0u)
            example_perf_frames = 180u;
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.05f, 0.06f, 0.08f, 1.0f));

        ecs_world = GetECSContext();
        auto *device = GetDevice();
        auto *buffer_manager = GetManager<BufferManager>();
        auto *geometry_registry = GetGeometryAssetRegistry();
        auto *tex_manager = GetManager<TextureManager>();
        if (!ecs_world || !device || !buffer_manager || !geometry_registry || !tex_manager)
            return false;

        GeometryCreater pc(device, MakeQuadFormat(), buffer_manager);
        pc.Init("TextureAsyncArrayQuad", 6);
        if (!pc.WriteVertexAttribBuffer(VAN::Position, VF_V2F, kQuadPosition)
         || !pc.WriteVertexAttribBuffer(VAN::TexCoord, VF_V2F, kQuadTexCoord))
            return false;

        Geometry *geometry = geometry_registry->AdoptRuntimeGeometry(
            pc.Create(), U8String(u8"runtime:TextureAsyncArray"), "[TextureAsyncArray]");
        if (!geometry)
            return false;

        const MaterialRecipe *loaded = GetRecipe(
            "rcp:pack(res):asset/recipe/Examples/Texture/TextureAsyncArray.UnlitTexture");
        if (!loaded)
            return false;
        recipe = *loaded;

        // 只提交数组 URI 句柄；规格与 50 层由流送系统自动异步加载。
        const TextureURI array_uri = TextureURI::Parse(
            OS_TEXT("texarray:pack(res):id:01a28a3c5817730193e43da378dd6a91"));
        array_handle = tex_manager->GetOrCreateTextureArrayAsset(array_uri);
        if (!array_handle.IsValid())
            return false;

        cell_asset = PrimitiveAsset(geometry, &recipe, PrimitiveType::Triangles);

        for (uint32_t layer = 0; layer < kLayerCount; ++layer)
        {
            const uint32_t col = layer % kCols;
            const uint32_t row = layer / kCols;
            const bool explicit_layer_mode = (layer < (kLayerCount / 2));

            Entity *entity = ecs_world->CreateEntity<Entity>("TextureAsyncArrayCell");
            auto transform = ecs_world->Spatial().GetTransform(
                ecs_world->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
            auto *ctx = entity->GetContextAs<hgl::ecs::ECSContext>();
            auto primitive = ctx->GetOrCreateGeometryData(entity);
            MaterialData *material = ctx->RenderData().GetOrCreateMaterialData(entity);
            if (!primitive || !material)
                return false;

            transform.SetLocalPosition(glm::vec3(CellPosX(col), CellPosY(row), 0.0f));
            transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
            transform.SetLocalScale(glm::vec3(kCellW, kCellH, 1.0f));
            transform.SetMobility(Mobility::Static);
            primitive->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(primitive->GetOwnerID())->SetPrimitiveAsset(&cell_asset);

            material->SetRecipe(recipe);

            MaterialTextureAuthoringResource resource;
            resource.texture = array_handle;
            resource.kind = MaterialTextureResourceKind::Texture2DArray;
            resource.array_layer = layer;
            resource.required = true;
            resource.per_layer_ready = explicit_layer_mode;
            if (!material->SetTextureResource("base_color", resource))
                return false;
        }

        GLogInfo(u8"[TextureAsyncArray] 已声明 50 层数组句柄：左半显式逐层、右半整组门控");
        return true;
    }

    void OnTick(double) override
    {
        auto *tex_manager = GetManager<TextureManager>();
        if (!tex_manager || !array_handle.IsValid() || (logged_all_ready || logged_failed))
            return;

        TextureAsset *asset = tex_manager->ResolveTextureAsset(array_handle);
        if (!asset)
            return;

        const uint32_t ready = asset->GetTextureArrayReadyCount();
        if (ready != last_ready_logged)
        {
            last_ready_logged = ready;
            GLogInfo(u8"[TextureAsyncArray] 已就绪层 %u/%u", ready, asset->GetTextureArrayLayerCount());
        }

        if (asset->IsReady())
        {
            logged_all_ready = true;
            GLogInfo(u8"[TextureAsyncArray] 整组 Resident: texture=%p",
                     static_cast<void *>(asset->GetTexture()));
        }
        else if (asset->GetPayloadState() == PayloadState::LoadFailed)
        {
            logged_failed = true;
            GLogError(u8"[TextureAsyncArray] 数组加载失败（不自动重试）");
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<TextureAsyncArrayApp>(OS_TEXT("Texture Async Array"), argc, argv, 1280, 720);
}



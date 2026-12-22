// GPUInstancedDataRows - pure data-row instancing benchmark.
// 100 entities share one primitive, one recipe, one shader, and one geometry.
// Each entity changes only its PBRSurface material data row.
// GID_GPU_CHECK=1 with GID_FRAMES>=14 validates GPU rows; GID_SPLIT_PIPELINE=1
// additionally splits the same mesh into two incompatible pipeline batches.

#include<hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/app/WorkManager.h>
#include <hgl/app/AppExit.h>
#include <hgl/scene/geo/GeometryBufferPool.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockAsset.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/color/Color.h>
#include <hgl/log/Log.h>
#include <hgl/type/Smart.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/support/pipeline/RenderableBuilder.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include "../Shared/ExampleAppBase.h"
#include "../Shared/InstancingReadback.h"

#include <cstdlib>

#include <glm/glm.hpp>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;


using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    constexpr uint GRID_SIZE = 10;
    constexpr float SPACING = 2.5f;
    constexpr const char * DATA_PATH =
        "mtldata:pack(ShaderLibrary):asset/material_data/pbr_matrix_10x10";
}

class GPUInstancedDataRowsApp final : public ulre_example::ExampleAppBase
{
    ECSContext *world = nullptr;
    Entity *camera_entity = nullptr;
    GeometryBufferPool *mesh_pool = nullptr;
    Geometry *sphere_geometry = nullptr;
    PrimitiveAsset sphere_primitive{};
    PrimitiveAsset alternate_primitive{};
    ::hgl::mtl::MaterialRecipe recipe{};
    ::hgl::mtl::MaterialRecipe alternate_recipe{};
    /// 数据块跨帧身份（c42）：不得再存裸指针 —— 表清空/重建后旧指针会悬空。
    hgl::MaterialDataHandle data_block_handle;
    hgl::ResourceHolderShare<hgl::MaterialDataTag> data_block_share;
    bool gpu_check = false;
    bool gpu_check_scheduled = false;
    bool gpu_check_completed = false;
    bool split_pipeline = false;

public:
    GPUInstancedDataRowsApp()
    {
        SetupExampleConfig({
            "GID",
            "giddump",
            "GIDSELFCHECK",
            8,
            8,
            { 1280, 720, 0, 2, 0x1c55e0a3d04a7b91ull }
        });
    }

private:
    bool InitRecipe()
    {
        const ::hgl::mtl::MaterialRecipe *loaded =
            GetRecipe("rcp:pack(res):asset/recipe/Examples/Material/PBRMatrix.Lit");
        if (!loaded)
        {
            GLogError(u8"GPUInstancedDataRows: PBRMatrix.Lit load failed");
            return false;
        }

        recipe = *loaded;
        return true;
    }

    bool InitGeometry()
    {
        auto *geometry_manager = GetManager<GeometryManager>();
        if (!geometry_manager)
            return false;

        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2F},
            {VertexSemantic::Normal,   VF_V3F},
        };

        // 借用设备级共享顶点池：关闭时先清几何资产，再由 GeometryManager 释放池。
        mesh_pool = geometry_manager->CreateGeometryBufferPool(gvf);
        if (!mesh_pool || !mesh_pool->Init(HGL_SIZE_1MB, HGL_SIZE_1MB, IndexType::U32))
            return false;

        sphere_geometry = GetGeometry("geo:builtin:sphere_64");
        if (!sphere_geometry)
        {
            GLogError(u8"GPUInstancedDataRows: sphere geometry unavailable");
            return false;
        }

        return true;
    }

    bool InitDataBlock()
    {
        auto *graphics = GetGraphicsContext();
        auto *pool = GetManager<GlobalSSBOBufferRegistry>();
        if (!graphics || !pool)
            return false;

        auto *blocks = graphics->GetMaterialDataBlockRegistry();

        data_block_handle = blocks->GetOrLoadURIHandle(ToOSString(DATA_PATH));
        if (!data_block_handle.IsValid())
        {
            GLogError(u8"GPUInstancedDataRows: data block load failed");
            return false;
        }

        // 消费者份额（c42）：声明「本示例在用这份数据块」⇒ 它不会被退休收走。
        if (!blocks->AcquireShare(data_block_handle, data_block_share))
        {
            GLogError(u8"GPUInstancedDataRows: data block share acquire failed");
            return false;
        }

        ::hgl::mtl::MaterialDataBlockAsset *data_block = blocks->Resolve(data_block_handle);
        if (!data_block || !data_block->Upload(pool))
        {
            GLogError(u8"GPUInstancedDataRows: data block upload failed");
            return false;
        }

        if (data_block->GetRowCount() != GRID_SIZE * GRID_SIZE)
        {
            GLogError(u8"GPUInstancedDataRows: expected %u rows, got %u",
                      GRID_SIZE * GRID_SIZE, data_block->GetRowCount());
            return false;
        }

        const scene::GlobalSSBOBinding block_binding{
            data_block->GetGlobalSSBOType(),
            data_block->GetSSBOId(),
            data_block->RowIDAt(0)};

        if (!(block_binding).IsValid())
            return false;

        return true;
    }

    bool InitWorld()
    {
        world = GetECSContext();
        if (!world || !InitDataBlock())
            return false;

        sphere_primitive = PrimitiveAsset(sphere_geometry, &recipe, PrimitiveType::Triangles);
        if (split_pipeline)
        {
            alternate_recipe = recipe;
            alternate_recipe.render_state_overrides.pipeline_config.cull_mode = MaterialCullMode::None;
            alternate_recipe.render_state_overrides.pipeline_config_mask =
                static_cast<::hgl::mtl::MaterialPipelineFieldMask>(::hgl::mtl::MaterialPipelineField::CullMode);
            alternate_primitive = PrimitiveAsset(sphere_geometry, &alternate_recipe, PrimitiveType::Triangles);
        }
        const float offset = (GRID_SIZE - 1) * SPACING * 0.5f;

        for (uint row = 0; row < GRID_SIZE; ++row)
        {
            for (uint col = 0; col < GRID_SIZE; ++col)
            {
                const AnsiString name =
                    AnsiString("InstancedSphere_") + AnsiString::numberOf(row * GRID_SIZE + col);

                Entity *entity = RenderableBuilder(world, name.c_str())
                    .WithTransform(glm::vec3(col * SPACING - offset,
                                             row * SPACING - offset,
                                             0.0f),
                                   glm::quat(1.0f, 0.0f, 0.0f, 0.0f),
                                   glm::vec3(1.0f),
                                   Mobility::Static)
                    .WithPrimitiveAsset(split_pipeline && row >= GRID_SIZE / 2
                                            ? &alternate_primitive : &sphere_primitive)
                    .WithMaterialDataRow(ToOSString(DATA_PATH),
                                         row * GRID_SIZE + col)
                    .Build();

                if (!entity)
                {
                    GLogError(u8"GPUInstancedDataRows: entity build failed (%u,%u)", row, col);
                    return false;
                }
            }
        }

        return true;
    }

    bool InitCamera()
    {
        if (!world->EnsureCameraSystem())
            return false;

        camera_entity = world->CreateEntity<Entity>("MainCamera");
        auto *camera = world->GetOrCreateCamera(camera_entity);

        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance = 40.0f;
        camera->yaw = 0.0f;
        camera->pitch = -25.0f;

        if (const char *pitch = getenv("GID_PITCH"))
            camera->pitch = (float)atof(pitch);
        if (const char *yaw = getenv("GID_YAW"))
            camera->yaw = (float)atof(yaw);
        if (const char *distance = getenv("GID_DIST"))
            camera->distance = (float)atof(distance);

        camera->is_main_camera = true;
        camera->matrix_dirty = true;
        camera->viewport_info = GetViewportInfo();
        return true;
    }

public:
    bool OnInit() override
    {
        gpu_check = getenv("GID_GPU_CHECK") != nullptr;
        split_pipeline = getenv("GID_SPLIT_PIPELINE") != nullptr;
        if (gpu_check && example_perf_frames < 14u)
        {
            GLogError(u8"[GID] GPU check requires GID_FRAMES >= 14");
            return false;
        }
        SetClearColor(Color4f(0.08f, 0.08f, 0.08f, 1.0f));

        if (!InitRecipe())
            return false;
        if (!InitGeometry())
            return false;
        if (!InitWorld())
            return false;
        return InitCamera();
    }

    void OnTick(double) override
    {
        if (gpu_check && example_frame_seen >= example_perf_frames && !gpu_check_completed)
        {
            GLogError(u8"[GID] GPU check did not complete before frame limit");
            hgl::app::RequestAppExit(1);
            return;
        }
        if (!gpu_check || gpu_check_scheduled || example_frame_seen < 12u)
            return;

        auto *target = dynamic_cast<SwapchainRenderTarget *>(world->Environment().GetRenderTarget());
        if (!target)
        {
            GLogError(u8"[GID] GPU check requires a swapchain");
            hgl::app::RequestAppExit(1);
            return;
        }
        gpu_check_scheduled = true;
        target->SetInFrameReadbackHook([this]()
        {
            const auto grouping = split_pipeline ? ulre_example::InstancingGroups::PipelineHalves
                                                 : ulre_example::InstancingGroups::Single;

            // 帧内按句柄取一次性观测指针：不外存、不跨帧。
            auto *blocks = GetGraphicsContext() ? GetGraphicsContext()->GetMaterialDataBlockRegistry() : nullptr;
            ::hgl::mtl::MaterialDataBlockAsset *data_block = blocks ? blocks->Resolve(data_block_handle) : nullptr;

            if (!data_block || !ulre_example::CheckInstancingRows(world, data_block, grouping, "GID"))
            {
                hgl::app::RequestAppExit(1);
                return;
            }
            gpu_check_completed = true;
            GLogInfo(u8"[GID] GPU instance row validation passed");
        });
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<GPUInstancedDataRowsApp>(
        OS_TEXT("GPU Instanced Data Rows - one mesh and recipe"), argc, argv, 1280, 720);
}

// PBRAdvanced —— Filament 高级材质四件套的纯球演示（ClearCoat / Sheen / 各向异性 / 简易次表面）。
//
// 4×10 全部使用同一个内建球（geo:builtin:sphere_64），每 band 沿 col 扫一个高级参数：
//   band 0（车漆）    clearcoat         0 → 1
//   band 1（丝绸）    sheen_color 亮度  0 → 1
//   band 2（拉丝金属）anisotropy        0 → 1
//   band 3（玉石）    subsurface_power  0 → 1
// 无任何贴图；与 PBRMatrix 同款台架，差别只在域选 StandardAdvanced、
// 数据行是 64B 的 PBRAdvancedSurface（stage 2 的 SSBO 行）。
//
// 自检台架（与 PBRMatrix 同款，共用 example/Shared/FrameDigest.h）：
//   PBRADV_SELFCHECK=1  第 8 帧冻结回读 → {尺寸, distinct 下限, FNV-1a64} 比对内联常量；
//   PBRADV_FRAMES=N     定帧退出（性能/冒烟）；
//   PBRADV_PITCH / PBRADV_YAW / PBRADV_DIST / PBRADV_TX / PBRADV_TZ  相机覆盖（敏感性对照）。

#include<hgl/app/WorkManager.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/geo/GeometryBufferPool.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/scene/vulkan/assets/MaterialDataBlockAsset.h>

#include<hgl/filesystem/Filename.h>
#include<hgl/type/String.h>
#include<hgl/color/ColorPacking.h>
#include<hgl/log/Log.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/pipeline/RenderableBuilder.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>

#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include "../Shared/ExampleAppBase.h"

#include <cstdlib>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;


using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    // 4 band × 10 col 网格参数（与 PBRMatrix 同口径的间距，便于并排对比）
    constexpr uint GRID_COLS   = 10;    // 每 band 球数（参数扫描轴）
    constexpr uint GRID_ROWS   = 4;     // band 数（每行一个高级特性）
    constexpr float SPHERE_SPACING = 2.5f;  // 中心间距

    // 材质数据行唯一来源（块内第 i 行 == 池行号 first+i）
    constexpr const char * ADV_DATA_PATH =
        "mtldata:pack(ShaderLibrary):asset/material_data/pbr_advanced_matrix";

    // 帧摘要判据常量：冻结相机 + 第 8 帧，Debug 下实跑记录。
    // ⚠ 改渲染结果（BRDF/数据行/相机）必须复核并重录（FrameDigest.h 台架规矩）。
    constexpr uint32_t kSelfW           = 1280;
    constexpr uint32_t kSelfH           = 720;
    constexpr uint32_t kSelfMinDistinct = 2;      // 不空转守卫（恒定图会 FAIL）
    constexpr uint64_t kSelfFNV         = 0x2DA9D1F43EF1481Eull;  // Debug 实跑记录（A2BGR10UN 回读，Filament 纠正后）
}

class PBRAdvancedApp : public ulre_example::ExampleAppBase
{
public:
    PBRAdvancedApp()
    {
        SetupExampleConfig({
            "PBRADV",
            "pbradvdump",
            "PBRADVSELF",
            8,
            8,
            { kSelfW, kSelfH, 0, kSelfMinDistinct, kSelfFNV }
        });
    }

private:
    ECSContext *  ecs_world     = nullptr;
    Entity *      camera_entity = nullptr;

    ::hgl::mtl::MaterialRecipe adv_recipe{};

    GeometryBufferPool * mesh_pool  = nullptr;
    Geometry *          sphere_geo = nullptr;
    PrimitiveAsset      base_primitive{};

    /// 数据块跨帧身份（c42）：不得再存裸指针。
    hgl::MaterialDataHandle adv_data_block_handle;
    hgl::ResourceHolderShare<hgl::MaterialDataTag> adv_data_block_share;

private:
    bool InitMaterial()
    {
        const ::hgl::mtl::MaterialRecipe *loaded_recipe = GetRecipe("rcp:pack(res):asset/recipe/Examples/Material/PBRAdvanced.Lit");
        if (!loaded_recipe)
        {
            GLogError(u8"PBRAdvanced: 配方 PBRAdvanced.Lit 加载失败");
            return false;
        }
        adv_recipe = *loaded_recipe;
        return true;
    }

    bool InitGeometryBufferPool()
    {
        auto *geometry_manager = GetManager<GeometryManager>();
        if (!geometry_manager)
        {
            GLogError(u8"PBRAdvanced: 无 GeometryManager");
            return false;
        }

        // 与 PBRMatrix 同型的标准纹理坐标顶点格式（球几何自带 UV，本示例不采样）
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2F},
            {VertexSemantic::Normal,   VF_V3F},
        };

        // 借用设备级共享顶点池：关闭时先清几何资产，再由 GeometryManager 释放池。
        mesh_pool = geometry_manager->CreateGeometryBufferPool(gvf);
        if (!mesh_pool)
        {
            GLogError(u8"PBRAdvanced: 共享顶点池创建失败");
            return false;
        }

        if (!mesh_pool->Init(HGL_SIZE_1MB, HGL_SIZE_1MB, IndexType::U32))
        {
            GLogError(u8"PBRAdvanced: 共享顶点池初始化失败");
            return false;
        }
        return true;
    }

    bool CreateSphereGeometry()
    {
        GeometryCreater pc(mesh_pool);
        SharedCreaterScope scope(GetGeometryAssetRegistry(), &pc);

        sphere_geo = GetGeometry("geo:builtin:sphere_64");
        if (!sphere_geo)
        {
            GLogError(u8"PBRAdvanced: 内建球几何创建失败");
            return false;
        }
        return true;
    }

    bool InitMaterialDataBlock()
    {
        auto *graphics = GetGraphicsContext();
        if (!graphics)
        {
            GLogError(u8"PBRAdvanced: 无 GraphicsContext");
            return false;
        }

        auto *blocks = graphics->GetMaterialDataBlockRegistry();
        auto *pool   = GetManager<GlobalSSBOBufferRegistry>();
        if (!blocks || !pool)
        {
            GLogError(u8"PBRAdvanced: 无 MaterialDataBlockRegistry/pool");
            return false;
        }

        adv_data_block_handle = blocks->GetOrLoadURIHandle(ToOSString(ADV_DATA_PATH));
        if (!adv_data_block_handle.IsValid())
        {
            GLogError(u8"PBRAdvanced: 数据块加载失败：%s", ADV_DATA_PATH);
            return false;
        }

        // 消费者份额（c42）：本示例在用 ⇒ 不得被退休收走。
        if (!blocks->AcquireShare(adv_data_block_handle, adv_data_block_share))
        {
            GLogError(u8"PBRAdvanced: 数据块份额取得失败：%s", ADV_DATA_PATH);
            return false;
        }

        ::hgl::mtl::MaterialDataBlockAsset *adv_data_block = blocks->Resolve(adv_data_block_handle);
        if (!adv_data_block)
        {
            GLogError(u8"PBRAdvanced: 数据块解析失败：%s", ADV_DATA_PATH);
            return false;
        }

        if (!adv_data_block->Upload(pool))
        {
            GLogError(u8"PBRAdvanced: 数据块上传失败：%s",
                      adv_data_block->GetFailureReason().c_str());
            return false;
        }

        if (adv_data_block->GetRowCount() != GRID_COLS * GRID_ROWS)
        {
            GLogError(u8"PBRAdvanced: 行数 %u != %u",
                      adv_data_block->GetRowCount(), GRID_COLS * GRID_ROWS);
            return false;
        }
        return true;
    }

    bool InitECS()
    {
        ecs_world = GetECSContext();
        if (!ecs_world)
        {
            GLogError(u8"PBRAdvanced: 无 ECSContext");
            return false;
        }

        if (!InitMaterialDataBlock())
            return false;

        // 身份只按句柄持有，取一次性指针用
        auto *blocks_es = GetGraphicsContext()
                              ? GetGraphicsContext()->GetMaterialDataBlockRegistry()
                              : nullptr;
        ::hgl::mtl::MaterialDataBlockAsset *adv_data_block =
            blocks_es ? blocks_es->Resolve(adv_data_block_handle) : nullptr;
        if (!adv_data_block)
        {
            GLogError(u8"PBRAdvanced: 数据块解析失败：%s", ADV_DATA_PATH);
            return false;
        }

        // 配方 material SSBO 绑定 = 块所在池 + 块首行；逐球行号由 per-entity 4-ID 表承载
        const scene::GlobalSSBOBinding block_binding{
            adv_data_block->GetGlobalSSBOType(),
            adv_data_block->GetSSBOId(),
            adv_data_block->RowIDAt(0)};

        if (!(block_binding).IsValid())
        {
            GLogError(u8"PBRAdvanced: 材质 SSBO 绑定无效");
            return false;
        }

        base_primitive = PrimitiveAsset(sphere_geo, &adv_recipe, PrimitiveType::Triangles);

        // 网格原点居中于世界原点；场景静止 ⇒ 全部 Static（零脏行/帧）
        const float offset_x = (GRID_COLS - 1) * SPHERE_SPACING * 0.5f;
        const float offset_y = (GRID_ROWS - 1) * SPHERE_SPACING * 0.5f;

        for (uint row = 0; row < GRID_ROWS; ++row)
        {
            for (uint col = 0; col < GRID_COLS; ++col)
            {
                const AnsiString name =
                    AnsiString("Sphere_Adv_B") + AnsiString::numberOf(row) +
                    AnsiString("_C")          + AnsiString::numberOf(col);

                Entity *e = RenderableBuilder(ecs_world, name.c_str())
                    .WithTransform(glm::vec3(col * SPHERE_SPACING - offset_x,
                                             row * SPHERE_SPACING - offset_y,
                                             0.0f),
                                   glm::quat(1.0f, 0.0f, 0.0f, 0.0f),
                                   glm::vec3(1.0f),
                                   Mobility::Static)
                    .WithPrimitiveAsset(&base_primitive)
                    .WithMaterialDataRow(ToOSString(ADV_DATA_PATH),
                                         row * GRID_COLS + col)
                    .Build();
                if (!e)
                {
                    GLogError(u8"PBRAdvanced: 实体构建失败 (%u,%u)", row, col);
                    return false;
                }
            }
        }

        return true;
    }

    bool InitCamera()
    {
        if (!ecs_world->EnsureCameraSystem())
        {
            GLogError(u8"PBRAdvanced: CameraSystem 创建失败");
            return false;
        }

        camera_entity = ecs_world->CreateEntity<Entity>("MainCamera");
        auto *camera  = ecs_world->GetOrCreateCamera(camera_entity);

        // 俯视整个 4×10 网格：拉远 + 低俯角，保留掠射角高光带（BRDF 敏感区）
        camera->control_mode = CameraControlMode::ViewModel;
        camera->target       = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance     = 36.0f;
        camera->yaw          = 0.0f;
        camera->pitch        = -25.0f;

        if (const char *v = getenv("PBRADV_PITCH"))
            camera->pitch = (float)atof(v);
        if (const char *v = getenv("PBRADV_YAW"))
            camera->yaw = (float)atof(v);
        if (const char *v = getenv("PBRADV_DIST"))
            camera->distance = (float)atof(v);
        if (const char *v = getenv("PBRADV_TX"))
            camera->target.x = (float)atof(v);
        if (const char *v = getenv("PBRADV_TZ"))
            camera->target.z = (float)atof(v);

        camera->is_main_camera = true;
        camera->matrix_dirty   = true;
        camera->viewport_info  = GetViewportInfo();
        return true;
    }

public:
    bool OnInit() override
    {
        SetClearColor(Color4f(0.08f, 0.08f, 0.08f, 1.0f));

        if (!InitMaterial())  return false;
        if (!InitGeometryBufferPool())       return false;
        if (!CreateSphereGeometry()) return false;
        if (!InitECS())       return false;
        if (!InitCamera())    return false;
        return true;
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<PBRAdvancedApp>(
        OS_TEXT("PBR Advanced 4x10 - Filament ClearCoat/Sheen/Aniso/SubSurface"), argc, argv, 1280, 720);
}


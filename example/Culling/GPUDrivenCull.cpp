// GPUDrivenCull —— 引擎 GPU 剔除（T3 线）的**正式示例**
//
// 演示内容：
//   · 8×8 = 64 个立方体，**同一几何 + 同一材质配方** ⇒ 单一批次
//   · 相机绕场景轨道旋转 ⇒ 立方体随视锥进出，肉眼可见剔除在动
//   · 剔除**完全由引擎承担**：`ecs::GPUCullSystem`（EntityGPU 表 + L2W 池 +
//     GeometryAABB 池 → `entity_gpu_cull.glsl` → gather 四表 → ICB 接管 + 每批计数）
//   · 示例侧**只装配实体与相机**，不建任何 compute 管线 / 缓冲 / BDA 地址表
//     ——旧写法（自建 7 张表 + 把整套经 `SetGPUDriven` 塞给引擎）已随 B5-a 外部注入
//     入口**整体退役**；那份源码停放于 `example/ApiValidation/_Obsolete/ComputeAsteroidBelt.cpp`
//     与 git 历史，供将来 ④ 实例化落地时重写参考。
//
// 判据（可自动判定）：
//   · 正向：引擎日志 `[T3i] GPU cull draw override ENGAGED: batches=x/y items=N arena_rows=M`
//     ——**必须有这条**：静默退回 CPU 账**也会**像素全等，没有它不能宣称接管成立。
//   · **帧摘要自检**：`GC_SELFCHECK=1`（第 8 帧回读颜色靶 ⇒ {不同取值数, FNV-1a 64}
//     比对内联常量；A6-d 判据重建，见计划档 §10 §三.3）。A6-d T2 起接管已强制 ⇒ 原
//     「三方像素（接管 / 仅 dispatch / 纯 CPU 账）」判据随 `GC_DISPATCH_ONLY` /
//     `GC_CULL_OFF` 两个模式一起删除。
//   · 0 VUID / 0 `[ERROR]`。
//
// env（**接管恒开，无开关**）：
//   GC_STATIC=1        冻结相机 ⇒ 取景确定，摘要判据不被时序干扰
//   GC_FRAMES=N        跑 N 帧后退出
//   GC_DUMP=<tag>      第 8 帧帧内回读落原始字节后退出（`gcdump_<tag>_WxH_fmt.raw`）
//   GC_SELFCHECK=1     帧摘要自检（PASS 退 0 / FAIL 退 1；配 GC_STATIC=1）
//   GC_ORBIT_SPEED=<deg/s>  轨道转速（默认 18）
//   GC_YAW/GC_PITCH/GC_DIST/GC_TX/GC_TY/GC_TZ  相机覆盖（取景迭代，无需重编）

#include<hgl/app/WorkManager.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/color/Color.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include "../Shared/ExampleAppBase.h"

#include<glm/glm.hpp>
#include<memory>
#include<cstdio>
#include<cstdlib>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;


using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    // 立方体顶点格式：Position + Normal（与旧 ComputeFrustumCull 的 Gizmo3D 格式同源）
    GeometryVertexFormat CreateCubeGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::Normal,   VF_V3F},
        };
        return gvf;
    }

    // ⚠ 世界是 **Z 轴向上**（相机 `forward.z = sin(pitch)`、yaw 绕 Z）⇒ 水平面 = XY、竖向 = Z。
    // 本示例摆**地板式方阵**（X 纵深 × Y 横向、全部贴 Z=0），与 PBRMeshTextureArrayGrid 同款布局；
    // 相机自上方俯视 + 轨道旋转。
    constexpr uint  GRID_DIM     = 8;
    constexpr uint  CUBE_COUNT   = GRID_DIM * GRID_DIM;
    constexpr float GRID_SPACING = 2.6f;
    constexpr float CUBE_SCALE   = 0.9f;

    constexpr const COLOR TestColor[] =
    {
        COLOR::MozillaCharcoal,
        COLOR::MozillaSand,
        COLOR::BlenderAxisRed,
        COLOR::BlenderAxisGreen,
        COLOR::BlenderAxisBlue,
        COLOR::BananaYellow,
        COLOR::CherryBlossomPink,
        COLOR::SkyBlue,
    };

    // 颜色数值已搬到数据块文件；这里只保留颜色种数（块文件 64 行 = 8 色循环）
    constexpr const size_t COLOR_COUNT = 8;
}

namespace
{
    // 材质数据行的唯一来源：一个 URI + 行号，材质数值全部在块文件里
    constexpr char MATERIAL_DATA_URI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/gpu_driven_cull";
    constexpr uint32_t MATERIAL_DATA_ROW = 0;
}

class GPUDrivenCullApp : public ulre_example::ExampleAppBase
{
private:

    ECSContext * ecs_context   = nullptr;
    Entity *     camera_entity = nullptr;

    Geometry *                   cube_geometry = nullptr;
    PrimitiveAsset               cube_asset{};
    ::hgl::mtl::MaterialRecipe   cube_recipe{};

    // 每实体一行材质行（同配方、不同颜色）——**行不同不成批**：批键 = {program, pipeline}，
    // 行只影响 per-item 材质绑定 ⇒ 仍是 **1 个批**（CoverageVariants 已验证同一现象）。
    scene::GlobalSSBOBinding color_rows[CUBE_COUNT]{};

    bool  static_camera = false;
    float orbit_speed   = 18.0f;

    // 帧摘要常量（A6-d 判据重建试点，计划档 §10 §三.3）：**冻结相机 + 定帧**下的实跑记录。
    // 它是「删 CPU 账后画面没变」的判据：少画一批 / 错画 / 全清屏都会让摘要变。
    static constexpr uint32_t kSelfW           = 1280;
    static constexpr uint32_t kSelfH           = 720;
    static constexpr uint32_t kSelfMinDistinct = 2;      // 判据不空转守卫（全清屏 distinct==1 ⇒ FAIL）
    static constexpr uint64_t kSelfFNV         = 0x90E0745C2C7B8599ull;  // 冻结相机 + 接管下实跑记录
                                                        // （改渲染结果必须同步复核并重录）

public:

    GPUDrivenCullApp()
    {
        SetupExampleConfig({
            "GC",
            "gcdump",
            "GCSELF",
            8,
            8,
            { kSelfW, kSelfH, 0, kSelfMinDistinct, kSelfFNV }
        });
    }

    bool InitMaterial()
    {
        scene::GlobalSSBOBinding first{};
        if (!GetMaterialDataBinding(MATERIAL_DATA_URI, MATERIAL_DATA_ROW, first))
            return false;

        // 同一数据块内的相邻行：基行 + 序号，不必逐行查 URI
        for (uint i = 0; i < CUBE_COUNT; ++i)
            color_rows[i] = first.RowOffset(i);

        const ::hgl::mtl::MaterialRecipe *loaded_recipe = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Cull/GPUDrivenCull.Cube");
        if (!loaded_recipe)
            return false;
        cube_recipe = *loaded_recipe;

        if (!(cube_recipe.material_ssbo_binding = color_rows[0]).IsValid())
            return false;

        return true;
    }

    bool CreateCubeGeometry()
    {
        using namespace inline_geometry;

        auto * device           = GetDevice();
        auto * ssbo_registry    = GetManager<GlobalSSBOBufferRegistry>();

        if (!device || !ssbo_registry)
            return false;

        const GeometryVertexFormat geometry_vertex_format = CreateCubeGeometryVertexFormat();
        cube_geometry = GetGeometry("geo:builtin:cube", &geometry_vertex_format);
        if (!cube_geometry)
            return false;

        // 池行必须就位：剔除与绘制都按 geometry_id 索引 MeshDrawParams 行
        //（与 GeometryAABB **一号双表**，行号 = geometry_id）。
        cube_geometry->EnsureMeshDrawParams(ssbo_registry, device);

        if (cube_geometry->GetGeometryID() == 0)
        {
            GLogError(u8"[GPUDrivenCull] 立方体几何未拿到 MeshDrawParams 行号（geometry_id==0）");
            return false;
        }

        return true;
    }

    bool InitScene()
    {
        cube_asset = PrimitiveAsset(cube_geometry, &cube_recipe, PrimitiveType::Triangles);

        const float offset = float(GRID_DIM - 1) * 0.5f * GRID_SPACING;

        for (uint i = 0; i < CUBE_COUNT; ++i)
        {
            char name[64];
            snprintf(name, sizeof(name), "Cube_%u", i);

            Entity * e = ecs_context->CreateEntity<Entity>(name);

            const float x = float(i % GRID_DIM) * GRID_SPACING - offset;   // 纵深
            const float y = float(i / GRID_DIM) * GRID_SPACING - offset;   // 横向

            auto transform = ecs_context->Spatial().GetTransform(
                ecs_context->Spatial().CreateTransform(e->GetEntityID(), Mobility::Static));
            transform.SetLocalPosition(glm::vec3(x, y, 0.0f));
            transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
            transform.SetLocalScale(glm::vec3(CUBE_SCALE));
            transform.SetMobility(Mobility::Static);

            auto * geometry_data = e->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(e);
            hgl::ecs::MaterialData * material_data = e->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(e);

            geometry_data->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(
                geometry_data->GetOwnerID())->SetPrimitiveAsset(&cube_asset);

            MaterialData::MaterialDataAuthoringResource row_resource{};
            row_resource = color_rows[i];
            material_data->SetDataResource(row_resource);
        }

        printf("[GPUDrivenCull] %u 立方体（%ux%u 方阵；同几何 / 同配方 ⇒ 期望 **1 个批**）\n",
               CUBE_COUNT, GRID_DIM, GRID_DIM);
        fflush(stdout);

        return true;
    }

    bool InitCamera()
    {
        if (!ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");

        // 相机 = 世界级资源：经世界访问器创建/取回（实体只是宿主）
        auto * camera = ecs_context->GetOrCreateCamera(camera_entity);

        camera->control_mode = CameraControlMode::ViewModel;
        camera->target       = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance     = 26.0f;
        camera->yaw          = 0.0f;
        camera->pitch        = -32.0f;

        // 取景覆盖（dump 模式也走这里 ⇒ 两次运行的像素可比）
        if (const char * v = getenv("GC_YAW"))   camera->yaw      = (float)atof(v);
        if (const char * v = getenv("GC_PITCH")) camera->pitch    = (float)atof(v);
        if (const char * v = getenv("GC_DIST"))  camera->distance = (float)atof(v);
        if (const char * v = getenv("GC_TX"))    camera->target.x = (float)atof(v);
        if (const char * v = getenv("GC_TY"))    camera->target.y = (float)atof(v);
        if (const char * v = getenv("GC_TZ"))    camera->target.z = (float)atof(v);

        camera->is_main_camera = true;
        camera->matrix_dirty   = true;
        camera->viewport_info  = GetViewportInfo();

        return true;
    }

    bool InitCull()
    {
        // A6-d T2：**接管已强制**（opt-in 面整体删除）——主帧 mesh 批恒走 GPU 路径，
        // 不再有「未启用就不接管」的活口；本函数只剩「系统在不在」这一道检查。
        auto gpu_cull = ecs_context->GetSystem<GPUCullSystem>();
        if (!gpu_cull)
        {
            printf("[ERROR] InitCull: GPUCullSystem 未注册\n");
            return false;
        }

        printf("[GPUDrivenCull] 引擎 GPU 剔除：接管已强制（A6-d T2）\n");
        fflush(stdout);

        return true;
    }

public:

    ~GPUDrivenCullApp()
    {
        // cube_geometry 由 GeometryAssetRegistry 持有，此处不再 delete，也不交给 GeometryManager。
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.06f, 0.07f, 0.10f, 1.0f));

        ecs_context = GetECSContext();
        if (!ecs_context)
        {
            GLogError(u8"Init: no ECSContext");
            return false;
        }

        static_camera = getenv("GC_STATIC") != nullptr;

        if (const char * v = getenv("GC_ORBIT_SPEED")) orbit_speed = (float)atof(v);

        if (!InitMaterial())       return false;
        if (!CreateCubeGeometry()) return false;
        if (!InitScene())          return false;
        if (!InitCamera())         return false;
        if (!InitCull())           return false;

        if (IsSelfCheckEnabled())
        {
            // 加固（2026-10-14）：只有 `GC_SELFCHECK=1` 而没有 `GC_STATIC=1` 时相机在动 ⇒ 摘要**逐次不同**
            // （曾据此误判成「门 flaky」，实为入参没给全）⇒ 这里**自动冻结**并显式提示，与 PBR 的自动冻结同口径。
            if (!static_camera)
            {
                static_camera = true;
                GLogInfo(u8"[GCSELF] 加固：GC_SELFCHECK=1 但未给 GC_STATIC=1 ⇒ 已**自动冻结相机**"
                         u8"（摘要判据需确定取景）；要动相机请只跑不带自检的模式。");
            }
        }

        return true;
    }

    void OnTick(double delta_time) override
    {
        // 轨道相机：让立方体随视锥进出，肉眼可见剔除在动。
        // GC_STATIC=1 冻结 ⇒ 取景确定，供像素判据使用。
        // 注意：不缓存相机组件指针（pass 相机一上场就变），每帧经世界访问器现取。
        if (!static_camera && ecs_context && camera_entity)
        {
            auto * camera = ecs_context->GetCameraByEntity(camera_entity);
            if (camera)
            {
                camera->yaw         += orbit_speed * float(delta_time);
                camera->matrix_dirty = true;
            }
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<GPUDrivenCullApp>(
        OS_TEXT("GPU-Driven Frustum Cull: 8x8 cubes, engine GPUCullSystem takeover"),
        argc, argv, 1280, 720);
}
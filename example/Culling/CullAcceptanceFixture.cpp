// CullAcceptanceFixture —— P5-B 的 D7 验收台架（零误剔除门禁的场景源）。
//
// 只装配场景 + 相机；剔除完全交给引擎 `ecs::GPUCullSystem`。判据不写死像素：
// 台架跑起来后由 `run_cull_acceptance`（DebugBridge / MCP）按「Baseline 可见身份 ∩
// 两阶段最终拒绝」判定，缺证据只能得 UNKNOWN。
//
// 场景（`CAF_SCENARIO`，非法值 fail-fast 非 0）：
//   E1  静态多部件：9×2 个独立立方体图元 / 8 条材质行，相机轨道旋转
//   E2  高遮挡网格：8x8 立方体阵列 + 左半遮挡墙（HZB 跨越、边缘像素多）
//   E3  动态遮挡物：同 E2，遮挡墙在 `CAF_DYNAMIC_FRAME` 移开（Late 同帧补画）
//   E4  相机瞬移：同 E2，`CAF_DYNAMIC_FRAME` 时 yaw 跳 165°（历史失效 ⇒ 全量 Late）
//   E5  AlphaTest：网格 + 遮挡墙 + alpha=0.85 镂空体 + alpha=0.25 全裁体 + 混合体
//       （alpha-test 仍走不透明剔除；alpha<cutoff 的体素在 Baseline 也不可见；
//        混合体不进 HZB，用于确认透明旁路不被误判成误剔除）
//
// env：
//   CAF_SCENARIO=E1..E5     场景（默认 E1）
//   CAF_FRAMES=N            跑 N 帧后退出（**验收必须给**，图形运行须有限帧）
//   CAF_FRAME_SLEEP_US=N    每帧额外休眠 N 微秒（验收桥接窗口用；默认 0=全速）
//   CAF_STATIC=1            冻结相机（E1 的轨道旋转也停）
//   CAF_DYNAMIC_FRAME=N     E3/E4 的动作帧（默认 2）
//   CAF_YAW/CAF_PITCH/CAF_DIST/CAF_TX/CAF_TY/CAF_TZ  相机覆盖
//
// 所有几何来自 `geo:builtin:*` 与 ShaderLibrary 内的材质块 ⇒ 不依赖 `res/`，
// 任意机器上都能复跑。

#include<hgl/app/WorkManager.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/color/Color.h>
#include<hgl/log/Log.h>
#include<hgl/time/Time.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/debug/DebugViewController.h>
#include<hgl/mtl/DebugViewMode.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/support/transform/TransformID.h>

#include<glm/glm.hpp>

#include<cstdlib>

#include "../Shared/ExampleAppBase.h"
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
    constexpr char kCubeRecipeURI[] =
        "rcp:pack(ShaderLibrary):asset/recipe/Examples/Cull/GPUDrivenCull.CubeOpaque";
    constexpr char kAlphaTestRecipeURI[] =
        "rcp:pack(res):asset/recipe/Examples/Material/AlphaModes.LitAlphaTest";
    constexpr char kAlphaBlendRecipeURI[] =
        "rcp:pack(res):asset/recipe/Examples/Material/AlphaModes.LitAlphaBlend";
    constexpr char kCubeMaterialURI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/cull_identity_pbr";
    constexpr char kAlphaMaterialURI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/alpha_modes";

    constexpr uint32_t kGridDim = 8;
    constexpr float kGridSpacing = 2.6f;
    constexpr float kItemScale = 0.9f;
    constexpr uint32_t kMaterialRows = 8;

    enum class CafScenario : uint8_t
    {
        E1StaticMultiPart = 1,
        E2OccludedGrid = 2,
        E3DynamicOccluder = 3,
        E4CameraTeleport = 4,
        E5AlphaTest = 5,
    };
}

class CullAcceptanceFixtureApp : public ulre_example::ExampleAppBase
{
private:
    ECSContext * ecs_context = nullptr;
    Entity * camera_entity = nullptr;

    Geometry * cube_geometry = nullptr;
    

    ::hgl::mtl::MaterialRecipe cube_recipe{};
    ::hgl::mtl::MaterialRecipe alpha_test_recipe{};
    ::hgl::mtl::MaterialRecipe alpha_blend_recipe{};

    GlobalSSBOBinding cube_rows[kMaterialRows]{};
    GlobalSSBOBinding alpha_rows[kMaterialRows]{};

    PrimitiveAsset cube_asset{};

    PrimitiveAsset alpha_test_asset{};
    PrimitiveAsset alpha_blend_asset{};

    CafScenario scenario = CafScenario::E1StaticMultiPart;
    bool static_camera = false;
    uint32_t dynamic_frame = 2u;
    uint32_t frame_index = 0u;

    // 帧节流（验收桥接窗口）：`CAF_FRAME_SLEEP_US` 微秒/帧，0=全速。
    double frame_sleep_sec = 0.0;

    // 调试视图延迟请求：首几帧 GPU-driven 批尚未接管（override 未生效时
    // DebugViewPass 会按 `unsupported_scene_batch` 失败并锁存复位），
    // 等批进入稳态后再请求，避免瞬态失败把视图永久关掉。
    static constexpr uint32_t kDebugViewRequestFrame = 10u;
    ::hgl::mtl::DebugViewMode debug_view_mode = ::hgl::mtl::DebugViewMode::Off;
    bool debug_view_pending = false;

    Entity * occluder_entity = nullptr;
    TransformID occluder_transform{};
    bool dynamic_action_done = false;
    uint32_t entity_serial = 0u;

    bool LoadRecipesAndRows()
    {
        const ::hgl::mtl::MaterialRecipe * cube_loaded = GetRecipe(kCubeRecipeURI);
        const ::hgl::mtl::MaterialRecipe * test_loaded = GetRecipe(kAlphaTestRecipeURI);
        const ::hgl::mtl::MaterialRecipe * blend_loaded = GetRecipe(kAlphaBlendRecipeURI);
        if (!cube_loaded || !test_loaded || !blend_loaded)
        {
            GLogError(u8"[CAF] 材质配方缺失（Cull cube / AlphaModes test+blend）");
            return false;
        }
        cube_recipe = *cube_loaded;
        alpha_test_recipe = *test_loaded;
        alpha_blend_recipe = *blend_loaded;

        GlobalSSBOBinding first{};
        if (!GetMaterialDataBinding(kCubeMaterialURI, 0u, first))
            return false;
        for (uint32_t i = 0; i < kMaterialRows; ++i)
            cube_rows[i] = first.RowOffset(i);

        if (!GetMaterialDataBinding(kAlphaMaterialURI, 0u, first))
            return false;
        for (uint32_t i = 0; i < kMaterialRows; ++i)
            alpha_rows[i] = first.RowOffset(i);

        cube_recipe.material_ssbo_binding = cube_rows[0];
        alpha_test_recipe.material_ssbo_binding = alpha_rows[0];
        alpha_blend_recipe.material_ssbo_binding = alpha_rows[1];

        return cube_recipe.material_ssbo_binding.IsValid();
    }

    bool CreateGeometries()
    {
        auto * device = GetDevice();
        auto * ssbo_registry = GetManager<GlobalSSBOBufferRegistry>();
        if (!device || !ssbo_registry)
            return false;

        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::Normal,   VF_V3F},
            {VertexSemantic::TexCoord, VF_V2F},
        };

        cube_geometry = GetGeometry("geo:builtin:cube", &gvf);
        if (!cube_geometry)
        {
            GLogError(u8"[CAF] 内置几何缺失（cube）");
            return false;
        }

        for (Geometry * geometry : {cube_geometry})
        {
            geometry->EnsureMeshDrawParams(ssbo_registry, device);
            if (geometry->GetGeometryID() == 0u)
            {
                GLogError(u8"[CAF] 几何未拿到 MeshDrawParams 行号（geometry_id==0）");
                return false;
            }
        }
        return true;
    }

    Entity * AddPrimitive(const char * tag, PrimitiveAsset * asset,
                          const glm::vec3 & position, const glm::vec3 & scale,
                          Mobility mobility, const GlobalSSBOBinding & row,
                          TransformID * out_transform = nullptr)
    {
        AnsiString name = "CAF_";
        name += tag;
        name += AnsiString::numberOf(++entity_serial);

        Entity * entity = ecs_context->CreateEntity<Entity>(name);
        if (!entity)
            return nullptr;

        const TransformID transform_id =
            ecs_context->Spatial().CreateTransform(
                entity->GetEntityID(), mobility);
        auto transform = ecs_context->Spatial().GetTransform(transform_id);
        transform.SetLocalPosition(position);
        transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        transform.SetLocalScale(scale);
        transform.SetMobility(mobility);
        if (out_transform)
            *out_transform = transform_id;

        auto * geometry_data =
            entity->GetContextAs<ECSContext>()->GetOrCreateGeometryData(entity);
        auto * material_data =
            entity->GetContextAs<ECSContext>()->RenderData().GetOrCreateMaterialData(entity);
        if (!geometry_data || !material_data)
            return nullptr;

        geometry_data->GetOwner()
            ->GetContextAs<ECSContext>()
            ->GetOrCreateGeometryData(geometry_data->GetOwnerID())
            ->SetPrimitiveAsset(asset);

        MaterialData::MaterialDataAuthoringResource resource{};
        resource = row;
        material_data->SetDataResource(resource);
        return entity;
    }

    void AddGrid(const float offset, const uint32_t row_count)
    {
        for (uint32_t i = 0; i < kGridDim * kGridDim; ++i)
        {
            const float x = float(i % kGridDim) * kGridSpacing - offset;
            const float y = float(i / kGridDim) * kGridSpacing - offset;
            const GlobalSSBOBinding row = cube_rows[i % row_count];
            AddPrimitive("Cube", &cube_asset,
                         glm::vec3(x, y, 0.8f), glm::vec3(kItemScale),
                         Mobility::Static, row);
        }
    }

    Entity * AddOccluder()
    {
        // 左半侧大板：与相机取景（yaw≈0 沿 +Y 看）形成确定性遮挡边界。
        return AddPrimitive("Wall", &cube_asset,
                            glm::vec3(-5.4f, 0.0f, 2.2f),
                            glm::vec3(6.0f, 12.0f, 3.2f),
                            scenario == CafScenario::E3DynamicOccluder
                                ? Mobility::Movable
                                : Mobility::Static,
                            cube_rows[3], &occluder_transform);
    }

    bool BuildScene()
    {
        cube_asset = PrimitiveAsset(cube_geometry, &cube_recipe, PrimitiveType::Triangles);

        alpha_test_asset = PrimitiveAsset(cube_geometry, &alpha_test_recipe, PrimitiveType::Triangles);
        alpha_blend_asset = PrimitiveAsset(cube_geometry, &alpha_blend_recipe, PrimitiveType::Triangles);

        const float offset = float(kGridDim - 1) * 0.5f * kGridSpacing;

        switch (scenario)
        {
        case CafScenario::E1StaticMultiPart:
            for (uint32_t i = 0; i < 9u; ++i)
            {
                const float x = float(i % 3u) * 3.0f - 3.0f;
                const float y = float(i / 3u) * 3.0f - 3.0f;
                AddPrimitive("PartCube", &cube_asset,
                             glm::vec3(x, y, 1.0f), glm::vec3(1.2f),
                             Mobility::Static, cube_rows[i % kMaterialRows]);
                AddPrimitive("PartCubeHigh", &cube_asset,
                             glm::vec3(x, y, 2.8f), glm::vec3(0.9f),
                             Mobility::Static, cube_rows[(i + 3u) % kMaterialRows]);
            }
            break;
        case CafScenario::E2OccludedGrid:
        case CafScenario::E3DynamicOccluder:
        case CafScenario::E4CameraTeleport:
            AddGrid(offset, kMaterialRows);
            occluder_entity = AddOccluder();
            if (!occluder_entity)
                return false;
            break;
        case CafScenario::E5AlphaTest:
            AddGrid(offset, kMaterialRows);
            occluder_entity = AddOccluder();
            if (!occluder_entity)
                return false;
            // alpha=0.85 > cutoff 0.5 ⇒ 可见；alpha=0.25 < cutoff ⇒ 全裁（Baseline 也看不到）。
            AddPrimitive("AlphaKeep", &alpha_test_asset,
                         glm::vec3(offset + 2.0f, -offset - 2.0f, 1.0f),
                         glm::vec3(1.4f), Mobility::Static, alpha_rows[1]);
            AddPrimitive("AlphaCut", &alpha_test_asset,
                         glm::vec3(offset + 5.0f, -offset - 2.0f, 1.0f),
                         glm::vec3(1.4f), Mobility::Static, alpha_rows[5]);
            AddPrimitive("Blend", &alpha_blend_asset,
                         glm::vec3(offset + 3.5f, -offset + 1.5f, 1.6f),
                         glm::vec3(1.4f), Mobility::Movable, alpha_rows[3]);
            break;
        }

        return ecs_context->GetSystem<GPUCullSystem>() != nullptr;
    }

    bool InitCamera()
    {
        if (!ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        auto * camera = ecs_context->GetOrCreateCamera(camera_entity);
        if (!camera)
            return false;

        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f, 0.0f, 1.2f);
        camera->distance = 18.0f;
        camera->yaw = 18.0f;
        camera->pitch = -22.0f;

        if (scenario != CafScenario::E1StaticMultiPart)
        {
            camera->target = math::Vector3f(0.0f, 0.0f, 1.0f);
            camera->distance = 16.0f;
            camera->yaw = 0.0f;
            camera->pitch = -12.0f;
        }

        if (const char * v = getenv("CAF_YAW"))   camera->yaw = (float)atof(v);
        if (const char * v = getenv("CAF_PITCH")) camera->pitch = (float)atof(v);
        if (const char * v = getenv("CAF_DIST"))  camera->distance = (float)atof(v);
        if (const char * v = getenv("CAF_TX"))    camera->target.x = (float)atof(v);
        if (const char * v = getenv("CAF_TY"))    camera->target.y = (float)atof(v);
        if (const char * v = getenv("CAF_TZ"))    camera->target.z = (float)atof(v);

        camera->is_main_camera = true;
        camera->matrix_dirty = true;
        camera->viewport_info = GetViewportInfo();
        return true;
    }

    bool ParseScenario()
    {
        const char * value = getenv("CAF_SCENARIO");
        if (!value || value[0] == '\0')
            return true;

        const AnsiString text(value);
        if (text == "E1" || text == "e1")
            scenario = CafScenario::E1StaticMultiPart;
        else if (text == "E2" || text == "e2")
            scenario = CafScenario::E2OccludedGrid;
        else if (text == "E3" || text == "e3")
            scenario = CafScenario::E3DynamicOccluder;
        else if (text == "E4" || text == "e4")
            scenario = CafScenario::E4CameraTeleport;
        else if (text == "E5" || text == "e5")
            scenario = CafScenario::E5AlphaTest;
        else
        {
            GLogError(u8"[CAF] Invalid CAF_SCENARIO='%s' (expected E1|E2|E3|E4|E5)",
                      value);
            return false;
        }
        return true;
    }

public:
    CullAcceptanceFixtureApp()
    {
        SetupExampleConfig({
            "CAF",
            "cafdump",
            "CAFSELF",
            8,
            8,
            {}
        });
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.06f, 0.07f, 0.10f, 1.0f));

        ecs_context = GetECSContext();
        if (!ecs_context)
        {
            GLogError(u8"[CAF] 无 ECSContext");
            return false;
        }

        if (!ParseScenario())
            return false;

        static_camera = getenv("CAF_STATIC") != nullptr;
        if (const char * v = getenv("CAF_FRAME_SLEEP_US"))
            frame_sleep_sec = atof(v) * 1e-6;
        if (const char * v = getenv("CAF_DYNAMIC_FRAME"))
            dynamic_frame = (uint32_t)atoi(v);

        if (!LoadRecipesAndRows()) return false;
        if (!CreateGeometries())   return false;
        if (!BuildScene())         return false;
        if (!InitCamera())         return false;

        // D7 基线身份来自 `cull_identity` 独立离屏视图：定帧自动运行时只能由
        // 应用侧请求一次（桥接侧的 RequestMode 会被逐帧状态机复位）。
        // 这里只登记，实际 RequestMode 推迟到 `kDebugViewRequestFrame` 帧之后，
        // 让 GPU-driven 批先接管（否则首帧瞬态失败会锁存关闭视图）。
        if (const char * debug_view = getenv("CAF_DEBUG_VIEW"))
        {
            ::hgl::mtl::DebugViewMode mode = ::hgl::mtl::DebugViewMode::Off;
            if (!::hgl::mtl::ParseDebugViewMode(debug_view, mode))
            {
                GLogError(u8"[CAF] Invalid CAF_DEBUG_VIEW='%s'", debug_view);
                return false;
            }
            debug_view_mode = mode;
            debug_view_pending = true;
            GLogInfo(u8"[CAF] CAF_DEBUG_VIEW=%s (deferred to frame %u)",
                     ::hgl::mtl::GetDebugViewModeName(mode), kDebugViewRequestFrame);
        }

        GLogInfo(u8"[CAF] scenario=E%u static=%d dynamic_frame=%u",
                 static_cast<uint32_t>(scenario), static_camera ? 1 : 0,
                 dynamic_frame);
        return true;
    }

    void OnTick(double delta_time) override
    {
        if (frame_sleep_sec > 0.0)
            SleepSecond(frame_sleep_sec);

        ++frame_index;

        if (debug_view_pending && frame_index >= kDebugViewRequestFrame)
        {
            // 每帧重试直到 applied 生效：DebugViewPass 对瞬时失败会锁存复位
            // （SetStatus→RequestMode(Off)），单次请求可能被一帧的
            // `unsupported_scene_batch` 永久关掉。
            if (DebugViewController::GetAppliedMode() == debug_view_mode)
            {
                debug_view_pending = false;
                GLogInfo(u8"[CAF] debug view applied: %s (frame %u)",
                         ::hgl::mtl::GetDebugViewModeName(debug_view_mode), frame_index);
            }
            else if (!DebugViewController::RequestMode(debug_view_mode))
            {
                GLogError(u8"[CAF] DebugViewController::RequestMode failed");
            }
        }

        auto * camera = ecs_context && camera_entity
            ? ecs_context->GetCameraByEntity(camera_entity)
            : nullptr;

        if (scenario == CafScenario::E1StaticMultiPart && !static_camera && camera)
        {
            camera->yaw += 22.0f * float(delta_time);
            camera->matrix_dirty = true;
        }

        if (dynamic_action_done || frame_index < dynamic_frame)
            return;
        dynamic_action_done = true;

        if (scenario == CafScenario::E3DynamicOccluder && occluder_entity)
        {
            // 遮挡物同帧移开：Early 用的是旧 Hi-Z ⇒ 全拒；Late 必须补画。
            auto transform =
                ecs_context->Spatial().GetTransform(occluder_transform);
            transform.SetLocalPosition(glm::vec3(-80.0f, 0.0f, -20.0f));
        }
        else if (scenario == CafScenario::E4CameraTeleport && camera)
        {
            // 历史失效：上一帧的 Hi-Z 与新视角几乎无重叠 ⇒ 只能全量 Late。
            camera->yaw += 165.0f;
            camera->matrix_dirty = true;
        }
    }
};

int os_main(int argc, os_char ** argv)
{
    // D4：分辨率钩子。HZB 整条 mip 链须 ≤4MiB（引擎单次 buffer 抓帧上限）才能
    // 一帧原子读回；默认 1280×720 链约 4.9MB 会被迫分块而跨帧。台架用小分辨率
    // （含奇数）即可单次抓全链，同时覆盖 ceil-half 奇数末级 clamp。
    int width = 1280, height = 720;
    if (const char * v = getenv("CAF_WIDTH"))  width = atoi(v);
    if (const char * v = getenv("CAF_HEIGHT")) height = atoi(v);
    if (width < 16)  width = 16;
    if (height < 16) height = 16;
    return RunFramework<CullAcceptanceFixtureApp>(
        OS_TEXT("Cull Acceptance Fixture: E1-E5 scenes for the D7 zero-miscull gate"),
        argc, argv, width, height);
}

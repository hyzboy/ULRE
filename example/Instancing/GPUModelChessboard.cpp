// GPUModelChessboard —— 「GPU 常驻模型模板」的正式示例（ECS Model Template 全链路首秀）
//
// 演示内容（对应落地计划 T1~T8 的运行期形态）：
//   · 10×10 = 100 个**棋盘模型**实例摆成大方阵，远看即一张巨型棋盘格
//   · 棋盘模型 = 1 个 **GPU 模板**（3 个部件：底板 / 台面 / 中央钮，全部复用
//     内置单位立方体几何，部件间只差 local_matrix）；`RegisterModelTemplate`
//     一次进 VRAM 模板池后，**场景里再加一个棋盘 = 实体树上加一行**，
//     部件展开 / 逐实例矩阵 / 剔除全部在 GPU 内完成（entity_gpu_cull.glsl）
//   · 逐实例颜色 = T6.4 的 `InstanceCustomDataPool`：浅 / 深两行自定义色，
//     实体按 `(col+row)&1` 挂 `GPUModelRefComponent::custom_data_index` ⇒
//     **同一个模板、同一条批次**画出黑白交替，CPU 零材质分支
//   · 静态 / 可动混排：每 6 个棋盘取 1 为 `Mobility::Movable`，上下浮动，
//     演示双区 TRS 竞技场 + 前帧矩阵（Phase 7）对动目标的接管
//   · 相机绕方阵轨道旋转 ⇒ 展开实例随视锥进出，剔除账在动
//
// 判据（可自动判定）：
//   · 引擎日志 `[T3i] GPU cull draw override ENGAGED`（接管恒开，A6-d T2）
//   · `[ModelTemplateManager] 模板注册 id=... parts=3`（模板真的进了池）
//   · 帧摘要自检：`CB_SELFCHECK=1`（第 8 帧回读颜色靶 ⇒ {distinct, FNV-1a 64}
//     比对内联常量；口径与 GPUDrivenCull 一致：Debug 钉像素 / Release 钉下限）
//   · 0 VUID / 0 `[ERROR]`
//
// env：
//   CB_STATIC=1             冻结相机与浮动 ⇒ 取景确定，摘要判据不被时序干扰
//   CB_FRAMES=N             跑 N 帧后退出
//   CB_DUMP=<tag>           第 8 帧帧内回读落原始字节后退出
//   CB_SELFCHECK=1          帧摘要自检（PASS 退 0 / FAIL 退 1；自动冻结）
//   CB_ORBIT_SPEED=<deg/s>  轨道转速（默认 14）
//   CB_DEBUG_VIEW=<mode>    请求独立离屏调试视图（world_normal/shading_normal/
//                            base_color/surface/emissive/uv0/world_position/
//                            meshlet/geometry_id/cull_identity/off）；非法值直接报错退出
//   CB_YAW/CB_PITCH/CB_DIST/CB_TX/CB_TY/CB_TZ  相机覆盖（取景迭代，无需重编）

#include<hgl/app/WorkManager.h>
#include<hgl/scene/vulkan/assets/ModelAsset.h>
#include<hgl/scene/vulkan/assets/ModelTemplateManager.h>
#include<hgl/scene/vulkan/assets/GeometryAsset.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/ecs/support/material/ManagedModelTemplate.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/scene/mesh/StaticMesh.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/InstanceCustomData.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/MaterialResolver.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/GPUModelRefComponent.h>
#include<hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#if ULRE_ENABLE_DEBUG_VIEW
#include<hgl/ecs/support/debug/DebugViewController.h>
#endif
#include<hgl/render/contracts/DebugViewMode.h>
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/log/Log.h>
#include<hgl/log/Log.h>
#if ULRE_ENABLE_PROFILING
#include<hgl/render/vulkan/VKQueryProfiler.h>
#endif

#include"../Shared/ExampleAppBase.h"

#include<glm/glm.hpp>
#include<cmath>
#include<cstdio>
#include<cstdlib>
#include<string>
#include<vector>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;


using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    // 棋盘本体全部由**内置单位立方体**（±0.5）拼出：部件只差模板内的 local_matrix。
    GeometryVertexFormat CreateCubeGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::Normal,   VF_V3F},
        };
        return gvf;
    }

    // ⚠ 世界是 **Z 轴向上** ⇒ 水平面 = XY、竖向 = Z（与 GPUDrivenCull 同款地板式方阵）。
    constexpr uint  BOARD_DIM     = 10;              // 10×10 = 100 个棋盘实例
    constexpr uint  BOARD_COUNT   = BOARD_DIM * BOARD_DIM;
    constexpr float BOARD_SPACING = 1.25f;           // 底板宽 1.12 ⇒ 留 0.13 缝

    // 模板部件：底板 / 台面（略窄一圈、压在底板上）/ 中央钮（棋子意象）
    struct PartDef
    {
        const char *name;
        math::Vector3f scale;
        math::Vector3f translation;
    };

    static const PartDef kParts[] =
    {
        { "Base",    { 1.12f, 1.12f, 0.06f }, { 0.0f, 0.0f, 0.030f } },
        { "Surface", { 0.98f, 0.98f, 0.03f }, { 0.0f, 0.0f, 0.075f } },
        { "Knob",    { 0.16f, 0.16f, 0.20f }, { 0.0f, 0.0f, 0.190f } },
    };
    constexpr size_t PART_COUNT = sizeof(kParts) / sizeof(kParts[0]);

    // 逐实例自定义色：浅色格 / 深色格（材质行是白 ⇒ 最终画面色 = 本色）
    static const math::Vector4f kLightColor(0.87f, 0.83f, 0.74f, 1.0f);
    static const math::Vector4f kDarkColor (0.16f, 0.17f, 0.20f, 1.0f);

    // 可动子集：每 6 个棋盘取 1 个上下浮动（演示双区 TRS + 前帧矩阵）
    constexpr uint  MOVER_STRIDE = 6;
    constexpr float MOVER_AMP    = 0.06f;
    constexpr float MOVER_SPEED  = 2.4f;   // rad/s
}

namespace
{
    // 材质数据块：一行中性白，颜色差异全部走逐实例自定义色
    constexpr char MATERIAL_DATA_URI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/gpu_model_chessboard";
    constexpr uint32_t MATERIAL_DATA_ROW = 0;
}

class GPUModelChessboardApp : public ulre_example::ExampleAppBase
{
public:

    GPUModelChessboardApp()
    {
        SetupExampleConfig({
            "CB",
            "cbdump",
            "CBSELF",
            kSelfCheckFrame,
            8,
            { kSelfW, kSelfH, 0, kSelfMinDistinct, kSelfFNV }
        });
    }

private:

    ECSContext * ecs_context   = nullptr;
    Entity *     camera_entity = nullptr;

    // 共享几何 / 材质（模板部件与实体代表图元用**同一个** PrimitiveAsset）
    Geometry *                 cube_geometry = nullptr;
    GeometryHandle             cube_handle{};
    ManagedModelTemplate       board_template{};
    PrimitiveAsset             cube_asset{};
    ::hgl::mtl::MaterialRecipe board_recipe{};
    scene::GlobalSSBOBinding   base_row{};

    // GPU 模板与受管共享色行号（Init 期注册，收尾归还）
    uint32_t template_id    = 0;
    hgl::ValueArray<EntityID> board_entities;
    uint32_t custom_light   = 0;   ///< 受管共享基础色行号（≠0，行 0 是哨兵）
    uint32_t custom_dark    = 0;

    struct Mover
    {
        TransformID tid;
        float x, y, base_z, phase;
    };
    std::vector<Mover> movers;

    double time = 0.0;

    bool  static_scene  = false;
    float orbit_speed   = 14.0f;

    // P5-C：`CB_HZB_BENCH=1` 定帧 GPU 基准输出（每个 pass 的 gpu_ms + 调用计数）。
    bool     hzb_bench          = false;
    bool     hzb_bench_printed  = false;
    uint32_t hzb_bench_frames   = 0;
    uint32_t hzb_bench_sample   = 8;

    // 帧摘要常量：**冻结场景 + 定帧 40** 下 Debug 实跑记录（CB_STATIC 口径，
    // 相机与浮动同时冻结）。判据帧与 DamagedHelmet/FlightHelmet 同口径取第 40 帧
    // （实测第 8 帧起逐帧摘要已完全一致，取 40 帧纯为与其他两例对齐）。
    // 改渲染结果必须同步复核并重录。
    static constexpr uint32_t kSelfCheckFrame  = 40;
    static constexpr uint32_t kSelfW           = 1280;
    static constexpr uint32_t kSelfH           = 720;
    static constexpr uint32_t kSelfMinDistinct = 2;
    static constexpr uint64_t kSelfFNV         = 0x0C85065FA52E007Dull;  // 冻结相机 + 定帧 40 实跑记录
                                                                        // （2026-12 R7 重录：跨两次独立进程、
                                                                        // FRAMEDIGEST_PERFRAME 40 帧逐帧同值；
                                                                        // 旧常量 0x1E7512FCCA62A5A9 为定帧 8 的陈旧基线）

private:

    /// 稳定帧 GPU 基准输出：对 `GpuQueryProfiler` 历史里最近 `hzb_bench_sample`
    /// 帧按 pass 名求均值。行格式稳定供 `tools/hzb-acceptance/bench.py` 解析。
#if ULRE_ENABLE_PROFILING
    bool PrintHZBBench()
    {
        GpuQueryProfiler *profiler = GpuQueryProfiler::GetActive();
        GpuQueryProfiler::FrameMetric history[GpuQueryProfiler::kHistoryFrames]{};
        const uint32_t count = profiler
            ? profiler->GetHistorySnapshot(history, GpuQueryProfiler::kHistoryFrames)
            : 0u;
        if (count == 0u)
        {
            printf("[HZB_BENCH] unavailable mode=%s reason=no_gpu_history\n",
                   getenv("ULRE_HZB_MODE") ? getenv("ULRE_HZB_MODE") : "default");
            fflush(stdout);
            return true;
        }

        const uint32_t sample = count < hzb_bench_sample ? count : hzb_bench_sample;
        const char * mode = getenv("ULRE_HZB_MODE");
        if (!mode || mode[0] == '\0')
            mode = "default";

        struct PassSum
        {
            char     name[64];
            double   gpu_ms;
            uint64_t fragments;
            uint64_t compute;
            uint64_t task;
            uint64_t mesh;
        };
        PassSum sums[GpuQueryProfiler::kMaxPassesPerFrame]{};
        uint32_t pass_count = 0u;
        double total_gpu_ms = 0.0;
        // P2 完整样本口径（来源 P1 FrameMetric）：窗口内 partial 帧数与丢弃 pass 总数。
        // bench.py 只统计 partial==0 && dropped==0 的完整样本，避免强收子集污染均值。
        uint32_t partial_frames = 0u;
        uint32_t dropped_total  = 0u;

        for (uint32_t i = count - sample; i < count; ++i)
        {
            total_gpu_ms += history[i].total_gpu_ms;
            if (history[i].partial)
                ++partial_frames;
            dropped_total += history[i].dropped_pass_count;
            for (uint32_t p = 0; p < history[i].pass_count; ++p)
            {
                const GpuQueryProfiler::PassMetric &metric = history[i].passes[p];
                uint32_t index = 0u;
                for (; index < pass_count; ++index)
                    if (hgl::strcmp(sums[index].name, metric.name.c_str()) == 0)
                        break;
                if (index == pass_count)
                {
                    if (pass_count >= GpuQueryProfiler::kMaxPassesPerFrame)
                        continue;
                    hgl::strcpy(sums[index].name,
                                static_cast<int>(sizeof(sums[index].name)),
                                metric.name);
                    ++pass_count;
                }
                sums[index].gpu_ms += metric.gpu_ms > 0.0 ? metric.gpu_ms : 0.0;
                if (metric.has_stats)
                {
                    sums[index].fragments += metric.stats[GpuQueryProfiler::StatFragmentShaderInvocations];
                    sums[index].compute   += metric.stats[GpuQueryProfiler::StatComputeShaderInvocations];
                    sums[index].task      += metric.stats[GpuQueryProfiler::StatTaskShaderInvocations];
                    sums[index].mesh      += metric.stats[GpuQueryProfiler::StatMeshShaderInvocations];
                }
            }
        }

        printf("[HZB_BENCH] mode=%s frames=%u sample=%u total_gpu_ms=%.4f passes=%u partial=%u dropped=%u\n",
               mode, hzb_bench_frames, sample, total_gpu_ms / double(sample),
               pass_count, partial_frames, dropped_total);
        for (uint32_t i = 0; i < pass_count; ++i)
        {
            printf("[HZB_BENCH] pass=%s gpu_ms=%.4f fragments=%llu compute=%llu task=%llu mesh=%llu\n",
                   sums[i].name, sums[i].gpu_ms / double(sample),
                   (unsigned long long)(sums[i].fragments / sample),
                   (unsigned long long)(sums[i].compute / sample),
                   (unsigned long long)(sums[i].task / sample),
                   (unsigned long long)(sums[i].mesh / sample));
        }
        fflush(stdout);
        return true;
    }
#else
    bool PrintHZBBench()
    {
        GLogWarning(u8"[HZB_BENCH] unavailable: ULRE_ENABLE_PROFILING=OFF");
        return true;
    }
#endif

    bool InitMaterial()
    {
        if (!GetMaterialDataBinding(MATERIAL_DATA_URI, MATERIAL_DATA_ROW, base_row))
            return false;

        const ::hgl::mtl::MaterialRecipe *loaded_recipe = GetRecipe("rcp:pack(res):asset/recipe/Examples/Instancing/GPUModelChessboard.Board");
        if (!loaded_recipe)
            return false;
        board_recipe = *loaded_recipe;

        if (!(base_row).IsValid())
            return false;

        return true;
    }

    bool CreateCubeGeometry()
    {
        auto * device        = GetDevice();
        auto * ssbo_registry = GetManager<GlobalSSBOBufferRegistry>();

        if (!device || !ssbo_registry)
            return false;

        const GeometryVertexFormat geometry_vertex_format = CreateCubeGeometryVertexFormat();
        GeometryAssetRegistry * geometry_registry = GetGeometryAssetRegistry();
        GeometryAsset * cube_asset = geometry_registry
            ? geometry_registry->GetOrLoadURI(OS_TEXT("geo:builtin:cube"), &geometry_vertex_format)
            : nullptr;
        cube_geometry = cube_asset ? cube_asset->GetGeometry() : nullptr;
        cube_handle = geometry_registry && cube_asset
            ? geometry_registry->HandleOf(cube_asset) : GeometryHandle{};
        if (!cube_geometry || !cube_handle.IsValid())
            return false;

        // 池行必须就位：剔除与绘制都按 geometry_id 索引 MeshDrawParams 行
        cube_geometry->EnsureMeshDrawParams(ssbo_registry, device);

        if (cube_geometry->GetGeometryID() == 0)
        {
            GLogError(u8"[GPUModelChessboard] 立方体几何未拿到 MeshDrawParams 行号（geometry_id==0）");
            return false;
        }

        return true;
    }

    /**
     * @brief 把「3 部件棋盘」打包进 GPU 模板池（一次性，之后场景侧只增实体行）。
     *
     * content 只在本函数内存在：`RegisterModelTemplate` 当场把行数据写进
     * `ModelTemplatePool` / `ModelPartPool`（VRAM 常驻），不留 CPU 引用。
     */
    bool RegisterBoardTemplate()
    {
        if (!cube_handle.IsValid())
            return false;

        ManagedModelPartInput parts[PART_COUNT]{};
        for (size_t p = 0; p < PART_COUNT; ++p)
        {
            ManagedModelPartInput &part = parts[p];
            part.geometry_handle = cube_handle;
            part.local_matrix = glm::translate(glm::mat4(1.0f),
                                                glm::vec3(kParts[p].translation.x,
                                                          kParts[p].translation.y,
                                                          kParts[p].translation.z));
            part.local_matrix = glm::scale(part.local_matrix,
                                           glm::vec3(kParts[p].scale.x,
                                                     kParts[p].scale.y,
                                                     kParts[p].scale.z));
            part.local_bounds = math::AABB(math::Vector3f(-0.5f, -0.5f, -0.5f),
                                           math::Vector3f(1.0f, 1.0f, 1.0f));
            part.primitive_type = PrimitiveType::Triangles;
            part.uses_instance_material = true;
        }

        const ModelTemplateBuildStatus status =
            PrepareManagedModelTemplate(ecs_context, parts, PART_COUNT, board_template);
        if (status != ModelTemplateBuildStatus::Ready || !board_template.IsReady())
        {
            printf("[ERROR] RegisterBoardTemplate: 受管模板准备失败 status=%d\n", static_cast<int>(status));
            return false;
        }
        template_id = board_template.template_id;

        // 两份共享基础色交由世界受管行持有（不再手工 Acquire/Write 裸池行）；
        // 实体只引用解析后的行号，卸载/清理时由世界按提交凭据归还。
        custom_light = ecs_context->RenderData().AcquireSharedCustomColor(kLightColor);
        custom_dark  = ecs_context->RenderData().AcquireSharedCustomColor(kDarkColor);

        if (custom_light == 0 || custom_dark == 0)
        {
            if (custom_light != 0u)
                ecs_context->RenderData().ReleaseSharedCustomColor(custom_light);
            if (custom_dark != 0u)
                ecs_context->RenderData().ReleaseSharedCustomColor(custom_dark);
            custom_light = 0u;
            custom_dark  = 0u;
            if (!ReleaseManagedModelTemplate(ecs_context, board_template))
                printf("[ERROR] RegisterBoardTemplate: 模板回滚失败\n");
            template_id = 0u;
            printf("[ERROR] RegisterBoardTemplate: 自定义数据行发号失败\n");
            return false;
        }

        printf("[GPUModelChessboard] 模板 id=%u parts=%u｜自定义色行 light=%u dark=%u\n",
               template_id, static_cast<uint>(PART_COUNT), custom_light, custom_dark);
        fflush(stdout);

        return true;
    }

    bool InitScene()
    {
        cube_asset = PrimitiveAsset(cube_geometry, &board_recipe, PrimitiveType::Triangles);

        const float offset = float(BOARD_DIM - 1) * 0.5f * BOARD_SPACING;

        for (uint i = 0; i < BOARD_COUNT; ++i)
        {
            char name[64];
            snprintf(name, sizeof(name), "Board_%u", i);

            Entity * e = ecs_context->CreateEntity<Entity>(name);

            const uint col = i % BOARD_DIM;
            const uint row = i / BOARD_DIM;

            const float x = float(col) * BOARD_SPACING - offset;
            const float y = float(row) * BOARD_SPACING - offset;

            const bool movable = (i % MOVER_STRIDE) == 2;

            auto transform = ecs_context->Spatial().GetTransform(
                ecs_context->Spatial().CreateTransform(e->GetEntityID(),
                                             movable ? Mobility::Movable : Mobility::Static));
            transform.SetLocalPosition(glm::vec3(x, y, 0.0f));
            transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
            transform.SetLocalScale(glm::vec3(1.0f));
            transform.SetMobility(movable ? Mobility::Movable : Mobility::Static);

            if (movable)
                movers.push_back({ transform.GetID(), x, y, 0.0f, float(i) * 0.7f });

            // 代表图元：模板实体**仍要被收集** —— 注意阶段 1 起它**不再**占竞技场桶容量
            //（`RenderBatchPipeline` 按 `GPUModelRefComponent` 跳过载体项的基础聚类）；
            // 这里保留挂载只因宿主材质配方仍走"几何资产默认配方"来源（模板自带材质绑定
            // 在 Step 1.4 落地后才可完全去掉）。
            auto * geometry_data = e->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(e);
            geometry_data->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()
                ->GetOrCreateGeometryData(geometry_data->GetOwnerID())->SetPrimitiveAsset(&cube_asset);

            hgl::ecs::MaterialData * material_data = e->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(e);
            hgl::ecs::MaterialData::MaterialDataAuthoringResource row_resource{};
            row_resource = base_row;
            material_data->SetDataResource(row_resource);

            // 核心：一条模板引用。加/减棋盘 = 增/删这个实体，VRAM 里的模板不动。
            auto * ref = e->AddComponent<GPUModelRefComponent>();
            ref->SetTemplateBinding(template_id);
            ref->custom_data_index = ((col + row) & 1u) ? custom_dark : custom_light;
            board_entities.Add(e->GetEntityID());
        }

        printf("[GPUModelChessboard] %u 个棋盘（%ux%u 方阵；模板 1 份 × 部件 %zu；浮动实体 %zu 个）\n",
               BOARD_COUNT, BOARD_DIM, BOARD_DIM, PART_COUNT, movers.size());
        fflush(stdout);

        return true;
    }

    bool InitCamera()
    {
        if (!ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");

        auto * camera = ecs_context->GetOrCreateCamera(camera_entity);

        camera->control_mode = CameraControlMode::ViewModel;
        camera->target       = math::Vector3f(0.0f, 0.0f, 0.1f);
        camera->distance     = 17.0f;
        camera->yaw          = 0.0f;
        camera->pitch        = -34.0f;

        // 取景覆盖（dump 模式也走这里 ⇒ 两次运行的像素可比）
        if (const char * v = getenv("CB_YAW"))   camera->yaw      = (float)atof(v);
        if (const char * v = getenv("CB_PITCH")) camera->pitch    = (float)atof(v);
        if (const char * v = getenv("CB_DIST"))  camera->distance = (float)atof(v);
        if (const char * v = getenv("CB_TX"))    camera->target.x = (float)atof(v);
        if (const char * v = getenv("CB_TY"))    camera->target.y = (float)atof(v);
        if (const char * v = getenv("CB_TZ"))    camera->target.z = (float)atof(v);

        camera->is_main_camera = true;
        camera->matrix_dirty   = true;
        camera->viewport_info  = GetViewportInfo();

        return true;
    }

    bool InitCull()
    {
        // P5-C 基准：必须同时给 CB_FRAMES（有限帧），否则 fail-fast。
        if (const char * bench = getenv("CB_HZB_BENCH"))
        {
            hzb_bench = AnsiString(bench) != "0" && bench[0] != '\0';
            if (hzb_bench)
            {
                if (const char * frames = getenv("CB_FRAMES"))
                    hzb_bench_frames = (uint32_t)atoi(frames);
                if (hzb_bench_frames < 8)
                {
                    printf("[ERROR] CB_HZB_BENCH=1 requires CB_FRAMES >= 8\n");
                    fflush(stdout);
                    return false;
                }
#if ULRE_ENABLE_PROFILING
                if (const char * sample = getenv("CB_HZB_BENCH_SAMPLE"))
                    hzb_bench_sample = (uint32_t)atoi(sample);
                if (hzb_bench_sample < 1 || hzb_bench_sample > GpuQueryProfiler::kHistoryFrames)
                    hzb_bench_sample = GpuQueryProfiler::kHistoryFrames;
#endif
            }
        }

        // A6-d T2：接管已强制（opt-in 面整体删除）——这里只剩「系统在不在」这一道检查。
        auto gpu_cull = ecs_context->GetSystem<GPUCullSystem>();
        if (!gpu_cull)
        {
            printf("[ERROR] InitCull: GPUCullSystem 未注册\n");
            return false;
        }

        printf("[GPUModelChessboard] 引擎 GPU 剔除：接管已强制（A6-d T2）；模板展开恒开\n");
        fflush(stdout);

        return true;
    }

public:

    ~GPUModelChessboardApp()
    {
        // 世界受管共享色行随本对象收尾归还；cube_geometry 由 GeometryAssetRegistry 持有，此处不再 delete。
        if (ecs_context)
        {
            for (int i = 0; i < board_entities.GetCount(); ++i)
                ecs_context->DestroyEntity(board_entities[i]);
            board_entities.Clear();
            if (board_template.IsReady()
                && !ReleaseManagedModelTemplate(ecs_context, board_template))
                GLogWarning(u8"[GPUModelChessboard] 受管模板退出释放未受理，责任保留");
            if (custom_light != 0u)
            {
                ecs_context->RenderData().ReleaseSharedCustomColor(custom_light);
                custom_light = 0u;
            }
            if (custom_dark != 0u)
            {
                ecs_context->RenderData().ReleaseSharedCustomColor(custom_dark);
                custom_dark = 0u;
            }
        }
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.06f, 0.07f, 0.10f, 1.0f));

        ecs_context = GetECSContext();
        if (!ecs_context)
        {
            printf("[ERROR] Init: no ECSContext\n");
            return false;
        }

        static_scene = (getenv("CB_STATIC") != nullptr) || example_selfcheck_enabled;

        if (const char * v = getenv("CB_ORBIT_SPEED")) orbit_speed = (float)atof(v);

        if (!InitMaterial())        return false;
        if (!CreateCubeGeometry())  return false;
        if (!RegisterBoardTemplate()) return false;
        if (!InitScene())           return false;
        if (!InitCamera())          return false;
        if (!InitCull())            return false;

        // P4-C：有限帧自动验收入口。示例本身只依赖引擎的 Alt+数字 调试视图热键，
        // 无法在 CB_FRAMES 自动运行中切视图；这里按环境变量请求一次独立离屏视图。
        if (const char * debug_view = getenv("CB_DEBUG_VIEW"))
        {
#if ULRE_ENABLE_DEBUG_VIEW
            ::hgl::render::DebugViewMode mode = ::hgl::render::DebugViewMode::Off;
            if (!::hgl::render::ParseDebugViewMode(debug_view, mode))
            {
                printf("[ERROR] CB_DEBUG_VIEW='%s' is not a valid debug view mode\n",
                       debug_view);
                fflush(stdout);
                return false;
            }
            if (!DebugViewController::RequestMode(mode))
            {
                printf("[ERROR] CB_DEBUG_VIEW: failed to request mode '%s'\n",
                       debug_view);
                fflush(stdout);
                return false;
            }
            printf("[GPUModelChessboard] CB_DEBUG_VIEW=%s\n",
                   ::hgl::render::GetDebugViewModeName(mode));
            fflush(stdout);
#else
            GLogError(u8"CB_DEBUG_VIEW is unavailable when ULRE_ENABLE_DEBUG_VIEW=OFF");
#endif
#if !ULRE_ENABLE_DEBUG_VIEW
            return false;
#endif
        }

        return true;
    }

    void OnTick(double delta_time) override
    {
        if (hzb_bench && !hzb_bench_printed && example_frame_seen >= 20u)
            hzb_bench_printed = PrintHZBBench();

        // 冻结模式：相机与浮动都定住（帧 8 的画面 = Init 姿态）⇒ 摘要判据可钉像素。
        if (!static_scene)
        {
            time += delta_time;

            if (ecs_context && camera_entity)
            {
                auto * camera = ecs_context->GetCameraByEntity(camera_entity);
                if (camera)
                {
                    camera->yaw          += orbit_speed * float(delta_time);
                    camera->matrix_dirty  = true;
                }
            }

            for (const Mover & m : movers)
            {
                auto transform = ecs_context->Spatial().GetTransform(m.tid);
                transform.SetLocalPosition(glm::vec3(m.x, m.y,
                                                     m.base_z + MOVER_AMP *
                                                         float(std::sin(time * MOVER_SPEED + m.phase))));
            }
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<GPUModelChessboardApp>(
        OS_TEXT("GPU Model Chessboard: 10x10 boards, one GPU-resident template"),
        argc, argv, 1280, 720);
}

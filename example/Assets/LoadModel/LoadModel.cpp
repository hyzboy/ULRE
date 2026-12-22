#include<hgl/app/WorkManager.h>
#include<hgl/scene/geo/GeometryBufferPool.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/ssbo/MeshletRows.h>
#include<hgl/log/Log.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/scene/mesh/StaticMesh.h>
#include<hgl/scene/mesh/LoadStaticMesh.h>
#include<hgl/ecs/support/assembly/StaticMeshModelInstance.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/scene/vulkan/assets/ModelAsset.h>
#include<hgl/ecs/systems/render/streaming/ModelStreamingSystem.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/color/Color.h>
#include<hgl/type/StdString.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include "../../Shared/ExampleAppBase.h"
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/camera/CameraFraming.h>
#include<cstring>
#include<cstdlib>
#include<cstdio>
#include<cmath>
#include<filesystem>

// ── 台架门控（默认全关） ────────────────────────────────────────────
//   LS_SCENE=<path>  覆盖 .model 资产路径（默认 res/ABeautifulGame.ModelAsset/…；
//                    含 meshlets 表的资产已**不支持** ⇒ 加载即显式拒绝）
//   LS_DIST/LS_YAW/LS_PITCH  相机覆盖
//   LS_FRAMES=N      跑 N 帧退出
//   LS_DUMP=<tag>    第 8 帧帧内回读落原始字节后退出（lsdump_<tag>_WxH_fmt.raw）
//   LS_DUMP_FRAME=N  改回读帧号（默认 8）
//   LS_SYNC=1        走同步装载通路（默认异步流送）
//   LS_TRACE=1       每 20 帧打印场景句柄的装配计数（确认流送收敛，不卡在 Assembling）
//   LS_MESHLET_TRACE=1  输出已注册 Meshlet 全局池行，供转换链路核验
//   LS_LOD_TRACE=1  Synchronize sampled frames and report production Cluster selection.
//   LS_LOD_PARITY=1 Compare production selected IDs with the independent CPU camera cut.

// ECS headers
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/ModelRefComponent.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>

#include<glm/glm.hpp>
#include<glm/gtc/matrix_transform.hpp>
#include<glm/gtc/quaternion.hpp>
#include<glm/gtx/quaternion.hpp>

#include<memory>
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
    template<typename T>
    const T *GetArenaRow(const scene::GlobalSSBOBufferRegistry *registry,
                         scene::GlobalSSBOType type, uint32_t row)
    {
        const auto *pool = registry->GetRangePool(type);
        return pool && pool->MatchesRowSize<T>() ? static_cast<const T *>(pool->RowCPU(row)) : nullptr;
    }

    GeometryVertexFormat CreateStandardGeometryVertexFormat(VkFormat normal_format = VF_V2UN8)
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2HF},   // UV RG16F（half×2——4B/顶点）
            {VertexSemantic::Normal,   normal_format}, // 默认 VF_V2UN8，支持 VF_V2HF
        };
        return gvf;
    }
}

// 颜色数值已搬到数据块文件；这里只保留行数（门禁测试会核对文件行数与它一致）
constexpr const size_t COLOR_COUNT = 8;

namespace
{
    // 材质数据行的唯一来源：一个 URI + 行号，材质数值全部在块文件里
    constexpr char MATERIAL_DATA_URI[] =
        "mtldata:pack(res):ABeautifulGame.ModelAsset/load_model";
    constexpr uint32_t MATERIAL_DATA_ROW = 0;

    // PBR 自装配：scene/recipe/material_data/tex2d 全部取自 pack 同目录；
    // 目录里有两份数据块（debug/PBR），用块名 hint 选 PBR 那份。
    const std::string &ModelPackPath()
    {
        static const std::string path = []
        {
            const char *scene_env = getenv("LS_SCENE");
            return std::string(scene_env ? scene_env
                                         : "pack(res):ABeautifulGame.ModelAsset/ABeautifulGame.model");
        }();
        return path;
    }

    // 请求串可以是裸路径，也可以是包裹 URI（`pack(res):逻辑路径`）。
    // 统一经挂载索引反查转物理路径：裸路径顺带完成存在性检查，
    // 包裹路径转译不到（未挂载 / 索引缺失）返回 false。
    static bool LocateScenePhysical(const std::string &request, std::string &out_physical)
    {
        hgl::OSString resolved;
        if (!hgl::scene::ResolveAssetPhysicalPath(hgl::ToOSString(request), resolved))
            return false;
        out_physical = hgl::ToStdString(resolved);
        return !out_physical.empty();
    }

    // 统一天空资产：复用 IBLEnvironment / showcase 的同一份 sky_34，本示例选 CubeMap 档
    constexpr os_char kEnvAssetDirectory[] = OS_TEXT("ShaderLibrary/asset/environment");
    constexpr os_char kSky34URI[] = OS_TEXT("env:@Sky34");

    // ModelRefComponent 只存身份（rh4-model-owner），解析走默认注册表的租约：
    // 借用在调用方作用域内有效，持有期间载荷不会被 registry 回收。
    static scene::ModelAssetRegistry::ModelAssetBorrow BorrowRefAsset(const hgl::ecs::ModelRefComponent *ref)
    {
        using Borrow = scene::ModelAssetRegistry::ModelAssetBorrow;

        if (!ref || !ref->asset_handle.IsValid())
            return Borrow();

        scene::ModelAssetRegistry *registry = scene::GetDefaultModelAssetRegistry();

        return registry ? registry->BorrowModelAsset(ref->asset_handle) : Borrow();
    }
}

class LoadModelApp:public ulre_example::ExampleAppBase
{
public:

    LoadModelApp()
    {
        SetupExampleConfig({
            "LS",
            "lsdump",
            "LSSELF",
            8,
            8,
            { 1280, 720, 0, 2, 0x7D5375082F6710ECull }
        });
    }

private:

    hgl::ecs::ECSContext *ecs_context = nullptr;
    hgl::ecs::Entity *camera_entity = nullptr;

    struct MaterialData
    {
        GeometryVertexFormat geometry_vertex_format;
        // 调试法线（EmissiveSurface，8 行）；PBR 行走自装配（chess_materials_）
        scene::GlobalSSBOBinding debug_rows[COLOR_COUNT]{};
    };

    MaterialData solid;
    ::hgl::mtl::MaterialRecipe scene_recipe{};
    // PBR 模式：按 material_index 索引的自装配材质集
    SelfContainedModelMaterials chess_materials_;
    bool pbr_mode_ = true;
    bool meshlet_trace_done_ = false;

    // ── 流送（异步）通路（默认；LS_SYNC=1 回到同步）────────────────────
    // 同步通路（TryLoadModel）把「读盘 ⇒ 解析 ⇒ 建 GPU 资源 ⇒ 实例化」全挤在
    // Init() 里，启动一帧卡住。异步通路是**声明式**的：挂一个
    // ModelRefComponent，请求与三段渐进实例化（骨架 ⇒ 几何 ⇒ 材质）全部由
    // ModelStreamingSystem 的装配段推进，本类只在 AsyncModelPolicy 回调里
    // 做相机对焦与日志。两条通路最终落到同一个 StaticMeshModelInstance
    // 的三段 API，画面应当一致。
    bool async_mode_ = false;
    std::shared_ptr<hgl::ecs::ModelStreamingSystem> streaming_system_;

    ///< 组件行（归世界；仅供 LS_TRACE 观察句柄状态；实体随世界销毁）
    hgl::ecs::ModelRefComponent *async_ref_ = nullptr;
    class AsyncModelPolicy;                  ///< 嵌套策略类；定义在本类体内后段
    hgl::AutoDelete<AsyncModelPolicy> async_policy_;

    std::shared_ptr<hgl::ecs::EnvironmentSystem> environment_system;
    std::shared_ptr<hgl::ecs::LightSystem>       light_system;

    std::vector<PrimitiveAsset>    scene_assets_;
    std::vector<StaticMeshNode>    scene_nodes_;
    std::vector<int32_t>           scene_root_nodes_;
    // 场景世界空间包围球（节点 AABB 角点变换后的并集）：相机自动取景用，
    // 距离由包围球半径与视口/FOV 推导（见 CameraFraming），目标 = 中心；
    // 半径 <0 表示未求得（回退旧默认值）。
    math::Vector3f                 scene_bound_center_ { 0.0f, 0.0f, 0.0f };
    float                          scene_bound_radius_ = -1.0f;
    // 场景 → ECS 标准实例化器：逐节点局部 TRS + SetParent 还原层级，
    // 自持资产副本（不再需要 DecomposeTransform 摊平，也不惧 vector 搬迁悬垂）。
    StaticMeshModelInstance        model_instance_;

private:

    bool InitMaterialRows(const char *uri, uint32_t count, scene::GlobalSSBOBinding *rows)
    {
        if (!uri || !rows || count == 0)
            return false;

        scene::GlobalSSBOBinding first{};
        if (!GetMaterialDataBinding(uri, MATERIAL_DATA_ROW, first))
            return false;

        // 同一数据块内的相邻行：基行 + 序号，不必逐行查 URI
        for (uint32_t i = 0; i < count; ++i)
            rows[i] = first.RowOffset(i);

        return true;
    }

    bool InitSolidMDP()
    {
        solid.geometry_vertex_format = CreateStandardGeometryVertexFormat(VF_V2UN8);
        if (solid.geometry_vertex_format.GetCount() == 0)
            return false;

        if (!InitMaterialRows(MATERIAL_DATA_URI, static_cast<uint32_t>(COLOR_COUNT), solid.debug_rows))
            return false;

        return true;
    }

    // 场景配方表：PBR 自装配 15 个棋件配方，或调试法线单配方。
    // 仅供**同步**装载通路使用；异步通路由系统扇出 + 自装配，启动段零扫盘。
    bool BuildSceneRecipes(const ::hgl::mtl::MaterialRecipe *&out_default,
                           const ::hgl::mtl::MaterialRecipe *const *&out_table,
                           uint32_t &out_table_count)
    {
        out_default     = nullptr;
        out_table       = nullptr;
        out_table_count = 0;

        if (pbr_mode_)
        {
            auto *graphics = GetGraphicsContext();
            if (!graphics)
                return false;

            if (!BuildSelfContainedModelMaterials(
                    *graphics, hgl::ToOSString(ModelPackPath()),
                    chess_materials_))
                return false;

            out_default     = chess_materials_.fallback;
            out_table       = chess_materials_.table.data();
            out_table_count = static_cast<uint32_t>(chess_materials_.table.size());
            return true;
        }

        const ::hgl::mtl::MaterialRecipe *loaded_recipe = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Geometry/LoadModel.DebugNormalColor");
        if (!loaded_recipe)
            return false;

        scene_recipe = *loaded_recipe;
        if (!(solid.debug_rows[0]).IsValid())
            return false;

        out_default = &scene_recipe;
        return true;
    }

    bool TryLoadModel()
    {
        using std::filesystem::path;
        using std::filesystem::exists;

        // 资产路径可覆盖（默认不变）；包裹 URI 先转译物理路径。
        std::string physical;
        if (!LocateScenePhysical(ModelPackPath(), physical))
            return false;

        const path scene_path(physical);
        const path scene_dir = scene_path.parent_path();

        auto *device    = GetDevice();
        auto *geo_registry = GetGeometryAssetRegistry();
        if (!device || !geo_registry) return false;

        const OSString pack_path = hgl::ToOSString(scene_path.string());
        const OSString base_dir  = hgl::ToOSString(scene_dir.string());

        const ::hgl::mtl::MaterialRecipe *default_recipe = nullptr;
        const ::hgl::mtl::MaterialRecipe *const *recipe_table = nullptr;
        uint32_t recipe_table_count = 0;

        if (!BuildSceneRecipes(default_recipe, recipe_table, recipe_table_count))
            return false;

        return LoadModelAsPrimitiveAssets(
            device,
            geo_registry,
            solid.geometry_vertex_format,
            default_recipe,
            pack_path,
            base_dir,
            scene_assets_,
            scene_nodes_,
            scene_root_nodes_,
            recipe_table,
            recipe_table_count);
    }

    /**
     * @brief 异步通路的发起段：配外部设定，然后挂 `ModelRefComponent` 声明请求。
     *
     * 之后所有推进都由 `ModelStreamingSystem`（已注册进 ECS）的装配段每帧自己做；
     * 本类只在 `AsyncModelPolicy` 回调里做对焦与日志。
     */
    bool TryStartAsyncModel()
    {
        using std::filesystem::path;
        using std::filesystem::exists;

        // 请求串保留原文（系统内部自行转译）；存在性检查与目录口径用转译后的物理路径。
        std::string physical;
        if (!LocateScenePhysical(ModelPackPath(), physical))
            return false;

        const OSString base_dir = hgl::ToOSString(path(physical).parent_path().string());

        const ::hgl::mtl::MaterialRecipe *default_recipe = nullptr;
        const ::hgl::mtl::MaterialRecipe *const *recipe_table = nullptr;
        uint32_t recipe_table_count = 0;
        bool auto_scene_materials   = false;

        if (pbr_mode_)
        {
            // 配方/数据块全部交给系统：扇出给材质车道，门禁放行后自装配。
            // 启动段不再同步扫盘 —— 这正是异步通路存在的意义。
            auto_scene_materials = true;
        }
        else
        {
            // 调试法线模式：单配方覆盖全部材质，不能被目录里的 PBR 配方抢走。
            const ::hgl::mtl::MaterialRecipe *loaded_recipe = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Geometry/LoadModel.DebugNormalColor");
            if (!loaded_recipe)
                return false;

            scene_recipe = *loaded_recipe;
            if (!(solid.debug_rows[0]).IsValid())
                return false;

            default_recipe = &scene_recipe;
        }

        streaming_system_ = ecs_context->GetSystem<hgl::ecs::ModelStreamingSystem>();
        if (!streaming_system_)
            streaming_system_ = ecs_context->RegisterSystem<hgl::ecs::ModelStreamingSystem>();
        if (!streaming_system_)
            return false;

        streaming_system_->SetBuildSettings(solid.geometry_vertex_format,
                                            default_recipe,
                                            recipe_table,
                                            recipe_table_count,
                                            base_dir,
                                            auto_scene_materials);

        // 声明式请求：挂组件即完事；三段推进由 ModelStreamingSystem 装配段负责
        auto *ref_entity = ecs_context->CreateEntity<hgl::ecs::Entity>("AsyncModelRoot");
        if (!ref_entity)
            return false;

        async_ref_ = ref_entity->AddComponent<hgl::ecs::ModelRefComponent>();
        if (!async_ref_)
            return false;

        async_ref_->uri = AnsiString(ModelPackPath().c_str());
        async_ref_->skeleton_options.mobility = hgl::ecs::Mobility::Static;
        BuildInstanceOptions(async_ref_->options);

        if (!async_policy_)
            async_policy_ = new AsyncModelPolicy(this);
        async_ref_->policy = async_policy_;

        printf("[LSASYNC] request queued: %s\n", ModelPackPath().c_str());
        return true;
    }

    void BuildInstanceOptions(StaticMeshModelInstance::Options &options) const
    {
        options = StaticMeshModelInstance::Options{};
        options.mobility = hgl::ecs::Mobility::Static;

        if (pbr_mode_)
        {
            // 行序即 glTF 材质下标 ⇒ 按 material_index 选行，不再轮转。
            // 异步通路这里留空：由系统在 attach 前用自装配的 `stream->mats` 补上。
            if (!chess_materials_.bindings.empty())
            {
                options.material_rows      = chess_materials_.bindings.data();
                options.material_row_count =
                    static_cast<uint32_t>(chess_materials_.bindings.size());
                options.rows_by_material_index = true;
            }
        }
        else
        {
            options.material_rows      = solid.debug_rows;
            options.material_row_count = static_cast<uint32_t>(COLOR_COUNT);
        }
    }

    bool InitScene()
    {
        if(!ecs_context)
            return false;

        if (scene_nodes_.empty())
            return false;

        // 纯 TRS 直通：节点局部 TRS 取自 .model 的 TRSTable 真源，父子层级按
        // parentIndex 用 SetParent 还原 —— 不再对 worldMatrix 做 DecomposeTransform
        // 摊平（旧写法在非均匀缩放嵌套下有旋转/缩放残差，且丢失场景树）。
        StaticMeshModelInstance::Options options;
        BuildInstanceOptions(options);

        if (!model_instance_.Instantiate(ecs_context, scene_assets_, scene_nodes_,
                                         scene_root_nodes_, options))
            return false;

        ComputeSceneBounds();

        // 实例已自持资产副本 ⇒ 装载缓冲即刻释放，杜绝误用与驻留
        scene_assets_.clear();
        scene_nodes_.clear();
        scene_root_nodes_.clear();
        return true;
    }

    // 遍历节点：局部 AABB 8 角点经 worldMatrix 变换求并集 ⇒ 世界空间中心+外接球半径
    void ComputeSceneBounds()
    {
        float mn[3] = {  1e30f,  1e30f,  1e30f };
        float mx[3] = { -1e30f, -1e30f, -1e30f };
        bool  any   = false;

        for (const auto &n : scene_nodes_)
        {
            if (!n.boundsValid)
                continue;

            const auto &c = n.nodeBounds.aabb.GetCenter();
            const auto &l = n.nodeBounds.aabb.GetLength();

            for (int i = 0; i < 8; ++i)
            {
                const math::Vector3f corner(
                    c.x + ((i & 1) ? 0.5f * l.x : -0.5f * l.x),
                    c.y + ((i & 2) ? 0.5f * l.y : -0.5f * l.y),
                    c.z + ((i & 4) ? 0.5f * l.z : -0.5f * l.z));

                const math::Vector3f w = math::TransformPosition(n.worldMatrix, corner);

                const float p[3] = { w.x, w.y, w.z };
                for (int a = 0; a < 3; ++a)
                {
                    if (p[a] < mn[a]) mn[a] = p[a];
                    if (p[a] > mx[a]) mx[a] = p[a];
                }
                any = true;
            }
        }

        if (!any)
            return;

        scene_bound_center_ = math::Vector3f((mn[0]+mx[0])*0.5f, (mn[1]+mx[1])*0.5f, (mn[2]+mx[2])*0.5f);
        const float dx = mx[0]-mn[0], dy = mx[1]-mn[1], dz = mx[2]-mn[2];
        scene_bound_radius_ = 0.5f * std::sqrt(dx*dx + dy*dy + dz*dz);
    }

    void ApplyCameraEnvOverrides()
    {
        auto *camera = (ecs_context && camera_entity) ? ecs_context->GetOrCreateCamera(camera_entity) : nullptr;
        if (!camera)
            return;

        if (const char * v = getenv("LS_YAW"))   camera->yaw   = (float)atof(v);
        if (const char * v = getenv("LS_PITCH")) camera->pitch = (float)atof(v);
        if (const char * v = getenv("LS_DIST"))
        {
            const float d = (float)atof(v);
            if (d > 0.0f)
            {
                camera->distance = d;
                // 显式指定距离时同步撑开缩放范围，避免第一次滚轮就跳回边界
                if (camera->distance < camera->min_distance)
                    camera->min_distance = camera->distance;
                if (camera->distance > camera->max_distance)
                    camera->max_distance = camera->distance;
            }
        }
    }

    /// 按当前场景包围球取景；同时把中心/半径记进相机，F 键可随时重新聚焦
    bool ApplyModelFraming()
    {
        auto *camera = (ecs_context && camera_entity) ? ecs_context->GetOrCreateCamera(camera_entity) : nullptr;
        if (!camera || scene_bound_radius_ <= 0.0f)
            return false;

        return hgl::ecs::CameraFraming::FocusCameraOnSphere(camera, scene_bound_center_, scene_bound_radius_);
    }

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<hgl::ecs::Entity>("MainCamera");
        // 相机 = **世界级资源**：经世界访问器创建/取回（实体只是宿主），不直取组件
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);
        if (!camera)
            return false;

        camera->control_mode = hgl::ecs::CameraControlMode::ViewModel;
        camera->yaw = 45.0f;
        camera->pitch = -20.0f;
        camera->is_main_camera = true;
        // 先绑定视口，取景距离才能按实际投影宽高比计算
        camera->viewport_info = GetViewportInfo();

        if (!ApplyModelFraming())
        {
            // 异步加载尚未得到包围盒：先保持旧默认，骨架到位后再取景
            camera->target   = math::Vector3f(0.0f, 0.0f, 0.0f);
            camera->distance = 8.0f;
        }

        ApplyCameraEnvOverrides();
        camera->matrix_dirty = true;

        return true;
    }

    /// 骨架到位后按包围盒重新取景：用户已经操作过相机则不抢控制权；
    /// 聚焦目标仍记入相机，之后可按 F 重新聚焦。
    void FocusCameraOnSkeleton()
    {
        if (scene_bound_radius_ <= 0.0f || !camera_entity || !ecs_context)
            return;

        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);

        if (!camera)
            return;

        camera->focus_center = scene_bound_center_;
        camera->focus_radius = scene_bound_radius_;

        if (camera->user_controlled)
            return;

        ApplyModelFraming();
        ApplyCameraEnvOverrides();
        camera->matrix_dirty = true;
    }

    // ── AsyncModelPolicy：三段回调只做对焦与日志 ──────────────────────────
    // 嵌套类在外侧类成员函数体之前定义 ⇒ `new AsyncModelPolicy(this)` 处类型已完整；
    // 体内可自由访问 LoadModelApp 全部私有成员（嵌套类拥有外侧访问权）。
    class AsyncModelPolicy final : public hgl::ecs::ModelLoadPolicy
    {
    private:
        LoadModelApp *app_;

    public:
        explicit AsyncModelPolicy(LoadModelApp *owner) : app_(owner) {}

        ~AsyncModelPolicy() override = default;

        void OnSkeletonReady(hgl::ecs::ModelRefComponent &ref) override
        {
            int node_count = 0, root_count = 0;

            const auto asset_borrow = BorrowRefAsset(&ref);
            if (const scene::ModelAsset *asset = asset_borrow ? asset_borrow.Get() : nullptr)
            {
                const scene::ModelAssetContent &content = asset->GetContent();
                node_count = content.GetNodeCount();
                root_count = content.GetRootCount();
            }

            printf("[LSASYNC] skeleton: %d nodes / %d roots (frame %u)\n",
                   node_count, root_count, app_->GetCurrentFrame());

            // 骨架包围盒 ⇒ 相机立刻对焦（此时几何可能还在路上）
            math::BoundingVolumes bounds;
            if (ref.instance.GetSkeletonBounds(bounds))
            {
                app_->scene_bound_center_ = bounds.GetCenter();
                app_->scene_bound_radius_ = bounds.GetMaxRadius();
                app_->FocusCameraOnSkeleton();
            }
        }

        void OnGeometryAttached(hgl::ecs::ModelRefComponent &ref) override
        {
            printf("[LSASYNC] geometries: %d primitives (frame %u)\n",
                   ref.instance.GetAttachedPrimitiveCount(), app_->GetCurrentFrame());
        }

        void OnMaterialAttached(hgl::ecs::ModelRefComponent &ref) override
        {
            const auto asset_borrow = BorrowRefAsset(&ref);
            const scene::ModelAsset *asset = asset_borrow ? asset_borrow.Get() : nullptr;

            printf("[LSASYNC] materials attached (frame %u), scene state=%s\n",
                   app_->GetCurrentFrame(), asset ? asset->GetStateName() : "?");
        }

        // 场景状态机的 Ready 由「全部图元几何就绪」推进（见 ModelStreamingSystem 阶段 C）：
        // 它晚于材质绑定，因此单独报一次，用来确认流送确实收敛而不是永远 Assembling。
        void OnModelReady(hgl::ecs::ModelRefComponent & /*ref*/) override
        {
            printf("[LSASYNC] scene ready (frame %u)\n", app_->GetCurrentFrame());
        }

        void OnModelFailed(hgl::ecs::ModelRefComponent & /*ref*/, const char *reason) override
        {
            printf("[LSASYNC] model failed: %s\n", reason);
        }
    };//class AsyncModelPolicy

    bool InitECS()
    {
        ecs_context = GetECSContext();

        if(!ecs_context)
            return false;

        // 异步通路的实例化由 ModelStreamingSystem 装配段逐帧推进，这里不能同步实例化
        if(!async_mode_ && !InitScene())
            return false;

        if(!InitCamera())
            return false;

        return true;
    }

public:
    ~LoadModelApp()
    {
        // 策略对象归本类；组件行归世界。先解引用，再由 RAII 在成员析构时释放。
        if (async_ref_)
            async_ref_->policy = nullptr;
        async_ref_ = nullptr;

        model_instance_.Release();
        scene_assets_.clear();
        scene_nodes_.clear();
        scene_root_nodes_.clear();
    }

    bool InitCull()
    {
        // GPU 剔除 opt-in（默认全关 = 纯 CPU 账基线）
        auto gpu_cull = ecs_context ? ecs_context->GetSystem<hgl::ecs::GPUCullSystem>() : nullptr;
        if (!gpu_cull)
        {
            printf("[ERROR] InitCull: GPUCullSystem 未注册\n");
            return false;
        }

        return true;
    }

    // PBR 模式的环境光照：主光方向 + 天光 IBL（复用 IBLEnvironment 的烘焙贴图与天空配方）
    bool InitEnvironmentControl()
    {
        if (!ecs_context)
            return false;

        environment_system = ecs_context->GetSystem<hgl::ecs::EnvironmentSystem>();
        if (!environment_system)
            environment_system = ecs_context->RegisterSystem<hgl::ecs::EnvironmentSystem>();
        if (!environment_system)
            return false;

        light_system = ecs_context->GetSystem<hgl::ecs::LightSystem>();
        if (!light_system)
            light_system = ecs_context->RegisterSystem<hgl::ecs::LightSystem>();
        if (!light_system)
            return false;

        // 太阳方向必须在天空托管**之前**写进光源行 0：天光调制按当时太阳现算
        light_system->SetMainLightDirection(math::Vector3f(0.2f, 0.7f, 0.68f));

        // 统一天空资产 `env:@Sky34` 的 `[cubemap]` 段与旧内联拼装逐项同值
        //（recipe `IBLEnvironment.Sky`、texcube: 烘焙图、LDR on/2.5/1.0/0.05、
        // scale 1.0、track_camera）。先扫一次目录注册 `env:@Name`。
        static bool s_dir_loaded = false;

        if (!s_dir_loaded)
        {
            int loaded = 0;
            int errors = 0;

            if (!environment_system->LoadEnvironmentDirectory(kEnvAssetDirectory, &loaded, &errors)
                || loaded < 1 || errors > 0)
            {
                GLogError(u8"[LoadModel] 环境预设目录加载失败：%ls", kEnvAssetDirectory);
                return false;
            }

            s_dir_loaded = true;
        }

        return environment_system->SetupSkyEnvironment(kSky34URI, hgl::ecs::SkyTechnique::CubeMap);
    }

    bool OnInit() override
    {
        // 默认走 PBR 材质路径；LS_DEBUGNORMAL=1 回到旧的调试法线/颜色行路径
        pbr_mode_ = (getenv("LS_DEBUGNORMAL") == nullptr);

        // 默认走流送（异步）通路；LS_SYNC=1 回到同步装载
        //（两条通路最终落到同一个 StaticMeshModelInstance，第 40 帧画面逐字节相同）
        async_mode_ = (getenv("LS_SYNC") == nullptr);

        if (getenv("LS_SYNC") == nullptr)
            example_selfcheck_enabled = false;

        example_config.expected_digest.fnv1a64 = pbr_mode_ ? 0x7D5375082F6710ECull : 0xA99178FD2FA1B0C6ull;

        ecs_context = GetECSContext();

        if(!ecs_context)
            return(false);

        if(!InitSolidMDP())
            return(false);

        if (async_mode_ ? !TryStartAsyncModel() : !TryLoadModel())
            return(false);

        if(!InitECS())
            return(false);

        if(pbr_mode_ && !InitEnvironmentControl())
            return(false);

        if(!InitCull())
            return(false);

        return(true);
    }

    void OnTick(double delta_time) override
    {
        if ((getenv("LS_LOD_TRACE") || getenv("LS_LOD_PARITY")) && GetCurrentFrame() >= 20
            && (GetCurrentFrame() % 20) == 0)
        {
            auto cull = ecs_context->GetSystem<GPUCullSystem>();
            if (!cull || !cull->SyncForParityReadback())
            {
                GLogError(u8"[LSLOD] Production selection diagnostics unavailable");
                RequestExit(1);
                return;
            }
            const uint32_t phase_count = cull->GetHZBMode() == HZBMode::TwoPhase ? 2u : 1u;
            for (uint32_t phase = 0; phase < phase_count; ++phase)
            {
                const bool late = phase != 0;
                ClusterLodStats stats;
                if (!cull->ReadClusterLodStats(
                        0u, late, stats))
                {
                    GLogError(u8"[LSLOD] Production selection diagnostics unavailable: phase=%u", phase);
                    RequestExit(1);
                    return;
                }
                GLogInfo(u8"[LSLOD] frame=%u phase=%u candidates=%u clusters=%u/%u triangles=%u/%u words=%u overflow=%u invalid=%u capacity=%u/%u",
                    GetCurrentFrame(), phase, stats.dispatch_x, stats.selected_clusters, stats.leaf_clusters,
                    stats.selected_triangles, stats.leaf_triangles, stats.allocated_words,
                    stats.overflow, stats.invalid, stats.item_capacity, stats.data_capacity);
                uint32_t checked = 0;
                if (stats.overflow || stats.invalid
                    || (getenv("LS_LOD_PARITY") && !cull->ValidateClusterLodSelection(late, checked)))
                {
                    GLogError(u8"[LSLOD] Production selection parity failed: phase=%u", phase);
                    RequestExit(1);
                    return;
                }
                if (getenv("LS_LOD_PARITY"))
                    GLogInfo(u8"[LSLOD] CPU parity PASS phase=%u items=%u", phase, checked);
            }
        }
        if (async_mode_ && !meshlet_trace_done_ && getenv("LS_MESHLET_TRACE")
            && (GetCurrentFrame() % 20) == 0)
        {
            const auto asset_borrow = BorrowRefAsset(async_ref_);
            const scene::ModelAsset *scene = asset_borrow ? asset_borrow.Get() : nullptr;
            auto *registry = GetManager<scene::GlobalSSBOBufferRegistry>();
            if (scene && scene->IsReady() && registry)
            {
                bool ready = !scene->GetContent().assets.empty();
                for (const auto &asset : scene->GetContent().assets)
                {
                    const scene::Geometry *geometry = asset.GetGeometry();
                    if (!geometry || !geometry->GetMeshletCount())
                        ready = false;
                }
                if (ready)
                {
                    for (const auto &asset : scene->GetContent().assets)
                    {
                        const scene::Geometry *geometry = asset.GetGeometry();
                        const uint32_t first = geometry->GetMeshletOffset();
                        const uint32_t count = geometry->GetMeshletCount();
                        const auto *base = registry->GetTypedRow<scene::ssbo::ClusterGeometryBaseRow>(
                            scene::GlobalSSBOType::ClusterGeometryBasePool, geometry->GetPublishedGeometryID());
                        GLogInfo(u8"[LSMESHLET] geometry first=%u count=%u", first, count);
                        for (uint32_t i = 0; i < count; ++i)
                        {
                            const auto *descriptor = GetArenaRow<scene::ssbo::MeshletDescriptorRow>(
                                registry, scene::GlobalSSBOType::ClusterDescriptorPool, first + i);
                            if (!descriptor || !base)
                            {
                                GLogError(u8"[LSMESHLET] invalid descriptor row");
                                return;
                            }
                            const uint32_t vertex_offset = base->vertex_first + descriptor->vertex_offset;
                            const uint32_t triangle_offset = base->triangle_first + descriptor->triangle_offset;
                            const uint32_t bounds_index = base->bounds_first + descriptor->bounds_index;
                            const auto *bound = GetArenaRow<scene::ssbo::MeshletBoundsRow>(
                                registry, scene::GlobalSSBOType::ClusterBoundsPool, bounds_index);
                            if (!bound)
                            {
                                GLogError(u8"[LSMESHLET] invalid bounds row");
                                return;
                            }
                            const uint32_t vertex_count = descriptor->packed_counts & 255u;
                            const uint32_t triangle_count = (descriptor->packed_counts >> 8) & 255u;
                            GLogInfo(u8"[LSMESHLET] descriptor=%u vertex=%u triangle=%u bounds=%u vertices=%u triangles=%u",
                                     first + i, vertex_offset, triangle_offset,
                                     bounds_index, vertex_count, triangle_count);
                            GLogInfo(u8"[LSMESHLET] bound=%u center=%.9g,%.9g,%.9g radius=%.9g apex=%.9g,%.9g,%.9g cone=%u",
                                     bounds_index, bound->center_radius.x, bound->center_radius.y,
                                     bound->center_radius.z, bound->center_radius.w, bound->cone_apex[0],
                                     bound->cone_apex[1], bound->cone_apex[2], bound->cone_axis_cutoff_packed);
                            for (uint32_t v = 0; v < vertex_count; ++v)
                            {
                                const uint32_t index = vertex_offset + v;
                                const auto *row = GetArenaRow<scene::ssbo::MeshletVertexRow>(
                                    registry, scene::GlobalSSBOType::MeshletVertexPool, index);
                                if (!row)
                                {
                                    GLogError(u8"[LSMESHLET] invalid vertex row");
                                    return;
                                }
                                GLogInfo(u8"[LSMESHLET] vertex=%u value=%u", index, row->vertex_index);
                            }
                            for (uint32_t t = 0; t < triangle_count; ++t)
                            {
                                const uint32_t index = triangle_offset + t;
                                const auto *row = GetArenaRow<scene::ssbo::MeshletTriangleRow>(
                                    registry, scene::GlobalSSBOType::MeshletTrianglePool, index);
                                if (!row)
                                {
                                    GLogError(u8"[LSMESHLET] invalid triangle row");
                                    return;
                                }
                                GLogInfo(u8"[LSMESHLET] triangle=%u value=%u", index, row->packed_indices);
                            }
                        }
                    }
                    GLogInfo(u8"[LSMESHLET] complete");
                    meshlet_trace_done_ = true;
                }
            }
        }

        // LS_TRACE：借组件观察句柄打印装配计数（异步通路专属；装配本身在系统⑦段）
        if (async_mode_ && getenv("LS_TRACE") && (GetCurrentFrame() % 20) == 0)
        {
            const auto asset_borrow = BorrowRefAsset(async_ref_);
            if (const scene::ModelAsset *scene = asset_borrow ? asset_borrow.Get() : nullptr)
                printf("[LSASYNC-DBG] frame %u state=%s ready=%d failed=%d pending=%d\n",
                       GetCurrentFrame(), scene->GetStateName(),
                       scene->GetReadyChildCount(),
                       scene->GetFailedChildCount(),
                       scene->GetPendingChildCount());
        }
    }
};//class LoadModelApp

int os_main(int argc,os_char **argv)
{
    return RunFramework<LoadModelApp>(OS_TEXT("Load Model"),argc,argv,1280,720);
}

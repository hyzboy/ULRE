#pragma once
#include <hgl/ecs/render/SystemPhases.h>

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/ecs/systems/render/RenderSystem.h>
#include<hgl/scene/vulkan/assets/ModelAsset.h>
#include<hgl/scene/mesh/ModelStreaming.h>
#include<hgl/asset/AssetRequestBroker.h>
#include<hgl/scene/mesh/LoadStaticMesh.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene
{
    class GeometryManager;
    class GeometryAssetRegistry;
}

namespace hgl
{
    class LoadedFileManager;

    namespace asset
    {
        class AssetReadService;
    }
}

namespace hgl::ecs
{
    /**
     * 场景流送系统 —— 把「一个 URI」变成「可以收敛为单根实体与 GPU 模型模板的节点/图元数据」。
     *
     * ## 为什么需要它
     *
     * 模型包是**一个**文件，但里面装着几何、材质、配方、纹理的引用。把它拆成
     * 「谁先谁后」的活由阶段三的 `BuildModelLoadPlan` 完成，把「谁在等谁」的记账
     * 由 `ModelAsset` 句柄完成；本系统只负责**推动**：读盘、解析、逐帧结算，
     * 全部发生在主线程，任何一帧都不阻塞。
     *
     * ## 每帧固定相位（`ExecutionPhase::RenderPreBeginFrame`）
     *
     * ```text
     * ① LoadedFileManager::Pump()   派发上一帧完成的读盘（字节落到句柄自己的缓冲）
     * ② PumpMaterialLane()          把材质车道里解析好的配方提交进配方表（微秒级）
     * ③ AcquireOneFrame()           本帧最多发起 kMaxSubmitPerFrame 个新句柄的取流
     * ④ Advance()                   推进状态机（含配方门禁）
     * ⑤ LoadedFileManager::Collect() 回收已归零的文件引用
     * ⑥ InstantiateModelRefs()      装配段：推进所有 ModelRefComponent 的根/模板/材质段
     * ```
     *
     * ## 取流通道（全部经由 `LoadedFileManager`）
     *
     * | 情形 | 查表键 | 字节来源 |
     * |---|---|---|
     * | URI 能折成物理路径（裸路径 / 目录型包裹里的真实文件） | 物理路径 | 读盘线程直接读文件 |
     * | 折不成物理路径（`id:` 身份寻址、归档型包裹、`builtin`/`rt`） | URI 原文（不与真实路径撞车） | `asset::AssetURIByteSource` 经 `OpenAssetStream` 分派 |
     *
     * 两条通道过去各自为政：第二条曾由主线程同步 `OpenAssetInputStream()` +
     * 整包 `Read()` 完成（大模型每帧几十毫秒的卡顿正是它造成的），后来改自养
     * CPU 池取流。现在统一进同一个读盘线程池：字节源只是把「从哪取字节」
     * 下推到 IO worker，取消、去重、预算、回调全部复用同一条链路。
     *
     * ## 「子项」的口径
     *
     * 场景句柄等的是**图元**，不是计划单里的每一份文件：
     *   · 材质 / 配方 / 材质数据在解析期（`Build`）里同步完成，无需等待；
     *   · 纹理由 `TextureStreamingSystem` 自行按需流送，且渲染侧每帧现算
     *     `MaterialData::HasPendingRequiredTexture()` —— 缺一张纹理应当降级显示，
     *     不该让整个场景打不开，因此**不阻塞场景就绪**；
     *   · 几何才是真正的门禁：图元几何没好就没法画。
     *
     * 因此构建产物出来之后，句柄的子项口径会被换成「图元数」（`SetChildTotal`），
     * 每帧统计 `PrimitiveAsset::IsGeometryReady()` 的真实结果再批量结算。
     * 计划单里的纹理/材质项只用于 `Stats` 诊断。
     *
     * 两条收敛路径都必须显式 `CommitModel()`：`SettleAllChildren` 只记账，不推状态机 ——
     * 落了账却不提交，句柄会永远停在 `Assembling`。
     * 几何 `LoadFailed` 是终态（`GeometryStreamingSystem` 不重试），必须按**失败**落定，
     * 否则该图元永远等不到，场景同样卡在 `Assembling`。
     *
     * 还有一类同样致命、但更容易被漏掉的终态：**没有任何几何来源的图元**。
     * `LoadStaticMesh` 对读盘失败的图元会塞一个默认构造的 `PrimitiveAsset` 占位
     * （既无 `Geometry*` 也无 `GeometryAsset*`）。`PrimitiveAsset` 是不可变配对，
     * 这种占位之后没有任何路径能就绪，因此必须与 `LoadFailed` 一样按失败落定 ——
     * 否则 `total` 里永远有一项既不 ready 也不 failed，场景永久停在 `Assembling`。
     * 判据集中在 `CountPrimitives()`，收敛口径以它为准。
     *
     * ## 外部设定
     *
     * `GraphicsContext` 不持有几何顶点格式与材质配方 —— 那是调用方（示例/工具）
     * 自己的约定。因此调用方必须在请求场景之前 `SetBuildSettings(...)`；
     * 未设定时句柄直接失败并给出原因，而不是静默画出一个没有材质的场景。
     */
    class ModelStreamingSystem final : public RenderSystem
    {
        friend struct ModelStreamingSystemTestAccess;
    public:

        /// 解析模型包所需的外部设定。
        struct BuildSettings
        {
            scene::GeometryVertexFormat geometry_vertex_format;

            /// 缺少配方时的兜底材质（可为空 ⇒ 走引擎默认）
            const ::hgl::mtl::MaterialRecipe *default_recipe = nullptr;

            /// 场景内材质名 → 配方的查表（可为空 ⇒ 全部走兜底）
            const ::hgl::mtl::MaterialRecipe *const *recipe_table = nullptr;
            uint32_t recipe_table_count = 0;

            /// 几何文件的基准目录；空则取模型包所在目录
            OSString base_dir;

            /**
             * 装载前门禁：模型包字节到齐、解析产物生成之前，先把场景目录里的
             * 配方（`*.recipe.toml`）与材质数据块投给材质车道，等车道空闲再 `Build()`。
             *
             * 关掉它 ⇒ 配方由调用方自己先同步装好（历史行为）。
             */
            bool preload_scene_recipes = true;

            /**
             * 自动装配材质：`recipe_table` 为空时，由系统在配方门禁放行后，从
             * 材质车道（或同步装载过）落在注册表里的数据自装配场景配方表与行
             * 绑定 —— 零同步扫盘。装配失败且 `default_recipe` 也为空 ⇒ 句柄失败。
             *
             * 关掉它 ⇒ 配方表完全由调用方提供（历史行为）。需要「非 PBR」这类
             * 自定义兜底配方的场景保持关闭，避免被场景目录配方覆盖。
             */
            bool auto_scene_materials = false;

            bool valid = false;
        };

    private:

        asset::AssetReadService *read_service = nullptr;

        BuildSettings settings;

        /// 每个句柄一份在途状态。句柄本身归 `ModelAssetRegistry`，这里只借指针。
        struct AssetStream
        {
            /// 资产**身份**（rh4-model-streaming）：裸指针只在同一次调用内有效，
            /// 流送跨帧 ⇒ 只存身份，每处使用经 `BorrowModelAsset()` 解析，
            /// 解析不到就按「已被 registry 回收」收口（`PruneStreams` 同判据）。
            ModelAssetHandle handle;

            scene::ModelStreamingRequest request;   ///<本世界持有字节 + 主线程构建

            asset::AssetSubscriptionId read_subscription = 0;
            asset::AssetTaskId read_task = 0;
            uint64 read_generation = 0;
            OSString read_path;

            /// 阶段 B-2 自装配的材质数据（`auto_scene_materials` 生效时填充）。
            /// 必须与句柄同寿命：`PrimitiveAsset` 存的是配方**指针**。
            scene::SelfContainedModelMaterials mats;
            bool mats_resolved = false;             ///<已尝试过装配（成功与否都不再重试）

            bool plan_built    = false;             ///<计划单已生成并登记到句柄
            bool material_fanout = false;           ///<配方已扇出给材质车道（一次性）
            bool content_built = false;             ///<解析产物已生成
            bool settled       = false;             ///<子项已全部结算（或无需结算）

            /// R5-a：本流对应的资产派发代次（`ModelAsset::GetRequestEpoch()`）。
            /// 代次不匹配或流已 settled ⇒ 这是上一轮遗留的流，必须取消并重建，
            /// 否则 `Reset()` 后复用旧流会让新请求永远推进不下去。
            uint64 dispatch_epoch = 0;
        };

        ValueArray<AssetStream *> streams;          ///<与 registry 句柄一一对应（拥有）

        /// R5-b：流表代次。回调里 `Shutdown()` 会清空 `streams`，推进方在回调返回后
        /// 必须能发现"表已经换了"，而不是继续解引用已释放的流。
        uint32 stream_generation = 0;

    private:

        bool EnsureManagers();
        void AcquireOneFrame();
        void Advance();

        /// 把材质车道里已解析完的配方 / 数据块提交进表（微秒级）
        void PumpMaterialLane();

        /// 把场景目录的配方 + 数据块整目录投给材质车道（每个句柄只做一次）
        void FanOutMaterialDeps(AssetStream *stream);

        AssetStream *FindStream(const ModelAssetHandle handle)const;
        void ReleaseReadSubscription(AssetStream *stream);
        void CancelStreamRead(AssetStream *stream);
        /// 取/重建该身份在本代次下的流（代次变化或旧流已 settled ⇒ 取消并重建）。
        AssetStream *EnsureStream(const ModelAssetHandle handle, uint64 dispatch_epoch);

        /**
         * @brief 装配段：推进所有 `ModelRefComponent` 的请求与三段实例化。
         *
         * 组件表为空 ⇒ 立即返回（零开销）。每帧对每个未终态的组件至多推进一段：
         *   · 无句柄且未请求 ⇒ 询问 `ModelLoadPolicy::OnBeforeRequest`（负值暂缓），
         *     通过后 `RequestModelAsset(uri)` 挂回组件；
         *   · 根：节点产物到位 ⇒ 复用 ModelRef owner 创建一个根锚点；
         *   · 模板：所有图元几何到位 ⇒ 构建 GPU Template/Part/Meshlet 表；
         *   · 材质：模板绑定就绪后 ⇒ `AttachMaterials` 收口；
         *   · 句柄 `Ready` 且三段完成 ⇒ `OnModelReady`（一次）；任何失败 ⇒
         *     `OnModelFailed`（一次）并清句柄引用，不再重试。
         */
        void InstantiateModelRefs();

        /**
         * @brief 丢掉注册表里已经不存在的句柄。
         *
         * `ModelAssetRegistry::Clear()` 会直接析构句柄，而本系统只借指针。
         * 不清理的话下一帧就会拿悬垂指针去查状态 —— 这种崩溃离出事点很远，
         * 极难定位，所以每帧开头先对一遍表。
         */
        void PruneStreams();

        /// 推进单个句柄；返回 false 表示本帧不再需要关注它
        bool AdvanceOne(AssetStream *stream);

    public:

        ModelStreamingSystem();
        ~ModelStreamingSystem() override;

        void Update(float delta_time) override;
        void Shutdown() override;

    public:     // 外部设定

        /**
         * @brief 设定解析模型包所需的几何顶点格式与材质配方。
         *
         * 必须在请求场景之前调用；同一进程内多份约定共存时，以最后一次为准。
         */
        void SetBuildSettings(const scene::GeometryVertexFormat &gvf,
                              const ::hgl::mtl::MaterialRecipe *default_recipe,
                              const ::hgl::mtl::MaterialRecipe *const *recipe_table,
                              uint32_t recipe_table_count,
                              const OSString &base_dir = OSString(),
                              bool auto_scene_materials = false);

        bool HasBuildSettings()const { return settings.valid; }

    public:     // 观察

        /// 在途 / 待办的句柄数
        int GetStreamCount()const { return streams.GetCount(); }

        /// 本系统登记过的子项落定总数（诊断用）
        int GetReadyModelCount()const;

        /**
         * @brief 解析产物里有多少图元、其中几何已就绪多少、**永久失败**多少。
         *
         * 这是场景收敛的唯一判据，因此对外可见（诊断与契约测试都按它对齐）：
         * `total - ready - failed` 就是「还在途、值得再等一帧」的图元数。
         *
         * 失败口径有两类，缺一不可：
         *   · 有几何资产句柄且 `LoadFailed` —— 流送系统不重试，是终态；
         *   · **没有任何几何来源**（既无内联几何也无资产句柄）—— `PrimitiveAsset`
         *     是不可变配对，`LoadStaticMesh` 对读盘失败的图元塞的就是这种默认构造
         *     占位，之后没有任何路径能让它就绪，同样是终态。
         *
         * 有句柄但仍在 `MetaOnly`/`Loading` 的图元**不算失败**：那是真异步在途。
         */
        static void CountPrimitives(const scene::ModelAssetContent &content,
                                    int &total, int &ready, int &failed,
                                    scene::GeometryAssetRegistry *geometry_registry = nullptr);
    };//class ModelStreamingSystem
}//namespace hgl::ecs

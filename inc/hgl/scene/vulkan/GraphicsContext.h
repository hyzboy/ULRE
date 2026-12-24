#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

/**
 * GraphicsContext - 图形系统资源管理
 *
 * 用来替代旧的集中式渲染入口过度集中化设计
 *
 * 职责：
 * - 聚合所有图形资源管理器（Manager）
 * - 提供统一的资源访问入口
 * - 管理模块生命周期
 *
 * 使用方式：
 * ```cpp
 * auto* graphics = app->GetGraphicsContext();
 * auto* material = graphics->GetMaterialManager()->Create(...);
 * auto* buffer = graphics->GetBufferManager()->CreateUBO(...);
 * ```
 */

#include <hgl/render/vulkan/Device.h>
#include <hgl/core/AssetAdmissionGate.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/scene/vulkan/assets/MaterialRecipeRegistry.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/type/ValueArray.h>
#include <hgl/scene/core/MaterialRecipeResolver.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include <hgl/scene/vulkan/assets/LevelAssetRegistry.h>
#include <hgl/scene/vulkan/assets/ModelAsset.h>
#include <hgl/scene/vulkan/assets/AssetResidencyBoard.h>
#include <hgl/scene/vulkan/SceneAssetReadAccess.h>
#include <hgl/scene/vulkan/SceneDeviceCloseAccess.h>
#include <hgl/scene/font/FontSourceRegistry.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include <hgl/render/vulkan/GeometryBufferAllocator.h>
#include <hgl/render/vulkan/buffer/SharedRangeProofRegistry.h>
#include <hgl/render/vulkan/buffer/SharedRangeLeaseManager.h>
#include <hgl/scene/vulkan/ManagedDeviceMatrixSourceRegistry.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/scene/core/BufferLifecycleBook.h>
#include <hgl/scene/core/CredentialRetireBook.h>
#include <hgl/render/vulkan/VkFwd.h>
#include <hgl/scene/impostor/ImpostorDemandCoordinator.h>

namespace hgl::mtl::contract
{
    struct PhysicalDeviceProfileLite;
}
namespace hgl::mtl
{
    class MaterialAsyncLoadLane;
}

namespace hgl
{
    class LoadedFileManager;

    namespace asset
    {
        class AssetCPUTaskPool;
        class AssetReadService;
    }
}//namespace hgl

namespace hgl::scene
{

    // Forward declarations
    class GraphModuleManager;
    class RenderPassManager;
    class TextureManager;
    class RenderTargetManager;
    class ShaderProgramManager;
    class BufferManager;
    class SamplerManager;
    class GeometryManager;
    class SSBOBufferRegistry;
    class GlobalSSBOBufferRegistry;
    class EnvironmentManager;


    /**
     * GraphicsContext - Vulkan图形资源管理器聚合类
     *
     * 聚合所有图形资源Manager，提供统一访问入口。
     * 解耦应用框架与图形资源管理。
     *
     * 所有权：
     * - 拥有所有管理器（通过GraphModuleManager）
     * - 引用VulkanDevice（不拥有）
     *
     * 生命周期：
     * - 由AppFramework在初始化时创建
     * - 传递给ECSContext和其他系统使用
     * - 在VulkanDevice销毁前销毁
     *
     * R2-C 关闭契约（`Close()` 可报告）：
     * - 本类是设备的**贡献者**（`IDeviceCloseContributor`）：设备走关闭流程时，
     *   `StopProducers` / `RetireResources` 阶段会按注册顺序回调本类，因此
     *   「谁停了生产者、谁退休了资源」在 `[CLOSE]` 日志里可枚举，而不是靠调用约定。
     * - 本类同时是准入闸门（`AssetAdmissionGate`）：关闭开始后，各资产树通过
     *   `gc->AdmissionsAllowed()` / `gc->RetireAllowed()` 自检，拒绝时**计数并保活**，
     *   绝不在证据不足时释放 GPU 依赖对象（顺序倒置缺陷 D2 的根治）。
     * - 证据不足 ⇒ `Blocked`：不销毁任何东西、不触发关闭回调，调用方可稍后重试。
     * - 顺序契约：上下文必须先于设备消亡（`Close()` 内注销贡献者）。若在贡献者
     *   仍注册时析构设备，设备析构审计会记 Error（见 `~Device`）。
     */
    class GraphicsContext : public ::hgl::AssetAdmissionGate, public ::hgl::render::vulkan::IDeviceCloseContributor
    {
    private:
        ::hgl::render::vulkan::Device *device = nullptr;
        ValueArray<void (*)()> shutdown_callbacks_;
        ValueArray<::hgl::render::vulkan::IDeviceCloseContributor *> close_dependents_;

        GraphModuleManager *module_manager = nullptr;

        RenderPassManager *rp_manager = nullptr;
        TextureManager *tex_manager = nullptr;
        TextureManager *fallback_tex_manager_ = nullptr;
        RenderTargetManager *rt_manager = nullptr;
        ShaderProgramManager *material_manager = nullptr;
        BufferManager *buffer_manager = nullptr;
        SamplerManager *sampler_manager = nullptr;
        GeometryManager *geometry_manager = nullptr;
        SSBOBufferRegistry *resource_domain_manager = nullptr;
        GlobalSSBOBufferRegistry *global_ssbo_registry = nullptr;
        EnvironmentManager *env_manager = nullptr;
        ::hgl::render::vulkan::BindlessTextureManager *bindless_texture_manager_ = nullptr;

        /// 全局异步文件加载底座（后台单 IO 线程串行读盘 + 主线程 Pump 提交）。
        /// 归属 GraphicsContext：所有资源级异步加载（纹理流式加载等）共用一个队列，
        /// 保证同一物理设备上不会并发读盘。
        LoadedFileManager *loaded_file_manager_ = nullptr;

        /// 设备无关的共享读盘请求服务；生命周期晚于 LFM 回调排空，早于 LFM 销毁。
        asset::AssetReadService *asset_read_service_ = nullptr;

        /// 本上下文即一个设备驻留域；不同上下文使用不同域标识，共享由上层按域订阅。
        uint64 asset_device_domain_ = 0;
        AssetResidencyBoard asset_residency_board_;

        /// 全局共享的 CPU 工作池（Tier 2：解析/编译等纯 CPU 阶段）。
        /// 归属 GraphicsContext：材质车道等消费者借用它，不再各建各的池；
        /// 收尾顺序 = 读盘底座先停（回调还会投任务）→ 车道收尾 → 本池最后停。
        asset::AssetCPUTaskPool *asset_cpu_pool_ = nullptr;

        /// Recipe data contains non-owning TextureAsset handles; its registry must
        /// outlive every PrimitiveAsset authored from it and remain device-scoped.
        ::hgl::mtl::MaterialRecipeRegistry material_recipe_registry_;

        /// 按需配方解析（URI 定位 + 取流注册 + 父链补载 + 失败记忆）。
        /// 注册表归本上下文；纹理管理器只经 getter 现取（可能到 Initialize 后才建）。
        MaterialRecipeResolver material_recipe_resolver_;

        /// 关闭已启动（`Close()` / `Shutdown()` 任一路径进来就置位，幂等判据之外
        /// 也供外部查询）。R2-C 起：设备静默失败不再用局部标志表达，
        /// 统一由 `close_report_.status == Blocked` 承载（缺陷 N1/N5）。
        bool shutdown_started_ = false;

        /// 跨域资源依赖图（rh4-pc-3）：图元→几何等**跨注册域**的权威持久边。
        /// 声明在两个资产表**之前** ⇒ 逆序析构时它最后亡：图元表/几何表在清空与
        /// 析构时都要摘边，图必须比它们活得久。域内占用仍由各槽表自己判定，
        /// 本图只承载跨域事实，不重复表达域内引用。
        ResourceDependencyGraph resource_dependency_graph_;

        /// 几何资产句柄表（设备级，拥有句柄及其 Geometry）。
        /// 必须在 `GeometryManager` 之后创建、在其之前销毁：句柄里的 Geometry
        /// 析构时会向 MeshDrawParams 池归还行号，要求池仍存活。
        GeometryAssetRegistry geometry_asset_registry_;
        bool geometry_asset_registry_ready_ = false;

        /**
         * 图元资产消费者份额（c43b-primitive-lifecycle）。
         *
         * 与其余 `*_holders_` 同一职责：只回答「谁还在用这个图元」，不拥有载荷、
         * 不销毁、不是完成证据。**必须声明在 `primitive_asset_registry_` 之前**：
         * 表只持非拥有指针，而份额归还可能晚于表清理，注册表必须先于份额亡。
         */
        ResourceHolderRegistry<PrimitiveAssetTag> primitive_holders_;

        /// 图元资产绑定表（几何 + 配方）。持有的是两个注册器的裸观察指针，
        /// 因此必须在它们清空之前先清空。
        PrimitiveAssetRegistry primitive_asset_registry_;
        bool primitive_asset_registry_ready_ = false;

        /**
         * Buffer 句柄表（设备级）。**必须是本上下文的值成员，不能放进 `BufferManager`**：
         * `Close()`（即 `ContributorRetireResources`）的尾部就 `SAFE_CLEAR(module_manager)`，
         * 而准入关闭发生在那之后；表若随模块析构，`~GenerationalSlotMap` 会先做一次
         * **非准入**的 `CloseDomain()`，`ClosedViaAdmission()` 从此永远为假。
         *
         * 载荷取基类 `BufferOwner`，VertexAttribBuffer / Buffer / 间接缓冲后续接入同一张表、同一个域。
         */
        ::hgl::render::vulkan::BufferSlotMap buffer_slots_;
        bool buffer_slots_ready_ = false;

        /**
         * Buffer 共享使用权益注册表（C02 buffer-shares）。**非拥有者不可替代**：
         * 它只登记「谁还在用」，不拥有载荷、不销毁、也不是完成证据；实际销毁仍由
         * `buffer_retire_ring_` 与提交凭据裁决。声明在环之前 ⇒ 逆序析构时比环活得久，
         * 环内若仍留有指向份额的查询也不会摸到已析构的注册表。
         */
        ResourceHolderRegistry<BufferTag> buffer_holders_;

        /**
         * 纹理共享使用权益注册表（c24c-texture-shares）。
         *
         * 与 `buffer_holders_` 同一职责：只登记「谁还在用这张纹理」，不拥有载荷、
         * 不销毁、也不是完成证据 —— 实际销毁仍由 `TextureAssetTable` 的退休队列与
         * 提交凭据裁决。
         *
         * 为什么必须有它：`c24b` 的采样站点审计查明，天空/IBL 贴图这类站点的 bindless
         * 句柄是**直接塞进 env profile** 的，既不进材质纹理行也不进用途集合，今天
         * 只有所有权寿命兜底。有了份额，「还有一个消费者在世」才第一次成为可查询的
         * 事实，纹理证据门才有可能收紧 `Unindexed`。
         *
         * 声明在 `TextureManager` 模块之前 ⇒ 逆序析构时比模块活得久：份额的归还
         * 可能晚于模块的 `Release()`，注册表不能先死。
         */
        ResourceHolderRegistry<TextureAssetTag> texture_holders_;

        /**
         * 材质数据块消费者份额（c42-material-data）。
         *
         * 与 `texture_holders_` 同一职责：只回答「谁还在用这份数据块」，不拥有载荷、
         * 不销毁、不是完成证据。声明在 `material_data_block_registry_` 之前 ⇒
         * 逆序析构时比它活得久（模块只持非拥有指针）。
         */
        ResourceHolderRegistry<MaterialDataTag> material_data_holders_;

        /**
         * 模型模板消费者份额（c44-model-template）。
         *
         * 与 `texture_holders_` 同一职责：只回答「谁还在用这个模板」，不拥有载荷、
         * 不销毁、不是完成证据 —— 模板行与部件行的回收仍由 `ActiveRowPool` 的
         * 已证明完成水位线裁决。
         *
         * 为什么必须有它：模板池是**全局**的（`GlobalSSBOBufferRegistry`），但
         * 「还挂在哪个世界的材质绑定上」此前完全不可查。`ModelTemplateMaterialTable`
         * 只有 `template_handle`（身份）而没有任何持久依赖 ⇒ 另一个世界/拥有者
         * 执行 `RetireModelTemplate()` 时，本世界的绑定会静默变成陈旧绑定
         * （`FindBinding` fail-closed ⇒ 该模型的部件全部不画）。
         *
         * 声明在 `global_ssbo_registry` 之前 ⇒ 逆序析构时比模块活得久
         * （模块只持非拥有指针）。
         */
        ResourceHolderRegistry<ModelTemplateTag> model_template_holders_;

        /**
         * Buffer 生命周期簿（B1/B2/B3）：唯一退休意图权威。
         *
         * 记录在资源发布前建立，受理退休只改状态不再分配 ⇒ 业务对象析构时不会
         * 因容量/图票据失败而丢责任。声明在份额注册表之后、退休环之前：逆序析构
         * 时比环与模块活得久，泵动不会摸到已析构的权威。
         */
        BufferLifecycleBook buffer_lifecycle_;

        /**
         * IBO 退休基座（rhp-buffer-retire）。**声明顺序即寿命顺序**：环与队列都
         * 排在 `buffer_slots_` 之后，逆序析构时先亡于句柄表 —— 环析构要按来源
         * 身份摘除授权登记，那时表里的载荷指针必须仍然可解析。
         *
         * 队列是设备无关的纯 CPU 记录簿；环把「句柄失效」与「载荷销毁」分成两步，
         * 销毁只经 `PayloadLedger` 恰好一次。`BufferManager` 只拿非拥有指针。
         */
        ::hgl::render::vulkan::DeferredRetirementQueue buffer_retirement_;
        ::hgl::render::vulkan::ResourceRetirementRing<BufferTag, ::hgl::render::vulkan::BufferOwner> buffer_retire_ring_;

        /**
         * 共享子区间提交证明台账（sc-proof）。设备级：世界缓存只持强句柄，
         * 世界销毁只归还句柄，条目由本台账按用途证据独立泵动回收。
         * 不拥有任何 VkBuffer；物理 Buffer 的退休仍归拥有者。
         */
        ::hgl::render::vulkan::SharedRangeProofRegistry shared_range_proof_;

        /**
         * 共享范围租约管理器（sc-lease）。设备级：连续区间分配 + 提交证据退休，
         * 未暴露构建期可整段回滚，已录制走确证丢弃；跨世界回收由本上下文泵动。
         * 不拥有池；池归 GlobalSSBOBufferRegistry。
         */
        ::hgl::render::vulkan::SharedRangeLeaseManager shared_range_leases_;
        ManagedDeviceMatrixSourceRegistry managed_matrix_sources_;

        /// G5: lazily created after managers exist; one on-demand coordination
        /// service per GraphicsContext (registry + job manager), never per pass/world.
        AutoDelete<impostor::ImpostorDemandCoordinator> impostor_coordinator_;
        /// Context-owned host-frame identity shared by every ECSContext/Runner.
        /// Advanced only by the host loop (explicit BeginImpostorHostFrame), never
        /// inferred from an individual Runner or nested render pass.
        uint64_t impostor_host_frame_token_ = 0u;

        /// 凭据退休请求簿（rh7-production-retire-wiring）。只存句柄、不存 token，
        /// 也不持任何载荷指针 ⇒ 与模块寿命无关，但必须在 `Close()` 里对账清空，
        /// 否则残留请求会跨设备代际派发。
        CredentialRetireBook credential_retire_book_;

        /// 场景资产只持有纯数据规格；实例实体及 GPU 资源仍由 LevelInstance/其它注册器管理。
        LevelAssetRegistry level_asset_registry_;

        /// 异步场景句柄表（MDL4 模型包）。句柄只记状态与依赖计划，GPU 资源在
        /// `GeometryManager` / `TextureManager` 原处，因此这里无需在设备销毁前
        /// 做硬件回收 —— 仍应在 `Clear()` 里清空，避免悬垂的观察指针活过设备。
        ModelAssetRegistry model_asset_registry_;

        /// 材质数据块注册表（`mtldata:` URI → 句柄）。整块上传需要全局池，
        /// 因此必须在模块（含 `GlobalSSBOBufferRegistry`）销毁之前清空，
        /// 否则句柄析构时无处归还行区间。
        ::hgl::mtl::MaterialDataBlockRegistry material_data_block_registry_;

        /// 材质异步装载车道（池 + 编译器 + 泵送节奏）。懒创建：只有真正走过
        /// 异步装载路径的进程才会起线程。必须在配方表 / 数据块表 `Clear()`
        /// 之前收掉 —— 池线程还在解析时清表就是 use-after-free。
        ::hgl::mtl::MaterialAsyncLoadLane *material_async_lane_ = nullptr;
        bool async_producers_stopped_ = false;

        /// R2-C：`Close()` 的结果缓存（`Blocked` 时调用方可读证据后重试）。
        ::hgl::render::vulkan::DeviceCloseReport close_report_;
        /// `Close()` 进行中标志：只用于挡住贡献者回调重入自身。
        bool in_close_ = false;
        /// 当前 `Close()` 是否由设备的 `ContributorRetireResources` 驱动：
        /// 该路径下其它贡献者可能尚未退休，不能提前封闭设备级退休访问；
        /// 最终封门由设备状态机的 `SealUseIndex` 阶段完成。
        bool contributor_retire_ = false;
        bool contributor_resources_retired_ = false;
        /// 本上下文当前是否仍在设备的关闭贡献者表里。与 `ECSContext` 同一口径：
        /// 注册在 `Initialize()`，仅在 `Close()` 成功后注销；阻塞时必须由拥有者保留并重试。
        /// `device` 是**非拥有**裸指针（拥有者 `AppFramework` 保证先清本上下文再清设备）。
        bool close_contributor_registered_ = false;

        ::hgl::render::vulkan::DeviceCloseReport DestroyRetiredDependents(::hgl::render::vulkan::DeviceCloseReport report,bool device_driven);

    public:
        /// Non-owning registration; unregister only after the dependent closes successfully.
        /// Registration and closing must run on the device's closing thread.
        bool RegisterCloseDependent(::hgl::render::vulkan::IDeviceCloseContributor *dependent);
        void UnregisterCloseDependent(::hgl::render::vulkan::IDeviceCloseContributor *dependent);

        void AddShutdownCallback(void (*callback)())
        {
            if (callback && !shutdown_callbacks_.Contains(callback))
                shutdown_callbacks_.Add(callback);
        }
        explicit GraphicsContext(::hgl::render::vulkan::Device *dev);
        ~GraphicsContext();

        // Disable copy
        GraphicsContext(const GraphicsContext &) = delete;
        GraphicsContext &operator=(const GraphicsContext &) = delete;

    public:
        /**
         * 初始化所有图形模块
         * 必须在构造后、使用前调用
         * @return true 成功, false 失败
         */
        bool Initialize();

        /**
         * 关闭所有模块
         * 在销毁前调用以确保正确的清理顺序
         *
         * R2-C：变为 `Close()` 的空返回适配层（外部调用点零改动）。语义保持：
         * 终态（`Closed` / `DeviceLostFinalized`）只执行一次；`Blocked` 不算终态，
         * 因此下次调用会重试，且**不会**销毁任何资源。
         */
        void Shutdown();

        /**
         * R2-C：分阶段、可报告的关闭（§4.4）。
         *
         * 阶段：StopAdmissions（推入闸门）→ StopProducers（停异步源）→
         * 取退休证据（`device->SampleRetireVerdict()`，本类不做任何 Vk 等待）→
         * RetireResources（清各资产树）→ 关闭回调 → DestroyDependents（销毁模块）。
         *
         * @param policy 预留给 R2-D/E 的超时与终态策略；本步只使用默认值。
         * @note 返回 `Blocked` 时什么都没销毁，`GetCloseReport()` 里有分阶段计数与
         *       阻塞原因；调用方（宿主）可继续推进帧后重试。
         * @note 不会启动设备级终态关闭（`TryBeginShutdown` / `device->Close()`）——
         *       那是宿主（R2-E）的职责，本类只保证自己不成为阻塞源。
         */
        ::hgl::render::vulkan::DeviceCloseReport Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy = ::hgl::render::vulkan::DeviceClosePolicy::Default());

        /// 最近一次 `Close()` 的报告（含 `Blocked` 的中间态）
        const ::hgl::render::vulkan::DeviceCloseReport &GetCloseReport() const { return close_report_; }

        /// 是否已达终态（`Closed` 或 `DeviceLostFinalized`）
        bool IsClosed() const
        {
            return close_report_.status == ::hgl::render::vulkan::DeviceCloseStatus::Closed
                || close_report_.status == ::hgl::render::vulkan::DeviceCloseStatus::DeviceLostFinalized;
        }

        /// 上下文持有的资源树数（供设备侧审计；本上下文恒为 1 个贡献者）
        uint32_t GetContributedTreeCount() const { return 1; }

    public: //IDeviceCloseContributor（设备走关闭流程时被反调）

        virtual const char *CloseContributorName() const override { return "GraphicsContext"; }

        /// 设备 StopProducers 阶段：停掉本上下文的全部异步生产源。
        virtual bool ContributorStopProducers(AnsiString &io_reason) override;

        /// 设备 RetireResources 阶段：退休本上下文的 GPU 依赖资源。
        /// 内部执行完整 `Close()` 并缓存报告，因此随后宿主再调 `Shutdown()` 是空操作。
        virtual bool ContributorRetireResources(AnsiString &io_reason) override;

        /// 设备关闭闸门：只读普查本上下文资源句柄域的占用（R3-E）。
        virtual void ContributorSampleResources(::hgl::render::vulkan::ResourceCloseBlockage &out) const override;

        /// 设备清域阶段：对本上下文的资源句柄域走准入关闭（`TryClose`），
        /// 而不是留给析构里的违约兜底。占用未清 ⇒ 返回 false 并给出归因。
        virtual bool ContributorCloseDomains(::hgl::render::vulkan::ResourceCloseBlockage &out,AnsiString &io_reason) override;
        virtual bool RequiresPostSealDestruction() const override { return true; }
        virtual bool ContributorDestroyDependents(AnsiString &io_reason) override;

        /// 在 GPU 归寂前幂等停止所有异步生产源。
        void StopAsyncProducers();

        /**
         * 帧边界：收割「借用已全部归还」的推迟销毁载荷（渲染通道、离屏目标）。
         *
         * 为什么必须存在：`ReleaseRenderPass` / `RenderPass::ReleasePipeline` /
         * `RenderTargetManager::Destroy` 在借用未归还时只让身份失效、把载荷扣在槽表里；
         * 没有任何入口去取走它们的话，「借用退出后实际回收」永远不成立，最终以
         * 违约关闭的形式在关停时才暴露为泄漏。
         *
         * 语义边界：只处理已进入推迟表的载荷。仍在借用中的对象不在推迟表里，
         * 因此本函数**在任何位置调用都不会提前销毁在借用中的资源**；
         * 调用时机只需「不持有借用」，帧结束与关闭前都满足。
         */
        void DrainDeferredResources();

        /**
         * 通知所有模块窗口尺寸改变
         * @param extent 新的窗口尺寸
         */
        void OnResize(const VkExtent2D &extent);

    public:
        template<typename T> T *GetManager();
        template<typename T> T *Get() { return GetManager<T>(); }

        /// Advances the GraphicsContext host-frame identity. Must be called once
        /// per real host frame (WorkManager::RunFrame or an explicit test host).
        /// Every Runner/world sharing this context uses the returned token.
        uint64_t BeginImpostorHostFrame()
        {
            if (async_producers_stopped_ || shutdown_started_ || !device)
                return 0u;
            ++impostor_host_frame_token_;
            if (impostor_host_frame_token_ == 0u)
                ++impostor_host_frame_token_;
            if (impostor_coordinator_)
                impostor_coordinator_->BeginFeedbackHostFrame(impostor_host_frame_token_);
            return impostor_host_frame_token_;
        }
        uint64_t GetImpostorHostFrameToken() const
        {
            if (async_producers_stopped_ || shutdown_started_ || !device)
                return 0u;
            return impostor_host_frame_token_;
        }

        impostor::ImpostorDemandCoordinator *GetImpostorDemandCoordinator()
        {
            if (async_producers_stopped_ || shutdown_started_ || !device)
                return nullptr;
            if (!impostor_coordinator_)
            {
                impostor_coordinator_ = new impostor::ImpostorDemandCoordinator(this);
                if (impostor_host_frame_token_ != 0u)
                    impostor_coordinator_->BeginFeedbackHostFrame(impostor_host_frame_token_);
            }
            return impostor_coordinator_;
        }
        const impostor::ImpostorDemandCoordinator *GetImpostorDemandCoordinator() const
        {
            if (async_producers_stopped_ || shutdown_started_ || !device)
                return nullptr;
            return impostor_coordinator_;
        }
        /// Returns the existing coordinator without creating one.
        impostor::ImpostorDemandCoordinator *PeekImpostorDemandCoordinator()
        {
            if (async_producers_stopped_ || shutdown_started_ || !device)
                return nullptr;
            return impostor_coordinator_;
        }

        // Device访问
        ::hgl::render::vulkan::Device *GetDevice() const { return device; }
        ::hgl::render::vulkan::DeviceRuntimeState *GetDevAttr() const;
        ::hgl::render::vulkan::PhysicalDevice *GetPhyDevice() const;
        const ::hgl::mtl::contract::PhysicalDeviceProfileLite *GetPhysicalDeviceProfile() const;
        VkDevice GetVkDevice() const;

        // 模块管理器访问
        RenderPassManager *GetRenderPassManager() { return rp_manager; }
        TextureManager *GetTextureManager();
        ShaderProgramManager *GetMaterialManager() { return material_manager; }
        BufferManager *GetBufferManager() { return buffer_manager; }
        SamplerManager *GetSamplerManager() { return sampler_manager; }
        GeometryManager *GetGeometryManager() { return geometry_manager; }
        SSBOBufferRegistry *GetSSBOBufferRegistry() { return resource_domain_manager; }
        GlobalSSBOBufferRegistry *GetGlobalSSBOBufferRegistry() { return global_ssbo_registry; }

        /// Buffer 句柄表（本上下文拥有；`Initialize()` 之后才绑定域）。
        ::hgl::render::vulkan::BufferSlotMap *GetBufferSlots() { return buffer_slots_ready_ ? &buffer_slots_ : nullptr; }
        uint64 GetBufferHandleDomain() const { return buffer_slots_.GetDomain(); }

        /// IBO 退休环 / 记录簿（本上下文拥有，寿命短于句柄表）。
        ::hgl::render::vulkan::ResourceRetirementRing<BufferTag, ::hgl::render::vulkan::BufferOwner> *GetBufferRetireRing() { return &buffer_retire_ring_; }
        ::hgl::render::vulkan::DeferredRetirementQueue *GetBufferRetirementQueue() { return &buffer_retirement_; }

        /// 共享子区间提交证明台账（sc-proof；设备级，世界只持强句柄）。
        ::hgl::render::vulkan::SharedRangeProofRegistry *GetSharedRangeProofRegistry() { return &shared_range_proof_; }

        /// 共享范围租约管理器（sc-lease；设备级，连续区间分配与证据退休）。
        ::hgl::render::vulkan::SharedRangeLeaseManager *GetSharedRangeLeaseManager() { return &shared_range_leases_; }

        /// 受管 GPU 矩阵来源身份登记（sc-msrc；设备上下文服务）。
        ManagedDeviceMatrixSourceRegistry *GetManagedDeviceMatrixSourceRegistry() { return &managed_matrix_sources_; }

        /**
         * 泵一次缓冲退休：完成预言机按**设备提交跟踪器**现场装配
         * （`TrackerCompletionOracle`），覆盖本设备全部在册环。
         *
         * 为什么不再按上传队列身份逐个登记：`Device::CreateQueue` 不追踪
         * wrapper，上下文无法枚举全部队列；而 `DispatchCredentialRetires()` 受理的
         * 是渲染目标队列的凭据。只登记上传队列会让那些凭据永远 Unknown（静默泄漏）。
         * 跟踪器是设备级权威、以凭据自带的 `queue_instance` 为键，故无需 wrapper 指针。
         *
         * 为什么仍在调用栈上装配：只持设备级 tracker，不持任何 `Queue*`，
         * 因此没有登记期寿命约束。环不在册 / 代际不符 / 伪造凭据一律 Unknown
         * （fail-closed 保留，不销毁）。
         */
        uint32 PumpBufferRetirement();

        /// 带本帧真实提交凭据泵动 Buffer 生命周期与退休环（帧边界调用）。
        uint32 PumpBufferRetirement(const ::hgl::render::vulkan::GpuSubmissionToken &token);

        /// 凭据退休请求簿（本上下文拥有；各管理器只拿非拥有指针）。
        CredentialRetireBook *GetCredentialRetireBook() { return &credential_retire_book_; }

        /**
         * 泵一次「资产侧」退休：纹理壳体 / ShaderProgram / compute 管线 / 图形管线。
         *
         * 与 `PumpBufferRetirement()` 同规格：完成预言机在调用栈上按设备提交跟踪器
         * 现场装配，覆盖全部在册环，绝不长期持有裸 `Queue*`。这四条泵此前在
         * 生产代码里没有任何驱动者（只有测试在调），入队的载荷因此永远等不到完成证明。
         */
        uint32 PumpAssetRetirement();

        /**
         * 派发凭据退休请求：把簿里 park 的句柄逐条交给带凭据的 `RetireXXX` 入口。
         *
         * `token` 必须是**真实提交成功瞬间保存**的凭据（`IRenderTarget::GetLastQueueSubmission()`），
         * 调用点只能在提交完成之后的帧边界。无效凭据 ⇒ 一条都不派发（fail-closed）。
         * 受理成功才移出簿；被拒（借用未归还 / 在途 / 身份已失效）保留到下一帧重试。
         *
         * @return 本次受理成功的条数
         */
        uint32 DispatchCredentialRetires(const ::hgl::render::vulkan::GpuSubmissionToken &token);

        /// 全局地址表基址（push constant 的根入口 addr_global_addresses 取址来源；未初始化 = 0）
        /// 定义在 .cpp（此处只有 GlobalSSBOBufferRegistry 前置声明，不能取成员）
        /// 本帧槽的全局地址表地址（pc_root.addr_global_addresses 取址源）。
        /// 全局地址表为设备稳定单份；不再按帧槽选择。
        uint64_t GetGlobalAddressesAddress() const;
        EnvironmentManager *GetEnvironmentManager() { return env_manager; }
        ::hgl::render::vulkan::BindlessTextureManager *GetBindlessTextureManager() { return bindless_texture_manager_; }
        const ::hgl::render::vulkan::BindlessTextureManager *GetBindlessTextureManager() const { return bindless_texture_manager_; }

        bool LoadMaterialRecipeFile(const OSString &path);
        bool LoadMaterialRecipeDirectory(const OSString &path,
                                         int *out_file_count = nullptr,
                                         int *out_error_count = nullptr);
        const ::hgl::mtl::MaterialRecipe *FindMaterialRecipe(const char *name) const;
        const ::hgl::mtl::MaterialRecipe *FindOrLoadMaterialRecipe(const char *name);

        /// 配方资产句柄（规约 + 运行时结果 + 身份 + 纹理就绪度）
        const ::hgl::mtl::MaterialRecipeAsset *FindMaterialRecipeAsset(const char *name) const;

        /// 配方注册表直访（自包含模型目录装配需要按来源目录遍历句柄）。
        /// 表仍归 GraphicsContext 所有，调用方只观察不持有。
        ::hgl::mtl::MaterialRecipeRegistry *GetMaterialRecipeRegistry() { return &material_recipe_registry_; }
        const ::hgl::mtl::MaterialRecipeRegistry *GetMaterialRecipeRegistry() const { return &material_recipe_registry_; }

        /// 跨域资源依赖图（设备级；`Initialize` 里绑给几何表与图元表）。
        ResourceDependencyGraph *GetResourceDependencyGraph() { return &resource_dependency_graph_; }
        const ResourceDependencyGraph *GetResourceDependencyGraph() const { return &resource_dependency_graph_; }

        /// 几何资产句柄表（`Initialize` 成功后可用；设备级，拥有句柄及其 Geometry）。
        GeometryAssetRegistry *GetGeometryAssetRegistry() { return &geometry_asset_registry_; }
        const GeometryAssetRegistry *GetGeometryAssetRegistry() const { return &geometry_asset_registry_; }

        /// 图元资产绑定表（几何 + 配方），`GetOrLoad("*.primitive.toml")` 一步装配。
        PrimitiveAssetRegistry *GetPrimitiveAssetRegistry() { return &primitive_asset_registry_; }
        const PrimitiveAssetRegistry *GetPrimitiveAssetRegistry() const { return &primitive_asset_registry_; }

        LevelAssetRegistry *GetLevelAssetRegistry() { return &level_asset_registry_; }
        const LevelAssetRegistry *GetLevelAssetRegistry() const { return &level_asset_registry_; }

        /// 异步场景句柄表（MDL4 模型包）：`Request(uri)` 零阻塞返回句柄，
        /// 由 `ModelStreamingSystem` 每帧推进；同时登记为进程内默认表，
        /// 供 `RequestModelAsset(uri)` 使用。
        ModelAssetRegistry *GetModelAssetRegistry() { return &model_asset_registry_; }
        const ModelAssetRegistry *GetModelAssetRegistry() const { return &model_asset_registry_; }

        /**
         * 字体聚合体注册表（b4a / 清单 FT-1）。
         *
         * 所有权模型：聚合体由这张表唯一拥有，业务层只拿 `FontAggregateHandle`
         * 或 `FontSourceLease`；关闭时先在 `Close()` 里归还借用再整表清理。
         *
         * 进程级单例（`GetDefaultFontSourceRegistry()`）：字体聚合体是 CPU-only 的
         * 排版资源，跨上下文共享是安全且省内存的；`Close()` 负责结清。
         */
        FontSourceRegistry *GetFontSourceRegistry() { return GetDefaultFontSourceRegistry(); }

        /// 材质数据块表（`mtldata:@<name>` / `mtldata:file:<path>` 进，`MaterialDataBlockAsset*` 出）。
        /// 设备起来之后 `UploadAll(GetGlobalSSBOBufferRegistry())` 才会真正上船。
        ::hgl::mtl::MaterialDataBlockRegistry *GetMaterialDataBlockRegistry() { return &material_data_block_registry_; }
        const ::hgl::mtl::MaterialDataBlockRegistry *GetMaterialDataBlockRegistry() const { return &material_data_block_registry_; }

        /**
         * @brief 材质异步装载车道（懒创建）。
         *
         * 首次调用即建池并挂上 `MaterialAsyncCompiler`（默认 2 个线程）。
         * 之后「投递整目录配方 / 每帧 Pump / IsIdle 门禁」都走这一个对象，
         * 上层不必自己管池与编译器的收尾顺序。
         *
         * @return 池启动失败时返回 `nullptr`（此时退化为原有的同步装载路径）
         */
        ::hgl::mtl::MaterialAsyncLoadLane *GetMaterialAsyncLoadLane();

        /**
         * @brief 泵一次材质车道（主线程，微秒级）。
         *
         * 把工作线程已解析完的配方 / 数据块提交进本上下文的两张表。
         * 每帧调用一次即可；`TextureManager` 由本函数自己取，带纹理槽的配方
         * 会在这里建纹理句柄。
         *
         * @return 本次成功提交的句柄数
         */
        int PumpMaterialAsyncLoadLane();

        /// 材质车道里是否还有在途解析任务（未启动恒为 `false`）
        bool IsMaterialAsyncLoadPending() const;

        /// 全局异步文件加载管理器（Initialize 后恒为有效，Shutdown 后为 nullptr）。
        /// 调用方只在主线程使用：Submit/Pump/Collect/Stop 有线程亲和性。
        SceneAssetReadAccess GetAssetReadAccess()
        {
            return { loaded_file_manager_, asset_read_service_,
                     asset_device_domain_, &asset_residency_board_ };
        }
        const SceneAssetReadAccess GetAssetReadAccess() const
        {
            return { loaded_file_manager_, asset_read_service_,
                     asset_device_domain_, const_cast<AssetResidencyBoard *>(&asset_residency_board_) };
        }

        LoadedFileManager *GetLoadedFileManager() { return GetAssetReadAccess().files; }
        const LoadedFileManager *GetLoadedFileManager() const { return GetAssetReadAccess().files; }
        asset::AssetReadService *GetAssetReadService() { return GetAssetReadAccess().reads; }
        const asset::AssetReadService *GetAssetReadService() const { return GetAssetReadAccess().reads; }
        uint64 GetAssetDeviceDomain() const { return GetAssetReadAccess().device_domain; }
        AssetResidencyBoard &GetAssetResidencyBoard() { return *GetAssetReadAccess().residency; }
        const AssetResidencyBoard &GetAssetResidencyBoard() const { return *GetAssetReadAccess().residency; }

        /// Narrow close-facing access split into residency, frame-resource and evidence facets.
        SceneDeviceCloseAccess GetDeviceCloseAccess() const
        {
            SceneDeviceCloseAccess access{};
            access.residency.residency = &asset_residency_board_;
            access.frame_resources.textures = tex_manager;
            access.frame_resources.global_ssbo = global_ssbo_registry;
            access.frame_resources.buffer_lifecycle = &buffer_lifecycle_;
            access.evidence.report = &close_report_;
            access.evidence.admissions_open = AreAdmissionsOpen();
            access.evidence.shutdown_started = shutdown_started_;
            access.evidence.refused_admissions = GetRefusedAdmissionCount();
            access.evidence.refused_retirements = GetRefusedRetirementCount();
            return access;
        }

        /// 全局共享 CPU 任务池（未创建时可能为空 ⇒ 消费者退回自建）
        asset::AssetCPUTaskPool *GetAssetCPUTaskPool() { return asset_cpu_pool_; }


        /**
         * 全局集绑定（每 cmd 一次）：Scene(0) + Bindless(1) 按共享 pipeline layout 绑定。
         * BDA 终态后全材质共享同一 pipeline layout——同 cmd 内各渲染路径/批次重复调用
         * 只首绑一次（cmd->global_sets_bound 守卫，CommandBuffer::Begin 复位）。
         */
        void BindGlobalDescriptorSets(::hgl::render::vulkan::RenderCmdBuffer *cmd, VkPipelineLayout layout);

        /** 同上，COMPUTE bind point（ComputeCmdBuffer 专用；compute 管线须复用共享 layout） */
        void BindGlobalDescriptorSets(::hgl::render::vulkan::ComputeCmdBuffer *cmd, VkPipelineLayout layout);

        // 扩展访问（不常用）
        GraphModuleManager *GetModuleManager() { return module_manager; }
        RenderTargetManager *GetRenderTargetManager() { return rt_manager; }

        /// 回设 RenderTargetManager。
        /// GraphicsContext::Initialize() 无法用 module_manager->GetOrCreate 创建它
        /// （其构造需要 ECSContext），故由 RenderTargetManager 构造时自行回设；
        /// 不回设则 GetRenderTargetManager() 恒为 nullptr。
        void SetRenderTargetManager(RenderTargetManager *m) { rt_manager = m; }

    };

    // 向后兼容别名

    template<typename T>
    inline T *GraphicsContext::GetManager()
    {
        return nullptr;
    }

    template<>
    inline RenderPassManager *GraphicsContext::GetManager<RenderPassManager>()
    {
        return GetRenderPassManager();
    }

    template<>
    inline TextureManager *GraphicsContext::GetManager<TextureManager>()
    {
        return GetTextureManager();
    }

    template<>
    inline RenderTargetManager *GraphicsContext::GetManager<RenderTargetManager>()
    {
        return GetRenderTargetManager();
    }

    template<>
    inline ShaderProgramManager *GraphicsContext::GetManager<ShaderProgramManager>()
    {
        return GetMaterialManager();
    }

    template<>
    inline BufferManager *GraphicsContext::GetManager<BufferManager>()
    {
        return GetBufferManager();
    }

    template<>
    inline SamplerManager *GraphicsContext::GetManager<SamplerManager>()
    {
        return GetSamplerManager();
    }

    template<>
    inline GeometryManager *GraphicsContext::GetManager<GeometryManager>()
    {
        return GetGeometryManager();
    }

    template<>
    inline SSBOBufferRegistry *GraphicsContext::GetManager<SSBOBufferRegistry>()
    {
        return GetSSBOBufferRegistry();
    }

    template<>
    inline GlobalSSBOBufferRegistry *GraphicsContext::GetManager<GlobalSSBOBufferRegistry>()
    {
        return GetGlobalSSBOBufferRegistry();
    }

    template<>
    inline GraphModuleManager *GraphicsContext::GetManager<GraphModuleManager>()
    {
        return GetModuleManager();
    }

    template<>
    inline EnvironmentManager *GraphicsContext::GetManager<EnvironmentManager>()
    {
        return GetEnvironmentManager();
    }

    template<>
    inline ::hgl::render::vulkan::BindlessTextureManager *GraphicsContext::GetManager<::hgl::render::vulkan::BindlessTextureManager>()
    {
        return GetBindlessTextureManager();
    }

} // namespace hgl::scene


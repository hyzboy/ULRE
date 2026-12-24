#pragma once
#include <hgl/ecs/render/SystemPhases.h>

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VKDeviceClose.h>
#include<hgl/ecs/core/ECSCoreContext.h>
#include<hgl/ecs/core/entity/Object.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/core/system/System.h>
#include<hgl/ecs/core/system/SystemRegistry.h>
#include<hgl/ecs/core/RenderPassScopeState.h>
#include<hgl/ecs/core/MainFrameTopologyState.h>
#include<hgl/ecs/core/AdaptivePhaseGraphCache.h>
#include<hgl/ecs/core/render/PhaseGraph.h>
#include<hgl/ecs/core/render/RenderFrameCache.h>
#include<hgl/ecs/core/render/TargetPassRequest.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/ecs/core/render/ScenePipelineMode.h>
#include<hgl/ecs/support/storage/ComponentTypeTable.h>
#include<hgl/ecs/support/storage/ComponentPool.h>
#include<hgl/ecs/support/storage/ComponentPoolRegistry.h>
#include<hgl/ecs/support/render/WorldEntityRenderState.h>
#include<hgl/ecs/support/storage/PrimitiveTopologyLedger.h>
#include<hgl/ecs/support/storage/MainFrameTopologySnapshot.h>
#include<hgl/ecs/support/storage/LightRowTable.h>
#include<hgl/scene/ubo/ShadowInfo.h>
#include<hgl/type/ValueArray.h>
#include<hgl/ecs/support/transform/TransformID.h>
#include<hgl/ecs/support/transform/TransformSlotTable.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/support/cull/BoundingBoxAccessor.h>
#include<hgl/ecs/support/cull/VisibilityDataStorage.h>
#include<hgl/ecs/support/spatial/WorldSpatialState.h>
#include <hgl/ecs/render/WorldRenderSyncView.h>
#include <hgl/ecs/render/WorldDomainQuery.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/mtl/RenderLayer.h>
#include<hgl/ecs/support/render/WorldRenderData.h>
#include<hgl/ecs/support/render/WorldGPUResources.h>
#include<hgl/ecs/support/render/WorldRenderRunner.h>
#include<hgl/ecs/support/render/GeometryBindingAdapter.h>
#include<hgl/ecs/support/render/WorldRenderPipelineRegistry.h>
#include<hgl/ecs/support/render/WorldRenderEnvironment.h>
#include<hgl/ecs/support/material/MaterialVariantTable.h>
#include<hgl/ecs/support/material/MaterialRuntimeTable.h>
#include<hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include<hgl/ecs/core/entity/EntityManager.h>
#include<hgl/scene/ubo/EnvironmentInfo.h>
#include<hgl/scene/render/RenderTargetObserver.h>
#include<hgl/log/Log.h>
#include<functional>
#include <hgl/type/UnorderedMap.h>
#include<typeinfo>
#include<type_traits>
#include<hgl/ecs/core/render/ShaderProgramPipelineKey.h>
#include<hgl/color/Color4f.h>
#include<glm/glm.hpp>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class GraphicsContext;
    class RenderContext;
    struct WorldAddresses;
}

namespace hgl {
    namespace graph { struct CameraInfo; }
}

namespace hgl
{
    namespace ecs
    {
        class CameraSystem;
        class RenderSystemCore;
        class RenderPipelineBase;
        class MaterialBatch;
        class RenderItem;
        class CameraInfoStorage;
        class MaterialData;
        class GeometryData;
        class ShadowProxy;
        class MaterialAuthoringSideTable;
        class MaterialRuntimePipelineTable;

        class ECSContext;

        /**
         * ECSContext manages all entities and systems
         * Acts as the main container for the ECS simulation
         */
        class ECSContext : public ECSCoreContext, public scene::RenderTargetObserver, public IWorldSpatialObserver,
                           public ::hgl::render::vulkan::IDeviceCloseContributor
        {
        private:
            friend class WorldRenderRunner;
            void ConfigureSystem(System *system) override;

        public:

            ECSContext(const char* name) : ECSContext(AnsiString(name)) {}
            ECSContext(const AnsiString& name = "World");
            ~ECSContext() override;

            void OnTransformRegistered(TransformID id, bool isMovable) override;
            void OnTransformMembershipChanged(TransformID id) override;
            void OnTransformChanged(TransformID id, uint32_t change_mask) override;
            void OnEntityVisibilityChanged(EntityID id, bool visible) override;
            void OnEntityMainPassVisibilityChanged(EntityID id, bool suppressed) override;

        private:
            OBJECT_LOGGER
            friend struct RenderPassSetupTestAccess;

            // ── R2-D 关闭状态机 ──
            ::hgl::render::vulkan::DeviceCloseReport close_report_;      ///< 最近一次 Close() 结果（终态缓存）
            bool in_close_ = false;                      ///< 正在 Close() 内（重入 ⇒ 合成 Blocked）
            bool close_was_active_ = false;              ///< 首次进入时世界是否 active（Blocked 重试沿用）
            /// `close_was_active_` 是否已由本次关闭的第一个进入点定档（修2.5）。
            bool close_entry_active_recorded_ = false;
            bool close_contributor_registered_ = false;  ///< 已挂到设备的贡献者表（幂等注册/注销）
            scene::GraphicsContext *close_dependency_context_ = nullptr;

            bool RegisterCloseDependency(scene::GraphicsContext *graphics);

            /// 定档「进入关闭前世界是否激活」：先到者记录，同一次关闭（含 Blocked 重试）不再覆盖。
            /// 必须允许 `ContributorStopProducers()` 先于 `Close()` 定档 —— 设备驱动关闭时它先把
            /// `active` 置假，若等到 `Close()` 才取快照，正常关闭会被误读成「从未激活」，
            /// 从而跳过 `ShutdownSystems()` / env profile 归还 / GPU 资源释放。
            void RecordCloseEntryActive()
            {
                if (close_entry_active_recorded_)
                    return;

                close_was_active_ = active;
                close_entry_active_recorded_ = true;
            }

            // 实体索引的 CPU 渲染派生表；Shutdown 先清理实体，再销毁此状态域。
            WorldEntityRenderState entity_render_state;

            // 空间域聚合状态（变换槽位与行存储、包围盒行存储、可见性集合）
            WorldSpatialState spatial_state;

            // CPU 渲染数据底座（光源行表、阴影参数、材质表组、世界相机表与常驻 Fallback）
            WorldRenderData render_data;

            // GPU 侧资源与设备镜像表（世界地址表、实体行表、4-ID 表、光源表、影子表）
            WorldGPUResources gpu_resources;

            // 渲染执行器与调度器（渲染帧生命周期、Pass 调度、阶段驱动与帧缓存）
            WorldRenderRunner render_runner;

            /// 单调渲染交接序号；仅由 SynchronizeRenderHandoff 在可发布阶段递增。
            mutable uint64_t render_sync_sequence_ = 0u;

            // 世界私有的几何注册表绑定/份额/借用适配器
            GeometryBindingAdapter geometry_bindings;

            WorldRenderPipelineRegistry render_pipeline_registry;

            // ========== GPU 设备和资源管理（Phase 1 新增） ==========

            /// GPU 设备（从旧集中式入口迁移来）
            WorldRenderEnvironment render_environment;

        private:

            void RunSystemUpdate(System *system, float deltaTime) override;
            uint64_t ResolveTransformDeviceAddress() const;
            uint64_t ResolveModelExpansionAddress() const;
            uint64_t ResolveMeshletWorkItemAddress() const;
            uint64_t ResolveMeshletWorkItemCountAddress() const;
            bool SyncGPUResourceAddresses();

            // ── 实体级引用快照（rh8-dangling-audit）─────────────────────────
            //
            // 为什么落在 Render 层而不是 ECSCoreContext：四个实体级句柄持有者里，
            // `GeometryData` / `ModelRefComponent` 的 include 闭包带 hgl/graph 与
            // 渲染系统头，下沉到 ULRE.ECS.Core 会破坏 Core-only 链接闸门
            // （TestECSCoreBoundary / TestHeadlessGameplayWorld）。
            //
            // 快照只观测不解析：登记的是「谁持有哪个句柄」，存活判定由审计侧
            // 用不计数的 IsLiveRaw 完成，因此审计本身不会污染 stale_resolve/unleased_peek。
            uint64 reference_world_id = 0;

            /// Process-unique 8-bit domain for card-shadow entity owner IDs.
            /// 0 means the domain space is exhausted; GPU cull then publishes
            /// no entity owner (fail-closed) instead of aliasing another world.
            uint8_t shadow_world_domain_ = 0;

        public:
            uint8_t GetShadowOwnerWorldDomain() const noexcept { return shadow_world_domain_; }

        private:

            /// 帧边界重读并发布本世界实体组件的句柄持有者（有界；超限如实标 truncated）
            void PublishEntityReferenceSnapshot();

            /// 世界终止后摘除本世界的快照登记（幂等；未终态的关闭不摘，持有者仍在）
            void RetireEntityReferenceSnapshot();

            /// 组件行增/删 ⇒ 系统组计数（A2/P-4 的挂卸驱动路径；组归属取自类型表）
            void OnComponentRowAdded(ComponentType type) override;
            void OnComponentRowRemoved(ComponentType type) override;
            void OnEntityCreated(EntityID id) override
            {
                entity_render_state.ActivateEntityRow(id);
                MarkTopologyChanged(TopologyChange::EntityStructure);
            }
            void OnEntityDestroying(EntityID id) override;
            void OnEntityCleanup(EntityID id) override;

            void ExecutePhaseGraph(const PhaseGraph& graph,
                                          float deltaTime,
                                          const std::function<void(float)> &pre_render);

            // ========== 帧驱动内部编排（应用层勿直接调用） ==========
            // 公共入口只有 Render(dt, pre_render) 与 RenderTo(rt, clear, dt)；
            // 以下相位方法仅由上述两者与托管帧流程按 ExecutionPhase 顺序编排。

            void Render(float deltaTime, const PhaseGraph& graph, const std::function<void(float)> &pre_render);

        public:

            /// 初始化世界（W3 合并：GPU 设备/渲染目标绑定 + 系统注册与初始化，
            /// 顺序敏感消除——W3 起只有这一个初始化入口，不存在两步调用）
            /// @param device GPU 设备
            /// @param target 渲染目标
            /// @return 成功返回 true
            bool Initialize(hgl::render::vulkan::Device* device, hgl::render::vulkan::IRenderTarget* target);

            /**
             * R2-D：分阶段、可报告的世界关闭（§4.4）。
             *
             * 阶段：StopAdmissions（记阶段）→ StopProducers（停调试视图 / 关 `active` 心跳）→
             * 取退休证据（`device->SampleRetireVerdict()`；**本类不再自己 `vkDeviceWaitIdle`**，
             * 静默点唯一属于设备阶段，见 §3.1）→ RetireResources（管线 / 系统 / 实体 / 批次）→
             * DestroyDependents（渲染数据、runner、env profile、世界地址表）。
             *
             * 证据不足时返回 `Blocked`；退休过程中的失败可能已有部分清理完成，
             * 未完成的绑定保留供宿主修复并重试。析构时仍未达终态则终止进程。
             *
             * @param policy 退休推进预算与设备丢失终态策略（默认值即可）
             */
            ::hgl::render::vulkan::DeviceCloseReport Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy = ::hgl::render::vulkan::DeviceClosePolicy::Default());

            /// 最近一次 `Close()` 的报告（含 `Blocked` 的中间态）
            const ::hgl::render::vulkan::DeviceCloseReport &GetCloseReport() const { return close_report_; }

            /// 是否已达终态（`::hgl::render::vulkan::Closed` 或 `DeviceLostFinalized`）
            bool IsClosed() const
            {
                return close_report_.status == ::hgl::render::vulkan::DeviceCloseStatus::Closed
                    || close_report_.status == ::hgl::render::vulkan::DeviceCloseStatus::DeviceLostFinalized;
            }

            /// Shut down the world
            /// R2-D 起降级为 `Close()` 的 void 适配器：只保留调用方签名，不再决定关闭语义。
            void Shutdown() override;

        public: //::hgl::render::vulkan::IDeviceCloseContributor（设备走关闭流程时被反调）

            virtual const char *CloseContributorName() const override { return "ECSContext"; }

            /// 设备 StopProducers 阶段：本世界的生产者由系统/心跳构成，无独立异步线程可证明已停，
            /// 故只做阶段记账（与 R2-C 的「证据型桩」口径一致）：把 `close_was_active_` 先行定档后停心跳。
            /// 注意本回调可能先于 `Close()` 发生（设备驱动关闭），置假 `active` 不得让后续 `Close()`
            /// 误走 inactive 分支（修2.5）。
            virtual bool ContributorStopProducers(AnsiString &io_reason) override;

            /// 设备 RetireResources 阶段：设备已静默，此时退休本世界的 GPU 依赖对象。
            /// 内部执行完整 `Close()` 并缓存报告，随后宿主再调 `Shutdown()` 是空操作。
            virtual bool ContributorRetireResources(AnsiString &io_reason) override;

            /// Tick all non-render systems and entities
            void Tick(float deltaTime) override;

            /// 把本世界的一帧渲染到指定 RenderTarget（离屏/子 pass 的标准入口，
            /// RT 标准化 §3.4 的一等 pass 描述）
            ///
            /// 内部复用 BeginManagedRenderFrame + RenderDrawOnly + EndManagedRenderFrame，
            /// 与主窗口路径**共用同一套帧驱动**，不新增平行实现。
            /// request.camera 非空时本 pass 用它解算共享相机数据（pass 级
            /// 相机覆盖，shadow map 等多相机场景的标准做法）。
            ///
            /// @return 成功返回 true
            /// @note 会跳过 swapchain 图像获取（离屏 RT 无 swapchain 图像）
            bool RenderTo(const TargetPassRequest &req);

            /// 便捷重载：显式清屏色（等价于 request{target=rt, clear, use_target_clear=false}）
            bool RenderTo(::hgl::render::vulkan::IRenderTarget *rt, const hgl::Color4f &clear, float deltaTime = 0.0f, CullMode cull_mode = CullMode::Inherit);

            /// Run a full render frame with a pre-render callback
            /// （主窗口帧驱动唯一公共入口，由 WorkManager 调用）
            void Render(float deltaTime, const std::function<void(float)> &pre_render);

            /// Handle render target resize
            void OnResize(const VkExtent2D &extent);

            void SetFrameIndex(const uint32_t index);

            /// 声明拓扑变更（写入方调用；见 `TopologyChange` 各类别的注释）
            void MarkTopologyChanged(TopologyChange kind, uint32_t count = 1) const
            {
                render_runner.GetMainFrameTopology().MarkTopology(kind, count);
                render_runner.MarkSceneStructureDirty();
            }

            /// 声明动态事实变更（不改拓扑，只需重新发布到 GPU 行）
            void MarkDynamicFactChanged(DynamicFactChange kind, uint32_t count = 1) const
            {
                render_runner.GetMainFrameTopology().MarkDynamicFact(kind, count);
            }

            WorldRenderRunner &Runner() { return render_runner; }
            const WorldRenderRunner &Runner() const { return render_runner; }
            GeometryBindingAdapter &GeometryBindings() { return geometry_bindings; }
            const GeometryBindingAdapter &GeometryBindings() const { return geometry_bindings; }

            // ========== GPU 设备和资源接口（Phase 1 新增） ==========

            /// 获取 GPU 设备
            WorldRenderEnvironment &Environment() { return render_environment; }
            const WorldRenderEnvironment &Environment() const { return render_environment; }

            void OnSwapchainTargetChanged(hgl::render::vulkan::IRenderTarget *target) override;
            void OnRenderTargetResized(hgl::render::vulkan::IRenderTarget *target, uint32 width, uint32 height) override;

            /// 本 pass 活跃相机的**槽号**（世界内；PushConstants 的 `camera_row` 由它算出行号）。
            /// 只由本世界的 pass 设置路径（`RenderTo`）写 —— 不做公开 setter，避免出现第二个写者。
            // 2026-10-10（审计 §1.1）：零调用者的 `GetActiveCameraID()` 已删除（活跃相机槽仍存在，
            // 但只经 `RenderPassScopeState` 读写，不再对外暴露裸成员）。

            /// 当前相机的 ::hgl::graph::CameraInfo 行号 = 世界内相机槽号（单版本表，不再乘全局帧槽）。
            /// 着色器端 `pc_root.camera_row` 收到的就是这个行号（scene_ubo.glsl 的 cameras[] 下标），
            /// 因此离屏 pass 与主帧各自的相机数据落在不相交的行上。
            uint32_t GetActiveCameraRow() const;

            /// **本 pass 生效相机**的 ::hgl::graph::CameraInfo（组件自己的那份，没有世界共享载体）。
            /// 离屏 pass 期间 = `RenderTo(req.camera)` 的相机（如 CSM 光相机），主帧 = 本世界主相机。
            /// **认领版**（会认领 0 号槽 / 必要时生成常驻 fallback）：
            /// 剔除 / Line 视锥 / shadow origin 等**渲染侧**统一读这里，不要各自缓存指针。
            const ::hgl::graph::CameraInfo* GetActiveCameraInfo();

            /// **纯读版**（§3-⑥ 2026-10-11）：不认领 0 号槽、不生成 fallback、不改世界状态；
            /// 世界当前解析不到相机 ⇒ nullptr。
            /// **只读意图（gizmo 朝向 / 拾取射线 / 诊断）一律走这里** —— 走认领版会让"读一次"变成
            /// "改世界"（空世界凭空多出常驻 fallback 相机并占 0 号槽；有相机时会把某个相机升格）。
            const ::hgl::graph::CameraInfo* ResolveActiveCameraInfo() const;

            /// 本世界**生效**的 env profile：显式设置优先，否则取本世界 RT 的 env_profile，再退回
            /// 内置 default。世界表里的 `addr_ambient_env` / `addr_shadow` 按它解析。
            /// 选本世界的 env profile；`take_ownership=true` 表示"本世界创建的"（Shutdown 时归还）。
            void SetEnvProfileID(::hgl::render::EnvProfileID id, bool take_ownership = false);

            /// 建一个**本世界拥有**的 env profile 并立刻选用（Shutdown 时自动 `Release`）。
            /// 返回 `kEnvProfileInvalid` 表示管理不可用 / 创建失败。
            ::hgl::render::EnvProfileID CreateEnvProfile(const AnsiString &name,
                                                 const scene::EnvironmentInfo &init = {});

            /// 本世界生效 profile 的 **ambient provider 模块名**（`ambient_light_provider` 槽的
            /// GLSL 模块；**空 = 用场景渲染模板默认** `indirect_sky_ambient`）。
            ///
            /// 这是环境光的**算法轴**，与 `Environment().GetEnvProfileID()` 指向的**数据轴**
            ///（`ambient_env` 段 = IBL 句柄）配对：世界/环境决定两者，材质不再声明。
            /// 写入口在 `EnvironmentSystem::SetAmbientProvider()`（转发到
            /// `EnvironmentManager::SetAmbientProvider`）；渲染侧（`RenderCollectSystem`
            /// 解析材质程序）只**读**这里。
            ///
            /// 返回**引用**：有效期到该 profile 被改/归还为止（一帧内稳定，逐帧现取即可）。
            // ===== 相机（**世界级资源**：16 槽 × 帧槽，0 号槽恒为本世界默认相机）=====
            //
            // 「相机属于哪个世界 / 哪个槽」的**唯一真源 = 本世界的相机表**（`camera_info_storage`：
            // 行空间 + 槽账目「槽 → 宿主相机」）。组件侧**不再**持有槽号 / 归还挂钩；需要槽号一律走
            // 下面这组访问器。三级解析（0 号槽的默认相机 → 显式 `is_main_camera` → 最小 `EntityID`
            // → `(0,0,0)` 常驻 fallback）见 `CameraSystem::SelectMainCamera`，落点即"谁是 0 号槽的宿主"。

            /// **实体 → 挂在它上面的相机**（无则 nullptr）——相机是**世界级资源**，实体只是宿主。
            /// 与 `GetMaterialData` / `GetGeometryData` 同族：**取相机一律走世界**，不走
            /// `Entity::GetComponent<...>`（组件级读法会成为第二个相机读取入口 ⇒ 双真值）。
            /// 与 `GetTransformByEntity` / `GetBoundingBoxByEntity` 同族命名；**不要**写成 `GetCamera(EntityID)`
            /// 重载——与 `GetCamera(uint32_t slot)` 会构成「相似转换」歧义（实测 error C2666）。
            /// 两种句柄类型是**不同的句柄**（不是兼容层）：
            ///   · `EntityID` 版给只持有 ID 的引擎内部代码（内部先解析一次 `GetEntity`）；
            ///   · `Entity*` 版给**手里已有实体**的作者/系统代码 ⇒ **省掉那次多余往返**。
            const CameraComponent* GetCameraByEntity(EntityID owner) const;
            CameraComponent* GetCameraByEntity(EntityID owner);
            const CameraComponent* GetCameraByEntity(const Entity* owner) const;
            CameraComponent* GetCameraByEntity(Entity* owner);

            /// **实体 → 相机**（无则创建；相机组件挂在实体上，实体只是它的宿主）。
            /// 作者侧建相机的**唯一入口**（A7c 起示例不再直接 `AddComponent<CameraComponent>`）：
            /// 与 `GetOrCreateMaterialData` / `GetOrCreateGeometryData` 同风格。
            /// stage B 会把相机改成世界侧行存储 + 值类型句柄，届时本入口随之变形。
            /// `Entity*` 版同上（创建必须能改实体 ⇒ 无 `const Entity*` 版）。
            CameraComponent* GetOrCreateCamera(EntityID owner, const AnsiString& name = "Camera");
            CameraComponent* GetOrCreateCamera(Entity* owner, const AnsiString& name = "Camera");

            /// Asset world registry (Phase 3)

            WorldRenderPipelineRegistry& PipelineRegistry() { return render_pipeline_registry; }
            const WorldRenderPipelineRegistry& PipelineRegistry() const { return render_pipeline_registry; }

            // ── ECSCoreContext 实体变更钩子实现 ──
            void OnEntityDestroyed(EntityID id) override;
            void OnEntityRowsChanged(const Entity *entity, ComponentType type) override;
            void OnSceneStructureDirty() override;

            // ── T2-c：组件挂载 / 卸载 / 收集（世界侧唯一入口；实体只持行号）──
            //   由基类 ECSCoreContext 统一提供。

            /// 实体 → 几何**资产侧**组件 `GeometryData`（无则 nullptr）。
            /// **stage B 会换成值类型句柄**（与 TransformAccessor / BoundingBoxAccessor 同构），
            /// 届时不再返回裸指针。
            GeometryData* GetGeometryData(EntityID owner);
            const GeometryData* GetGeometryData(EntityID owner) const;
            GeometryData* GetGeometryData(Entity* owner);
            const GeometryData* GetGeometryData(const Entity* owner) const;

            /// 实体 → 几何资产组件（无则 AddComponent 创建）。
            /// 与 GetOrCreateMaterialData 同风格：渲染/作者侧需要"一定有几何组件"时用。
            GeometryData* GetOrCreateGeometryData(EntityID owner);
            GeometryData* GetOrCreateGeometryData(Entity* owner);

            /// 实体 → 阴影属性组件 ShadowProxy（无则 nullptr）。
            /// A5b：阴影组件正名为 ShadowProxy，并成为**唯一**阴影组件；
            /// 未挂载时的缺省约定（可投射/可接收/距离 0/倍率 1.0）见
            /// components/ShadowProxy.h 的自由函数（唯一出处）。
            // 2026-10-10（审计 §1.1）：四个 `ECSContext::GetShadowProxy` 重载全仓零调用者 ⇒ 删除。
            // 取影子代理走组件侧自由函数 `hgl::ecs::GetShadowProxy(const Entity*)`（`components/ShadowProxy.h`）——
            // 它被 `CanCastShadow` / `GetShadowMaxDistance` / `CanReceiveShadow` / `GetShadowBiasMultiplier` 在用。

            /// 单次发布世界现有的三个只读切面；Stopping/Closed 阶段不发布。
            WorldRenderSyncHandoff SynchronizeRenderHandoff() const;
            uint64_t GetRenderSyncSequence() const noexcept { return render_sync_sequence_; }

            WorldSpatialState&       Spatial()       { return spatial_state; }
            const WorldSpatialState& Spatial() const { return spatial_state; }

            WorldEntityRenderState&       EntityRenderState()       { return entity_render_state; }
            const WorldEntityRenderState& EntityRenderState() const { return entity_render_state; }

            WorldRenderData&       RenderData()       { return render_data; }
            const WorldRenderData& RenderData() const { return render_data; }

            WorldGPUResources&       GPUResources()       { return gpu_resources; }
            const WorldGPUResources& GPUResources() const { return gpu_resources; }

            // ── Read-only domain queries (value results; no pipeline/batch pointers) ──
            /// Capability/assembly snapshot for a component-driven render domain.
            DomainCapabilities QueryDomainCapabilities(ComponentType component_type) const;

            /// Identity-stable mount observation (current mount when expected_identity is invalid).
            DomainMountStatus QueryDomainMount(const DomainMountQuery &query) const;

            /// Convenience overload observing the entity's current mount.
            DomainMountStatus QueryDomainMount(EntityID entity, ComponentType component_type) const;

            /// Installed/activity/component/system state for a component-driven render system group.
            RenderGroupStatus QueryRenderGroup(SystemGroupID group) const;

            /// Value-only particle diagnostics from the assembled domain; false when unavailable.
            bool QueryParticleRenderStats(ParticleRenderStats &out) const;

            /// Value-only text font bucket diagnostics; false when unavailable.
            bool QueryTextResourceStats(hgl::FontAggregateHandle font_handle,
                                        ::hgl::mtl::RenderLayer layer,
                                        TextRenderStats &out) const;

        public:

            /// Ensure CameraSystem exists in this context.
            /// If created after context activation, it is initialized immediately.
            std::shared_ptr<CameraSystem> EnsureCameraSystem();

            /// 启用/禁用某个系统组的全部系统（通用键，不查字符串）
            void SetSystemGroupEnabled(SystemGroupKey group, bool enabled) override;


        public:
            /**
             * 本世界是否还有图元卡在必需资源上（异步读盘在途 / 离屏 RT 尚未产出）。
             *
             * 生产方（如 `OffscreenWorld`）据此判断「刚画的那一帧内容是否完整」。
             */
        };
    }//namespace ecs
}//namespace hgl

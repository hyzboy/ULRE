#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/render/SystemGroupPolicy.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/render/vulkan/SystemExtension.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/ecs/support/debug/DebugViewController.h>

#include<utility>
#include<hgl/scene/render/RenderContext.h>
#include<hgl/ecs/core/entity/EntityManager.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/systems/tick/TransformSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/ecs/support/spatial/ISpatialStateAware.h>
#include<hgl/ecs/systems/render/RenderSystem.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/ecs/components/ShadowProxy.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/support/pipeline/PrimitiveState.h>
#include<hgl/ecs/core/render/MaterialBatch.h>
#include<hgl/ecs/core/render/PrimitiveRenderItem.h>
#include<hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include<hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include<hgl/ecs/support/storage/CameraSlotGuard.h>
#include<hgl/ecs/support/storage/CameraInfoStorage.h>
#include<hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include<hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include<hgl/scene/ubo/WorldAddresses.h>
#include<hgl/render/vulkan/buffer/StructView.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/ecs/systems/render/frame/RenderSystemCore.h>
#include<hgl/ecs/systems/render/frame/RenderTargetSystem.h>
#include<hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include<hgl/ecs/systems/render/frame/SwapchainNextImageSystem.h>
#include<hgl/ecs/systems/render/frame/SwapchainSubmitSystem.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/GraphModuleManager.h>
#include<hgl/scene/module/SwapchainModule.h>
#include<hgl/scene/module/EnvironmentManager.h>
#include<hgl/ecs/systems/render/buffer/RenderBufferUploadSystem.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/time/Time.h>
#include<hgl/sync/Atomic.h>
#include<algorithm>
#include<cstdlib>
#include<cstdio>
#include<vector>



namespace hgl
{
    namespace ecs
    {
        ECSContext::ECSContext(const AnsiString& name)
            : ECSCoreContext(name)
            , render_data(&render_environment, &render_runner, name, this)
            , gpu_resources(&render_environment, &entity_render_state, &render_data, name)
            , render_runner(this)
            , geometry_bindings(this)
        {
            render_pipeline_registry.AttachRetirementQueue(&GetRetirementQueue());

            RegisterRenderSystemGroups(system_registry);

            // 空间域初始化（绑定 CoreContext/World 指针并注册观察者）
            spatial_state.Initialize(this, this);

            // Card-shadow entity owner IDs carry an 8-bit process-unique world
            // domain. Never reuse a retired domain: exhaustion fails closed.
            static hgl::atom<uint32_t> next_shadow_world_domain{ 1u };
            uint32_t domain = next_shadow_world_domain.load();
            for (;;)
            {
                if (domain == 0u || domain > 255u)
                {
                    domain = 0u;
                    break;
                }
                if (next_shadow_world_domain.compare_exchange_weak(domain, domain + 1u))
                    break;
            }
            shadow_world_domain_ = static_cast<uint8_t>(domain);
            if (shadow_world_domain_ == 0u)
            {
                MLogErrorF(ECSCore,"[ECSContext] card-shadow world domain 已耗尽（上限 255）；本世界实体不发布 owner 身份");
            }

            // P2：主帧拓扑快照默认开启；宿主可用环境变量（opt-out，`=0` 关闭）或显式 setter 调整。
            render_runner.GetMainFrameTopology().SetSnapshotEnabled(GetMainFrameTopologySnapshotEnvDefault());

            // P3：主帧收集快路径默认开启（独立开关；`IsMainFrameCollectCacheEnabled()`
            // 会额外要求快照本身也开启，所以「P2 关 + P3 开」只会退回完整路径，不会失配）。
            render_runner.GetMainFrameTopology().SetCollectCacheEnabled(GetMainFrameCollectCacheEnvDefault());
        }

        ECSContext::~ECSContext()
        {
            const ::hgl::render::vulkan::DeviceCloseReport report = Close();
            if (!report.IsTerminalSuccess())
            {
                MLogFatalF(ECSCore,"ECSContext: destruction after unsuccessful close: {}",
                          report.ToString().c_str());
                ::abort();
            }

            // 兜底摘除（幂等）：走 Shutdown 之外的关闭路径时，对象消失后仍不能让
            // 旧世界的持有者留在簿里被当成悬垂误报。
            RetireEntityReferenceSnapshot();
        }

        bool ECSContext::RegisterCloseDependency(scene::GraphicsContext *graphics)
        {
            if (!graphics)
                return false;
            if (close_dependency_context_ == graphics)
                return true;
            if (close_dependency_context_ || !graphics->RegisterCloseDependent(this))
                return false;
            close_dependency_context_ = graphics;
            return true;
        }

        void ECSContext::ConfigureSystem(System *system)
        {
            ECSCoreContext::ConfigureSystem(system);
            if (auto *render_sys = dynamic_cast<RenderSystem *>(system))
            {
                if (!render_sys->GetContext())
                    render_sys->SetContext(this);
            }
            if (auto *camera = dynamic_cast<CameraSystem *>(system))
            {
                if (!camera->GetWorld())
                    camera->SetWorld(this);
            }
            if (auto *spatial_consumer = dynamic_cast<ISpatialStateAware *>(system))
            {
                if (!spatial_consumer->GetSpatialState())
                    spatial_consumer->SetSpatialState(&spatial_state);
            }
        }

        bool ECSContext::Initialize(hgl::render::vulkan::Device* device, hgl::render::vulkan::IRenderTarget* target)
        {
            // W3 合并：原 InitializeGraphics 的 GPU 绑定 + 原 Initialize 的系统初始化
            if (!device || !target)
                return false;

            render_environment.SetGPUDevice(device);
            render_environment.SetRenderTarget(target);

            if (auto *graphics = render_environment.GetGraphicsContext())
            {
                if (graphics->GetDevice() != device || !RegisterCloseDependency(graphics))
                {
                    LogErrorF("[ECSContext::Initialize] graphics close dependency registration failed");
                    return false;
                }
            }

            // Env 随世界（C2）：profile 未显式设置时**按需解析本世界 RT 的 env_profile**
            // （见 GetEnvProfileID）——作者侧可能在世界创建之后才 SetEnvironmentProfile，
            // 所以这里不缓存快照。sky / shadow 地址按它写本世界地址表。
            render_environment.ResetEnvProfile();

            // 世界私有相机行存储（相机 = 世界级观察者数据）：16 槽单版本，
            // 0 号槽恒为本世界默认相机。定稿见 doc/world-addresses-and-camera-model-plan.md §2。
            if (!render_data.InitializeDeviceResources(device, GetName()))
            {
                LogErrorF("[ECSContext::Initialize] 世界相机行存储（CameraInfoStorage）创建失败");
                return false;
            }

            // 世界地址表（WorldAddresses，SSBO + 持久 BDA）：表内是本世界的 world 私有地址，
            // 基址经 pc_root.addr_world_addresses 下发 —— 多世界渲染只换这一个指针。
            if (!gpu_resources.InitializeWorldAddressesTable())
            {
                LogErrorF("[ECSContext::Initialize] 世界地址表（WorldAddresses）创建失败");
                return false;
            }

            // Propagate device to RenderBufferUploadSystem if it was registered first
            if (auto upload_system = GetSystem<RenderBufferUploadSystem>())
                upload_system->SetDevice(device);

            // A5b：渲染组件删除后，图元枚举改按 GeometryData（精确类型）——
            // 不再需要基类查询注册（原图元组件的基类查询注册已随该类删除）。

            // Ensure TransformSystem is registered and bound to this world
            {
                auto transform_system = GetSystem<TransformSystem>();
                if (!transform_system)
                {
                    transform_system = RegisterSystem<TransformSystem>();
                }

                if (transform_system)
                {
                    transform_system->SetWorld(this);
                }
            }

            // Ensure RenderBufferUploadSystem is always present — it is infrastructure,
            // not a feature system. Every app with staged GPU buffers needs it.
            {
                auto upload_system = GetSystem<RenderBufferUploadSystem>();
                if (!upload_system)
                    upload_system = RegisterSystem<RenderBufferUploadSystem>();

                if (upload_system)
                {
                    upload_system->SetWorld(this);
                    upload_system->SetDevice(device);
                }
            }

                system_registry.SortDomain(kDefaultSystemDomain);
                system_registry.SortDomain(kRenderSystemDomain);

            // Initialize all systems
                for (auto& entry : system_registry.DomainOrder(kDefaultSystemDomain))
                {
                    if (entry.system)
                    {
                        entry.system->Initialize();
                    }
                }

                for (auto& entry : system_registry.DomainOrder(kRenderSystemDomain))
                {
                    if (entry.system)
                    {
                        entry.system->Initialize();
                    }
                }

            active = true;

            // R2-D：把自己挂到设备的关闭贡献者表。设备先于本世界关闭时，由设备的
            // RetireResources 阶段反调 `ContributorRetireResources()` 退休本世界的 GPU 依赖，
            // 而不是依赖析构顺序（§4.4：依赖树显式销毁，不靠 C++ 析构兜底）。
            if (device && !close_contributor_registered_)
            {
                device->RegisterCloseContributor(this);
                close_contributor_registered_ = true;
            }

            return true;
        }

        WorldRenderSyncHandoff ECSContext::SynchronizeRenderHandoff() const
        {
            if (close_phase != EcsClosePhase::Running)
                return {};

            ++render_sync_sequence_;
            if (render_sync_sequence_ == 0u)
                ++render_sync_sequence_;

            return WorldRenderSyncHandoff(render_sync_sequence_,
                                          &spatial_state,
                                          &render_data,
                                          &render_runner);
        }

        std::shared_ptr<CameraSystem> ECSContext::EnsureCameraSystem()
        {
            auto camera_system = GetSystem<CameraSystem>();
            if (!camera_system)
            {
                camera_system = RegisterSystem<CameraSystem>(this);
            }

            if (!camera_system)
                return nullptr;

            if (active)
            {
                camera_system->Initialize();
            }

            return camera_system;
        }

        ::hgl::render::vulkan::DeviceCloseReport ECSContext::Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy)
        {
            using ::hgl::render::vulkan::DeviceCloseReport;
            using ::hgl::render::vulkan::DeviceCloseStage;
            using ::hgl::render::vulkan::DeviceCloseStatus;
            using ::hgl::render::vulkan::DeviceRetireVerdict;

            // 终态后重复调用直接回放缓存报告（幂等，宿主可任意次重试）
            if (IsClosed())
                return close_report_;

            // 重入保护：系统/组件回调里再调 Shutdown 时不得递归拆树。
            // 旧实现靠 `shutdown_in_progress` 静默 return，调用方无从得知「什么都没销毁」；
            // 现在给出一份可诊断的 Blocked 报告（不缓存，因为它不是本次关闭的终态）。
            if (in_close_ || !CanMutateEntities())
            {
                ::hgl::render::vulkan::DeviceCloseReport reentrant;
                reentrant.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                reentrant.stage = close_report_.stage;
                reentrant.reason = in_close_
                    ? "Close() re-entered before the outer call finished"
                    : "entity lifecycle callback in progress: close deferred";
                return reentrant;
            }

            const bool first_attempt = (close_phase != EcsClosePhase::Stopping);

            in_close_ = true;

            ::hgl::render::vulkan::DeviceCloseReport report;
            report.status = ::hgl::render::vulkan::DeviceCloseStatus::Closed;

            // 终态出口：落阶段状态、注销贡献者、缓存报告。
            auto finish = [this, &report]() -> ::hgl::render::vulkan::DeviceCloseReport
            {
                close_phase = EcsClosePhase::Closed;
                close_entry_active_recorded_ = false;
                if (close_contributor_registered_)
                {
                    if (auto *dev = Environment().GetGPUDevice())
                        dev->UnregisterCloseContributor(this);
                    close_contributor_registered_ = false;
                }
                if (close_dependency_context_)
                {
                    close_dependency_context_->UnregisterCloseDependent(this);
                    close_dependency_context_ = nullptr;
                }

                // rh11-multiworld-close：终态之后世界不再借用宿主对象。
                // 宿主 DestroyDependents 阶段与贡献者兜底路径都可能先销毁 RenderContext /
                // GraphicsContext，而四个借用指针是裸指针；世界析构路径
                //（~WorldRenderData → WorldRenderData::Clear）仍会取提交凭据序号，
                // 悬垂 render_target 实测 AV @ 0xFEEEFEEE。
                // 置空即 fail-closed：GetGraphicsSubmitSerial 返回 0，行表走
                //「无凭据 ⇒ 永久 pin，关闭期静默收敛」的既有口径，不伪造凭据。
                render_environment.SetRenderTarget(nullptr);
                render_environment.SetRenderContext(nullptr);
                render_environment.SetGraphicsContext(nullptr);
                render_environment.SetGPUDevice(nullptr);

                close_report_ = report;
                in_close_ = false;
                return close_report_;
            };

            // ── 阶段 StopAdmissions：世界进入 Stopping。ECS 层没有独立资产准入，
            // 新建实体由 `IsShutdownInProgress()` 在 `ECSCoreContext::CreateEntity` 拒绝，
            // 语义与旧的 `shutdown_in_progress` 逐字一致（终态后重新放行也保持一致）。
            report.stage = ::hgl::render::vulkan::DeviceCloseStage::StopAdmissions;
            close_phase = EcsClosePhase::Stopping;

            // ── 阶段 StopProducers：停掉本世界的生产源（调试视图 + 心跳）。
            report.stage = ::hgl::render::vulkan::DeviceCloseStage::StopProducers;

#if ULRE_ENABLE_DEBUG_VIEW
            DebugViewController::Reset(this);
#endif

            // `active=false` 之后 `Tick()` 立即停摆。分支判定用「进入关闭前」的快照：
            // Blocked 重试时 `active` 已是 false，若据此选路会误走 inactive 的 CPU 直清
            // 路径，等于绕过 Blocked。修2.5：设备驱动关闭时快照已由
            // `ContributorStopProducers()` 先定档，这里不得用置假后的 `active` 覆盖。
            if (first_attempt)
                RecordCloseEntryActive();
            const bool was_active = close_was_active_;
            active = false;

            // ── 阶段 Quiesce（只取证据，不私自静默）：这是缺陷 N1 的 ECS 侧修复点。
            // 原先此处是一句裸 `device->WaitIdle()`：无界、无报告，且把 §3.1 规定的
            // 「全设备唯一静默点」复制到了设备之外。现在只在「证据未齐 + 设备仍在收活」
            // 时借设备的有界阶段补证据；设备若已在自身关闭序列中，静默点属于设备阶段，
            // 本类不越权驱动，等设备的 RetireResources 反调即可（届时 IsQuiesceProven 已真）。
            report.stage = ::hgl::render::vulkan::DeviceCloseStage::Quiesce;
            bool retire_open = true;

            if (auto *device = Environment().GetGPUDevice())
            {
                ::hgl::render::vulkan::DeviceRetireVerdict verdict = device->SampleRetireVerdict();

                if (!verdict.device_lost
                    && !device->IsQuiesceProven() && device->AreAdmissionsOpen())
                {
                    // 设备仍开放提交：独立上下文**不得**替设备决定静默点。即使关闭
                    // 贡献者表里只有本世界，也不能证明没有未登记的队列提交者；自行
                    // ResolveRecorded→DrainSubmitted→Quiesce 只能得到「某一刻没有在飞
                    // 工作」的点证据，挡不住下一刻的新提交，因此在退休任何资源之前
                    // fail-closed（可重试 Blocked）。
                    //
                    // 收敛路径由所有者负责：宿主/设备所有者先关闭设备提交准入并建立
                    // 静默（`AppFramework::Close` 或 `::hgl::render::vulkan::Device::Close`），设备随后在
                    // RetireResources 阶段反调 `ContributorRetireResources`，本世界届时
                    // 正常退休；直接关闭本世界则须等设备关闭开始之后再重试。
                    report.status   = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                    report.blockage = verdict.blockage;
                    report.reason   = "device still admits submissions: standalone context close "
                                      "cannot prove GPU quiesce; close the device through its host first";

                    close_report_ = report;
                    in_close_     = false;

                    MLogWarningF(ECSCore,"ECSContext::Close：设备仍开放提交，拒绝进入 GPU 退休（可重试）：{}",
                                report.reason.c_str());
                    return close_report_;
                }

                // 与 GraphicsContext 同口径：无阻塞证据不等于已证明 GPU 静默。
                // 管线/帧缓存是 GPU 依赖对象，必须在真实静默（或明确按设备丢失
                // 策略终结）之后才销毁。
                const bool quiesce_proven = device->IsQuiesceProven();

                retire_open = (verdict.device_lost && policy.finalize_on_device_lost) ||
                              (!verdict.device_lost && quiesce_proven);

                if (!retire_open && !verdict.device_lost && !quiesce_proven &&
                    !device->AreAdmissionsOpen())
                    report.reason = "device close already in progress: quiesce not proven; "
                                    "ECS retirement must wait for the device sequence";
                else if (!retire_open && report.reason.IsEmpty())
                    report.reason = "GPU retire not proven: device quiesce has not been established";

                report.status = retire_open ? verdict.status : ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                report.device_lost = verdict.device_lost;
                report.blockage = verdict.blockage;
                report.reason = retire_open ? verdict.reason : report.reason;
            }

            if (!retire_open)
            {
                // 证据不足：连管线与帧缓存都不销毁，整棵树保活，宿主推进帧后可重试。
                if (report.reason.IsEmpty())
                    report.reason = "GPU retire not proven";
                close_report_ = report;
                in_close_ = false;
                MLogWarningF(ECSCore,"ECSContext::Close：退休证据不足，未销毁任何对象（可重试）：{}",
                            report.ToString().c_str());
                return close_report_;
            }

            // Release support pipelines early while graphics managers are still valid.
            // AppFramework destroys GraphicsContext before deleting ECSContext, so
            // deferring this to ECSContext destructor can access dangling pointers.
            // Text/Primitive specific support-pipeline members removed; all pipelines live in render_pipelines.

            // Release all registered render pipelines
            // ── 阶段 RetireResources：证据已足，以下都是 GPU 依赖对象的销毁 ──
            report.stage = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
            // Systems may cache state (Impostor billboard batches, model batch
            // state) that dereferences pipelines. Release those before the
            // pipeline registry destroys the pipelines themselves.
            ReleaseVulkanPipelineDependents(system_registry);
            render_pipeline_registry.Clear();

            // The close proof covers world-owned retirement: run all retained work
            // before entities/systems/resources are torn down. Blocked closes never
            // reach here, so unresolved evidence stays owned and retryable.
            GetRetirementQueue().ForceDrain();

            // Release render-frame items first  (only clears renderItems, keeps materialBatches for reuse)
            render_runner.ClearFrameCache();

            if (!was_active)
            {
                // Even when inactive, clear entities/components now so component OnDetach
                // does not run later during member destruction after maps are already destroyed.
                ClearEntities();

                system_registry.ClearRegistrations();
                ClearComponentPools();
                geometry_bindings.Clear();
                system_registry.ClearElementIndex();
                system_registry.ClearDependencies();
                system_registry.ResetComponentDrivenGroups();
                spatial_state.Clear();

                LogDebugF("[ECSContext] Shutdown(inactive) - releasing material batches");
                render_runner.ClearMaterialBatches();

                if (!render_data.Clear())
                {
                    report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                    report.reason = "model template retirement incomplete";
                    close_report_ = report;
                    in_close_ = false;
                    return close_report_;
                }
                render_runner.Shutdown();

                report.stage = ::hgl::render::vulkan::DeviceCloseStage::DestroyDependents;
                report.reason.Clear();
                return finish();
            }

            // 先标记 inactive，避免系统/组件在 Shutdown 过程中触发重入时再走完整清理路径
            active = false;

            // 顺序不变量（与下面的非活跃分支一致）：**实体先于系统销毁**。
            // 组件的 OnDetach 会回调它所属的系统（例如 RigidBodyComponent::OnDetach →
            // JoltPhysicsSystem::DestroyBody），系统若先析构，回调就读到已释放的
            // `unique_ptr<JPH::PhysicsSystem>`（实测 AV @ 0xFEEEFEEE）。
            // 旧顺序把 ShutdownSystems 提前，本意只是让它早于 materialBatches，
            // 但连带早于实体，违反了这条依赖方向。
            ClearEntities();

            // 实体已全部拆除后再销毁系统（仍早于 materialBatches，保持原意图）。
            system_registry.ShutdownSystems();

            ClearComponentPools();
            geometry_bindings.Clear();
            system_registry.ResetComponentDrivenGroups();
            spatial_state.Clear();

            // Finally, clear materialBatches after all systems/entities are destroyed
            LogDebugF("[ECSContext] Shutdown - releasing material batches");
            render_runner.ClearMaterialBatches();
            LogDebugF("[ECSContext] Shutdown - material batches cleared");

            if (!render_data.Clear())
            {
                report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                report.reason = "model template retirement incomplete";
                close_report_ = report;
                in_close_ = false;
                return close_report_;
            }
            render_runner.Shutdown();

            // 相机槽拥有者的安全网由 **弱引用** 提供：`CameraSlotGuard` 只持
            // `weak_ptr<CameraInfoStorage>`，世界先销毁时 lock() 失败 ⇒ 析构自动 no-op，不需要在这里
            // 逐个 Detach（世界可能从未 Initialize，Shutdown 会走早退分支 —— 那正是悬垂指针的来源）。
            // 槽本身也不需要逐个归还：`camera_info_storage->Reset()` 会把槽账目整表清空。

            // Env 随世界（C2）：**本世界创建/拥有的** profile 在这里归还（内置 default 永不归还）。
            // 释放顺序在世界地址表之前——表里还留着它的地址，但表随后即销毁。
            render_environment.ReleaseOwnedEnvProfile();

            // 世界地址表释放（::hgl::render::vulkan::StructView 非拥有 ⇒ buffer 走 BufferManager 归还）
            if (auto *gc = Environment().GetGraphicsContext())
            {
                if (auto *bm = gc->GetBufferManager())
                {
                    gpu_resources.Release(bm);
                }
            }
            else
            {
                gpu_resources.Release(nullptr);
            }

            report.stage = ::hgl::render::vulkan::DeviceCloseStage::DestroyDependents;
            report.reason.Clear();
            const ::hgl::render::vulkan::DeviceCloseReport done = finish();
            MLogInfoF(ECSCore,"ECSContext::Close：完成 status={} retn={}（{}）",
                     static_cast<int>(done.status),
                     done.blockage.outstanding_leases, done.ToString().c_str());
            return done;
        }

        void ECSContext::Shutdown()
        {
            const ::hgl::render::vulkan::DeviceCloseReport report = Close();
            if (!report.IsTerminalSuccess())
            {
                // void 适配层：外部调用点（AppFramework / OffscreenWorld / 析构 / 系统回调）
                // 签名不变，但 Blocked 必须留在日志里 —— 那是「资源被有意保活」的事实，
                // 不是失败静默（O1 = leak_and_report）。
                MLogErrorF(ECSCore,"ECSContext::Shutdown：关闭未达终态，资源已保留：{}",
                          report.ToString().c_str());
            }
            else
            {
                // 终态关闭：实体树已拆，本世界的持有者不复存在 ⇒ 摘除引用快照登记。
                // 未达终态时刻意保留登记：实体还在，快照仍是事实。
                RetireEntityReferenceSnapshot();
            }
        }

        bool ECSContext::ContributorStopProducers(AnsiString &io_reason)
        {
            // 证据型桩（口径与 R2-C 的 N3 一致）：本世界的生产源是系统心跳，没有独立的
            // 异步线程池可供证明；这里落下 `active=false` 让心跳停摆，但不谎称「全部生产者
            // 已证明停止」—— 那句话由设备侧 StopProducers 阶段的贡献者清单承担。
            (void)io_reason;
            // 必须在置假之前定档（修2.5）：这一步先于 `Close()` 发生时，
            // 后面那次 `Close()` 仍要走「曾激活」的完整拆树路径。
            RecordCloseEntryActive();
            active = false;
            return true;
        }

        bool ECSContext::ContributorRetireResources(AnsiString &io_reason)
        {
            // 设备越过唯一静默点后反调：此时 `Close()` 不再借阶段（`AreAdmissionsOpen()` 已假），
            // 直接退休本世界的 GPU 依赖。未达终态必须回报 false，让设备保活整棵树并写进关闭报告。
            const ::hgl::render::vulkan::DeviceCloseReport report = Close();
            if (!report.IsTerminalSuccess())
            {
                io_reason = AnsiString("ECSContext close not terminal: ") + report.reason;
                return false;
            }

            return true;
        }

        void ECSContext::Tick(float deltaTime)
        {
            if (!active)
                return;

            system_registry.SortDomain(kDefaultSystemDomain);

            // Update non-render systems
            for (auto& entry : system_registry.DomainOrder(kDefaultSystemDomain))
            {
                if (entry.system)
                    RunSystemUpdate(entry.system.get(), deltaTime);
            }

            // 原每帧全实体 × 全组件的 OnUpdate 虚分发已删除——其唯一有效实现
            // （fixed_pixel 等像素缩放）由 gizmo 的
            // TransformGizmoSystem 在 TickPostCamera 相位经
            // SetFixedPixelSizingContextAndApply 即时重算（本就是主通道）。
            // 逻辑更新归 tick 系统，不归组件。

            if (auto input_system = GetSystem<InputSystem>())
            {
                input_system->EndFrame();
            }

            // World-level retirement converges even when no camera or Build runs.
            for (uint32_t retired = 0; retired < 64u && GetRetirementQueue().Pump(); ++retired) {}

            // 帧边界重读实体级句柄持有者（rh8-dangling-audit）：与账本的帧边界重读同口径，
            // 保证审计读到的是「本帧结束时谁还握着什么」，不是上一帧的残影。
            PublishEntityReferenceSnapshot();
        }

        void ECSContext::SetFrameIndex(const uint32_t index)
        {
            render_runner.SetFrameIndex(index);

            // 世界私有直推：只推进本世界 TransformSystem 的 L2W ring 帧索引
            // （旧静态广播会触达所有世界的 buffer，且静态表析构不摘除留悬空）
            auto ts = GetSystem<TransformSystem>();
            if (ts)
                if (auto *tb = ts->GetTransformBuffer())
                    tb->SetFrameIndex(index);

            // 帧槽变了 ⇒ 本世界的地址表换到本槽（表内各列随世界，
            // 每个 pass 各写自己的槽，不与在途帧/其它世界互踩）。
            SyncGPUResourceAddresses();
        }

        uint32_t ECSContext::GetActiveCameraRow() const
        {
            // 槽号非法（本帧尚未解析出相机认领的槽 / 槽耗尽）⇒ 退回 **0 号槽**（默认相机 / 常驻 fallback）：
            // 着色器拿到的永远是一个合法行，而不是按 INVALID_SLOT 算出的越界行（会读到别的世界的存储）。
            const uint32_t slot = CameraInfoStorage::IsValidSlot(render_runner.PassScope().GetCameraSlot())
                                    ? render_runner.PassScope().GetCameraSlot()
                                    : CameraInfoStorage::kDefaultCameraSlot;

            // 行号 = 相机槽 × 帧槽总数 + 帧槽（世界内算术，见 CameraInfoStorage::CameraRow）
            return CameraInfoStorage::CameraRow(slot, render_runner.GetFrameIndex());
        }

        const ::hgl::graph::CameraInfo* ECSContext::GetActiveCameraInfo()
        {
            auto camera_system = GetSystem<CameraSystem>();
            return camera_system ? camera_system->GetActiveCameraInfo() : nullptr;
        }

        const ::hgl::graph::CameraInfo* ECSContext::ResolveActiveCameraInfo() const
        {
            // §3-⑥：纯读转发（不认领、不造 fallback）
            auto camera_system = GetSystem<CameraSystem>();
            return camera_system ? camera_system->ResolveActiveCameraInfo() : nullptr;
        }

        // ==== 相机（世界级资源：16 槽 × 帧槽，0 号槽恒为本世界默认相机）====
        // 「相机属于哪个世界 / 哪个槽」的唯一真源 = camera_info_storage 的槽账目（槽 → 宿主弱引用）。

        namespace
        {
            // 世界级「实体 → 组件」访问器的**核心**：调用方手里已有实体（`Entity*`）时走这里，
            // 不再做 `GetEntity(EntityID)` 那次多余往返 —— `EntityID` 版只负责解析一次后转调。
            // 两种句柄是**不同的句柄，不是兼容层**：ID 版给只持有 ID 的引擎内部代码，
            // 指针版给持有实体的作者/系统代码。
            template<typename T>
            inline T *ComponentOfEntity(Entity *entity)
            {
                return entity ? entity->GetComponent<T>() : nullptr;
            }

            template<typename T>
            inline const T *ComponentOfEntity(const Entity *entity)
            {
                return entity ? entity->GetComponent<T>() : nullptr;
            }

            template<typename T, typename... Args>
            inline T *GetOrAddComponentOfEntity(Entity *entity, Args&&... args)
            {
                if (!entity)
                    return nullptr;

                T *component = entity->GetComponent<T>();

                if (!component)
                    component = entity->AddComponent<T>(std::forward<Args>(args)...);

                return component;
            }
        }

        // 实体 → 相机（世界级读取口；与 GetMaterialData / GetGeometryData 同族）。
        // 相机是**世界级资源**（槽账目在 camera_info_storage），实体只是宿主：
        // 示例/系统取相机一律走这里。
        //
        // §3-②（2026-10-11）：这四个口与 `GetOrCreateCamera` **不再**经 `ComponentOfEntity<T>` /
        // `GetOrAddComponentOfEntity<T>`（那两者内部用 `Entity::GetComponent<T>` / `AddComponent<T>`，
        // 而这两个模板已对 `CameraComponent` **编译期禁死**）—— 改走同一套"行号 → 池行"路径
        // （`Entity::GetComponentRow` + `ECSContext::GetComponentByRow`），语义逐字一致。
        const CameraComponent* ECSContext::GetCameraByEntity(const EntityID owner) const
        {
            const Entity *entity = GetEntity(owner);

            return entity ? GetComponentByRow<CameraComponent>(
                                entity->GetComponentRow(ComponentTypeOf<CameraComponent>::value))
                          : nullptr;
        }

        CameraComponent* ECSContext::GetCameraByEntity(const EntityID owner)
        {
            Entity *entity = GetEntity(owner);

            return entity ? GetComponentByRow<CameraComponent>(
                                entity->GetComponentRow(ComponentTypeOf<CameraComponent>::value))
                          : nullptr;
        }

        const CameraComponent* ECSContext::GetCameraByEntity(const Entity *owner) const
        {
            return owner ? GetComponentByRow<CameraComponent>(
                               owner->GetComponentRow(ComponentTypeOf<CameraComponent>::value))
                         : nullptr;
        }

        CameraComponent* ECSContext::GetCameraByEntity(Entity *owner)
        {
            return owner ? GetComponentByRow<CameraComponent>(
                               owner->GetComponentRow(ComponentTypeOf<CameraComponent>::value))
                         : nullptr;
        }

        CameraComponent* ECSContext::GetOrCreateCamera(const EntityID owner, const AnsiString& name)
        {
            return GetOrCreateCamera(GetEntity(owner), name);
        }

        CameraComponent* ECSContext::GetOrCreateCamera(Entity *owner, const AnsiString& name)
        {
            // §3-②（2026-10-11）：相机**唯一创建入口** —— 不再经 `Entity::AddComponent<CameraComponent>`
            // （已编译期禁死），改走世界侧的 `CreateComponent<CameraComponent>`（同一挂载路径）。
            if (!owner)
                return nullptr;

            if (CameraComponent *existing = GetCameraByEntity(owner))
                return existing;

            return CreateComponent<CameraComponent>(owner, name);
        }

        // ── T2-c：组件行 → 系统组计数（组归属是**类型属性**，取自类型表）──
        void ECSContext::OnComponentRowAdded(const ComponentType type)
        {
            // P1：组件挂载改变「实体具备哪些能力」⇒ 主帧图元的候选集合可能变化。
            // 必须放在下面的早退**之前**：`SystemGroupID::None` 的组件同样可能被
            // 图元侧读到（如 GPUModelRefComponent 只做数据不建系统组）。
            MarkTopologyChanged(TopologyChange::EntityStructure);

            const SystemGroupID group = GetComponentGroup(type);

            if (group == SystemGroupID::None)
                return;

            const SystemGroupKey group_key = ToSystemGroupKey(group);
            system_registry.AddGroupActivity(group_key);

            EnsureSystemGroupSystems(this, group, Environment().GetRenderTarget());
            SetSystemGroupEnabled(group_key, true);
        }

        void ECSContext::OnComponentRowRemoved(const ComponentType type)
        {
            // P1：同 `OnComponentRowAdded`，早退之前记账（卸载同样改变候选集合）。
            MarkTopologyChanged(TopologyChange::EntityStructure);

            const SystemGroupID group = GetComponentGroup(type);

            if (group == SystemGroupID::None)
                return;

            const SystemGroupKey group_key = ToSystemGroupKey(group);
            if (system_registry.RemoveGroupActivity(group_key))
                SetSystemGroupEnabled(group_key, false);
        }

        void ECSContext::OnEntityDestroying(const EntityID id)
        {
            spatial_state.OnEntityDestroy(id);
        }

        void ECSContext::OnEntityCleanup(const EntityID id)
        {
            render_data.DestroyEntityData(id);
        }

        void ECSContext::OnEntityDestroyed(const EntityID id)
        {
            entity_render_state.DeactivateEntityRow(id);
            MarkTopologyChanged(TopologyChange::EntityStructure);
        }

        void ECSContext::OnEntityRowsChanged(const Entity *entity, ComponentType)
        {
            entity_render_state.EntityGPU().Refresh(entity);
            entity_render_state.EntityGPU().VerifyAfterWrite(entity, "ECSContext::OnEntityRowsChanged");
        }

        void ECSContext::OnSceneStructureDirty()
        {
            render_runner.MarkSceneStructureDirty();
        }

        void ECSContext::OnTransformRegistered(TransformID id, bool isMovable)
        {
            // 有变换出现即自动装上 TransformSystem（避免样例手动注册）
            auto transform_system = GetSystem<TransformSystem>();
            if (!transform_system)
                transform_system = RegisterSystem<TransformSystem>();

            if (transform_system)
            {
                transform_system->SetWorld(this);
                transform_system->SetEnabled(true);
            }

        }

        void ECSContext::OnEntityVisibilityChanged(EntityID id, bool visible)
        {
            entity_render_state.EntityGPU().SetVisible(id, visible);
            if (Entity *entity = GetEntity(id))
                entity_render_state.EntityGPU().VerifyAfterWrite(entity, "ECSContext::OnEntityVisibilityChanged");
            MarkDynamicFactChanged(DynamicFactChange::Visibility);
            spatial_state.BumpStaticSceneRevision();
        }

        void ECSContext::OnEntityMainPassVisibilityChanged(EntityID /*id*/, bool /*suppressed*/)
        {
            MarkDynamicFactChanged(DynamicFactChange::Visibility);
            spatial_state.BumpStaticSceneRevision();
        }

        void ECSContext::OnTransformMembershipChanged(TransformID)
        {
            MarkTopologyChanged(TopologyChange::EntityStructure);
        }

        void ECSContext::OnTransformChanged(TransformID, uint32_t change_mask)
        {
            if (change_mask & ToChangeMask(TransformChange::Parent))
                MarkDynamicFactChanged(DynamicFactChange::Visibility);
            if (change_mask & ToChangeMask(TransformChange::Mobility))
                MarkTopologyChanged(TopologyChange::EntityStructure);
        }

        GeometryData* ECSContext::GetGeometryData(EntityID owner)
        {
            return ComponentOfEntity<GeometryData>(GetEntity(owner));
        }

        const GeometryData* ECSContext::GetGeometryData(EntityID owner) const
        {
            return ComponentOfEntity<GeometryData>(GetEntity(owner));
        }

        GeometryData* ECSContext::GetGeometryData(Entity *owner)
        {
            return ComponentOfEntity<GeometryData>(owner);
        }

        const GeometryData* ECSContext::GetGeometryData(const Entity *owner) const
        {
            return ComponentOfEntity<GeometryData>(owner);
        }

        GeometryData* ECSContext::GetOrCreateGeometryData(EntityID owner)
        {
            return GetOrAddComponentOfEntity<GeometryData>(GetEntity(owner));
        }

        GeometryData* ECSContext::GetOrCreateGeometryData(Entity *owner)
        {
            return GetOrAddComponentOfEntity<GeometryData>(owner);
        }


    }//namespace ecs
}//namespace hgl

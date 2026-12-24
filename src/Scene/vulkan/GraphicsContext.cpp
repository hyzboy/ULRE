#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/SamplerPresetMaterializer.h>
#include <stdlib.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/scene/module/GraphModuleManager.h>
#include <hgl/scene/module/RenderPassManager.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/module/RenderTargetManager.h>
#include <hgl/scene/module/ShaderProgramManager.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/SamplerManager.h>
#include <hgl/scene/font/FontSource.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/module/SSBOBufferRegistry.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/module/EnvironmentManager.h>
#include <hgl/scene/module/SwapchainModule.h>
#include <hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include <hgl/render/vulkan/VKBindlessTextureManager.h>
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/asset/LoadedFileManager.h>
#include <hgl/asset/AssetReadService.h>
#include <hgl/asset/AssetCPUTaskPool.h>
#include <hgl/thread/ShutdownMode.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/scene/vulkan/assets/MaterialAsyncLoadLane.h>
#include <hgl/asset/AssetIndex.h>
#include <hgl/asset/AssetSource.h>
#include <hgl/io/InputStream.h>
#include <hgl/mtl/MaterialRecipeInherit.h>
#include <hgl/mtl/SamplerPreset.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>
#include <hgl/type/StdString.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::scene
{
    namespace
    {
        /// 延迟取纹理管理器的 thunk：解析器只依赖这枚函数指针，不反向依赖本类。
        TextureManager *GetTextureManagerThunk(void *owner)
        {
            return static_cast<GraphicsContext *>(owner)->GetTextureManager();
        }

        /// 进程内唯一的图形上下文序号。`ResourceDomainDesc::Device` 要求 context_id 非零，
        /// 而本上下文没有别的稳定 ID 来源；同设备多上下文必须落在不同域里。
        hgl::atom_uint64 next_graphics_context_id{1};
    }

    GraphicsContext::GraphicsContext(::hgl::render::vulkan::Device *dev)
        : device(dev),
          buffer_retire_ring_(buffer_slots_, buffer_retirement_, false)
    {
        material_recipe_resolver_.Bind(&material_recipe_registry_,
                                       &GetTextureManagerThunk, this);
    }

    GraphicsContext::~GraphicsContext()
    {
        Shutdown();
        if (!IsClosed())
        {
            MLogFatalF(SceneRender,"GraphicsContext: destruction after unsuccessful close: {}",
                      close_report_.ToString().c_str());
            ::abort();
        }
    }

    bool GraphicsContext::RegisterCloseDependent(::hgl::render::vulkan::IDeviceCloseContributor *dependent)
    {
        if (!dependent || shutdown_started_ || IsClosed())
            return false;
        if (close_dependents_.Contains(dependent))
            return true;
        return close_dependents_.Add(dependent) >= 0;
    }

    void GraphicsContext::UnregisterCloseDependent(::hgl::render::vulkan::IDeviceCloseContributor *dependent)
    {
        close_dependents_.Remove(dependent);
    }

    // 全局地址表基址（pc_root 的根入口 addr_global_addresses 的取址来源）。
    // 定义放这里而不是头里：头文件只有 GlobalSSBOBufferRegistry 的前置声明。
    uint64_t GraphicsContext::GetGlobalAddressesAddress() const
    {
        return global_ssbo_registry ? global_ssbo_registry->GetGlobalAddressesAddress() : 0;
    }

    uint32 GraphicsContext::PumpBufferRetirement()
    {
        // 预言机只在本次调用期间存在，按**设备提交跟踪器**判定：环以凭据自带的
        // queue_instance 为键登记，所以渲染目标 / 读回 / 上传 / 调用方自建队列发出的
        // 凭据都能被证明。此前只登记 TextureManager 的两条上传队列，而
        // DispatchCredentialRetires 受理的是渲染目标队列的凭据 ⇒ 那些记录永远
        // Unknown，既不释放也不报错（静默泄漏）。只持设备级 tracker，不持 wrapper
        // 裸指针 ⇒ 没有「登记期间来源必须活」的约束。环不在册仍一律 Unknown。
        ::hgl::render::vulkan::TrackerCompletionOracle oracle(device ? device->GetSubmissionTracker() : nullptr);

        // 无凭据泵：生命周期簿只接受「设备级静默已证明」作为免凭据依据。
        if (buffer_manager)
            return buffer_manager->PumpBufferRetirement(nullptr, &oracle);

        const int released = buffer_retire_ring_.Pump(&oracle);
        return released > 0 ? static_cast<uint32>(released) : 0;
    }

    uint32 GraphicsContext::PumpBufferRetirement(const ::hgl::render::vulkan::GpuSubmissionToken &token)
    {
        ::hgl::render::vulkan::TrackerCompletionOracle oracle(device ? device->GetSubmissionTracker() : nullptr);

        if (buffer_manager)
            return buffer_manager->PumpBufferRetirement(&token, &oracle);

        return 0;
    }

    uint32 GraphicsContext::PumpAssetRetirement()
    {
        // 与 PumpBufferRetirement 同规格：栈上装配、按设备提交跟踪器判定全部在册环，
        // 不持任何 Queue* ⇒ 上传队列先亡也不会解引用野指针。
        ::hgl::render::vulkan::TrackerCompletionOracle oracle(device ? device->GetSubmissionTracker() : nullptr);

        int released = 0;

        // 图元域的延迟条目收割与单条退休推进（c43d）：条目销毁必须由管理侧在
        // 帧边界执行，业务层的份额归还栈里只提交请求。
        released += static_cast<int>(primitive_asset_registry_.PumpRetirement());

        if (tex_manager)
            released += tex_manager->PumpTextureRetirement(&oracle);

        if (material_manager)
        {
            released += material_manager->PumpShaderProgramRetirement(&oracle);
            released += material_manager->PumpComputePipelineRetirement(&oracle);
        }

        if (rp_manager)
            released += rp_manager->PumpPipelineRetirements(&oracle);

        // RT-2：已受理的退休请求在帧边界推进 —— 目标自己的提交凭据到位后回收，
        // 不再用同步 WaitIdle 打断整个设备。
        if (rt_manager)
            released += rt_manager->PumpRenderTargetRetirement(&oracle);

        // sc-proof：共享子区间台账按用途证据独立泵动（不依赖任何世界/相机/绘制）。
        // 世界销毁只归还强句柄；条目在这里收敛，隔离条目计数上报、永不回收。
        shared_range_proof_.Collect();

        // sc-lease：台账 Collect 之后回收已收敛区间（含句柄被直接丢弃的对账回收）；
        // 隔离区永不复用。跨世界回收泵归本上下文：世界缓存只持受管强引用，不自行归还空间。
        released += static_cast<int>(shared_range_leases_.ReclaimConverged());

        return released > 0 ? static_cast<uint32>(released) : 0;
    }

    uint32 GraphicsContext::DispatchCredentialRetires(const ::hgl::render::vulkan::GpuSubmissionToken &token)
    {
        // 无效凭据 ⇒ 一条都不派发，请求原样留到下一次真实提交之后（fail-closed）。
        if (!token.IsValid())
            return 0;

        uint32 accepted = 0;

        // 材质数据块行没有逐资产的凭据入口：它按整表退休（Clear），因此需要一个
        // 「最近一次成功提交」基准。把本帧凭据序号交给表，Clear 时据此换算有界阈值；
        // 没有凭据时表保持 0，换算给 UINT64_MAX（与未接线时同行为，fail-closed）。
        material_data_block_registry_.NoteSubmitSerial(token.submit_serial);

        if (buffer_manager)
        {
            const ValueArray<BufferHandle> &ibo = credential_retire_book_.IBORequests();

            for (int i = ibo.GetCount() - 1; i >= 0; --i)
            {
                const BufferRetireRing::RetireResult result =
                    buffer_manager->RetireIBO(ibo[i], token, "credential-book-ibo");

                // RejectedStale：身份已由别处失效，再留在簿里就是永久残留。
                if (result == BufferRetireRing::RetireResult::RejectedStale)
                {
                    credential_retire_book_.RemoveIBOAt(i);
                    continue;
                }

                // RetirementAccepted：生命周期簿已接管意图，簿里的条目不再是一次
                // 待派发的请求。移除它不代表已销毁，只代表责任已有唯一承接者。
                if (result == BufferRetireRing::RetireResult::Retired ||
                    result == BufferRetireRing::RetireResult::RetiredPendingUses ||
                    result == BufferRetireRing::RetireResult::RetirementAccepted)
                {
                    credential_retire_book_.RemoveIBOAt(i);
                    ++accepted;
                }
            }

            const ValueArray<BufferHandle> &vab = credential_retire_book_.VertexAttribBufferRequests();

            for (int i = vab.GetCount() - 1; i >= 0; --i)
            {
                const BufferRetireRing::RetireResult result =
                    buffer_manager->RetireVertexAttribBuffer(vab[i], token, "credential-book-vab");

                if (result == BufferRetireRing::RetireResult::RejectedStale)
                {
                    credential_retire_book_.RemoveVertexAttribBufferAt(i);
                    continue;
                }

                if (result == BufferRetireRing::RetireResult::Retired ||
                    result == BufferRetireRing::RetireResult::RetiredPendingUses ||
                    result == BufferRetireRing::RetireResult::RetirementAccepted)
                {
                    credential_retire_book_.RemoveVertexAttribBufferAt(i);
                    ++accepted;
                }
            }

            const ValueArray<BufferHandle> &dev = credential_retire_book_.DeviceBufferRequests();

            for (int i = dev.GetCount() - 1; i >= 0; --i)
            {
                const BufferRetireRing::RetireResult result =
                    buffer_manager->RetireDeviceBuffer(dev[i], token, "credential-book-device-buffer");

                if (result == BufferRetireRing::RetireResult::RejectedStale)
                {
                    credential_retire_book_.RemoveDeviceBufferAt(i);
                    continue;
                }

                if (result == BufferRetireRing::RetireResult::Retired ||
                    result == BufferRetireRing::RetireResult::RetiredPendingUses ||
                    result == BufferRetireRing::RetireResult::RetirementAccepted)
                {
                    credential_retire_book_.RemoveDeviceBufferAt(i);
                    ++accepted;
                }
            }

            // 受理过的 Buffer 退休意图在本帧**真实提交**凭据下推进。此前只有关闭期
            // 会泵 Buffer 退休环，正常帧里已受理的意图永远等不到下一个事件。
            PumpBufferRetirement(token);
        }

        // compute / texture 的受理入口只返回 bool（被拒与已失效不可区分），
        // 因此先按句柄有效性摘掉必然无主的请求，其余被拒一律保留重试。
        if (material_manager)
        {
            const ValueArray<PipelineHandle> &cp = credential_retire_book_.ComputePipelineRequests();

            for (int i = cp.GetCount() - 1; i >= 0; --i)
            {
                if (!cp[i].IsValid())
                {
                    credential_retire_book_.RemoveComputePipelineAt(i);
                    continue;
                }

                if (material_manager->RetireComputePipeline(cp[i], token, "credential-book-compute"))
                {
                    credential_retire_book_.RemoveComputePipelineAt(i);
                    ++accepted;
                }
            }
        }

        if (tex_manager)
        {
            const ValueArray<TextureHandle> &tex = credential_retire_book_.TextureAssetRequests();

            for (int i = tex.GetCount() - 1; i >= 0; --i)
            {
                if (!tex[i].IsValid())
                {
                    credential_retire_book_.RemoveTextureAssetAt(i);
                    continue;
                }

                if (tex_manager->RetireTextureAsset(tex[i], token, "credential-book-texture"))
                {
                    credential_retire_book_.RemoveTextureAssetAt(i);
                    ++accepted;
                }
            }
        }

        // 几何域同样只返回 bool。注意受理≠已归还：受理后记录进 retiring 表，
        // 由 PumpGeometryRetirement 凭 oracle 的完成证明分帧走完 ①~④。
        {
            const ValueArray<GeometryHandle> &geo = credential_retire_book_.GeometryRequests();
            for (int i = geo.GetCount() - 1; i >= 0; --i)
            {
                if (!geo[i].IsValid())
                {
                    credential_retire_book_.RemoveGeometryAt(i);
                    continue;
                }

                if (geometry_asset_registry_.RetireGeometryAssetByCredential(
                        geo[i], token, "credential-book-geometry"))
                {
                    credential_retire_book_.RemoveGeometryAt(i);
                    ++accepted;
                }
            }
        }

        // 材质程序列（SP-1）：`Release` 在设备未证明静默时只 park 句柄，载荷仍在
        // 身份表里（零借用）。这里带真实提交凭据把它交给退役环，环按完成证明恰好
        // 销毁一次。不可用（材质管理器未就绪）⇒ 留在簿里下一帧重试。
        if (material_manager)
        {
            const ValueArray<ShaderProgramHandle> &program =
                credential_retire_book_.ShaderProgramRequests();

            for (int i = program.GetCount() - 1; i >= 0; --i)
            {
                if (!program[i].IsValid())
                {
                    credential_retire_book_.RemoveShaderProgramAt(i);
                    continue;
                }

                if (material_manager->RetireShaderProgramByHandle(
                        program[i], token, "credential-book-shader-program"))
                {
                    credential_retire_book_.RemoveShaderProgramAt(i);
                    ++accepted;
                }
            }
        }

        return accepted;
    }

    TextureManager *GraphicsContext::GetTextureManager()
    {
        if (tex_manager)
            return tex_manager;

        // R2-C：准入已关 ⇒ 不再兜底新建管理器（否则 `RetireResources` 之后还会
        // 凭空长出一棵带 Vk 资源的新树）。已关时返回现有指针（可能为 null）。
        if (!AreAdmissionsOpen())
            return fallback_tex_manager_;

        if (!fallback_tex_manager_)
            fallback_tex_manager_ = new TextureManager(this);
        return fallback_tex_manager_;
    }

    bool GraphicsContext::LoadMaterialRecipeFile(const OSString &path)
    {
        if (!material_recipe_registry_.LoadFile(path, GetTextureManager()))
            return false;

        // 显式批量/手工装载会改变「哪些请求可满足」——整表作废，让此前的
        // 失败标记与新注册名在下一次查找时重新裁决。
        material_recipe_resolver_.ClearCache();
        return true;
    }

    ::hgl::mtl::MaterialAsyncLoadLane *GraphicsContext::GetMaterialAsyncLoadLane()
    {
        if (!material_async_lane_)
        {
            ::hgl::mtl::MaterialAsyncLoadLane *created = new ::hgl::mtl::MaterialAsyncLoadLane();

            // 全局 CPU 池已就位 ⇒ 借用它，不再自建（线程数不再各池一份）。
            if (asset_cpu_pool_)
                created->AttachPool(asset_cpu_pool_);

            if (!created->EnsureStarted())
            {
                // 起不了线程不是致命错误：调用方会退回同步装载路径。
                delete created;
                return nullptr;
            }

            material_async_lane_ = created;

            // 文件投递走全局读盘底座（加载线程）；LFM 若尚未创建，稍后其
            // Start 处会再注入一次。
            material_async_lane_->AttachFileManager(loaded_file_manager_);

            // 车道只在「表里没有」时才投递：调用方常会先同步装一遍配方目录，
            // 没有去重就会把同一批配方在后台再解析一遍。
            material_async_lane_->SetDedupRegistries(&material_recipe_registry_,
                                                     &material_data_block_registry_);
        }

        return material_async_lane_;
    }

    int GraphicsContext::PumpMaterialAsyncLoadLane()
    {
        if (!material_async_lane_)
            return 0;

        return material_async_lane_->Pump(&material_recipe_registry_,
                                          &material_data_block_registry_,
                                          GetTextureManager());
    }

    bool GraphicsContext::IsMaterialAsyncLoadPending() const
    {
        return material_async_lane_ && !material_async_lane_->IsIdle();
    }

    bool GraphicsContext::LoadMaterialRecipeDirectory(
        const OSString &path,
        int *out_file_count,
        int *out_error_count)
    {
        if (!material_recipe_registry_.LoadDirectory(
                path, GetTextureManager(), out_file_count, out_error_count))
            return false;

        material_recipe_resolver_.ClearCache();
        return true;
    }

    const ::hgl::mtl::MaterialRecipe *GraphicsContext::FindMaterialRecipe(
        const char *name) const
    {
        return material_recipe_registry_.FindByName(name);
    }

    const ::hgl::mtl::MaterialRecipeAsset *GraphicsContext::FindMaterialRecipeAsset(
        const char *name) const
    {
        return material_recipe_registry_.FindAssetByName(name);
    }

    // 按需配方解析已抽到 MaterialRecipeResolver（本文件只保留绑定与转发）
    const ::hgl::mtl::MaterialRecipe *GraphicsContext::FindOrLoadMaterialRecipe(const char *name)
    {
        return material_recipe_resolver_.Resolve(name);
    }

    bool GraphicsContext::Initialize()
    {
        if (!device)
            return false;

        // Create module manager
        module_manager = new GraphModuleManager();
        if (!module_manager)
            return false;

        // Initialize all managers through module system
        rp_manager = module_manager->GetOrCreate<RenderPassManager>();
        if (!rp_manager)
            return false;

        tex_manager = module_manager->GetOrCreate<TextureManager>();
        if (!tex_manager)
            return false;

        // 无设备期用过的兜底 TextureManager 必须连同它名下的配方句柄一起退役：
        // `MaterialRecipe::textures[].asset` 是裸观察指针，句柄表随 fallback 销毁后
        // 这些指针即悬垂。清空注册器 + 清空查找缓存 ⇒ 下一次 lookup 会用真设备的
        // TextureManager 重新按需读一遍所需配方（默认目录之外按需手工加载的配方会被
        // 丢弃，这是从"无设备"进入"有设备"时唯一安全的取舍）。
        if (fallback_tex_manager_)
        {
            material_recipe_registry_.Clear();
            material_recipe_resolver_.ClearCache();
            SAFE_CLEAR(fallback_tex_manager_)
        }

        sampler_manager = module_manager->GetOrCreate<SamplerManager>();
        if (!sampler_manager)
            return false;

        material_manager = module_manager->GetOrCreate<ShaderProgramManager>();
        if (!material_manager)
            return false;

        buffer_manager = module_manager->GetOrCreate<BufferManager>();
        if (!buffer_manager)
            return false;

        // Buffer 句柄域：设备绑定（上下文序号 + 设备代）。表是本上下文的值成员，
        // 模块只拿到非拥有指针 —— 见 `buffer_slots_` 的寿命说明。
        {
            const ::hgl::render::vulkan::DeviceRuntimeState *attr = device->GetDevAttr();
            const uint64 device_generation = attr ? attr->device_generation : 0;
            const uint64 domain = GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::Device(ResourceKind::Buffer,
                                           next_graphics_context_id++,
                                           device_generation));

            if (domain == 0 || !buffer_slots_.BindDomain(domain))
                return false;

            if (device_generation == 0 || !buffer_slots_.BindDeviceGeneration(device_generation))
                return false;

            // 生命周期簿必须在任何缓冲发布前绑定：未绑定 ⇒ 创建 fail-closed。
            // 它需要依赖图（关闭票据 + 依赖普查）与同一个管理域。
            if (!buffer_lifecycle_.Bind(resource_dependency_graph_, domain))
                return false;

            buffer_manager->SetBufferSlots(&buffer_slots_);
            buffer_manager->SetBufferRetireRing(&buffer_retire_ring_);
            buffer_manager->SetBufferHolders(&buffer_holders_);

            // p6-share-contract：份额注册表的生产线程边界必须**可执行**，而不是靠
            // 「调用路径看起来都在渲染线程」的口头假设。
            //
            // 启用拥有者线程守卫后：
            //   · 拥有者线程（此刻初始化上下文的线程）照常发行/归还；
            //   · 异线程**析构**份额 ⇒ 走孤儿交接（只写交接邮箱，不碰槽表），
            //     由拥有者 DrainOrphans 收割，责任不丢；
            //   · 异线程**显式**归还 ⇒ 返回 WrongThread 并保留份额与预留，
            //     调用方可重试，绝不静默改表。
            // 两个方向都是 fail-closed，因此启用不会放宽任何安全性；若某条真实路径
            // 被拒绝，会以可诊断的方式暴露出来，而不是变成数据竞争。
            if (!buffer_holders_.EnableOwnerThreadGuard())
                MLogWarningF(SceneRender,"[GraphicsContext] 份额注册表拥有者线程守卫未能启用（重复初始化或线程不符），跨线程归还将无法区分");

            buffer_manager->SetBufferLifecycle(&buffer_lifecycle_);
            buffer_slots_ready_ = true;
        }

        // 凭据退休请求簿挂接（rh7-production-retire-wiring）：生产者只登记句柄，
        // 派发与泵都由本上下文在帧边界统一做。簿是值成员，模块只拿非拥有指针。
        buffer_manager->SetCredentialRetireBook(&credential_retire_book_);
        material_manager->SetCredentialRetireBook(&credential_retire_book_);
        tex_manager->SetCredentialRetireBook(&credential_retire_book_);
        // 几何域（rh7-open-geometry-gate）：注册表是值成员，挂簿同样只交非拥有指针。
        geometry_asset_registry_.SetCredentialRetireBook(&credential_retire_book_);

        // 纹理资产份额注册表（c24c-texture-shares）：与缓冲域同一手法 —— 注册表是
        // 值成员，模块只拿非拥有指针。最后一份归还时把该句柄重新泊入退休请求簿，
        // 因此「还有消费者在世 ⇒ 拒绝退休」不会让退休永远等不到下一次尝试。
        tex_manager->SetTextureHolders(&texture_holders_);

        // 材质数据块份额（c42）：同一手法，注册表只拿非拥有指针。最后一份归还时
        // 把该句柄重新泊入退休簿，因此「还有消费者在世 ⇒ 拒绝退休」不会让退休
        // 永远等不到下一次尝试。
        material_data_block_registry_.SetHolders(&material_data_holders_);

        resource_domain_manager = module_manager->GetOrCreate<SSBOBufferRegistry>();
        if (!resource_domain_manager)
            return false;

        // sc-proof：设备级共享子区间提交证明台账（值成员）。不拥有 VkBuffer，
        // 只登记逻辑身份与用途证据；世界缓存此后只拿强句柄。
        if (!shared_range_proof_.Init(device, ::hgl::render::vulkan::SharedRangeProofConfig{},
                                      AnsiString("SharedRangeProof")))
            return false;

        if (!managed_matrix_sources_.Init(this))
            return false;

        global_ssbo_registry = module_manager->GetOrCreate<GlobalSSBOBufferRegistry>();
        if (!global_ssbo_registry)
            return false;

        // GeometryManager 必须在 GlobalSSBOBufferRegistry 之后创建：GraphModuleManager
        // 按创建逆序释放，几何体析构时会向 MeshDrawParams 池归还行号，要求池仍存活。
        geometry_manager = module_manager->GetOrCreate<GeometryManager>();
        if (!geometry_manager)
            return false;

        // 几何资产句柄表：绑定设备与缓冲管理器，此后 `GetOrLoad` 即可直接用。
        geometry_asset_registry_.SetTargets(device, buffer_manager);
        geometry_asset_registry_ready_ = true;

        // rh4-pc-3：跨域依赖图先于任何装配绑定给两张表 —— 图元条目入表时登记
        // `图元 → 几何` 持久边，几何侧卸载/退休前据此普查依赖者。晚绑就会漏掉
        // 那段时间里装配的条目，它们的几何将没有依赖保护。
        //
        // 绑定必须能取得图寿命信标；拿不到就拒绝继续初始化，而不是留一张
        // 「以为接好了」的表（那会让卸载普查退化成没有依赖者）。
        const bool geo_graph_bound =
            geometry_asset_registry_.SetDependencyGraph(&resource_dependency_graph_);
        const bool primitive_graph_bound =
            primitive_asset_registry_.SetDependencyGraph(&resource_dependency_graph_);

        // rh7-geometry-retire（R5-c3 图强制）：同一张图也绑给 SSBO 注册表。模板行把
        // geometry_id 烘进 VRAM 却不持几何强引用，原先「模板先注销、几何后退休」只是
        // 调用顺序上的默契；绑定后模板在世期间几何退休普查恒被依赖图挡下。
        // 必须紧跟上面两行 —— 晚绑会让那段时间构建的模板漏登记出边（同 rh4-pc-3 口径）。
        const bool ssbo_graph_bound =
            global_ssbo_registry->SetDependencyGraph(&resource_dependency_graph_);
        if (!geo_graph_bound || !primitive_graph_bound || !ssbo_graph_bound)
        {
            MLogErrorF(SceneRender,"[GraphicsContext] 跨域依赖图寿命信标绑定失败：拒绝以无准入权威的状态继续初始化");
            return false;
        }

        // c44：模型模板份额。模板池是全局的，但「还挂在哪个世界/拥有者的材质绑定上」
        // 此前完全不可查 ⇒ 另一方退休模板会让本侧的绑定静默变成陈旧绑定。
        // 接线后 `RetireModelTemplateDeferred` 先问份额，还有消费者就拒绝受理。
        global_ssbo_registry->SetModelTemplateHolders(&model_template_holders_);

        // 图元资产绑定表：几何来自上面的句柄表，配方来自本上下文的配方注册器。
        primitive_asset_registry_.SetSources(&geometry_asset_registry_,
                                             &material_recipe_registry_);
        // c43b：图元消费者份额。注册表是值成员，这里只交非拥有指针。
        primitive_asset_registry_.SetHolders(&primitive_holders_);
        primitive_asset_registry_ready_ = true;

        // 异步场景句柄表：绑定设备与几何管理器，并登记为进程内默认表，
        // 使 `RequestModelAsset(uri)` 无需先摸到本上下文。
        model_asset_registry_.SetTargets(device);
        SetDefaultModelAssetRegistry(&model_asset_registry_);

        // 环境综合信息统一管理（sky 等）。必须在 BufferManager 之后创建：
        // default profile 在模块获得 GraphicsContext 时立即物化 sky UBO，
        // 保证任何 world（含离屏 RenderOnce）第一帧即拿到有效环境数据。
        env_manager = module_manager->GetOrCreate<EnvironmentManager>();
        if (!env_manager)
            return false;

        bindless_texture_manager_ = new ::hgl::render::vulkan::BindlessTextureManager();
        if (!bindless_texture_manager_)
            return false;

        if (!bindless_texture_manager_->Init(device))
            return false;

        // 预设采样器的注册挪到了模块上下文绑定之后（见本函数尾部）：
        // SamplerManager 只能经 graphics_context 取设备，绑定前必然建不出采样器。

        material_manager->SetBindlessLayout(bindless_texture_manager_->GetLayout());

        // 全局共享 CPU 工作池（Tier 2：解析/编译等纯 CPU 阶段）。材质车道及后续
        // 消费者借用它，不再各建各的池。先于读盘底座创建：读盘完成回调会把
        // 解析任务投进这里，池必须先于投递方存活。
        asset_cpu_pool_ = new asset::AssetCPUTaskPool();

        if (!asset_cpu_pool_->Start(2))
        {
            // 起不了共享池不致命：消费者退回自建池路径。
            MLogWarningF(SceneRender,"[GraphicsContext] AssetCPUTaskPool Start failed; consumers will self-own pools");
            SAFE_CLEAR(asset_cpu_pool_)
        }

        // 全局异步文件加载底座：后台单 IO 线程（同一物理设备串行读盘更稳），
        // 主线程侧由各消费系统在自己的更新阶段调用 Pump()/Collect()。
        // 必须在任何消费者（纹理流式加载系统等）创建之前就位。
        loaded_file_manager_ = new LoadedFileManager();

        if (!loaded_file_manager_ || !loaded_file_manager_->Start(1))
        {
            MLogErrorF(SceneRender,"[GraphicsContext] LoadedFileManager Start failed");
            return false;
        }

        asset_read_service_ = new asset::AssetReadService(loaded_file_manager_);
        asset_device_domain_ = scene::AllocateAssetDeviceDomain();

        // 材质车道可能比 LFM 更早创建（懒启动）：此时补注入，保证文件投递碰到盘。
        if (material_async_lane_)
            material_async_lane_->AttachFileManager(loaded_file_manager_);

        // 同理补注入共享 CPU 池；若车道已自建池，`AttachPool` 会告警并维持现状
        //（功能不受影响，只是多养两个线程）。
        if (material_async_lane_ && asset_cpu_pool_)
            material_async_lane_->AttachPool(asset_cpu_pool_);

        // 资产包裹挂载的正常路径在 AppFramework::Init（读 asset_mount.toml，
        // 进程级、与图形无关）。这里只做兜底：无框架参与（如纯引擎测试）时
        // 补挂默认 res；同名挂载幂等跳过，绝不会覆盖框架已挂好的表。
        // 注销同样归框架退出路径（AppFramework 析构 → UnmountAllAssetSources）。
        if (GetMountedAssetSource() == nullptr)
        {
            AnsiString mount_error;

            if (!MountDefaultAssetSources(&mount_error) && !mount_error.IsEmpty())
                MLogWarningF(SceneRender,"[GraphicsContext] 默认资产包裹挂载失败：{}", mount_error.c_str());
        }

        // Scene 集（Set 0）已整体退场（S3）：viewport/sky/shadow 全走 BDA，
        // 设备级全局集只剩 Bindless 一个（见 SetSceneLayout 的删除）。

        // Set graphics context for module manager
        module_manager->SetGraphicsContext(this);

        if (!global_ssbo_registry->IsInitialized())
        {
            MLogErrorF(SceneRender,"[GraphicsContext] GlobalSSBOBufferRegistry initialization failed");
            return false;
        }

        // sc-lease：设备级租约管理器接管连续区间池（Spline 双池）。
        // 必须晚于 InitializePools（SetGraphicsContext 内完成）：池须已 Create 就绪。
        if (!shared_range_leases_.Init(device, &shared_range_proof_))
            return false;
        for (const auto type : {::hgl::scene::GlobalSSBOType::SplineCurvePool,
                                ::hgl::scene::GlobalSSBOType::SplineSectionPool})
        {
            ::hgl::render::vulkan::ArenaRangePool *range_pool = global_ssbo_registry->GetRangePool(type);
            if (!range_pool
             || !shared_range_leases_.RegisterPool(range_pool, AnsiString("SharedRangeLease:") + AnsiString::numberOf(static_cast<uint32>(type))))
            {
                MLogErrorF(SceneRender,"[GraphicsContext] shared range lease pool registration failed: type={}",
                          static_cast<uint32>(type));
                return false;
            }
        }

        // 统一 Sampler 注册：解析 contract/sampler.toml → 按序 vkCreateSampler 写 binding=1。
        // 此处与 ShaderGen 的 SamplerPresetLibrary 同源，保证 name→index 唯一一致。
        //
        // 位置约束：必须晚于 `module_manager->SetGraphicsContext(this)`。SamplerManager
        // 是 GraphModule，取设备的唯一路径是 graphics_context->GetDevice()；绑定前调用
        // CreateSampler 必然拿到空设备而失败，进而让整个 Initialize() 返回 false。
        {
            // 包内访问：经 pack(ShaderLibrary) 读取 contract/sampler.toml；
            // 包未挂载时由 ReadShaderLibraryText 回退物理根直读（工具形态）。
            AnsiString sampler_text;
            const OSString sampler_origin(OS_TEXT("pack(ShaderLibrary):contract/sampler.toml"));

            auto &preset_lib = ::hgl::mtl::SamplerPresetLibrary::Instance();
            if (::hgl::scene::assets::ReadShaderLibraryText(OS_TEXT("contract/sampler.toml"), sampler_text)
                && preset_lib.LoadFromText(sampler_text, sampler_origin))
            {
                const uint32 count = preset_lib.GetCount();

                // 预设采样器由 SamplerManager 创建并持有（引用计数 + 调试追踪），
                // bindless 只登记句柄、不拥有：重注册时不会销毁在飞帧仍引用的采样器。
                ValueArray<VkSampler> preset_samplers;

                bool created = (count > 0);

                for (uint32 i = 0; created && i < count; ++i)
                {
                    VkSamplerCreateInfo sci{};
                    const auto *preset = preset_lib.GetPreset(i);
                    if (!preset
                     || !::hgl::scene::vulkan::BuildSamplerPresetCreateInfo(*preset, sci))
                    {
                        MLogErrorF(SceneRender,"[GraphicsContext] sampler preset materialization failed idx={}", i);
                        created = false;
                        break;
                    }

                    ::hgl::render::vulkan::Sampler *sampler = sampler_manager->CreateSampler(&sci);

                    if (!sampler)
                    {
                        MLogErrorF(SceneRender,"[GraphicsContext] CreateSampler failed idx={}", i);
                        created = false;
                        break;
                    }

                    VkSampler vk_sampler = *sampler;
                    preset_samplers.Add(vk_sampler);
                }

                if (!created
                    || (count > 0
                        && !bindless_texture_manager_->RegisterSamplerHandles(
                               preset_samplers.GetData(), count)))
                {
                    MLogErrorF(SceneRender,"[GraphicsContext] RegisterSamplerHandles failed");
                    return false;
                }
            }
            else
            {
                MLogWarningF(SceneRender,"[GraphicsContext] contract/sampler.toml 加载失败，sampler 将不可用");
            }
        }

        // R2-C：向设备登记为关闭贡献者（幂等）。此后设备走关闭流程时，
        // StopProducers / RetireResources 阶段会显式回调本上下文，
        // 「谁停了生产者、谁退休了资源」在 [CLOSE] 日志里可枚举。
        if (device)
        {
            device->RegisterCloseContributor(this);
            close_contributor_registered_ = true;
        }

        return true;
    }

    void GraphicsContext::StopAsyncProducers()
    {
        if (async_producers_stopped_)
            return;

        async_producers_stopped_=true;

        // On-demand capture/job work is a graphics producer: stop admitting new
        // work and cancel in-flight jobs without waiting. GPU-backed resources
        // are released later, only after the close path proves device quiescence.
        if (impostor_coordinator_)
            impostor_coordinator_->StopProducers();

        if (asset_read_service_)
            asset_read_service_->Shutdown();

        if (loaded_file_manager_)
        {
            loaded_file_manager_->Stop(thread::ShutdownMode::Drain);
        }

        if (material_async_lane_)
        {
            material_async_lane_->Shutdown(&material_recipe_registry_,
                                           &material_data_block_registry_,
                                           GetTextureManager());
        }

        if (asset_cpu_pool_)
        {
            asset_cpu_pool_->Stop(thread::ShutdownMode::Drain);
        }
    }

    // ── R2-C：分阶段、可报告的关闭（§4.4）─────────────────────────────────────
    // 本上下文不自己等 GPU：退休证据一律来自设备的 `SampleRetireVerdict()` 与设备的
    // 有界静默阶段（`CloseQuiesce` 是全设备唯一静默点）。证据不足 ⇒ Blocked：
    // 什么都不销毁、不触发关闭回调，调用方（宿主）推进帧之后可重试。

    bool GraphicsContext::ContributorStopProducers(AnsiString &io_reason)
    {
        (void)io_reason;
        StopAsyncProducers();
        return true;
    }

    bool GraphicsContext::ContributorRetireResources(AnsiString &io_reason)
    {
        if (contributor_resources_retired_)
            return true;

        // The device drives resource retirement here, but keeps this tree alive
        // until its management-access seal has drained.
        struct ContributorRetireScope
        {
            GraphicsContext *self;

            ~ContributorRetireScope() { self->contributor_retire_ = false; }
        } contributor_scope{this};

        contributor_retire_ = true;

        const ::hgl::render::vulkan::DeviceCloseReport report = Close();
        if (report.status == ::hgl::render::vulkan::DeviceCloseStatus::ResourcesRetired)
        {
            contributor_resources_retired_ = true;
            return true;
        }

        io_reason = AnsiString("GraphicsContext retire incomplete: ") + report.ToString();
        return false;
    }

    bool GraphicsContext::ContributorDestroyDependents(AnsiString &io_reason)
    {
        if (!contributor_resources_retired_)
        {
            io_reason = "GraphicsContext resources were not retired before dependent destruction";
            return false;
        }

        ::hgl::render::vulkan::DeviceCloseReport report = close_report_;
        report.device_lost = device && device->IsDeviceLost();
        report.resources_retired = true;
        report.use_index_retirement_closed =
            !device || !device->GetDevAttr() ||
            device->GetDevAttr()->IsUseIndexRetirementSealed();

        report = DestroyRetiredDependents(report,true);
        if (report.IsTerminalSuccess())
            return true;

        io_reason = report.reason;
        return false;
    }

    // R3-E：资源句柄域的占用普查与准入关闭。
    //
    // 已接入两个域：图元资产域（`PrimitiveAssetRegistry`）与 Buffer 域
    // （`buffer_slots_`，rhp-buffer-owner 起以 IBO 为试点，VertexAttribBuffer / Buffer /
    // 间接缓冲在 R4 接入同一张表）。材质配方 / 纹理 / 模型模板 / 管线槽表仍走各自
    // 既有的关闭路径，等它们的 owner 改造时一并接入 —— 这里不做「看起来全都接了」的假象。
    //
    // 两个域必须**一起**判定：任一域被挡住就整体返回 false，且占用计数相加、
    // 阻塞域取第一个、原因串接。只关成功一个域会让设备带着另一个活域继续往下走。
    //
    // 依赖图（rh4-pc-3）：本上下文持有 `resource_dependency_graph_`，图元域已接入
    // （条目入表时登记 `图元 → 几何` 持久边）。因此图元域的普查/关闭按真实依赖事实
    // 判定，不再只按表内占用。注意这些边是**手动强边**（无租约），且被依赖方在几何域
    // ⇒ 它们不会把图元域自己挡住，挡的是几何的卸载准入。
    // Buffer 域仍传 nullptr：它还没有任何跨域边，接入是 rhp-buffer-owner 后续节点的事，
    // 这里不做「看起来全都接了」的假象。
    //
    // 刻意**不**用 `primitive_asset_registry_ready_` 短路：该标志只表示「几何/配方
    // 来源已挂接」，而 `Close()`（即 ContributorRetireResources）在 Clear() 之后就把它
    // 置回 false。句柄域是值成员的构造期产物，寿命等于本上下文，清域阶段必须照走，
    // 否则域又落回析构里的违约兜底 —— 那正是本步要消除的缺陷。
    // `buffer_slots_ready_` 同理不参与短路；Buffer 侧只用「域是否已分配」判断有没有
    // 东西要关，因为它的域是在 Initialize 里分配的，初始化失败时确实没有域。

    void GraphicsContext::ContributorSampleResources(::hgl::render::vulkan::ResourceCloseBlockage &out) const
    {
        out = ::hgl::render::vulkan::ResourceCloseBlockage();

        PrimitiveAssetRegistry::HandleSlotMap::CloseBlockers blockers;
        primitive_asset_registry_.SampleHandleOccupancy(blockers,&resource_dependency_graph_);

        out.borrow_slots          = blockers.borrow_slots;
        out.pending_release_tasks = blockers.pending_release_tasks;
        out.dependency_leases     = blockers.dependency_leases;

        // 域仅仅存活不算阻塞：未回收的空表不是泄漏（与 blocking_rings 只作诊断同口径）。
        if (!primitive_asset_registry_.HandlesClosedViaAdmission())
        {
            out.domains_alive = 1u;
            if (out.BlocksClose())
                out.first_blocking_domain = primitive_asset_registry_.GetHandleDomain();
        }

        // Buffer 域（IBO 试点；VertexAttribBuffer / Buffer / 间接缓冲后续接入同一张表）。
        // 域在 Initialize 里才分配：初始化没走到那一步的上下文没有 Buffer 域，
        // 既不该报占用，也不该被算成一个「活着的域」。
        const bool buffer_domain_bound = buffer_slots_.GetDomain() != 0;
        // 依赖图不是第二权威：它只让「指向 Buffer 域的在世租约/入边」进入同一份普查。
        // 未绑定图的上下文（初始化早期失败）保持旧行为，不凭空声称没有依赖者。
        const ::hgl::render::vulkan::BufferSlotMap::CloseBlockers buffer_blockers =
            buffer_domain_bound ? buffer_slots_.PeekCloseBlockers(&resource_dependency_graph_)
                                : ::hgl::render::vulkan::BufferSlotMap::CloseBlockers();

        out.borrow_slots          += buffer_blockers.borrow_slots;
        out.pending_release_tasks += buffer_blockers.pending_release_tasks;
        out.dependency_leases     += buffer_blockers.dependency_leases;

        // 退休环里未收敛的记录同样是「未完成的释放任务」：它们已被
        // AssociateDeferredReleases 从句柄表的推迟表取走，不在这里补计的话，
        // 关闭就会在仍有载荷没销毁时报告成功。
        const uint32 buffer_retire_residual =
            buffer_retire_ring_.PendingRetirementCount() + buffer_retire_ring_.WaitingBorrowCount();

        out.pending_release_tasks += buffer_retire_residual;

        // 生命周期簿里尚未收敛的受理意图，以及仍在世的消费者份额，都是**外部持有
        // 者占用**：`TryClose` 只看借用与依赖租约，看不见它们，漏计会让关闭在消费
        // 者仍以为资源可用时报告成功。
        out.pending_release_tasks += buffer_lifecycle_.PendingCount();

        // R1-c：在世份额属于**外部持有者**，不是协议自身能推进的任务。
        // 必须进静默前闸门，否则关闭会在消费者仍以为缓冲可用时报告成功。
        out.external_holders += buffer_holders_.LiveShareCount();

        // 图元域同口径（c43d）：待退休请求、延迟条目与在世份额都是未完成责任。
        // 漏计会让关闭在消费者仍以为图元可用时报告成功。
        out.pending_release_tasks += primitive_asset_registry_.PendingRetirementCount();
        out.pending_release_tasks += primitive_asset_registry_.DeferredEntryCount();

        // R1-c：图元份额同理 —— 由实体/外壳归还，协议自己推不动。
        out.external_holders += primitive_holders_.LiveShareCount();

        if (buffer_domain_bound && !buffer_slots_.ClosedViaAdmission())
        {
            out.domains_alive += 1u;
            if (out.first_blocking_domain == 0 &&
                (buffer_blockers.borrow_slots != 0 ||
                 buffer_blockers.pending_release_tasks != 0 ||
                 buffer_blockers.dependency_leases != 0 ||
                 buffer_retire_residual != 0))
            {
                out.first_blocking_domain = buffer_slots_.GetDomain();
            }
        }
    }

    bool GraphicsContext::ContributorCloseDomains(::hgl::render::vulkan::ResourceCloseBlockage &out,AnsiString &io_reason)
    {
        using HandleSlotMap = PrimitiveAssetRegistry::HandleSlotMap;

        out = ::hgl::render::vulkan::ResourceCloseBlockage();

        HandleSlotMap::CloseBlockers blockers;

        // 图元域的生命周期簿与消费者份额同样是「外部持有者占用」：`TryClose` 只看
        // 借用与依赖租约，看不见它们。非零时**不得**关域 —— `TryClose` 会先
        // `InvalidateAll`，让责任在移交前失效，之后既不能推进也不能解析。
        const uint32 primitive_pending  = primitive_asset_registry_.PendingRetirementCount();
        const uint32 primitive_deferred = primitive_asset_registry_.DeferredEntryCount();
        const uint32 primitive_shares   = primitive_holders_.LiveShareCount();

        HandleSlotMap::CloseResult result = HandleSlotMap::CloseResult::Failed;

        if (primitive_pending == 0 && primitive_deferred == 0 && primitive_shares == 0)
        {
            result = primitive_asset_registry_.CloseHandles(&resource_dependency_graph_,&blockers);
        }
        else
        {
            primitive_asset_registry_.SampleHandleOccupancy(blockers, &resource_dependency_graph_);
        }

        out.borrow_slots          = blockers.borrow_slots;
        out.pending_release_tasks = blockers.pending_release_tasks
                                  + primitive_pending + primitive_deferred;
        out.dependency_leases     = blockers.dependency_leases;

        // R1-c：份额不进协议队列，而是外部持有者占用（静默前闸门）。
        out.external_holders      = primitive_shares;

        // Buffer 域必须与图元域**一起**尝试关闭：任一域被挡住就不能报成功，
        // 否则先关的那个域已 MarkClosed、后关的还活着，设备会带着活域往下走。
        const bool buffer_domain_bound = buffer_slots_.GetDomain() != 0;
        ::hgl::render::vulkan::BufferSlotMap::CloseBlockers buffer_blockers;

        // 模块销毁阶段（BufferManager::Release / ~GeometryBufferPool）可能又产生
        // 静默点退役；关域之前再泵一次，把「借用已归还」的载荷收干净。
        if (buffer_domain_bound)
            PumpBufferRetirement();

        // 生命周期簿仍有受理意图、或仍有在世份额时**不得**调用 TryClose：
        // `TryClose` 会先 `InvalidateAll`，让这些身份在责任尚未移交前失效，之后
        // 既无法再推进也无法再解析。此时保持域原状并如实报告阻塞。
        const uint32 buffer_lifecycle_pending = buffer_lifecycle_.PendingCount();
        const uint32 buffer_live_shares       = buffer_holders_.LiveShareCount();

        // 未分配 Buffer 域（初始化未走到绑定）⇒ 本上下文没有 Buffer 域可关，
        // 按 AlreadyClosed 处理。若仍报 Failed，关闭流程会为一个不存在的域
        // 永久阻塞，且重试也不可能改变结论。
        ::hgl::render::vulkan::BufferSlotMap::CloseResult buffer_result = ::hgl::render::vulkan::BufferSlotMap::CloseResult::AlreadyClosed;

        if (buffer_domain_bound)
        {
            buffer_result = (buffer_lifecycle_pending == 0 && buffer_live_shares == 0)
                                ? buffer_slots_.TryClose(&resource_dependency_graph_, &buffer_blockers)
                                : ::hgl::render::vulkan::BufferSlotMap::CloseResult::Failed;
        }

        out.borrow_slots          += buffer_blockers.borrow_slots;
        out.pending_release_tasks += buffer_blockers.pending_release_tasks;
        out.dependency_leases     += buffer_blockers.dependency_leases;

        // 与采样口径一致：环里未收敛的记录必须计入阻塞，否则关域会在仍有载荷
        // 没销毁时报告成功。
        out.pending_release_tasks +=
            buffer_retire_ring_.PendingRetirementCount() + buffer_retire_ring_.WaitingBorrowCount();
        out.pending_release_tasks += buffer_lifecycle_pending;

        // R1-c：Buffer 份额同样是外部持有者占用。
        out.external_holders      += buffer_live_shares;

        const bool primitive_closed = (result == HandleSlotMap::CloseResult::Closed ||
                                       result == HandleSlotMap::CloseResult::AlreadyClosed);
        const bool buffer_closed    = (buffer_result == ::hgl::render::vulkan::BufferSlotMap::CloseResult::Closed ||
                                       buffer_result == ::hgl::render::vulkan::BufferSlotMap::CloseResult::AlreadyClosed);

        if (primitive_closed && buffer_closed)
            return true;

        // BlockedBy* ⇒ TryClose 已让域进入 Closing 但没能 MarkClosed，如实记为「关闭中」。
        // Failed ⇒ 压根没有域/权威，域状态未变，不能谎报 Closing。
        if (result != HandleSlotMap::CloseResult::Failed)
            out.domains_closing = 1u;
        if (buffer_domain_bound && buffer_result != ::hgl::render::vulkan::BufferSlotMap::CloseResult::Failed)
            out.domains_closing += 1u;

        io_reason = AnsiString();

        if (!primitive_closed)
        {
            out.first_blocking_domain = primitive_asset_registry_.GetHandleDomain();
            io_reason = AnsiString("PrimitiveAssetRegistry domain close blocked: borrow=") +
                        AnsiString::numberOf(blockers.borrow_slots) +
                        AnsiString(" release_tasks=") +
                        AnsiString::numberOf(blockers.pending_release_tasks) +
                        AnsiString(" lifecycle=") +
                        AnsiString::numberOf(primitive_pending) +
                        AnsiString(" deferred=") +
                        AnsiString::numberOf(primitive_deferred) +
                        AnsiString(" shares=") +
                        AnsiString::numberOf(primitive_shares) +
                        AnsiString(" dep_leases=") +
                        AnsiString::numberOf(blockers.dependency_leases);
        }

        if (!buffer_closed && buffer_domain_bound)
        {
            if (out.first_blocking_domain == 0)
                out.first_blocking_domain = buffer_slots_.GetDomain();

            if (!io_reason.IsEmpty())
                io_reason = io_reason + AnsiString("; ");

            io_reason = io_reason + AnsiString("Buffer domain close blocked: borrow=") +
                        AnsiString::numberOf(buffer_blockers.borrow_slots) +
                        AnsiString(" release_tasks=") +
                        AnsiString::numberOf(buffer_blockers.pending_release_tasks) +
                        AnsiString(" lifecycle=") +
                        AnsiString::numberOf(buffer_lifecycle_pending) +
                        AnsiString(" shares=") +
                        AnsiString::numberOf(buffer_live_shares) +
                        AnsiString(" dep_leases=") +
                        AnsiString::numberOf(buffer_blockers.dependency_leases);
        }

        return false;
    }

    ::hgl::render::vulkan::DeviceCloseReport GraphicsContext::Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy)
    {
        if (IsClosed())
            return close_report_;

        if (in_close_)
        {
            // 重入（关闭回调里又调 Close/Shutdown）：由最外层那一次继续驱动。
            ::hgl::render::vulkan::DeviceCloseReport reentrant = close_report_;
            reentrant.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
            reentrant.stage = ::hgl::render::vulkan::DeviceCloseStage::StopProducers;
            reentrant.reason = "Close() re-entered before the outer call finished";
            return reentrant;
        }

        if (!close_dependents_.IsEmpty())
        {
            ::hgl::render::vulkan::DeviceCloseReport blocked;
            blocked.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
            blocked.stage = ::hgl::render::vulkan::DeviceCloseStage::StopAdmissions;
            blocked.reason = "graphics context has live close dependents";
            close_report_ = blocked;
            return close_report_;
        }

        // 台账中无法归因的溢出是全局未知残留：此时没有任何 owner 能履行它，
        // 也不能把它算到别的 owner 头上。必须在销毁任何东西之前阻塞，让收尾方
        // 先处理；否则关闭会带着未对账的责任走到「成功」。
        {
            const uint32 unknown =
                ResourceHolderOrphanLedger<BufferTag>::Instance().UnattributedCount();

            if (unknown != 0)
            {
                ::hgl::render::vulkan::DeviceCloseReport blocked;
                blocked.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                blocked.stage  = ::hgl::render::vulkan::DeviceCloseStage::StopAdmissions;
                blocked.reason = AnsiString("orphan ledger has unattributed overflow: ") +
                                 AnsiString::numberOf(unknown);

                close_report_ = blocked;
                return close_report_;
            }
        }

        // 本 owner 已有的未履行责任：上一轮封口后仍没人履行。任何销毁都不会
        // 让它被履行，因此必须在销毁前阻塞并保留现状。查询本身失败同样不可
        // 判定，按阻塞处理。
        {
            uint32 own_pending = 0;

            if (!ResourceHolderOrphanLedger<BufferTag>::Instance()
                     .SnapshotFor(buffer_holders_.OwnerID(), nullptr, &own_pending))
            {
                ::hgl::render::vulkan::DeviceCloseReport blocked;
                blocked.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                blocked.stage  = ::hgl::render::vulkan::DeviceCloseStage::StopAdmissions;
                blocked.reason = "orphan ledger snapshot unavailable before close";

                close_report_ = blocked;
                return close_report_;
            }

            if (own_pending != 0)
            {
                ::hgl::render::vulkan::DeviceCloseReport blocked;
                blocked.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                blocked.stage  = ::hgl::render::vulkan::DeviceCloseStage::StopAdmissions;
                blocked.reason = AnsiString("unfulfilled share responsibility before close: ") +
                                 AnsiString::numberOf(own_pending);

                close_report_ = blocked;
                return close_report_;
            }
        }

        // A standalone context cannot close device-wide index admission while
        // the device still accepts submissions. Reject before PrepareCloseGate:
        // that gate is irreversible and shared by every context on the device.
        if (device && device->AreAdmissionsOpen() &&
            !device->IsDeviceLost() && !device->IsQuiesceProven())
        {
            ::hgl::render::vulkan::DeviceCloseReport blocked;
            blocked.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
            blocked.stage = ::hgl::render::vulkan::DeviceCloseStage::StopAdmissions;
            blocked.reason = "device still admits submissions: standalone context close "
                             "cannot close the shared use-index gate";
            close_report_ = blocked;
            return close_report_;
        }

        in_close_ = true;

        ::hgl::render::vulkan::DeviceCloseReport report;
        if (const ::hgl::render::vulkan::DeviceRuntimeState *attr = GetDevAttr())
            report.device_identity = attr->device_generation;

        // ── 预检门：本上下文拥有缓冲退休路径，排空必须早于任何退休/销毁。
        // 高层的宿主关闭已经调用过（幂等）；这里覆盖「单独关闭 GraphicsContext」
        // 的路径，避免它在设备仍在记录访问者时就退休资源。
        if (device)
        {
            const ::hgl::render::vulkan::DeviceCloseReport gate_report = device->PrepareCloseGate(policy);

            // 预检门成功只产生 `GatePrepared`（非终态）；它不代表设备已静默。
            if (gate_report.status != ::hgl::render::vulkan::DeviceCloseStatus::GatePrepared)
            {
                report.stage  = ::hgl::render::vulkan::DeviceCloseStage::DrainUseIndex;
                report.status = gate_report.status;
                report.reason = gate_report.reason;
                report.use_index_leases    = gate_report.use_index_leases;
                report.use_index_in_flight = gate_report.use_index_in_flight;
                in_close_ = false;
                close_report_ = report;
                return close_report_;
            }
        }

        shutdown_started_ = true;

        // ── 阶段 StopAdmissions：闸门推入本上下文与全部资产树。此后任何新建请求
        // 都会被拒绝并计数；退休许可暂不开放，要等下面的证据判定。
        report.stage = ::hgl::render::vulkan::DeviceCloseStage::StopAdmissions;
        CloseAdmissions(false);
        if (geometry_asset_registry_ready_)
            geometry_asset_registry_.CloseAdmissions(false);
        if (primitive_asset_registry_ready_)
            primitive_asset_registry_.CloseAdmissions(false);
        material_data_block_registry_.CloseAdmissions(false);
        if (material_async_lane_)
            material_async_lane_->CloseAdmissions(false);

        // GlobalSSBO 行池是设备级共享资源（各世界都从这里取行），它没有自己的队列可以
        // 证明 GPU 静默，所以从关闭流程借闸位：关闭期间一切归还自动转为 pin（见
        // ActiveRowPool::SetRetireGate），行号不会被复用给新申请者。
        if (global_ssbo_registry)
            global_ssbo_registry->CloseAdmissions(false);

        // sc-proof：共享子区间台账同样借关闭闸位停止新绑定；已录制用途的收敛
        // 留给下面的退休阶段按证据处理。
        shared_range_proof_.BeginClose();
        // sc-lease：停止新租约受理；在途租约由退休阶段按证据收敛。
        shared_range_leases_.BeginClose();
        managed_matrix_sources_.Reset();

        // ── 阶段 StopProducers：幂等停掉全部异步生产源（读盘底座 / 车道 / CPU 池）。
        report.stage = ::hgl::render::vulkan::DeviceCloseStage::StopProducers;

        StopAsyncProducers();

        // ── 阶段 Quiesce（取证据，不改状态）：能否释放 GPU 依赖对象由设备裁决。
        report.stage = ::hgl::render::vulkan::DeviceCloseStage::Quiesce;
        bool retire_open = false;

        // 外部持有者（录制中/已录制未提交）必须先由各自所有者收敛：
        // 设备层明确不代确认丢弃，`vkDeviceWaitIdle` 也不能证明这些内容以后不会再
        // 提交。这一步与设备是否存在无关 —— 空上下文同样可能有录制中的命令单元，
        // 把它们当成「没有 GPU 就无需处理」会掩盖未收敛的用途。
        {
            const int64_t recording_units = hgl::render::vulkan::UseSetAuditRecording();
            const int64_t recorded_units  = hgl::render::vulkan::UseSetAuditRecorded();

            if (recording_units != 0 || recorded_units != 0)
            {
                report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                report.stage  = ::hgl::render::vulkan::DeviceCloseStage::StopProducers;
                report.reason = AnsiString("command units still recorded: recording=") +
                                AnsiString::numberOf(recording_units) +
                                AnsiString(" recorded=") +
                                AnsiString::numberOf(recorded_units);

                close_report_ = report;
                in_close_     = false;

                MLogWarningF(SceneRender,"GraphicsContext::Close：仍有已录制命令单元，拒绝进入静默点（可重试）：{}",
                            report.reason.c_str());
                return close_report_;
            }
        }

        if (!device)
        {
            // 空上下文（单元测试用）：没有任何 GPU 依赖，退休天然可放行。
            retire_open = true;
            report.status = ::hgl::render::vulkan::DeviceCloseStatus::Closed;
        }
        else
        {
            ::hgl::render::vulkan::DeviceRetireVerdict verdict = device->SampleRetireVerdict();

            if (!verdict.device_lost
                && !device->IsQuiesceProven() && device->AreAdmissionsOpen())
            {
                // 设备仍开放提交：独立上下文**不得**替设备决定静默点。即使关闭
                // 贡献者表里只有本上下文，也不能证明没有未登记的队列提交者；自行
                // ResolveRecorded→DrainSubmitted→Quiesce 只能得到「某一刻没有在飞工作」
                // 的点证据，挡不住下一刻的新提交，因此必须在退休任何资源之前
                // fail-closed（可重试 Blocked）。
                //
                // 收敛路径由设备所有者负责：`AppFramework::Close`（或
                // `Device::Close`）先关闭设备提交准入并建立静默，再由设备的
                // RetireResources 阶段反调 `ContributorRetireResources`；等价的可重试
                // 路径是等设备关闭开始之后再调本方法。
                report.status   = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                report.blockage = verdict.blockage;
                report.reason   = "device still admits submissions: standalone context close "
                                  "cannot prove GPU quiesce; close the device through its host first";

                close_report_ = report;
                in_close_     = false;

                MLogWarningF(SceneRender,"GraphicsContext::Close：设备仍开放提交，拒绝进入 GPU 退休（可重试）：{}",
                            report.reason.c_str());
                return close_report_;
            }

            const bool device_lost = verdict.device_lost;
            const bool quiesce_proven = device->IsQuiesceProven();

            // 无阻塞证据 ≠ 已证明 GPU 静默：清理 GPU 依赖对象之前必须有真实
            // 静默事实（或明确按设备丢失策略终结）。`can_retire` 只表达「此刻
            // 没有已知阻塞」，不能替代完成证明。
            retire_open = (device_lost && policy.finalize_on_device_lost) ||
                          (!device_lost && quiesce_proven);

            if (!retire_open)
            {
                report.blockage = verdict.blockage;

                if (!device_lost && !quiesce_proven && !device->AreAdmissionsOpen())
                    report.reason = "device close already in progress: quiesce not proven; "
                                    "context retirement must wait for the device sequence";
                else if (report.reason.IsEmpty())
                    report.reason = "GPU retire not proven: device quiesce has not been established";
            }

            report.status = retire_open ? verdict.status : ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
            report.device_lost = device_lost;
            report.blockage = verdict.blockage;
            report.reason = retire_open ? verdict.reason : report.reason;
        }

        if (!retire_open)
        {
            if (report.reason.IsEmpty())
                report.reason = "GPU retire not proven";
            close_report_ = report;
            in_close_ = false;
            MLogWarningF(SceneRender,"GraphicsContext::Close：退休证据不足，未销毁任何资源（可重试）：{}",
                        report.ToString().c_str());
            return close_report_;
        }

        // ── 阶段 RetireResources：证据已足，开放各树退休许可后再清空。
        report.stage = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
        SetGPURetireOpen(true);
        if (geometry_asset_registry_ready_)
            geometry_asset_registry_.SetGPURetireOpen(true);
        if (primitive_asset_registry_ready_)
            primitive_asset_registry_.SetGPURetireOpen(true);
        material_data_block_registry_.SetGPURetireOpen(true);
        if (material_async_lane_)
            material_async_lane_->SetGPURetireOpen(true);
        // Quiescence is proven above: release impostor job/scratch/published
        // GPU references once, before any texture/module teardown.
        if (impostor_coordinator_)
        {
            impostor_coordinator_->ReleaseAfterGpuQuiesce();
            impostor_coordinator_ = nullptr;
        }

        // 能走到这里说明上面的 Quiesce 已经证明了设备级静默（解析已记录 → 已提交排空 →
        // 唯一静默点），这是比「主队列已成功提交计数」更强的证据 ⇒ 此刻收关闭期间被 pin
        // 住的行，口径符合 ActiveRowPool 的 R3-G 时钟契约（证明静默的点才传 UINT64_MAX）。
        // 必须先开闸再收泵：闸门没开，CollectRetiredRowPools 会 fail-closed 返回 0。
        if (global_ssbo_registry)
        {
            global_ssbo_registry->SetGPURetireOpen(true);

            // R4-c：先把几何退休记录推到底，再回收 pin 住的行。顺序不能反：记录按行号归还，
            // 归还必须发生在「已证明静默」之后、且注册表仍是移交时那一代；反过来先收行只会让
            // 记录里的行号继续挂着，最后永远还不掉。
            // 注册表为空时无段可还，留到 Clear() 里封缄并计入残留。
            if (geometry_asset_registry_ready_)
            {
                geometry_asset_registry_.PumpGeometryRetirement();

                const int stuck = geometry_asset_registry_.GetRetiringCount();

                if (stuck)
                {
                    MLogErrorF(SceneRender,"[CLOSE] 静默点仍有 {} 条几何退休记录未走完（闸门关闭 {} 次、注册表缺失/换代 {} 次、归还失败 {} 次）；注册表销毁前将封缄记录，行号计入残留",
                              stuck,
                              geometry_asset_registry_.GetRetireBlockRetire(),
                              geometry_asset_registry_.GetRetireBlockPool(),
                              geometry_asset_registry_.GetRetireBlockStep());
                }
            }

            const uint32_t recycled = global_ssbo_registry->CollectRetiredRowPools(UINT64_MAX);
            const uint32_t refused = global_ssbo_registry->GetRefusedRetirementCount();
            if (recycled || refused)
            {
                MLogInfoF(SceneRender,"[CLOSE] GlobalSSBO 行池：回收 pin 行 {} 个，退休拒绝累计 {} 次",
                         recycled, refused);
            }
        }

        // sc-proof：共享子区间台账终局收敛。能走到这里说明上面的 Quiesce 已证明
        // 设备级静默（或按设备丢失策略终结）⇒ proof_all 放行全部已闭入条目。
        // 仍有世界侧强句柄在世 ⇒ 世界还没归还责任，保留台账并阻塞关闭（可重试）。
        if (!shared_range_proof_.Shutdown(true))
        {
            const ::hgl::render::vulkan::SharedRangeProofStats proof_stats = shared_range_proof_.GetStats();

            report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
            report.stage  = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
            report.reason = AnsiString("shared-range proof ledger not drained: active=") +
                            AnsiString::numberOf(proof_stats.active_ranges) +
                            AnsiString(" quarantined=") + AnsiString::numberOf(proof_stats.quarantined_ranges);

            close_report_ = report;
            in_close_     = false;

            MLogWarningF(SceneRender,"GraphicsContext::Close：共享子区间台账未排空（{}），未销毁任何模块（可重试）",
                        report.reason.c_str());
            return close_report_;
        }

        // sc-lease：台账已排空（设备静默已证明/设备丢失终局）⇒ 租约台账区间全部
        // 强制归还（含隔离区）。设备丢失时跳过宿主清零，不再触碰可能失效的映射。
        shared_range_leases_.Finalize(device && device->IsDeviceLost());

        for (auto callback : shutdown_callbacks_)
            callback();
        shutdown_callbacks_.Clear();

        // R2-a：关卡定义借用必须在关闭前归还。`Clear()` 现在返回可判定结论——
        // 借用未归时不能"清了个空的"继续往下走（那会在注册表析构时销毁借用者
        // 手上的载荷）。此处阻塞并保留后续一切步骤，重试即可收敛。
        level_asset_registry_.BeginClose();

        if (level_asset_registry_.Clear() == LevelAssetRegistry::ClearResult::BlockedBorrowed)
        {
            report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
            report.stage  = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
            report.reason = AnsiString("level definitions still borrowed: count=") +
                            AnsiString::numberOf(level_asset_registry_.BorrowedCount());

            close_report_ = report;
            in_close_     = false;

            MLogWarningF(SceneRender,"GraphicsContext::Close：仍有 {} 份关卡定义被借用，未销毁任何模块（可重试）",
                        level_asset_registry_.BorrowedCount());
            return close_report_;
        }

        // 异步场景句柄排在几何 / 纹理注册器之前清空：句柄只是状态机 + 计划单，
        // 但它的观察指针不得活过下面的 GPU 资源回收。同时注销进程内默认表。
        SetDefaultModelAssetRegistry(nullptr);
        model_asset_registry_.Clear();

        // b4a：字体聚合体先于数据源缓存关闭 —— 聚合体持有数据源的**使用份额**，
        // 不先结清它们，`CloseFontSourceCache` 永远等不到份额归零。
        // 字体是 CPU-only 排版资源：仍有借用/持有时按 leak-and-report 保留并
        // 计数（不以此为理由阻塞整条关闭链，避免把一次关停拖成永久 Blocked）。
        if (FontSourceRegistry *font_registry = GetDefaultFontSourceRegistry())
        {
            if (!font_registry->Clear())
            {
                MLogWarningF(SceneRender,"GraphicsContext::Close：字体聚合体注册表仍有 {} 个被借用/持有，按 fail-closed 保留（CPU-only，计入关闭残留）",
                            font_registry->GetRetainedOnCloseCount());
            }
        }

        // 先收掉后台加载底座：Stop(Drain) 会等所有已提交读盘结束并同步派发取消回调，
        // 保证此后不再有 IO 线程访问本上下文持有的任何资源。必须早于模块销毁。
        if (asset_read_service_)
            asset_read_service_->Shutdown();

        asset_residency_board_.Clear();

        if (loaded_file_manager_)
        {
            loaded_file_manager_->Stop();
            SAFE_CLEAR(asset_read_service_)
            SAFE_CLEAR(loaded_file_manager_)
        }

        // 包裹注销已上收到框架退出路径（AppFramework 析构），必须晚于此处
        // LoadedFileManager 停稳 —— 时序由框架保证，本上下文不再代管。

        // 图元资产绑定表持有几何/配方注册器的裸指针 ⇒ 必须先于它们清空。
        //
        // 先泵一次把「借用已归还」的延迟条目与待退休请求结清（c43d）；仍有份额/
        // 借用时 `Clear()` 会保留条目并如实计为残留，不会静默销毁别人的资产。
        if (primitive_asset_registry_ready_)
        {
            primitive_asset_registry_.PumpRetirement();

            // R3-c：未收敛就**不得**继续拆依赖、清几何。旧实现只告警，随后仍
            // `SetSources(nullptr)` / `SetDependencyGraph(nullptr)` 并清空几何表 ——
            // 保留下来的条目里 `Geometry*` 当场悬垂，原依赖边也再无法摘除。
            if (primitive_asset_registry_.PendingRetirementCount() != 0
             || primitive_asset_registry_.DeferredEntryCount() != 0
             || primitive_holders_.LiveShareCount() != 0)
            {
                report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                report.stage  = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
                report.reason = AnsiString("primitive domain not converged: retire_pending=") +
                                AnsiString::numberOf(primitive_asset_registry_.PendingRetirementCount()) +
                                AnsiString(" deferred=") +
                                AnsiString::numberOf(primitive_asset_registry_.DeferredEntryCount()) +
                                AnsiString(" shares=") +
                                AnsiString::numberOf(primitive_holders_.LiveShareCount());

                close_report_ = report;
                in_close_     = false;

                MLogWarningF(SceneRender,"GraphicsContext::Close：图元域仍有未收敛责任，保留依赖图/几何来源与条目（可重试）：{}",
                            report.reason.c_str());
                return close_report_;
            }

            primitive_asset_registry_.Clear();
            primitive_asset_registry_.SetSources(nullptr, nullptr);
            primitive_asset_registry_.SetDependencyGraph(nullptr);
            primitive_asset_registry_ready_ = false;
        }

        // 材质装载车道必须先停：它在工作线程里解析配方/数据块，成品最终由主线程
        // 的 Pump() 写进下面两张注册表。Stop(Drain) 后补泵一次，把已完成的成品
        // 落表，再解除挂接，此后不再有任何线程访问这两张表。
        if (material_async_lane_)
        {
            if (!async_producers_stopped_)
            {
                material_async_lane_->Shutdown(&material_recipe_registry_,
                                               &material_data_block_registry_,
                                               GetTextureManager());
            }
            delete material_async_lane_;
            material_async_lane_ = nullptr;
        }

        // 共享 CPU 池最后停：读盘底座与车道的收尾都可能仍需要它执行在途任务。
        // `Stop(Drain)` 幂等（车道若自持池已停过自己的，这里只管本上下文这一份）。
        if (asset_cpu_pool_)
        {
            asset_cpu_pool_->Stop(thread::ShutdownMode::Drain);
            SAFE_CLEAR(asset_cpu_pool_)
        }

        // Recipe data contains TextureAsset observers owned by TextureManager.
        // Drop the cache before destroying the module manager that owns them.
        //
        // R2-b：配方整体清理受份额门约束。仍有消费者 ⇒ 保留配方、缓存与 CPU 池，
        // 关闭如实阻塞并可重试（不得"清了个空的"继续往下销毁）。
        if (!material_recipe_registry_.Clear())
        {
            report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
            report.stage  = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
            report.reason = "material recipes still have consumer shares";

            close_report_ = report;
            in_close_     = false;

            MLogWarningF(SceneRender,"GraphicsContext::Close：配方仍有消费者份额在世，未销毁任何模块（可重试）");
            return close_report_;
        }

        material_recipe_resolver_.ClearCache();

        SAFE_CLEAR(fallback_tex_manager_)

        // 几何资产句柄拥有各自的 Geometry，几何析构会向 MeshDrawParams 池归还行号，
        // 因此必须在模块（含 GlobalSSBOBufferRegistry / GeometryManager）销毁之前清空。
        // 上面的退休裁决已放行才会走到这里；各注册器内部仍会自检 `RetireAllowed()`，
        // 自检不过 ⇒ 保活并计数（不再出现「析构绕过闸门」的 D2 路径）。
        //
        // 注意**不要**在这里断开 targets 或清 ready 标志：`Clear()` 之后可能仍有被
        // 借用扣留的载荷（延迟记录）或未走完的池退休记录，它们要靠注册表的池指针和
        // 下一轮泵才能收敛。先清、再判残留；只有残留为零时才解绑。
        if (geometry_asset_registry_ready_)
            geometry_asset_registry_.Clear();

        // 材质数据块的句柄持有全局池的行区间租约，析构时要把行号还回去
        // ⇒ 必须在模块（含 GlobalSSBOBufferRegistry）销毁之前清空。
        // R2-b：数据块整体清理同样受份额门约束（与单条退休同一判据）。
        if (!material_data_block_registry_.Clear())
        {
            report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
            report.stage  = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
            report.reason = AnsiString("material data blocks still have consumer shares: count=") +
                            AnsiString::numberOf(material_data_block_registry_.LiveShareCount());

            close_report_ = report;
            in_close_     = false;

            MLogWarningF(SceneRender,"GraphicsContext::Close：数据块仍有消费者份额在世，未销毁任何模块（可重试）");
            return close_report_;
        }

        if (const int retained = material_data_block_registry_.GetRetainedCount(); retained > 0)
        {
            // 有数据块被保活 ⇒ 行区间租约没还回全局池。O1：宁可泄漏并上报，
            // 也不在证据不足时把可能在途的池行交给别人复用。
            MLogErrorF(SceneRender,"GraphicsContext::Close：{} 个材质数据块被保活（行区间未归还）", retained);
        }

        // 数据块行在上面按凭据阈值有界退休（不再是永久 pin），必须在模块销毁前再收一次
        // 行池：此处仍处在「已证明静默 + 退休位已开」的同一窗口，UINT64_MAX 水位放行全部到期行。
        if (global_ssbo_registry)
            global_ssbo_registry->CollectRetiredRowPools(UINT64_MAX);

        // ── 关闭期兑现被拒的缓冲释放请求（rh11-gpu-geometry）──────────────
        // `ReleaseXXX` 在「设备未证明静默」时 fail-closed 拒绝，并把句柄 park 进凭据
        // 退休请求簿，等下一个帧边界带真实 token 派发。关闭时没有下一帧：此前这里只
        // `Clear()` 簿，那些句柄就再没有第二个退休入口，载荷一路活到 vkDestroyDevice
        // （VUID-05137）。此刻设备级静默已证明，走**统一管理入口**（份额、依赖、
        // 身份与用途证据同一条路径），不能直接调退休环绕过 CPU 准入。
        // 未证明静默 ⇒ 一条不动（fail-closed），残留由下面的对账如实上报。
        if (device && device->IsQuiesceProven() && buffer_manager)
        {
            auto drain_parked = [this](const ValueArray<BufferHandle> &requests,
                                       BufferReleaseStatus (BufferManager::*release)(BufferHandle),
                                       void (CredentialRetireBook::*remove_at)(int),
                                       const char *reason)
            {
                for (int i = requests.GetCount() - 1; i >= 0; --i)
                {
                    const BufferReleaseStatus status = (buffer_manager->*release)(requests[i]);

                    // Released：身份已失效；Accepted：责任已由生命周期簿接管。
                    // 两者都表示簿里这条请求不再需要第二个派发者。Failed ⇒ 保留重试。
                    if (status == BufferReleaseStatus::Released ||
                        status == BufferReleaseStatus::Accepted)
                    {
                        (credential_retire_book_.*remove_at)(i);
                        continue;
                    }

                    MLogWarningF(SceneRender,"GraphicsContext::Close：{} 未被受理，责任保留（句柄仍活）",
                                reason);
                }
            };

            drain_parked(credential_retire_book_.IBORequests(),
                         &BufferManager::ReleaseIBO,
                         &CredentialRetireBook::RemoveIBOAt, "close-parked-ibo");
            drain_parked(credential_retire_book_.VertexAttribBufferRequests(),
                         &BufferManager::ReleaseVertexAttribBuffer,
                         &CredentialRetireBook::RemoveVertexAttribBufferAt, "close-parked-vab");
            drain_parked(credential_retire_book_.DeviceBufferRequests(),
                         &BufferManager::ReleaseDeviceBuffer,
                         &CredentialRetireBook::RemoveDeviceBufferAt, "close-parked-device-buffer");

            if (tex_manager)
            {
                const ValueArray<TextureHandle> &tex = credential_retire_book_.TextureAssetRequests();
                for (int i = tex.GetCount() - 1; i >= 0; --i)
                {
                    if (tex_manager->RetireTextureAssetOnQuiesce(tex[i], true, "close-parked-texture"))
                    {
                        credential_retire_book_.RemoveTextureAssetAt(i);
                        continue;
                    }

                    MLogWarningF(SceneRender,"GraphicsContext::Close：close-parked-texture 未被受理，责任保留（句柄仍活）");
                }
            }
        }

        // ── Buffer 生命周期收敛（B1/B2/B6）────────────────────────────────
        // 关闭即最终请求：仍为 Live 的缓冲一律转为 Closing（此后不再接受新份额），
        // 再主动 drain。静默已证明 ⇒ 执行器可以免凭据退休；仍有份额/依赖/借用时
        // 无法证明，只能**保留上下文并如实阻塞**，不能先 TryClose 再假装成功。
        //
        // 必须在模块销毁之前：执行器（BufferManager）一亡，已受理的意图就再没有
        // 人推进，唯一能做的只剩泄漏。
        //
        // 先释放**管理侧内部持有者**：共享顶点池（GeometryManager）长期持有 IBO
        // 借用与 VertexAttribBuffer 句柄，若等到 module_manager 销毁才归还，下面的收敛永远等不到
        // 借用归零 —— 关闭会永久 Blocked，重试也不可能成功。此刻设备静默已证明，
        // 释放顺序（先借用、后 VertexAttribBuffer）由 GeometryBufferPool 自身保证。
        //
        // 但池的销毁必须以几何侧已无保留项为前提：`GeometryDataPool` 持裸池指针，
        // 仍有被扣留/在途退休的几何时先清池，会让它们后续析构访问已亡的池。
        //
        // 注意不能用 `geometry_asset_registry_ready_` 做条件：上面的 Clear() 已经把
        // 该标志置假，用它会让保留项永远读成 0，门禁形同虚设。注册表是值成员，
        // Clear() 之后仍可安全查询「未清出去的保留项」。
        const int geometry_retained = geometry_asset_registry_.GetRetainedCount();

        if (geometry_retained != 0)
        {
            // 仍有几何侧保留项 ⇒ 池与模块都必须保留，整次关闭可重试。
            report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
            report.stage  = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
            report.reason = AnsiString("geometry retained by pool users: retained=") +
                            AnsiString::numberOf(geometry_retained);

            close_report_ = report;
            in_close_     = false;

            MLogWarningF(SceneRender,"GraphicsContext::Close：仍有 {} 项几何保留在共享顶点池上，未释放池（可重试）",
                        geometry_retained);
            return close_report_;
        }

        // 保留项归零 ⇒ 注册表与本上下文可以解绑。解绑必须放在残留检查**之后**：
        // 提前解绑会让下一轮关闭既没有池指针、也不再进入 Clear/泵，重试永远无法收敛。
        if (geometry_asset_registry_ready_)
        {
            geometry_asset_registry_.SetTargets(nullptr, nullptr);
            geometry_asset_registry_ready_ = false;
        }

        // 共享顶点池必须在模块销毁之前拆掉：池持 IBO 借用与 VertexAttribBuffer 句柄，最终交给
        // `BufferManager`（更早创建 ⇒ 在同一轮模块删除里也更早被删除）。
        // 只在静默已证明时在此释放；设备丢失路径的收敛点不同，由
        // TestGeometryPoolCloseGPU 的 G3 不变量守住「推迟状态不得带进析构」。
        if (geometry_manager && device && device->IsQuiesceProven())
            static_cast<GraphModule *>(geometry_manager)->Release();

        /* ── 命令单元所有者收敛（c06-bare-render-path）──────────────────────
         *
         * 交换链主帧的命令单元归属 `SwapchainRenderTarget`：它只在自己的帧边界
         * （`NextFrame()` → 等 fence → `TxRetireSubmittedSlots`，image 复用时
         * `ConfirmReset`）收回用途。不走进取图/提交/等待节奏的驱动方式
         * （裸 `world->Render`）永远到不了那里，于是下面的缓冲门会把这些命令单元
         * 报成「缓冲没收敛」——归因完全错位。
         *
         * 此处只**驱动所有者的关闭入口**，不替它推理：设备级静默已证明，正是所有者
         * 可以安全收敛的唯一时刻；收敛逻辑本身仍全在 `SwapchainRenderTarget` 里
         * （复用事务退休与命令单元重置同一套原语，无平行实现）。
         */
        if (device && device->IsQuiesceProven() && module_manager)
        {
            if (SwapchainModule *sc = module_manager->Get<SwapchainModule>())
            {
                if (::hgl::render::vulkan::SwapchainRenderTarget *sc_target = sc->GetRenderTarget())
                {
                    if (!sc_target->ConvergeCommandUsesForClose("gc-close"))
                    {
                        report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                        report.stage  = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
                        report.reason = "swapchain command uses not converged: "
                                        "owner close convergence reported residual uses";

                        close_report_ = report;
                        in_close_     = false;

                        MLogWarningF(SceneRender,"GraphicsContext::Close：交换链命令单元用途未收敛，未销毁任何模块（可重试）");
                        return close_report_;
                    }
                }
            }
        }

        if (env_manager)
            env_manager->DetachGpuResourcesForClose();
        if (global_ssbo_registry)
            global_ssbo_registry->DetachGlobalAddressesTableForClose();

        {
            buffer_lifecycle_.BeginClose();
            constexpr int kBufferRetireClosePumpLimit = 1024;

            for (int i = 0; i < kBufferRetireClosePumpLimit; ++i)
            {
                // RT-2：目标销毁可能仍压在延迟队列里，而目标内部的缓冲归下面这本
                // 生命周期簿管。必须先让目标真正回收（它的析构才会退役那些缓冲），
                // 否则本段永远等不到收敛。
                if (rt_manager)
                {
                    ::hgl::render::vulkan::TrackerCompletionOracle rt_oracle(device ? device->GetSubmissionTracker() : nullptr);
                    rt_manager->PumpRenderTargetRetirement(&rt_oracle);
                }

                PumpBufferRetirement();

                if (buffer_lifecycle_.IsClean() &&
                    buffer_holders_.LiveShareCount() == 0 &&
                    buffer_retire_ring_.PendingRetirementCount() == 0 &&
                    buffer_retire_ring_.WaitingBorrowCount() == 0)
                    break;
            }

            const uint32 lifecycle_pending = buffer_lifecycle_.PendingCount();
            const uint32 live_shares       = buffer_holders_.LiveShareCount();
            const uint32 retire_pending    = buffer_retire_ring_.PendingRetirementCount();
            const uint32 retire_waiting    = buffer_retire_ring_.WaitingBorrowCount();

            if (lifecycle_pending != 0 || live_shares != 0 ||
                retire_pending != 0 || retire_waiting != 0)
            {
                report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                report.stage  = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;

                AnsiString blockers;

                if (buffer_manager)
                    buffer_manager->DescribePendingLifecycleBlockers(blockers);

                report.reason = AnsiString("buffer lifecycle not converged: pending=") +
                                AnsiString::numberOf(lifecycle_pending) +
                                AnsiString(" shares=") + AnsiString::numberOf(live_shares) +
                                AnsiString(" retire_pending=") + AnsiString::numberOf(retire_pending) +
                                AnsiString(" retire_waiting=") + AnsiString::numberOf(retire_waiting) +
                                AnsiString(" [") + blockers + AnsiString("]");

                close_report_ = report;
                in_close_     = false;

                MLogWarningF(SceneRender,"GraphicsContext::Close：Buffer 生命周期未收敛，未销毁任何模块（可重试）：{}",
                            report.reason.c_str());
                return close_report_;
            }
        }

        // ── 资产侧退休收敛（rh7-production-retire-wiring）──────────────────
        // 同样必须在模块销毁之前：上传队列一亡，它名下的凭据身份就再也查不到。
        {
            constexpr int kAssetRetireClosePumpLimit = 1024;

            // SP-1：park 在凭据簿里的材质程序等的是「未来一次成功提交」，关闭路径上
            // 不会再有 —— 设备级静默已证明时用这条常设依据结清，未证明则保持阻塞。
            if (material_manager)
                material_manager->SettleParkedShaderProgramsOnClose(device && device->IsQuiesceProven());

            for (int i = 0; i < kAssetRetireClosePumpLimit; ++i)
            {
                if (PumpAssetRetirement() == 0)
                    break;
            }

            const int book_pending = credential_retire_book_.PendingCount();

            if (book_pending != 0)
            {
                // 残留请求仍然持有责任：整体 Clear 会把它抹掉，等于用「清空清单」
                // 冒充「逐条交接完成」。此处保守阻塞，宿主推进帧后可重试。
                report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                report.stage  = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
                report.reason = AnsiString("credential retire book not drained: pending=") +
                                AnsiString::numberOf(book_pending);

                close_report_ = report;
                in_close_     = false;

                MLogWarningF(SceneRender,"GraphicsContext::Close：凭据退休请求簿残留 {} 条，未销毁任何模块（可重试）",
                            book_pending);
                return close_report_;
            }
        }

        // ── 阶段 SealUseIndex：退休完成，关闭管理侧证据访问并排空在飞访问。
        // 必须在销毁模块（BufferManager 等）之前：否则并发/晚到的管理查询会在
        // 模块析构过程中取得证据访问。失败 ⇒ 不销毁任何模块，保留上下文可重试。
        //
        // 只有在**设备整体关闭**（提交准入已关闭）时才允许封设备级退休入口：
        // 独立关闭一个共享设备上的上下文不能剥夺其它上下文的证据访问。此类
        // 关闭的模块销毁边界依赖本上下文已封准入、退休簿已排空；整机关闭时
        // 再由设备阶段完成最终封门。
        report.stage = ::hgl::render::vulkan::DeviceCloseStage::SealUseIndex;

        if (device && !device->AreAdmissionsOpen() && !contributor_retire_)
        {
            const ::hgl::render::vulkan::DeviceCloseReport sealed = device->SealRetirementAccess(policy);

            if (!sealed.use_index_retirement_closed)
            {
                report.status              = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                report.stage               = ::hgl::render::vulkan::DeviceCloseStage::SealUseIndex;
                report.use_index_leases    = sealed.use_index_leases;
                report.use_index_in_flight = sealed.use_index_in_flight;
                report.reason              = sealed.reason;

                close_report_ = report;
                in_close_     = false;

                MLogWarningF(SceneRender,"GraphicsContext::Close：退休期管理访问未排空，未销毁任何模块（可重试）：{}",
                            report.reason.c_str());
                return close_report_;
            }

            report.use_index_retirement_closed = true;
        }
        else if (device && contributor_retire_)
        {
            MLogDebugF(SceneRender,"GraphicsContext::Close：设备驱动退休，推迟退休访问封门到设备 SealUseIndex 阶段");
        }
        else if (device)
        {
            MLogWarningF(SceneRender,"GraphicsContext::Close：设备仍在接收新工作（共享/独立上下文关闭），不封闭设备级退休访问；由整机关闭负责最终封门");
        }

        report.resources_retired = true;

        if (contributor_retire_)
        {
            report.status = ::hgl::render::vulkan::DeviceCloseStatus::ResourcesRetired;
            report.reason = "GPU resources retired; module destruction deferred until retirement access is sealed";
            close_report_ = report;
            contributor_resources_retired_ = true;
            in_close_ = false;
            return close_report_;
        }

        return DestroyRetiredDependents(report,false);

    }

    ::hgl::render::vulkan::DeviceCloseReport GraphicsContext::DestroyRetiredDependents(::hgl::render::vulkan::DeviceCloseReport report,bool device_driven)
    {
        // ── 阶段 DestroyDependents：GPU 依赖资源已退休，才可以销毁模块与池。
        report.stage = ::hgl::render::vulkan::DeviceCloseStage::DestroyDependents;

        // 先摘掉描述符侧对采样器句柄的引用，再销毁持有它们的模块。
        // 反过来的顺序（module_manager 先走 ⇒ SamplerManager 销毁 VkSampler，
        // 之后才拆 bindless 描述符基础设施）违反「描述符仍可能引用该采样器期间
        // 不得销毁」的约束（rh7-sampler-retire）。
        if (bindless_texture_manager_)
        {
            // c23-descriptors：停生产者必须早于拆描述符基础设施。
            // 此后任何 RegisterTexture/AllocateHandle 都 fail-closed，不会在缓冲
            // 即将被拆掉时铸造出一个立刻失效的 handle。
            bindless_texture_manager_->CloseAdmission();
            bindless_texture_manager_->ClearSamplerHandles();
        }

        // R2-b / c-share-close：所有共享份额域必须在销毁模块**之前**归零。
        // 模块销毁会整表回收身份，之后无法再区分「已归还待退休」与「真的没归还」，
        // 只能在台账里看到一堆无法判定的记录。因此在唯一可判定时机做一次门：
        // 任一域仍有在世份额 ⇒ Blocked 保活，不销毁任何模块。
        {
            const uint32 live_buffer_shares      = buffer_holders_.LiveShareCount();
            const uint32 live_texture_shares     = texture_holders_.LiveShareCount();
            const uint32 live_material_data      = material_data_holders_.LiveShareCount();
            const uint32 live_primitive_shares   = primitive_holders_.LiveShareCount();
            const uint32 live_model_templates    = model_template_holders_.LiveShareCount();

            if (live_buffer_shares != 0 || live_texture_shares != 0 ||
                live_material_data != 0 || live_primitive_shares != 0 ||
                live_model_templates != 0)
            {
                report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                report.stage  = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
                report.reason = AnsiString("resource consumers still hold shares: buffer=") +
                                AnsiString::numberOf(live_buffer_shares) +
                                AnsiString(" texture=") + AnsiString::numberOf(live_texture_shares) +
                                AnsiString(" material_data=") + AnsiString::numberOf(live_material_data) +
                                AnsiString(" primitive=") + AnsiString::numberOf(live_primitive_shares) +
                                AnsiString(" model_template=") + AnsiString::numberOf(live_model_templates);

                close_report_ = report;
                in_close_     = false;

                MLogWarningF(SceneRender,"GraphicsContext::Close：仍有消费者份额在世（{}），未销毁任何模块（可重试）", report.reason.c_str());
                return close_report_;
            }
        }

        // R1-a：上传队列必须**先证明静默**才能释放它的命令缓冲、传输环与在飞 staging。
        // 这一步放在销毁模块之前：未证明 ⇒ 整套模块、纹理与资产原样保留，关闭可重试。
        // 过去把这件事留给 `~GpuUploadQueue`，等于要求析构完成不可失败的清理。
        if (tex_manager)
        {
            if (tex_manager->CloseUploadQueueForShutdown() == GpuUploadQueue::CloseResult::BlockedNotProven)
            {
                report.status = ::hgl::render::vulkan::DeviceCloseStatus::Blocked;
                report.stage  = ::hgl::render::vulkan::DeviceCloseStage::RetireResources;
                report.reason = "upload queue close could not prove device idle: "
                                "command buffers and in-flight staging are retained";

                close_report_ = report;
                in_close_     = false;

                MLogWarningF(SceneRender,"GraphicsContext::Close：上传队列静默未证明，未销毁任何模块（可重试）");
                return close_report_;
            }
        }

        MLogDebugF(SceneRender,"GraphicsContext::Shutdown() - 正在销毁 GraphModuleManager");
        // GraphModuleManager destructor will call Release() on all modules automatically
        // This ensures proper cleanup order
        SAFE_CLEAR(module_manager)
        MLogDebugF(SceneRender,"GraphicsContext::Shutdown() - GraphModuleManager 已销毁");

        // Clear all manager pointers (they're owned by module_manager)
        rp_manager = nullptr;
        tex_manager = nullptr;
        rt_manager = nullptr;
        material_manager = nullptr;
        buffer_manager = nullptr;
        sampler_manager = nullptr;
        geometry_manager = nullptr;
        resource_domain_manager = nullptr;
        global_ssbo_registry = nullptr;
        env_manager = nullptr;

        SAFE_CLEAR(bindless_texture_manager_)

        // 设备级追踪存活诊断不能放在模块析构附近：BufferManager 早于 Texture/Shader/
        // RenderPass 等模块释放，而提交环的 fence 与显存池 Chunk 还会刻意保活到设备
        // 关闭闸门（见 DeviceRuntimeState::CloseVkObjects）。最终唯一权威检查点是
        // Device::~Device() 在 tracker / memory pool 拆除后执行的 DumpTrackedObjects。

        // 本树已退休完毕：从设备注销贡献者，避免设备后续阶段再回调一棵拆完的树。
        // 以 registered 位为准（而不是 `device` 是否为空）：注销过一次就不再假装注销成功。
        if (close_contributor_registered_)
        {
            if (device && !device_driven)
                device->UnregisterCloseContributor(this);
            close_contributor_registered_ = false;
        }

        // 关闭已走到终态：封口本上下文的份额注册表，把仍存在的待交接/孤儿责任
        // 转入持久台账，并**只读快照**本 owner 尚未履行的责任。台账不是退休：
        // 记录必须留在台账里，直到管理侧真的履行了那份归还义务。
        //
        // 关闭期协议（c-share-close）：
        //   ① 上面已经证明各域 `live_shares == 0`；
        //   ② 模块已销毁 ⇒ 各域身份全部失效 ⇒ 先 `ReapStalePendingReturns()` 清掉
        //      「最后一份已归还、只等按凭据退休」的待交接镜像；
        //   ③ 再 `SealAndTransferResponsibility()`：此后仍剩的记录才是真的
        //      无人归还（或跨线程越界丢失），必须如实进台账。
        // ②③ 的顺序不可交换：先封口就失去「身份是否已死」的判据，会把已归还的
        // 记录当成未履行责任（LoadGeometry/LoadModel 曾因此各报 3 条假阳性）。
        uint32 own_orphans = 0;
        uint32 unknown_orphans = 0;
        bool   orphan_query_ok = true;

        if (!report.device_lost)
        {
            // 各域的最后归还责任：模块已销毁 ⇒ 身份必然失效，先清掉「身份已死」的
            // 待交接记录，再把剩余责任转入台账。顺序不可交换。
            texture_holders_.ReapStalePendingReturns();
            material_data_holders_.ReapStalePendingReturns();
            primitive_holders_.ReapStalePendingReturns();
            model_template_holders_.ReapStalePendingReturns();

            texture_holders_.SealAndTransferResponsibility();
            material_data_holders_.SealAndTransferResponsibility();
            primitive_holders_.SealAndTransferResponsibility();
            model_template_holders_.SealAndTransferResponsibility();

            buffer_holders_.SealAndTransferResponsibility();

            auto &ledger = ResourceHolderOrphanLedger<BufferTag>::Instance();

            ValueArray<ResourceHolderOrphanLedger<BufferTag>::OrphanRecord> orphans;
            orphan_query_ok = ledger.SnapshotFor(buffer_holders_.OwnerID(), &orphans, &own_orphans);

            for (int i = 0; i < orphans.GetCount(); ++i)
            {
                MLogErrorF(SceneRender,"[CLOSE] 未履行的份额归还责任（owner={}）：handle={}/{} serial={} index={}",
                            static_cast<unsigned long long>(buffer_holders_.OwnerID()),
                            static_cast<unsigned long long>(orphans[i].handle.LowWord()),
                            static_cast<unsigned long long>(orphans[i].handle.HighWord()),
                            static_cast<unsigned long long>(orphans[i].serial),
                            orphans[i].index);
            }

            if (!orphan_query_ok)
                MLogErrorF(SceneRender,"[CLOSE] 孤儿台账快照失败：责任状态不可判定，不得判定干净");

            if (own_orphans != 0)
                MLogErrorF(SceneRender,"[CLOSE] 本上下文仍有 {} 条份额归还责任无人履行（注册表已封口，资源已退休也不能据此判定干净）", own_orphans);

            // 关闭入口已拒绝「存在无法归因溢出」的上下文；这里再采一次是因为
            // 关闭过程本身可能产生新的晚到溢出。
            unknown_orphans = ledger.UnattributedCount();

            if (unknown_orphans != 0)
                MLogErrorF(SceneRender,"[CLOSE] 孤儿台账在关闭期间出现无法归因的溢出 {} 条（这些责任没有承接者）", unknown_orphans);
        }

        if (!orphan_query_ok || own_orphans != 0 || unknown_orphans != 0)
        {
            // 不可恢复的遗留责任：不得报告终态成功。资源已退休的事实由调用方
            // 另行审计，关闭结果必须如实说明责任没有履行完。
            report.status = ::hgl::render::vulkan::DeviceCloseStatus::Error;
            report.stage  = ::hgl::render::vulkan::DeviceCloseStage::DestroyDependents;
            report.reason = orphan_query_ok
                ? (AnsiString("unfulfilled share responsibility: own=") +
                   AnsiString::numberOf(own_orphans) +
                   AnsiString(" unattributed=") +
                   AnsiString::numberOf(unknown_orphans))
                : AnsiString("orphan ledger snapshot unavailable; responsibility not decidable");
        }
        else
        {
            report.status = (report.device_lost || (GetDevAttr() && GetDevAttr()->vk_closed))
                                ? ::hgl::render::vulkan::DeviceCloseStatus::DeviceLostFinalized
                                : ::hgl::render::vulkan::DeviceCloseStatus::Closed;
            report.stage = ::hgl::render::vulkan::DeviceCloseStage::DestroyDependents;
            report.reason.Clear();
        }

        close_report_ = report;
        in_close_ = false;

        MLogInfoF(SceneRender,"GraphicsContext::Close：完成 status={} 拒绝新建={} 拒绝退休={}（{}）",
                 static_cast<int>(close_report_.status),
                 GetRefusedAdmissionCount(), GetRefusedRetirementCount(),
                 close_report_.ToString().c_str());
        return close_report_;
    }

    void GraphicsContext::Shutdown()
    {
        // 关闭前先把「借用已归还」的推迟载荷收干净：不做这一步，Close 的成功路径
        // 会把它们留到模块析构的违约兜底里（那只会报泄漏，不会再回收）。
        if (close_dependents_.IsEmpty())
            DrainDeferredResources();

        const ::hgl::render::vulkan::DeviceCloseReport report = Close();
        if (!report.IsTerminalSuccess())
        {
            // 空返回适配层：外部调用点（AppFramework / ECSContext / 析构）无需改动，
            // 但 Blocked 必须留在日志里 —— 它是「资源被有意保活」的事实，不是失败静默。
            MLogErrorF(SceneRender,"GraphicsContext::Shutdown：关闭未达终态，资源已保留：{}",
                      report.ToString().c_str());
        }

        // Shutdown 之后重新注册的回调仍需在再次 Shutdown / 析构时释放
        // （TestGraphicsContextShutdownCallbacks 的既有语义）。
        if (IsClosed() && shutdown_callbacks_.GetCount() > 0)
        {
            for (auto callback : shutdown_callbacks_)
                callback();
            shutdown_callbacks_.Clear();
        }
    }

    void GraphicsContext::DrainDeferredResources()
    {
        // 只收割「借用已全部归还」的推迟载荷；借用未归还的对象停留在槽表里，
        // 不会被这里碰到。因此本函数在任何位置调用都不会提前销毁在借用中的资源。
        if (rp_manager)
            rp_manager->DrainDeferredDestroy();

        if (rt_manager)
            rt_manager->DrainDeferredTargets();

        // 字体数据源是**进程级**缓存（不属任何 GraphicsContext），但它的推迟表同样需要一个
        // 统一的收割点。这里在同一个帧边界收割：函数只取走「借用已全部归还」的载荷，
        // 借用中的停留原地，因此在任何位置调用都不会提前销毁在用数据源（rh7-font-retire）。
        DrainFontSourceDestroy();

        // ── 帧边界一致快照（rh8-snapshots）────────────────────────────────
        //
        // 借用归还与推迟收割都发生在槽表内部，那里拿不到账本；在归还点逐次发布会让
        // 代价随借用次数线性增长。约定「归还后不发布」，由这里统一重读一次已登记
        // 发布者的槽表统计 —— 读到的是「本帧收割做完」之后的同一时刻状态。
        GetResourceTelemetryLedger().RefreshAll();
    }

    void GraphicsContext::OnResize(const VkExtent2D &extent)
    {
        if (!module_manager)
            return;

        // 通知所有模块窗口大小改变
        if (rp_manager) rp_manager->OnResize(extent);
        if (tex_manager) tex_manager->OnResize(extent);
        if (rt_manager) rt_manager->OnResize(extent);
        if (material_manager) material_manager->OnResize(extent);
        if (buffer_manager) buffer_manager->OnResize(extent);
        if (sampler_manager) sampler_manager->OnResize(extent);
        if (geometry_manager) geometry_manager->OnResize(extent);
    }

    ::hgl::render::vulkan::DeviceRuntimeState *GraphicsContext::GetDevAttr() const
    {
        return device ? device->GetDevAttr() : nullptr;
    }

    ::hgl::render::vulkan::PhysicalDevice *GraphicsContext::GetPhyDevice() const
    {
        return device ? const_cast<::hgl::render::vulkan::PhysicalDevice *>(device->GetPhyDevice()) : nullptr;
    }

    const ::hgl::mtl::contract::PhysicalDeviceProfileLite *GraphicsContext::GetPhysicalDeviceProfile() const
    {
        auto *pd = GetPhyDevice();
        return pd ? &pd->GetPhysicalDeviceProfile() : nullptr;
    }

    VkDevice GraphicsContext::GetVkDevice() const
    {
        return device ? device->GetDevice() : VK_NULL_HANDLE;
    }

    static void BindGlobalDescriptorsInternal(VkCommandBuffer cmd_buf,
                                              VkPipelineLayout layout,
                                              VkPipelineBindPoint bind_point,
                                              ::hgl::render::vulkan::Device *device,
                                              ::hgl::render::vulkan::BindlessTextureManager *bindless_mgr)
    {
        auto *attr = device ? device->GetDevAttr() : nullptr;
        const bool use_desc_buffer = device && device->IsDescriptorBufferActive();

        if (use_desc_buffer && attr && attr->cmd_bind_descriptor_buffers)
        {
            uint32_t bindless_buffer_index = 0;
            VkDescriptorBufferBindingInfoEXT binding_infos[2]{};
            uint32_t buffer_count = 0;

            if (bindless_mgr && bindless_mgr->IsValid())
            {
                bindless_buffer_index = buffer_count;
                auto &b = binding_infos[buffer_count++];
                b.sType   = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT;
                b.pNext   = nullptr;
                b.address = bindless_mgr->GetDescriptorBufferAddress();
                b.usage   = VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT
                          | VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT;
            }

            if (buffer_count > 0)
            {
                attr->cmd_bind_descriptor_buffers(cmd_buf, buffer_count, binding_infos);
            }

            if (bindless_mgr && bindless_mgr->IsValid())
            {
                bindless_mgr->BindOffsetToCmd(cmd_buf,
                                              layout,
                                              static_cast<uint32_t>(::hgl::render::DescriptorSetType::Bindless),
                                              bindless_buffer_index,
                                              bind_point);
            }
        }
        else
        {
            // 传统 DescriptorPool 双轨回退路径 (如 RenderDoc 环境或不支持 DescriptorBuffer 的设备)
            if (bindless_mgr && bindless_mgr->IsValid())
            {
                bindless_mgr->BindToCmd(cmd_buf,
                                        layout,
                                        static_cast<uint32_t>(::hgl::render::DescriptorSetType::Bindless),
                                        bind_point);
            }
        }
    }

    void GraphicsContext::BindGlobalDescriptorSets(::hgl::render::vulkan::RenderCmdBuffer *cmd, VkPipelineLayout layout)
    {
        if (!cmd || cmd->global_sets_bound)
            return;

        BindGlobalDescriptorsInternal(*cmd, layout, VK_PIPELINE_BIND_POINT_GRAPHICS,
                                      device, GetBindlessTextureManager());

        cmd->global_sets_bound = true;
    }

    void GraphicsContext::BindGlobalDescriptorSets(::hgl::render::vulkan::ComputeCmdBuffer *cmd, VkPipelineLayout layout)
    {
        if (!cmd || cmd->global_sets_bound)
            return;

        BindGlobalDescriptorsInternal(*cmd, layout, VK_PIPELINE_BIND_POINT_COMPUTE,
                                      device, GetBindlessTextureManager());

        cmd->global_sets_bound = true;
    }

} // namespace hgl::scene
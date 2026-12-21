#include<hgl/log/LogModules.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/scene/module/ComputePipelineRetirementClose.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKObjectNameBuilder.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/vulkan/VKShaderModule.h>
#include<hgl/render/vulkan/VKShaderModuleMap.h>
#include<hgl/render/vulkan/pipeline/VKComputePipeline.h>
#include<hgl/render/contracts/ShaderStageDef.h>
// 生成器开关（`#if ULRE_ENABLE_SHADER_PROGRAM_BUILD`）的唯一定义处：ON 时头内默认 1，
// OFF 时 CMake 全局下发 0。必须显式包含，不能靠间接包含 —— 否则开发形态会
// 误判为 0，把 compute 的现编路径整条摘掉。
#include<hgl/common/RenderOptions.h>
#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
#include <hgl/ShaderCompilerAPI.h>
#endif
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/ShaderProgramCreatePrecheckAdapter.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/mtl/ShaderBufferSources.h>   // RootAddresses：本层声明 push constant 契约
#include<hgl/mtl/ShaderBuildContext.h>
#include<hgl/mtl/ShaderCreateInfo.h>
#include<hgl/mtl/ShaderArtifactStore.h>
#include<hgl/mtl/ShaderComputeProgramManifest.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/mtl/ShaderProgramBuildBackend.h>
#include<hgl/mtl/ShaderProgramManifestBackend.h>
#include<hgl/mtl/ShaderProgramManifestKey.h>
#include<hgl/mtl/ScenePassProfileResolver.h>
#include<hgl/mtl/ShaderCacheRoot.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/utf.h>
#include<cstdint>
#include<vector>
#include<cstdlib>
#include<cwchar>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::scene{

namespace
{
    bool ResolveMaterialForRequest(const ::hgl::mtl::MaterialBuildRequest &request,
                                             ::hgl::mtl::ResolvedMaterial &out_bmi)
    {
        // 唯一路径：领域契约 + 配方当场合成。
        if (::hgl::mtl::ResolveMaterialFromRecipe(request.recipe, out_bmi))
            return true;

        // 走到这里说明配方没有可用领域（`Custom` / 非法值）。`NormalizeRecipe` 本该
        // 在此之前就把它改写为保底领域配方；仍未改写 = 上游漏了规范化，必须出声。
        MLogErrorF(SceneModule,"[ShaderProgramManager] 配方无有效材质领域: recipe={} domain={} — 回退保底领域 {}",
                  request.recipe.recipe_name.c_str(),
                  ::hgl::mtl::GetMaterialDomainName(request.recipe.domain),
                  ::hgl::mtl::GetMaterialDomainName(::hgl::mtl::GetFallbackMaterialRule(::hgl::mtl::MaterialErrorKind::None).domain));

        ::hgl::mtl::MaterialRecipe fallback_recipe;
        if (!::hgl::mtl::BuildFallbackMaterialRecipe(fallback_recipe, ::hgl::mtl::MaterialErrorKind::MissingMaterialSource))
            return false;

        return ::hgl::mtl::ResolveMaterialFromRecipe(fallback_recipe, out_bmi);
    }

    bool ResolveRuntimePassProfileRequest(
        const ::hgl::mtl::ResolvedMaterial &definition,
        const ::hgl::mtl::MaterialBuildRequest &request,
        ::hgl::mtl::PassProfileRequest &out_request)
    {
        (void)request;
        if (out_request.profile_id == ::hgl::mtl::PassProfileID::Unknown)
        {
            MLogErrorF(SceneModule,"[ShaderProgramManager] Render template request is not caller-selected: id={}",
                definition.domain_name.c_str());
            return false;
        }

        if (::hgl::mtl::AppendMaterialPassProfileRoots(definition, out_request))
            return true;

        MLogErrorF(SceneModule,"[ShaderProgramManager] Render template request completion failed: id={}",
            definition.domain_name.c_str());
        return false;
    }

    void CreateShaderStageList(ValueArray<VkPipelineShaderStageCreateInfo> &shader_stage_list,::hgl::render::vulkan::ShaderModuleMap *shader_maps)
    {
        const ::hgl::render::vulkan::ShaderModule *sm;

        const int shader_count=shader_maps->GetCount();
        shader_stage_list.Resize(shader_count);

        VkPipelineShaderStageCreateInfo *p=shader_stage_list.GetData();

        for(auto [stage, module] : *shader_maps)
        {
            sm = module;
            mem_copy(p,sm->GetCreateInfo(),1);

            ++p;
        }
    }

    bool BuildShaderModulesFromCreateInfoMap(ShaderProgramManager *manager,
                                             const AnsiString &mtl_name,
                                             const ::hgl::mtl::ShaderCreateInfoMap &sci_map,
                                             const ::hgl::mtl::ShaderBuildContext *build_spec,
                                             ::hgl::render::vulkan::ShaderModuleMap *shader_maps,
                                             ::hgl::render::vulkan::ShaderProgram *mtl)
    {
        if (!manager || !shader_maps)
            return false;

        if (sci_map.GetCount() < 2)
            return false;

        for (int i=0;i<sci_map.GetCount();++i)
        {
            const ::hgl::mtl::ShaderCreateInfo *sci_ptr = sci_map.GetAt(i);

            if (!sci_ptr)
                return false;

            const ::hgl::render::ShaderStage stage = sci_ptr->GetShaderStage();
            const ::hgl::render::vulkan::ShaderModule *module = nullptr;
            ::hgl::mtl::ShaderArtifactStore *artifact_store =
                build_spec ? build_spec->GetArtifactStore() : nullptr;
            const ::hgl::mtl::ShaderStageKey *cache_key = nullptr;
            bool artifact_loaded = false;
            if (build_spec && build_spec->HasProgramLink())
            {
                const auto &link = build_spec->GetProgramLink();
                cache_key = stage == ::hgl::render::ShaderStage::Mesh
                    ? &link.mesh_stage : stage == ::hgl::render::ShaderStage::Fragment
                        ? &link.fragment_stage : stage == ::hgl::render::ShaderStage::Task
                            ? &link.task_stage : nullptr;
            }

            if (artifact_store && cache_key)
            {
                hgl::ValueArray<hgl::uint8> cached_spv;
                if (artifact_store->LoadStageSPV(*cache_key, cached_spv))
                {
                    artifact_loaded = true;
                    module = manager->CreateShaderModuleFromSPV(
                        *cache_key,
                        reinterpret_cast<const uint32_t *>(cached_spv.GetData()),
                        static_cast<size_t>(cached_spv.GetCount()));
                    if (!module)
                        MLogErrorF(SceneModule,"[ShaderProgramManager] failed to create Vulkan shader module from SPV: {}",
                                  cache_key->ToString().c_str());
                }
            }

            if (!module)
            {
                if (artifact_store
                 && artifact_store->GetCacheMode() == ::hgl::mtl::ShaderCacheMode::ReadOnly)
                {
                    if (artifact_loaded)
                    {
                        MLogErrorF(SceneModule,"[ShaderProgramManager] readonly SPV artifact is invalid or incompatible: {}",
                                  cache_key ? cache_key->ToString().c_str() : "<unknown>");
                    }
                    else
                    {
                        MLogErrorF(SceneModule,"[ShaderProgramManager] readonly shader artifact missing: {}",
                                  cache_key ? cache_key->ToString().c_str() : "<unknown>");
                    }

                    return false;
                }
                module = manager->CreateShaderModule(mtl_name, sci_ptr);
            }
            if (!module)
                return false;

            shader_maps->Add(module);
        }

        return true;
    }

    // 进程级单例。
    // 模式由环境变量 ULRE_SHADER_CACHE_MODE 控制：
    //   readonly —— 只读（发布形态：只接受缓存目录里已有的 SPV 产物，
    //              缓存 miss 即材质构建失败，用于验证缓存覆盖完整性）；
    //   默认 BuildIfMissing（开发形态：命中免编译，未命中编译后回填）。
    // 缓存 key 含 GLSL 源码/资源契约/编译器 profile 哈希，任何输入变化自然
    // miss 并覆盖旧条目；损坏文件因 header/payload 哈希校验失败按 miss 处理。
    // ReadOnly 的 miss 硬失败（FinalizeShaderBuildContext 返回 false）是设计
    // 行为——发布前必须先把全部变体的 SPV 写入缓存目录。
    ::hgl::mtl::ShaderArtifactStore *GetRuntimeShaderArtifactStore()
    {
        static const OSString cache_root = ::hgl::mtl::GetShaderCacheRootPath();
        static const bool readonly_mode = []()
        {
            const AnsiString mode = hgl::debug::ConfigString("shader","cache_mode","ULRE_SHADER_CACHE_MODE","");
            return mode == "readonly" || mode == "ro";
        }();
        static ::hgl::mtl::ShaderArtifactStore store(
            cache_root,
            readonly_mode
                ? ::hgl::mtl::ShaderCacheMode::ReadOnly
                : ::hgl::mtl::ShaderCacheMode::BuildIfMissing);
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            if (cache_root.IsEmpty())
            {
                MLogWarningF(SceneModule,"[ShaderProgramManager] shader SPV cache disabled: cannot resolve cache root");
            }
            else if (ULRE_DEBUG_ON(Program))
            {
                const U8String root_utf8 = ToU8String(cache_root);
                MLogInfoF(SceneModule,"[ShaderProgramManager] shader SPV cache root={} (mode={})",
                         root_utf8.c_str(),
                         readonly_mode ? "ReadOnly" : "BuildIfMissing");
            }
        }
        return &store;
    }

}//namespace

bool SelectCurrentScenePassProfileRequest(
    const ::hgl::mtl::ResolvedMaterial &definition,
    const ::hgl::mtl::MaterialBuildRequest &request,
    ::hgl::mtl::PassProfileRequest &out_request)
{
    // 路由与 ambient 覆盖只有一份实现(ShaderGen),运行时与离线回归共用,
    // 避免 SceneGraph / 工具 / 测试各自复制判定逻辑而逐渐分叉。
    // ambient provider 由环境层给（request.ambient_module_name），不是材质数据。
    return ::hgl::mtl::SelectScenePassProfileRequest(
        definition, request.shader_program_purpose, request.recipe,
        out_request, request.ambient_module_name);
}

GRAPH_MODULE_CONSTRUCT(ShaderProgramManager)
    , shader_program_retire_ring_(shader_program_slots, shader_program_retirement_, false)
    , compute_pipeline_retire_ring_(compute_pipeline_slots, compute_pipeline_retirement_, false)
{
    // compute 管线身份表：独立注册域 ⇒ 管理器重建后旧句柄必然解析失败，
    // 不会在同址新表里静默命中另一条管线（rh4-compute-pipeline）。
    compute_pipeline_slots.BindDomain(
        GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));

    // 材质程序身份表：独立注册域 ⇒ 管理器重建后旧句柄必然解析失败，
    // 不会在同址新表里静默命中另一个程序（rh7-program-retire）。
    shader_program_slots.BindDomain(
        GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::ShaderProgram)));
}

void ShaderProgramManager::TraceProgramEvent(const char *stage,
                                              const ShaderProgramHandle handle,
                                              const ::hgl::render::vulkan::ShaderProgram *mtl,
                                              const char *detail) const
{
    const uint32 borrows = handle.IsValid() ? shader_program_slots.BorrowCountOf(handle) : 0u;
    const bool alive = handle.IsValid() && shader_program_slots.IsAlive(handle);
    const char *name = mtl ? mtl->GetName().c_str() : "<null>";

    MLogVerboseF(SceneModule,"[ShaderProgramLifecycle] {} handle={}:{} ptr=0x{:x} borrow={} alive={} name={}{}{}",
                stage ? stage : "?",
                handle.Index(),
                handle.Generation(),
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mtl)),
                borrows,
                alive ? 1u : 0u,
                name,
                detail ? " " : "",
                detail ? detail : "");
}

::hgl::render::vulkan::ShaderProgram *ShaderProgramManager::TraceProgramDelete(const char *stage,
                                                        const ShaderProgramHandle handle,
                                                        ::hgl::render::vulkan::ShaderProgram *mtl) const
{
    TraceProgramEvent(stage, handle, mtl);
    return mtl;
}

void ShaderProgramManager::Release()
{
    // 材质程序（rh7-program-retire）：管理器是唯一所有者。
    //
    // 先丢弃环内仍在等完成证明的载荷（销毁授权归环的 PayloadLedger，恰好一次），
    // 再走原子「准入关闭 + 载荷移交」收干仍存活的程序。旧实现只有一句
    // 「清空引用计数表」：它无条件 delete 全部值，会把正在被借用、以及已交给
    // 退役环保活的实例当场删掉（UAF / 与环双释放）。
    {
        MLogVerboseF(SceneModule,"[ShaderProgramLifecycle] manager_release begin live={} borrowed_slots={} pending_retire={} cache={} variant_cache={}",
                    static_cast<uint32>(shader_program_slots.GetStats().live_count),
                    shader_program_slots.BorrowedSlotCount(),
                    PendingShaderProgramRetirementCount(),
                    shader_program_cache.GetCount(),
                    variant_program_cache.GetCount());

        const int discarded = shader_program_retire_ring_.DiscardAll();
        if (discarded > 0)
        {
            MLogNoticeF(SceneModule,"[ShaderProgramManager] 关停时丢弃 {} 个待完成退役的材质程序", discarded);
        }

        ShaderProgramSlotMap::CloseBlockers blockers;
        ValueArray<::hgl::render::vulkan::ShaderProgram *> alive;

        const ShaderProgramSlotMap::CloseResult result =
            shader_program_slots.TryCloseAndTakeAlive(alive, nullptr, &blockers);

        MLogVerboseF(SceneModule,"[ShaderProgramLifecycle] manager_release close_result={} handed_alive={} blocked_borrows={}",
                    static_cast<int>(result),
                    alive.GetCount(),
                    blockers.borrow_slots);

        for (int i = 0; i < alive.GetCount(); ++i)
        {
            MLogVerboseF(SceneModule,"[ShaderProgramLifecycle] manager_release delete_alive ptr=0x{:x} name={}",
                        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(alive[i])),
                        alive[i] ? alive[i]->GetName().c_str() : "<null>");
            delete alive[i];
        }

        if (result == ShaderProgramSlotMap::CloseResult::BlockedByUses)
        {
            shader_program_slots.VisitBorrowedSlots(
                [](const ShaderProgramHandle h,
                   const ::hgl::render::vulkan::ShaderProgram *payload,
                   const uint32 borrow_count,
                   const bool slot_alive,
                   const bool release_pending)
                {
                    MLogWarningF(SceneModule,"[ShaderProgramLifecycle] leaked_borrow handle={}:{} ptr=0x{:x} borrow={} alive={} release_pending={} name={}",
                                h.Index(),
                                h.Generation(),
                                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(payload)),
                                borrow_count,
                                slot_alive ? 1u : 0u,
                                release_pending ? 1u : 0u,
                                payload ? payload->GetName().c_str() : "<null>");
                });

            MLogWarningF(SceneModule,"[ShaderProgramManager] 关闭时仍有 {} 个材质程序被借用；余下载荷按 fail-closed 保留（不 UAF，仅关停期泄漏）",
                        blockers.borrow_slots);
        }

        DrainDeferredShaderPrograms();

        // SP-1：park 进凭据簿的程序已由上面的原子关闭统一收回，簿里的记录随之
        // 失去意义（派发端随上下文关闭）。逐条摘除，避免关闭报告里留下假残留。
        if (credential_retire_book)
        {
            const ValueArray<ShaderProgramHandle> &parked =
                credential_retire_book->ShaderProgramRequests();
            const int parked_count = parked.GetCount();

            for (int i = parked_count - 1; i >= 0; --i)
                credential_retire_book->RemoveShaderProgramAt(i);

            if (parked_count > 0)
                MLogNoticeF(SceneModule,"[ShaderProgramManager] 关停时结清 {} 条已 park 的材质程序退休请求",
                           parked_count);
        }
    }

    shader_program_cache.Clear();
    variant_program_cache.Clear();

    // compute 管线（rh4-compute-pipeline）：管理器是唯一所有者。
    //
    // 必须先回收管线、再销毁 ShaderModule 与 layout —— 管线依赖两者；
    // 关闭走原子「准入关闭 + 载荷移交」，借用中的载荷按 fail-closed 保留
    // （宁可关停期泄漏，也不 UAF）。旧实现完全不管这些管线，等 VkDevice 销毁时
    // 由驱动报 VUID-05137。
    {
        MLogVerboseF(SceneModule,"[ShaderProgramManager] compute close live={} pending={}",
                    GetComputePipelineLiveCount(),PendingComputePipelineRetirementCount());

        // 已退役但仍在队列里排队的载荷，必须在关闭点兑现：队列只是函数指针回调，
        // 而退役环析构只摘除授权登记、不销毁载荷 —— 不在这里回收就是永久泄漏。
        // 越过「完成证明」的唯一授权是设备静默，且记录必须属于当前代设备。
        // 任一前提不成立就整段 fail-closed 保留（宁漏不 UAF），但绝不能因此跳过
        // 后续的槽表关闭：那会让仍在槽表里的管线失去唯一一次释放机会。
        bool queued_settled=true;

        if (compute_pipeline_retirement_.PendingCount()!=0
            || compute_pipeline_retire_ring_.WaitingBorrowCount()!=0)
        {
            ::hgl::render::vulkan::Device *device=GetDevice();
            const ::hgl::render::vulkan::DeviceRuntimeState *attr=device?device->GetDevAttr():nullptr;
            ValueArray<::hgl::render::vulkan::DeferredRetirementQueue::Record> pending;

            const detail::ComputeRetirementCloseDrainResult drain_result =
                detail::DrainComputeRetirementQueueAtClose(
                    compute_pipeline_retirement_,
                    device && device->IsQuiesceProven(),
                    attr ? attr->device_generation : 0,
                    pending);

            switch (drain_result)
            {
                case detail::ComputeRetirementCloseDrainResult::DeviceNotQuiesced:
                    MLogErrorF(SceneModule,"[ShaderProgramManager] compute retirement retained: device quiesce not proven");
                    queued_settled=false;
                    break;
                case detail::ComputeRetirementCloseDrainResult::ForeignDeviceGeneration:
                    MLogErrorF(SceneModule,"[ShaderProgramManager] compute retirement retained: foreign device token");
                    queued_settled=false;
                    break;
                case detail::ComputeRetirementCloseDrainResult::Pumping:
                    MLogErrorF(SceneModule,"[ShaderProgramManager] compute retirement retained: retirement pump is active");
                    queued_settled=false;
                    break;
                case detail::ComputeRetirementCloseDrainResult::Drained:
                    // Queue wrappers may already be gone. Device quiescence, not a
                    // fabricated per-submission completion, authorizes these callbacks.
                    for (const auto &record:pending)
                        record.release(record.owner,record.payload);

                    MLogNoticeF(SceneModule,"[ShaderProgramManager] released {} quiesced compute retirements",
                               pending.GetCount());
                    break;
            }
        }

        ComputePipelineSlotMap::CloseBlockers blockers;
        ValueArray<::hgl::render::vulkan::ComputePipeline *> alive;

        /* 身份必须在槽表关闭**之前**收集：关闭后 `FindHandle` 不再返回旧句柄，
         * 之后的 `ForgetComputePipelineUses` 会静默失效，索引里留下永远不会被
         * 没收的登记（与通道/纹理/缓冲同一类缺口）。 */
        ValueArray<ComputePipelineHandle> use_handles;
        uint32 unproven_uses = 0;

        compute_pipeline_slots.VisitAliveHandles(
            [&use_handles, &unproven_uses, this](const ComputePipelineHandle handle)
            {
                use_handles.Add(handle);

                if (HasUnprovenComputePipelineUses(handle))
                    ++unproven_uses;
            });

        if (unproven_uses != 0)
        {
            // 关闭时设备已静默，物理销毁是安全的；但「整体关闭绕过逐管线证据门」
            // 这一事实必须可见，不得静默当成干净。
            MLogErrorF(SceneModule,"[ShaderProgramManager] 关闭时仍有 {} 条 compute 管线带着未证明的在飞用途；整体关闭绕过了逐管线证据门", unproven_uses);
        }

        const ComputePipelineSlotMap::CloseResult result =
            compute_pipeline_slots.TryCloseAndTakeAlive(alive, nullptr, &blockers);

        // 身份随载荷一起消失：注销索引登记（关闭后仍可安全调用，句柄按值携带）。
        for (int i = 0; i < use_handles.GetCount(); ++i)
            ForgetComputePipelineUses(use_handles[i]);

        MLogVerboseF(SceneModule,"[ShaderProgramManager] compute close result={} alive={} borrows={}",
                    (int)result,alive.GetCount(),blockers.borrow_slots);
        for (int i = 0; i < alive.GetCount(); ++i)
            delete alive[i];

        if (result == ComputePipelineSlotMap::CloseResult::BlockedByUses)
        {
            MLogWarningF(SceneModule,"[ShaderProgramManager] 关闭时仍有 {} 条 compute 管线被借用；余下载荷按 fail-closed 保留（不 UAF，仅关停期泄漏）",
                        blockers.borrow_slots);
        }

        DrainDeferredComputePipelines();

        // 队列兑现后，授权表里不该再有任何本环名下、未销毁的载荷；真有则说明
        // 上面的路径漏了一类，直接回收比留给设备销毁更可归因。
        if (queued_settled)
        {
            const int discarded=compute_pipeline_retire_ring_.DiscardAll();

            if (discarded>0)
                MLogWarningF(SceneModule,"[ShaderProgramManager] compute close discarded {} unreclaimed retired pipelines",
                            discarded);
        }
    }

    ValueArray<::hgl::render::vulkan::ShaderModule *> shader_modules;
    shader_module_cache.GetValues(shader_modules);
    for (int i = 0; i < shader_modules.GetCount(); ++i)
    {
        delete shader_modules[i];
    }
    shader_module_cache.Clear();

    // 共享全局 pipeline layout 由本模块惰建拥有，材质（及以其创建的管线）
    // 清理完毕后在此销毁；否则会泄漏至 vkDestroyDevice（VUID-05137）。
    // VkPipelineLayout 与 VkPipeline 同为 VkDevice 的 child，先于管线销毁合法。
    if (shared_pipeline_layout_ != VK_NULL_HANDLE)
    {
        if (::hgl::render::vulkan::Device *device = GetDevice())
        {
            vkDestroyPipelineLayout(device->GetDevice(), shared_pipeline_layout_, nullptr);
            // 布局在 _DEBUG 经 DebugUtils::SetPipelineLayout 登记追踪；裸销毁必须
            // 配套注销，否则追踪表留下残影，设备销毁时误报「存活 Vk 对象」。
            device->UntrackObject(VK_OBJECT_TYPE_PIPELINE_LAYOUT,
                                  (uint64_t)(uintptr_t)shared_pipeline_layout_);
        }

        shared_pipeline_layout_ = VK_NULL_HANDLE;
    }
}

const ::hgl::render::vulkan::ShaderModule *ShaderProgramManager::CreateShaderModule(const AnsiString &sm_name,const ::hgl::mtl::ShaderCreateInfo *sci)
{
    ::hgl::render::vulkan::Device *device = GetDevice();
    if(!device)return(nullptr);
    if(sm_name.IsEmpty())return(nullptr);

    ::hgl::render::vulkan::ShaderModule *sm = shader_module_cache.FindName(sci->GetShaderStage(), sm_name);
    if(sm)
        return sm;

    sm=device->CreateShaderModule((VkShaderStageFlagBits)sci->GetShaderStage(),sci->GetSPVData(),sci->GetSPVSize());

    if(!sm)
        return(nullptr);

    shader_module_cache.AddName(sci->GetShaderStage(), sm_name, sm);

    #ifdef _DEBUG
        {
            ::hgl::render::vulkan::DebugUtils *du=device->GetDebugUtils();

            if(du)
            {
                AnsiString shader_name = "Shader:" + sm_name + AnsiString(":") + ::hgl::render::GetShaderStageName((VkShaderStageFlagBits)sci->GetShaderStage());
                du->SetShaderModule(*sm, shader_name);
            }
        }
    #endif//_DEBUG

    return sm;
}

const ::hgl::render::vulkan::ShaderModule *ShaderProgramManager::CreateShaderModule(const ::hgl::mtl::ShaderStageKey &key,
                                                             const ::hgl::mtl::ShaderCreateInfo *sci)
{
    if (!sci || key.stage != sci->GetShaderStage())
        return nullptr;

    return CreateShaderModule(key.ToString(), sci);
}

const ::hgl::render::vulkan::ShaderModule *ShaderProgramManager::CreateShaderModuleFromSPV(const AnsiString &sm_name,
                                                                const VkShaderStageFlagBits stage,
                                                                const uint32_t *spv_data,
                                                                const size_t spv_size)
{
    ::hgl::render::vulkan::Device *device = GetDevice();
    if(!device)return(nullptr);
    if(sm_name.IsEmpty())return(nullptr);
    if(!spv_data||spv_size==0)return(nullptr);

    ::hgl::render::vulkan::ShaderModule *sm = shader_module_cache.FindName(static_cast<::hgl::render::ShaderStage>(stage), sm_name);
    if(sm)
        return sm;

    sm=device->CreateShaderModule(stage,spv_data,spv_size);

    if(!sm)
        return(nullptr);

    shader_module_cache.AddName(static_cast<::hgl::render::ShaderStage>(stage), sm_name, sm);

    #ifdef _DEBUG
        {
            ::hgl::render::vulkan::DebugUtils *du=device->GetDebugUtils();

            if(du)
            {
                AnsiString shader_name = "Shader:" + sm_name + AnsiString(":") + ::hgl::render::GetShaderStageName(stage);
                du->SetShaderModule(*sm, shader_name);
            }
        }
    #endif//_DEBUG

    return sm;
}

const ::hgl::render::vulkan::ShaderModule *ShaderProgramManager::CreateShaderModuleFromSPV(const ::hgl::mtl::ShaderStageKey &key,
                                                                     const uint32_t *spv_data,
                                                                     const size_t spv_size)
{
    return CreateShaderModuleFromSPV(key.ToString(),
                                     static_cast<VkShaderStageFlagBits>(key.stage),
                                     spv_data,
                                     spv_size);
}

// ── compute：两条来源（现编 GLSL / 查表预烘焙 SPV）共用一个管线尾段 ─────────────

const ::hgl::render::vulkan::ShaderModule *ShaderProgramManager::CreateComputeShaderModule(const AnsiString &shader_module_name,
                                                                    const AnsiString &glsl_source,
                                                                    const uint32_t push_constant_size)
{
    if(shader_module_name.IsEmpty()||glsl_source.IsEmpty())
        return(nullptr);

    if(::hgl::render::vulkan::ShaderModule *cached=shader_module_cache.FindName(::hgl::render::ShaderStage::Compute,shader_module_name))
        return(cached);

#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
    ::hgl::mtl::ShaderCreateInfo sci(::hgl::render::ShaderStage::Compute);

    sci.SetFinalGLSL(glsl_source.c_str());

    if(!sci.CompileFinalGLSLToSPV())
        return(nullptr);

    uint32_t reflected_push_constant_size = 0;
    if(!::hgl::render::GetSPVPushConstantEnd(
            sci.GetSPVData(),
            sci.GetSPVSize(),
            VK_SHADER_STAGE_COMPUTE_BIT,
            reflected_push_constant_size))
        return(nullptr);

    if(reflected_push_constant_size != push_constant_size)
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] compute push constant size mismatch: shader={} requested={} ({})",
                  reflected_push_constant_size,
                  push_constant_size,
                  shader_module_name.c_str());
        return(nullptr);
    }

    // 顺手烘焙：开发形态每跑一次就把 compute 产物写进 shader-cache，
    // 发行形态才有 compute_manifest 可查。只读 store（ULRE_SHADER_CACHE_MODE=readonly）
    // 下 Record 内部直接拒绝，不会污染既有缓存。
    if(::hgl::mtl::ShaderArtifactStore *store=GetRuntimeShaderArtifactStore())
        ::hgl::mtl::RecordShaderComputeProgramArtifact(*store,
                                                shader_module_name.c_str(),
                                                sci.GetSPVData(),
                                                static_cast<uint64>(sci.GetSPVSize()),
                                                reflected_push_constant_size);

    return(CreateShaderModule(shader_module_name,&sci));
#else
    // 发行形态没有 GLSL→SPV 编译器。走到这里说明调用方还在用源码接口，
    // 应当改调 CreateComputePipelineFromCache。
    MLogErrorF(SceneModule,"[ShaderProgramManager] 生成器已编译出构建（ULRE_ENABLE_SHADER_PROGRAM_BUILD=0），无法在运行时编译 compute GLSL：{}",shader_module_name.c_str());
    return(nullptr);
#endif
}

::hgl::render::vulkan::ComputePipeline *ShaderProgramManager::BuildComputePipeline(const AnsiString &name,
                                                            const ::hgl::render::vulkan::ShaderModule *sm,
                                                            const uint32_t push_constant_size)
{
    ::hgl::render::vulkan::Device *device=GetDevice();
    if(!device||!sm)return(nullptr);

    // 全局 Bindless 集必须已由 GraphicsContext::Init 就绪（Scene 集已退场）
    if(bindless_layout_==VK_NULL_HANDLE)
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] global sets not ready, cannot create compute pipeline (init GraphicsContext first?)");
        return(nullptr);
    }

    // 128B 是 Vulkan spec 保证的 maxPushConstantsSize 下限；超限时不同设备行为不一，直接拒绝
    if(push_constant_size>128)
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] push_constant_size {} exceeds 128B spec guarantee: {}",
                  push_constant_size,name.c_str());
        return(nullptr);
    }

    // BDA 终态：compute 管线与全材质布局同构——只剩 Bindless(0) 一个集合（Scene 集已退场），
    // 且带 DESCRIPTOR_BUFFER 位（spec 要求同一 pipeline layout 内的 set layout「全带或全不带」，
    // VUID-VkPipelineLayoutCreateInfo-pSetLayouts-08008）。用户数据一律走 BDA
    //（push constant 下发设备地址 + buffer_reference），无 set 无 binding。
    VkDescriptorSetLayout dsl[::hgl::render::DESCRIPTOR_SET_TYPE_COUNT]={bindless_layout_};

    VkPipelineLayoutCreateInfo layout_ci{};
    layout_ci.sType        =VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout_ci.setLayoutCount=::hgl::render::DESCRIPTOR_SET_TYPE_COUNT;
    layout_ci.pSetLayouts  =dsl;

    VkPushConstantRange pc_range{};

    if(push_constant_size>0)
    {
        pc_range.stageFlags =VK_SHADER_STAGE_COMPUTE_BIT;
        pc_range.offset     =0;
        pc_range.size       =push_constant_size;

        layout_ci.pushConstantRangeCount=1;
        layout_ci.pPushConstantRanges   =&pc_range;
    }

    VkPipelineLayout layout=VK_NULL_HANDLE;

    if(vkCreatePipelineLayout(device->GetDevice(),&layout_ci,nullptr,&layout)!=VK_SUCCESS)
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] create compute pipeline layout failed: {}",name.c_str());
        return(nullptr);
    }

    #ifdef _DEBUG
        if(::hgl::render::vulkan::DebugUtils *du=device->GetDebugUtils())
            du->SetPipelineLayout(layout,AnsiString("PipelineLayout:Compute:")+name);
    #endif//_DEBUG

    // owns_pipeline_layout=true：专用 layout 随 ComputePipeline 析构销毁
    ::hgl::render::vulkan::ComputePipeline *cp=device->CreateComputePipeline(name,*sm,layout,true);

    if(!cp)
    {
        vkDestroyPipelineLayout(device->GetDevice(),layout,nullptr);
        return(nullptr);
    }

    // 身份发放是创建的一部分：失败则销毁本次新建（连同专用 layout），不留
    // 「有对象无身份」的半登记 —— 否则它永远不会被 Release() 回收。
    if(!compute_pipeline_slots.Acquire(cp).IsValid())
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] compute 管线身份分配失败，创建回滚: {}",name.c_str());
        delete cp;
        return(nullptr);
    }

    // C03：全部 compute 派发点都会按这条身份登记 Read 用途（见 PipelineUseGate），
    // 因此可以声明覆盖完整 —— 之后该身份不会再被判成 Unindexed。
    DeclareComputePipelineFullUseCoverage(HandleOfComputePipeline(cp),
                                         "compute 全部派发点都会登记用途");

    return(cp);
}

void ShaderProgramManager::OnGraphicsContextChanged(GraphicsContext *gc)
{
    GraphModule::OnGraphicsContextChanged(gc);

    if (dev_attr_lifetime)
        return;

    // 模块由 GetOrCreate 以 nullptr 上下文构造，设备要到这一刻才就绪。
    if (::hgl::render::vulkan::Device *const dev = GetDevice())
        dev_attr_lifetime = ::hgl::render::vulkan::DeviceRuntimeLease(dev->GetDevAttr());
}

::hgl::render::vulkan::ResourceUseIndexAccess ShaderProgramManager::AcquireUseIndexForRetirement() const
{
    if (!dev_attr_lifetime)
        return ::hgl::render::vulkan::ResourceUseIndexAccess();

    return dev_attr_lifetime->AcquireUseIndexForRetirement();
}

bool ShaderProgramManager::HasUnprovenComputePipelineUses(const ComputePipelineHandle handle) const
{
    if (!handle.IsValid())
        return false;

    ::hgl::render::vulkan::ResourceUseIndexAccess index_access = AcquireUseIndexForRetirement();
    ::hgl::render::vulkan::ResourceUseIndex *const index = index_access.Get();

    if (!index)
        return false;   // 门未接线 ⇒ 保持接线前行为

    const ::hgl::render::vulkan::ResourceIdentity identity = ::hgl::render::vulkan::MakeResourceIdentity(handle);

    if (!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
        return false;

    ::hgl::render::vulkan::UseIndexReport report;

    switch (index->Query(identity, report))
    {
        case ::hgl::render::vulkan::UseIndexVerdict::Pending:
        case ::hgl::render::vulkan::UseIndexVerdict::Unknown:
            return true;

        default:
            return false;
    }
}

bool ShaderProgramManager::DeclareComputePipelineFullUseCoverage(const ComputePipelineHandle handle,
                                                                const char *reason)
{
    if (!handle.IsValid())
        return false;

    ::hgl::render::vulkan::ResourceUseIndexAccess index_access = AcquireUseIndexForRetirement();
    ::hgl::render::vulkan::ResourceUseIndex *const index = index_access.Get();

    if (!index)
        return false;

    const ::hgl::render::vulkan::ResourceIdentity identity = ::hgl::render::vulkan::MakeResourceIdentity(handle);

    if (!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
        return false;

    const bool declared = index->DeclareFullCoverage(identity);

    if (!declared)
        MLogErrorF(SceneModule,"[ShaderProgramManager] compute 管线用途覆盖声明失败（索引容量？）: {}",
                  reason ? reason : "unspecified");

    return declared;
}

void ShaderProgramManager::ForgetComputePipelineUses(const ComputePipelineHandle handle)
{
    if (!handle.IsValid())
        return;

    ::hgl::render::vulkan::ResourceUseIndexAccess index_access = AcquireUseIndexForRetirement();
    ::hgl::render::vulkan::ResourceUseIndex *const index = index_access.Get();

    if (!index)
        return;

    const ::hgl::render::vulkan::ResourceIdentity identity = ::hgl::render::vulkan::MakeResourceIdentity(handle);

    if (::hgl::render::vulkan::IsUsableResourceIdentity(identity))
        index->Forget(identity);
}

bool ShaderProgramManager::ReleaseComputePipeline(const ComputePipelineHandle handle)
{
    if (!handle.IsValid())
        return false;

    // C03 证据门：仍有已证实的在飞用途 ⇒ 拒绝，等命令单元 reset/discard 后再退休。
    if (HasUnprovenComputePipelineUses(handle))
    {
        MLogWarningF(SceneModule,"[ShaderProgramManager] compute 管线仍有未证明的用途，拒绝销毁（等命令单元 reset/discard 后再退休）");
        return false;
    }

    ::hgl::render::vulkan::ComputePipeline *payload = nullptr;

    switch (compute_pipeline_slots.ReleaseSlot(handle, payload))
    {
        case ComputePipelineSlotMap::ReleaseResult::Released:
            delete payload;
            ForgetComputePipelineUses(handle);
            return true;

        case ComputePipelineSlotMap::ReleaseResult::DeferredUses:
            // 身份已失效，载荷等借用归还后由 DrainDeferredComputePipelines 收割。
            ForgetComputePipelineUses(handle);
            return true;

        default:
            return false;
    }
}

bool ShaderProgramManager::DestroyComputePipeline(::hgl::render::vulkan::ComputePipeline *cp)
{
    if (!cp)
        return false;

    const ComputePipelineHandle handle = compute_pipeline_slots.FindHandle(cp);

    if (!handle.IsValid())
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] DestroyComputePipeline：管线不属于本管理器，拒绝销毁");
        return false;
    }

    // 借用中整体拒绝：与 RenderTarget 同口径 —— 调用方还能按句柄表达「我还要它」，
    // 而「先失效再推迟」会让它失去这种表达。
    if (compute_pipeline_slots.BorrowCountOf(handle) != 0)
    {
        MLogWarningF(SceneModule,"[ShaderProgramManager] 拒绝销毁正在被借用的 compute 管线（borrow={}）",
                    compute_pipeline_slots.BorrowCountOf(handle));
        return false;
    }

    // rh7-production-retire-wiring：设备未证明静默时，ReleaseComputePipeline 会直接
    // delete 一个 GPU 仍可能在用的 VkPipeline。改把句柄 park 进凭据退休请求簿，由
    // GraphicsContext 在真实提交成功的帧边界带 token 调 RetireComputePipeline。
    // 未挂簿 / 容量满 ⇒ park 失败，退回原路径（行为与接线前一致）。
    if (credential_retire_book)
    {
        auto *device = GetDevice();

        if (!device || !device->IsQuiesceProven())
        {
            if (credential_retire_book->ParkComputePipeline(handle))
                return true;    // 身份与载荷都保留，等凭据退休受理
        }
    }

    return ReleaseComputePipeline(handle);
}

bool ShaderProgramManager::ReleaseComputePipeline(::hgl::render::vulkan::ComputePipeline *cp)
{
    return DestroyComputePipeline(cp);
}

void ShaderProgramManager::DrainDeferredComputePipelines()
{
    ValueArray<::hgl::render::vulkan::ComputePipeline *> pending;
    compute_pipeline_slots.TakePendingReleased(pending);
    for (int i = 0; i < pending.GetCount(); ++i)
        delete pending[i];
}

bool ShaderProgramManager::RetireComputePipeline(const ComputePipelineHandle handle,
                                                 const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                                 const char *reason)
{
    // fail-closed：无身份或有活动 CPU 借用一律拒绝。CPU 借用的延迟收割归
    // ReleaseComputePipeline/DrainDeferredComputePipelines 独占；本环只处理无借用的
    // GPU 在飞退役，故环等待表恒空，PumpEnqueued 无需（也不得）关联借用归还。
    if (!handle.IsValid() || compute_pipeline_slots.BorrowCountOf(handle) > 0)
        return false;

    using ComputeRing = ::hgl::render::vulkan::ResourceRetirementRing<PipelineTag, ::hgl::render::vulkan::ComputePipeline>;
    const ComputeRing::RetireResult result =
        compute_pipeline_retire_ring_.RetireDetailed(handle, token, reason);

    if (result != ComputeRing::RetireResult::Retired &&
        result != ComputeRing::RetireResult::RetiredPendingUses)
        return false;

    // 身份已失效。compute 管线无独立 list/memo（身份与载荷全归槽表），环退休即完成
    // 移交；物理销毁由退役队列在凭据证明完成后执行，这里绝不 delete。
    //
    // 身份已死 ⇒ 同步摘除用途登记：载荷虽仍由退役环保活，但已无人能解析该身份，
    // 留着登记只会永久占用索引容量并污染关闭报告。
    ForgetComputePipelineUses(handle);

    return true;
}

int ShaderProgramManager::PumpComputePipelineRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle)
{
    return compute_pipeline_retire_ring_.PumpEnqueued(oracle);
}

ShaderProgramHandle ShaderProgramManager::RegisterShaderProgram(::hgl::render::vulkan::ShaderProgram *mtl)
{
    if (!mtl)
        return ShaderProgramHandle();

    const ShaderProgramHandle handle = shader_program_slots.Acquire(mtl);

    if (!handle.IsValid())
        return ShaderProgramHandle();

    // 首次引用与一次 Release/Destroy 成对。借用不成立（域已进入关闭等）就退回身份，
    // 保持「无效句柄 ⇒ 表内什么都没留下」的契约。
    ::hgl::render::vulkan::ShaderProgram *borrowed = nullptr;

    if (shader_program_slots.TryBorrow(handle, borrowed) != BorrowStatus::Ok)
    {
        ::hgl::render::vulkan::ShaderProgram *ignored = nullptr;
        shader_program_slots.ReleaseSlot(handle, ignored);
        return ShaderProgramHandle();
    }

    TraceProgramEvent("Register", handle, mtl);
    return handle;
}

bool ShaderProgramManager::RetireShaderProgram(::hgl::render::vulkan::ShaderProgram *mtl,
                                               const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                               const char *reason)
{
    if (!mtl)
        return false;

    const ShaderProgramHandle handle = shader_program_slots.FindHandle(mtl);

    if (!handle.IsValid())
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] RetireShaderProgram：程序不属于本管理器（或身份已失效），拒绝退役");
        return false;
    }

    // 先归还调用方自己那一次引用；归还不成立就不改变任何状态。
    if (!shader_program_slots.ReturnBorrow(handle))
    {
        MLogWarningF(SceneModule,"[ShaderProgramManager] RetireShaderProgram：引用归还不成立（borrow={}），未改变状态",
                    shader_program_slots.BorrowCountOf(handle));
        return false;
    }

    const ::hgl::mtl::ShaderProgramKey program_key = mtl->GetProgramKey();

    if (shader_program_slots.BorrowCountOf(handle) > 0)
    {
        TraceProgramEvent("Retire.Decrement", handle, mtl, reason);
        return true;    // 还有其他消费者：本次只是归还引用，退役交给最后一次调用
    }

    shader_program_cache.Remove(program_key);

    using ProgramRing = ::hgl::render::vulkan::ResourceRetirementRing<ShaderProgramTag, ::hgl::render::vulkan::ShaderProgram>;
    const ProgramRing::RetireResult result =
        shader_program_retire_ring_.RetireDetailed(handle, token, reason);

    if (result == ProgramRing::RetireResult::Retired ||
        result == ProgramRing::RetireResult::RetiredPendingUses)
    {
        TraceProgramEvent("Retire.Enqueued", handle, mtl, reason);
        // 身份已失效，物理销毁由退役环在凭据证明完成后执行，这里绝不 delete。
        return true;
    }

    // 环拒绝（无凭据/表满等）：载荷仍是「已登记、零借用」，交回普通释放路径当场销毁，
    // 避免「已摘缓存却没人负责销毁」的泄漏。
    MLogWarningF(SceneModule,"[ShaderProgramManager] 材质程序退役被拒（reason={}），回退为立即释放",
                reason ? reason : "null");

    ::hgl::render::vulkan::ShaderProgram *payload = nullptr;

    if (ShaderProgramSlotMap::ReleaseResult::Released ==
        shader_program_slots.ReleaseSlot(handle, payload))
        delete payload;

    return false;
}

bool ShaderProgramManager::TryParkReleasedProgram(const ShaderProgramHandle handle)
{
    if (!handle.IsValid())
        return false;

    // 设备已证明静默 ⇒ 没有 GPU 在飞的假设成立，按原路径当场销毁即可。
    auto *device = GetDevice();
    if (device && device->IsQuiesceProven())
        return false;

    // 未挂簿（无帧边界派发端）⇒ 退回原路径：park 了也不会有人来取。
    if (!credential_retire_book)
        return false;

    if (!credential_retire_book->ParkShaderProgram(handle))
    {
        MLogWarningF(SceneModule,"[ShaderProgramManager] 材质程序 park 失败（簿满），回退为立即释放 handle={}:{}",
                    handle.Index(), handle.Generation());
        return false;
    }

    return true;
}

bool ShaderProgramManager::RetireShaderProgramByHandle(const ShaderProgramHandle handle,
                                                       const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                                       const char *reason)
{
    using ProgramRing = ::hgl::render::vulkan::ResourceRetirementRing<ShaderProgramTag, ::hgl::render::vulkan::ShaderProgram>;

    if (!handle.IsValid() || !token.IsValid())
        return false;

    // 借用中整体拒绝（与 DestroyComputePipeline 同口径）：调用方还能按句柄表达
    // 「我还要它」，先失效再推迟会让它失去这种表达。
    if (shader_program_slots.BorrowCountOf(handle) != 0)
        return false;

    const ProgramRing::RetireResult result =
        shader_program_retire_ring_.RetireDetailed(handle, token, reason);

    if (result == ProgramRing::RetireResult::Retired ||
        result == ProgramRing::RetireResult::RetiredPendingUses)
    {
        TraceProgramEvent("Retire.ByHandle", handle, nullptr, reason);
        return true;
    }

    // RejectedStale：身份已被别处失效，请求必须摘除（否则永久残留），但不是受理成功。
    return false;
}

int ShaderProgramManager::SettleParkedShaderProgramsOnClose(const bool quiesce_proven)
{
    using ProgramRing = ::hgl::render::vulkan::ResourceRetirementRing<ShaderProgramTag, ::hgl::render::vulkan::ShaderProgram>;

    if (!credential_retire_book || !quiesce_proven)
        return 0;

    const ValueArray<ShaderProgramHandle> &parked = credential_retire_book->ShaderProgramRequests();

    int settled = 0;

    // 倒序遍历：摘除不影响未处理项。
    for (int i = parked.GetCount() - 1; i >= 0; --i)
    {
        const ShaderProgramHandle handle = parked[i];

        credential_retire_book->RemoveShaderProgramAt(i);

        if (!handle.IsValid())
            continue;

        const ProgramRing::RetireResult result =
            shader_program_retire_ring_.RetireQuiesced(handle, true, "close-quiesced");

        if (result == ProgramRing::RetireResult::Retired ||
            result == ProgramRing::RetireResult::RetiredPendingUses)
            ++settled;
    }

    if (settled > 0)
        MLogNoticeF(SceneModule,"[ShaderProgramManager] 关闭期按设备静默结清 {} 条已 park 的材质程序", settled);

    return settled;
}

int ShaderProgramManager::PumpShaderProgramRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle)
{
    const int released = shader_program_retire_ring_.PumpEnqueued(oracle);
    if (released > 0)
        MLogVerboseF(SceneModule,"[ShaderProgramLifecycle] PumpShaderProgramRetirement released={} pending={}",
                    released, PendingShaderProgramRetirementCount());
    return released;
}

int ShaderProgramManager::PendingShaderProgramRetirementCount() const
{
    return static_cast<int>(shader_program_retire_ring_.PendingRetirementCount());
}

void ShaderProgramManager::DrainDeferredShaderPrograms()
{
    ValueArray<::hgl::render::vulkan::ShaderProgram *> pending;
    shader_program_slots.TakePendingReleased(pending);

    for (int i = 0; i < pending.GetCount(); ++i)
    {
        MLogVerboseF(SceneModule,"[ShaderProgramLifecycle] DrainDeferred ptr=0x{:x} name={}",
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(pending[i])),
                    pending[i] ? pending[i]->GetName().c_str() : "<null>");
        delete pending[i];
    }
}

::hgl::render::vulkan::ComputePipeline *ShaderProgramManager::CreateComputePipeline(const AnsiString &name,
                                                             const AnsiString &glsl_source,
                                                             const uint32_t push_constant_size)
{
    return BuildComputePipeline(name,
                                CreateComputeShaderModule(name,glsl_source,push_constant_size),
                                push_constant_size);
}

::hgl::render::vulkan::ComputePipeline *ShaderProgramManager::CreateComputePipelineFromCache(const AnsiString &name,
                                                                      const uint32_t push_constant_size)
{
    ::hgl::render::vulkan::Device *device=GetDevice();
    if(!device)return(nullptr);

    if(name.IsEmpty())
        return(nullptr);

    if(::hgl::render::vulkan::ShaderModule *cached=shader_module_cache.FindName(::hgl::render::ShaderStage::Compute,name))
        return BuildComputePipeline(name,cached,push_constant_size);

    ::hgl::mtl::ShaderArtifactStore *store=GetRuntimeShaderArtifactStore();
    if(!store)
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] no shader artifact store, cannot load compute program: {}",
                  name.c_str());
        return(nullptr);
    }

    ValueArray<uint8> spv;
    uint32_t baked_push_constant_size=0;

    if(!::hgl::mtl::LoadShaderComputeProgramArtifact(*store,name.c_str(),spv,&baked_push_constant_size))
        return(nullptr);

    // 布局契约校验放在建管线之前：push constant 大小不一致意味着 SPV 里的偏移
    // 与本进程下发的偏移脱节，建出来就是越界读。
    if(baked_push_constant_size!=push_constant_size)
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] compute program {} push constant size mismatch: baked={} requested={}",
                  name.c_str(),baked_push_constant_size,push_constant_size);
        return(nullptr);
    }

    const ::hgl::render::vulkan::ShaderModule *sm=CreateShaderModuleFromSPV(name,
                                                    VK_SHADER_STAGE_COMPUTE_BIT,
                                                    reinterpret_cast<const uint32_t *>(spv.GetData()),
                                                    static_cast<size_t>(spv.GetCount()));
    if(!sm)
        return(nullptr);

    return BuildComputePipeline(name,sm,push_constant_size);
}

::hgl::render::vulkan::ShaderProgram *ShaderProgramManager::TryGetCachedByVariantKey(
    const uint64 variant_key)
{
    ::hgl::mtl::ShaderProgramKey program_key{};
    if (!variant_program_cache.Get(variant_key, program_key))
        return nullptr;

    // 变体键命中后再走一次 program link 查表：program 归还到零时从
    // shader_program_cache 摘除，这里自然 miss，无需维护反向索引。
    // 命中同样要取引用——两条缓存路径的持有语义必须一致。
    return AcquireCachedShaderProgram(program_key);
}

void ShaderProgramManager::RecordVariantProgramKey(
    const uint64 variant_key, const ::hgl::mtl::ShaderProgramKey &program_key)
{
    if (variant_key == 0)
        return;

    // 同一变体键恒对应同一 program link（发行形态查表依赖的就是这条不变量），
    // 因此已存在时覆盖与否等价；这里仍覆盖，避免将来键语义变动后留下旧值。
    if (!variant_program_cache.Add(variant_key, program_key))
    {
        ::hgl::mtl::ShaderProgramKey *slot =
            variant_program_cache.GetValuePointer(variant_key);
        if (slot)
            *slot = program_key;
    }
}

// 把编译好的 ShaderBuildContext 装配成可用的 ShaderProgram。
//
// 命名口径：**不叫 ...BuildPipeline** —— 本函数不创建 VkPipeline。VkPipeline 由渲染侧
// 按 pass 创建（RenderPass::CreatePipeline(ShaderProgram*, const ResolvedMaterialRenderState&)，
// 见 RenderCollectSystem 的取用点）。这里只做：ShaderModule 装配 → stage 列表
// → 全材质共享 pipeline layout。
bool ShaderProgramManager::BuildRuntimeShaderProgram(::hgl::render::vulkan::ShaderProgram *mtl,
                                                     const AnsiString &mtl_name,
                                                     const ::hgl::mtl::ShaderBuildContext *ctx,
                                                     const ::hgl::mtl::ShaderCreateInfoMap &sci_map)
{
    if(!mtl || !ctx)
        return false;

    if(!BuildShaderModulesFromCreateInfoMap(this,
                                            mtl_name,
                                            sci_map,
                                            ctx,
                                            mtl->shader_maps,
                                            mtl))
    {
        return false;
    }

    CreateShaderStageList(mtl->shader_stage_list,mtl->shader_maps);

    // 片元 stage 保留判据**不在这里**（曾经有两层程序级扫描，2026-09-26 D8 实测后
    // 删除）：SPIRV 扫描常量写错从未命中、且唯一调用点位于 stage 缓存命中分支
    // （冷缓存首编译不扫）；这里的 FinalGLSL 文本扫描也看不见 include 进来的
    // alpha_compositor（实测 0 命中）。depth-only 通道的 FS 保留统一由 **recipe
    // 语义**（alpha_test/dither，与 ShadowCasterMasked 模板分派同源）判定，见
    // RenderPass::CreatePipeline(ShaderProgram*, const ResolvedMaterialRenderState&)。
    //
    // mesh 化后顶点输入统一走 SSBO，无 VBO 顶点输入布局（VS 遗留 vertex_input 已删）

    // BDA 终态：全材质共享同一 pipeline layout（Scene(0)/Bindless(1) 全局集 + pc_root）——
    // 单例惰建缓存（GetOrCreateGlobalPipelineLayout），材质只持裸句柄、不拥有。
    mtl->pipeline_layout = GetOrCreateGlobalPipelineLayout();
    if(mtl->pipeline_layout == VK_NULL_HANDLE)
        return false;

    return true;
}

VkPipelineLayout ShaderProgramManager::GetOrCreateGlobalPipelineLayout()
{
    if(shared_pipeline_layout_ != VK_NULL_HANDLE)
        return shared_pipeline_layout_;

    ::hgl::render::vulkan::Device *device = GetDevice();
    if(!device)
        return VK_NULL_HANDLE;

    // RootAddresses 是 SceneGraph/ECS 的 push constant 契约（全局地址表基址 + 本批表地址）。
    // 布局由本层声明并传入：Vulkan 只按给定范围创建 layout，不反向包含上层布局头。
    // stage=Task|Mesh|Fragment|Compute——mesh/task 读工作项与地址表，
    // FS 读 mtl_data_addrs，compute 管线复用同一全局 layout 时按需读全局表地址。
    constexpr ::hgl::render::vulkan::ShaderStageFlags root_stages =
        ::hgl::render::vulkan::ShaderStageFlags(hgl::render::kTaskMeshFragment) | ::hgl::render::vulkan::ShaderStageFlagBits::eCompute;
    const VkPushConstantRange root_address_range =
    {
        root_stages.ToMask(),
        0,
        uint32_t(sizeof(hgl::mtl::RootAddresses))
    };

    shared_pipeline_layout_ = device->CreateGlobalPipelineLayout(bindless_layout_,&root_address_range,1);

    #ifdef _DEBUG
        if(shared_pipeline_layout_)
        {
            ::hgl::render::vulkan::DebugUtils *du = device->GetDebugUtils();
            if(du)
                du->SetPipelineLayout(shared_pipeline_layout_, "PipelineLayout:Global");
        }
    #endif//_DEBUG

    return shared_pipeline_layout_;
}

::hgl::render::vulkan::ShaderProgram *ShaderProgramManager::AcquireShaderProgram(
    const ::hgl::mtl::ShaderProgramKey &program_key,
    const ::hgl::mtl::ShaderBuildContext *ctx)
{

    if (!ctx
     || !ctx->HasProgramLink()
     || !(ctx->GetProgramLink().BuildKey() == program_key))
        return(nullptr);

    if (ctx->has_task())
    {
        ::hgl::render::vulkan::Device *device = GetDevice();
        const ::hgl::render::vulkan::PhysicalDevice *physical_device =
            device ? device->GetPhyDevice() : nullptr;
        if (!physical_device)
        {
            MLogErrorF(SceneModule,"[ShaderProgramManager] Task program requires a Vulkan physical device");
            return nullptr;
        }
        const auto &mesh_features = physical_device->GetMeshShaderFeatures();
        if (!mesh_features.taskShader || !mesh_features.meshShader)
        {
            MLogErrorF(SceneModule,"[ShaderProgramManager] Task/Mesh program rejected: taskShader={} meshShader={}",
                static_cast<uint32>(mesh_features.taskShader),
                static_cast<uint32>(mesh_features.meshShader));
            return nullptr;
        }
    }

    // B9：program 级缓存先查——此前只 Add 不查（TryGetCachedShaderProgram
    // 无调用者，缓存从不命中，同 key 每次全新构建）。命中返回共享实例，并
    // **为本次调用取一次引用**（与 Release/Destroy 成对）：同 key 可能有多个
    // 消费者，只由最后一个归还者摘缓存并销毁；不取引用会让任一方 Destroy
    // 删掉他人仍在使用的实例。
    if (auto *cached = AcquireCachedShaderProgram(program_key))
        return cached;

    const AnsiString mtl_name = program_key.ToString();
    ShaderProgramCreatePrecheckResult precheck_result;
    const ShaderProgramCreatePrecheckDecision precheck_decision = RunShaderProgramCreatePrecheck(
        ctx,
        mtl_name,
        precheck_result);

    if(precheck_decision != ShaderProgramCreatePrecheckDecision::Proceed)
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] shader program precheck rejected: name={} decision={}",
                  mtl_name.c_str(),
                  static_cast<uint32>(precheck_decision));
        return nullptr;
    }

    const ::hgl::mtl::ShaderCreateInfoMap &sci_map = *precheck_result.shader_map;

    AutoDelete<::hgl::render::vulkan::ShaderProgram> mtl=new ::hgl::render::vulkan::ShaderProgram(mtl_name,ctx);
    if(!BuildRuntimeShaderProgram(mtl,
                                  mtl_name,
                                  ctx,
                                  sci_map))
        return nullptr;

    // 身份发放是创建的一部分：发放失败即回滚（AutoDelete 仍持有所有权），
    // 不留「有对象无身份」的半登记 —— 那样它永远不会被 Release() 回收。
    if (!RegisterShaderProgram(mtl).IsValid())
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] 材质程序身份发放失败，创建回滚: {}", mtl_name.c_str());
        return nullptr;
    }

    shader_program_cache.Add(program_key, mtl);
    // ShaderProgram is a C++ object managed by ShaderProgramManager, not a Vulkan object
    return mtl.Finish();
}

namespace
{
    // AcquireShaderProgram(request) 的公共前半段：
    // 解析 definition + 补齐 render template request。
    //
    // 纯算键早退与全量构建**必须**吃同一份解析结果，否则两条路径会在
    // render template roots 上分叉，算出不同的 program key。
    bool ResolveBuildRequest(
        const ::hgl::mtl::MaterialBuildRequest &request,
        ::hgl::mtl::ResolvedMaterial &out_definition,
        ::hgl::mtl::MaterialBuildRequest &out_resolved_request)
    {
        if (!ResolveMaterialForRequest(request, out_definition))
            return false;

        out_resolved_request = request;
        return ResolveRuntimePassProfileRequest(
            out_definition, out_resolved_request,
            out_resolved_request.render_template_request);
    }

    /// 把「变体键 → program link」幂等写进烘焙清单。
    ///
    /// 只在产物确实已落进 store 时才写（`LoadProgramMetadata` 成功），避免清单
    /// 指向不存在的 SPV。`RecordShaderProgramManifestEntry` 内部 `Upsert` 幂等：
    /// 条目已存在且内容相同则直接成功返回，不重写磁盘。
    ///
    /// 落盘失败要报出来 —— 这是「烘焙产物不完整」的直接症状，静默会让问题漂到
    /// 发行期才以「少一批材质」的形式出现。
    void RecordBakedProgramManifestEntry(
        ::hgl::mtl::ShaderArtifactStore *artifact_store,
        const ::hgl::mtl::contract::PhysicalDeviceProfileLite *profile,
        const ::hgl::mtl::ResolvedMaterial &definition,
        const ::hgl::mtl::MaterialBuildRequest &resolved_request,
        const ::hgl::mtl::ShaderBuildContext *ctx)
    {
        if (!artifact_store || !ctx || !ctx->HasProgramLink())
            return;

        ::hgl::mtl::ShaderProgramArtifactMetadata baked_metadata{};
        if (!artifact_store->LoadProgramMetadata(ctx->GetProgramLink(), baked_metadata))
            return;

        ::hgl::mtl::ShaderProgramManifestEntry baked_entry{};
        baked_entry.lookup_key =
            ::hgl::mtl::ComputeMaterialProgramManifestKey(definition, resolved_request, profile);
        baked_entry.program_link = ctx->GetProgramLink();
        baked_entry.requires_recipe_runtime_rows = ctx->RequiresRecipeRuntimeRows();
        baked_entry.requires_recipe_payload_row = ctx->RequiresRecipePayloadRow();

        if (!::hgl::mtl::RecordShaderProgramManifestEntry(artifact_store, profile, baked_entry))
        {
            MLogWarningF(SceneModule,"[ShaderProgramManager] failed to record shader program manifest entry: id={} key=0x{:x}",
                        definition.domain_name.c_str(),
                        static_cast<unsigned long long>(baked_entry.lookup_key));
        }
    }
}//namespace

::hgl::render::vulkan::ShaderProgram *ShaderProgramManager::AcquireShaderProgram(
    const ::hgl::mtl::MaterialBuildRequest &request)
{
    // Ensure recipe defaults are filled in before lookup, in case the caller skipped normalization.
    // This call is idempotent; primitive render paths will have already normalized.
    ::hgl::mtl::MaterialRecipe normalized_recipe = request.recipe;
    ::hgl::mtl::NormalizeRecipe(normalized_recipe);

    ::hgl::mtl::MaterialBuildRequest normalized_request = request;
    normalized_request.recipe = normalized_recipe;
    normalized_request.defer_finalize = true;
    // 接通跨进程 SPV 磁盘缓存：FinalizeShaderBuildContext 先查缓存，未命中
    // 才走 glslang 编译并回填（BuildIfMissing）。FinalizeShaderBuildContext 在
    // store 非空时要求 program link + artifact metadata 齐备——生产路径的
    // AssembleMaterialProgram 两者恒备（回归门已全变体验证）。
    normalized_request.shader_artifact_store = GetRuntimeShaderArtifactStore();

    ::hgl::mtl::ResolvedMaterial definition{};
    ::hgl::mtl::MaterialBuildRequest resolved_request{};
    if (!ResolveBuildRequest(normalized_request, definition, resolved_request))
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] material build request resolution failed: recipe={} domain={}",
                  normalized_request.recipe.recipe_name.c_str(),
                  ::hgl::mtl::GetMaterialDomainName(normalized_request.recipe.domain));
        return nullptr;
    }

    const ::hgl::mtl::contract::PhysicalDeviceProfileLite *profile =
        GetPhysicalDeviceProfile();

    // ── L1 变体键命中 ──
    //
    // 变体键是纯内存哈希（材质定义 + 已解析构建请求 + 设备 profile），零磁盘
    // 读、零 GLSL 发射。命中即直接返回，热路径上不再进入生成器。
    // 键为 0 表示算不出（极端退化），一律当 miss 落到下面全量路径。
    const uint64 variant_key = ::hgl::mtl::ComputeMaterialProgramManifestKey(
        definition, resolved_request, profile);

    if (::hgl::render::vulkan::ShaderProgram *cached = TryGetCachedByVariantKey(variant_key))
    {
        MLogVerboseF(SceneModule,"[ShaderProgramLifecycle] AcquireRequest.L1Hit ptr=0x{:x} recipe={} domain={} purpose={} variant=0x{:x}",
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(cached)),
                    normalized_request.recipe.recipe_name.c_str(),
                    ::hgl::mtl::GetMaterialDomainName(normalized_request.recipe.domain),
                    static_cast<uint32>(resolved_request.shader_program_purpose),
                    static_cast<unsigned long long>(variant_key));
        return cached;
    }

    ::hgl::mtl::ShaderProgramBuildBackend *build_backend = ::hgl::mtl::GetShaderProgramBuildBackend();
    if (!build_backend
     && ::hgl::mtl::EnsureShaderProgramManifestBackend(normalized_request.shader_artifact_store))
        build_backend = ::hgl::mtl::GetShaderProgramBuildBackend();

    if (!build_backend)
    {
        // 发行形态且尚未装 Manifest 后端时走到这里：明确报错，不能静默降级，
        // 否则会让「换个设备就少一批材质」变成难以定位的现象。
        MLogErrorF(SceneModule,"[ShaderProgramManager] No shader program build backend installed; cannot build program for recipe={} material id={} name={}",
                  normalized_request.recipe.recipe_name.c_str(),
                  definition.domain_name.c_str(),
                  definition.domain_name.c_str());
        return nullptr;
    }

    AutoDelete<::hgl::mtl::ShaderBuildContext> ctx =
        build_backend->CreateBuildContext(profile, definition, resolved_request);
    if (!ctx)
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] Material definition build failed: recipe={} id={} name={}",
                  normalized_request.recipe.recipe_name.c_str(),
                  definition.domain_name.c_str(),
                  definition.domain_name.c_str());
        return nullptr;
    }

    if (!ctx->HasProgramLink())
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] Material build produced incomplete program identity: id={}",
            definition.domain_name.c_str());
        return nullptr;
    }
    const ::hgl::mtl::ShaderProgramKey program_key =
        ctx->GetProgramLink().BuildKey();
    if (::hgl::render::vulkan::ShaderProgram *cached = AcquireCachedShaderProgram(program_key))
    {
        // 内容键（program link）命中时也必须回填清单：清单键是**变体**键，与
        // 内容键不是一一对应 —— 两个变体只要发射出的 GLSL 相同就共用一条
        // program link。此前只在「本次真的建出来」的分支写清单，于是这些
        // 共享变体在烘焙期永远拿不到 lookup_key 条目，发行期查表直接 miss
        //（Stage 1 缺陷 #1/#3）。
        // Upsert 幂等：条目已存在且内容相同时不会重写磁盘。
        RecordBakedProgramManifestEntry(
            normalized_request.shader_artifact_store, profile,
            definition, resolved_request, ctx);
        RecordVariantProgramKey(variant_key, program_key);
        MLogVerboseF(SceneModule,"[ShaderProgramLifecycle] AcquireRequest.L2Hit ptr=0x{:x} recipe={} domain={} purpose={} variant=0x{:x}",
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(cached)),
                    normalized_request.recipe.recipe_name.c_str(),
                    ::hgl::mtl::GetMaterialDomainName(normalized_request.recipe.domain),
                    static_cast<uint32>(resolved_request.shader_program_purpose),
                    static_cast<unsigned long long>(variant_key));
        return cached;
    }

    if (!build_backend->FinalizeBuildContext(ctx))
    {
        MLogErrorF(SceneModule,"[ShaderProgramManager] Material build finalization failed: recipe={} id={}",
            normalized_request.recipe.recipe_name.c_str(),
            definition.domain_name.c_str());
        return nullptr;
    }

    // ── 烘焙清单 ──
    //
    // 生成器形态在这里把「语义键 → program link」写进 program_manifest.pmf，发行
    // 形态（无生成器）就是靠它查表。只在产物确实已经落进 store 时才写，避免清单
    // 指向不存在的 SPV。Manifest 后端自己记录下来的是同一份数据，`Upsert` 幂等。
    RecordBakedProgramManifestEntry(
        normalized_request.shader_artifact_store, profile,
        definition, resolved_request, ctx);

    ::hgl::render::vulkan::ShaderProgram *program = this->AcquireShaderProgram(program_key, ctx);
    if (program)
    {
        RecordVariantProgramKey(variant_key, program_key);
        MLogVerboseF(SceneModule,"[ShaderProgramLifecycle] AcquireRequest.New ptr=0x{:x} recipe={} domain={} purpose={} variant=0x{:x}",
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(program)),
                    normalized_request.recipe.recipe_name.c_str(),
                    ::hgl::mtl::GetMaterialDomainName(normalized_request.recipe.domain),
                    static_cast<uint32>(resolved_request.shader_program_purpose),
                    static_cast<unsigned long long>(variant_key));
    }
    else
        MLogErrorF(SceneModule,"[ShaderProgramManager] shader program creation failed: recipe={} definition={}",
                  normalized_request.recipe.recipe_name.c_str(),
                  definition.domain_name.c_str());

    return program;
}

}//namespace hgl::scene

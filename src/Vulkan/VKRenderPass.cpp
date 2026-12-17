#include<hgl/vk/VKRenderPass.h>
#include<hgl/core/ResourceDomain.h>
#include<hgl/core/ResourceTelemetryLedger.h>
#include<hgl/core/ResourceRegistryTransaction.h>
#include<hgl/vk/Device.h>
#include<cstdint>
#include<hgl/vk/pipeline/VKPipelineResolver.h>
#include<hgl/vk/VKShaderProgram.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/vk/VkContractAliases.h>

#include<hgl/mtl/MtlIncludes.h>
namespace hgl::vk{
RenderPass::RenderPass(Device *dev,const AnsiString &n,VkRenderPass rp,const VkFormatList &cf,VkFormat df)
    : pipeline_retire_ring_(pipeline_slots, pipeline_retirement_, false)
{
    device=dev;
    name=n;
    pipeline_cache=dev->GetPipelineCache();
    render_pass=rp;
    color_formats=cf;
    depth_format=df;

    // C03 用途证据：索引由设备控制块持有，取寿命令牌保证通道存活期内索引不消失。
    // 必须在构造时取（`device` 此刻才就绪）；延后到首次查询会让早退路径永远拿不到证据。
    if (device)
        dev_attr_lifetime = DeviceAttributeAccess(device->GetDevAttr());

    // R1：每个 RenderPass 是管线槽表的独立注册域。通道销毁/重建后，
    // 旧 PipelineHandle 不得命中新通道里的同槽位管线。
    pipeline_slots.BindDomain(
        GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Pipeline)));

    vkGetRenderAreaGranularity(*device,render_pass,&granularity);

    LogInfo("[RenderPass::RenderPass] Created RenderPass '%s' with VkRenderPass=0x%llx, color attachment count=%u, depth format=%u, granularity=(%ux%u)",
             name.c_str(), (unsigned long long)(uintptr_t)render_pass, color_formats.GetCount(), depth_format,
             granularity.width, granularity.height);
}

RenderPass::~RenderPass()
{
    LogInfo("[RenderPass::~RenderPass] Destroying RenderPass with %u pipelines (VkRenderPass=0x%llx, RenderPass*=0x%llx)",
             (unsigned int)pipeline_list.GetCount(), (unsigned long long)(uintptr_t)render_pass, (unsigned long long)(uintptr_t)this);

    // 列出所有要被销毁的管道
    for (size_t i = 0; i < pipeline_list.GetCount(); i++)
    {
        Pipeline* p = pipeline_list[i];
        if (p)
            LogInfo("  [RenderPass::~RenderPass] Clearing Pipeline [%zu]: '%s'", i, p->GetName().c_str());
    }

    LogDebug("[RenderPass::~RenderPass] Closing pipeline domain...");

    // 管线回收 = 准入关闭 + 载荷移交的**一次原子操作**。
    //
    // 旧写法是 `pipeline_slots.InvalidateAll()` + `pipeline_list.Clear()`：
    //   · InvalidateAll 先清空无借用槽位的载荷指针 ⇒ 所有权凭空丢失；
    //   · ManagedArray::Clear 又无条件 delete ⇒ 仍被 PipelineBorrow 借用的管线被提前
    //     销毁（UAF），与「借用期内推迟回收」的承诺相反。
    // 现在无借用载荷由槽表移交、在此精确销毁；借出载荷留在 pending_released，
    // 只能等借用归还后由控制存储 fail-closed 保留（通道对象已析构，无人收割）。
    ValueArray<Pipeline *> alive;
    decltype(pipeline_slots)::CloseBlockers close_blockers;

    /* 身份必须在**关闭之前**取：槽表关闭后 `FindHandle` 不再返回旧句柄，
     * 之后再想 `ForgetPipelineUses` 就只剩空操作，索引会把「永远不会再被没收的
     * 登记」一直留到关闭期（与纹理/缓冲同一类缺口）。 */
    ValueArray<PipelineHandle> use_handles;

    for (size_t i = 0; i < pipeline_list.GetCount(); ++i)
    {
        const PipelineHandle handle = HandleOfPipeline(pipeline_list[i]);

        if (handle.IsValid())
            use_handles.Add(handle);
    }

    /* 通道整体销毁会连同管线一起删掉：若此时仍有已证实的在飞用途，
     * 那是「本应被逐管线证据门挡住」的局面。如实报出（此时已无法回退）。 */
    if (HasAnyUnprovenPipelineUses())
    {
        MLogError(Vulkan, u8"[RenderPass::~RenderPass] 通道析构时仍有管线带着未证明的在飞用途；"
                    u8"整体释放绕过了逐管线证据门，按 fail-closed 泄漏风险上报");
    }

    const auto close_result = pipeline_slots.TryCloseAndTakeAlive(alive, nullptr, &close_blockers);

    // 身份随载荷一起消失：注销索引登记，否则关闭期会等到永不收口的用途。
    for (int i = 0; i < use_handles.GetCount(); ++i)
        ForgetPipelineUses(use_handles[i]);

    pipeline_memo.Clear();
    pipeline_list.Clear();      // 非拥有索引：只断开关联

    // 防御性去重：同一载荷绝不允许被删除两次。登记路径已保证「一个包装对象 ⇒
    // 至多一个槽位」，此处再挡一次，避免任何未来回归把堆毒指针送进 delete。
    for (int i = 0; i < alive.GetCount(); ++i)
    {
        bool duplicate = false;

        for (int j = 0; j < i; ++j)
        {
            if (alive[j] == alive[i])
            {
                duplicate = true;
                break;
            }
        }

        if (duplicate)
        {
            MLogError(Vulkan, u8"[RenderPass::~RenderPass] 槽表交出重复载荷 0x%llx，已跳过重复销毁"
                        u8"（一个管线包装对象只能有一个登记槽位）",
                      (unsigned long long)(uintptr_t)alive[i]);
            continue;
        }

        // 注销用途索引：身份随载荷一起消失，缺这一步索引会把「永远不会再被没收的
        // 登记」留到关闭期（与纹理/缓冲同一类缺口）。必须先于 delete —— 删除后
        // `HandleOfPipeline` 只剩悬垂指针。
        delete alive[i];
    }
    if (close_result == decltype(pipeline_slots)::CloseResult::BlockedByUses)
    {
        LogWarning("[RenderPass::~RenderPass] 通道析构时仍有 %u 个管线借用未归还、%u 个在途任务；"
                   "已回收 %d 条，借出部分将在归还后无人收割（fail-closed 泄漏，不 UAF）",
                   close_blockers.borrow_slots,
                   close_blockers.pending_release_tasks,
                   alive.GetCount());
    }
    else if (close_result == decltype(pipeline_slots)::CloseResult::BlockedByLeases)
    {
        LogWarning("[RenderPass::~RenderPass] 通道析构时仍有 %u 个在世依赖租约指向管线域；已回收 %d 条",
                   close_blockers.dependency_leases,
                   alive.GetCount());
    }

    // 遥测（P4-4）：本通道的管线已全部失效，刷新一次账本（live 归零、峰值保留）。
    GetResourceTelemetryLedger().Publish(this, pipeline_slots, sizeof(Pipeline));

    // 本通道的发布者行随之注销：通道会反复创建/销毁，不注销会把发布者表占满，
    // 让后续通道的管线统计被丢弃。
    GetResourceTelemetryLedger().Unpublish(this);
    LogDebug("[RenderPass::~RenderPass] Pipelines cleared, now destroying VkRenderPass");

    if (device)
        device->UntrackObject(VK_OBJECT_TYPE_RENDER_PASS, (uint64_t)(uintptr_t)render_pass);

    vkDestroyRenderPass(*device,render_pass,nullptr);
    LogInfo("[RenderPass::~RenderPass] RenderPass destroyed");
}

Pipeline *RenderPass::CreatePipeline(const AnsiString &name,
                                      const ShaderStageCreateInfoList &ssci_list,
                                      VkPipelineLayout pl,
                                      const ::hgl::mtl::MaterialPipelineConfig &config,
                                      bool keep_fragment_shader)
{

    FinalPipelineResolveRequest request{};
    request.device = device;
    request.pipeline_cache = pipeline_cache;
    request.frame_output.color_formats = color_formats.GetData();
    request.frame_output.color_attachment_count = color_formats.GetCount();
    request.frame_output.depth_stencil_format = depth_format;
    request.debug_name = &name;
    request.pipeline_layout = pl;

    // depth-only 渲染通道（零颜色附件，如 shadow map）：不透明材质直接去掉片元
    // 着色阶段——深度写入不依赖 FS，整段 lit 着色计算全部省去（FS 的 outColor
    // 在此通道也无处写入，VVL 会报 fragment-output 未使用写告警）。带 alpha 混
    // 合的材质保留 FS：其 blend/discard 行为依赖片元着色器。片元含 discard
    // （alpha test / dither，recipe 语义判定）的材质同理——剥掉后镂空材质在深度图
    // 退化为实心（ShadowCasterMasked 曾踩）。
    ShaderStageCreateInfoList depth_only_stage_list;

    if(color_formats.GetCount()==0
     &&!config.alpha_blend
     &&!keep_fragment_shader)
    {
        for(const VkPipelineShaderStageCreateInfo &sci:ssci_list)
            if(!(sci.stage & VK_SHADER_STAGE_FRAGMENT_BIT))
                depth_only_stage_list.Add(sci);

        request.shader_stages=&depth_only_stage_list;
    }
    else
        request.shader_stages=&ssci_list;

    FinalPipelineResolveResult resolve_result{};
    if(!PipelineResolver::ResolveFinalPipeline(request, resolve_result))
    {
        return(nullptr);
    }

    VkPipeline graphicsPipeline = resolve_result.pipeline;

    // Resolver may return an already-cached VkPipeline handle for identical final keys
    // （= 同 shader stages + 同 FBO 格式；EDS 下与渲染状态无关）。
    // Reuse existing wrapper to keep one owner per VkPipeline handle.
    // 包装对象不带渲染状态 ⇒ 复用是安全的；调用方各自用自己那份 MaterialPipelineConfig 下发动态状态。
    for(int i=0;i<pipeline_list.GetCount();++i)
    {
        Pipeline *existing_pipeline = pipeline_list[i];
        if(existing_pipeline && VkPipeline(*existing_pipeline) == graphicsPipeline)
        {
            // 唯一所有权：同一个 VkPipeline 只能有一个包装对象（两个包装对象 =
            // 双重 vkDestroyPipeline）。因此不能在这里为「正在退休」的旧包装对象
            // 再造一个替身 —— 它的身份已释放（ReleasePipeline 的推迟分支），
            // 归还借用后由 DrainDeferredPipelines 回收。此帧明确拒绝交付，
            // 下一帧重建，而不是把死身份交出去。
            if(!HandleOfPipeline(existing_pipeline).IsValid())
            {
                MLogWarning(Vulkan, "[RenderPass::CreatePipeline] 管线 '%s' 正在退休（身份已释放），"
                            "本帧不重建同 VkPipeline 的第二个包装对象；等 DrainDeferredPipelines 回收后重试",
                            existing_pipeline->GetName().c_str());
                return nullptr;
            }

            PipelineResolver::ReleaseFinalPipeline(device, graphicsPipeline);
            if (ULRE_DEBUG_ON(Pipeline))
                LogDebug("[RenderPass::CreatePipeline] Reuse existing Pipeline wrapper '%s' in RenderPass '%s' (VkPipeline=0x%llx, Pipeline*=0x%llx)",
                         existing_pipeline->GetName().c_str(),
                         this->name.c_str(),
                         (unsigned long long)(uintptr_t)graphicsPipeline,
                         (unsigned long long)(uintptr_t)existing_pipeline);
            return existing_pipeline;
        }
    }

    Pipeline *pipeline = new Pipeline(name,*device,graphicsPipeline);

    LogInfo("[RenderPass::CreatePipeline] Created Pipeline '%s' in RenderPass '%s' (VkPipeline=0x%llx, Pipeline*=0x%llx)",
             name.c_str(), this->name.c_str(), (unsigned long long)(uintptr_t)graphicsPipeline, (unsigned long long)(uintptr_t)pipeline);

    if (device)
        device->TrackObject(VK_OBJECT_TYPE_PIPELINE, (uint64_t)(uintptr_t)graphicsPipeline, ObjectNameBuilder(name).Append(ObjectTypeTag::VKPipeline));

    return pipeline;
}

Pipeline *RenderPass::CreatePipelineForProgram(ShaderProgram *mtl,
                                               const ::hgl::mtl::MaterialPipelineConfig &config,
                                               bool keep_fragment_shader)
{
    if(!mtl)
        return(nullptr);

    // 本通道形态（是否剥片元阶段）判据与 CreatePipeline 内部完全同源：
    // depth-only 通道 + 非 alpha 混合 + 不需要片元 discard 时才剥。
    const bool strip_fragment_shader = color_formats.GetCount()==0
                                    &&!config.alpha_blend
                                    &&!keep_fragment_shader;

    const uint64 program_digest = mtl->GetProgramKey().GetDigest();

    // 上层早退：同程序 + 同通道形态 ⇒ 已解析过，直接返回同一包装对象。
    // 渲染状态没动就不存在重新 CreatePipeline（既不重复解析，也不重复建 VkPipeline）。
    // ⚠ 缓存键**故意**只有 (program_digest, strip_fragment_shader)，不含任何渲染状态
    //   （cull / depth test / depth write / depth compare / blend / ...）。
    //
    // 依据：EDS 1/2/3 下 `VkPipeline` 只由 **Shader Stages + FBO 附件格式** 决定，
    // 全部可变状态都是 `VK_DYNAMIC_STATE_*`（见 `VKPipelineResolver::MaterializePipeline`），
    // 由绘制期 `RenderCmdBuffer::ApplyPipelineState` 下发。同一 RenderPass 实例的附件
    // 格式固定 ⇒ 同 program + 同剥 FS 形态 ⇒ 必然是同一个 `VkPipeline`。
    // 动态状态由使用方带着走（ECS 侧 = `MaterialBatch::pipeline_config`，不同配置会拆成
    // 不同批），**不要**在这里补 config 比对 —— 那会把 EDS 的收益退回"每材质一份管线"。
    const int memo_count = pipeline_memo.GetCount();
    for(int i = 0; i < memo_count; ++i)
    {
        const PipelineMemoEntry &entry = pipeline_memo[i];

        if(entry.pipeline
         &&entry.program_digest == program_digest
         &&entry.strip_fragment_shader == strip_fragment_shader)
            return entry.pipeline;
    }

    Pipeline *p = CreatePipeline(mtl->GetName(),
                                 mtl->GetStageList(),
                                 mtl->GetPipelineLayout(),
                                 config,
                                 keep_fragment_shader);

    if(p)
    {
        // 所有权唯一性前置判据（rh-close-handout 补）：`CreatePipeline` 内部的
        // 「同 VkPipeline 复用」分支可能把一个**已在本通道登记过**的包装对象交回来
        // （EDS 下不同 ShaderProgram 只要能解析到同一 VkPipeline 就复用同一个包装
        // 对象）。包装对象的身份与物理生命周期同源、唯一归 `pipeline_slots`，同一
        // 对象绝不能再拿第二个槽位：两个槽位 = 析构时同一指针被 delete 两次（首个
        // delete 之后第二个槽位里只剩堆毒 0xfeeefeee）。
        // 这正是 MaterialErrorFallback 关闭期 `~RenderPass` AV 的成因。
        if(HandleOfPipeline(p).IsValid())
        {
            if(ULRE_DEBUG_ON(Pipeline))
                LogDebug("[RenderPass::CreatePipeline] 复用已登记包装对象 '%s'（Pipeline*=0x%llx），不重复登记",
                         p->GetName().c_str(), (unsigned long long)(uintptr_t)p);
            return p;
        }

        // 两阶段登记（rh2-registry-commit）：容器容量先备齐，身份预留 + 提交全部
        // 成功后才入表。失败时销毁管线并返回空，绝不留下「表里有管线、身份没发」
        // 的半登记。
        bool capacity_ready = true;
        try
        {
            pipeline_list.Reserve(pipeline_list.GetCount()+1);
            pipeline_memo.Reserve(pipeline_memo.GetCount()+1);
        }
        catch(...)
        {
            capacity_ready = false;
        }

        ResourceRegistryTransaction<PipelineTag,Pipeline> tx;

        if(!capacity_ready
         ||tx.PrepareUnnamed(pipeline_slots,p)!=RegistryPrepareResult::Ok)
        {
            MLogError(Vulkan, u8"[RenderPass] 管线身份预留失败，管线未入表");
            delete p;
            return(nullptr);
        }

        const auto pipeline_handle = tx.Commit();

        if(!pipeline_handle.IsValid())
        {
            MLogError(Vulkan, u8"[RenderPass] 管线身份提交被否决，管线未入表");
            delete p;
            return(nullptr);
        }

        if(!pipeline_list.Contains(p))
            pipeline_list.Add(p);

        // C03：全部绘制绑定点都会按这条身份登记 Read 用途（见 PipelineUseGate），
        // 因此可以声明「覆盖完整」——之后该身份不会再被判成 Unindexed。
        DeclarePipelineFullUseCoverage(pipeline_handle, "RenderPass 全部绘制绑定点都会登记用途");

        PipelineMemoEntry entry;
        entry.program_digest = program_digest;
        entry.strip_fragment_shader = strip_fragment_shader;
        entry.pipeline = p;
        entry.pipeline_handle = pipeline_handle;
        pipeline_memo.Add(entry);

        // 遥测（P4-4）：管线按通道分表，账本按大类汇总。
        GetResourceTelemetryLedger().Publish(this, pipeline_slots, sizeof(Pipeline));
    }

    return p;
}

Pipeline *RenderPass::CreatePipeline(ShaderProgram *mtl,const ::hgl::mtl::MaterialPipelineConfig &config)
{
    if(!mtl)
        return(nullptr);

    // 颜色通道专用重载（line/text）：keep_fragment_shader = false——depth-only
    // 通道的 FS 保留判据需要 recipe 语义，本重载无法表达（MaterialPipelineConfig
    // 无 alpha_test/dither 字段），有 depth-only 需求的材质请走 recipe 重载。
    return CreatePipelineForProgram(mtl, config, false);
}

Pipeline *RenderPass::CreatePipeline(ShaderProgram *mtl,const ::hgl::mtl::MaterialRecipe &recipe,
                                     ::hgl::mtl::MaterialPipelineConfig *out_config)
{
    if(!mtl)
        return(nullptr);

    // recipe 必须已完成 NormalizeRecipe（组件/acquire 边界负责），此处直接从
    // 规范化 overrides 重建渲染状态，不再反查 ResolvedMaterial——Vulkan 层
    // 由此不依赖材质注册表。
    ::hgl::mtl::ResolvedMaterialRenderState render_state{};
    if(!::hgl::mtl::TryGetNormalizedRecipeRenderState(recipe, render_state))
    {
        // 唯一取用口（S4b/D4）：未归一化 ⇒ 明确失败，不再有"静默给默认值"的第二条路。
        MLogError(Vulkan, u8"[RenderPass::CreatePipeline] recipe not normalized (call NormalizeRecipe at the authoring/acquire boundary): '%s' domain=%s",
                  recipe.recipe_name.c_str(), ::hgl::mtl::GetMaterialDomainName(recipe.domain));
        return nullptr;
    }

    // Lines 图元（LineQuad mesh shader 输出 quad 三角形）：绕序不定——强制双面绘制
    //（cull off）
    if (mtl->GetPrimitiveType() == PrimitiveType::Lines)
        render_state.pipeline_config.cull_mode = CullModeFlagBits::eNone;

    // 剔面语义的唯一表达 = MaterialPipelineConfig::cull_mode（上面 Lines 图元那条是
    // **按图元类型**的独立规则，与材质语义无关）。

    // alpha test / dither 的 discard 依赖片元——depth-only 通道不得剥 FS。
    // 判据 = recipe 语义（alpha_test/dither）——与 ShadowCasterMasked 模板分派
    // 同源（ShaderProgramManager 的模板选择也用 normalize 后的 alpha_test）。
    // 曾经的程序级判据（SPIRV 扫描 + FinalGLSL 文本扫描）经 D8 实测恒 false
    // （常量写错 / include 不在文本里），已整体删除——勿再引入第二套判据。
    const bool keep_fragment_shader =
        render_state.alpha_test
     || render_state.dither;

    // EDS：管线不带状态 ⇒ 把本次解析出的配置回传给调用方，由它带着走到绘制期
    // （这就是唯一的一份「本材质的动态渲染状态」）。
    if (out_config)
        *out_config = render_state.pipeline_config;

    return CreatePipelineForProgram(mtl, render_state.pipeline_config, keep_fragment_shader);
}
ResourceUseIndexAccess RenderPass::AcquireUseIndexForRetirement() const
{
    if (!dev_attr_lifetime)
        return ResourceUseIndexAccess();

    return dev_attr_lifetime->AcquireUseIndexForRetirement();
}

bool RenderPass::HasUnprovenPipelineUses(const PipelineHandle handle) const
{
    if (!handle.IsValid())
        return false;

    // 租约在本函数作用域内持有：查询期间索引不会被并发销毁。
    ResourceUseIndexAccess index_access = AcquireUseIndexForRetirement();
    ResourceUseIndex *const index = index_access.Get();

    if (!index)
        return false;   // 门未接线 ⇒ 保持接线前行为，不声称有证据

    const ResourceIdentity identity = MakeResourceIdentity(handle);

    if (!IsUsableResourceIdentity(identity))
        return false;

    UseIndexReport report;

    switch (index->Query(identity, report))
    {
        case UseIndexVerdict::Pending:      // 仍有在飞/可重提交/未没收的用途
        case UseIndexVerdict::Unknown:      // 不可判定
            return true;

        default:                            // Complete / Empty / Unindexed（过渡）
            return false;
    }
}

bool RenderPass::HasAnyUnprovenPipelineUses() const
{
    // pipeline_list 是**非拥有索引**，可能与槽表短暂不一致；这里只做保守判断：
    // 任何一条查得到身份的管线带着未证明用途，就认为整个通道不能销毁。
    for (size_t i = 0; i < pipeline_list.GetCount(); ++i)
    {
        const Pipeline *const payload = pipeline_list[i];

        if (!payload)
            continue;

        const PipelineHandle handle = HandleOfPipeline(payload);

        if (HasUnprovenPipelineUses(handle))
            return true;
    }

    return false;
}

bool RenderPass::DeclarePipelineFullUseCoverage(const PipelineHandle handle, const char *reason){
    if (!handle.IsValid())
        return false;

    ResourceUseIndexAccess index_access = AcquireUseIndexForRetirement();
    ResourceUseIndex *const index = index_access.Get();

    if (!index)
        return false;

    const ResourceIdentity identity = MakeResourceIdentity(handle);

    if (!IsUsableResourceIdentity(identity))
        return false;

    const bool declared = index->DeclareFullCoverage(identity);

    if (!declared)
        MLogError(Vulkan, u8"[RenderPass::DeclarePipelineFullUseCoverage] 声明用途覆盖失败（索引容量？）: %s",
                  reason ? reason : "unspecified");

    return declared;
}

void RenderPass::ForgetPipelineUses(const PipelineHandle handle)
{
    if (!handle.IsValid())
        return;

    ResourceUseIndexAccess index_access = AcquireUseIndexForRetirement();
    ResourceUseIndex *const index = index_access.Get();

    if (!index)
        return;

    const ResourceIdentity identity = MakeResourceIdentity(handle);

    if (IsUsableResourceIdentity(identity))
        index->Forget(identity);
}

bool RenderPass::ReleasePipeline(const PipelineHandle handle)
{
    if (!handle.IsValid())
        return false;

    // C03 证据门：仍有已证实的在飞用途 ⇒ 拒绝，等用途收口后再退休。
    // 未接线（空租约）/无身份 ⇒ 维持接线前行为，不假装有证据。
    if (HasUnprovenPipelineUses(handle))
    {
        const Pipeline *const still_alive = ResolvePipeline(handle);

        MLogWarning(Vulkan, u8"[RenderPass::ReleasePipeline] 管线 '%s' 仍有未证明的用途，拒绝销毁"
                    u8"（等命令单元 reset/discard 后再退休）",
                    still_alive ? still_alive->GetName().c_str() : "<unknown>");
        return false;
    }

    Pipeline *payload = nullptr;

    switch (pipeline_slots.ReleaseSlot(handle, payload))
    {
        case GenerationalSlotMap<PipelineTag, Pipeline>::ReleaseResult::Released:
        {
            if (payload)
            {
                // 先断开所有旁表引用，再销毁：否则 memo 里会留下指向已删对象的条目。
                // 非拥有索引：只断开关联，物理销毁在下面统一做。
                pipeline_list.Remove(payload);

                for (int i = pipeline_memo.GetCount() - 1; i >= 0; --i)
                {
                    if (pipeline_memo[i].pipeline == payload)
                        pipeline_memo.Delete(i);
                }

                delete payload;
            }

            // 身份已死且载荷已销毁 ⇒ 摘除用途登记与覆盖声明，避免键长期占用索引容量。
            ForgetPipelineUses(handle);

            GetResourceTelemetryLedger().Publish(this, pipeline_slots, sizeof(Pipeline));
            return true;
        }

        case GenerationalSlotMap<PipelineTag, Pipeline>::ReleaseResult::DeferredUses:
        {
            // 身份已失效，载荷等借用归还后由 DrainDeferredPipelines 收割。
            //
            // 包装对象此时仍在 pipeline_list 里（唯一所有者仍是槽表），但它的身份已死。
            // 必须同步摘掉 memo 条目：否则下一次同程序请求会从 memo 里拿到一个
            // **句柄已失效**的对象，调用方既无法缓存也无法解析它（静默交付死身份）。
            for (int i = pipeline_memo.GetCount() - 1; i >= 0; --i)
            {
                if (pipeline_memo[i].pipeline_handle == handle)
                    pipeline_memo.Delete(i);
            }

            // 身份已失效 ⇒ 摘除用途登记（载荷由借用归还后收割）。
            ForgetPipelineUses(handle);

            GetResourceTelemetryLedger().Publish(this, pipeline_slots, sizeof(Pipeline));
            return true;
        }

        default:
            return false;
    }
}

void RenderPass::DrainDeferredPipelines()
{
    ValueArray<Pipeline *> pending;
    pipeline_slots.TakePendingReleased(pending);

    if (pending.GetCount() == 0)
        return;

    for (int i = 0; i < pending.GetCount(); ++i)
    {
        Pipeline *pipeline = pending[i];

        if (!pipeline)
            continue;

        pipeline_list.Remove(pipeline);

        for (int m = pipeline_memo.GetCount() - 1; m >= 0; --m)
        {
            if (pipeline_memo[m].pipeline == pipeline)
                pipeline_memo.Delete(m);
        }

        delete pipeline;
    }

    GetResourceTelemetryLedger().Publish(this, pipeline_slots, sizeof(Pipeline));
}

bool RenderPass::RetirePipeline(const PipelineHandle handle, const GpuSubmissionToken &token,
                                const char *reason)
{
    // fail-closed：无身份或有活动 CPU 借用一律拒绝。CPU 借用的延迟收割归
    // ReleasePipeline/DrainDeferredPipelines 独占；本环只处理无借用的 GPU 在飞退役，
    // 故环等待表恒空，PumpEnqueued 无需（也不得）关联借用归还。
    if (!handle.IsValid() || pipeline_slots.BorrowCountOf(handle) > 0)
        return false;

    Pipeline *payload = ResolvePipeline(handle);

    using Ring = ResourceRetirementRing<PipelineTag, Pipeline>;
    const Ring::RetireResult result = pipeline_retire_ring_.RetireDetailed(handle, token, reason);

    if (result != Ring::RetireResult::Retired && result != Ring::RetireResult::RetiredPendingUses)
        return false;

    // 身份已失效：先断开旁表引用。物理销毁由退役队列在凭据证明完成后执行，这里绝不 delete。
    if (payload)
    {
        pipeline_list.Remove(payload);

        for (int i = pipeline_memo.GetCount() - 1; i >= 0; --i)
        {
            if (pipeline_memo[i].pipeline == payload)
                pipeline_memo.Delete(i);
        }
    }

    GetResourceTelemetryLedger().Publish(this, pipeline_slots, sizeof(Pipeline));

    // 身份已失效 ⇒ 摘除用途登记。载荷仍由退役环保活到凭据证明完成，但身份不会再被
    // 任何调用方解析，留着登记只会永久占用索引容量、并在关闭报告里留下不可归因的键。
    ForgetPipelineUses(handle);

    return true;
}

int RenderPass::PumpPipelineRetirement(const SubmissionCompletionOracle *oracle)
{
    const int released = pipeline_retire_ring_.PumpEnqueued(oracle);

    if (released > 0)
        GetResourceTelemetryLedger().Publish(this, pipeline_slots, sizeof(Pipeline));

    return released;
}
}//namespace hgl::vk

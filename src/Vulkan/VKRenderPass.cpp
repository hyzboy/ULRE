#include<hgl/vk/VKRenderPass.h>
#include<hgl/core/ResourceDomain.h>
#include<hgl/core/ResourceTelemetryLedger.h>
#include<hgl/core/ResourceRegistryTransaction.h>
#include<hgl/vk/VKDevice.h>
#include<cstdint>
#include<hgl/vk/pipeline/VKPipelineResolver.h>
#include<hgl/vk/VKShaderProgram.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/common/DebugChannel.h>
#include<hgl/log/Log.h>
namespace hgl::graph{
RenderPass::RenderPass(VulkanDevice *dev,const AnsiString &n,VkRenderPass rp,const VkFormatList &cf,VkFormat df)
{
    device=dev;
    name=n;
    pipeline_cache=dev->GetPipelineCache();
    render_pass=rp;
    color_formats=cf;
    depth_format=df;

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

    LogDebug("[RenderPass::~RenderPass] Clearing pipeline_list...");
    // 先让全部管线句柄失效，再清表：跨帧缓存持着句柄，销毁顺序反了会留下
    // 「句柄仍有效、管线已没了」的窗口（P2-5）。
    pipeline_slots.InvalidateAll();
    pipeline_memo.Clear();
    pipeline_list.Clear();

    // R1：通道消失后，旧 PipelineHandle 必须确定地解析失败 —— 关闭域，
    // 而不是只让槽位失效（后者在表内存仍可读时会被误判为「还能问」）。
    pipeline_slots.CloseDomain();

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
                                      const mtl::MaterialPipelineConfig &config,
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
                                               const mtl::MaterialPipelineConfig &config,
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
            GLogError(u8"[RenderPass] 管线身份预留失败，管线未入表");
            delete p;
            return(nullptr);
        }

        const auto pipeline_handle = tx.Commit();

        if(!pipeline_handle.IsValid())
        {
            GLogError(u8"[RenderPass] 管线身份提交被否决，管线未入表");
            delete p;
            return(nullptr);
        }

        if(!pipeline_list.Contains(p))
            pipeline_list.Add(p);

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

Pipeline *RenderPass::CreatePipeline(ShaderProgram *mtl,const mtl::MaterialPipelineConfig &config)
{
    if(!mtl)
        return(nullptr);

    // 颜色通道专用重载（line/text）：keep_fragment_shader = false——depth-only
    // 通道的 FS 保留判据需要 recipe 语义，本重载无法表达（MaterialPipelineConfig
    // 无 alpha_test/dither 字段），有 depth-only 需求的材质请走 recipe 重载。
    return CreatePipelineForProgram(mtl, config, false);
}

Pipeline *RenderPass::CreatePipeline(ShaderProgram *mtl,const mtl::MaterialRecipe &recipe,
                                     mtl::MaterialPipelineConfig *out_config)
{
    if(!mtl)
        return(nullptr);

    // recipe 必须已完成 NormalizeRecipe（组件/acquire 边界负责），此处直接从
    // 规范化 overrides 重建渲染状态，不再反查 ResolvedMaterial——Vulkan 层
    // 由此不依赖材质注册表。
    mtl::ResolvedMaterialRenderState render_state{};
    if(!mtl::TryGetNormalizedRecipeRenderState(recipe, render_state))
    {
        // 唯一取用口（S4b/D4）：未归一化 ⇒ 明确失败，不再有"静默给默认值"的第二条路。
        GLogError(u8"[RenderPass::CreatePipeline] recipe not normalized (call NormalizeRecipe at the authoring/acquire boundary): '%s' domain=%s",
                  recipe.recipe_name.c_str(), mtl::GetMaterialDomainName(recipe.domain));
        return nullptr;
    }

    // Lines 图元（LineQuad mesh shader 输出 quad 三角形）：绕序不定——强制双面绘制
    //（cull off）
    if (mtl->GetPrimitiveType() == PrimitiveType::Lines)
        render_state.pipeline_config.cull_mode = VK_CULL_MODE_NONE;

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
bool RenderPass::ReleasePipeline(const PipelineHandle handle)
{
    if (!handle.IsValid())
        return false;

    Pipeline *payload = nullptr;

    switch (pipeline_slots.ReleaseSlot(handle, payload))
    {
        case GenerationalSlotMap<PipelineTag, Pipeline>::ReleaseResult::Released:
        {
            if (payload)
            {
                // 先断开所有旁表引用，再销毁：否则 memo 里会留下指向已删对象的条目。
                pipeline_list.DetachByValue(payload);

                for (int i = pipeline_memo.GetCount() - 1; i >= 0; --i)
                {
                    if (pipeline_memo[i].pipeline == payload)
                        pipeline_memo.Delete(i);
                }

                delete payload;
            }

            GetResourceTelemetryLedger().Publish(this, pipeline_slots, sizeof(Pipeline));
            return true;
        }

        case GenerationalSlotMap<PipelineTag, Pipeline>::ReleaseResult::DeferredUses:
            return true;    // 身份已失效，载荷等借用归还后由 DrainDeferredPipelines 收割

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

        pipeline_list.DetachByValue(pipeline);

        for (int m = pipeline_memo.GetCount() - 1; m >= 0; --m)
        {
            if (pipeline_memo[m].pipeline == pipeline)
                pipeline_memo.Delete(m);
        }

        delete pipeline;
    }

    GetResourceTelemetryLedger().Publish(this, pipeline_slots, sizeof(Pipeline));
}
}//namespace hgl::graph

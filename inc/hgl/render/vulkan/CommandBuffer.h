#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/pipeline/VKPipeline.h>
#include<hgl/render/vulkan/pipeline/VKComputePipeline.h>
#include<hgl/common/BuildFeatures.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/render/vulkan/VKSyncTrace.h>
#endif
#include<hgl/render/contracts/ShaderStageDef.h>   // kMeshFragment：push constant 的 stage 位
#include<hgl/color/Color4f.h>
#include<hgl/type/MemoryUtil.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/VKResourceUseSet.h>
#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/render/vulkan/VkContractAliases.h>
namespace hgl::render::vulkan{
class IRenderTarget;

/// R1-D：查询受管 CommandBuffer 的当前录制是否失效；裸 VkCommandBuffer 也不能绕过提交门。
bool IsManagedCommandBufferPoisoned(VkCommandBuffer cb,const char **out_reason=nullptr);

class CommandBuffer
{
public:

    OBJECT_LOGGER

protected:

    /**
     * 设备属性的寿命令牌：声明在最前 ⇒ 逆序析构时最后释放。
     *
     * `dev_attr` 是裸指针，命令单元在构造时（设备仍存活）取得令牌，之后
     * `AcquireUseIndex()` 读取属性内部的索引门指针时不再依赖「设备恰好还没删
     * 属性」。设备关闭会先封准入，晚到的 acquire 仍是空租约。
     */
    DeviceRuntimeLease attr_lifetime;

    const DeviceRuntimeState *dev_attr;

    VkCommandPool cmd_pool;

    VkCommandBuffer cmd_buf;

    bool cmd_begin;

    // ── R3：命令单元资源使用集合 ─────────────────────────────────────────
    //
    // 本命令缓冲录制期间读写的资源代际在此登记，提交时与真实 token 绑定，
    // 完成证明到达前保活；重置/丢弃必须由所有者（本对象）显式确认。
    //
    // 索引访问租约必须先于集合声明：成员按逆序析构 ⇒ `use_set` 先解绑旧索引，
    // 引脚随后释放，索引不会在集合仍持有登记时被销毁。
    //
    // 这里刻意用**寿命引脚**而不是准入租约：引脚不计入关闭等待，否则「关闭等
    // 命令单元释租约」与「命令单元是依赖树、只能在关闭成功后拆除」会互等。
    // 新录制仍由 `PinUseIndex(true)` 在关闭后拒绝。
    ResourceUseIndexPin use_index_pin;
    ResourceUseSet use_set;
    CommandOwner   use_owner;                 ///< id 进程唯一，generation 每次成功 Begin 递增
    ResourceUseSetOptions use_options;        ///< 默认按需增长（初始预留 128，无硬预算）
    bool           use_resubmittable = true;  ///< 一次性 CB 置 false：完成后自动收敛

    /**
     * 用途集合的可读标签（创建点注入的对象名）。
     *
     * `ResourceUseSet::Open` 只存 `const char*`，因此必须由本对象**持有**这份
     * 字符串，否则关闭诊断读到的是悬垂指针。没有注入时退回 "cmd"。
     */
    AnsiString     use_label = "cmd";

    virtual bool CanRecordCompute(const char *) { return true; }

public:

    CommandBuffer(const DeviceRuntimeState *attr,VkCommandBuffer cb,VkCommandPool pool=VK_NULL_HANDLE);
    virtual ~CommandBuffer();

    operator VkCommandBuffer(){return cmd_buf;}
    operator const VkCommandBuffer()const{return cmd_buf;}
    operator const VkCommandBuffer *()const{return &cmd_buf;}

    const bool IsBegin()const{return cmd_begin;}

    // ── R3：命令单元使用集合入口 ─────────────────────────────────────────

    ResourceUseSet &GetUseSet(){return use_set;}
    const ResourceUseSet &GetUseSet()const{return use_set;}
    const CommandOwner &GetUseOwner()const{return use_owner;}

    /// 兼容入口：设置显式并发活跃用途硬预算（0 保留旧默认 128 硬预算语义）；默认走 SetUseSetOptions() 动态增长。须在下一次 Begin 前设置。
    void SetUseSetCapacity(uint32_t max_resources)
    {
        use_options.hard_budget = max_resources == 0u ? kResourceUseSetDefaultUses : max_resources;
    }

    /// 设置完整容量契约（初始预留 + 可选硬预算）；须在下一次 Begin 前设置。
    void SetUseSetOptions(const ResourceUseSetOptions &options){use_options=options;}
    const ResourceUseSetOptions &GetUseSetOptions() const {return use_options;}

    /// 一次性命令缓冲置 false：全部提交证明完成后自动收敛，不再保活。
    void SetUseResubmittable(bool v){use_resubmittable=v;}

    /**
     * 注入用途集合的可读标签（创建点传入对象名）。
     *
     * 关闭期 `ResourceUseIndex::DescribeHolders` 打印的就是它 —— 没有名字，
     * 「谁还持有这 27 个缓冲」只能答到 `label="cmd"`，无法归因到具体所有者。
     * 本对象持有该字符串，`Open()` 只保存指针。
     */
    void SetUseLabel(const AnsiString &name)
    {
        if(name.Length()>0)
            use_label=name;
    }

    /// 绑定既有帧事务（录制/丢弃语义与之同步）；nullptr 解绑。
    void BindUseTransaction(FrameSubmission *tx){use_set.BindTransaction(tx);}

    FrameDiag RecordResourceUse(const ResourceIdentity &key,ResourceUsage usage,ResourceLease &out_lease)
    {
        const FrameDiag d=use_set.AddUse(key,usage,out_lease);
        if(!d.Ok())
            use_set.PoisonUse("RecordResourceUse",d.reason);
        return d;
    }

    FrameDiag RecordResourceUseWithDeps(const ResourceIdentity &key,ResourceUsage usage,
                                        const ResourceIdentity *deps,uint32_t dep_count,
                                        ResourceLease &out_lease)
    {
        const FrameDiag d=use_set.AddUseWithDeps(key,usage,deps,dep_count,out_lease);
        if(!d.Ok())
            use_set.PoisonUse("RecordResourceUseWithDeps",d.reason);
        return d;
    }

    FrameDiag RecordConsumerReadUse(const ResourceIdentity &key,ResourceLease &out_lease)
    {
        const FrameDiag d=use_set.AddConsumerReadUse(key,out_lease);
        if(!d.Ok())
            use_set.PoisonUse("RecordConsumerReadUse",d.reason);
        return d;
    }

    bool IsRecordingPoisoned() const { return use_set.IsUsePoisoned(); }

    /// R0：集合外失败回灌到同一诊断报告（不改变控制流）。
    void NoteUseFailure(const char *site,const char *reason,bool required,
                        const ResourceIdentity &key=ResourceIdentity(),bool identity_resolved=false,
                        uint64_t handle_bits=0u,ResourceUsage usage=ResourceUsage::Read,
                        FrameSubmitStatus status=FrameSubmitStatus::Invalid)
    {
        use_set.NoteExternalUseFailure(site,reason,required,key,identity_resolved,handle_bits,usage,status);
    }

    /// R0：功能明确未启用而跳过（单列，不算失败）。
    void NoteUseDisabled(const char *site,const char *reason,
                         const ResourceIdentity &key=ResourceIdentity(),bool identity_resolved=false,
                         uint64_t handle_bits=0u,ResourceUsage usage=ResourceUsage::Read)
    {
        use_set.NoteExternalUseDisabled(site,reason,key,identity_resolved,handle_bits,usage);
    }

    /**
     * rh6-compute：dispatch 前登记本命令单元在 compute 阶段读写的资源用途（状态门版）。
     *
     * 口径与 `PipelineMaterialRenderer::RecordIndirectDrawUse` 一致，只是资源来自 compute：
     *   * 身份结构无效（无域／kind 未定义／代际 0）⇒ `Invalid`，不触碰集合；
     *   * 集合不在 `Recording` ⇒ 如实 `Rejected`，reason 取当前状态名（不猜完成、
     *     不替调用方丢弃上一轮仍在飞的用途）；
     *   * 其余交 `ResourceUseSet::AddUse`：同键去重与租约计数由集合负责，
     *     用途保活到真实提交证据到达（由命令所有者确认 reset/discard 才释放）。
     *
     * 出参租约只是槽位凭据（≠ 完成证明），调用方无需跨帧持有。
     */
    FrameDiag RecordDispatchUse(const ResourceIdentity &key,ResourceUsage usage)
    {
        const ResourceIdentityStatus id_status = ValidateResourceIdentity(key);
        if(id_status!=ResourceIdentityStatus::Ok)
            return FrameDiag{FrameSubmitStatus::Invalid,GetResourceIdentityStatusName(id_status),key.LowWord()};

        if(ResourceUseSetState::Recording!=use_set.GetState())
            return FrameDiag{FrameSubmitStatus::Rejected,ResourceUseSetStateName(use_set.GetState()),0};

        ResourceLease lease;
        const FrameDiag d=use_set.AddUse(key,usage,lease);
        if(!d.Ok())
            use_set.PoisonUse("RecordDispatchUse",d.reason);
        return d;
    }

    /// 把已录制完成的 secondary 命令单元用途并入本 primary（按值合并，无寿命耦合）。
    FrameDiag ExecuteSecondaryUseSet(const ResourceUseSet &secondary)
    {
        return use_set.ExecuteSecondary(secondary);
    }

    FrameDiag BeginUseClosing(){return use_set.BeginClosing();}
    FrameDiag RequestUseDiscard(const char *reason){return use_set.RequestDiscard(reason);}
    FrameDiag ConfirmUseDiscard(const char *reason){return use_set.ConfirmDiscard(use_owner,reason);}
    FrameDiag ConfirmUseReset(const char *reason){return use_set.ConfirmReset(use_owner,reason);}
    FrameDiag PollUseCompletions();

    bool global_sets_bound=false; ///< 本 cmd 已绑全局 Bindless 集（唯一集合）（GraphicsContext::BindGlobalDescriptorSets 守卫，每次 Begin 复位）

    virtual bool BindPipeline(ComputePipeline *p);
    virtual void Dispatch(uint32_t group_count_x,uint32_t group_count_y=1,uint32_t group_count_z=1);
    virtual void DispatchIndirect(VkBuffer buf,VkDeviceSize offset=0);

    virtual bool Begin();
    virtual bool End()
    {
        if(!cmd_begin)
            return(false);

        cmd_begin=false;

#ifdef _DEBUG
        // 兜底收口：调用方漏配对时，不把未闭合的调试标注带进 vkEndCommandBuffer
        //（未闭合标签会让抓帧工具的区域树错位，且校验层会报 label 不平衡）。
        while(debug_region_depth>0)
            EndRegion();
#endif//_DEBUG

        VkResult result=vkEndCommandBuffer(cmd_buf);
        if(result!=VK_SUCCESS)
        {
            LogErrorF("[CMD] vkEndCommandBuffer failed cmd={:p} result={}",
                     (void*)cmd_buf,static_cast<int>(result));
#if ULRE_ENABLE_DEBUG_BRIDGE
            SyncTrace::OnCommandBufferEnd(false);
#endif
            return(false);
        }

        if(use_set.IsUsePoisoned())
        {
            const char *const site=use_set.GetUsePoisonSite();
            const char *const reason=use_set.GetUsePoisonReason();
            LogErrorF("[CMD] recording poisoned at End cmd={:p} site={} reason={}",
                     (void*)cmd_buf,site?site:"",reason?reason:"");
            use_set.LogUseTraceSummary("cmd-end-poisoned",true);
#if ULRE_ENABLE_DEBUG_BRIDGE
            SyncTrace::OnCommandBufferEnd(false);
#endif
            return(false);
        }

#if ULRE_ENABLE_DEBUG_BRIDGE
        SyncTrace::OnCommandBufferEnd(true);
#endif
        // R3：录制收口。使用集合不在 Recording（例如上一轮提交尚未证明完成、
        // 本轮 Begin 未获准重开）时保持原状，绝不静默丢弃在飞用途。
        if(use_set.GetState()==ResourceUseSetState::Recording)
        {
            const FrameDiag use_diag=use_set.EndRecording();
            if(!use_diag.Ok())
            {
                LogErrorF("[CMD] use-set EndRecording failed cmd={:p} reason={}",
                         (void*)cmd_buf,use_diag.reason);
                return(false);
            }
            use_set.LogUseTraceSummary("cmd-end",true);
        }
        return(true);
    }

    void PipelineBarrier2(const VkDependencyInfo *dep_info);
    void PipelineBarrier2(const VkDependencyInfo &dep_info);

    void MemoryBarrier2(VkPipelineStageFlags2 src_stage,
                        VkPipelineStageFlags2 dst_stage,
                        VkAccessFlags2 src_access,
                        VkAccessFlags2 dst_access);

    void BufferMemoryBarrier2(VkBuffer buffer,
                              VkPipelineStageFlags2 srcStageMask,
                              VkPipelineStageFlags2 dstStageMask,
                              VkAccessFlags2 srcAccessMask,
                              VkAccessFlags2 dstAccessMask,
                              VkDeviceSize offset=0,
                              VkDeviceSize size=VK_WHOLE_SIZE);

    void ImageMemoryBarrier2(VkImage image,
                             VkPipelineStageFlags2 srcStageMask,
                             VkPipelineStageFlags2 dstStageMask,
                             VkAccessFlags2 srcAccessMask,
                             VkAccessFlags2 dstAccessMask,
                             VkImageLayout oldImageLayout,
                             VkImageLayout newImageLayout,
                             const VkImageSubresourceRange &subresourceRange);

    void FillBuffer(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, uint32_t data)
    {
        vkCmdFillBuffer(cmd_buf, buffer, offset, size, data);
    }

    // ── 调试标注（VK_EXT_debug_utils；RenderDoc / 校验层 / 抓帧工具可见）───────
    //
    // 设计要点：
    //   * 全部只在 _DEBUG 下产生 vkCmd*DebugUtilsLabelEXT 调用；Release 侧是空 inline
    //     ⇒ 调用点可以无 #ifdef 直接写。
    //   * 形参一律 **const char\*** 而非 AnsiString：字符串转换发生在实现内部，
    //     Release 空实现 ⇒ 调用点连一次字符串构造都不付（时间/分配都为零）。
    //   * `debug_region_depth` 维护父子层次，End() 负责兜底收口（见上）。
    //
    // 用法（层次由调用方按配对维护）：
    //     BeginRegion("cmd");                 // 顶层：整条命令缓冲
    //       BeginPassRegion("pass",w,h);      // pass 作用域
    //         BeginRegion("layout transition",<amber>);
    //         EndRegion();
    //       EndRegion();                      // 由 EndRendering/EndRenderingPresent 收
    //     // End() 自动收掉残留层
#ifdef _DEBUG
    /// 给本命令缓冲对象重命名（创建时已按 ObjectNameBuilder 命名；此处用于运行期改标）。
    void SetDebugName(const AnsiString &);

    /// 打开一个调试标注区域（必须与 EndRegion() 配对；End() 会兜底收口）。
    void BeginRegion(const char *name,const Color4f &color=Color4f(1.0f,1.0f,1.0f,1.0f));

    /// pass 作用域：区域名 = "<kind> <width>x<height>"。格式化在实现内部完成。
    void BeginPassRegion(const char *kind,uint32_t width,uint32_t height);

    /// 关闭最近一个调试标注区域（数量不匹配时安全空转）。
    void EndRegion();

    /// 点标记（非作用域）：用于标注"某一刻发生了什么"的离散事件。
    void InsertMarker(const char *name,const Color4f &color=Color4f(1.0f,1.0f,1.0f,1.0f));

    /// 当前未闭合的调试区域层数（End() 兜底收口用）。
    int debug_region_depth=0;
#else
    // Release：空 inline。形参保持与 Debug 侧完全一致的默认值，否则单参数调用点编不过。
    // 字符串一律以 const char* 传入、转换在（此处为空的）实现内部 ⇒ 调用点零构造开销。
    void SetDebugName(const AnsiString &){}
    void BeginRegion(const char *,const Color4f & =Color4f(1.0f,1.0f,1.0f,1.0f)){}
    void BeginPassRegion(const char *,uint32_t,uint32_t){}
    void EndRegion(){}
    void InsertMarker(const char *,const Color4f & =Color4f(1.0f,1.0f,1.0f,1.0f)){}
#endif//_DEBUG
};//class CommandBuffer

struct RenderPassOptions
{
    bool bind_color = true;
    bool bind_depth = true;
    bool load_color = false;
    bool load_depth = false;
    bool depth_read_only = false;
    bool resources_prepared = false;
    const char *pass_name = nullptr;
    VkImageLayout color_old_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout depth_old_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    bool use_scissor = false;
    VkRect2D scissor{};
    bool clear_scissor_depth = false;
    bool clear_scissor_color = false;
    float clear_depth_value = 0.0f; // Reversed-Z 默认（0.0f = 远平面）

    /// 本 pass 的剔除模式（见 ecs::CullMode）：-1 = Inherit（沿用材质配置）；
    /// 其余取值为 VkCullModeFlags（VK_CULL_MODE_*）——强制本 pass 的剔除行为。
    /// 本层只做数值透传，不做任何隐式推断（如“depth-only 就翻面”）。
    int cull_mode = -1;
};

class RenderCmdBuffer:public CommandBuffer
{
private:

    uint32_t cv_count;
    VkClearValue *clear_values;
    VkRect2D render_area;
    VkViewport viewport;

    VkPipelineLayout pipeline_layout;

    bool is_rendering_active_ = false;
    uint32_t active_color_attachment_count_ = 0;
    bool active_depth_read_only_ = false;

    bool has_cached_pipeline_state_ = false;
    ::hgl::mtl::MaterialPipelineConfig cached_pipeline_config_{};
    uint32_t cached_effective_cull_mode_ = 0;
    bool cached_effective_depth_write_ = false;
    bool cached_color_blend_applied_ = false;

    void ResetPipelineStateCache()
    {
        has_cached_pipeline_state_ = false;
        cached_color_blend_applied_ = false;
    }

    bool CanRecordCompute(const char *operation) override;

    /// 本 pass 生效的剔除模式（-1 = 沿用材质配置）；由 BeginRendering 从
    /// RenderPassOptions 解析，绘制时在 ApplyPipelineState 里应用
    int cull_mode;

    /*
    * 绝大部分desc绑定会全部使用这些自动绑定器绑定
    * 该数据在渲染前分别会有各自的模块设置进来
    * 比如
    *    DescriptSetType::RenderTarget  即该由RenderTarget模块设置
    *    DescriptSetType::World         预留/旧体系标记
    */

public:

    using CommandBuffer::BindPipeline;

    RenderCmdBuffer(const DeviceRuntimeState *attr,VkCommandBuffer cb);
    ~RenderCmdBuffer();

    bool Begin() override
    {
        if(!CommandBuffer::Begin())
            return false;

        ResetPipelineStateCache();
        return true;
    }

    bool End() override
    {
        return CommandBuffer::End();
    }

    void SetRenderArea(const VkRect2D &ra){render_area=ra;}
    void SetViewport(const VkViewport &vp){viewport=vp;}
    const VkViewport &GetViewport()const{return viewport;}

    void SetClearColor(uint32_t index,const Color4f &cc)
    {
        if(index>=cv_count)
        {
            // clear_values 未就绪（BeginRendering 前调用）：延迟到 BeginRendering 时应用
            if(index>=16)return;
            clear_values=hgl_align_realloc<VkClearValue>(clear_values,index+1);
            cv_count=index+1;
        }

        mem_copy<float>(clear_values[index].color.float32,(const float *)&cc,4);
    }

    void SetClearColorUint(uint32_t index,uint32_t r,uint32_t g,uint32_t b,uint32_t a)
    {
        if(index>=cv_count)
        {
            if(index>=16)return;
            clear_values=hgl_align_realloc<VkClearValue>(clear_values,index+1);
            cv_count=index+1;
        }

        clear_values[index].color.uint32[0]=r;
        clear_values[index].color.uint32[1]=g;
        clear_values[index].color.uint32[2]=b;
        clear_values[index].color.uint32[3]=a;
    }

    void SetClearDepthStencil(uint32_t index,float d=0.0f,float s=0)
    {
        if(index>=cv_count)return;

        VkClearValue *cv=clear_values+index;

        cv->depthStencil.depth=d;
        cv->depthStencil.stencil=s;
    }

    void SetLineWidth(float w)
    {
        vkCmdSetLineWidth(cmd_buf,w);
        ResetPipelineStateCache();
    }

    //以上设定在Begin开始后即不可改变

    void BeginRendering(const VkRenderingInfo *ri)
    {
        if(!ri)return;

        // 与 EndRendering() 配对（命名取 renderArea，和 BeginRendering(IRenderTarget*) 同形）
        BeginPassRegion("pass",ri->renderArea.extent.width,ri->renderArea.extent.height);

        vkCmdBeginRendering(cmd_buf,ri);
        is_rendering_active_ = true;
        active_color_attachment_count_ = ri->colorAttachmentCount;
        active_depth_read_only_ = ri->pDepthAttachment
                               && ri->pDepthAttachment->imageLayout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        ResetPipelineStateCache();
    }


    // Dynamic Rendering：直接从 render target 取附件构造 VkRenderingInfo
    // （替代 BeginRenderPass 的 framebuffer 路径——无 render pass/framebuffer 依赖）
    // 实现见 VKCommandBufferRender.cpp（需 IRenderTarget 完整定义，避免循环 include）
    bool BeginRendering(IRenderTarget *rt, const RenderPassOptions *options = nullptr);

    void EndRendering()
    {
        EndRegion();        // 关闭 BeginRendering 打开的 pass 作用域
        vkCmdEndRendering(cmd_buf);
        is_rendering_active_ = false;
        active_color_attachment_count_ = 0;
        active_depth_read_only_ = false;
        ResetPipelineStateCache();

        ProfilerPassEnd();  // GPU 查询 pass 结束（未配对 Begin 时安全空转）
    }

    // GpuQueryProfiler pass 结束钩子（实现在 VKCommandBufferRender.cpp，
    // 避免本头文件引入 VKQueryProfiler.h）
    void ProfilerPassEnd();

    // EndRendering 后将 color 附件转换到 PRESENT_SRC（dynamic rendering 无自动转换）
    // ——swapchain present 要求 image 处于 PRESENT_SRC_KHR（VUID-VkPresentInfoKHR-pImageIndices-01430）
    // 实现见 VKCommandBufferRender.cpp（需 IRenderTarget 完整定义）
    void EndRenderingPresent(IRenderTarget *rt);

    void TransitionSwapchainToPresent(IRenderTarget *rt);

    bool BindPipeline(Pipeline *p)
    {
        if(!p)return(false);

        vkCmdBindPipeline(cmd_buf,VK_PIPELINE_BIND_POINT_GRAPHICS,*p);
        return(true);
    }

    void PushConstants(VkShaderStageFlagBits shader_stage_bit,uint32_t offset,uint32_t size,const void *pValues)
    {
        vkCmdPushConstants(cmd_buf,pipeline_layout,(VkShaderStageFlagBits)shader_stage_bit,offset,size,pValues);
    }

    void PushConstants(VkPipelineLayout layout,
                       ShaderStageFlags stage_flags,
                       uint32_t offset,
                       uint32_t size,
                       const void *pValues)
    {
        vkCmdPushConstants(cmd_buf,layout,stage_flags.ToMask(),offset,size,pValues);
    }

    // 显式 layout 版（pipeline_layout 成员可能未设置——owner_batch 单集绑定分支）
    void PushConstants(VkPipelineLayout layout,const void *data,const uint32_t size)
    {
        constexpr ShaderStageFlags default_stages =
            ShaderStageFlags(hgl::render::kTaskMeshFragment) | ShaderStageFlagBits::eCompute;
        vkCmdPushConstants(cmd_buf,layout,default_stages.ToMask(),0,size,data);
    }

    void PushConstants(const void *data,const uint32_t size)
    {
        constexpr ShaderStageFlags default_stages =
            ShaderStageFlags(hgl::render::kTaskMeshFragment) | ShaderStageFlagBits::eCompute;
        vkCmdPushConstants(cmd_buf,pipeline_layout,default_stages.ToMask(),0,size,data);
    }

    void PushConstants(const void *data,const uint32_t offset,const uint32_t size)
    {
        constexpr ShaderStageFlags default_stages =
            ShaderStageFlags(hgl::render::kTaskMeshFragment) | ShaderStageFlagBits::eCompute;
        vkCmdPushConstants(cmd_buf,pipeline_layout,default_stages.ToMask(),offset,size,data);
    }

    void SetViewport        (uint32_t first,uint32_t count,const VkViewport *vp)    {vkCmdSetViewport(cmd_buf,first,count,vp);}
    void SetScissor         (uint32_t first,uint32_t count,const VkRect2D *sci)     {vkCmdSetScissor(cmd_buf,first,count,sci);}

    void SetDepthBias       (float constant_factor,float clamp,float slope_factor)  {vkCmdSetDepthBias(cmd_buf,constant_factor,clamp,slope_factor);}
    void SetDepthBounds     (float min_db,float max_db)                             {vkCmdSetDepthBounds(cmd_buf,min_db,max_db);}
    void SetBlendConstants  (const float constants[4])                              {vkCmdSetBlendConstants(cmd_buf,constants);ResetPipelineStateCache();}

    void SetStencilCompareMask  (VkStencilFaceFlags faceMask,uint32_t compareMask)  {vkCmdSetStencilCompareMask(cmd_buf,faceMask,compareMask);}
    void SetStencilWriteMask    (VkStencilFaceFlags faceMask,uint32_t compareMask)  {vkCmdSetStencilWriteMask(cmd_buf,faceMask,compareMask);}
    void SetStencilReference    (VkStencilFaceFlags faceMask,uint32_t compareMask)  {vkCmdSetStencilReference(cmd_buf,faceMask,compareMask);}

public: //draw

    // Mesh Shader（VK_EXT_mesh_shader）：以 threadgroup 网格发起绘制，无顶点输入
    // 实现见 VKCommandBufferRender.cpp——扩展函数需 vkGetDeviceProcAddr 动态加载
    void DrawMeshTasks(const uint32_t group_count_x,const uint32_t group_count_y=1,const uint32_t group_count_z=1);

    // Mesh Shader 间接绘制（multi-draw 合批）：不支持 multiDrawIndirect 时逐条退化
    void DrawMeshTasksIndirect(VkBuffer,VkDeviceSize offset,uint32_t drawCount,uint32_t stride=sizeof(VkDrawMeshTasksIndirectCommandEXT));
    void DrawMeshTasksIndirect(VkBuffer buf,uint32_t drawCount,uint32_t stride=sizeof(VkDrawMeshTasksIndirectCommandEXT)){return DrawMeshTasksIndirect(buf,0,drawCount,stride);}

    // Mesh Shader 间接计数绘制（VK_EXT_mesh_shader + drawIndirectCount）：GPU 写入 count 驱动动态绘制数
    void DrawMeshTasksIndirectCount(VkBuffer buffer,VkDeviceSize offset,VkBuffer countBuffer,VkDeviceSize countBufferOffset,uint32_t maxDrawCount,uint32_t stride=sizeof(VkDrawMeshTasksIndirectCommandEXT));
    void DrawMeshTasksIndirectCount(VkBuffer buffer,VkBuffer countBuffer,uint32_t maxDrawCount,uint32_t stride=sizeof(VkDrawMeshTasksIndirectCommandEXT)){return DrawMeshTasksIndirectCount(buffer,0,countBuffer,0,maxDrawCount,stride);}

public: //dynamic state

    // EDS 1/2/3 全动态状态：材质配置渲染侧应用（pipeline 只保留 shader 部分）。
    // 实现见 VKCommandBufferRender.cpp
    void ApplyPipelineState(const ::hgl::mtl::MaterialPipelineConfig &config);

public:

};//class RenderCmdBuffer:public CommandBuffer

/**
 * Compute 命令缓冲：vkCmdDispatch / vkCmdDispatchIndirect 及 COMPUTE bind point
 * 的管线/描述符/push constant 绑定。提交走通用 Queue::Submit(CommandBuffer*)。
 * 由 Device::CreateComputeCommandBuffer 创建，复用 graphics family cmd_pool
 * （Vulkan 保证 graphics queue 支持 compute）。
 */
class ComputeCmdBuffer:public CommandBuffer
{
public:

    ComputeCmdBuffer(const DeviceRuntimeState *attr,VkCommandBuffer cb):CommandBuffer(attr,cb)
    {
    }

    void PushConstants(VkPipelineLayout pipeline_layout,const void *data,const uint32_t size)
    {
        vkCmdPushConstants(cmd_buf,pipeline_layout,VK_SHADER_STAGE_COMPUTE_BIT,0,size,data);
    }

    void PushConstants(VkPipelineLayout pipeline_layout,const void *data,const uint32_t offset,const uint32_t size)
    {
        vkCmdPushConstants(cmd_buf,pipeline_layout,VK_SHADER_STAGE_COMPUTE_BIT,offset,size,data);
    }

};//class ComputeCmdBuffer:public CommandBuffer

class TextureCmdBuffer:public CommandBuffer
{
public:

    TextureCmdBuffer(const DeviceRuntimeState *attr,VkCommandBuffer cb,VkCommandPool pool=VK_NULL_HANDLE):CommandBuffer(attr,cb,pool)
    {
    }

    template<typename ...ARGS> void CopyBufferToImage   (ARGS...args){vkCmdCopyBufferToImage(cmd_buf,args...);}
    template<typename ...ARGS> void CopyImageToBuffer   (ARGS...args){vkCmdCopyImageToBuffer(cmd_buf,args...);}
    template<typename ...ARGS> void BlitImage           (ARGS...args){vkCmdBlitImage        (cmd_buf,args...);}
};//class TextureCmdBuffer:public CommandBuffer
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>

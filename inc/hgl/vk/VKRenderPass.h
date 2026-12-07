#pragma once

#include<hgl/vk/VK.h>
#include<hgl/vk/pipeline/VKPipeline.h>
#include<hgl/vk/VKShaderProgram.h>
#include<hgl/core/GenerationalSlotMap.h>
#include<hgl/core/ResourceBorrow.h>
#include<hgl/vk/ResourceRetirementRing.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/log/Log.h>

namespace hgl::graph{

using VkFormatList=ValueArray<VkFormat>;
/**
 * RenderPass功能封装<br>
 * RenderPass在创建时，需要指定输入的color imageview与depth imageview象素格式，
 * 在随后创建Framebuffer时，需要同时指定RenderPass与ColorImageView,DepthImageView，象素格式要一致。
 */
class RenderPass
{
    OBJECT_LOGGER

    VulkanDevice *  device;
    VkPipelineCache pipeline_cache;
    VkRenderPass    render_pass;
    AnsiString      name;               ///< RenderPass名称，用于调试

    VkFormatList    color_formats;
    VkFormat        depth_format;

    VkExtent2D      granularity;        //FBO尺寸对齐粒度

protected:

    /// 管线包装对象的**非拥有索引**（只断开关联，不 delete）。
    ///
    /// 所有权唯一归 `pipeline_slots`：身份与物理生命周期同源，回收走
    /// `TryCloseAndTakeAlive` / `TakePendingReleased`。历史上这里是
    /// `ManagedArray<Pipeline>`（拥有型），于是通道析构会绕过借用计数直接
    /// `delete` 仍被 `PipelineBorrow` 借用的管线（rh-close-handout）。
    ValueArray<Pipeline *> pipeline_list;

    /**
     * 已解析 pipeline 包装对象的旁表（**上层早退**，区别于 PipelineResolver 的
     * `FinalPipelineKey` 缓存）。
     *
     * 为什么只需 `程序内容摘要 + 是否剥 FS` 两个字段：
     * - 颜色/深度附件格式是本 RenderPass 实例的常量（构造时固定，不随材质变）；
     * - 管线包装对象与 VkPipeline 句柄**一一对应**（`~Pipeline` 独占
     *   `vkDestroyPipeline`，一个句柄两个包装对象 = 双重销毁），所以"同程序同通道
     *   形态"必须复用同一个包装对象——这与既有的"扫 pipeline_list 找同
     *   VkPipeline"语义逐字一致，只是把 O(全局管线数) 的锁+线性扫描换成 O(1) 摘要比较；
     * - 键用 `mtl::ShaderProgramKey::GetDigest()`（内容派生，非指针身份——D2：
     *   对象地址复用会误判）。
     *
     * 命中的收益：不再进 `PipelineResolver::ResolveFinalPipeline`（全局互斥 +
     * `g_pipeline_cache` 全表线性扫描 + 每 stage 的模块 hash 查询），也不再打
     * `[RenderPass::CreatePipeline] Reuse existing Pipeline wrapper` 调试日志
     *（该日志曾是每图元每帧一条的刷屏源）。
     */
    struct PipelineMemoEntry
    {
        uint64      program_digest          = 0;    ///< 程序内容摘要（ShaderProgramKey::GetDigest）
        bool        strip_fragment_shader   = false;///< 本通道形态下是否剥掉片元阶段
        Pipeline *  pipeline                = nullptr;
        PipelineHandle pipeline_handle;             ///< 代际身份（P2-5）

        /// ValueArray 的 Remove/Find 需要；语义上不参与判重。
        bool operator == (const PipelineMemoEntry &rhs) const
        {
            return pipeline==rhs.pipeline;
        }
    };

    ValueArray<PipelineMemoEntry> pipeline_memo;

public:

    /**
     * 管线代际槽表（P2-5）。
     *
     * 管线对象归本通道所有、随通道销毁。ECS 侧却把 `Pipeline*` 缓存在跨帧表里
     * （`MaterialRuntimePipelineTable`，键 = 实体 + 通道）。一旦管线被释放/重建，
     * 缓存里的裸指针既无法自证有效，又会与同地址的新管线**静默混淆**。
     * 句柄让「缓存是否仍然指向同一根管线」变成可判定的事实。
     */
    GenerationalSlotMap<PipelineTag, Pipeline> pipeline_slots;

    /// 管线 → 句柄；不在本通道内返回无效句柄。
    PipelineHandle HandleOfPipeline(const Pipeline *pipeline) const
    {
        return pipeline_slots.FindHandle(pipeline);
    }

    /// 句柄 → 管线；失效（通道已析构 / 管线已释放）返回 nullptr。
    Pipeline *ResolvePipeline(const PipelineHandle handle) const
    {
        return const_cast<GenerationalSlotMap<PipelineTag, Pipeline> &>(pipeline_slots).PeekForDiagnostics(handle);
    }

    /**
     * 「这份缓存值是不是还是本通道里那根管线」的**单点判据**（rh4-batches-keys）。
     *
     * 批键与批计划缓存都跨帧保存 `Pipeline*`；管线被释放后同地址可能落一根新管线
     * （ABA）。`ResolvePipeline` 只回答「句柄还在不在」，调用方还要再比一次指针，
     * 两处漏一处就等于没校验 ⇒ 收成一个入口，所有缓存侧只调它。
     *
     * 无句柄表示该管线未走本通道的身份分配（旧路径/外部管线），沿用改造前的
     * 直接读缓存语义 —— 有身份才校验，是既有 `MaterialRuntimePipelineTable` 的口径。
     */
    bool IsPipelineCurrent(const PipelineHandle handle, const Pipeline *expected) const
    {
        if(!handle.IsValid())
            return true;

        return ResolvePipeline(handle)==expected;
    }

    /// 管线借用：借用期内即使显式释放，包装对象也推迟到归还后才销毁。
    using PipelineBorrow = ResourceBorrow<PipelineTag, Pipeline>;

    PipelineBorrow BorrowPipeline(const PipelineHandle handle)
    {
        return PipelineBorrow::Borrow(pipeline_slots, handle);
    }

    /**
     * 独立销毁入口（rh4-graphics-pipeline）。
     *
     * 此前管线只能随通道析构「级联销毁」，没有单条释放入口：跨帧缓存
     * （`MaterialRuntimePipelineTable`）一旦要淘汰某条管线，只能留下悬垂句柄。
     * 本入口让身份先失效、包装对象随后销毁，语义与通道侧一致。
     *
     * @return true = 已受理（含因借用推迟）；false = 句柄无效/槽位不可关闭
     */
    bool ReleasePipeline(const PipelineHandle handle);

    /// 取走借用已归还的推迟载荷并销毁（帧边界调用）。
    void DrainDeferredPipelines();

    uint32 GetPipelineLiveCount() const { return static_cast<uint32>(pipeline_slots.GetStats().live_count); }

    /// GPU 在飞保活退役（rh7-graphics-retire）。句柄当场失效，物理 `Pipeline`
    /// 包装的销毁推迟到 `token` 所指提交被证明完成（经 `PumpPipelineRetirement`）。
    /// 无有效凭据拒绝（fail-closed）；**有活动 CPU 借用时拒绝**——借用的延迟收割
    /// 仍归 `ReleasePipeline`/`DrainDeferredPipelines` 独占，本环不产生推迟载荷，
    /// 调用方应在归还借用后重试。返回 true 表示受理（含已入队待完成）。
    bool RetirePipeline(const PipelineHandle handle, const GpuSubmissionToken &token,
                        const char *reason = nullptr);

    /// 泵一次管线退役：只销毁已入队且被 `oracle` 证明完成的记录（`Pending`/
    /// `Unknown`/无预言机一律保留）。返回本次释放条数。不收割 CPU 推迟载荷。
    int PumpPipelineRetirement(const SubmissionCompletionOracle *oracle);

    /// 已入队待完成的管线退役记录数（关闭通道前应泵至 0，否则 fail-closed 泄漏）。
    uint32 PendingPipelineRetirementCount() const { return pipeline_retire_ring_.PendingRetirementCount(); }

    /// 管线退役队列统计（普查/门禁用）。
    DeferredRetirementQueue::Stats GetPipelineRetirementStats() const { return pipeline_retirement_.GetStats(); }

    /**
     * 程序 → pipeline 包装对象的解析入口（两个 program 重载的唯一实现）。
     *
     * 先查 `pipeline_memo`：命中直接返回同一包装对象，**完全不进 Vulkan 层**；
     * 未命中才走 `CreatePipeline(name, stages, layout, config, keep_fs)` 的完整路径。
     */
    Pipeline *CreatePipelineForProgram(ShaderProgram *,
                                       const mtl::MaterialPipelineConfig &config,
                                       bool keep_fragment_shader);

    Pipeline *CreatePipeline(const AnsiString &,
                             const ShaderStageCreateInfoList &,
                             VkPipelineLayout,
                             const mtl::MaterialPipelineConfig &config,
                             bool keep_fragment_shader = false);

private:
    /// GPU 在飞退役队列与环（rh7-graphics-retire）。声明序在 `pipeline_slots`
    /// 之后 ⇒ 析构时环先于槽表销毁；环析构只摘所有权登记，队列 fail-closed 保留
    /// 未证明完成的记录。域仍声明 `CpuOnly`（语义债：改 `DeviceBound` 需
    /// context_id/device_generation，属额外范围）；环以 `cpu_only=false` 装配，
    /// 故 `CpuOnly` 域不授予免票据捷径，`RetireCpuOnly` 首行即拒。
    DeferredRetirementQueue pipeline_retirement_;
    ResourceRetirementRing<PipelineTag, Pipeline> pipeline_retire_ring_;

    friend class RenderPassManager;
    RenderPass(VulkanDevice *,const AnsiString &name,VkRenderPass rp,const VkFormatList &cf,VkFormat df);

public:

    virtual ~RenderPass();

    operator const VkRenderPass()const{return render_pass;}

    const AnsiString &      GetName         ()const{return name;}
    const VkRenderPass      GetVkRenderPass ()const{return render_pass;}
    const VkPipelineCache   GetPipelineCache()const{return pipeline_cache;}

    const uint              GetColorCount   ()const{return color_formats.GetCount();}
    const VkFormatList &    GetColorFormat  ()const{return color_formats;}
    const VkFormat          GetColorFormat  (int index)const
    {
        if(index<0||index>=color_formats.GetCount())return VK_FORMAT_UNDEFINED;

        return color_formats.GetData()[index];
    }
    const VkFormat          GetDepthFormat  ()const{return depth_format;}

    const VkExtent2D &      GetGranularity  ()const{return granularity;}

public:

    Pipeline *CreatePipeline(ShaderProgram *,const mtl::MaterialPipelineConfig &config);

    /**
     * recipe 重载：从 recipe 解析出 `ResolvedMaterialRenderState` 后建管线。
     *
     * EDS 1/2/3 下管线**不保存**渲染状态 ⇒ 解析出的 `MaterialPipelineConfig` 是调用方
     * 必须带走的那一份（绘制期用它下发动态状态）。给了 `out_config` 就回传，没给则丢弃
     * ——调用方若还要画这一批，就必须取。
     */
    Pipeline *CreatePipeline(ShaderProgram *,const mtl::MaterialRecipe &recipe,
                             mtl::MaterialPipelineConfig *out_config = nullptr);

    /**
     * 从原始着色器阶段 + Pipeline Layout 创建管线（供 Compositor 系统使用）
     */
    Pipeline *CreatePipeline(const AnsiString &name,
                             const ShaderStageCreateInfoList &ssci,
                             VkPipelineLayout layout);
};//class RenderPass
}//namespace hgl::graph

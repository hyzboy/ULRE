#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/pipeline/VKPipeline.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/core/GenerationalSlotMap.h>
#include<hgl/core/ResourceBorrow.h>
#include<hgl/render/vulkan/ResourceRetirementRing.h>
#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::mtl { struct ResolvedMaterialRenderState; struct MaterialPipelineConfig; }

namespace hgl::render::vulkan{

using VkFormatList=ValueArray<VkFormat>;
/**
 * RenderPass功能封装<br>
 * RenderPass在创建时，需要指定输入的color imageview与depth imageview象素格式，
 * 在随后创建Framebuffer时，需要同时指定RenderPass与ColorImageView,DepthImageView，象素格式要一致。
 */
class RenderPass
{
    OBJECT_LOGGER

    Device *  device;
    VkPipelineCache pipeline_cache;

    /**
     * 设备属性寿命令牌（C03 pipeline-evidence-gate）。
     *
     * 用途索引由设备控制块持有；`DeviceRuntimeLease` 保证索引在本通道存活期间
     * 不被提前销毁。必须在构造时取得（此时 `device` 已就绪），不能延后到首次查询。
     */
    DeviceRuntimeLease dev_attr_lifetime;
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
     * - 键用 `::hgl::mtl::ShaderProgramKey::GetDigest()`（内容派生，非指针身份——D2：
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
     * 管线对象归本通道所有、随通道销毁。跨帧缓存使用句柄区分释放及同址重建，
     * 生产消费者须在使用期间持有管线与所属通道的租约。
     */
    GenerationalSlotMap<PipelineTag, Pipeline> pipeline_slots;

    /// 管线 → 句柄；不在本通道内返回无效句柄。
    PipelineHandle HandleOfPipeline(const Pipeline *pipeline) const
    {
        return pipeline_slots.FindHandle(pipeline);
    }

    /**
     * 退休期用途证据访问（C03 pipeline-evidence-gate）。
     *
     * 绘制期会按管线本体身份登记 Read 用途，因此身份失效时必须同步「遗忘」，
     * 否则用途索引会把永远不会再被没收的记录留到关闭期。设备不可用/索引未接线
     * ⇒ 返回空租约，调用方保持接线前行为。
     */
    ResourceUseIndexAccess AcquireUseIndexForRetirement() const;

    /// 该管线是否仍有**已证实的**在飞用途（`Pending`/`Unknown`）。
    bool HasUnprovenPipelineUses(const PipelineHandle handle) const;

    /**
     * 本通道内是否还有**任何**管线带着已证实的在飞用途。
     *
     * 为什么必须单独有这一问：`ReleasePipeline` 上的证据门只管「单条管线退休」。
     * 通道整体释放（`RenderPassManager::ReleaseRenderPass` / 管理器 `Release()`）
     * 会把内部管线一起销毁，那条路径绕过了逐管线的门 —— 在飞命令单元仍可能
     * 引用它们。所以整体释放之前必须用本函数问一次，问不过就如实阻塞。
     */
    bool HasAnyUnprovenPipelineUses() const;

    /// 声明该管线的全部用途都经过登记（覆盖完整）。在建管线处调用。
    bool DeclarePipelineFullUseCoverage(const PipelineHandle handle, const char *reason);

    /// 摘除该身份在用途索引里的登记/覆盖声明（载荷销毁后调用）。
    void ForgetPipelineUses(const PipelineHandle handle);

    /// 诊断用无租约解析；调用时通道必须存活，返回值不可跨越资源生命周期变化。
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
     * 非空管线必须有有效身份；空管线只与无效身份匹配。
     */
    bool IsPipelineCurrent(const PipelineHandle handle, const Pipeline *expected) const
    {
        if(!handle.IsValid())
            return expected==nullptr;
        auto borrow = ResourceBorrow<PipelineTag, Pipeline>::Borrow(
            const_cast<GenerationalSlotMap<PipelineTag, Pipeline> &>(pipeline_slots), handle);
        return borrow && borrow.Get()==expected;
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
                                       const ::hgl::mtl::MaterialPipelineConfig &config,
                                       bool keep_fragment_shader);

    Pipeline *CreatePipeline(const AnsiString &,
                             const ShaderStageCreateInfoList &,
                             VkPipelineLayout,
                             const ::hgl::mtl::MaterialPipelineConfig &config,
                             bool keep_fragment_shader = false);

private:
    /// GPU 在飞退役队列与环（rh7-graphics-retire）。声明序在 `pipeline_slots`
    /// 之后 ⇒ 析构时环先于槽表销毁；环析构只摘所有权登记，队列 fail-closed 保留
    /// 未证明完成的记录。域仍声明 `CpuOnly`（语义债：改 `DeviceBound` 需
    /// context_id/device_generation，属额外范围）；环以 `cpu_only=false` 装配，
    /// 故 `CpuOnly` 域不授予免票据捷径，`RetireCpuOnly` 首行即拒。
    DeferredRetirementQueue pipeline_retirement_;
    ResourceRetirementRing<PipelineTag, Pipeline> pipeline_retire_ring_;

    friend class ::hgl::scene::RenderPassManager;
    RenderPass(Device *,const AnsiString &name,VkRenderPass rp,const VkFormatList &cf,VkFormat df);

    /**
     * @brief 析构只对**登记了它的管理器**开放。
     *
     * 通道析构会连带拆掉 VkRenderPass、管线缓存与在飞退役环。业务层 `delete` 一个
     * 通道会绕过身份表（句柄仍可解析、借用计数失去意义），也会绕过「借用中推迟
     * 回收」的语义。释放入口只有 `RenderPassManager::ReleaseRenderPass(handle)`；
     * 获取通道的正当路径是 `BorrowRenderPass(handle)`。
     */
    virtual ~RenderPass();

public:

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

    Pipeline *CreatePipeline(ShaderProgram *,const ::hgl::mtl::MaterialPipelineConfig &config);

    /**
     * 预解析渲染状态重载：调用方已在材质/资产边界完成 NormalizeRecipe 并解析出
     * `ResolvedMaterialRenderState`。管线创建只消费该状态；Lines 双面规则与片元保留
     * 判据在此统一应用。
     *
     * EDS 1/2/3 下管线**不保存**渲染状态 ⇒ 解析出的 `MaterialPipelineConfig` 是调用方
     * 必须带走的那一份（绘制期用它下发动态状态）。给了 `out_config` 就回传，没给则丢弃
     * ——调用方若还要画这一批，就必须取。
     */
    Pipeline *CreatePipeline(ShaderProgram *,const ::hgl::mtl::ResolvedMaterialRenderState &state,
                             ::hgl::mtl::MaterialPipelineConfig *out_config = nullptr);

    /**
     * 从原始着色器阶段 + Pipeline Layout 创建管线（供 Compositor 系统使用）
     */
    Pipeline *CreatePipeline(const AnsiString &name,
                             const ShaderStageCreateInfoList &ssci,
                             VkPipelineLayout layout);
};//class RenderPass
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>

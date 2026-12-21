#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/scene/module/GraphModule.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/scene/vulkan/assets/RenderTargetAsset.h>
#include<hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene{

class RenderTargetObserver;
class TextureManager;
class RenderPassManager;
class GraphicsContext;


class RenderTargetManager;

/// 离屏目标身份表：载荷是目标对象本身，管理器是唯一物理所有者。
using RenderTargetSlotMap = GenerationalSlotMap<RenderTargetTag,::hgl::render::vulkan::IRenderTarget>;

/// 目标借用：借用期内即便显式 Destroy，也会被拒绝（不改变任何状态），
/// 因此借用方手里的载荷在整个租约期内恒有效。
using RenderTargetBorrow = ResourceBorrow<RenderTargetTag,::hgl::render::vulkan::IRenderTarget>;

/**
 * 渲染目标的**创建者托管权**（move-only）。
 *
 * 语义（rh6-target-steward）：
 * - 它只表达「这块目标是本调用方请求创建的」；**物理销毁权始终在
 *   `RenderTargetManager`**：析构只是提交一次 `Release` 意图，管理器的
 *   `Destroy()` 会在借用清零、设备静默可证之后才真正回收，失败则保留并可重试。
 * - 它不是「租约」：目标对象的有效期由管理器决定，不由本句柄决定。此前用
 *   `std::unique_ptr<IRenderTarget>` 承载，把「提交意图」写成了「独占所有权」，
 *   既违反禁用 STL 的约定，也让「谁真正销毁目标」这一问题出现两套答案。
 *
 * 需要**使用**目标（而不是创建它）时，一律走身份 + 借用：
 * `RenderTargetHandle` → `BorrowRenderTarget(handle)`，绝不跨帧持裸指针。
 */
class RenderTargetOwnership
{
private:

    RenderTargetManager *   manager = nullptr;
    ::hgl::render::vulkan::IRenderTarget *         target  = nullptr;

public:

    RenderTargetOwnership()=default;
    RenderTargetOwnership(RenderTargetManager *m,::hgl::render::vulkan::IRenderTarget *rt):manager(m),target(rt){}

    RenderTargetOwnership(const RenderTargetOwnership &)=delete;
    RenderTargetOwnership &operator=(const RenderTargetOwnership &)=delete;

    RenderTargetOwnership(RenderTargetOwnership &&other) noexcept
        : manager(other.manager),target(other.target)
    {
        other.manager=nullptr;
        other.target=nullptr;
    }

    RenderTargetOwnership &operator=(RenderTargetOwnership &&other) noexcept
    {
        if(this!=&other)
        {
            reset();

            manager=other.manager;
            target=other.target;

            other.manager=nullptr;
            other.target=nullptr;
        }

        return *this;
    }

    /// 提交释放意图（由管理器裁决回收时机；被拒绝时目标保持有效并计入残留）。
    ~RenderTargetOwnership(){ reset(); }

    void reset();

    ::hgl::render::vulkan::IRenderTarget * get()        const {return target;}
    ::hgl::render::vulkan::IRenderTarget * operator->() const {return target;}

    explicit operator bool()     const {return target!=nullptr;}
    bool     operator==(std::nullptr_t)const{return target==nullptr;}
    bool     operator!=(std::nullptr_t)const{return target!=nullptr;}
};


/**
 * 渲染目标管理器
 *
 * 职责：
 * - 唯一的离屏 RenderTarget 创建入口：`Create(const RenderTargetDesc &)`
 * - 持有并追踪所有由此创建的 RenderTarget（registry），提供统一回收与泄漏统计
 *
     * 所有权约定：
 * - 由本 Manager 创建的 RenderTarget 归 Manager 所有；创建方拿到的是
 *   `RenderTargetOwnership`（提交释放意图的凭证），**销毁权始终在管理器**。
 * - 需要使用的目标一律 `RenderTargetHandle` + `BorrowRenderTarget`，不跨帧持裸指针。
 */
GRAPH_MODULE_CLASS(RenderTargetManager)
{
    TextureManager *tex_manager;
    RenderPassManager *rp_manager;
    RenderTargetObserver *target_observer=nullptr;

public:

    /// RT 注册表条目。持有 RenderTargetDesc，以支持按 desc 重建（resize）
    struct RenderTargetEntry
    {
        AnsiString       name;
        ::hgl::render::vulkan::IRenderTarget    *rt=nullptr;
        RenderTargetHandle handle;                                        ///<代际身份（槽表载荷 = rt 本身）
        RenderTargetDesc desc;
        /// RT-1：已受理的退休请求。管理器对这一条负有**重试责任** —— 借用归零、
        /// 或拿到可判定凭据后必须由泵推进，调用方不再有第二次机会。
        bool             retire_requested = false;
    };

private:

    /// RT 登记表。`RenderTargetEntry` 持有 `AnsiString`/`RenderTargetDesc`（非平凡），
    /// 因此用 `ManagedArray`（拥有指针）而不是 `ValueArray`（要求平凡可拷贝）。
    ManagedArray<RenderTargetEntry> registry;

    /// 让 `for(RenderTargetEntry &entry : Entries())` 在拥有型容器上成立（值迭代）。
    /// 容器存的是 `RenderTargetEntry*`，直接范围 for 只能拿到指针，这里做一层薄视图。
    class EntryView
    {
        RenderTargetEntry **begin_p;
        RenderTargetEntry **end_p;

    public:

        EntryView(RenderTargetEntry **b,RenderTargetEntry **e):begin_p(b),end_p(e){}

        struct iterator
        {
            RenderTargetEntry **p;

            RenderTargetEntry &operator*()const{return **p;}
            iterator &operator++(){++p;return *this;}
            bool operator!=(const iterator &o)const{return p!=o.p;}
        };

        iterator begin()const{return iterator{begin_p};}
        iterator end()  const{return iterator{end_p};}
    };

    class ConstEntryView
    {
        RenderTargetEntry *const *begin_p;
        RenderTargetEntry *const *end_p;

    public:

        ConstEntryView(RenderTargetEntry *const *b,RenderTargetEntry *const *e):begin_p(b),end_p(e){}

        struct iterator
        {
            RenderTargetEntry *const *p;

            const RenderTargetEntry &operator*()const{return **p;}
            iterator &operator++(){++p;return *this;}
            bool operator!=(const iterator &o)const{return p!=o.p;}
        };

        iterator begin()const{return iterator{begin_p};}
        iterator end()  const{return iterator{end_p};}
    };

          EntryView Entries()      {return EntryView     (registry.DataBegin(),registry.DataEnd());}
    const ConstEntryView Entries()const{return ConstEntryView(registry.DataBegin(),registry.DataEnd());}

    /// 按目标指针取登记下标；不在册返回 -1。
    int  IndexOfTarget(const ::hgl::render::vulkan::IRenderTarget *rt)const
    {
        for(int i=0;i<registry.GetCount();++i)
            if(registry[i]&&registry[i]->rt==rt)
                return i;
        return -1;
    }

    /// 目标身份表：**唯一物理所有者**。载荷就是 `IRenderTarget*`，
    /// 槽位身份在创建时发放，`Destroy` 时先失效再物理回收。
    ///
    /// 为什么需要它：此前目标只有裸指针 + 独占 unique_ptr，消费方无法判定
    /// 「我手里的指针还指向同一个目标吗」，resize/重建后同址复用会静默画错。
    RenderTargetSlotMap target_slots;

    /// RT-2：GPU 在飞保活的延迟退休队列。销毁不再用同步 `WaitIdle` 打断整个设备，
    /// 而是「身份立即失效 + 凭据完成证明到位后回收」。owner 恒为本管理器。
    ::hgl::render::vulkan::DeferredRetirementQueue retired_targets_;

    /// 已受理但因「暂无可判定凭据」而等待的条目数（诊断与关闭报告用）。
    uint32_t retire_requested_count_ = 0;

    /// 统一物理回收：解绑并销毁附件纹理、摘除登记、销毁目标本身。
    /// 三条路径（立即 / 泵 / 关闭）共用这一处顺序。
    bool ReleaseTargetEntry(::hgl::render::vulkan::IRenderTarget *rt);

    /// 延迟队列的释放回调：`payload` 是 `IRenderTarget*`，`owner` 是本管理器。
    static void ReleaseTargetNow(void *owner, void *payload);

    /// 把 desc 解析为 FramebufferInfo：补齐设备默认格式。
    /// - has_color 为假 → 零颜色附件（depth-only），不补默认颜色格式
    /// - has_color 为真且 color_formats 为空 → 补一个设备默认 surface format
    /// - depth_format 未指定且 has_depth 为真 → 补设备默认深度格式
    /// Create() 与 RebuildOffscreenRT() 共用，避免解析规则在两处各写一份。
    bool ResolveFramebufferInfo(const RenderTargetDesc &desc,::hgl::render::vulkan::FramebufferInfo &fbi);

    /// 创建/重建纹理与 FBO 并写入 data。
    /// data 的 queue / cmd_buf / render_complete_semaphore 由调用方负责（重建时复用，
    /// 不重复创建，避免设备侧对象累积泄漏）。
    bool CreateAttachments(::hgl::render::vulkan::RenderTargetData *data,const AnsiString &name,const ::hgl::render::vulkan::FramebufferInfo *fbi);

    /// 按新尺寸重建指定 RT 的纹理与 FBO
    bool RebuildOffscreenRT(::hgl::render::vulkan::OffscreenRenderTarget *rt,const RenderTargetDesc &desc);

public:

    RenderTargetManager(GraphicsContext *gc,RenderTargetObserver *observer,TextureManager *tm,RenderPassManager *rpm);

    /// 析构时兜底回收（等价于 Release()，防止无人调用 Release 时泄漏）
    virtual ~RenderTargetManager();

public: //FrameBuffer相关

    ::hgl::render::vulkan::Framebuffer *CreateFBO(::hgl::render::vulkan::RenderPass *rp,::hgl::render::vulkan::ImageView **color_list,const uint image_count,::hgl::render::vulkan::ImageView *depth);
    ::hgl::render::vulkan::Framebuffer *CreateFBO(::hgl::render::vulkan::RenderPass *,::hgl::render::vulkan::ImageView *color,::hgl::render::vulkan::ImageView *depth);
    ::hgl::render::vulkan::Framebuffer *CreateFBO(::hgl::render::vulkan::RenderPass *,::hgl::render::vulkan::ImageView *);

public: // 创建

    /// [标准入口] 按描述子创建离屏渲染目标，返回创建者托管权
    /// @param desc 描述子；未指定的格式字段由本函数按设备默认值解析
    /// @return 成功返回非空句柄；失败返回空句柄（desc 非法、设备/管理器缺失、附件创建失败）
    RenderTargetOwnership Create(const RenderTargetDesc &desc);

    /**
     * [声明式入口] 按 RT 资产规约创建离屏渲染目标。
     *
     * 与 `Create(desc)` 的区别只有两点：
     * - 尺寸由 spec 按 `size_mode` 用当前窗口尺寸展开（支持千分比跟随窗口）
     * - 名字已是资产名 ⇒ 附件会自动绑定到 `rt:<name>:<attachment>` 纹理句柄
     *
     * 同名 RT 已存在时拒绝创建（名字是 `rt:` 的寻址键，重名会让寻址有歧义）。
     */
    RenderTargetOwnership CreateFromSpec(const RenderTargetAssetSpec &spec,
                                         uint32_t window_width,
                                         uint32_t window_height);

    /// 读 TOML 规约再 `CreateFromSpec`（便于外部调参而不改代码）
    RenderTargetOwnership CreateFromSpecFile(const OSString &filename,
                                             uint32_t window_width,
                                             uint32_t window_height);

    /// 内部实现：按已解析好的 FramebufferInfo 创建并登记
    /// @note 供 Create() 使用，新代码请用 Create()
    ::hgl::render::vulkan::OffscreenRenderTarget *CreateOffscreenRT(RenderTargetObserver *observer,
                                             const AnsiString &name,
                                             const ::hgl::render::vulkan::FramebufferInfo *fbi,
                                             const uint32_t slot_count=1,
                                             const bool register_debug_capture=true,
                                             const bool per_frame_attachments=false);

public: // 生命周期

    /// 按新尺寸重建指定 RT（纹理与 FBO 重建；queue/cmd_buf/semaphore 复用）
    ///
    /// @warning 重建后 Texture2D 指针会变化，持有旧指针者必须重新
    ///          GetColorTexture() / GetDepthTexture() 并重新绑定材质
    /// @return 成功返回 true；RT 未登记 / desc.resizable 为假 / 重建失败返回 false
    bool Resize(::hgl::render::vulkan::IRenderTarget *rt,const uint32_t width,const uint32_t height);

    /// 销毁并注销指定的 RenderTarget（幂等；未登记者返回 false）
    ///
    /// 语义（rh4-target-owner）：
    /// - **仍有借用未归还 ⇒ 整体拒绝，任何状态都不变**（身份仍有效、设备资源不动）。
    ///   借用方手里的载荷在整个租约期内恒有效，不需要靠 pin。
    /// - 无借用 ⇒ 先让身份失效（此后任何句柄解析失败），再静默设备并回收。
    /// - 失败（在飞无法静默）⇒ 返回 false，登记与身份保持不变，可重试。
    ///
    /// @param usage_token 可选：目标没有通过自身队列提交、而是被录制在其他目标的
    ///        命令缓冲里（例如 DebugViewPass 直接写入主交换链命令缓冲）时，由调用方
    ///        提供覆盖该次使用的真实提交凭据；为空或无效时退回目标自身的
    ///        GetLastQueueSubmission()。
    bool Destroy(::hgl::render::vulkan::IRenderTarget *rt, const ::hgl::render::vulkan::GpuSubmissionToken *usage_token = nullptr);

    /// 目标 → 身份；不在本管理器内返回无效句柄。
    RenderTargetHandle HandleOf(const ::hgl::render::vulkan::IRenderTarget *rt) const { return target_slots.FindHandle(rt); }

    /// 该目标是否有已受理、仍在等待（借用归零/凭据到位）的退休请求。
    bool IsRetirePending(const ::hgl::render::vulkan::IRenderTarget *rt) const
    {
        for (int i = 0; i < registry.GetCount(); ++i)
            if (registry[i] && registry[i]->rt == rt && registry[i]->retire_requested)
                return true;
        return false;
    }

    bool IsHandleAlive(const RenderTargetHandle handle) const { return target_slots.IsAlive(handle); }

    /// 诊断用无租约解析（计入 unleased_peek 统计）：不得跨帧持有返回值。
    ::hgl::render::vulkan::IRenderTarget *ResolveForDiagnostics(const RenderTargetHandle handle)
    {
        return handle.IsValid() ? target_slots.PeekForDiagnostics(handle) : nullptr;
    }

    /// 生产解析入口：拿到带租约的借用。借用期内 `Destroy` 一律被拒绝，载荷恒有效。
    RenderTargetBorrow BorrowRenderTarget(const RenderTargetHandle handle)
    {
        return RenderTargetBorrow::Borrow(target_slots, handle);
    }

    /// 取走「借用已全部归还」的推迟载荷并销毁（帧边界调用）。
    void DrainDeferredTargets();

    /**
     * RT-2 帧边界泵：推进已受理的退休请求。
     *
     * 顺序：① 已入队条目按完成证明回收（`oracle` 判 Complete）；② 仍等凭据的
     * `retire_requested` 条目重试「取目标最近一次提交凭据」；③ 设备级静默已证明时
     * 免凭据回收（唯一的免证明依据）。
     *
     * @return 本次物理回收的目标数。
     */
    int PumpRenderTargetRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);

    /// 延迟队列里等完成证明的目标数（诊断/验收用）。
    uint32 PendingRenderTargetRetirementCount() const
    {
        return static_cast<uint32_t>(retired_targets_.PendingCount());
    }

    /// 已受理退休、仍在等凭据/借用归零的目标数。
    uint32 RetireRequestedCount() const { return retire_requested_count_; }

    uint32 GetLiveIdentityCount() const
    {
        return static_cast<uint32>(target_slots.GetStats().live_count);
    }

    /// 当前仍存活（未销毁）的 RT 数量，用于泄漏追踪
    uint32_t GetAliveCount()const{return static_cast<uint32_t>(registry.GetCount());}

    /// 按名称查找已登记的 RT
    ::hgl::render::vulkan::IRenderTarget *Find(const AnsiString &name)const;

    /// 统一回收所有仍登记的 RT（由 GraphModuleManager 在销毁前调用）
    void Release() override;

    /// 窗口尺寸改变：重建所有声明了 follow_window 的 RT（见 OnResize 实现）
    void OnResize(const VkExtent2D &extent) override;
};//class RenderTargetManager

}//namespace hgl::scene

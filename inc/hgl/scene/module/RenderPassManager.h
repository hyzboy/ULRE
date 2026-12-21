#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/scene/module/GraphModule.h>
#include<hgl/core/GenerationalSlotMap.h>
#include<hgl/core/ResourceBorrow.h>
#include<hgl/core/ResourceDomain.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/type/ValueArray.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene{

/// 提交完成预言机（GPU 在飞退役的证明来源）。

using RenderPassSlotMap = GenerationalSlotMap<RenderPassTag,::hgl::render::vulkan::RenderPass>;

/// 通道借用：借用期间通道身份失效也不会物理销毁，载荷在最后一次归还时交出。
using RenderPassBorrow = ResourceBorrow<RenderPassTag,::hgl::render::vulkan::RenderPass>;

GRAPH_MODULE_CLASS(RenderPassManager)
{
private:

    /// 名称 → 身份。缓存命中的是**身份**而不是裸指针：通道被释放/重建后，
    /// 旧条目要么解析失败，要么指向新代际，不会静默命中同址新对象。
    UnorderedMap<AnsiString,RenderPassHandle> RenderPassIndex;

    /// 通道身份表（拥有载荷）。每个通道是独立代际；销毁/重建后旧句柄必然失效。
    RenderPassSlotMap render_pass_slots;

private:

    RenderPassManager(GraphicsContext *);
    ~RenderPassManager();

    friend class GraphModuleManager;

private:

    ::hgl::render::vulkan::RenderPass *    CreateRenderPass(   const AnsiString &name,
                                        const ValueArray<VkAttachmentDescription> &desc_list,
                                        const ValueArray<VkSubpassDescription> &subpass,
                                        const ValueArray<VkSubpassDependency> &dependency,
                                        const ::hgl::render::vulkan::RenderAttachmentInfo *);

    /// 从索引里摘掉指向该通道的条目（只摘名字，不碰槽位）。
    void EraseIndexByPayload(const ::hgl::render::vulkan::RenderPass *);

public:

    ::hgl::render::vulkan::RenderPass *    AcquireRenderPass(   const ::hgl::render::vulkan::RenderAttachmentInfo *,const uint subpass_count=2);
    ::hgl::render::vulkan::RenderPass *    AcquireDepthOnlyRenderPass(VkFormat depth_format);

public: // 身份与借用

    /// 通道 → 身份；不在本管理器内返回无效句柄。
    RenderPassHandle HandleOf(const ::hgl::render::vulkan::RenderPass *rp) const { return render_pass_slots.FindHandle(rp); }

    bool IsHandleAlive(const RenderPassHandle handle) const { return render_pass_slots.IsAlive(handle); }

    /// 诊断用无租约解析（计入 unleased_peek 统计）：不得跨帧持有返回值。
    ::hgl::render::vulkan::RenderPass *ResolveForDiagnostics(const RenderPassHandle handle)
    {
        return handle.IsValid() ? render_pass_slots.PeekForDiagnostics(handle) : nullptr;
    }

    /// 生产解析入口：拿到带租约的借用，借用期内物理回收被推迟。
    RenderPassBorrow BorrowRenderPass(const RenderPassHandle handle)
    {
        return RenderPassBorrow::Borrow(render_pass_slots, handle);
    }

    /// 关闭单条通道：身份立即失效；无借用则当场销毁载荷，有借用则推迟到归还。
    /// @return true = 已受理（含推迟）；false = 句柄无效/槽位不可关闭
    bool ReleaseRenderPass(const RenderPassHandle handle);

    /// 取走「借用已全部归还」的推迟载荷并销毁（帧边界调用）。
    void DrainDeferredDestroy();

    /// 逐通道收割「借用已归还」的推迟管线（rh7-pass-retire）。
    ///
    /// 管理器只拥有通道、不拥有通道内的管线，因此帧边界的管理器级收割无法覆盖
    /// `RenderPass::pending_released`。不接这条线时，`ReleasePipeline` 的
    /// `DeferredUses` 载荷会一直活到通道整体析构；若那时仍有借用，则按 fail-closed
    /// 泄漏而不是 UAF。本入口在**同一帧边界**补上通道级收割。
    void DrainDeferredPipelines();

    /// 逐通道泵一次 GPU 在飞管线退役（只销毁被 `oracle` 证明完成的记录）。
    /// 返回本次释放条数。无 oracle / Pending / Unknown 一律保留。
    int PumpPipelineRetirements(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);

    /// 全部通道的待证明退役记录总数（通道销毁前应泵至 0，否则 fail-closed 泄漏）。
    uint32 PendingPipelineRetirementCount();

    RenderPassSlotMap::CloseResult CloseAll(const ResourceDependencyGraph *graph = nullptr,
                                           RenderPassSlotMap::CloseBlockers *out_blockers = nullptr)
    {
        return render_pass_slots.TryClose(graph, out_blockers);
    }

    RenderPassSlotMap::CloseBlockers PeekCloseBlockers(const ResourceDependencyGraph *graph = nullptr) const
    {
        return render_pass_slots.PeekCloseBlockers(graph);
    }

    uint32 GetLiveCount() const { return static_cast<uint32>(render_pass_slots.GetStats().live_count); }

    uint32 GetBorrowedCount() const { return render_pass_slots.BorrowedSlotCount(); }

public: // Override Release from GraphModule - cleanup all resources

    void Release() override;
};//class RenderPassManager

}//namespace hgl::scene

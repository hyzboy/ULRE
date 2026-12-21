#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/scene/module/GraphModule.h>
#include <hgl/render/vulkan/VKSampler.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/type/ValueArray.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene{

/// 采样器身份表（c22-sampler）。设备/上下文重建后旧句柄必然失效，不会在同址新表里静默命中。
using SamplerSlotMap = GenerationalSlotMap<SamplerTag,::hgl::render::vulkan::Sampler>;

/// 采样器借用：借用期内即使身份被释放，载荷也只在最后一次归还时销毁。
using SamplerBorrow = ResourceBorrow<SamplerTag,::hgl::render::vulkan::Sampler>;

/**
 * 采样器管理器。
 *
 * 迁移要点（c22-sampler）：
 *  - 身份：旧实现只有 `AutoIdObjectManager<SamplerID,Sampler>`（无代际、无句柄），
 *    采样器被交还后仍可能被 `Get(id)` 重新解析出一个「已交还」的实例。现改为
 *    `SamplerSlotMap`：代际化句柄，释放即失效，不存在复活窗口。
 *  - 借用：旧实现的「引用计数」只表达「还有几个引用」，并不参与物理回收时序。
 *    现由 `SamplerBorrow` 表达：借用期内推迟物理销毁，最后一个归还者负责交出载荷。
 *  - 追踪：`TrackObject` 下沉到 `Device::CreateSampler` 单点。旧位置在管理器
 *    里事后补登名字，绕过管理器创建的采样器对泄漏台账完全不可见。
 */
GRAPH_MODULE_CLASS(SamplerManager)
{
private:
    SamplerSlotMap sampler_slots;

    SamplerManager(GraphicsContext *);
    ~SamplerManager() override;

    friend class GraphModuleManager;

public:
    /**
     * 创建并登记一个采样器。
     *
     * `sci` 为 nullptr 时由设备侧使用默认预设：本层不注入任何默认值，
     * 保证「预设行为不变」（调用方给什么就用什么）。
     *
     * 登记失败会回滚（销毁已创建的采样器），绝不返回无人持有的实例。
     */
    ::hgl::render::vulkan::Sampler *CreateSampler(VkSamplerCreateInfo *sci = nullptr);

public: // 身份与借用

    /// 采样器 → 身份；不在本管理器内返回无效句柄。
    SamplerHandle HandleOf(const ::hgl::render::vulkan::Sampler *s) const
    {
        return s ? sampler_slots.FindHandle(s) : SamplerHandle();
    }

    bool IsHandleAlive(const SamplerHandle handle) const { return sampler_slots.IsAlive(handle); }

    /// 诊断用无租约解析：不得跨帧持有返回值。
    ::hgl::render::vulkan::Sampler *PeekForDiagnostics(const SamplerHandle handle)
    {
        return handle.IsValid() ? sampler_slots.PeekForDiagnostics(handle) : nullptr;
    }

    /// 生产解析入口：借用期内物理回收被推迟。
    SamplerBorrow BorrowSampler(const SamplerHandle handle)
    {
        return SamplerBorrow::Borrow(sampler_slots, handle);
    }

private:

    /**
     * 归还一次引用：身份立即失效；无借用则当场销毁载荷，有借用则推迟到归还。
     *
     * 与旧行的差异：旧实现只减引用计数、归零才删除，期间 `Get(id)` 仍能解析出
     * 一个「已交还」的实例（已交还被复活）。现在交还即失效。
     *
     * @return true = 已受理（含推迟）；false = 该采样器不在本管理器内。
     * @note 私有：生产路径里采样器与设备同生命周期，整体由 `Release()` 仲裁；
     *       逐条归还只服务于本管理器自己的关闭/失败回滚。业务层要「不再用某个
     *       采样器」只需停止通过句柄借用，没有独立释放入口。
     */
    bool Release(::hgl::render::vulkan::Sampler *s);

public:

    /// 取走「借用已全部归还」的推迟载荷并销毁（帧边界调用）。
    void DrainDeferredDestroy();

    uint32 GetLiveCount() const { return static_cast<uint32>(sampler_slots.GetStats().live_count); }
    uint32 GetBorrowedCount() const { return sampler_slots.BorrowedSlotCount(); }
    uint32 GetPendingReleaseCount() const { return sampler_slots.PendingReleaseCount(); }

    /// 关闭全部身份，把无借用载荷交回调用方（由本管理器统一销毁）。
    SamplerSlotMap::CloseResult CloseAll(SamplerSlotMap::CloseBlockers *out_blockers = nullptr);

    void Release() override;
};

}//namespace hgl::scene

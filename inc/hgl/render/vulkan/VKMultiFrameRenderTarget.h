#pragma once

#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKFrameSubmission.h>
#include<hgl/type/ValueArray.h>
#include<hgl/log/Log.h>

namespace hgl::render::vulkan{

/**
 * MultiFrameRenderTarget —— RT 私有的在途帧与提交事务管理基类。
 *
 * 职责：
 *  - 维护本 RT 的在途提交槽数量与当前槽游标；
 *  - 为每个槽持有独立的 FrameSubmission，推进录制/提交/完成/丢弃状态；
 *  - 在复用、排空和销毁时通过真实完成证据收敛资源引用与命令用途。
 *
 * 本类不理解交换链 acquire/present，也不决定附件如何分配或命令缓冲归谁所有：
 *  - GetFrameQueue() 给出某提交槽使用的队列（完成证据的查询对象）；
 *  - 派生类负责实际的附件、命令缓冲、信号量与 WSI/离屏专属生命周期；
 *  - 事务中的附件引用由派生类通过 AcquireFrameResources() 登记，用途类型
 *    由派生类按附件语义给出。
 *
 * 槽号只表示本 RT 的私有在途提交上下文，不是全局 GPU 数据索引，也不是附件索引。
 * 交换链的 current_slot（提交槽）与 acquired_image（附件/image）可以独立推进。
 */
class MultiFrameRenderTarget : public IRenderTarget
{
protected:

    /// 本 RT 的在途提交槽数（派生类构造时确定）
    uint32_t            slot_count      = 0;
    /// 当前提交槽游标
    uint32_t            current_slot    = 0;

    /* ── 帧提交事务（与 RenderTargetData 共用同一套 FrameSubmission 账本）──
     * 每个在途提交槽一个事务；事务状态推进、引用退休、丢弃确认和审计计数
     * 由本基类统一处理。派生类只提供队列与附件语义。
     */
    FrameSubmission *txs               = nullptr;
    uint32_t         tx_slot_cap       = 0;
    uint32_t         tx_frame_refs     = 0;
    uint64_t         tx_frame_serial   = 0;
    uint64_t         tx_owner_id       = 0;
    uint32_t         tx_owner_gen      = 0;

    MultiFrameRenderTarget(Device *dev, const VkExtent2D &ext, uint32_t frames);
    ~MultiFrameRenderTarget() override;

    /// 某提交槽的队列（用于查询/证明该槽提交完成；派生类必须实现）
    virtual Queue *GetFrameQueue(const uint32_t frame) const =0;

    /// 事务日志/错误前缀，派生类可覆写
    virtual const char *GetTxLogTag() const { return "MultiFrameRT"; }

    /// TxConvergeForReuse 证明已提交槽完成后的命令用途收敛钩子。
    /// 返回 false 表示用途账未收敛，复用必须硬阻塞。
    virtual bool TxConvergeUseSetForReuse(const uint32_t /*slot*/,
                                          const uint64_t /*queue_id*/,
                                          const hgl::ValueArray<DependencySnapshot> & /*deps*/,
                                          const char * /*why*/)
    {
        return true;
    }

    /// TxRetireAll（设备静默/关闭）后的命令用途收敛钩子；默认无需额外动作。
    virtual bool TxConvergeUseSetForRetireAll(const uint32_t /*slot*/,
                                              const uint64_t /*queue_id*/,
                                              const hgl::ValueArray<DependencySnapshot> & /*deps*/,
                                              const char * /*why*/)
    {
        return true;
    }

public:

    /// 本 RT 的在途提交帧数与当前提交槽（仅 RT 私有语义，不是全局数据槽）
    uint32_t GetInFlightFrameCount() const { return slot_count; }
    uint32_t GetCurrentInFlightFrame() const { return current_slot; }

    /// 当前槽正在使用的事务（未建立时 nullptr）；只读审计/调试用途
    FrameSubmission *GetTx() { return (txs && current_slot<tx_slot_cap) ? &txs[current_slot] : nullptr; }
    const FrameSubmission *GetTx() const { return (txs && current_slot<tx_slot_cap) ? &txs[current_slot] : nullptr; }

    FrameSubmission *GetTxAt(const uint32_t slot) { return (txs && slot<tx_slot_cap) ? &txs[slot] : nullptr; }
    const FrameSubmission *GetTxAt(const uint32_t slot) const { return (txs && slot<tx_slot_cap) ? &txs[slot] : nullptr; }

protected:

    // ── 事务生命周期（派生类在 BeginRender / Submit / Wait / Clear 路径调用）──

    CommandOwner TxOwner();

    /// 按当前 slot_count 建立/重建事务数组（幂等）
    bool TxEnsure();

    /// 槽复用前收敛：已提交按完成证明退休引用；未提交走丢弃协议
    bool TxConvergeForReuse(uint32_t slot);

    /// 用“本槽队列的 last-submit fence 已等待”证明提交完成并退休引用
    bool TxProveSubmitted(uint32_t slot, const char *why);

    /// 把 tx 中仍活跃的引用走完退休门并确认释放
    bool TxRetireActiveRefs(FrameSubmission &tx, const char *why);

    /// 为新提交开事务并登记附件资源引用
    /// @param keys/usages 以 count 为准，键无效的条目会被跳过（与逐附件登记同口径）
    void TxOpenFrame(uint32_t slot, const char *label,
                     const ResourceIdentity *keys, const ResourceUsage *usages, uint32_t count);

    /// 命令重置成功后确认上一轮丢弃（vkBeginCommandBuffer 成功是证据）
    void TxConfirmPendingDiscard(uint32_t slot);

    /// EndRender 结果：成功进入 Recorded；失败请求丢弃
    void TxMarkEnd(uint32_t slot, bool ended, const char *why);

    /// 全槽排空后顺手退休所有已提交槽
    void TxRetireSubmittedSlots(const char *why);

    /// 设备静默/全槽排空后收敛全部槽（销毁路径）
    void TxRetireAll(const char *why);

    /// 销毁事务数组（仅在关闭/析构已收敛后）
    void TxDestroy();

    friend class ::hgl::scene::SwapchainModule;
};

}//namespace hgl::render::vulkan

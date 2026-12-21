#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/scene/module/GraphModule.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/type/ObjectManager.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/scene/geo/GeometryBufferPool.h>

namespace hgl::scene{

class Geometry;

GRAPH_MODULE_CLASS(GeometryManager)
{
private:

    ManagedArray<GeometryBufferPool> geometry_buffer_pools;

    /// L3-3c：关闭被推迟（设备静默未证明）⇒ 几何与共享池**都**保留，等待重试。
    bool     release_deferred_ = false;
    uint32_t retained_pools_   = 0;

    /// L3-3b：退休时钟（渲染目标队列，非拥有）。绑定后所有池按其水位线回收子范围。
    ::hgl::render::vulkan::Queue *retire_clock_queue_ = nullptr;

    GeometryManager(GraphicsContext *);
    virtual ~GeometryManager();

    friend class GraphModuleManager;

public:

    /**
     * @brief 借用本模块持有的共享顶点池。
     *
     * 所有权归 `GeometryManager::geometry_buffer_pools`，寿命到图形关闭：关闭序列先清几何资产
     * （`GraphicsContext::Close`），再由本模块 `Release()` 统一销毁池。调用方只持有借用指针：
     *
     * - 不得 `delete` / `SAFE_CLEAR`，也不得放进 `AutoDelete`（自动析构不算经过统一退休）；
     * - 先在池里建几何，再把几何所有权交给 `GeometryAssetRegistry`（`GetOrLoad*` /
     *   `RegisterOwnedAsset`），否则池销毁时几何仍持有池区间；
     * - `Init()` 失败时由调用方按普通失败返回，池本身仍由本模块回收。
     *
     * 关闭期若设备静默未证明，`Release()` 会 fail-closed 保留池并记账，这是预期行为。
     */
    GeometryBufferPool *CreateGeometryBufferPool(const GeometryVertexFormat &);

    /**
     * L3-3b：把所有共享顶点池里「已获完成证明」的待退休子范围交回 allocator。
     *
     * 顶点/索引子范围在几何销毁时不立即复用：新几何写入同一段空间会覆盖仍被在飞
     * 命令读取的顶点。调用方必须传入**设备侧已证明完成的水位线**（提交序号）；
     * 没有可用证据时不要调用（宁可保留，不可误放）。
     *
     * @return 本次真正归还到 allocator 的子范围数量
     */
    uint32_t CollectRetiredRanges(uint64_t proven_epoch);

    /**
     * L3-3b：绑定退休时钟（与纹理/几何资产注册表同一个渲染目标队列）。
     *
     * 绑定对所有**现有**池立即生效，并在 `CreateGeometryBufferPool` 时传给新池。
     * 未绑定时子范围仍立刻归还（无证据来源）。
     */
    void SetRetireClockQueue(::hgl::render::vulkan::Queue *queue);

    ::hgl::render::vulkan::Queue *GetRetireClockQueue() const { return retire_clock_queue_; }

    /// L3-3b：按当前已证明水位线收一次挂起子范围（未绑定时钟时不做任何事）。
    void PumpRetiredRanges();

    /**
     * L3-3c：上一次 `Release()` 是否因「设备静默未证明」而被推迟。
     *
     * 为 true 时几何与共享顶点池**都还活着**（没有任何部分拆除），宿主必须在
     * 静默证明成立后再次调用 `Release()`（关闭流程的可重试阶段负责这一重试）。
     */
    bool IsReleaseDeferred() const { return release_deferred_; }

    /// 被推迟时仍持有的共享顶点池数量（诊断用；未推迟时为 0）。
    uint32_t RetainedPoolCount() const { return retained_pools_; }

    /**
     * 被销毁时仍处于「已推迟、等宿主重试」状态的实例数（诊断/测试）。
     *
     * 非零意味着关闭流程没有在可证明静默（或设备丢失）的点上调用过 `Release()`：
     * 池随管理器析构被拆掉，而推迟状态从未被兑现。此时池里的 IBO/VertexAttribBuffer 借用会被
     * 交还给**同一次模块销毁中的** `BufferManager` —— 它更早被删除，寿命不再成立。
     */
    static uint32_t GetDeferredDestroyedCount();

    void Release() override;
};//class GeometryManager

}//namespace hgl::scene

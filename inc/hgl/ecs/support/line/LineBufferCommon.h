#pragma once

/**
 * LineBufferCommon.h —— Line（宽线）与 SimpleLine（原生 1px）两套线缓冲管线**真正同构**的底层。
 *
 * 只收拢与「顶点流数量」无关的部分：
 *   · 扩容目标容量的算术（granule 取整 + 至少翻倍 + 上限夹取）；
 *   · 扩容失败的同容量退避策略；
 *   · 候选资源（Geometry / GeometryDataBuffer / GeometryDrawRange）的先建后换；
 *   · 多流游标锁步回退。
 *
 * 明确**不**收拢：顶点 ABI（Line 额外一条 Size 宽度流）、着色器领域
 * （`VertexPalette` / `VertexPaletteLines`）、渲染拓扑、Pass 注册与 `Draw` 入口。
 * 两条管线可同时启用，各自的 `LineBuffer` 类型与 `AddSegment` 语义保持独立。
 */

#include <hgl/type/String.h>
#include <hgl/vk/ResourceIdentity.h>
#include <cstdint>

namespace hgl
{
    namespace graph
    {
        class VulkanDevice;
        class BufferManager;
        class Geometry;
        class RenderCmdBuffer;
        class GeometryVertexFormat;
        struct GeometryDataBuffer;
        struct GeometryDrawRange;
    }
}

namespace hgl::ecs::detail
{
    /// 线段缓冲容量上限：`CreateVAB` 内部以 uint32_t 计算 stride * vertex_count。
    inline constexpr uint64_t kLineBufferMaxCapacity = 0xFFFFFFFFu / (2u * 3u * sizeof(float));

    /**
     * @brief 计算扩容目标容量：granule 向上取整，且至少为当前容量的两倍。
     * @param needed            本帧需要的线段数
     * @param granule           容量粒度（两条管线的 LINES_GRANULE）
     * @param current_capacity  当前已分配容量（0 表示尚未分配）
     * @param out_capacity      目标容量（行数）
     * @return false 表示超过 kLineBufferMaxCapacity，调用方应记录错误并放弃扩容
     */
    bool ComputeLineBufferTargetCapacity(uint64_t needed,
                                         uint32_t granule,
                                         uint32_t current_capacity,
                                         uint32_t &out_capacity);

    /**
     * @brief 扩容失败退避：同一目标容量重复失败时按 1 → 2 → 4 … 递增等待，上限 60 帧。
     */
    struct LineBufferBackoff
    {
        uint32_t failed_capacity    = 0;
        uint32_t retry_delay_frames = 0;
        uint32_t last_failure_frame = 0;

        void Reset();

        /// 同目标容量且仍在等待窗口内 ⇒ 本帧放弃重试
        bool ShouldSkip(uint32_t target_capacity, uint32_t frame_serial) const;

        /// 记录一次失败并推进退避窗口
        void RecordFailure(uint32_t target_capacity, uint32_t frame_serial);
    };

    /**
     * @brief 多流游标锁步回退：任一 `Seek` 失败 ⇒ 返回 false。
     * 全部视图都会被尝试（与逐项 `&` 求值等价），不会因前一个失败而跳过后面的流。
     */
    template<typename... Views>
    inline bool SeekAllViews(uint32_t cursor, Views &... views)
    {
        bool ok = true;
        ((ok = views.Seek(cursor) && ok), ...);
        return ok;
    }

    /**
     * @brief 扩容候补资源：先全部建好再一次性替换。
     * 任一环节失败时整体丢弃，绝不触碰在用缓冲。
     *
     * 替换语义（L3-2b）：
     *   · 旧缓冲的退休以**设备级静默**为前提：调用方在 `Install` 之前必须确认旧
     *     geometry 的 VAB 已不被 GPU 读取（`VulkanDevice::WaitIdleResult()` 成功，
     *     或设备已丢失——丢失后 GPU 停止访问内存，退休安全）。
     *   · 未静默且未丢失 ⇒ 丢弃候选、保留旧缓冲、按 `LineBufferBackoff` 退避，
     *     下一帧可重试；不得静默放行，也不得半换。
     *   · 该静默点是**设备级**而非 slot 级：槽位复用仍依赖渲染目标自身的等待，
     *     不能用这里的 wait 当作槽位已完成证明。
     */
    struct LineBufferCandidate
    {
        graph::Geometry           *geometry    = nullptr;
        graph::GeometryDataBuffer *data_buffer = nullptr;
        graph::GeometryDrawRange  *draw_range  = nullptr;

        /// 按 `capacity_lines` 行（= `capacity_lines * 2` 顶点）建立候补三元组
        /// @param log_tag 失败日志前缀（`"[LineRenderPipeline]"` / `"[SimpleLineRenderPipeline]"`）
        ///
        /// @param bm 非空时经 `BufferManager` 托管创建（VAB/IBO 有本体身份，可登记用途
        ///        与持有份额）；为空则退回 device 直连路径（无托管身份、不可声明覆盖）。
        bool Create(graph::VulkanDevice *dev,
                    graph::BufferManager *bm,
                    const graph::GeometryVertexFormat &format,
                    const AnsiString &name,
                    uint32_t capacity_lines,
                    const char *log_tag);

        void Discard();

        /// 把候补移交给调用方（候补自身置空）。旧资源的退休由调用方在此之前完成。
        void Install(graph::Geometry *&out_geometry,
                     graph::GeometryDataBuffer *&out_data_buffer,
                     graph::GeometryDrawRange *&out_draw_range);
    };

    /**
     * @brief 在发绘制命令前登记该几何全部 VAB 的 Read 用途。
     *
     * 线条把顶点缓冲的设备地址写进行参数，GPU 按 BDA 直接寻址；因此这些缓冲必须在
     * 命令单元里有可查的用途，退休侧才不会在命令仍可能被读取时回收。
     *
     * @return false 表示**已托管**的某个 VAB 登记被拒 —— 调用方必须放弃本次绘制，
     *         绝不发出依赖该用途的命令。有 VAB 却拿不到本体身份同样视为失败：
     *         「查不到身份」不等于「不需要用途证据」，静默跳过会让该流在退休侧不可见
     *         （L3-2a）。
     */
    bool RecordGeometryReadUses(graph::RenderCmdBuffer *cmd, const graph::Geometry *geometry);

    /**
     * @brief 在发绘制命令前登记一个自有 DeviceBuffer 的 Read 用途。
     *
     * 线条把 per-draw 参数表的设备地址写进 push constant（BDA），shader 会直接读取
     * 该缓冲；它不在几何 VAB 里，`RecordGeometryReadUses` 覆盖不到（L3-2a）。
     *
     * @param identity 缓冲的本体身份（`DeviceBuffer::GetResourceIdentity()`）
     * @param what     诊断标签（`"Line:mesh_draw_params"` 等）
     * @return false 表示身份不可用或登记被拒 —— 调用方必须放弃本次绘制。
     */
    bool RecordBufferReadUse(graph::RenderCmdBuffer *cmd,
                             const graph::ResourceIdentity &identity,
                             const char *what);
}//namespace hgl::ecs::detail

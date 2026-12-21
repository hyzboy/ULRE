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
#include <hgl/render/vulkan/ResourceIdentity.h>
#include <cstdint>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class BufferManager;
    class Geometry;
    class GeometryVertexFormat;
    struct GeometryDataBuffer;
    struct GeometryDrawRange;
}

namespace hgl
{
}

namespace hgl::ecs::detail
{
    /// 线段缓冲容量上限：`CreateVertexAttribBuffer` 内部以 uint32_t 计算 stride * vertex_count。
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
     * 替换语义（L3-2b → L3-line-watermark）：
     *   · 旧三元组的退休**不再要求设备级静默**：扩容路径已强制要求 `BufferManager`
     *     （见 `EnsureCapacity` 的拒绝分支），因此有资格做有界退休 —— 调用方把旧
     *     `Geometry/DataBuffer/DrawRange` 连同 `ready_epoch` 挂进
     *     `detail::RetiredLineBuffer` 表，由 `FlushRetiredLineBuffers` 在
     *     「已证明完成」水位越过阈值后释放（`LineBufferRetireEpoch` 换算）。
     *   · 关闭/丢设备时 `proof_all = true` 一次性排空（那次排空的依据就是静默已证明
     *     或设备已丢失，与接线前同一证据）。
     *   · 该判据只回答「GPU 是否已不再读这段内存」，**不**承担槽位复用证明 ——
     *     槽位复用仍依赖渲染目标自身的等待。
     */
    struct LineBufferCandidate
    {
        scene::Geometry           *geometry    = nullptr;
        scene::GeometryDataBuffer *data_buffer = nullptr;
        scene::GeometryDrawRange  *draw_range  = nullptr;

        /// 按 `capacity_lines` 行（= `capacity_lines * 2` 顶点）建立候补三元组
        /// @param log_tag 失败日志前缀（`"[LineRenderPipeline]"` / `"[SimpleLineRenderPipeline]"`）
        ///
        /// @param bm 非空时经 `BufferManager` 托管创建（VertexAttribBuffer/IBO 有本体身份，可登记用途
        ///        与持有份额）；为空则退回 device 直连路径（无托管身份、不可声明覆盖）。
        bool Create(::hgl::render::vulkan::Device *dev,
                    scene::BufferManager *bm,
                    const scene::GeometryVertexFormat &format,
                    const AnsiString &name,
                    uint32_t capacity_lines,
                    const char *log_tag);

        void Discard();

        /// 把候补移交给调用方（候补自身置空）。旧资源的退休由调用方在此之前完成。
        void Install(scene::Geometry *&out_geometry,
                     scene::GeometryDataBuffer *&out_data_buffer,
                     scene::GeometryDrawRange *&out_draw_range);
    };

    /**
     * @brief 在发绘制命令前登记该几何全部 VertexAttribBuffer 的 Read 用途。
     *
     * 线条把顶点缓冲的设备地址写进行参数，GPU 按 BDA 直接寻址；因此这些缓冲必须在
     * 命令单元里有可查的用途，退休侧才不会在命令仍可能被读取时回收。
     *
     * @return false 表示**已托管**的某个 VertexAttribBuffer 登记被拒 —— 调用方必须放弃本次绘制，
     *         绝不发出依赖该用途的命令。有 VertexAttribBuffer 却拿不到本体身份同样视为失败：
     *         「查不到身份」不等于「不需要用途证据」，静默跳过会让该流在退休侧不可见
     *         （L3-2a）。
     */
    /**
     * @brief 线段缓冲替换退休阈值（L3-line-watermark）：成功提交序号 + 余量。
     *
     * 口径与 `MaterialDataRowRetireEpoch` / `MaterialTextureConfigurationRetireEpoch`
     * 逐字相同：`submit_serial == 0`（无凭据）⇒ `UINT64_MAX`（永久挂起，fail-closed）；
     * 否则 `submit_serial + 3`。回收只由「已证明完成」水位线放行，绝不用帧计数。
     *
     * 余量 > 0 是给「提交后隔帧才被引用」的窗口留保险，不是靠帧数猜静默。
     */
    inline constexpr uint64_t kLineBufferRetireEpochDelay = 3ull;

    inline uint64_t LineBufferRetireEpoch(const uint64_t submit_serial)
    {
        return (submit_serial > 0ull)
            ? (submit_serial + kLineBufferRetireEpochDelay)
            : UINT64_MAX;
    }

    /**
     * @brief 被替换下来的旧线段缓冲三元组 + 它的有界退休阈值。
     *
     * 为什么需要它（L3-line-watermark）：扩容替换旧缓冲原本要求
     * `::hgl::render::vulkan::Device::WaitIdleResult()` 成功才允许销毁 —— 那是**设备级**停顿，
     * 每涨一次容量就卡一次全设备。但扩容路径已经强制要求 `BufferManager`
     * （device 直连几何在 `EnsureCapacity` 里被拒绝），因此有资格做**有界退休**：
     * 旧三元组保持存活，等「已证明完成」水位越过阈值再释放。
     *
     * 判据只回答「GPU 是否已不再读这段内存」，不承担槽位复用证明
     * （见 `LineBufferCandidate` 的说明）。
     */
    struct RetiredLineBuffer
    {
        scene::Geometry           *geometry    = nullptr;
        scene::GeometryDataBuffer *data_buffer = nullptr;
        scene::GeometryDrawRange  *draw_range  = nullptr;

        /// 最早可销毁的「已成功提交」计数（R3-G 口径）。
        /// `UINT64_MAX` = 无凭据 ⇒ 永久挂起，只在静默已证明/设备丢失时释放。
        uint64_t ready_epoch = UINT64_MAX;
    };

    /**
     * @brief 按「已证明完成」水位线放行被替换下来的旧线段缓冲。
     *
     * @param retired          待退休表（就地压缩，保序）
     * @param proven_completed 已证明完成水位线（`GetProvenCompletedSerial`）；0 = 无凭据
     * @param proof_all        device 已静默或已丢失 ⇒ 全部放行（关闭期/丢设备路径）
     * @return 本次真正销毁的条数
     *
     * `proven_completed == 0` 且 `proof_all == false` 时一条都不放行（fail-closed：
     * 宁可留着，也不释放仍可能被读取的内存）。
     */
    int FlushRetiredLineBuffers(ValueArray<RetiredLineBuffer> &retired,
                                uint64_t proven_completed,
                                bool proof_all);

    bool RecordGeometryReadUses(::hgl::render::vulkan::RenderCmdBuffer *cmd, const scene::Geometry *geometry);

    /**
     * @brief 在发绘制命令前登记一个自有 ::hgl::render::vulkan::Buffer 的 Read 用途。
     *
     * 线条把 per-draw 参数表的设备地址写进 push constant（BDA），shader 会直接读取
     * 该缓冲；它不在几何 VertexAttribBuffer 里，`RecordGeometryReadUses` 覆盖不到（L3-2a）。
     *
     * @param identity 缓冲的本体身份（`::hgl::render::vulkan::Buffer::GetResourceIdentity()`）
     * @param what     诊断标签（`"Line:mesh_draw_params"` 等）
     * @return false 表示身份不可用或登记被拒 —— 调用方必须放弃本次绘制。
     */
    bool RecordBufferReadUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                             const ::hgl::render::vulkan::ResourceIdentity &identity,
                             const char *what);
}//namespace hgl::ecs::detail

#pragma once
#include <hgl/ecs/render/SystemPhases.h>

#include<cstdint>
#include<vector>

#include<hgl/common/BuildFeatures.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/time/Time.h>
#include<hgl/type/String.h>
#include<hgl/type/UnorderedMap.h>

namespace hgl::ecs
{
    /**
     * 主帧 CPU 剖析槽。
     *
     * 与 `PhaseProbeSystem` 式「注册一个系统到某 phase」的探针不同：那些探针只能观测
     * **同 phase 内已注册系统之后**的时点，因此 `phase_n → phase_n+1` 的差值实际覆盖的
     * 是「phase_n 剩余系统 + phase_n+1 全部内容」，把阶段名当归属会系统性错配。
     *
     * 本文件的槽一律由引擎在**真实调用边界**（`BeginManagedRenderFrame` /
     * `PrepareRenderPassSetup` / `ExecutePhaseGraph` / `EndManagedRenderFrame` /
     * 收集与合批函数内部）累加 ⇒ 各槽互不重叠，可直接相加与总帧时间对比。
     *
     * 口径：全部是 **CPU 墙钟**。`AcquireSwapchain` / `FrameSync` / `SubmitPresent`
     * 里含 CPU 等待 GPU 的时间（那是「本帧被 GPU 卡住多久」，不是「GPU 执行了多久」）。
     * 没有任何一处是 GPU 时间戳，不得当作 GPU 耗时。
     */
    enum class FrameProfileSlot : uint32_t
    {
        // ── 主帧装配（ContextRender.cpp / PhaseGraph.cpp，真实调用边界）──────
        ScenePrePass = 0,   ///< ExecuteScenePrePassWorkflow（主光 CSM 阴影全流程）
        AcquireSwapchain,   ///< AcquireSwapchainImage（含 WSI 取图等待）
        PreBeginFrame,      ///< RenderPreBeginFrame + viewport 同步 + 纹理上传队列
        RenderCoreBegin,    ///< render_core->BeginFrame()
        TransformSubmit,    ///< TransformSystem::SubmitTransformUpdates()
        CameraPublish,      ///< CameraSystem::PublishCameraRows()
        CollectPhase,       ///< RunRenderPhaseUpdates(RenderCollect) 全段
        SyncWorldAddresses, ///< SyncWorldAddresses()
        BatchPhase,         ///< RunRenderPhaseUpdates(RenderBatch) 全段
        BufferCommit,       ///< RenderBufferCommit()
        BufferUpload,       ///< RenderBufferUpload()
        FrameSync,          ///< RenderFrameSync()（含 GPU 剔除派发与 BeginPass）
        BeginRenderPass,    ///< render_core->BeginRenderPass()
        DrawRecord,         ///< ExecutePhaseGraph()（绘制命令录制）
        EndFrame,           ///< render_core->EndFrame()
        SubmitPresent,      ///< SubmitFrameToRenderTarget()（vkQueueSubmit + 呈现）

        // ── 收集系统内部（RenderCollectSystem::Update）───────────────
        CollectPreScan,     ///< 材质/管线预扫循环（决定本帧是否需要物化）
        CollectMainLoop,    ///< 主循环（策略判据 + item 装配 + 4-ID/事实发布）
        CollectPublish,     ///< 收集尾部（诊断/统计提交）
        CollectCacheReplay, ///< 主帧收集快路径（按拓扑快照重建 item + 事实，P3）

        // ── 合批内部（RenderBatchPipeline）────────────────────────────────
        BatchBuildMaterial, ///< BuildMaterialBatches()
        BatchGPUCullGuard,  ///< TryApplyGPUCullOverride()
        BatchFinalize,      ///< FinalizeBatches()

        // ── 应用侧（示例自填）────────────────────────────────────────────────
        AppTick,            ///< 应用 Tick 整体（含 WorkObject::Tick 内的 ECS/Jolt）

        // ── 采样（必须与渲染分离计量）────────────────────────────────────────
        SampleReadback,     ///< SyncForParityReadback() + Map（采样帧特有的 GPU 同步）

        Count
    };

    /**
     * 主帧剖析**计数**槽。
     *
     * 只用于回答「本帧做了多少工作」，不是时间。与时间槽一样按窗口累加、由读取方重置。
     */
    enum class FrameProfileCount : uint32_t
    {
        CollectPrimitives = 0,  ///< 参与收集判据的 GeometryData 数（每 pass）
        CollectItems,           ///< 实际进入批的图元项数
        Batches,                ///< 材质批数
        BucketGroups,           ///< 几何批（聚簇单元，即 TryApplyGPUCullOverride 的 geometry_batches）数
        CollectCalls,           ///< 收集系统 Update 调用次数（多 pass ⇒ 每帧大于 1）
        Count
    };

    constexpr uint32_t kFrameProfileSlotCount  = static_cast<uint32_t>(FrameProfileSlot::Count);
    constexpr uint32_t kFrameProfileCountCount = static_cast<uint32_t>(FrameProfileCount::Count);

#if ULRE_ENABLE_PROFILING
    /// 槽名（空表项返回 "?"；供报表打印，**不要**在每帧热路径调用）
    const char * GetFrameProfileSlotName(FrameProfileSlot slot);
    const char * GetFrameProfileCountName(FrameProfileCount slot);

    /**
     * 全局主帧剖析累加器。
     *
     * 设计约束：
     * - 关闭时 `Add` / `Count` 只付一次函数本地 static 的 bool 读，不做取时刻之外的任何工作。
     * - 默认开关 = `ULRE_DEBUG.toml` 的 `channels.perf`；应用可 `SetEnabled()` 显式覆盖
     *   （示例的 `CSTRESS_PROFILE=0` 走这条，保证「关」就是真关）。
     * - 累加是**窗口式**：读取方在打印后调 `Reset()`；不自行按帧清零，避免多 pass 世界被截断。
     * - 非线程安全：只允许主渲染线程写、读。
     */
    struct FrameProfiler
    {
        /// 显式开关覆盖。参数为 `true`/`false` 时永久覆盖（不再看 perf 通道）；
        /// 传 `SetEnabledOverride(false)` 之外的场景由应用自行决定，本接口不做引用计数。
        static void SetEnabled(bool on);

        /// 当前是否真的在计时
        static bool IsEnabled();

        /// 累加一段耗时（微秒）。关闭时立即返回。
        static void Add(FrameProfileSlot slot, uint64_t us);

        /// 累加计数。关闭时立即返回。
        static void Count(FrameProfileCount slot, uint64_t n = 1);

        static uint64_t GetUs(FrameProfileSlot slot);
        static uint64_t GetCount(FrameProfileCount slot);

        /// 全部时间与计数清零（读取方打印完一个窗口后调用）
        static void Reset();

        /// 时间槽之和（用于与总帧时间对比出「未归因」）
        static uint64_t SumUs();

        /// `Add` 被调用（计入样本）的次数基准：以 AppTick 之外的明确入口计数
        static uint64_t SampleCount();
        static void     CountSample();

        /// 被判定为无效（时间戳乱序 / 缺失）而丢弃的样本数
        static void     DropSample();
        static uint64_t DroppedSamples();

        /// 线程安全快照：供 DebugBridge/Viewer 读取当前窗口全部槽位与计数（不重置）
        struct Snapshot
        {
            bool     valid = false;
            uint64_t us[kFrameProfileSlotCount]{};
            uint64_t count[kFrameProfileCountCount]{};
            uint64_t samples = 0;
            uint64_t dropped = 0;
            uint64_t total_us = 0;
        };//struct Snapshot

        static bool GetSnapshot(Snapshot &out);
    };

    /**
     * 逐系统/逐模块耗时条目（动态键，非固定枚举槽）。
     *
     * 由 `SystemProfiler` 按 `Object::GetName()` 聚合；`RunSystemUpdate` /
     * `RunRenderSystemsInRange` 在真实调用边界累加。
     *
     * 注：条目含 AnsiString（非平凡可复制）⇒ 快照容器用 `std::vector`，
     * 与本子系统既有惯例一致（`System.h`、`PhaseGraph.h`、`MaterialRecipe.h`）。
     */
    struct SystemProfileEntry
    {
        AnsiString name;      ///< 系统名（空名由调用侧回退为 RTTI 名）
        AnsiString module;    ///< 模块标签（System::GetRenderElementType()，可空）
        uint32_t   phase = 0; ///< ExecutionPhase 的枚举值（用 uint32 存，避免依赖 System.h）
        uint64_t   us = 0;    ///< 窗口内累计耗时（微秒，CPU 墙钟）
        uint64_t   calls = 0; ///< 窗口内 Update/Render 调用次数
    };

    /**
     * 系统级耗时累加器（与 FrameProfiler 同开关、同窗口清零）。
     *
     * - 关闭时 `Add` 立即返回；键不存在才插入（每帧只付哈希查找的钱）。
     * - `Snapshot` 拷贝全部条目到 out 并清空表 ⇒ 窗口式读取。
     * - 非线程安全：只允许主渲染线程写、读（与 FrameProfiler 相同约定）。
     */
    struct SystemProfiler
    {
        static void Add(const AnsiString & name, const AnsiString & module, uint32_t phase, uint64_t us);
        static void Snapshot(std::vector<SystemProfileEntry> & out);
        static void Reset();
    };

    /// RAII 计时段：开关判定只做一次，析构时累加。
    struct FrameProfileSpan
    {
        FrameProfileSlot slot;
        bool             on;
        uint64_t         t0;

        explicit FrameProfileSpan(FrameProfileSlot s)
            : slot(s), on(FrameProfiler::IsEnabled()), t0(on ? GetUptimeUs() : 0) {}

        ~FrameProfileSpan()
        {
            if (on)
                FrameProfiler::Add(slot, GetUptimeUs() - t0);
        }

        FrameProfileSpan(const FrameProfileSpan &) = delete;
        FrameProfileSpan & operator=(const FrameProfileSpan &) = delete;
    };
#else
    inline const char *GetFrameProfileSlotName(FrameProfileSlot) { return "?"; }
    inline const char *GetFrameProfileCountName(FrameProfileCount) { return "?"; }

    struct FrameProfiler
    {
        static void SetEnabled(bool) {}
        static bool IsEnabled() { return false; }
        static void Add(FrameProfileSlot, uint64_t) {}
        static void Count(FrameProfileCount, uint64_t = 1) {}
        static uint64_t GetUs(FrameProfileSlot) { return 0; }
        static uint64_t GetCount(FrameProfileCount) { return 0; }
        static void Reset() {}
        static uint64_t SumUs() { return 0; }
        static uint64_t SampleCount() { return 0; }
        static void CountSample() {}
        static void DropSample() {}
        static uint64_t DroppedSamples() { return 0; }
        struct Snapshot
        {
            bool     valid = false;
            uint64_t us[kFrameProfileSlotCount]{};
            uint64_t count[kFrameProfileCountCount]{};
            uint64_t samples = 0;
            uint64_t dropped = 0;
            uint64_t total_us = 0;
        };
        static bool GetSnapshot(Snapshot &) { return false; }
    };

    struct SystemProfileEntry
    {
        AnsiString name;
        AnsiString module;
        uint32_t phase = 0;
        uint64_t us = 0;
        uint64_t calls = 0;
    };

    struct SystemProfiler
    {
        static void Add(const AnsiString &, const AnsiString &, uint32_t, uint64_t) {}
        static void Snapshot(std::vector<SystemProfileEntry> &out) { out.clear(); }
        static void Reset() {}
    };

    struct FrameProfileSpan
    {
        explicit FrameProfileSpan(FrameProfileSlot) {}
        FrameProfileSpan(const FrameProfileSpan &) = delete;
        FrameProfileSpan & operator=(const FrameProfileSpan &) = delete;
    };
#endif
}//namespace hgl::ecs

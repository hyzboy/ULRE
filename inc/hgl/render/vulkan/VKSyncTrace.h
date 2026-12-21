#pragma once

/**
 * 资源同步诊断记录器（S1：骨架，只观测、不决策）。
 *
 * 设计约束（与 doc/resource-sync-debugbridge-migration-plan.md 对齐）：
 *  - 位于 Vulkan 层，**不依赖 ECS**；ECS 侧只注入 world/frame/pass 身份。
 *  - 关闭时热路径只有一次原子读，不分配、不取锁。
 *  - 打开时按帧固定容量写入，超限只累计丢弃计数，不覆盖本帧前段。
 *  - 只记录"实际提交了什么"，不推断 shader 访问，不把 barrier 数量当停顿。
 *  - GPU 完成状态在 S1 恒为 unknown：不引入任何 wait / fence 查询。
 *
 * 读取方通过 SyncTraceReadLease 在锁外读取有界副本；写入方（渲染线程）
 * 独占当前帧槽位。若槽位正被读取，本帧记录被跳过并计数，**绝不阻塞帧线程**。
 */

#include<hgl/render/vulkan/VK.h>
#include<hgl/type/String.h>
#include<hgl/sync/Mutex.h>
#include<hgl/sync/Atomic.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    enum class SyncBarrierOrigin : uint8_t
    {
        Automatic = 0,  ///< 由 FramePassScheduler 等引擎代码自动发出
        Manual    = 1,  ///< 引擎内的手工 barrier
        External  = 2,  ///< 第三方 / 未观测外部代码（S1 不产生事件）
        Capture   = 3,  ///< 调试快照（buffer snapshot）注入的 barrier/copy
    };

    enum class SyncRecordStatus : uint8_t
    {
        None = 0,
        Recording,
        Recorded,
        Aborted,
    };

    enum class SyncSubmitStatus : uint8_t
    {
        NotSubmitted = 0,
        Submitted,
        Failed,
        Unknown,
    };

    enum class SyncResourceKind : uint8_t
    {
        Memory = 0,
        Buffer,
        Image,
    };

    enum class SyncBoundaryKind : uint8_t
    {
        Acquire = 0,
        Submit,
        Present,
        CommandReset,
        DeviceLost,
    };

    /// 声明来源（§4.1 `declaration_source`）：谁说出这次访问。
    enum class SyncDeclarationSource : uint8_t
    {
        Declared = 0,   ///< 引擎内的 use 声明（Use* / DeclareShadow*）
        External = 1,   ///< 外部代码或未纳入声明的路径
        Unknown  = 2,   ///< 来源无法确定
    };

    /// 读/写角色。**从 access mask 推导**，不单独声明，避免两者不一致。
    enum class SyncUseAccess : uint8_t
    {
        Read      = 0,
        Write     = 1,
        ReadWrite = 2,
        Unknown   = 3,    ///< 访问位含未知值或为空：不得猜测为 read
    };

    /** R9：把 VkAccessFlags2 分类为 read_write 意图（引擎侧唯一推导点）。

        读取集必须覆盖 SHADER_STORAGE_READ，否则 读+写 会被误标为仅写；
        含未识别位或空访问返回 Unknown，禁止猜测为 read。 */
    inline uint32_t ClassifySyncAccess(VkAccessFlags2 access)
    {
        constexpr VkAccessFlags2 write_bits = (VK_ACCESS_2_SHADER_WRITE_BIT
                                             | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT
                                             | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT
                                             | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                                             | VK_ACCESS_2_TRANSFER_WRITE_BIT
                                             | VK_ACCESS_2_HOST_WRITE_BIT
                                             | VK_ACCESS_2_MEMORY_WRITE_BIT);
        constexpr VkAccessFlags2 read_bits = (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
                                            | VK_ACCESS_2_SHADER_STORAGE_READ_BIT
                                            | VK_ACCESS_2_SHADER_READ_BIT
                                            | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT
                                            | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                                            | VK_ACCESS_2_TRANSFER_READ_BIT
                                            | VK_ACCESS_2_MEMORY_READ_BIT);

        if(access & ~(write_bits|read_bits))
            return static_cast<uint32_t>(SyncUseAccess::Unknown);

        const bool write = (access & write_bits)!=0;
        const bool read  = (access & read_bits)!=0;

        if(write)
            return static_cast<uint32_t>(read ? SyncUseAccess::ReadWrite
                                              : SyncUseAccess::Write);
        if(read)
            return static_cast<uint32_t>(SyncUseAccess::Read);
        return static_cast<uint32_t>(SyncUseAccess::Unknown);
    }

    enum SyncEventFlag : uint32_t
    {
        kSyncEventNone             = 0,
        kSyncEventPnextUnsupported = 1u << 0,   ///< dep_info.pNext != nullptr，字段不完整
        kSyncEventTruncated        = 1u << 1,   ///< 同批元素超过单事件上限
        kSyncEventWholeSize        = 1u << 2,   ///< buffer range 为 VK_WHOLE_SIZE
        kSyncEventIdentityUnknown  = 1u << 3,   ///< 未登记资源身份，只存原生 handle
    };

    enum SyncCoverageFlag : uint32_t
    {
        kSyncCoverageNone     = 0,
        kSyncCoverageWrapper  = 1u << 0,    ///< 经 CommandBuffer 包装器观测到
        kSyncCoverageManual   = 1u << 1,    ///< 其中至少一条为 manual 来源
        kSyncCoverageBoundary = 1u << 2,    ///< acquire/submit/present 至少观测到一条
        kSyncCoveragePartial  = 1u << 3,    ///< 有丢弃、截断或 pNext 不完整
        kSyncCoverageExternal = 1u << 4,    ///< 外部代码（S1 不产生）
        kSyncCoverageDeclaredUse = 1u << 5, ///< 至少收到一条引擎内的 use 声明
    };

    ///< schema 3：barrier 事件携带登记的稳定身份（resource_id/generation），
    ///  使 MCP 审计能把 use 声明与实际 barrier 如实关联；旧 schema 无此关联。
    constexpr uint32_t kSyncTraceSchemaVersion = 3;
    constexpr uint32_t kMaxSyncEvents          = 4096;
    constexpr uint32_t kMaxSyncUses            = 1024;
    constexpr uint32_t kMaxSyncFrames          = 8;
    constexpr uint32_t kMaxSyncPassNames       = 64;
    constexpr uint32_t kSyncPassNameBytes      = 32;
    constexpr uint32_t kMaxSyncDepElements     = 16;   ///< 单个 VkDependencyInfo 每类元素上限
    constexpr uint32_t kMaxSyncBoundaries      = 16;
    constexpr uint32_t kMaxPendingBoundaries   = 4;    ///< 帧未开始时的 acquire 等

    /**
     * 一次资源访问声明（§4.1 `use`）。
     *
     * 与 barrier 分开存储：barrier 是"实际提交了什么"，use 是"谁声明要访问什么"。
     * 两者的差集正是 shadow 对照与 MCP 审计要判的东西，混在一个数组里会互相挤占。
     *
     * range 语义按 kind 分开：buffer 用 offset/size，image 用 aspect/mip/layer。
     */
    struct SyncUseRecord
    {
        uint64_t resource_id   = 0;     ///< 已登记的稳定身份；未登记为 0 且 flags 带 IdentityUnknown
        uint64_t generation    = 0;
        uint64_t offset        = 0;     ///< buffer
        uint64_t size          = 0;     ///< buffer；VK_WHOLE_SIZE 用 flag 表达
        uint64_t stage_mask    = 0;
        uint64_t access_mask   = 0;
        uint32_t resource_kind = 0;     ///< SyncResourceKind
        uint32_t aspect_mask   = 0;     ///< image
        uint32_t base_mip      = 0;
        uint32_t level_count   = 0;
        uint32_t base_layer    = 0;
        uint32_t layer_count   = 0;
        uint32_t layout        = 0;     ///< image；buffer 为 0(VK_IMAGE_LAYOUT_UNDEFINED)
        uint32_t read_write    = 0;     ///< SyncUseAccess
        uint32_t declaration_source = 0;///< SyncDeclarationSource
        uint32_t flags         = 0;     ///< SyncEventFlag
    };

    /// 帧内的一条 use 事件（带身份与顺序）。
    struct SyncTraceUse
    {
        uint64_t event_id     = 0;
        uint64_t order        = 0;      ///< 帧内声明顺序
        uint32_t pass_index   = 0xFFFFFFFFu;
        uint32_t name_index   = 0xFFFFFFFFu;
        SyncUseRecord use;
    };

    struct SyncTraceEvent
    {
        uint64_t event_id      = 0;
        uint64_t resource_handle = 0;   ///< 原生 VkBuffer/VkImage 数值；身份未登记
        uint64_t resource_id   = 0;     ///< 登记后的稳定身份；0 且 flags 带 IdentityUnknown
        uint64_t generation    = 0;     ///< 与 resource_id 配套的代际
        uint64_t offset        = 0;     ///< buffer: offset；image: 0
        uint64_t size          = 0;     ///< buffer: size（VK_WHOLE_SIZE 用 flag 表达）
        uint64_t src_stage     = 0;
        uint64_t dst_stage     = 0;
        uint64_t src_access    = 0;
        uint64_t dst_access    = 0;
        uint32_t resource_kind = 0;     ///< SyncResourceKind
        uint32_t old_layout    = 0;
        uint32_t new_layout    = 0;
        uint32_t aspect_mask   = 0;
        uint32_t base_mip      = 0;
        uint32_t level_count   = 0;
        uint32_t base_layer    = 0;
        uint32_t layer_count   = 0;
        uint32_t pass_index    = 0xFFFFFFFFu;
        uint32_t name_index    = 0xFFFFFFFFu;
        uint32_t src_queue_family = 0;
        uint32_t dst_queue_family = 0;
        uint32_t origin        = 0;     ///< SyncBarrierOrigin
        uint32_t flags         = 0;     ///< SyncEventFlag
    };

    struct SyncTraceBoundary
    {
        uint32_t kind    = 0;   ///< SyncBoundaryKind
        uint32_t success = 0;
        uint64_t sequence = 0;
    };

    /// 固定容量的帧记录。禁止按值拷贝（约 400 KiB）。
    struct SyncTraceFrame
    {
        uint32_t schema_version = kSyncTraceSchemaVersion;
        uint64_t capture_id     = 0;
        uint64_t world_id       = 0;
        uint64_t frame_serial   = 0;
        uint64_t device_generation = 0;
        uint64_t submission_id  = 0;
        uint32_t record_status  = 0;    ///< SyncRecordStatus
        uint32_t submit_status  = 0;    ///< SyncSubmitStatus
        uint32_t coverage       = 0;    ///< SyncCoverageFlag
        uint32_t dropped_event_count = 0;
        uint32_t pnext_unsupported_count = 0;
        uint32_t truncated_barrier_count = 0;
        uint32_t event_count    = 0;
        uint32_t use_count      = 0;
        uint32_t dropped_use_count = 0;
        uint32_t name_count     = 0;
        uint32_t boundary_count = 0;
        uint32_t published      = 0;    ///< 1 = 已发布，可被读取
        SyncTraceEvent    events[kMaxSyncEvents];
        SyncTraceUse      uses[kMaxSyncUses];
        char              names[kMaxSyncPassNames][kSyncPassNameBytes];
        SyncTraceBoundary boundaries[kMaxSyncBoundaries];
    };

    /// 只读租约：持有期间槽位不会被写入方复用。锁外读取。
    class SyncTraceReadLease
    {
        friend class SyncTrace;

    private:
        uint32_t slot = 0xFFFFFFFFu;
        const SyncTraceFrame *frame = nullptr;
        bool held = false;

        void Release();

    public:
        SyncTraceReadLease() = default;
        ~SyncTraceReadLease();

        SyncTraceReadLease(const SyncTraceReadLease &) = delete;
        SyncTraceReadLease &operator=(const SyncTraceReadLease &) = delete;

        bool IsValid() const { return held && frame; }
        const SyncTraceFrame *Get() const { return held ? frame : nullptr; }
    };

        /**
         * barrier 原生句柄 → 稳定身份的解析回调（R7）。
         *
         * 由拥有 SyncResourceRegistry 的一方（FramePassScheduler）在安装时提供。
         * 解析不到时保持 *out_id=0，事件保留 kSyncEventIdentityUnknown，
         * 审计端据此降级为 UNKNOWN，禁止拿原生句柄冒充身份。
         */
        typedef void (*SyncIdentityResolver)(uint32_t resource_kind, uint64_t native_handle,
                                             uint64_t *out_id, uint64_t *out_generation);

        /// 带所有者上下文的解析回调。上下文由所有者在析构前卸载，
        /// SetIdentityResolver 内部负责所有者令牌与生命周期互斥。
        typedef void (*SyncContextIdentityResolver)(void *context,
                                                    uint32_t resource_kind,
                                                    uint64_t native_handle,
                                                    uint64_t *out_id,
                                                    uint64_t *out_generation);

    class SyncTrace
    {
    public:
        /// 热路径：仅一次原子读。
        static bool IsEnabled();

        /// 立即开关（测试与显式配置使用）。
        static void SetEnabled(bool enabled);

        /// 从运行时调试通道刷新开关；帧开始时调用一次。
        static bool RefreshEnabledFromChannel();

        static void SetDeviceGeneration(uint64_t generation);

        // ── 帧作用域（渲染线程） ────────────────────────────────────────
        static void BeginFrame(uint64_t world_id, uint64_t frame_serial);

        /**
         * 收口本帧并发布。
         *
         * 调用方必须给出**实际**结果，不能用 bool 糊过去：
         *  - `Submitted`    : 已提交（GPU 是否执行完仍为 unknown）；
         *  - `Failed`       : 提交失败；
         *  - `NotSubmitted` : 录制中止、根本没走到提交；
         *  - `Unknown`      : 调用方拿不到结果。
         * 录制中止还要先调 `MarkRecordAborted()`，否则 `record_status` 会显示 Recorded。
         *
         * @note R3 语义：若帧内已观测到真实 submit 边界（`OnSubmit`），提交状态以
         *       边界事实为准（Failed 粘滞），本参数不覆盖观测结果；仅在未观测到
         *       边界时作为权威值使用。
         */
        static void EndFrame(SyncSubmitStatus submit_status);

        /// 兼容入口：等价于 `EndFrame(ok ? Submitted : Failed)`。请勿用于"未提交"。
        static void EndFrame(bool submit_ok)
        {
            EndFrame(submit_ok ? SyncSubmitStatus::Submitted : SyncSubmitStatus::Failed);
        }

        /// 录制阶段被中止（未走到提交）。必须在 `EndFrame` 之前调用。
        static void MarkRecordAborted();

        // ── 身份 / 来源（渲染线程） ────────────────────────────────────
        static void SetPassIdentity(uint32_t pass_index, const char *pass_name);
        static void ClearPassIdentity();
        static void SetOrigin(SyncBarrierOrigin origin);
        static SyncBarrierOrigin GetOrigin();

        /// 安装/卸载 barrier 身份解析回调。约定在 SetEnabled(true) 之前安装。
        static void SetIdentityResolver(SyncIdentityResolver resolver);
        static void SetIdentityResolver(SyncContextIdentityResolver resolver,
                                        void *context,
                                        const void *owner);

        // ── 记录 ──────────────────────────────────────────────────────
        /// 只复制数值，不保存任何指针；可在关闭态无条件调用。
        static void RecordDependency(const VkDependencyInfo &dependency);

        /**
         * 记录一次资源访问声明（§4.1 `use`）。
         *
         * 关闭态与未开帧时同样无条件调用；只复制数值。`read_write` 由调用方按
         * access mask 推导（必须是 Read/Write/ReadWrite 之一），这里不再重算，
         * 避免两处推导规则漂移。
         */
        static void RecordUse(const SyncUseRecord &use);

        // ── 事务边界 ──────────────────────────────────────────────────
        static void OnCommandBufferBegin();
        static void OnCommandBufferEnd(bool ok);
        static void OnCommandBufferReset();
        static void OnSubmit(uint64_t submission_id, bool ok);
        static void OnBoundary(SyncBoundaryKind kind, bool ok);

        // ── 读取 ──────────────────────────────────────────────────────
        /** 世界身份。world_id 为 0 表示"最新"；`frame_serial` 为 0 表示不限帧号。 */
        static bool AcquireFrame(uint64_t world_id, uint64_t frame_serial,
                                 SyncTraceReadLease &out);

        /**
         * 按 `capture_id` 精确定位一帧。
         *
         * 分页必须用它：`AcquireFrame(0,0)` 只给最新一帧，拿它去校验旧 capture 会把
         * 仍在历史里的帧误判成"已淘汰"。找不到（含已被淘汰）返回 false。
         */
        static bool AcquireCapture(uint64_t capture_id, SyncTraceReadLease &out);

        static uint32_t PublishedFrameCount();
        static uint64_t LatestCaptureId();

        /// 简短统计行，用于日志；不产生 JSON。
        static AnsiString GetSummary();
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>

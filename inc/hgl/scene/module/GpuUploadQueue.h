#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/render/vulkan/VK.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/type/OrderedSet.h>
#include <hgl/sync/Mutex.h>
#include <hgl/log/Log.h>
#include <hgl/scene/module/GpuUploadTask.h>
#include <hgl/scene/module/UploadTaskScheduler.h>
#include <hgl/render/vulkan/SyncObjectLedger.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{




    class StagingRingBuffer;

    /**
     * 通用 GPU 异步上传队列。
     * 不区分上传载荷是什么——只区分两种硬件 DMA 形态：
     *  - BufferToImage：纹理 / Cubemap / 纹理数组（vkCmdCopyBufferToImage）
     *  - BufferToBuffer：几何 VBO/IBO、SSBO 等任意原始字节块（vkCmdCopyBuffer）
     * 支持四级优先级（Immediate/High/Normal/Low）、可撤销（Cancel/Discard）、
     * Staging显存背压控制、双队列提交（专用 Transfer 队列 DMA / Graphics 队列 DMA）、
     * 零拷贝直通与环形 Staging 显存复用池。
     */
    class GpuUploadQueue
    {
        OBJECT_LOGGER

    private:
        ::hgl::render::vulkan::Device *      device_              = nullptr;

        ::hgl::render::vulkan::Queue *       transfer_queue_      = nullptr;
        ::hgl::render::vulkan::TextureCmdBuffer *  transfer_cmd_buf_    = nullptr;

        ::hgl::render::vulkan::Queue *       graphics_queue_      = nullptr;
        ::hgl::render::vulkan::TextureCmdBuffer *  graphics_cmd_buf_    = nullptr;

        StagingRingBuffer * transfer_ring_       = nullptr;
        StagingRingBuffer * graphics_ring_       = nullptr;

        /// 任务调度与状态机（就绪/在飞/完成三表 + 任务表 + staging 预算账）。
        /// 不含任何 Vulkan 调用；任务对象的销毁仍由本队列负责（它带着 GPU 资源）。
        /// 预算与 id 也归它 ⇒ 本队列不再另存一份（避免双份真值）。
        UploadTaskScheduler task_scheduler;

        // 跨队列同步 = **单条 upload lane**（timeline）：每次 transfer 派发 signal 一个递增值，
        // 主帧渲染提交前 wait 最新值 ⇒ 覆盖全部在飞 DMA 拷贝，且等待项恒为 1 个。
        // 旧方案（逐任务二进制信号量收集）有两处坏：① 批量完成任务的 sem 在批次执行完毕前仍
        //   “in use”，任务析构 delete → vkDestroySemaphore 踩 VUID-vkDestroySemaphore-semaphore-05149；
        // ② 收集数量可超主帧 waits[MAX_WAITS]，溢出丢弃 = 无等待裸用刚拷贝的纹理。
        ::hgl::render::vulkan::Semaphore * upload_lane_       = nullptr;
        uint64_t    upload_lane_value_ = 0;      ///< 已提交的最新信号值（0 = 从未派发）

        /**
         * upload lane 的原生同步身份与退役准入（c17-native-sync-objects）。
         *
         * 析构处原本靠一句注释（「`device_->WaitIdle()` 已执行 ⇒ 无任何批次还引用它」）
         * 就 `SAFE_CLEAR(upload_lane_)`。注释不是判据：`Quiesce()` 可能因设备丢失或
         * 等待失败而没有真正静默，那时删掉仍在被 DMA 引用的 timeline 信号量就是 UAF。
         * 现在把这句话变成可执行的检查 —— 只有证明「已无批次引用」才删，否则保留并如实上报。
         */
        ::hgl::render::vulkan::SyncObjectLedger sync_ledger_;
        ::hgl::render::vulkan::SyncSemaphoreHandle     upload_lane_handle_;

        Mutex         mutex_;
        bool          test_device_idle_  = false;

        /// R1-a：设备侧对象与任务已释放（`Close()` 成功后才置位）。
        bool          closed_            = false;

        /// R1-a：`Quiesce()` 未能证明静默而拒绝关闭的次数。
        uint32        retained_not_proven_count_ = 0;

        /// 关机标记镜像：析构开始后拒绝新入队，避免 on_complete 回调里重建任务后无人回收。
        /// 真值在 `task_scheduler`（调度侧判据），这里保留名字以免调用点大面积改名。

    private:
        /**
         * 派发结论。三态而不是 bool 的原因：`false` 过去同时表示
         * 「队列暂时忙，下帧再试」与「任务参数/资源致命错误」，
         * 而调用方把两者都当成"丢掉"，任务既不在队列也不在在飞表里，
         * 上层（几何/纹理流送）永远收不到 on_complete ⇒ 状态永久停在 Loading。
         */
        enum class DispatchOutcome : uint8_t
        {
            Submitted,  ///< 已提交（或已同步完成）⇒ 任务归在飞/完成表，不得再动
            Deferred,   ///< 队列暂时不可派发（前次提交未完成）⇒ 放回队列下轮重试
            Failed      ///< 致命错误 ⇒ 必须走终态失败清理并回调 on_complete
        };

        void EnsureResources();
        DispatchOutcome DispatchTask(GpuUploadTask *task);
        DispatchOutcome DispatchGpuTransferDma(GpuUploadTask *task);
        DispatchOutcome DispatchGpuGraphicsDma(GpuUploadTask *task);
        DispatchOutcome DispatchBufferToBuffer(GpuUploadTask *task);

        /** 致命失败终态：退还 staging、标记 Cancelled 并摘出任务表。
         *  回调与销毁由调用方在释放 mutex_ 后执行。 */
        void FailTask(GpuUploadTask *task, const char8_t *reason);
        /** 暂时不可派发：放回对应优先级队列头部，下一轮 Update 重试 */
        void DeferTask(GpuUploadTask *task);

        /**
         * 把 BufferToBuffer 任务的完成证明回报给录制它的命令单元用途集合。
         *
         * 只认任务自带的真实 token：水位（`IsLastSubmitComplete`）说的是「最后一次
         * 提交」，不是「这一次提交」，用它回报会把别的批次的完成算到本资源头上。
         * 幂等：已回报过的任务直接返回。
         *
         * @return true = 证据已回报（或无需回报）；false = 尚未完成或回报被拒，
         *         调用方**不得**当成可回收：失败保留在飞状态，下轮重试。
         */
        bool ReportBufferTaskCompletion(GpuUploadTask *task);

        /**
         * 唯一终态结算入口：把「完成证据 + 预算退还 + 终态回调 + 完成表登记」
         * 收成一次事务。必须在持有 mutex_ 时调用；只做完成凭据验证、预算退还、
         * 标记 settled 与成功历史记录，不触发回调。
         *
         * 证据未闭合时**什么都不做**（任务、源/目标与预算全部保留），返回 false。
         * 调用方负责摘出在飞表，释放 mutex_ 后通知一次再登记完成表。
         */
        bool SettleTask(GpuUploadTask *task);

    public:
        /**
         * 设备级静默结论（见 `Quiesce`）。
         */
        enum class QuiesceOutcome : uint8_t
        {
            Empty = 0,          ///< 没有需要结算的在飞任务
            Quiesced,           ///< WaitIdle 成功：GPU 侧使用已全部结束
            DeviceLostFinalized,///< 设备丢失：命令已被终结，不可能再完成
            NotProven           ///< 等待失败/容量不足：不得通知、不得回收
        };

        /**
         * 显式关闭结论（R1-a）。
         *
         * 关闭是**可失败操作**：静默未证明时不得释放命令缓冲、传输环、在飞任务与
         * staging —— GPU 仍可能在使用它们。析构只转调 `Close()`，不再"先释放再报错"。
         */
        enum class CloseResult : uint8_t
        {
            Closed = 0,         ///< 已释放全部设备侧对象与任务
            AlreadyClosed,      ///< 重复关闭（幂等成功）
            BlockedNotProven    ///< 静默未证明：**保留**全部资源，可重试
        };

        GpuUploadQueue(::hgl::render::vulkan::Device *device);
        ~GpuUploadQueue();

        /**
         * 显式关闭（幂等）。
         *
         * `BlockedNotProven` ⇒ 责任仍在本对象：调用方**必须**保留它（不得 delete、
         * 不得清指针），稍后在取得静默证明后重试。`Closed`/`AlreadyClosed` 之后
         * 析构只剩释放外壳语义。
         */
        CloseResult Close();

        bool IsClosed() const { return closed_; }

        /// 因静默未证明而拒绝关闭的次数（诊断/关闭报告归因用）
        uint32 GetRetainedNotProvenCount() const { return retained_not_proven_count_; }

        /** 设置 Staging 显存上限预算（字节） */
        void SetMaxStagingMemory(VkDeviceSize max_bytes) { task_scheduler.SetMaxStagingBytes(max_bytes); }
        VkDeviceSize GetMaxStagingMemory() const { return task_scheduler.GetMaxStagingBytes(); }
        VkDeviceSize GetCurrentStagingMemory() const { return task_scheduler.GetCurrentStagingBytes(); }

        /**
         * 入队一个新上传任务，返回唯一任务ID。
         *
         * 非空 `task` 的使用权总是转移给队列：成功返回 ID；关机拒绝或空指针以外的
         * 失败返回 0 时，队列已派发 Cancelled 终态（如有回调）并释放任务（包括其
         * staging/tci）。调用方不得在返回 0 后再次删除任务；direct-to-staging
         * 由 `staging_reclaimed_by_caller_on_reject` 单独约定由发起方回收原缓冲。
         */
        uint64_t Enqueue(GpuUploadTask *task);

        /**
         * 便捷入口：Staging -> Buffer 单段异步拷贝（BufferToBuffer）。
         * staging 需含 VK_BUFFER_USAGE_TRANSFER_SRC_BIT 且已写入数据；
         * target 需含 VK_BUFFER_USAGE_TRANSFER_DST_BIT（通常为 Device-Local 几何/SSBO 缓冲）。
         * owns_staging=true 时任务完成后销毁 staging（与零拷贝纹理所用约定一致）；
         * 共享/常驻 Staging 传 false，由调用方管理生命周期。
         *
         * `owner_tag` 标记这条上传归哪个流送系统所有，使单个 owner 关闭时只结算
         * 自己的任务（见 `QuiesceOwner`）。0 = 未标注。
         */
        uint64_t EnqueueBufferCopy(::hgl::render::vulkan::Buffer *staging, VkDeviceSize src_offset,
                                   ::hgl::render::vulkan::BufferOwner *target, VkDeviceSize dst_offset, VkDeviceSize size,
                                   UploadPriority priority = UploadPriority::Normal,
                                   void (*on_complete)(GpuUploadTask *, void *) = nullptr,
                                   void *user_data = nullptr,
                                   bool owns_staging = true,
                                   uint32_t owner_tag = 0);

        /** 便捷入口：Staging -> Device-Local 缓冲（BufferOwner）多段区域拷贝（一次提交、一次完成回调） */
        uint64_t EnqueueBufferCopyRegions(::hgl::render::vulkan::Buffer *staging, ::hgl::render::vulkan::BufferOwner *target,
                                   const ValueArray<BufferCopyRegion> &regions,
                                   UploadPriority priority = UploadPriority::Normal,
                                   void (*on_complete)(GpuUploadTask *, void *) = nullptr,
                                   void *user_data = nullptr,
                                   bool owns_staging = true,
                                   uint32_t owner_tag = 0);

        /**
         * 撤销指定任务。
         * 若任务在 Queued 状态：直接从队列移除并标记 Cancelled；
         * 若任务在 InFlight 状态：标记为 Discarded，GPU 完成后不更新描述符。
         * 两种终态都会在 Update 中恰好补发一次 on_complete（携带 Cancelled/Discarded）；
         * 上传结果（如 target_texture）的回收由回调方负责，队列不代为销毁。
         */
        bool CancelUpload(uint64_t task_id);

        /** 获取任务当前状态 */
        UploadTaskState GetTaskState(uint64_t task_id);

        /// 统计尚未取得终态的、指向同一纹理的本队列上传任务（用于共享图像退休）。
        uint32 CountUnfinishedTextureUploads(const ::hgl::render::vulkan::Texture *texture);

        /** 查找任务对象指针（注意多线程生命周期） */
        GpuUploadTask *FindTask(uint64_t task_id);

        /**
         * 测试专用：把已入队的任务直接置为在飞（不经过 Vulkan 提交路径）。
         *
         * 在飞→Discarded 的完成分支只取决于「任务在在飞表里 + 队列完成判据成立」，
         * 与真实 GPU 派发无关；有了这个入口，撤销的终态通知顺序可以用可执行用例
         * 验证，而不是只对源码做字符串匹配。
         */
        bool MarkTaskInFlightForTesting(uint64_t task_id);

        /** 测试专用：模拟设备级空闲证明（纯 CPU 单元测试中替代 Device::WaitIdleResult） */
        void MarkDeviceIdleForTesting(bool idle = true) { test_device_idle_ = idle; }

        /** 同步等待某个任务完成（通常用于 Immediate 任务） */
        void WaitTask(uint64_t task_id);

        /** 帧轮询调度：回收已完成任务、依据优先级和背压调度新任务 */
        void Update();

        /**
         * 证明设备已空闲，并给出仍在飞任务的**唯一**业务终态。
         *
         * 不可判定（Unknown）提交无法靠队列水位或提交凭据证明完成，因此不得在
         * `Update` 里提前发终态：那会让共享 staging / 目标载荷的持有者误以为可以
         * 回收，而 GPU 可能仍在使用它。本入口先等设备空闲（设备级完成证明），
         * 再把剩余在飞任务各通知一次（Cancelled），此后调用方回收才是安全的。
         *
         * 返回值区分三种实际结果：设备真的空闲、设备丢失后终结、无法证明。
         * 只有前两种会通知业务终态并结算预算；`NotProven` 保持原状由调用方处置。
         * 通知（业务失败）与回收（预算/载荷归属）是两件事：任务对象不在这里销毁，
         * 其 staging 仍可能是调用方持有的。
         *
         * 用于关闭路径与显式静默点。
         */
        QuiesceOutcome Quiesce();

        /**
         * 只结算属于某个 owner 的在飞任务。
         *
         * 单个流送系统的关闭不能取消别的 owner 正在进行的上传：过去统一的
         * `Quiesce()` 会把整队列的任务都标成 Cancelled。owner_tag 由入队方给出，
         * 0 表示未标注（只有全队列关闭才会覆盖到）。
         */
        QuiesceOutcome QuiesceOwner(uint32_t owner_tag);

        /** 上传车道（nullptr = 未初始化）；主帧渲染提交前对 GetUploadLaneValue() 发起等待 */
        ::hgl::render::vulkan::Semaphore *GetUploadLane() const { return upload_lane_; }

        /** 已提交的最新信号值（0 = 从未派发 ⇒ 无需等待） */
        uint64_t GetUploadLaneValue() const { return upload_lane_value_; }

        /** 提取当前已完成的任务列表（移交给外部进行 Bindless 更新） */
        void ExtractCompletedTasks(ValueArray<GpuUploadTask *> &out_completed);

        /**
         * 两条派发队列的**包装器**（未 EnsureResources 时为 nullptr）。
         *
         * 退休环的完成预言机按包装器身份（`Queue::instance_id`）路由凭据，
         * 拿裸 `VkQueue` 无法查证。需要**只**证明这两条队列的调用方可据此登记进
         * `MultiQueueCompletionOracle`；指针寿命归本对象，登记方必须在析构前
         * 交出（或只在调用栈上临时装配预言机）。
         *
         * ⚠ 引擎的退休泵自 R11 起改用 `TrackerCompletionOracle`（设备级跟踪器），
         * 不再登记这里的包装器：派发端受理任意队列的凭据，只登记上传队列会让
         * 渲染目标队列的记录永远 Unknown。
         */
        ::hgl::render::vulkan::Queue *GetTransferQueue() const { return transfer_queue_; }
        ::hgl::render::vulkan::Queue *GetGraphicsQueue() const { return graphics_queue_; }
    };
}

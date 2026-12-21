#pragma once

#include<hgl/type/ValueArray.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/SyncPlan.h>
#include<hgl/render/vulkan/SyncResourceRegistry.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::ecs
{
    struct FramePassResourceState
    {
        VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
        VkAccessFlags2 access = VK_ACCESS_2_NONE;
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };

    struct FramePassTextureHandle
    {
        uint32_t index = 0xFFFFFFFFu;
        bool IsValid() const { return index != 0xFFFFFFFFu; }
    };

    struct FramePassBufferGroupHandle
    {
        uint32_t index = 0xFFFFFFFFu;
        bool IsValid() const { return index != 0xFFFFFFFFu; }
    };

    class FramePassScheduler
    {
    public:
        using PassSetupFn = bool (*)(FramePassScheduler &, void *);
        using ComputeRecordFn = bool (*)(::hgl::render::vulkan::RenderCmdBuffer *, void *);
        using GraphicsRecordFn = bool (*)(::hgl::render::vulkan::RenderCmdBuffer *, void *);
        using GraphicsBeforeRenderingFn = bool (*)(::hgl::render::vulkan::RenderCmdBuffer *, void *);

    public:
        /**
         * 帧内冻结的同步策略。
         *
         * 调试通道（`VkSyncAuto` / `VkSyncShadow`）过去在每次 `Execute()` 热读，
         * 一帧内被外部改写就会让「计划构建」与「屏障发射」看到不同前提。
         * 现在只在 `ResetFrame()`（帧边界）读取一次，整帧沿用同一份前提。
         */
        struct FrameSyncPolicy
        {
            bool     frozen = false;          ///< 本帧是否已取策略
            bool     auto_enabled = false;    ///< automatic 接管附件屏障
            bool     shadow_enabled = false;  ///< 仅影子计算（与 auto 互斥，auto 优先）
            uint64_t epoch = 0u;              ///< 策略代次，每次 ResetFrame 递增

            bool operator == (const FrameSyncPolicy &rhs) const
            {
                return frozen == rhs.frozen && auto_enabled == rhs.auto_enabled &&
                       shadow_enabled == rhs.shadow_enabled && epoch == rhs.epoch;
            }
        };

        /// 当前帧策略（`ResetFrame()` 之后有效）。
        const FrameSyncPolicy &GetFrameSyncPolicy() const { return frame_sync_policy; }
        /// 本帧是否由 automatic 产生附件屏障（冻结值，不受帧内热切影响）。
        bool IsAutomaticSyncFrozen() const { return frame_sync_policy.frozen && frame_sync_policy.auto_enabled; }

        /**
         * 同步事务状态（批次 C4，闭合边台账缺口 G1）。
         *
         * `Execute()` 是**整帧**动作：中途任一步失败时，前面已经发出的屏障与命令
         * 不会被撤回，此时既不能把本帧当成功提交（跨帧布局事实不可证明），也不能
         * 在同一帧内换一条路径重来（半帧切换会让两批前提混在同一个命令缓冲里）。
         * 因此失败即 `Aborted`：本帧的 pending 一律作废，且必须 `ResetFrame()` 才能重新开始。
         */
        enum class FrameTransactionState : uint8_t
        {
            Idle,        ///< 尚未 Execute，或已 ResetFrame
            Emitting,    ///< Execute 正在发命令
            Completed,   ///< 全部 pass 正常发完（下一次 ResetFrame 前不得再次 Execute）
            Aborted      ///< 中途失败：本帧同步事实不可信
        };

        enum class FrameTransactionAbortReason : uint8_t
        {
            None,
            NullCommandBuffer,        ///< 空 cmd 或未 Begin
            SetupNotClosed,           ///< 仍在收集 setup
            ReentryWithoutReset,      ///< 未 ResetFrame 就再次 Execute
            ApplyResourcesFailed,     ///< 资源转换/屏障发射失败
            BeforeGraphicsRecordFailed, ///< 图形前置记录失败（render scope 之外）
            BeginRenderingFailed,     ///< 无法进入 rendering scope
            GraphicsRecordFailed,     ///< 图形录制回调失败
            ComputeRecordFailed,      ///< compute 录制回调失败
        };

        /// automatic **回退**（不是中止）的结构化原因：整帧仍走 legacy，语义不变，
        /// 但必须能被测试与诊断侧读出「为什么这帧没接管」。
        enum class FrameSyncFallbackReason : uint8_t
        {
            None,               ///< 未启用 automatic，或 automatic 正常接管
            PlanIncomplete,     ///< ::hgl::render::vulkan::SyncPlanBuilder 判计划不完整
            ScopeViolation,     ///< 存在未证明的边（不在批次 C 白名单内）
        };

        static const char *FrameTransactionAbortReasonName(FrameTransactionAbortReason reason);
        static const char *FrameSyncFallbackReasonName(FrameSyncFallbackReason reason);
        static const char *FrameTransactionStateName(FrameTransactionState state);

        FrameTransactionState GetFrameTransactionState() const { return frame_transaction_state; }
        FrameTransactionAbortReason GetFrameTransactionAbortReason() const { return frame_transaction_abort_reason; }
        FrameSyncFallbackReason GetFrameSyncFallbackReason() const { return frame_sync_fallback_reason; }
        /// 本帧是否已作废：作废帧的跨帧状态一律不得发布为 committed。
        bool IsFrameTransactionAborted() const
        {
            return frame_transaction_state == FrameTransactionState::Aborted;
        }

        /// 最近一次 `Execute()`/`ExecutePass()` 失败的分类原因。
        /// 与 `GetFrameTransactionAbortReason()` 的区别：前置条件失败（空 cmd、setup
        /// 未闭合）**不算作废**，但同样需要可断言的结构化归因。
        FrameTransactionAbortReason GetLastAbortReason() const { return last_pass_abort_reason; }

    private:
        enum class PassType : uint8_t
        {
            Compute,
            Graphics
        };

        struct TextureRecord
        {
            ::hgl::render::vulkan::Texture2D *texture = nullptr;
            FramePassResourceState state;
            /// C5：登记时记录的 VkImage 身份。resize/recreate 会让对象上的布局
            /// 与本帧快照脱节，靠它把过期历史判为 UNKNOWN。
            VkImage image_key = VK_NULL_HANDLE;
        };

        struct BufferGroupRecord
        {
            uint32_t key = 0;
        };

        struct BufferStateRecord
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            FramePassResourceState state;
        };

        struct TextureUse
        {
            uint32_t texture_index = 0;
            FramePassResourceState state;
            ::hgl::render::vulkan::SyncImageSubresource range;   ///< 声明的精确范围（S3 起；legacy 为整资源）
            ::hgl::render::vulkan::SyncAccessIntent intent = ::hgl::render::vulkan::SyncAccessIntent::Read;
            bool discard = false;
        };

        struct BufferUse
        {
            uint32_t group_index = 0;
            VkBuffer buffer = VK_NULL_HANDLE;
            VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
            VkAccessFlags2 access = VK_ACCESS_2_NONE;
            uint64_t offset = 0;
            uint64_t size = 0;                   ///< 0 = 到 buffer 末尾（整资源）
            ::hgl::render::vulkan::SyncAccessIntent intent = ::hgl::render::vulkan::SyncAccessIntent::Read;
            bool discard = false;
        };

        struct ScheduledPass
        {
            const char *name = nullptr;
            PassType type = PassType::Compute;
            ::hgl::render::vulkan::IRenderTarget *render_target = nullptr;
            ::hgl::render::vulkan::RenderPassOptions render_options;
            PassSetupFn setup = nullptr;
            ComputeRecordFn compute_record = nullptr;
            GraphicsRecordFn graphics_record = nullptr;
            void *user_data = nullptr;
            GraphicsBeforeRenderingFn before_rendering = nullptr;
            void *before_rendering_user_data = nullptr;
            uint32_t texture_use_begin = 0;
            uint32_t texture_use_count = 0;
            uint32_t buffer_use_begin = 0;
            uint32_t buffer_use_count = 0;
            uint32_t shadow_texture_use_begin = 0;
            uint32_t shadow_texture_use_count = 0;
            uint32_t shadow_buffer_use_begin = 0;
            uint32_t shadow_buffer_use_count = 0;
        };

        ValueArray<TextureRecord> textures;
        ValueArray<BufferGroupRecord> buffer_groups;
        ValueArray<BufferStateRecord> buffer_states;
        ValueArray<ScheduledPass> passes;
        ValueArray<TextureUse> texture_uses;
        ValueArray<BufferUse> buffer_uses;

        // S3：只喂规划器的影子声明。**不接受** legacy barrier 生成，保证实际命令不变。
        ValueArray<TextureUse> shadow_texture_uses;
        ValueArray<BufferUse> shadow_buffer_uses;

        // S3：原生句柄 → 规划器身份。键用句柄数值，仅作查表；身份由 registry 决定。
        ::hgl::render::vulkan::SyncResourceRegistry sync_registry;
        UnorderedMap<uint64_t, ::hgl::render::vulkan::SyncResourceHandle> texture_handles;
        UnorderedMap<uint64_t, ::hgl::render::vulkan::SyncResourceHandle> buffer_handles;
        UnorderedMap<uint64_t, uint64_t> buffer_sizes;

        bool collecting_setup = false;
        uint32_t active_texture_use_begin = 0;
        uint32_t active_buffer_use_begin = 0;
        uint32_t shadow_texture_use_begin = 0;
        uint32_t shadow_buffer_use_begin = 0;

        // S3 shadow：只算计划，不产生命令。
        ::hgl::render::vulkan::SyncPlanBuilder shadow_builder;
        bool shadow_enabled = false;
        ::hgl::render::vulkan::SyncPlanStatus shadow_status = ::hgl::render::vulkan::SyncPlanStatus::Ok;

        // S4 automatic：附件 barrier 由规划器产生。与 shadow 互斥，auto 优先。
        ::hgl::render::vulkan::SyncPlanBuilder auto_builder;
        bool auto_enabled = false;

        /// O3：无跨队列族转移的 buffer barrier 按 (srcStageMask, dstStageMask)
        /// 合并为 VkMemoryBarrier2；关闭后保留逐资源 VkBufferMemoryBarrier2 便于对拍。
        bool buffer_barrier_merge_enabled = true;

        /// 本帧冻结的同步策略（在 `ResetFrame()` 播种，`Execute()` 只读此值）。
        FrameSyncPolicy frame_sync_policy;
        /// 从调试通道读取一次并写入 `frame_sync_policy`（唯一的通道读取点）。
        void SeedFrameSyncPolicy();

        // C4：同步事务状态（见 FrameTransactionState 注释）。
        FrameTransactionState frame_transaction_state = FrameTransactionState::Idle;
        FrameTransactionAbortReason frame_transaction_abort_reason =
            FrameTransactionAbortReason::None;
        FrameSyncFallbackReason frame_sync_fallback_reason = FrameSyncFallbackReason::None;
        /// ExecutePass 内部记录的具体失败原因，供 Execute 汇总。
        FrameTransactionAbortReason last_pass_abort_reason =
            FrameTransactionAbortReason::None;
        void AbortFrameTransaction(FrameTransactionAbortReason reason);
        /// 批次 C3：核对 automatic 是否覆盖了全部 planner-exclusive 的附件边（台账 §4）。
        FrameSyncFallbackReason AuditAutomaticScope() const;
        /// 批次 C5：本帧无法由帧快照证明布局的附件次数（UNKNOWN 证据缺口）。
        uint32_t attachment_layout_unknown_count = 0u;
        /// 批次 C2：影子计划被要求写入命令缓冲的次数（零注入不变量，应恒为 0）。
        uint32_t shadow_injection_refusals = 0u;
        ::hgl::render::vulkan::SyncPlanStatus auto_status = ::hgl::render::vulkan::SyncPlanStatus::Ok;
        /// auto 计划里每条 barrier 对应的 pass（与 auto_builder.GetBarriers() 对齐）。
        ValueArray<uint32_t> auto_barrier_pass;
        /// 本帧被 automatic 接管的附件 texture_index（其余仍走 legacy）。
        ValueArray<uint32_t> auto_attachment_index;

        bool BuildShadowPlan();
        bool BuildAutomaticPlan();
        /// 取某 pass 在 auto 计划里的 image/buffer barrier 并提交；返回 false 表示失败。
        bool ApplyAutomaticBarriers(::hgl::render::vulkan::RenderCmdBuffer *cmd, uint32_t pass_index);
        bool IsAutoAttachment(uint32_t texture_index) const;

        // S4：附件跨帧收尾布局。automatic 模式的显式初态来源，**不**读 legacy 覆盖态。
        // R2：has_final/has_history 表达的是「已随成功的 queue submit 发布」的事实
        //（committed 层）；帧内录制写 pending 层，只有 queue submit 成功才合并进来，
        // 提交失败/未发布则丢弃 pending 并把被触及的 committed 项显式置为无历史。
        struct AttachmentFrameState
        {
            VkImageLayout final_layout = VK_IMAGE_LAYOUT_UNDEFINED;
            uint32_t      has_final    = 0;   ///< 0 = 尚无历史（首帧/新资源/已失效）
            VkImageLayout declared_initial = VK_IMAGE_LAYOUT_UNDEFINED; ///< TrackTexture 时调用方声明
        };
        ValueArray<AttachmentFrameState> attachment_states;
        ValueArray<AttachmentFrameState> pending_attachment_states;

        void EnsureAttachmentSlot(uint32_t texture_index);
        void EnsurePendingAttachmentSlot(uint32_t texture_index);

        // S5：buffer 跨帧收尾状态。HZB 有跨帧读写交替（HZBFinal 写 → 下帧 EarlyCull 读），
        // 因此不能像 cull buffer 那样简单 discard。**不**读 legacy buffer_states。
        struct BufferFrameState
        {
            VkPipelineStageFlags2 stage       = VK_PIPELINE_STAGE_2_NONE;
            VkAccessFlags2        access      = VK_ACCESS_2_NONE;
            uint32_t              has_history = 0;   ///< 0 = 首帧/新资源
        };
        UnorderedMap<uint64_t, BufferFrameState> buffer_frame_states;
        UnorderedMap<uint64_t, BufferFrameState> pending_buffer_frame_states;

        /// pending 层是否有内容（attachment 或 buffer 任一被本帧触及）。
        bool has_pending_state = false;
        void ClearPendingState();

        static FramePassResourceState InitialTextureState(VkImageLayout layout);
        ::hgl::render::vulkan::SyncImageSubresource DefaultImageRange(uint32_t texture_index) const;
        int FindBufferState(VkBuffer buffer) const;

        /// R4-pre-c：公开只读游标的实现（见 `GetBufferUseIdentity` 的口径说明）。
        /// 只做 `buffer_handles`/`sync_registry` 查询，不注册、不改状态。
        void BindSyncIdentityDomainOnce();

        bool BufferUseIdentity(const ValueArray<BufferUse> &uses, uint32_t use_index,
                               ::hgl::render::vulkan::ResourceIdentity &out_identity, bool &is_write) const;

        /// S3：登记/复用图片身份；失败返回无效 handle。
        ::hgl::render::vulkan::SyncResourceHandle EnsureTextureHandle(uint32_t texture_index);
        bool AddPass(ScheduledPass &pass);
        bool ExecutePass(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                         const ScheduledPass &pass,
                         uint32_t pass_index,
                         bool finalize_target);
        bool ApplyPassResources(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                const ScheduledPass &pass,
                                uint32_t pass_index);

        /// S6：把本 pass 的 use 声明写进 ::hgl::render::vulkan::SyncTrace（§4.1 `use` 事件）。
        /// 只在帧作用域内调用；关闭态为空操作。不改变任何同步决策。
        void RecordPassUses(const ScheduledPass &pass, uint32_t pass_index);

    public:
        /// 布局 → 初始 stage/access 的唯一映射。S4 显式初态与 legacy 共用，保证两边同源。
        static FramePassResourceState MapLayoutToState(VkImageLayout layout);

        /// S5：访问掩码是否只含读位。DeclareShadowBufferRead 用它拒绝误带的写位。
        static bool IsReadOnlyAccess(VkAccessFlags2 access);
        /// S5：把 (byte_size, offset, size) 归一化成 [offset, offset+resolved)。越界/零长返回 false。
        static bool ResolveBufferRange(uint64_t byte_size,uint64_t offset,uint64_t size,
                                       uint64_t &resolved_offset,uint64_t &resolved_size);

        FramePassScheduler() = default;
        /// 析构只解除本调度器自己的 trace 身份绑定（所有者令牌），不影响其他调度器。
        ~FramePassScheduler();

        /// R7：把 barrier 身份解析器绑定到本调度器的 registry（所有者=this）。录制线程调用；
        /// 世界切换时新调度器覆盖绑定，旧调度器析构不会清掉新绑定。
        void AttachSyncTraceIdentity();
        /// 仅当本调度器是当前绑定所有者时解除绑定并卸载解析器；否则空操作。
        void DetachSyncTraceIdentity();

        /// S3：登记/复用 buffer 身份。size 不一致时重建该身份（代际递增）。
        /**
         * 登记/复用一条 buffer 的同步身份。
         *
         * `authority_identity`：调用方从生产者（`::hgl::render::vulkan::Buffer`/`::hgl::render::vulkan::BufferOwner`）拿到的
         * **本体身份**。只持有原生 `VkBuffer` 的声明传空 ⇒ 该资源身份未知，覆盖
         * 游标会拒绝它，不会被同步规划身份顶替。
         *
         * 已是合法登记且尺寸一致时，未知身份可在获得生产者证据后升级；若本体身份
         * 与已有证据不同，则重建同步登记，以处理 native handle 复用后的新生命周期。
         * 没有新证据时不会把已知身份降级。
         */
        ::hgl::render::vulkan::SyncResourceHandle EnsureBufferHandle(VkBuffer buffer, uint64_t byte_size,
                                                     const ::hgl::render::vulkan::ResourceIdentity &authority_identity = ::hgl::render::vulkan::ResourceIdentity());

        void ResetFrame();
        void SetBufferBarrierMergeEnabled(bool enabled) { buffer_barrier_merge_enabled = enabled; }
        bool IsBufferBarrierMergeEnabled() const { return buffer_barrier_merge_enabled; }
        void ClearTrackedResources();
        /// 设备重建：作废全部已登记身份（代际提升），并清空映射。
        void NotifyDeviceRecreated();
        /// R2：帧末按**实际 queue submit 结果**发布跨帧状态。
        /// - queue_submitted_ok=true：pending 合并进 committed（GPU 已接收这些转换/访问）。
        /// - false（录制中止、submit 失败、未知）：丢弃 pending，并把被触及的
        ///   committed 项显式置为「无历史」——下一帧退回声明初态/UNKNOWN，
        ///   绝不消费未提交的状态。提交成功≠GPU 完成；跨提交排序由 barrier/lane 保证。
        void PublishCommittedState(bool queue_submitted_ok);
        /// 帧内是否还有未发布的 pending 状态（BeginFrame 安全网用它判断上一帧异常退出）。
        bool HasUnpublishedState() const { return has_pending_state; }
        /// 只读访问器，供诊断与测试；不参与同步决策。
        const ::hgl::render::vulkan::SyncResourceRegistry &GetSyncRegistry() const { return sync_registry; }

        /**
         * R3-D（§4.6）：只读枚举本帧已声明的 texture use，供上层把这些租约**建议性**
         * 并入帧主事务（`::hgl::render::vulkan::SwapchainRenderTarget::MergeAdvisoryLeases`）。
         *
         * 口径：索引是 `texture_uses` 的扁平下标（跨 pass 累加，同一纹理会出现多次，
         * 由事务侧按键去重成 `Already`）。这里**只读**：不产生命令、不改变 barrier、
         * 不参与任何同步决策；影子/legacy 模式下读到的都是同一份声明层。
         */
        uint32_t GetTextureUseCount() const { return (uint32_t)texture_uses.GetCount(); }
        ::hgl::render::vulkan::Texture2D *GetTextureUseTexture(uint32_t use_index) const
        {
            if(use_index>=(uint32_t)texture_uses.GetCount())
                return nullptr;
            const uint32_t idx = texture_uses[use_index].texture_index;
            if(idx>=(uint32_t)textures.GetCount())
                return nullptr;
            return textures[idx].texture;
        }

        /// R4-pre-c（§4.6 覆盖增量）：同上口径，但枚举的是 **buffer use** 的同步身份。
        ///
        /// legacy（`buffer_uses`）与影子（`shadow_buffer_uses`）两张表都提供只读游标：
        /// 两者描述的都是本帧真实发生的访问，只是产 barrier 的方式不同，事务侧需要的是
        /// 「这一帧到底动了哪些 buffer」。
        ///
        /// 与纹理版的差异（务必按此口径审计）：这里返回的是 `::hgl::render::vulkan::SyncResourceRegistry` 的
        /// 稳定身份 `(owner_id, generation)`，与 `::hgl::render::vulkan::SyncTrace` 里 use 记录的归因同源
        /// （见 `RecordPassUses` 的 `emit_buffer`）。**只查不注册**：身份尚未登记的项
        /// 返回 false，事务侧就不覆盖它——不在读取路径上改注册状态，才能保持
        /// 「同一输入序列 → 同一身份序列」的可复现性；这类 buffer 依旧照常产 barrier，
        /// 只是无法用稳定键归并。`is_write` 由访问意图推出（读写按写计，保守）。
        uint32_t GetBufferUseCount() const { return (uint32_t)buffer_uses.GetCount(); }
        bool GetBufferUseIdentity(uint32_t use_index, ::hgl::render::vulkan::ResourceIdentity &out_identity,
                                  bool &is_write) const
        {
            return BufferUseIdentity(buffer_uses, use_index, out_identity, is_write);
        }
        bool GetShadowBufferUseIdentity(uint32_t use_index, ::hgl::render::vulkan::ResourceIdentity &out_identity,
                                        bool &is_write) const
        {
            return BufferUseIdentity(shadow_buffer_uses, use_index, out_identity, is_write);
        }

        FramePassTextureHandle TrackTexture(::hgl::render::vulkan::Texture2D *texture);
        FramePassTextureHandle TrackTexture(::hgl::render::vulkan::Texture2D *texture,
                                            VkImageLayout initial_layout);
        FramePassBufferGroupHandle TrackBufferGroup(uint32_t group_key);

        bool UseTexture(FramePassTextureHandle texture,
                        VkPipelineStageFlags2 stage,
                        VkAccessFlags2 access,
                        VkImageLayout layout);
        /// S3：带精确范围的声明。range 里 aspect/mip/layer 必须属于该纹理。
        bool UseTexture(FramePassTextureHandle texture,
                        VkPipelineStageFlags2 stage,
                        VkAccessFlags2 access,
                        VkImageLayout layout,
                        const ::hgl::render::vulkan::SyncImageSubresource &range,
                        bool discard = false);

        bool UseBufferGroup(FramePassBufferGroupHandle group,
                            VkBuffer buffer,
                            VkPipelineStageFlags2 stage,
                            VkAccessFlags2 access);
        bool UseBufferGroup(FramePassBufferGroupHandle group,
                            VkBuffer buffer,
                            uint64_t offset,
                            uint64_t size,
                            VkPipelineStageFlags2 stage,
                            VkAccessFlags2 access);
        /// size 由 ::hgl::render::vulkan::Buffer::GetBufferSize() 归一化；offset + size 超界直接失败。
        bool UseBufferGroup(FramePassBufferGroupHandle group,
                            ::hgl::render::vulkan::Buffer *buffer,
                            uint64_t offset,
                            uint64_t size,
                            VkPipelineStageFlags2 stage,
                            VkAccessFlags2 access);

        // ── S3 影子声明：只进规划器，不产生 legacy barrier ──────────────────
        bool DeclareShadowTexture(FramePassTextureHandle texture,
                                  VkPipelineStageFlags2 stage,
                                  VkAccessFlags2 access,
                                  VkImageLayout layout,
                                  const ::hgl::render::vulkan::SyncImageSubresource &range,
                                  bool discard = false);
        bool DeclareShadowBuffer(::hgl::render::vulkan::Buffer *buffer,
                                 uint64_t offset,
                                 uint64_t size,
                                 VkPipelineStageFlags2 stage,
                                 VkAccessFlags2 access,
                                 bool discard = false);
        /// 非 ::hgl::render::vulkan::Buffer 的资源（如 ::hgl::render::vulkan::IndirectMeshTaskBuffer）用这个入口，容量由调用方给出。
        bool DeclareShadowBuffer(VkBuffer buffer,
                                 uint64_t byte_size,
                                 uint64_t offset,
                                 uint64_t size,
                                 VkPipelineStageFlags2 stage,
                                 VkAccessFlags2 access,
                                 bool discard = false);
        /// S5：纯读声明（HZB 等经 device-address 隐式读的资源）。只进规划器，不产生 legacy barrier。
        bool DeclareShadowBufferRead(::hgl::render::vulkan::Buffer *buffer,
                                     uint64_t offset,
                                     uint64_t size,
                                     VkPipelineStageFlags2 stage,
                                     VkAccessFlags2 access);
        bool DeclareShadowBufferRead(VkBuffer buffer,
                                     uint64_t byte_size,
                                     uint64_t offset,
                                     uint64_t size,
                                     VkPipelineStageFlags2 stage,
                                     VkAccessFlags2 access);
        uint32_t GetShadowTextureUseCount() const { return static_cast<uint32_t>(shadow_texture_uses.GetCount()); }
        uint32_t GetShadowBufferUseCount() const { return static_cast<uint32_t>(shadow_buffer_uses.GetCount()); }

        // ── S3 shadow 结果（只读；仅供对照与诊断） ──────────────────────────
        bool IsShadowPlanningEnabled() const { return shadow_enabled; }
        ::hgl::render::vulkan::SyncPlanStatus GetShadowPlanStatus() const { return shadow_status; }
        const ValueArray<::hgl::render::vulkan::SyncPlanBarrier> &GetShadowPlanBarriers() const
        {
            return shadow_builder.GetBarriers();
        }
        const ValueArray<::hgl::render::vulkan::SyncPlanFailure> &GetShadowPlanFailures() const
        {
            return shadow_builder.GetFailures();
        }
        const char *GetPassName(uint32_t pass_index) const
        {
            return pass_index<static_cast<uint32_t>(passes.GetCount()) ? passes[pass_index].name : nullptr;
        }
        uint32_t GetPassCount() const { return static_cast<uint32_t>(passes.GetCount()); }
        bool IsPassCompute(uint32_t pass_index) const
        {
            return pass_index<static_cast<uint32_t>(passes.GetCount())
                && passes[pass_index].type==PassType::Compute;
        }

        // ── S4：附件跨帧布局（显式初态来源） ───────────────────────────────
        /// 帧末回写该附件本帧的收尾布局（swapchain=PRESENT_SRC，offscreen=SHADER_READ_ONLY）。
        void NoteAttachmentFinalLayout(FramePassTextureHandle texture, VkImageLayout layout);
        /// 查询已知收尾布局；首帧/新资源返回 false。
        bool GetAttachmentFinalLayout(FramePassTextureHandle texture, VkImageLayout &layout) const;

        /**
         * C5：以**帧快照**解析附件当前布局（闭合台账缺口 G2）。
         *
         * 查找顺序：本帧 pending 收尾 → 已发布（且提交成功）的 committed 收尾 →
         * 首次登记时声明的初态。对象的 `GetImageLayout()` 不再被当作帧内事实：
         * resize / recreate 会让它与本帧已发出的屏障脱节。
         *
         * 返回 false 表示没有可证明的来源（未跟踪、无历史且无声明、或 VkImage 已换代），
         * 此时调用方必须显式声明 UNDEFINED（丢弃语义），并计入 UNKNOWN 计数。
         */
        bool GetAttachmentFrameLayout(::hgl::render::vulkan::Texture2D *texture, VkImageLayout &layout);

        /// 本帧「附件布局无法由帧快照证明」的次数（UNKNOWN 证据缺口，供测试与诊断读取）。
        uint32_t GetAttachmentLayoutUnknownCount() const { return attachment_layout_unknown_count; }

        /// C2：影子计划被要求落到命令缓冲的次数，**必须恒为 0**（影子模式零注入不变量）。
        uint32_t GetShadowInjectionRefusalCount() const { return shadow_injection_refusals; }
        /// C2：影子规划器本帧产出的屏障数（对照分母，不参与任何执行决策）。
        uint32_t GetShadowPlanBarrierCount() const { return static_cast<uint32_t>(shadow_builder.GetBarriers().GetCount()); }
        uint32_t GetShadowPlanFailureCount() const { return static_cast<uint32_t>(shadow_builder.GetFailures().GetCount()); }
        /// 显式初态：有历史用历史收尾布局，否则用调用方声明的 initial_layout。
        /// 输出与 legacy 同一套 stage/access 推导（InitialTextureState），但**不**读 record.state。
        bool GetAttachmentInitialState(FramePassTextureHandle texture,
                                       VkImageLayout declared_initial_layout,
                                       FramePassResourceState &state) const;

        // ── S5：buffer 跨帧状态（HZB 依赖的显式初态来源） ──────────────────
        /// 帧末回写 buffer 收尾 stage/access。
        void NoteBufferFinalLayout(::hgl::render::vulkan::Buffer *buffer,
                                   VkPipelineStageFlags2 stage,
                                   VkAccessFlags2 access);
        void NoteBufferFinalLayout(VkBuffer buffer,
                                   VkPipelineStageFlags2 stage,
                                   VkAccessFlags2 access);
        /// 查询已知收尾状态；首帧/新资源返回 false。
        bool GetBufferFinalLayout(VkBuffer buffer,
                                  VkPipelineStageFlags2 &stage,
                                  VkAccessFlags2 &access) const;

        bool AddComputePass(const char *name,
                            PassSetupFn setup,
                            ComputeRecordFn record,
                            void *user_data = nullptr);
        bool AddGraphicsPass(const char *name,
                             ::hgl::render::vulkan::IRenderTarget *render_target,
                             const ::hgl::render::vulkan::RenderPassOptions &options,
                             PassSetupFn setup,
                             GraphicsRecordFn record,
                             void *user_data = nullptr,
                             GraphicsBeforeRenderingFn before_rendering = nullptr,
                             void *before_rendering_user_data = nullptr);

        bool Execute(::hgl::render::vulkan::RenderCmdBuffer *cmd);

        static bool BuildTextureBarrier(VkImage image,
                                        const FramePassResourceState &before,
                                        const FramePassResourceState &after,
                                        const VkImageSubresourceRange &range,
                                        VkImageMemoryBarrier2 &barrier);
        static bool BuildBufferBarrier(VkBuffer buffer,
                                       const FramePassResourceState &before,
                                       VkPipelineStageFlags2 dst_stage,
                                       VkAccessFlags2 dst_access,
                                       VkBufferMemoryBarrier2 &barrier);
    };
}

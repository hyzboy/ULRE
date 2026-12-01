#pragma once

#include<hgl/type/ValueArray.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/vk/VKCommandBuffer.h>
#include<hgl/vk/VKRenderTarget.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/vk/SyncPlan.h>
#include<hgl/vk/SyncResourceRegistry.h>

namespace hgl::graph { class DeviceBuffer; }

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
        using ComputeRecordFn = bool (*)(graph::RenderCmdBuffer *, void *);
        using GraphicsRecordFn = bool (*)(graph::RenderCmdBuffer *, void *);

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

    private:
        enum class PassType : uint8_t
        {
            Compute,
            Graphics
        };

        struct TextureRecord
        {
            graph::Texture2D *texture = nullptr;
            FramePassResourceState state;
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
            graph::SyncImageSubresource range;   ///< 声明的精确范围（S3 起；legacy 为整资源）
            graph::SyncAccessIntent intent = graph::SyncAccessIntent::Read;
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
            graph::SyncAccessIntent intent = graph::SyncAccessIntent::Read;
            bool discard = false;
        };

        struct ScheduledPass
        {
            const char *name = nullptr;
            PassType type = PassType::Compute;
            graph::IRenderTarget *render_target = nullptr;
            graph::RenderPassOptions render_options;
            PassSetupFn setup = nullptr;
            ComputeRecordFn compute_record = nullptr;
            GraphicsRecordFn graphics_record = nullptr;
            void *user_data = nullptr;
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
        graph::SyncResourceRegistry sync_registry;
        UnorderedMap<uint64_t, graph::SyncResourceHandle> texture_handles;
        UnorderedMap<uint64_t, graph::SyncResourceHandle> buffer_handles;
        UnorderedMap<uint64_t, uint64_t> buffer_sizes;

        bool collecting_setup = false;
        uint32_t active_texture_use_begin = 0;
        uint32_t active_buffer_use_begin = 0;
        uint32_t shadow_texture_use_begin = 0;
        uint32_t shadow_buffer_use_begin = 0;

        // S3 shadow：只算计划，不产生命令。
        graph::SyncPlanBuilder shadow_builder;
        bool shadow_enabled = false;
        graph::SyncPlanStatus shadow_status = graph::SyncPlanStatus::Ok;

        // S4 automatic：附件 barrier 由规划器产生。与 shadow 互斥，auto 优先。
        graph::SyncPlanBuilder auto_builder;
        bool auto_enabled = false;

        /// 本帧冻结的同步策略（在 `ResetFrame()` 播种，`Execute()` 只读此值）。
        FrameSyncPolicy frame_sync_policy;
        /// 从调试通道读取一次并写入 `frame_sync_policy`（唯一的通道读取点）。
        void SeedFrameSyncPolicy();
        graph::SyncPlanStatus auto_status = graph::SyncPlanStatus::Ok;
        /// auto 计划里每条 barrier 对应的 pass（与 auto_builder.GetBarriers() 对齐）。
        ValueArray<uint32_t> auto_barrier_pass;
        /// 本帧被 automatic 接管的附件 texture_index（其余仍走 legacy）。
        ValueArray<uint32_t> auto_attachment_index;

        bool BuildShadowPlan();
        bool BuildAutomaticPlan();
        /// 取某 pass 在 auto 计划里的 image/buffer barrier 并提交；返回 false 表示失败。
        bool ApplyAutomaticBarriers(graph::RenderCmdBuffer *cmd, uint32_t pass_index);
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
        graph::SyncImageSubresource DefaultImageRange(uint32_t texture_index) const;
        int FindBufferState(VkBuffer buffer) const;

        /// S3：登记/复用图片身份；失败返回无效 handle。
        graph::SyncResourceHandle EnsureTextureHandle(uint32_t texture_index);
        bool AddPass(ScheduledPass &pass);
        bool ExecutePass(graph::RenderCmdBuffer *cmd,
                         const ScheduledPass &pass,
                         uint32_t pass_index,
                         bool finalize_target);
        bool ApplyPassResources(graph::RenderCmdBuffer *cmd,
                                const ScheduledPass &pass,
                                uint32_t pass_index);

        /// S6：把本 pass 的 use 声明写进 SyncTrace（§4.1 `use` 事件）。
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
        graph::SyncResourceHandle EnsureBufferHandle(VkBuffer buffer, uint64_t byte_size);

        void ResetFrame();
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
        const graph::SyncResourceRegistry &GetSyncRegistry() const { return sync_registry; }

        FramePassTextureHandle TrackTexture(graph::Texture2D *texture);
        FramePassTextureHandle TrackTexture(graph::Texture2D *texture,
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
                        const graph::SyncImageSubresource &range,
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
        /// size 由 DeviceBuffer::GetBufferSize() 归一化；offset + size 超界直接失败。
        bool UseBufferGroup(FramePassBufferGroupHandle group,
                            graph::DeviceBuffer *buffer,
                            uint64_t offset,
                            uint64_t size,
                            VkPipelineStageFlags2 stage,
                            VkAccessFlags2 access);

        // ── S3 影子声明：只进规划器，不产生 legacy barrier ──────────────────
        bool DeclareShadowTexture(FramePassTextureHandle texture,
                                  VkPipelineStageFlags2 stage,
                                  VkAccessFlags2 access,
                                  VkImageLayout layout,
                                  const graph::SyncImageSubresource &range,
                                  bool discard = false);
        bool DeclareShadowBuffer(graph::DeviceBuffer *buffer,
                                 uint64_t offset,
                                 uint64_t size,
                                 VkPipelineStageFlags2 stage,
                                 VkAccessFlags2 access,
                                 bool discard = false);
        /// 非 DeviceBuffer 的资源（如 IndirectMeshTaskBuffer）用这个入口，容量由调用方给出。
        bool DeclareShadowBuffer(VkBuffer buffer,
                                 uint64_t byte_size,
                                 uint64_t offset,
                                 uint64_t size,
                                 VkPipelineStageFlags2 stage,
                                 VkAccessFlags2 access,
                                 bool discard = false);
        /// S5：纯读声明（HZB 等经 device-address 隐式读的资源）。只进规划器，不产生 legacy barrier。
        bool DeclareShadowBufferRead(graph::DeviceBuffer *buffer,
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
        graph::SyncPlanStatus GetShadowPlanStatus() const { return shadow_status; }
        const ValueArray<graph::SyncPlanBarrier> &GetShadowPlanBarriers() const
        {
            return shadow_builder.GetBarriers();
        }
        const ValueArray<graph::SyncPlanFailure> &GetShadowPlanFailures() const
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
        /// 显式初态：有历史用历史收尾布局，否则用调用方声明的 initial_layout。
        /// 输出与 legacy 同一套 stage/access 推导（InitialTextureState），但**不**读 record.state。
        bool GetAttachmentInitialState(FramePassTextureHandle texture,
                                       VkImageLayout declared_initial_layout,
                                       FramePassResourceState &state) const;

        // ── S5：buffer 跨帧状态（HZB 依赖的显式初态来源） ──────────────────
        /// 帧末回写 buffer 收尾 stage/access。
        void NoteBufferFinalLayout(graph::DeviceBuffer *buffer,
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
                             graph::IRenderTarget *render_target,
                             const graph::RenderPassOptions &options,
                             PassSetupFn setup,
                             GraphicsRecordFn record,
                             void *user_data = nullptr);

        bool Execute(graph::RenderCmdBuffer *cmd);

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

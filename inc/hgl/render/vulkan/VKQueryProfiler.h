#pragma once

// ============================================================================
// GpuQueryProfiler —— 引擎内嵌 GPU 帧级查询采样器（Stage 1：Vulkan QueryPool）
//
// 采样内容（每个 dynamic-rendering pass 一对）：
//   * Timestamp 查询：TOP_OF_PIPE / BOTTOM_OF_PIPE 各一次 vkCmdWriteTimestamp，
//     差值 × properties.limits.timestampPeriod ⇒ 该 pass 的 GPU 耗时（ns）。
//   * Pipeline Statistics 查询：BeginRendering 前 reset+begin、EndRendering 后 end，
//     统计 VS/裁剪/光栅/FS/CS/Task/Mesh 的调用计数（需 pipelineStatisticsQuery 特性）。
//
// 生命周期：环状 kFrameSlots 帧槽位；swapchain Submit 视为帧边界（FrameSubmitted(queue, token)
// 收下 Queue::Submit 交回的 GpuSubmissionToken 作为本帧的完成凭据），之后在 Collect()
// 里以**非阻塞** availability 轮询回收最老在飞帧，写入历史环形缓冲，
// 供上层（FrameDebugger / DebugBridge / MCP）读取。Queue::SubmitDetailed 为每个 pass
// 绑定真实提交凭据；帧边界和全部 pass 提交均完成后才复用槽位。
// 复位由下一轮录制的 vkCmdResetQueryPool 执行，回收阶段不做 host reset。
// 无 STL、无每帧新分配（槽位与池均在 Init 一次性建）。
//
// 完成凭据（R1-E）：IsSubmissionComplete() 先查设备级 SubmissionTracker（按 token 的
// queue_instance/device_generation/submit_serial/fence_index 判定），仅当 tracker 缺失时
// 才回退到 queue 包装对象。因此队列包装被销毁/遗忘后，在飞帧仍可凭 tracker 记录正常回收，
// 不再有「teardown 期卡住」的隐患。
//
// 回收保底（P1）：带 availability 的读取在 VK_NOT_READY 时仍给出逐查询可用位，
// 因此单帧在 kMaxCollectAttempts 次轮询后强制回收「可用子集」（partial 帧，
// 计 dropped_pass_count），不再让一个永不就绪的查询阻塞整个历史队列头部。
//
// 线程口径：PassBegin/PassEnd/FrameSubmitted 均在录制/提交线程（主渲染线程）调用；
// 历史读取同样发生在主线程（Bridge 的请求在服务端队列中由主线程 pump 执行）。
// GpuSubmissionToken 是纯值对象（不持有指针），槽位里存副本即可，跨线程与跨包装对象生命周期安全。
// ============================================================================

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VKSubmissionToken.h>
#include<hgl/type/String.h>
#include<hgl/sync/Mutex.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/VkContractAliases.h>
#include<hgl/render/vulkan/VKQueryCapabilities.h>
#include<hgl/render/vulkan/VKQueryBudget.h>

namespace hgl::render::vulkan
{

class Device;
class Queue;
class SubmissionTracker;

class GpuQueryProfiler
{
    OBJECT_LOGGER

public:

    /// 统计计数器类型（与请求的 statistic 位一一对应；结果映射按位序动态计算）
    /// 注意：引擎主绘制路径是 mesh shader —— VUID-vkCmdDrawMeshTasks*-pipelineStatistics-07076
    /// 禁止活跃统计查询池含 INPUT_ASSEMBLY/VERTEX/GEOMETRY/CLIPPING/TESSELLATION 位，
    /// 因此本池只请求与之兼容的 FS/CS/Task/Mesh 计数器。
    enum StatType
    {
        StatFragmentShaderInvocations = 0,
        StatComputeShaderInvocations,
        StatTaskShaderInvocations,
        StatMeshShaderInvocations,
        StatCount
    };

    static const char *GetStatName(StatType type);

    /// 帧槽环深度 / 单帧 pass 上限 / 历史保留帧数
    static const uint32_t kFrameSlots        = 8;
    static const uint32_t kMaxPassesPerFrame = 32;
    static const uint32_t kMaxScopesPerFrame = 64;
    static const uint32_t kHistoryFrames     = 16;

    /// 单帧回收轮询上限（每次 Collect 对全部在飞槽各记一次尝试）。超限后强制回收可用子集并出队，
    /// 保证队头永不因个别查询缺失而无限滞留；必须小于 kFrameSlots，确保槽在 write_slot
    /// 回绕前已被回收/退休，不会出现「环已满却仍在等队头」的连环丢样。
    static const uint32_t kMaxCollectAttempts = kFrameSlots - 1;

    /// 单个 pass 的已回收指标
    struct PassMetric
    {
        AnsiString name;
        uint32_t width  = 0;
        uint32_t height = 0;
        double gpu_ms   = 0.0;      ///<timestamp 差值换算（无有效结果时为 -1）
        uint64_t stats[StatCount];
        bool has_stats = false;

        PassMetric(){ for(uint32_t i=0;i<StatCount;i++) stats[i]=0; }
    };

    struct ScopeMetric
    {
        uint32_t metric_id = 0;
        uint64_t correlation = 0;
        double gpu_ms = -1.0;
        bool valid = false;
    };

    /// 一帧的已回收指标集合
    struct FrameMetric
    {
        uint64_t frame_id = 0;
        uint64_t profile_session = 0;
        uint64_t profile_frame = 0;
        uint32_t pass_count = 0;
        double total_gpu_ms = 0.0;
        bool partial = false;             ///< 重试超限后强收的可用子集
        uint32_t dropped_pass_count = 0;  ///< 本帧因查询不可用而丢弃的 pass 数
        uint32_t scope_count = 0;
        uint32_t dropped_scope_count = 0;
        PassMetric passes[kMaxPassesPerFrame];
        ScopeMetric scopes[kMaxScopesPerFrame];
    };

    /// BuildFrameMetric 的 pass 描述（公开纯函数的入参，不暴露内部槽位布局）
    struct PassDesc
    {
        const char *name   = nullptr;
        uint32_t width     = 0;
        uint32_t height    = 0;
        bool has_stats     = false;   ///< 本 pass 是否请求了 statistics 查询
        uint32_t timestamp_valid_bits = 0; ///< 0=使用 BuildFrameMetric 的统一能力参数
    };

    /// 纯函数（不触碰设备）：从一次 vkGetQueryPoolResults 读回的缓冲装配 FrameMetric。
    /// ts_buf 布局：每 pass 4 个 u64（t0, t0_avail, t1, t1_avail）；
    /// st_buf 布局：每 pass (stats_result_count+1) 个 u64，无统计池传 nullptr。
    /// timestamp 可用位为 0 的 pass 被跳过（其余保持录制顺序），返回写入的 pass 数；
    /// stats 仅在可用位非 0 时填充（否则保持 has_stats=false，不阻塞也不丢弃 timestamp）。
    /// out.dropped_pass_count = pass_count - 返回值；out.partial 不由本函数置位。
    static uint32_t BuildFrameMetric(const uint64_t *ts_buf,const uint64_t *st_buf,
        const PassDesc *descs,uint32_t pass_count,uint32_t stats_result_count,
        const uint32_t *stats_result_map,double timestamp_period_ns,
        uint64_t frame_id,FrameMetric &out,uint32_t timestamp_valid_bits = 64u);

public: // 生命周期（单活动实例：一个渲染设备一份）

    /// 在渲染设备创建后调用；创建 QueryPool 成功即开始采样。失败不致命（空转）。
    static GpuQueryProfiler *Create(Device *device);
    static void DestroyActive();
    static GpuQueryProfiler *GetActive(){return active;}

    /// 关闭/开启记录（池保留；关闭时 PassBegin/PassEnd 直接空转）
    void SetEnabled(bool on){enabled=on;}
    bool IsEnabled()const{return enabled;}

    bool IsStatsSupported()const{return stats_pool!=VK_NULL_HANDLE;}
    double GetTimestampPeriodNs()const{return timestamp_period_ns;}
    uint32_t GetTimestampValidBits()const{return timestamp_valid_bits;}
    bool IsTimestampSupported()const{return timestamp_valid_bits!=0 && timestamp_period_ns>0.0;}
    bool HasHostQueryReset()const{return host_query_reset;}
    bool HasPipelineStatistics()const{return pipeline_statistics_supported;}
    bool IsScopeSupported()const{return IsScopePoolAvailable() && IsTimestampSupported();}
    uint32_t GetScopeCapacity()const{return kMaxScopesPerFrame;}

    /// Reserves/resets this frame slot's timestamp scope partition before recording inner scopes.
    /// Must be called outside an active render scope; returns false if the slot/partition is unavailable.
    bool BeginScopeRecording(VkCommandBuffer cb);

    /// Explicit logical frame identity (works with or without a swapchain/Present).
    bool BeginLogicalFrame(uint64_t session, uint64_t frame);
    bool SealLogicalFrame(Queue *queue, const GpuSubmissionToken &token, bool has_submission = true);
    bool AbortLogicalFrame();
    bool HasPendingLogicalFrame() const { return pending_logical_key; }

    struct GpuScopeHandle
    {
        uint64_t generation = 0;
        uint32_t slot = 0;
        uint32_t scope = 0;
        bool IsValid() const { return generation != 0 && scope < kMaxScopesPerFrame; }
    };

    /// Records an inner timestamp pair. It never resets queries and never creates pipeline statistics.
    GpuScopeHandle BeginGpuScope(VkCommandBuffer cb, uint32_t metric_id, uint64_t correlation = 0);
    bool EndGpuScope(const GpuScopeHandle &handle, VkCommandBuffer cb);
    /// Releases only a recording that is proven never submitted. Submitted/ambiguous data stays quarantined.
    bool CancelUnsubmittedRecording();
    uint64_t GetSubmittedFrameCount()const{return frame_counter;}
    const char *GetDeviceName()const{return device_name;}

public: // 录制钩子（RenderCmdBuffer 调用；无活动实例/未使能时安全空转）

    /// pass 开始：写首 timestamp、（可选）reset+begin statistics 查询
    void PassBegin(VkCommandBuffer cb,const char *name,uint32_t width,uint32_t height);

    /// pass 结束：end statistics、写末 timestamp。与同一命令缓冲最近未闭合的 PassBegin 配对。
    void PassEnd(VkCommandBuffer cb);

    /// 帧边界：swapchain Submit 成功后调用，交回本次提交的真实凭据。
    /// 此凭据仅证明帧边界提交，不替代独立 compute/offscreen pass 的提交凭据。
    /// token 必须来自 Queue::Submit() 的输出参数（禁止事后用
    /// GetSubmitCount()/GetLastSubmittedFenceIndex() 组装）；无效 token 意味着
    /// 本帧没有任何完成证据，其查询槽只能安全丢样，绝不 host reset 在飞查询。
    bool FrameSubmitted(Queue *queue,const GpuSubmissionToken &token);

    /// Queue 的统一成功提交入口调用；按命令缓冲绑定当前槽内各 pass 的真实凭据。
    void CommandBufferSubmitted(VkCommandBuffer cb,Queue *queue,const GpuSubmissionToken &token);

    /// 非阻塞回收：轮询最老在飞帧的 availability，完成帧写入历史环并释放槽位。
    void Collect();

public: // 结果读取

    uint32_t GetHistoryCount()const{return history_count;}
    /// index 0 = 最旧保留帧
    const FrameMetric *GetHistory(uint32_t index)const;
    const FrameMetric *GetLatestFrame()const;
    bool GetLatestFrameSnapshot(FrameMetric &snapshot)const;
    uint32_t GetHistorySnapshot(FrameMetric *snapshots,uint32_t max_count)const;
    bool GetFrameByKey(uint64_t session,uint64_t frame,FrameMetric &snapshot)const;

public: // 回收状态观测与提交队列接入（物理槽退休的完成证据来源）
    /// 接入提交帧的队列：物理查询槽退休以该队列上「本次提交凭据」的非阻塞完成为证据。
    /// 未接入时无完成证据，强收的 partial 槽保持不可复用（安全丢样并计数），绝不 host reset 在飞查询。
    /// 凭据（token）才是身份判据：同一环位的其它提交不能替代它。
    void SetSubmitQueue(Queue *q){submit_queue=q;}
    void ForgetSubmitQueue(Queue *q);
    uint64_t GetBlockedFrameCount()const{return blocked_frame_count;}
    uint64_t GetUnprovenFrameCount()const{return unproven_frame_count;}
    uint32_t GetFifoCount()const{return fifo_count;}
    uint32_t GetSlotPassCount(uint32_t i)const{return slots[i].pass_count;}
    uint32_t GetSlotCollectAttempts(uint32_t i)const{return slots[i].collect_attempts;}
    bool IsSlotSubmitted(uint32_t i)const{return slots[i].submitted;}
    bool IsSlotAwaitingRetirement(uint32_t i)const{return slots[i].awaiting_retirement;}
    bool IsSlotQueriesDirty(uint32_t i)const{return slots[i].queries_dirty;}

protected:
    struct PassSlot
    {
        char   name[32];
        uint32_t width  = 0;
        uint32_t height = 0;
        uint32_t ts_first = 0;      ///<本 pass 的 timestamp 查询对起始索引
        uint32_t stats_index = 0;   ///<本 pass 的 statistics 查询索引
        VkCommandBuffer cmd_buf = VK_NULL_HANDLE; ///<录制本 pass 的命令缓冲（Begin/End 配对校验）
        GpuSubmissionToken submit_token{};
        Queue *submit_queue = nullptr;
        bool recording = false;     ///<已 Begin 未 End
        bool has_stats = false;
        uint32_t timestamp_valid_bits = 0; ///< binding submission's queue family capability
    };

    struct ScopeSlot
    {
        uint64 generation = 0;
        uint32_t metric_id = 0;
        uint64_t correlation = 0;
        VkCommandBuffer cmd_buf = VK_NULL_HANDLE;
        GpuSubmissionToken submit_token{};
        Queue *submit_queue = nullptr;
        bool recording = false;
        uint32_t timestamp_valid_bits = 0; ///< binding submission's queue family capability
    };

    struct FrameSlot
    {
        uint64_t frame_id   = 0;
        uint64_t profile_session = 0;
        uint64_t profile_frame = 0;
        bool conflicting_submission = false;
        uint32_t scope_count = 0;
        ScopeSlot scopes[kMaxScopesPerFrame];
        uint32_t pass_count = 0;
        GpuSubmissionToken submit_token{};///<本次提交的不可变凭据（完成证据的身份判据）
        Queue *submit_queue = nullptr;
        uint32_t collect_attempts = 0;  ///<本轮在飞期间的回收轮询次数
        bool submitted = false;     ///<已随帧提交，等待回收
        bool in_fifo   = false;     ///<在回收队列中
        bool queries_dirty = false; ///<本槽已录制查询，尚未取得完成证据并释放槽位
        bool awaiting_retirement = false; ///<逻辑记录已强收，物理槽待全部 GPU 提交完成后方可复用
        uint64_t submit_generation = 0;   ///<单调递增序号（仅作可追溯/测试旋钮；判据见 submit_token）
        PassSlot passes[kMaxPassesPerFrame];
    };

    explicit GpuQueryProfiler(Device *device);
    virtual ~GpuQueryProfiler();

protected:
    /// 测试替身构造：无设备，timestampPeriod=1ns、无统计池；设备侧操作由派生类覆盖。
    GpuQueryProfiler();

    /// 设备侧操作接缝（真实实现走 Vulkan；测试替身可控覆盖，用于状态机回归）
    virtual VkResult ReadTimestampResults(uint32_t slot,uint32_t pass_count,uint64_t *buf);
    virtual VkResult ReadScopeTimestampResults(uint32_t slot,uint32_t scope_count,uint64_t *buf);
    virtual VkResult ReadStatsResults(uint32_t slot,uint32_t pass_count,uint64_t *buf);
    virtual bool IsSubmissionComplete(Queue *queue,const GpuSubmissionToken &token,uint64_t generation);
    virtual void CmdBeginPassQueries(VkCommandBuffer cb,PassSlot &ps);
    virtual void CmdEndPassQueries(VkCommandBuffer cb,PassSlot &ps);
    bool SlotCompleteForTest(uint32_t slot){return slot<kFrameSlots && IsSlotComplete(slots[slot]);}
    bool SlotWritableForTest(uint32_t slot)const{return slot<kFrameSlots && SlotWritable(slot);}
    virtual bool IsScopePoolAvailable()const{return scope_pool!=VK_NULL_HANDLE;}
    virtual void CmdResetScopeQueries(VkCommandBuffer cb,uint32_t first,uint32_t count);
    virtual void CmdWriteScopeTimestamp(VkCommandBuffer cb,uint32_t query,bool end);

private:
    bool InitPools(Device *device);         ///<创建 QueryPool；false=整体不可用

    static GpuQueryProfiler *active;

    VkDevice    device = VK_NULL_HANDLE;
    VkQueryPool ts_pool = VK_NULL_HANDLE;
    VkQueryPool scope_pool = VK_NULL_HANDLE;
    VkQueryPool stats_pool = VK_NULL_HANDLE;
    VkCommandBuffer scope_reset_cmd = VK_NULL_HANDLE;
    uint64_t scope_generation = 0;

    double timestamp_period_ns = 0.0;
    uint32_t timestamp_valid_bits = 0;
    bool host_query_reset = false;
    bool pipeline_statistics_supported = false;
    uint32_t stats_result_count = 0;              ///<单查询返回的 u64 个数
    uint32_t stats_result_map[StatCount];         ///<StatType → 结果数组下标（-1 无）
    char   device_name[128] = {0};

    FrameSlot slots[kFrameSlots];
    uint32_t write_slot = 0;                      ///<当前录制帧槽
    uint64_t frame_counter = 0;                   ///<已提交帧计数（=下一帧 frame_id）

    uint32_t fifo[kFrameSlots];                   ///<回收顺序（提交序）的槽索引环
    uint32_t fifo_head = 0;
    uint32_t fifo_count = 0;

    FrameMetric history[kHistoryFrames];
    uint32_t history_head = 0;                    ///<环形：下一个写入位置
    uint32_t history_count = 0;
    mutable hgl::Mutex history_mutex;

    bool enabled = true;
    bool pending_logical_key = false;
    bool allow_empty_seal = false;
    uint64_t pending_profile_session = 0;
    uint64_t pending_profile_frame = 0;

    Queue *submit_queue = nullptr;          ///<提交队列（fence 完成证据的句柄）；nullptr=该入口无证据
    SubmissionTracker *submit_tracker = nullptr;  ///<提交记录权威（生命周期晚于 wrapper）：queue 被遗忘后仍可凭 token 证明
    uint64_t submit_generation_counter = 0;       ///<单调提交代际
    uint64_t blocked_frame_count = 0;             ///<无可写槽而安全丢样的帧数
    uint64_t unproven_frame_count = 0;            ///<缺少提交凭据而安全丢样的帧数（契约违反计数器）

    bool CollectSlot(uint32_t slot_index);        ///<回收完整帧或超限强收可用子集；true=可出队
    bool BumpCollectAttempt(FrameSlot &fs);       ///<轮询未超限记一次=false；超限强收=true
    void ReclaimRetired();                        ///<释放已证明 GPU 完成的待退休槽
    bool SlotWritable(uint32_t slot)const;        ///<可录制：未提交且未待退休
    bool IsSlotComplete(const FrameSlot &fs);      ///<帧边界及全部 pass 的提交均有完成证明
    void PushHistory(const FrameMetric &metric);
};//class GpuQueryProfiler

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>

#pragma once

#include<hgl/type/String.h>
#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /**
     * 按 Pass 边界的 GPU Buffer 快照队列（doc/phase-buffer-snapshot-design-and-plan.md）。
     *
     * 与 DebugCaptureQueue 的「提交后整段回读」不同，本模块在**真实 Pass 边界**把
     * 选定缓冲范围用 vkCmdCopyBuffer 录进同一命令缓冲，随该次提交一起完成，再非阻塞
     * 回读落盘。请求/状态机/清单发布与 GPU 录制解耦：
     *
     *  - 公共入口（Bridge 线程）：Request / Cancel / Release / GetStatusJSON / GetPointsJSON。
     *    Request 只做同步校验；未接线的边界一律 boundary_unsupported，绝不伪造成功。
     *  - 内部转移入口（渲染线程，P2/P3 接线）：ArmFrame / OpenMember / RecordMember /
     *    SubmitMember / CompleteMember / PublishMember / FailMember / CloseFrame / AbortFrame。
     *    P1 的 CPU 测试直接驱动这些入口验证协议与状态机，不经过公共路径伪造 GPU 成功。
     *
     * 资源身份复用 DebugCaptureQueue 缓冲注册表（GetBufferInfo / RegisterBufferMeta）。
     * 锁序：DebugCaptureQueue.lock → DebugSnapshotQueue.lock，绝不反向；本模块持自身锁
     * 时不得调用任何 DebugCaptureQueue 接口。
     *
     * 64 位 ID/序列号在 JSON 协议中一律十进制字符串；offset/size 为受限安全整数。
     */
    class DebugSnapshotQueue
    {
    public:
        // ── 编译期硬上限（§6）：能力列表原样返回，超限显式 budget_exceeded ──
        static constexpr uint32_t kMaxFrames=4;
        static constexpr uint32_t kMaxPoints=16;
        static constexpr uint32_t kMaxResources=16;
        /// 单请求展开后的成员（帧×点×occurrence×缓冲×分块）总数上限
        static constexpr uint32_t kMaxMembers=256;
        static constexpr uint32_t kMaxInFlight=4;
        /// 含终态在内的请求槽位数（结果保留有界）
        static constexpr uint32_t kMaxRetained=8;
        static constexpr uint32_t kMaxWorlds=8;
        static constexpr uint64_t kMaxChunkBytes=4ull*1024*1024;
        static constexpr uint64_t kMaxRequestBytes=64ull*1024*1024;
        static constexpr uint32_t kMaxQueueTimeoutMs=30000;
        /// 终态结果保留期；过期回收文件并报 capture_expired
        static constexpr uint32_t kResultTTLMs=120000;
        static constexpr uint32_t kOccurrenceAll=UINT32_MAX;
        static constexpr uint32_t kNoFilter=UINT32_MAX;
        static constexpr const char *kSchema="ulre.buffer_snapshot_group.v1";

        enum class Boundary:uint32_t { Before=0, After=1 };
        enum class PassType:uint32_t { Compute=0, Graphics=1 };
        enum class PassSource:uint32_t { Scheduler=0, Independent=1 };

        enum class RequestState:uint32_t
        {
            Empty=0, Queued, Armed, Recorded, Submitted, GpuComplete, Publishing,
            Succeeded, Partial, Failed, Cancelled
        };

        enum class MemberState:uint32_t
        {
            Pending=0, Armed, Recorded, Submitted, GpuComplete, Published,
            Failed, Cancelled, Missing
        };

        struct PointSelection
        {
            char pass[64]{};
            Boundary boundary=Boundary::After;
            /// kOccurrenceAll 或具体执行序号（0 起）
            uint32_t occurrence=kOccurrenceAll;
            /// 可选过滤条件；kNoFilter 表示不限定（绝不按名字猜测）
            uint32_t cascade=kNoFilter;
            uint32_t camera_row=kNoFilter;
        };

        struct BufferSelection
        {
            uint64_t resource_id=0;
            uint64_t generation=0;
            uint64_t offset=0;
            uint64_t size=0;
        };

        struct RequestInput
        {
            uint64_t world_id=0;
            /// 目前仅支持 selector="next"：从下一帧起连续 count 帧
            uint32_t frame_count=1;
            uint32_t point_count=0;
            PointSelection points[kMaxPoints]{};
            uint32_t buffer_count=0;
            BufferSelection buffers[kMaxResources]{};
            uint32_t timeout_ms=kMaxQueueTimeoutMs;
        };

        /// 运行时能力点：由调度器/独立系统注册，list_snapshot_points 以此为准。
        struct PointCapability
        {
            char pass[64]{};
            bool before_supported=false;
            bool after_supported=false;
            PassType pass_type=PassType::Compute;
            PassSource pass_source=PassSource::Scheduler;
            /// 0=任意 world；否则仅该 world 可用
            uint64_t owner_world=0;
        };

        /// 成员冻结身份（§3.2）。token 为稳定内部编号，协议不暴露裸句柄。
        struct MemberIdentity
        {
            uint64_t capture_epoch_id=0;
            uint64_t world_id=0;
            uint64_t world_frame_serial=0;
            uint32_t frame_slot=0;
            uint32_t frame_index=0;
            char pass[64]{};
            uint32_t pass_ordinal=0;
            PassType pass_type=PassType::Compute;
            PassSource pass_source=PassSource::Scheduler;
            Boundary boundary=Boundary::After;
            char boundary_detail[64]{};
            uint32_t occurrence_index=0;
            uint64_t render_target_id=0;
            uint32_t cascade=kNoFilter;
            uint32_t camera_row=kNoFilter;
            uint64_t resource_id=0;
            uint64_t resource_generation=0;
            uint64_t resource_size=0;
            BufferUsageFlags resource_usage=BufferUsageFlags{};
            uint64_t offset=0;
            uint64_t size=0;
            uint32_t chunk_index=0;
            uint32_t chunk_count=1;
            uint64_t cmd_token=0;
            uint64_t queue_token=0;
            uint64_t submission_serial=0;
            uint64_t completion_serial=0;
        };

        /// ArmFrame 传入的帧关联身份；缺失关联 ⇒ frame_correlation_unavailable。
        struct FrameIdentity
        {
            uint64_t capture_epoch_id=0;
            uint64_t world_frame_serial=0;
            uint32_t frame_slot=0;
        };

        /// OpenMember 传入的运行时边界身份（与冻结选择合并成 MemberIdentity）。
        struct MemberRuntime
        {
            uint32_t pass_ordinal=0;
            char boundary_detail[64]{};
            uint64_t render_target_id=0;
            uint32_t cascade=kNoFilter;
            uint32_t camera_row=kNoFilter;
        };

        /// SubmitMember 传入的真实提交证据（提交成功后才绑定）。
        struct SubmitEvidence
        {
            uint64_t cmd_token=0;
            uint64_t queue_token=0;
            uint64_t submission_serial=0;
            uint64_t completion_serial=0;
        };

        // ── 公共入口（Bridge 线程）──────────────────────────────────────────
        /// 同步校验并排队。失败返回 0 且 *error 为稳定错误名；成功返回 request_id。
        static uint64_t Request(const RequestInput &input,const char **error);
        static bool Cancel(uint64_t request_id);
        /// 仅终态可释放；只清理本请求的文件与元数据，不做通配目录清理。
        static bool Release(uint64_t request_id);
        static AnsiString GetStatusJSON(uint64_t request_id);
        /// 能力列表 + 预算 + schema。world_id=0 列出全部已注册点。
        static AnsiString GetPointsJSON(uint64_t world_id);
        static bool GetState(uint64_t request_id,RequestState &state,const char **error);

        // ── 所有者注册（P3/P4 接线；P1 测试直接调用）────────────────────────
        static bool RegisterWorld(uint64_t world_id);
        static void UnregisterWorld(uint64_t world_id);
        static bool RegisterPoint(const PointCapability &capability);
        static void UnregisterPoints(uint64_t owner_world);
        /// 资源销毁/重建通知（DebugCaptureQueue 调用）：未录制的旧代次成员立即失败。
        static void OnResourceChanged(uint64_t resource_id);

        // ── 内部转移入口（渲染线程；P1 CPU 测试直接驱动）────────────────────
        static bool ArmFrame(uint64_t request_id,uint32_t frame_index,const FrameIdentity &identity);
        /// 刷新已起帧、未关闭帧作用域的关联身份（P3：最外层入口冻结 epoch 时 serial/slot
        /// 尚未确定，主帧作用域开启后以真实 serial/slot 校正；不改变任何成员/请求状态）。
        static bool UpdateFrameIdentity(uint64_t request_id,uint32_t frame_index,const FrameIdentity &identity);
        /// 在真实边界为 (帧,点,occurrence,缓冲,分块) 开一个成员；返回成员下标，失败 -1。
        static int OpenMember(uint64_t request_id,uint32_t frame_index,uint32_t point_index,
                              uint32_t occurrence_index,uint32_t buffer_index,uint32_t chunk_index,
                              const MemberRuntime &runtime);
        static bool RecordMember(uint64_t request_id,uint32_t member_index);
        static bool SubmitMember(uint64_t request_id,uint32_t member_index,const SubmitEvidence &evidence);
        static bool CompleteMember(uint64_t request_id,uint32_t member_index);
        /// GPU 完成后把字节写临时文件→校验→原子重命名；取消后不再发布成功。
        /// 返回 true 表示成员已妥善处置（发布或按取消退休）；out_file_published
        /// 区分两者：true=写出文件，false=取消退休（未写文件）。
        static bool PublishMember(uint64_t request_id,uint32_t member_index,const void *data,uint64_t bytes,
                                  bool *out_file_published=nullptr);
        static bool FailMember(uint64_t request_id,uint32_t member_index,const char *error);
        /// 帧作用域关闭：未执行的 pass 成员置 Missing(pass_not_executed)，冻结 occurrence 数。
        static bool CloseFrame(uint64_t request_id,uint32_t frame_index);
        /// 帧录制中止/提交失败：该帧尚未提交的未终态成员全部失败；
        /// 已提交/已完成的成员保留，按自身完成事实继续发布或退休。
        static bool AbortFrame(uint64_t request_id,uint32_t frame_index,const char *error);

        // ── 执行器查询入口（渲染线程；GPU 执行器按帧取选择，不暴露内部结构）──
        /// 待起帧的活跃请求摘要：非终态/未过期/未取消，且存在未起帧未关闭的帧作用域。
        struct ActiveRequest
        {
            uint64_t request_id=0;
            /// 请求所属诊断世界：执行器只在匹配世界的帧上起帧
            uint64_t world_id=0;
            /// 下一个未起帧未关闭的帧下标
            uint32_t frame_index=0;
            uint32_t point_count=0;
            uint32_t buffer_count=0;
        };
        /// 收集活跃请求（值拷贝，脱离锁后仍可用）；返回写入数量。
        static uint32_t CollectActiveRequests(ActiveRequest *out,uint32_t max_count);
        /// 取冻结的点选择（请求创建后不再变化）。
        static bool GetPointSelection(uint64_t request_id,uint32_t point_index,PointSelection &out);
        /// 取冻结的缓冲选择与分块数（请求时冻结的身份/范围）。
        static bool GetFrozenBuffer(uint64_t request_id,uint32_t buffer_index,
                                    uint64_t &resource_id,uint64_t &generation,
                                    uint64_t &offset,uint64_t &size,uint32_t &chunk_count);

        /// 测试用：清空全部请求/注册并删除本模块写出的文件。
        static void Reset();
        /// 测试用：立即过期一个终态请求（等价 TTL 清扫的过期分支），用于验证过期槽回收。
        static void ForceExpireForTest(uint64_t request_id);

    private:
        DebugSnapshotQueue()=delete;
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>

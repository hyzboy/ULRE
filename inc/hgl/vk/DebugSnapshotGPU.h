#pragma once

#include<hgl/vk/VK.h>

namespace hgl::graph
{
    class RenderCmdBuffer;
    class DeviceQueue;

    /**
     * Pass 边界快照的 GPU 执行器（doc/phase-buffer-snapshot-design-and-plan.md §5/§8 P2）。
     *
     * 只由渲染线程调用；DebugSnapshotQueue 保持 GPU 无关，本类负责：
     *  - BeginFrame：收集活跃请求并 ArmFrame，返回帧令牌（0=本帧无快照工作）；
     *  - RecordComputeAfter：在调度器 compute pass 录制完成后，按冻结选择做边界复核，
     *    创建独立 staging 并以 Capture 来源把 barrier+vkCmdCopyBuffer 录进同一命令缓冲；
     *  - OnSubmit：提交成功才绑定真实提交证据（队列提交序号+栅栏下标）；失败立即失败成员；
     *  - Poll：非阻塞轮询完成证明（VKQueue::IsSubmissionComplete），完成后
     *    Map→InvalidateMapped→PublishMember→释放 staging；绝不提前释放；
     *  - EndFrame / OnRecordAborted：关闭或中止帧作用域；
     *  - Shutdown：阻塞排空全部在途成员（进程退出/设备销毁前调用）。
     *
     * 帧令牌所有权：同一时刻只有一个活动帧；嵌套/离屏帧 BeginFrame 返回 0，
     * 其边界录制因 cmd 不匹配自然 no-op。上一帧未 End 即被新 Begin 接管时，
     * 旧帧未提交成员按 record_aborted 显式失败并中止旧帧作用域，绝不静默丢弃。
     *
     * 零开销：DebugBridge 关闭时所有入口立即返回；无活跃请求时不 ArmFrame、
     * 不创建 staging、不录任何新命令/栅栏/等待。
     */
    class DebugSnapshotGPU
    {
    public:
        struct Stats
        {
            uint64_t copies_recorded=0;
            uint64_t staging_created=0;
            uint64_t members_published=0;
            uint64_t members_failed=0;
            /// GPU 工作已完成但因请求取消/终态而未发布的成员（非错误）
            uint64_t members_retired=0;
        };

        /// 帧开始（渲染线程）。返回帧令牌；0=本帧不做快照（关闭/无请求/缺帧关联）。
        static uint64_t BeginFrame(uint64_t world_id,uint64_t capture_epoch_id,
                                   uint64_t world_frame_serial,uint32_t frame_slot,
                                   RenderCmdBuffer *cmd);
        /// 调度器 compute pass 录制完成后的真实边界（cmd 必须为活动帧命令缓冲）。
        static void RecordComputeAfter(RenderCmdBuffer *cmd,const char *pass_name,uint32_t pass_ordinal);
        /// 命令缓冲提交结果。success 必须携带真实 queue；失败不得绑定任何证据。
        static void OnSubmit(RenderCmdBuffer *cmd,DeviceQueue *queue,bool success);
        /// 帧正常结束：关闭各请求帧作用域（未执行 pass → Missing）。
        static void EndFrame(uint64_t frame_token);
        /// 帧录制中止：本帧未提交成员全部 record_aborted，并中止帧作用域。
        static void OnRecordAborted(uint64_t frame_token);
        /// 非阻塞完成轮询：完成证明→回读→发布→退役。渲染线程每帧调用。
        static void Poll();
        /// 阻塞排空全部在途成员后退役；设备销毁/进程退出前调用。
        /// vkQueueWaitIdle 成功本身即完成证明（覆盖无栅栏环的队列）。
        static void Shutdown();
        static void GetStats(Stats &out);
        /// 测试用：先 Shutdown 排空（绝不无证明释放），再清空执行器状态
        ///（不触碰 DebugSnapshotQueue）。
        static void Reset();

    private:
        DebugSnapshotGPU()=delete;
    };
}//namespace hgl::graph
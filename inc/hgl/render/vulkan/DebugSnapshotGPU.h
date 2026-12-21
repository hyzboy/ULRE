#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    class CommandBuffer;
    class RenderCmdBuffer;
    class Queue;
    struct GpuSubmissionToken;   ///<不可变提交凭据（定义见 hgl/render/vulkan/VKSubmissionToken.h）

    /**
     * Pass 边界快照的 GPU 执行器（doc/phase-buffer-snapshot-design-and-plan.md §5/§8 P2）。
     *
     * 只由渲染线程调用；DebugSnapshotQueue 保持 GPU 无关，本类负责：
     *  - BeginFrame：收集活跃请求并 ArmFrame，返回帧令牌（0=本帧无快照工作）；
     *  - RecordComputeAfter：在调度器 compute pass 录制完成后，按冻结选择做边界复核，
     *    创建独立 staging 并以 Capture 来源把 barrier+vkCmdCopyBuffer 录进同一命令缓冲；
     *  - OnSubmit：提交成功才绑定真实提交凭据（GpuSubmissionToken，来自 Submit() 的输出参数）；
     *    失败立即失败成员；凭据有效时完成证明只依赖 tracker，可跨 wrapper 注销；
     *  - Poll：非阻塞轮询完成证明（tracker 凭据判定，回退 VKQueue::IsSubmissionComplete），完成后
     *    Map→InvalidateMapped→PublishMember→释放 staging；绝不提前释放；
     *  - EndFrame / OnRecordAborted：关闭或中止帧作用域；
     *  - Shutdown：阻塞排空全部在途成员（进程退出/设备销毁前调用）。
     *
     * 帧作用域与嵌套（P3）：PrepareFrame 在最外层主帧入口、ExecuteScenePrePassWorkflow
     * 之前冻结捕获计划并 ArmFrame（epoch 此刻确定，serial/slot 待主帧作用域校正）。
     * 随后同 world+epoch 的 BeginFrame（CSM RenderTo 离屏帧、独立 ShadowCull、主帧）
     * 开启嵌套作用域，继承已起帧请求与 occurrence 表；内层 EndFrame 只弹出作用域、
     * 失败本作用域未提交成员，不 CloseFrame、不清 occurrence；仅最外层 EndFrame 关闭
     * 请求帧作用域。不同 world/epoch 或无父关联的 BeginFrame 不继承，按旧帧接管处理。
     * 上一帧未 End 即被新 Begin 接管时，旧帧未提交成员按 record_aborted 显式失败。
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

        /// 最外层主帧入口（ExecuteScenePrePassWorkflow 之前）冻结捕获计划：收集活跃请求
        /// 并 ArmFrame，建立外层帧上下文（不开启命令缓冲作用域）。serial/slot 此刻可能尚未
        /// 确定，由首个作用域 BeginFrame 以真实值校正。无请求/关闭时零 GPU 工作。
        static void PrepareFrame(uint64_t world_id,uint64_t capture_epoch_id,
                                 uint64_t world_frame_serial,uint32_t frame_slot);
        /// 中止外层帧上下文（最外层入口提前退出时调用）：未提交成员失败 + AbortFrame。
        static void AbortFrame(uint64_t world_id,uint64_t capture_epoch_id);
        /// 最外层主帧正常收口（runner 路径）：关闭各请求帧作用域并清除外层帧上下文。
        static void EndOuterFrame();
        /// 帧/作用域开始（渲染线程）。返回令牌；0=本帧不做快照（关闭/无请求/缺帧关联）。
        /// 同 world+epoch 且外层已 PrepareFrame ⇒ 开启嵌套作用域；否则按独立帧收集+起帧。
        static uint64_t BeginFrame(uint64_t world_id,uint64_t capture_epoch_id,
                                   uint64_t world_frame_serial,uint32_t frame_slot,
                                   CommandBuffer *cmd);
        /// 真实 Pass 边界记录（cmd 必须为活动作用域命令缓冲；无请求/关闭时内部 no-op）。
        /// 同一次 Pass 执行的 before/after 共享同一 occurrence 序号：before 分配并挂起，
        /// after 复用该挂起序号（无 before 时 after 自行分配），保证 occurrence=执行次数。
        /// 调度器 compute：资源准备/前置屏障之后、录制回调之前为 before；回调成功之后为 after。
        static void RecordComputeBefore(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal);
        static void RecordComputeAfter(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal);
        /// 调度器 graphics：BeginRendering 之前（资源准备之后）为 before；渲染实例已结束、
        /// 遵守目标收尾/present 顺序之后（rendering scope 之外）为 after，仅在回调成功时记录。
        static void RecordGraphicsBefore(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal);
        static void RecordGraphicsAfter(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal);
        /// 独立 compute 派发（如独立 ShadowCull）：明确标记的 dispatch 前为 before（本次清零/
        /// 准备可能已执行）；同次 dispatch 及其必要写入依赖之后、结束/提交命令缓冲之前为 after。
        static void RecordIndependentBefore(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal);
        static void RecordIndependentAfter(CommandBuffer *cmd,const char *pass_name,uint32_t pass_ordinal);
        /// 命令缓冲提交结果。success 必须携带真实 queue；失败不得绑定任何证据。
        /// token 为本次 Submit() 输出的凭据：提供时完成证明只依赖 tracker（可跨 wrapper 注销）；
        /// 未提供（nullptr/无效）时回退到旧的队列计数组装路径，属未完全覆盖的入口。
        static void OnSubmit(CommandBuffer *cmd,Queue *queue,bool success,
                             const GpuSubmissionToken *token=nullptr);
        /// 作用域正常结束：内层弹出并失败本作用域未提交成员；最外层关闭各请求帧作用域
        /// （未执行 pass → Missing）。
        static void EndFrame(uint64_t frame_token);
        /// 作用域录制中止：内层失败本作用域未提交成员并弹出；最外层中止整个帧作用域。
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
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>

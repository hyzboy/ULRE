#include<hgl/log/LogModules.h>
#ifndef _HGL_READBACK_RETIREMENT_H_
#define _HGL_READBACK_RETIREMENT_H_

/* ============================================================================
 * ReadbackRetirement.h — rh6-readback 帧外读回资源的共享退休队列（内部头，不进公共区）
 *
 * 原来只服务纹理批量路径的"自持 fence 挂账"机制，改为托管提交 token 挂账，
 * 并让 buffer 同步路径的超时/丢失残局复用同一队列：
 *
 *  - 读回提交经 `Device::GetReadbackQueue()` 的持久 `Queue` wrapper
 *    发出（`Submit(..., &token)`），完成判定不再靠调用方自持 `VkFence`；
 *  - 提交后未能同步证明完成的 (cmd, staging) 挂进本队列，由周期性收割
 *    （`RetirePendingReadbacks` 等调用点）在 token 证明完成（或设备丢失）后回收；
 *  - 队列有界：每次读回在提交前预留槽位，满时拒绝提交；
 *  - **L3-1a 起账本按设备持有**：`ReadbackRetirementBook` 由 `Device` 拥有，
 *    任一设备的关闭/收割不再触碰其他设备的条目；全局入口只遍历在世设备。
 *
 * 完成判定语义： *  - `Queue::IsSubmissionComplete(token)`：环记录存活时探测 fence；
 *    记录已被轮转回收 ⇒ 被 GetProvenCompletedSerial 水位覆盖即完成；device lost ⇒ false。
 *  - device lost 场景单独判 `QueryToken==DeviceLost || IsDeviceLost()`：
 *    与旧实现"probe 返回 DEVICE_LOST 即回收"等价——GPU 停止访问内存后，
 *    在途资源销毁不会造成内存破坏。
 * ========================================================================== */

#include <hgl/sync/Mutex.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /**
     * 读回命令登记源资源 Read 用途（L3-1b）。
     *
     * - 托管来源（Buffer/Texture）必须给出可用身份：拿不到身份 ⇒ fail closed，
     *   不发出任何依赖未登记用途的 GPU 工作。
     * - 裸 VkBuffer/裸句柄没有身份：调用方按头文件契约自行保证源存活到完成证明，
     *   这里只如实跳过登记，不伪装成已保活。
     * - 用途随命令的 UseSet 存活；命令移交给退休账本时用途一并保留到收割，
     *   因此「超时/未知」残局期间源身份仍有 Read 用途证据。
     */
    inline bool RecordReadbackSourceReadUse(TextureCmdBuffer *cmd,
                                            const ResourceIdentity &identity,
                                            bool identity_required,
                                            const char *tag)
    {
        if(!cmd)
            return false;

        if(!IsUsableResourceIdentity(identity))
        {
            if(identity_required)
            {
                MLogErrorF(Vulkan,"[{}] source identity unavailable: readback refused (fail closed)",
                          tag ? tag : "Readback");
                return false;
            }
            return true;
        }

        ResourceLease lease;
        const FrameDiag diag = cmd->RecordResourceUse(identity, ResourceUsage::Read, lease);
        if(!diag.Ok() && diag.status != FrameSubmitStatus::Already)
        {
            MLogErrorF(Vulkan,"[{}] source read use rejected ({}): readback not issued",
                      tag ? tag : "Readback", diag.reason ? diag.reason : "unknown");
            return false;
        }

        return true;
    }

    /**
     * 读回提交的串行化闸门。
     *
     * 退休账本本身可以跨线程（成员各自加锁），但**提交路径**不行：
     * 读回命令缓冲从共享的 graphics `cmd_pool` 分配，`vkAllocateCommandBuffers` /
     * `vkBeginCommandBuffer` / `vkFreeCommandBuffers` 都要求对同一 pool 外部同步
     * （Vulkan 线程安全模型）。多线程同时读回会触发验证层
     * 「object of type VkCommandPool is simultaneously used in thread A and B」。
     *
     * 因此三个提交入口（buffer / 单纹理 / 批量）在「分配命令缓冲 → 提交 → 有界等待」
     * 整段持本闸门。它们是互不嵌套的入口；`ReadbackColorTarget` / `ReadbackDepthTarget`
     * 只转发到单纹理入口，不在外层加锁，避免自锁。
     */
    inline hgl::Mutex &GetReadbackSubmitMutex()
    {
        static hgl::Mutex mutex;
        return mutex;
    }

    /// 一条待回收的读回资源（无 fence 字段：完成证据在 queue 的 tracker 里）。
    struct RetiredReadback
    {
        Queue       *queue   = nullptr;   ///< 发出货存的 wrapper（不持有所有权）
        GpuSubmissionToken token   {};          ///< 提交凭据
        TextureCmdBuffer  *cmd     = nullptr;
        Buffer      *staging = nullptr;
    };

    /// 单设备队列容量：与纹理批量路径的背压阈值一致。
    constexpr uint32_t kMaxRetiredReadbacks = 8;

    class ReadbackRetirementReservation;

    /// 单台设备持有的读回退休账本。所有成员自行加锁，可跨线程使用。
    class ReadbackRetirementBook
    {
        friend class ReadbackRetirementReservation;

        hgl::Mutex      lock;
        RetiredReadback entries[kMaxRetiredReadbacks];
        uint32_t        count    = 0;
        uint32_t        reserved = 0;

        bool TryReserve()
        {
            MutexLock guard(&lock);
            if(count + reserved >= kMaxRetiredReadbacks)
                return false;
            ++reserved;
            return true;
        }

        void ReleaseReservation()
        {
            MutexLock guard(&lock);
            if(reserved > 0)
                --reserved;
        }

        /// 把已预留的槽位发布为挂账条目；未持预留属调用方违约（fail closed）。
        void Publish(Queue *queue, const GpuSubmissionToken &token,
                     TextureCmdBuffer *cmd, Buffer *staging)
        {
            MutexLock guard(&lock);
            if(reserved == 0 || count >= kMaxRetiredReadbacks)
            {
                MLogFatalF(Vulkan,"[Readback] retirement book published without a reservation");
                return;
            }

            auto &slot = entries[count++];
            slot.queue   = queue;
            slot.token   = token;
            slot.cmd     = cmd;
            slot.staging = staging;
            --reserved;
        }

    public:

        /// 收割本设备已证明可回收的条目，返回释放数量。紧凑移除保持挂账顺序。
        uint32_t Harvest()
        {
            MutexLock guard(&lock);
            uint32_t released = 0;
            for(uint32_t i = 0; i < count;)
            {
                const RetiredReadback &e = entries[i];

                bool reclaimable = false;
                if(!e.queue)
                    reclaimable = true;     // 从未挂上托管提交：无在途引用
                else if(e.queue->IsSubmissionComplete(e.token))
                    reclaimable = true;
                else
                {
                    SubmissionTracker *tracker = e.queue->GetSubmissionTracker();
                    if(tracker && tracker->QueryToken(e.token) == SubmissionQueryResult::DeviceLost)
                        reclaimable = true;
                    else if(e.queue->IsDeviceLost())
                        reclaimable = true;
                }

                if(!reclaimable)
                {
                    ++i;
                    continue;
                }

                delete e.cmd;
                BufferLifecycleAccess::Destroy(e.staging);
                entries[i] = entries[--count];
                ++released;
            }
            return released;
        }

        uint32_t Count()
        {
            MutexLock guard(&lock);
            return count;
        }

        uint32_t ReservedCount()
        {
            MutexLock guard(&lock);
            return reserved;
        }

        /// 诊断/测试快照：只读复制挂账头部，不改变账本状态。
        uint32_t Snapshot(RetiredReadback *out, uint32_t capacity)
        {
            MutexLock guard(&lock);
            if(!out || capacity == 0)
                return 0;
            const uint32_t n = count < capacity ? count : capacity;
            for(uint32_t i = 0; i < n; ++i)
                out[i] = entries[i];
            return n;
        }

        /// 设备关闭专用：此刻 GPU 不再运行，所有残局直接释放。
        /// **只能**在静默已证明或设备丢失后调用（由 Device 关闭路径保证）。
        uint32_t DiscardAll()
        {
            MutexLock guard(&lock);
            uint32_t released = 0;
            for(uint32_t i = 0; i < count; ++i)
            {
                delete entries[i].cmd;
                BufferLifecycleAccess::Destroy(entries[i].staging);
                entries[i] = RetiredReadback{};
                ++released;
            }
            count = 0;
            return released;
        }
    };

    /// 提交前容量预留。必须绑定到具体设备的账本；析构未发布时自动归还预留。
    class ReadbackRetirementReservation
    {
        ReadbackRetirementBook *book = nullptr;
        bool held = false;

    public:
        ReadbackRetirementReservation() = default;
        ReadbackRetirementReservation(const ReadbackRetirementReservation &) = delete;
        ReadbackRetirementReservation &operator=(const ReadbackRetirementReservation &) = delete;
        ~ReadbackRetirementReservation() { Release(); }

        bool TryAcquire(ReadbackRetirementBook *target)
        {
            Release();
            if(!target)
            {
                MLogErrorF(Vulkan,"[Readback] retirement reservation requires a device book");
                return false;
            }
            if(!target->TryReserve())
                return false;
            book = target;
            held = true;
            return true;
        }

        void Release()
        {
            if(held && book)
                book->ReleaseReservation();
            held = false;
            book = nullptr;
        }

        bool IsHeld() const { return held; }

        void Retire(Queue *queue, const GpuSubmissionToken &token,
                    TextureCmdBuffer *cmd, Buffer *staging)
        {
            if(!held || !book)
            {
                MLogFatalF(Vulkan,"[Readback] missing retirement reservation");
                return;
            }

            book->Publish(queue, token, cmd, staging);
            held = false;
            book = nullptr;
        }
    };

    inline void RetireReadbackResources(ReadbackRetirementReservation &reservation,
                                        Queue *queue, const GpuSubmissionToken &token,
                                        TextureCmdBuffer *cmd, Buffer *staging)
    {
        reservation.Retire(queue, token, cmd, staging);
    }

    /// 设备级收割入口：只清本设备的账本，不影响其他设备。
    inline uint32_t HarvestRetiredReadbacks(ReadbackRetirementBook *book)
    {
        return book ? book->Harvest() : 0u;
    }

    /// 设备级挂账数量（供背压判断与诊断）。
    inline uint32_t CountRetiredReadbacks(ReadbackRetirementBook *book)
    {
        return book ? book->Count() : 0u;
    }
}

#endif

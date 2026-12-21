#include <hgl/scene/module/GpuUploadQueue.h>
#include<hgl/render/vulkan/Texture/GenMipmaps.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSemaphore.h>
#include <hgl/render/vulkan/VKFence.h>
#include <hgl/render/vulkan/DeviceRuntimeState.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/type/Smart.h>
#include <hgl/time/Time.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>



namespace hgl::scene
{

    class StagingRingBuffer
    {
    public:
        static constexpr VkDeviceSize RING_ALIGNMENT = 256;

        struct Block
        {
            uint64_t     task_id  = 0;
            VkDeviceSize offset   = 0;
            VkDeviceSize size     = 0;
            bool         wrapped  = false;
            bool         freed    = false;

            bool operator==(const Block &o) const
            {
                return task_id == o.task_id && offset == o.offset;
            }
        };

    private:
        ::hgl::render::vulkan::Device *      device_          = nullptr;
        ::hgl::render::vulkan::Buffer *      buffer_          = nullptr;
        uint8_t *           mapped_ptr_      = nullptr;
        VkDeviceSize        capacity_        = 0;
        VkDeviceSize        head_            = 0;
        VkDeviceSize        tail_            = 0;
        VkDeviceSize        allocated_bytes_ = 0;
        ValueArray<Block>   active_blocks_;

    public:
        StagingRingBuffer() = default;
        ~StagingRingBuffer() { Cleanup(); }

        bool Init(::hgl::render::vulkan::Device *device, VkDeviceSize size)
        {
            Cleanup();
            if (!device || size == 0)
                return false;

            device_ = device;
            capacity_ = size;
            buffer_ = device_->CreateBuffer(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, capacity_);
            if (!buffer_)
                return false;

            mapped_ptr_ = static_cast<uint8_t *>(buffer_->Map());
            if (!mapped_ptr_)
            {
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(buffer_);
                buffer_ = nullptr;
                return false;
            }

            head_ = 0;
            tail_ = 0;
            allocated_bytes_ = 0;
            return true;
        }

        void Cleanup()
        {
            if (buffer_)
            {
                buffer_->Unmap();
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(buffer_);
                buffer_ = nullptr;
            }
            mapped_ptr_ = nullptr;
            head_ = 0;
            tail_ = 0;
            allocated_bytes_ = 0;
            active_blocks_.Clear();
            device_ = nullptr;
        }

        bool Allocate(uint64_t task_id, VkDeviceSize size, VkDeviceSize &out_offset, void *&out_mapped_ptr)
        {
            if (!buffer_ || !mapped_ptr_ || size == 0)
                return false;

            // 单次贴图尺寸若超过环容量一半，回退至独立 StagingBuffer
            if (size > (capacity_ / 2))
                return false;

            const VkDeviceSize aligned_size = (size + (RING_ALIGNMENT - 1)) & ~(RING_ALIGNMENT - 1);

            if (active_blocks_.IsEmpty())
            {
                head_ = 0;
                tail_ = 0;
                allocated_bytes_ = 0;

                out_offset = 0;
                out_mapped_ptr = mapped_ptr_;
                head_ = aligned_size;
                allocated_bytes_ = aligned_size;

                Block b;
                b.task_id = task_id;
                b.offset = 0;
                b.size = aligned_size;
                b.wrapped = false;
                b.freed = false;
                active_blocks_.Add(b);
                return true;
            }

            if (head_ >= tail_)
            {
                if (head_ + aligned_size <= capacity_)
                {
                    out_offset = head_;
                    out_mapped_ptr = mapped_ptr_ + head_;
                    head_ += aligned_size;
                    allocated_bytes_ += aligned_size;

                    Block b;
                    b.task_id = task_id;
                    b.offset = out_offset;
                    b.size = aligned_size;
                    b.wrapped = false;
                    b.freed = false;
                    active_blocks_.Add(b);
                    return true;
                }

                if (tail_ > aligned_size)
                {
                    out_offset = 0;
                    out_mapped_ptr = mapped_ptr_;
                    head_ = aligned_size;
                    allocated_bytes_ += aligned_size;

                    Block b;
                    b.task_id = task_id;
                    b.offset = 0;
                    b.size = aligned_size;
                    b.wrapped = true;
                    b.freed = false;
                    active_blocks_.Add(b);
                    return true;
                }

                return false;
            }
            else
            {
                if (head_ + aligned_size < tail_)
                {
                    out_offset = head_;
                    out_mapped_ptr = mapped_ptr_ + head_;
                    head_ += aligned_size;
                    allocated_bytes_ += aligned_size;

                    Block b;
                    b.task_id = task_id;
                    b.offset = out_offset;
                    b.size = aligned_size;
                    b.wrapped = false;
                    b.freed = false;
                    active_blocks_.Add(b);
                    return true;
                }

                return false;
            }
        }

        void Free(uint64_t task_id)
        {
            for (int i = 0; i < active_blocks_.GetCount(); ++i)
            {
                if (active_blocks_[i].task_id == task_id)
                {
                    active_blocks_[i].freed = true;
                    break;
                }
            }

            while (!active_blocks_.IsEmpty() && active_blocks_[0].freed)
            {
                const Block &b = active_blocks_[0];
                if (allocated_bytes_ >= b.size)
                    allocated_bytes_ -= b.size;
                else
                    allocated_bytes_ = 0;

                if (b.wrapped)
                    tail_ = b.size;
                else
                    tail_ = b.offset + b.size;

                active_blocks_.Delete(0);
            }

            if (active_blocks_.IsEmpty())
            {
                head_ = 0;
                tail_ = 0;
                allocated_bytes_ = 0;
            }
        }

        ::hgl::render::vulkan::Buffer *GetBuffer() const { return buffer_; }
        bool          IsInitialized() const { return buffer_ != nullptr; }
    };

    namespace
    {
        uint64 EstimateTextureCopyFaceBytes(VkFormat format, uint32 width, uint32 height)
        {
            if (!width || !height)
                return 0;
            if (::hgl::render::vulkan::IsBlockCompressedFormat(format))
            {
                uint32 level_bytes = 0;
                return ::hgl::render::vulkan::GetBlockCompressedLevelBytes(format, width, height, level_bytes)
                    ? level_bytes : 0;
            }
            const uint64 tight = (uint64)::hgl::render::vulkan::GetStrideByFormat(format) * width * height;
            return tight < 8 ? 8 : tight;
        }

        uint64 EstimateTextureCopyAreaBytes(VkFormat format, uint32 width, uint32 height)
        {
            if (!width || !height)
                return 0;
            if (::hgl::render::vulkan::IsBlockCompressedFormat(format))
            {
                uint32 level_bytes = 0;
                return ::hgl::render::vulkan::GetBlockCompressedLevelBytes(format, width, height, level_bytes)
                    ? level_bytes : 0;
            }
            return (uint64)::hgl::render::vulkan::GetStrideByFormat(format) * width * height;
        }

        bool BuildProgressiveImageCopies(const GpuUploadTask *task, ::hgl::render::vulkan::Texture *tex,
                                         ValueArray<VkBufferImageCopy> &out)
        {
            out.Clear();
            if (!task || !tex || !task->tci || task->target_mip_count == 0)
                return false;
            const uint32 base_mip = task->target_base_mip;
            const uint32 count = task->target_mip_count;
            const uint32 base_layer = task->target_base_layer;
            const uint32 layers = task->target_layer_count ? task->target_layer_count : 1;
            if (!count || base_mip + count > tex->GetMipLevel()
                || !layers || base_layer + layers > tex->GetLayerCount()
                || task->auto_mipmaps)
                return false;
            const bool has_region = task->upload_region.width != 0 || task->upload_region.height != 0;
            if (has_region && (count != 1 || layers != 1
                || task->upload_region.width == 0 || task->upload_region.height == 0))
                return false;
            const uint64 payload_bytes = task->tci->total_bytes
                ? task->tci->total_bytes
                : (task->staging_buffer ? task->staging_buffer->GetSize() : 0);
            if (!payload_bytes)
                return false;

            const VkFormat format = tex->GetFormat();
            const uint32 first_w = task->source_extent.width ? task->source_extent.width : task->tci->extent.width;
            const uint32 first_h = task->source_extent.height ? task->source_extent.height : task->tci->extent.height;
            uint32 w = first_w;
            uint32 h = first_h;
            uint64 level_offset = 0;
            if (!out.Reserve((int)(count * layers)))
                return false;

            for (uint32 i = 0; i < count; ++i)
            {
                const uint64 face_bytes = (i == 0 && task->source_level_bytes)
                    ? task->source_level_bytes : EstimateTextureCopyFaceBytes(format, w, h);
                if (!face_bytes || face_bytes > UINT64_MAX / layers || level_offset > payload_bytes
                    || (!has_region && face_bytes * layers > payload_bytes - level_offset))
                    return false;

                for (uint32 l = 0; l < layers; ++l)
                {
                    uint32 extent_w = w;
                    uint32 extent_h = h;
                    uint32 offset_y = 0;
                    if (has_region)
                    {
                        if (i != 0) return false;
                        extent_w = task->upload_region.width;
                        extent_h = task->upload_region.height;
                        offset_y = task->upload_offset_y;
                    }
                    if (!extent_w || !extent_h || extent_w > w || extent_h > h
                        || offset_y > h - extent_h)
                        return false;
                    const uint64 area_bytes = EstimateTextureCopyAreaBytes(format, extent_w, extent_h);
                    if (!area_bytes) return false;
                    const uint64 source_offset = level_offset + face_bytes * l;
                    if (source_offset > payload_bytes || area_bytes > payload_bytes - source_offset)
                        return false;

                    VkBufferImageCopy bic{};
                    bic.bufferOffset = task->ring_offset + source_offset;
                    bic.imageSubresource.aspectMask = tex->GetAspect();
                    bic.imageSubresource.mipLevel = base_mip + i;
                    bic.imageSubresource.baseArrayLayer = base_layer + l;
                    bic.imageSubresource.layerCount = 1;
                    bic.imageOffset = {0, static_cast<int32_t>(offset_y), 0};
                    bic.imageExtent = {extent_w, extent_h, 1};
                    out.Add(bic);
                }

                level_offset += face_bytes * layers;
                if (w > 1) w >>= 1;
                if (h > 1) h >>= 1;
            }
            return out.GetCount() > 0;
        }

        void TransitionProgressiveSubresources(::hgl::render::vulkan::TextureCmdBuffer *cmd, ::hgl::render::vulkan::Texture *tex,
                                               const GpuUploadTask *task, bool to_transfer,
                                               bool transfer_queue)
        {
            const uint32 base_mip = task->target_base_mip;
            const uint32 count = task->target_mip_count;
            const uint32 base_layer = task->target_base_layer;
            const uint32 layers = task->target_layer_count ? task->target_layer_count : 1;
            for (uint32 mip = 0; mip < count; ++mip)
            {
                for (uint32 layer = 0; layer < layers; ++layer)
                {
                    VkImageSubresourceRange range{};
                    range.aspectMask = tex->GetAspect();
                    range.baseMipLevel = base_mip + mip;
                    range.levelCount = 1;
                    range.baseArrayLayer = base_layer + layer;
                    range.layerCount = 1;
                    const VkImageLayout old_layout = tex->GetSubresourceLayout(range.baseMipLevel, range.baseArrayLayer);
                    if (to_transfer)
                    {
                        VkPipelineStageFlags2 src_stage = transfer_queue
                            ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                        VkAccessFlags2 src_access = transfer_queue
                            ? VK_ACCESS_2_NONE : VK_ACCESS_2_MEMORY_READ_BIT;
                        if (old_layout == VK_IMAGE_LAYOUT_UNDEFINED)
                        {
                            src_stage = VK_PIPELINE_STAGE_2_NONE;
                            src_access = VK_ACCESS_2_NONE;
                        }
                        else if (old_layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
                        {
                            src_stage = VK_PIPELINE_STAGE_2_COPY_BIT;
                            src_access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                        }
                        cmd->ImageMemoryBarrier2(tex->GetImage(), src_stage, VK_PIPELINE_STAGE_2_COPY_BIT,
                            src_access, VK_ACCESS_2_TRANSFER_WRITE_BIT, old_layout,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, range);
                    }
                    else
                    {
                        cmd->ImageMemoryBarrier2(tex->GetImage(), VK_PIPELINE_STAGE_2_COPY_BIT,
                            transfer_queue ? VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                            VK_ACCESS_2_TRANSFER_WRITE_BIT,
                            transfer_queue ? VK_ACCESS_2_NONE : VK_ACCESS_2_SHADER_READ_BIT,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, range);
                    }
                }
            }
        }

        void CommitProgressiveSubresourceLayouts(::hgl::render::vulkan::Texture *tex, const GpuUploadTask *task)
        {
            const uint32 upload_layers = task->target_layer_count ? task->target_layer_count : 1;
            for (uint32 mip = 0; mip < task->target_mip_count; ++mip)
                for (uint32 layer = 0; layer < upload_layers; ++layer)
                    tex->SetSubresourceLayout(task->target_base_mip + mip,
                                              task->target_base_layer + layer,
                                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    }

    GpuUploadQueue::GpuUploadQueue(::hgl::render::vulkan::Device *device)
        : device_(device)
    {
        EnsureResources();
    }

    GpuUploadQueue::QuiesceOutcome GpuUploadQueue::Quiesce()
    {
        return QuiesceOwner(0u);
    }

    GpuUploadQueue::QuiesceOutcome GpuUploadQueue::QuiesceOwner(const uint32_t owner_tag)
    {
        ValueArray<GpuUploadTask *> notify;

        VkResult wait = VK_SUCCESS;

        {
            MutexLock lock(&mutex_);

            bool any = false;

            for (int i = 0; i < task_scheduler.InFlightTasks().GetCount(); ++i)
            {
                GpuUploadTask *task = task_scheduler.InFlightTasks()[i];

                if (task && !task->settled && (owner_tag == 0u || task->owner_tag == owner_tag))
                {
                    any = true;
                    break;
                }
            }

            if (!any)
                return QuiesceOutcome::Empty;

            // 设备级完成证明必须能区分「真的空闲」「设备丢失已终结」与「没证明到」。
            // `WaitIdle()` 把 DeviceLost 合并成 true，不能拿它当回收依据。
            wait = device_ ? device_->WaitIdleResult()
                           : (test_device_idle_ ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED);

            if (wait != VK_SUCCESS && wait != VK_ERROR_DEVICE_LOST)
            {
                LogErrorF("[GpuUploadQueue] Quiesce could not prove device idle (vk={}); leaving in-flight tasks unsettled",
                         static_cast<int>(wait));
                return QuiesceOutcome::NotProven;
            }

            // 通知快照必须在**任何状态变更之前**预留完毕：中途分配失败会留下
            // 「已标已通知、却没人收到」的任务，之后也不会再重试。
            if (!notify.Reserve(task_scheduler.InFlightTasks().GetCount()))
            {
                LogErrorF("[GpuUploadQueue] Quiesce could not reserve notification snapshot; leaving in-flight tasks unsettled");
                return QuiesceOutcome::NotProven;
            }

            for (int i = task_scheduler.InFlightTasks().GetCount() - 1; i >= 0; --i)
            {
                GpuUploadTask *task = task_scheduler.InFlightTasks()[i];

                if (!task || task->settled)
                    continue;

                if (owner_tag != 0u && task->owner_tag != owner_tag)
                    continue;

                // 预算与终态在此一次结算；Update / WaitTask 看到 settled 不会重复。
                // 业务终态一律如实记为 Cancelled：证据缺口绝不由水位推导成 Completed。
                if (task->staging_buffer)
                    task_scheduler.ReleaseStagingBytes(task->staging_bytes);

                task->state            = UploadTaskState::Cancelled;
                task->unknown_notified = true;
                task->settled          = true;

                task_scheduler.RemoveInFlight(i);
                task_scheduler.Unregister(task);
                notify.Add(task);
            }
        }

        // 回调在锁外执行：它可能重建/入队任务或查询队列统计。完成表在回调
        // 之后登记，避免回调中触发提取销毁仍要通知的任务对象。
        for (int i = 0; i < notify.GetCount(); ++i)
        {
            if (notify[i]->on_complete)
                notify[i]->on_complete(notify[i], notify[i]->user_data);
            MutexLock lock(&mutex_);
            task_scheduler.PushCompleted(notify[i]);
        }

        return wait == VK_ERROR_DEVICE_LOST ? QuiesceOutcome::DeviceLostFinalized
                                            : QuiesceOutcome::Quiesced;
    }

    GpuUploadQueue::CloseResult GpuUploadQueue::Close()
    {
        if (closed_)
            return CloseResult::AlreadyClosed;

        task_scheduler.BeginShutdown();

        // 在飞任务的终态统一由 Quiesce 在 WaitIdle 之后给出（恰好一次）。
        QuiesceOutcome quiesce_outcome = Quiesce();

        // R1-b：`Empty` 只说明「本队列没有未结算任务」，**不**证明主帧对 upload lane
        // 的等待已经结束。lane 已有提交值时，必须补一次**设备级完成证明**：
        //   · 拿到证明 ⇒ 按 Quiesced 处理（可以安全销毁信号量）；
        //   · 拿不到    ⇒ 按 NotProven 保留（泄漏优于在等待方仍活着时销毁）。
        // 绝不能退化成「计数到达即完成」——那正是本轮要消除的判据。
        if (quiesce_outcome == QuiesceOutcome::Empty && upload_lane_ && upload_lane_value_ != 0)
        {
            const VkResult wait = device_ ? device_->WaitIdleResult()
                                          : (test_device_idle_ ? VK_SUCCESS
                                                               : VK_ERROR_INITIALIZATION_FAILED);

            if (wait == VK_SUCCESS)
            {
                quiesce_outcome = QuiesceOutcome::Quiesced;
            }
            else if (wait == VK_ERROR_DEVICE_LOST)
            {
                quiesce_outcome = QuiesceOutcome::DeviceLostFinalized;
            }
            else
            {
                ++retained_not_proven_count_;

                MLogErrorF(SceneModule,"[GpuUploadQueue] Close 无法为 upload lane 取得设备级完成证明（vk={}）：保留信号量与队列（第 {} 次）",
                          static_cast<int>(wait), retained_not_proven_count_);

                return CloseResult::BlockedNotProven;
            }
        }

        // R1-a：静默未证明 ⇒ 一个设备侧对象、一个任务、一份 staging 都不释放。
        // 继续往下走就是在 GPU 仍可能引用时 vkFreeCommandBuffers 并 delete 任务
        // （连带释放 staging），正是"析构做不可失败清理"的形态。
        if (quiesce_outcome == QuiesceOutcome::NotProven)
        {
            ++retained_not_proven_count_;

            MLogErrorF(SceneModule,"[GpuUploadQueue] Close 被拒绝：静默未证明，保留命令缓冲/传输环/在飞任务与 staging（可重试，第 {} 次）",
                      retained_not_proven_count_);

            return CloseResult::BlockedNotProven;
        }

        // ① 先摘出全部就绪任务并结算，再在锁外通知一次。回调执行时任务已不在
        //    就绪表/任务表，重入 Update 或 Enqueue 不会看到仍在排队的同一对象。
        ValueArray<GpuUploadTask *> queued_notify;
        {
            MutexLock lock(&mutex_);
            int total = 0;
            for (int p = 0; p < static_cast<int>(UploadPriority::Count); ++p)
                total += task_scheduler.QueuedTasks(size_t(p)).GetCount();
            if (total > 0 && !queued_notify.Reserve(total))
            {
                ++retained_not_proven_count_;
                LogErrorF("[GpuUploadQueue] Close could not reserve queued notifications; retaining tasks");
                return CloseResult::BlockedNotProven;
            }

            for (int p = 0; p < static_cast<int>(UploadPriority::Count); ++p)
            {
                ValueArray<GpuUploadTask *> &queued = task_scheduler.QueuedTasks(size_t(p));
                for (int i = 0; i < queued.GetCount(); ++i)
                {
                    GpuUploadTask *task = queued[i];
                    if (!task)
                        continue;
                    task->state = UploadTaskState::Cancelled;
                    task->settled = true;
                    if (task->target_buffer)
                        task->target_buffer->InvalidateContent();
                    task_scheduler.Unregister(task);
                    queued_notify.Add(task);
                }
                queued.Clear();
            }
        }

        for (int i = 0; i < queued_notify.GetCount(); ++i)
        {
            GpuUploadTask *task = queued_notify[i];
            if (task->on_complete)
                task->on_complete(task, task->user_data);
            delete task;
        }

        // 在飞任务已由 Quiesce 通知（含不可判定提交），此处不再重复派发。

        // ② 释放设备侧辅助对象（WaitIdle 已保证无批次还引用它们）
        SAFE_CLEAR(transfer_ring_);
        SAFE_CLEAR(graphics_ring_);
        SAFE_CLEAR(transfer_cmd_buf_);
        SAFE_CLEAR(graphics_cmd_buf_);
        SAFE_CLEAR(transfer_queue_);
        SAFE_CLEAR(graphics_queue_);

        // upload lane 不能无条件 `SAFE_CLEAR`：Quiesce 可能没真正静默（设备丢失 / 等待失败），
        // 那时它仍被 DMA 引用。只有证明「已无批次引用」才删，否则保留并如实上报
        // —— fail-closed 的泄漏远好过一个静默的 UAF。
        if (upload_lane_)
        {
            // R1-b：timeline 计数到达不证明「等待本信号量的主帧提交已结束」。
            //   · Quiesced            ⇒ 完成证据（已 WaitIdle，无批次引用）
            //   · DeviceLostFinalized  ⇒ 终结证据（命令被终结，不可能再完成）
            //   · 从未派发（值仍为 0） ⇒ 不可能存在等待者，可安全释放
            // 其余（含 `Empty` 但已有提交值）⇒ 无证明，保留并上报。
            const bool quiesced             = (quiesce_outcome == QuiesceOutcome::Quiesced);
            const bool device_lost_finalized = (quiesce_outcome == QuiesceOutcome::DeviceLostFinalized);
            const bool never_signalled      = (upload_lane_value_ == 0);

            const bool completion_proven = quiesced || never_signalled;

            ::hgl::render::vulkan::Semaphore *retired = nullptr;

            if (sync_ledger_.RetireSemaphore(upload_lane_handle_, retired,
                                             upload_lane_value_,
                                             completion_proven,
                                             completion_proven || device_lost_finalized,
                                             device_lost_finalized)
                && retired == upload_lane_)
            {
                delete retired;
            }
            else
            {
                MLogErrorF(SceneModule,"[GpuUploadQueue] upload lane 退役被拒（quiesce={}，已提交信号值={}）：保留对象不删，交由设备销毁时归因",
                          static_cast<int>(quiesce_outcome),
                          (unsigned long long)upload_lane_value_);
            }

            // 无论删没删都断开本队列的引用：载荷要么已销毁，要么责任已移交（保留泄漏可见）。
            upload_lane_        = nullptr;
            upload_lane_handle_ = ::hgl::render::vulkan::SyncSemaphoreHandle();
        }

        // ③ 释放在册任务（环形 staging 已随手销毁，任务只持有自己的缓冲）
        for (int p = 0; p < static_cast<int>(UploadPriority::Count); ++p)
        {
            for (int i = 0; i < task_scheduler.QueuedTasks(size_t(p)).GetCount(); ++i)
            {
                delete task_scheduler.QueuedTasks(size_t(p))[i];
            }
            task_scheduler.QueuedTasks(size_t(p)).Clear();
        }

        for (int i = 0; i < task_scheduler.InFlightTasks().GetCount(); ++i)
        {
            delete task_scheduler.InFlightTasks()[i];
        }
        task_scheduler.InFlightTasks().Clear();

        for (int i = 0; i < task_scheduler.CompletedTasks().GetCount(); ++i)
        {
            delete task_scheduler.CompletedTasks()[i];
        }
        task_scheduler.CompletedTasks().Clear();

        task_scheduler.ClearTaskTable();

        closed_ = true;
        return CloseResult::Closed;
    }

    GpuUploadQueue::~GpuUploadQueue()
    {
        // 析构不是销毁入口，只是最后一次提交关闭请求。
        //
        // 未证明静默时以上所有资源**保持未释放**：此刻已没有后续调用者能替它们
        // 取证，提前释放只会在 GPU 仍引用时换成另一种崩溃。责任按 O1
        // （leak_and_report）留给进程退出，并如实上报供关闭报告归因。
        if (Close() == CloseResult::BlockedNotProven)
        {
            MLogErrorF(SceneModule,"[GpuUploadQueue] 析构期关闭未证明静默：命令缓冲/传输环/在飞任务按残留保留，不释放（责任移交给进程退出）");
        }
    }

    void GpuUploadQueue::EnsureResources()
    {
        if (!device_)
            return;

        if (!transfer_ring_)
        {
            transfer_ring_ = new StagingRingBuffer();
            transfer_ring_->Init(device_, 16ULL * 1024 * 1024);
        }
        if (!graphics_ring_)
        {
            graphics_ring_ = new StagingRingBuffer();
            graphics_ring_->Init(device_, 16ULL * 1024 * 1024);
        }

        if (!transfer_queue_)
        {
            transfer_queue_ = device_->CreateTransferQueue("GpuUploadTransferQueue", 2);
        }
        if (!transfer_cmd_buf_)
        {
            transfer_cmd_buf_ = device_->CreateTransferTextureCommandBuffer("GpuUploadTransferCmdBuf");
        }
        if (!graphics_queue_)
        {
            graphics_queue_ = device_->CreateQueue("GpuUploadGraphicsQueue", 2);
        }
        if (!graphics_cmd_buf_)
        {
            graphics_cmd_buf_ = device_->CreateTextureCommandBuffer("GpuUploadGraphicsCmdBuf");
        }
        if (!upload_lane_)
        {
            upload_lane_ = device_->CreateTimelineSemaphore("GpuUploadLane");

            // 登记身份：析构处据此判断「现在能不能删」，而不是相信一句注释。
            if (upload_lane_)
                upload_lane_handle_ = sync_ledger_.AcquireSemaphore(upload_lane_);
        }
    }

    uint64_t GpuUploadQueue::Enqueue(GpuUploadTask *task)
    {
        if (!task)
            return 0;

        uint64_t task_id = 0;
        bool rejected = false;
        bool failed = false;
        bool wait_immediate = false;

        {
            MutexLock lock(&mutex_);

            if (!task_scheduler.IsShuttingDown())
            {
                task_id = task_scheduler.NextTaskID();
                task->task_id = task_id;
                task->state = UploadTaskState::Queued;

                // 自动判定后端（仅在 GPU 专用 Transfer DMA 与 Graphics DMA 之间选择）
                if (task->backend == UploadBackendType::Auto)
                {
                    if (task->kind == GpuUploadKind::BufferToBuffer)
                    {
                        task->backend = (device_ && device_->GetTransferFamilyIndex() != VK_QUEUE_FAMILY_IGNORED)
                            ? UploadBackendType::GpuTransferDma : UploadBackendType::GpuGraphicsDma;
                    }
                    else if (device_ && device_->GetTransferFamilyIndex() != VK_QUEUE_FAMILY_IGNORED &&
                        !task->auto_mipmaps && task->priority != UploadPriority::Immediate)
                    {
                        task->backend = UploadBackendType::GpuTransferDma;
                    }
                    else
                    {
                        task->backend = UploadBackendType::GpuGraphicsDma;
                    }
                }

                task_scheduler.Register(task);

                if (task->priority == UploadPriority::Immediate)
                {
                    const DispatchOutcome outcome = DispatchTask(task);
                    if (outcome == DispatchOutcome::Submitted)
                        wait_immediate = true;
                    else if (outcome == DispatchOutcome::Deferred)
                        DeferTask(task);
                    else
                    {
                        FailTask(task, u8"immediate dispatch failed");
                        failed = true;
                    }
                }
                else
                    task_scheduler.PushQueued(task);
            }
            else
                rejected = true;
        }

        if (rejected)
        {
            task->state = UploadTaskState::Cancelled;
            task->settled = true;
            if (task->staging_reclaimed_by_caller_on_reject)
            {
                task->staging_buffer = nullptr;
                if (task->tci)
                    task->tci->buffer = nullptr;
            }
            if (task->on_complete)
                task->on_complete(task, task->user_data);
            LogWarningF("[GpuUploadQueue] Enqueue rejected during shutdown（任务与其 staging 一并销毁）");
            delete task;
            return 0;
        }

        if (failed)
        {
            if (task->on_complete)
                task->on_complete(task, task->user_data);
            delete task;
            return task_id;
        }

        if (wait_immediate)
            WaitTask(task_id);
        return task_id;
    }

    bool GpuUploadQueue::CancelUpload(uint64_t task_id)
    {
        MutexLock lock(&mutex_);
        return task_scheduler.Cancel(task_id);
    }

    UploadTaskState GpuUploadQueue::GetTaskState(uint64_t task_id)
    {
        MutexLock lock(&mutex_);
        return task_scheduler.State(task_id);
    }

    uint32 GpuUploadQueue::CountUnfinishedTextureUploads(const ::hgl::render::vulkan::Texture *texture)
    {
        if (!texture) return 0;
        MutexLock lock(&mutex_);
        uint32 count = 0;
        for (size_t p = 0; p < static_cast<size_t>(UploadPriority::Count); ++p)
        {
            ValueArray<GpuUploadTask *> &queued = task_scheduler.QueuedTasks(p);
            for (int i = 0; i < queued.GetCount(); ++i)
                if (queued[i] && queued[i]->target_texture == texture && !queued[i]->settled)
                    ++count;
        }
        ValueArray<GpuUploadTask *> &inflight = task_scheduler.InFlightTasks();
        for (int i = 0; i < inflight.GetCount(); ++i)
            if (inflight[i] && inflight[i]->target_texture == texture && !inflight[i]->settled)
                ++count;
        return count;
    }

    GpuUploadTask *GpuUploadQueue::FindTask(uint64_t task_id)
    {
        MutexLock lock(&mutex_);
        return task_scheduler.Find(task_id);
    }

    bool GpuUploadQueue::MarkTaskInFlightForTesting(uint64_t task_id)
    {
        MutexLock lock(&mutex_);

        GpuUploadTask *task = task_scheduler.Find(task_id);

        if (!task || task->state != UploadTaskState::Queued)
            return false;

        // 与真实派发路径同序：先从就绪队列摘除，置状态，再进在飞表。
        task_scheduler.RemoveFromQueues(task);
        task->state = UploadTaskState::InFlight;
        task_scheduler.MarkInFlight(task);

        return true;
    }

    void GpuUploadQueue::WaitTask(uint64_t task_id)
    {
        GpuUploadTask *task = FindTask(task_id);
        if (!task)
            return;

        if (task->state == UploadTaskState::Queued)
        {
            bool submitted = false;
            bool failed = false;

            {
                MutexLock lock(&mutex_);
                task = task_scheduler.Find(task_id);
                if (!task)
                    return;
                if (task->state == UploadTaskState::Queued)
                {
                    task_scheduler.RemoveFromQueues(task);

                    for (int spin = 0; spin < 5000; ++spin)
                    {
                        const DispatchOutcome outcome = DispatchTask(task);

                        if (outcome == DispatchOutcome::Submitted)
                        {
                            submitted = true;
                            break;
                        }
                        if (outcome == DispatchOutcome::Failed)
                        {
                            FailTask(task, u8"sync dispatch failed");
                            failed = true;
                            break;
                        }

                        for (int i = 0; i < task_scheduler.InFlightTasks().GetCount(); ++i)
                        {
                            GpuUploadTask *const other = task_scheduler.InFlightTasks()[i];
                            if (other && other != task && other->uses_recorded)
                                ReportBufferTaskCompletion(other);
                        }

                        hgl::SleepSecond(0.001);
                    }

                    if (!submitted && !failed)
                    {
                        LogWarningF("[GpuUploadQueue] WaitTask could not dispatch task={} synchronously; deferring",
                                   static_cast<unsigned long long>(task->task_id));
                        DeferTask(task);
                        return;
                    }
                }
                else if (task->state == UploadTaskState::InFlight)
                    submitted = true;
            }

            if (failed)
            {
                if (task->on_complete)
                    task->on_complete(task, task->user_data);
                delete task;
                return;
            }
            if (!submitted)
                return;
        }

        task = FindTask(task_id);
        if (!task)
            return;

        if (task->state == UploadTaskState::InFlight)
        {
            if (task->submit_unknown)
            {
                LogErrorF("[GpuUploadQueue] WaitTask refuses to complete undeterminable task={}",
                         static_cast<unsigned long long>(task->task_id));
                return;
            }

            if (task->backend == UploadBackendType::GpuTransferDma)
            {
                if(!transfer_queue_)
                {
                    LogErrorF("[GpuUploadQueue] CompleteTask has no transfer queue for in-flight task={}",
                             static_cast<unsigned long long>(task->task_id));
                    return;
                }
                if(!transfer_queue_->WaitLastSubmitFence()&&!transfer_queue_->WaitQueue())
                {
                    LogErrorF("[GpuUploadQueue] CompleteTask could not drain transfer queue task={}",
                             static_cast<unsigned long long>(task->task_id));
                    return;
                }
            }
            else if (graphics_queue_)
            {
                if(!graphics_queue_->WaitLastSubmitFence()&&!graphics_queue_->WaitQueue())
                {
                    LogErrorF("[GpuUploadQueue] CompleteTask could not drain graphics queue task={}",
                             static_cast<unsigned long long>(task->task_id));
                    return;
                }
            }
            else
            {
                LogErrorF("[GpuUploadQueue] CompleteTask has no queue for in-flight task={}",
                         static_cast<unsigned long long>(task->task_id));
                return;
            }

            bool settled = false;
            {
                MutexLock lock(&mutex_);
                task = task_scheduler.Find(task_id);
                if (!task)
                    return;
                if (SettleTask(task))
                {
                    task_scheduler.RemoveFromInFlight(task);
                    settled = true;
                }
                else
                    LogWarningF("[GpuUploadQueue] WaitTask evidence not proven task={}; leaving it in flight",
                               static_cast<unsigned long long>(task->task_id));
            }

            if (settled)
            {
                if (task->on_complete)
                    task->on_complete(task, task->user_data);
                MutexLock lock(&mutex_);
                task_scheduler.PushCompleted(task);
            }
        }
    }

    GpuUploadQueue::DispatchOutcome GpuUploadQueue::DispatchTask(GpuUploadTask *task)
    {
        if (!task)
            return DispatchOutcome::Failed;

        // 缓冲支路（几何/SSBO 等原始字节）与载荷无关，统一走 CopyBuffer 派发
        if (task->kind == GpuUploadKind::BufferToBuffer)
            return DispatchBufferToBuffer(task);

        switch (task->backend)
        {
            case UploadBackendType::GpuTransferDma:
                return DispatchGpuTransferDma(task);
            case UploadBackendType::GpuGraphicsDma:
            default:
                return DispatchGpuGraphicsDma(task);
        }
    }

    void GpuUploadQueue::FailTask(GpuUploadTask *task, const char8_t *reason)
    {
        if (!task)
            return;

        LogErrorF("[GpuUploadQueue] task {} failed permanently: {}",
                 static_cast<unsigned long long>(task->task_id),
                 reason ? reason : u8"unknown");

        // 内容权威：调用方通常在**发出上传前**就为新字节捕获了镜像。这次上传既然
        // 没有落定，目标上的字节就不是那份镜像 —— 必须撤销，否则无损卸载/恢复
        // 会把「从未写进显存」的字节当成最新内容写回去。版本水位由 Invalidate 保留，
        // 因此陈旧版本不会因为撤销而重新变得可入册。
        if (task->target_buffer)
            task->target_buffer->InvalidateContent();

        // 退还 staging 记账。只有真正挂上了 staging 缓冲的任务才被记过账
        // （各派发路径都在 staging 就位之后才 += staging_bytes）。
        if (task->staging_buffer)
        {
            task_scheduler.ReleaseStagingBytes(task->staging_bytes);
            if (task->is_ring_staging)
            {
                if (task->backend == UploadBackendType::GpuTransferDma && transfer_ring_)
                    transfer_ring_->Free(task->task_id);
                else if (graphics_ring_)
                    graphics_ring_->Free(task->task_id);
            }
            else if (task->owns_staging)
            {
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(task->staging_buffer);
            }
            task->staging_buffer = nullptr;
        }

        task->state = UploadTaskState::Cancelled;
        task->settled = true;
        task_scheduler.Unregister(task);
        // 回调与销毁由调用方释放 mutex_ 后执行。
    }

    void GpuUploadQueue::DeferTask(GpuUploadTask *task)
    {
        if (!task)
            return;

        const size_t priority = static_cast<size_t>(task->priority);
        const size_t bucket = priority < static_cast<size_t>(UploadPriority::Count)
                            ? priority : static_cast<size_t>(UploadPriority::Normal);

        // 放回队首：保持同优先级内的原始先后次序，并保证下一轮 Update 必定重试。
        task_scheduler.DeferToHead(task);
    }

    GpuUploadQueue::DispatchOutcome GpuUploadQueue::DispatchGpuTransferDma(GpuUploadTask *task)
    {
        if (!task || !task->tci || !task->target_texture || !device_)
            return DispatchOutcome::Failed;

        EnsureResources();

        if(!transfer_queue_||!transfer_cmd_buf_)
        {
            LogErrorF("[GpuUploadQueue] GpuTransferDma missing queue or command buffer");
            return DispatchOutcome::Failed;
        }
        if(!transfer_queue_->WaitLastSubmitFence())
        {
            // 上一批 DMA 仍在执行 ⇒ 只是"暂时不可派发"，任务必须留在队列里下轮重试，
            // 不能当作失败丢弃（否则上层回调永不到达）。
            LogDebugF("[GpuUploadQueue] GpuTransferDma prior submission still in flight; retry next update");
            return DispatchOutcome::Deferred;
        }

        ::hgl::render::vulkan::TextureCreateInfo *tci = task->tci;
        ::hgl::render::vulkan::Texture *tex = task->target_texture;
        VkImage image = tex->GetImage();
        if (image == VK_NULL_HANDLE)
            return DispatchOutcome::Failed;

        const VkDeviceSize total_bytes = tci->total_bytes > 0 ? tci->total_bytes : (tci->buffer ? tci->buffer->GetSize() : 0);
        if (total_bytes == 0)
        {
            LogErrorF("[GpuUploadQueue] GpuTransferDma failed: zero total bytes");
            return DispatchOutcome::Failed;
        }

        task->staging_bytes = total_bytes;

        if (tci->buffer)
        {
            // 零拷贝直通：直接接管 tci->buffer 作为 Transfer 源缓冲，消除额外的 CPU 内存分配与 memcpy
            task->staging_buffer = tci->buffer;
            tci->buffer = nullptr;
            task->is_ring_staging = false;
            task->ring_offset = tci->data_offset;   // Direct-to-Staging：像素可从缓冲内偏移处开始(如文件头之后)
        }
        else if (tci->pixels)
        {
            void *mapped_ptr = nullptr;
            VkDeviceSize ring_offset = 0;
            if (transfer_ring_ && transfer_ring_->Allocate(task->task_id, total_bytes, ring_offset, mapped_ptr))
            {
                memcpy(mapped_ptr, tci->pixels, total_bytes);
                task->staging_buffer = transfer_ring_->GetBuffer();
                task->is_ring_staging = true;
                task->ring_offset = ring_offset;
            }
            else
            {
                task->staging_buffer = device_->CreateBuffer(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, total_bytes);
                if (!task->staging_buffer)
                    return DispatchOutcome::Failed;

                task->is_ring_staging = false;
                task->ring_offset = 0;

                void *dst = task->staging_buffer->Map();
                if (dst)
                {
                    memcpy(dst, tci->pixels, total_bytes);
                    task->staging_buffer->Unmap();
                }
            }
        }
        else
        {
            LogErrorF("[GpuUploadQueue] GpuTransferDma failed: no pixel data or buffer");
            return DispatchOutcome::Failed;
        }

        task_scheduler.AddStagingBytes(task->staging_bytes);

        const uint32_t mip_levels = tci->target_mipmaps > 0 ? tci->target_mipmaps : 1;

        if(!transfer_cmd_buf_->Begin())
        {
            LogErrorF("[GpuUploadQueue] GpuTransferDma command buffer begin failed task={}",
                     static_cast<unsigned long long>(task->task_id));
            return DispatchOutcome::Failed;
        }

        const uint32_t upload_base_layer = task->target_base_layer;
        const uint32_t upload_layers = task->target_layer_count ? task->target_layer_count : 1;
        const bool cube_mip_major = task->cube_mip_major && upload_layers == 6;

        VkImageSubresourceRange subresource_range{};
        subresource_range.aspectMask = tex->GetAspect();
        if (task->target_mip_count > 0)
        {
            ValueArray<VkBufferImageCopy> copies;
            if (!BuildProgressiveImageCopies(task, tex, copies))
            {
                LogErrorF("[GpuUploadQueue] invalid progressive mip/layer/region task={} base={} count={} mips={} layers={} at={} total_layers={} region={}x{} extent={}x{} src_bytes={} payload={} auto={}",
                          static_cast<unsigned long long>(task->task_id), task->target_base_mip, task->target_mip_count,
                          tex->GetMipLevel(), upload_layers, upload_base_layer, tex->GetLayerCount(),
                          task->upload_region.width, task->upload_region.height,
                          task->source_extent.width, task->source_extent.height,
                          task->source_level_bytes, task->tci->total_bytes, task->auto_mipmaps);
                return DispatchOutcome::Failed;
            }
            TransitionProgressiveSubresources(transfer_cmd_buf_, tex, task, true, true);
            transfer_cmd_buf_->CopyBufferToImage(task->staging_buffer->GetBuffer(), image,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, copies.GetCount(), copies.GetData());
            TransitionProgressiveSubresources(transfer_cmd_buf_, tex, task, false, true);
        }
        else {
        subresource_range.baseMipLevel = 0;
        subresource_range.levelCount = mip_levels;
        subresource_range.baseArrayLayer = upload_base_layer;
        subresource_range.layerCount = upload_layers;

        transfer_cmd_buf_->ImageMemoryBarrier2(
            image,
            VK_PIPELINE_STAGE_2_NONE,
            VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_NONE,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            subresource_range);

        AutoDeleteArray<VkBufferImageCopy> bic_list(mip_levels);
        bic_list.zero();
        VkDeviceSize offset = 0;
        uint32_t width = tci->extent.width;
        uint32_t height = tci->extent.height;
        uint32_t rolling_level_bytes = tci->mipmap_zero_total_bytes;

        for (uint32_t level = 0; level < mip_levels; ++level)
        {
            VkBufferImageCopy &bic = bic_list[level];
            bic.bufferOffset = task->ring_offset + offset;
            bic.bufferRowLength = 0;
            bic.bufferImageHeight = 0;
            bic.imageSubresource.aspectMask = tex->GetAspect();
            bic.imageSubresource.mipLevel = level;
            bic.imageSubresource.baseArrayLayer = upload_base_layer;
            bic.imageSubresource.layerCount = upload_layers;
            bic.imageOffset = {0, 0, 0};
            bic.imageExtent.width = width;
            bic.imageExtent.height = height;
            bic.imageExtent.depth = 1;

            const bool can_half_width = (width > 1);
            const bool can_half_height = (height > 1);

            uint32_t level_bytes = 0;
            VkDeviceSize stride = 0;
            if (::hgl::render::vulkan::IsBlockCompressedFormat(tex->GetFormat()))
            {
                if (::hgl::render::vulkan::GetBlockCompressedLevelBytes(tex->GetFormat(), width, height, level_bytes))
                    stride = level_bytes;
            }
            else
            {
                stride = rolling_level_bytes < 8 ? 8 : rolling_level_bytes;
                if (can_half_width) rolling_level_bytes >>= 1;
                if (can_half_height) rolling_level_bytes >>= 1;
            }

            // Cube 文件按 mip-major 排列：每级连续 6 个面；数组层源仍按单面链排列。
            offset += cube_mip_major ? (stride * 6) : (stride * upload_layers);

            if (can_half_width) width >>= 1;
            if (can_half_height) height >>= 1;
        }

        transfer_cmd_buf_->CopyBufferToImage(task->staging_buffer->GetBuffer(), image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, mip_levels, bic_list.data());

        transfer_cmd_buf_->ImageMemoryBarrier2(
            image,
            VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_ACCESS_2_NONE,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            subresource_range);

        }
        if(!transfer_cmd_buf_->End())
        {
            LogErrorF("[GpuUploadQueue] GpuTransferDma command buffer end failed task={}",
                     static_cast<unsigned long long>(task->task_id));
            return DispatchOutcome::Failed;
        }

        // upload lane：预览 signal 值（不推进游标；sem 为 null 时提交路径自动跳过 signal 项）；
        // 提交成功后才落地 ⇒ 等待方看到的每个值都已真正入队，失败也不会留下永不被 signal 的值
        const uint64_t lane_signal = upload_lane_ ? upload_lane_->PeekNextValue() : 0;
        ::hgl::render::vulkan::SemaphoreSubmit transfer_signal = ::hgl::render::vulkan::SemaphoreSubmit::Signal(upload_lane_, lane_signal);
        if (task->require_submission_proof)
        {
            const ::hgl::render::vulkan::SubmitResult sr = transfer_queue_->SubmitDetailed(transfer_cmd_buf_, nullptr, 0, &transfer_signal, 1);
            if (sr.IsSubmitted())
            {
                task->submission_token = sr.token;
                task->submit_queue = transfer_queue_;
                task->submit_cmd_buf = transfer_cmd_buf_;
                if (task->target_mip_count > 0)
                    CommitProgressiveSubresourceLayouts(tex, task);
                tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
            else if (!sr.IsDeterministicNotSubmitted())
            {
                task->submit_unknown = true;
                task->submit_queue = transfer_queue_;
                task->submit_cmd_buf = transfer_cmd_buf_;
                if (task->target_mip_count > 0)
                    CommitProgressiveSubresourceLayouts(tex, task);
                tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                task->state = UploadTaskState::InFlight;
                task_scheduler.MarkInFlight(task);
                return DispatchOutcome::Submitted;
            }
            else
            {
                LogErrorF("[GpuUploadQueue] progressive transfer not submitted task={}", static_cast<unsigned long long>(task->task_id));
                return DispatchOutcome::Failed;
            }
        }
        else if(!transfer_queue_->Submit(transfer_cmd_buf_, nullptr, 0, &transfer_signal, 1))
        {
            LogErrorF("[GpuUploadQueue] GpuTransferDma submit failed task={}",
                     static_cast<unsigned long long>(task->task_id));
            return DispatchOutcome::Failed;
        }
        if(lane_signal!=0)
        {
            upload_lane_->CommitSignalValue(lane_signal);
            upload_lane_value_=lane_signal;
        }
        if (task->target_mip_count > 0)
            CommitProgressiveSubresourceLayouts(tex, task);
        tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

        task->state = UploadTaskState::InFlight;
        task_scheduler.MarkInFlight(task);

        // Immediate 的等待与结算归 WaitTask，锁外才会通知完成。
        return DispatchOutcome::Submitted;
    }

    GpuUploadQueue::DispatchOutcome GpuUploadQueue::DispatchGpuGraphicsDma(GpuUploadTask *task)
    {
        if (!task || !task->tci || !task->target_texture || !device_)
            return DispatchOutcome::Failed;

        EnsureResources();

        if(!graphics_queue_||!graphics_cmd_buf_)
        {
            LogErrorF("[GpuUploadQueue] GpuGraphicsDma missing queue or command buffer");
            return DispatchOutcome::Failed;
        }
        if(!graphics_queue_->WaitLastSubmitFence())
        {
            LogDebugF("[GpuUploadQueue] GpuGraphicsDma prior submission still in flight; retry next update");
            return DispatchOutcome::Deferred;
        }

        ::hgl::render::vulkan::TextureCreateInfo *tci = task->tci;
        ::hgl::render::vulkan::Texture *tex = task->target_texture;
        VkImage image = tex->GetImage();
        if (image == VK_NULL_HANDLE)
            return DispatchOutcome::Failed;

        const VkDeviceSize total_bytes = tci->total_bytes > 0 ? tci->total_bytes : (tci->buffer ? tci->buffer->GetSize() : 0);
        if (total_bytes == 0)
        {
            LogErrorF("[GpuUploadQueue] GpuGraphicsDma failed: zero total bytes");
            return DispatchOutcome::Failed;
        }

        task->staging_bytes = total_bytes;

        if (tci->buffer)
        {
            // 零拷贝直通：直接接管 tci->buffer 作为 Transfer 源缓冲，消除额外的 CPU 内存分配与 memcpy
            task->staging_buffer = tci->buffer;
            tci->buffer = nullptr;
            task->is_ring_staging = false;
            task->ring_offset = tci->data_offset;   // Direct-to-Staging：像素可从缓冲内偏移处开始(如文件头之后)
        }
        else if (tci->pixels)
        {
            void *mapped_ptr = nullptr;
            VkDeviceSize ring_offset = 0;
            if (graphics_ring_ && graphics_ring_->Allocate(task->task_id, total_bytes, ring_offset, mapped_ptr))
            {
                memcpy(mapped_ptr, tci->pixels, total_bytes);
                task->staging_buffer = graphics_ring_->GetBuffer();
                task->is_ring_staging = true;
                task->ring_offset = ring_offset;
            }
            else
            {
                task->staging_buffer = device_->CreateBuffer(VK_BUFFER_USAGE_TRANSFER_SRC_BIT, total_bytes);
                if (!task->staging_buffer)
                    return DispatchOutcome::Failed;

                task->is_ring_staging = false;
                task->ring_offset = 0;

                void *dst = task->staging_buffer->Map();
                if (dst)
                {
                    memcpy(dst, tci->pixels, total_bytes);
                    task->staging_buffer->Unmap();
                }
            }
        }
        else
        {
            LogErrorF("[GpuUploadQueue] GpuGraphicsDma failed: no pixel data or buffer");
            return DispatchOutcome::Failed;
        }

        task_scheduler.AddStagingBytes(task->staging_bytes);

        const uint32_t mip_levels = tci->target_mipmaps > 0 ? tci->target_mipmaps : 1;

        if(!graphics_cmd_buf_->Begin())
        {
            LogErrorF("[GpuUploadQueue] GpuGraphicsDma command buffer begin failed task={}",
                     static_cast<unsigned long long>(task->task_id));
            return DispatchOutcome::Failed;
        }

        const uint32_t upload_base_layer = task->target_base_layer;
        const uint32_t upload_layers = task->target_layer_count ? task->target_layer_count : 1;
        const bool cube_mip_major = task->cube_mip_major && upload_layers == 6;

        VkImageSubresourceRange subresource_range{};
        subresource_range.aspectMask = tex->GetAspect();
        if (task->target_mip_count > 0)
        {
            ValueArray<VkBufferImageCopy> copies;
            if (!BuildProgressiveImageCopies(task, tex, copies))
            {
                LogErrorF("[GpuUploadQueue] invalid progressive mip/layer/region task={} base={} count={} mips={} layers={} at={} total_layers={} region={}x{} extent={}x{} src_bytes={} payload={} auto={}",
                          static_cast<unsigned long long>(task->task_id), task->target_base_mip, task->target_mip_count,
                          tex->GetMipLevel(), upload_layers, upload_base_layer, tex->GetLayerCount(),
                          task->upload_region.width, task->upload_region.height,
                          task->source_extent.width, task->source_extent.height,
                          task->source_level_bytes, task->tci->total_bytes, task->auto_mipmaps);
                return DispatchOutcome::Failed;
            }
            TransitionProgressiveSubresources(graphics_cmd_buf_, tex, task, true, false);
            graphics_cmd_buf_->CopyBufferToImage(task->staging_buffer->GetBuffer(), image,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, copies.GetCount(), copies.GetData());
            TransitionProgressiveSubresources(graphics_cmd_buf_, tex, task, false, false);
        }
        else {
        subresource_range.baseMipLevel = 0;
        subresource_range.levelCount = mip_levels;
        subresource_range.baseArrayLayer = upload_base_layer;
        subresource_range.layerCount = upload_layers;

        graphics_cmd_buf_->ImageMemoryBarrier2(
            image,
            VK_PIPELINE_STAGE_2_NONE,
            VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_NONE,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            subresource_range);

        if (task->auto_mipmaps)
        {
            // 只拷贝 Level 0，然后 Blit 生成后续 Mipmaps
            VkBufferImageCopy bic{};
            bic.bufferOffset = task->ring_offset;
            bic.bufferRowLength = 0;
            bic.bufferImageHeight = 0;
            bic.imageSubresource.aspectMask = tex->GetAspect();
            bic.imageSubresource.mipLevel = 0;
            bic.imageSubresource.baseArrayLayer = upload_base_layer;
            bic.imageSubresource.layerCount = upload_layers;
            bic.imageOffset = {0, 0, 0};
            bic.imageExtent = tci->extent;
            bic.imageExtent.depth = 1;

            graphics_cmd_buf_->CopyBufferToImage(task->staging_buffer->GetBuffer(), image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
            ::hgl::render::vulkan::GenerateMipmaps(graphics_cmd_buf_, image, tex->GetAspect(), tci->extent, mip_levels, upload_base_layer, upload_layers);
        }
        else
        {
            AutoDeleteArray<VkBufferImageCopy> bic_list(mip_levels);
            bic_list.zero();
            VkDeviceSize offset = 0;
            uint32_t width = tci->extent.width;
            uint32_t height = tci->extent.height;
            uint32_t rolling_level_bytes = tci->mipmap_zero_total_bytes;

            for (uint32_t level = 0; level < mip_levels; ++level)
            {
                VkBufferImageCopy &bic = bic_list[level];
                bic.bufferOffset = task->ring_offset + offset;
                bic.bufferRowLength = 0;
                bic.bufferImageHeight = 0;
                bic.imageSubresource.aspectMask = tex->GetAspect();
                bic.imageSubresource.mipLevel = level;
                bic.imageSubresource.baseArrayLayer = upload_base_layer;
                bic.imageSubresource.layerCount = upload_layers;
                bic.imageOffset = {0, 0, 0};
                bic.imageExtent.width = width;
                bic.imageExtent.height = height;
                bic.imageExtent.depth = 1;

                const bool can_half_width = (width > 1);
                const bool can_half_height = (height > 1);

                uint32_t level_bytes = 0;
                VkDeviceSize stride = 0;
                if (::hgl::render::vulkan::IsBlockCompressedFormat(tex->GetFormat()))
                {
                    if (::hgl::render::vulkan::GetBlockCompressedLevelBytes(tex->GetFormat(), width, height, level_bytes))
                        stride = level_bytes;
                }
                else
                {
                    stride = rolling_level_bytes < 8 ? 8 : rolling_level_bytes;
                    if (can_half_width) rolling_level_bytes >>= 1;
                    if (can_half_height) rolling_level_bytes >>= 1;
                }

                offset += cube_mip_major ? (stride * 6) : (stride * upload_layers);

                if (can_half_width) width >>= 1;
                if (can_half_height) height >>= 1;
            }

            graphics_cmd_buf_->CopyBufferToImage(task->staging_buffer->GetBuffer(), image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, mip_levels, bic_list.data());
        }

        if (!task->auto_mipmaps)
        {
            // 非自动生成路径：全部 mip 层由拷贝写入，统一停在 TRANSFER_DST
            graphics_cmd_buf_->ImageMemoryBarrier2(
                image,
                VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_ACCESS_2_SHADER_READ_BIT,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                subresource_range);
        }
        // 自动生成路径：GenerateMipmaps 内部已逐层把 0..mip_levels-1 转换到 SHADER_READ_ONLY，
        // 这里若再以 TRANSFER_DST 为 oldLayout 整体转换一次，会与已记录的布局冲突(VUID 01197)。

        }
        if(!graphics_cmd_buf_->End())
        {
            LogErrorF("[GpuUploadQueue] GpuGraphicsDma command buffer end failed task={}",
                     static_cast<unsigned long long>(task->task_id));
            return DispatchOutcome::Failed;
        }

        if (task->require_submission_proof)
        {
            const ::hgl::render::vulkan::SubmitResult sr = graphics_queue_->SubmitDetailed(graphics_cmd_buf_, nullptr, 0, nullptr, 0);
            if (sr.IsSubmitted())
            {
                task->submission_token = sr.token;
                task->submit_queue = graphics_queue_;
                task->submit_cmd_buf = graphics_cmd_buf_;
                if (task->target_mip_count > 0)
                    CommitProgressiveSubresourceLayouts(tex, task);
                tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
            else if (!sr.IsDeterministicNotSubmitted())
            {
                task->submit_unknown = true;
                task->submit_queue = graphics_queue_;
                task->submit_cmd_buf = graphics_cmd_buf_;
                if (task->target_mip_count > 0)
                    CommitProgressiveSubresourceLayouts(tex, task);
                tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                task->state = UploadTaskState::InFlight;
                task_scheduler.MarkInFlight(task);
                return DispatchOutcome::Submitted;
            }
            else
                return DispatchOutcome::Failed;
        }
        else if(!graphics_queue_->Submit(graphics_cmd_buf_, nullptr, 0, nullptr, 0))
        {
            LogErrorF("[GpuUploadQueue] GpuGraphicsDma submit failed task={}",
                     static_cast<unsigned long long>(task->task_id));
            return DispatchOutcome::Failed;
        }

        if (task->target_mip_count > 0)
            CommitProgressiveSubresourceLayouts(tex, task);
        tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

        task->state = UploadTaskState::InFlight;
        task_scheduler.MarkInFlight(task);

        // Immediate 的等待与结算归 WaitTask，锁外才会通知完成。
        return DispatchOutcome::Submitted;
    }

    uint64_t GpuUploadQueue::EnqueueBufferCopyRegions(::hgl::render::vulkan::Buffer *staging, ::hgl::render::vulkan::BufferOwner *target,
        const ValueArray<BufferCopyRegion> &regions, UploadPriority priority,
        void (*on_complete)(GpuUploadTask *, void *), void *user_data, bool owns_staging,
        uint32_t owner_tag)
    {
        if (!staging || !target || regions.IsEmpty())
        {
            LogErrorF("[GpuUploadQueue] EnqueueBufferCopyRegions: invalid args");
            return 0;
        }

        GpuUploadTask *task = new GpuUploadTask();
        task->kind           = GpuUploadKind::BufferToBuffer;
        task->priority       = priority;
        task->backend        = UploadBackendType::Auto;
        task->staging_buffer = staging;
        task->owns_staging   = owns_staging;
        task->is_ring_staging = false;
        task->target_buffer  = target;
        // 终态回调必须原样落到任务上：缓冲支路此前只接了参数却没赋值，
        // 于是「成功/丢弃/失败」的证据永远交不到发起方手里（纹理支路在
        // TextureManager 里是显式赋值的）。
        task->on_complete    = on_complete;
        task->user_data      = user_data;
        task->owner_tag      = owner_tag;
        for (int i = 0; i < regions.GetCount(); ++i)
            task->copy_regions.Add(regions[i]);

        VkDeviceSize total = 0;
        for (int i = 0; i < regions.GetCount(); ++i)
            total += regions[i].size;
        task->staging_bytes = total;

        return Enqueue(task);
    }

    uint64_t GpuUploadQueue::EnqueueBufferCopy(::hgl::render::vulkan::Buffer *staging, VkDeviceSize src_offset,
        ::hgl::render::vulkan::BufferOwner *target, VkDeviceSize dst_offset, VkDeviceSize size, UploadPriority priority,
        void (*on_complete)(GpuUploadTask *, void *), void *user_data, bool owns_staging,
        uint32_t owner_tag)
    {
        BufferCopyRegion region;
        region.src_offset = src_offset;
        region.dst_offset = dst_offset;
        region.size       = size;

        ValueArray<BufferCopyRegion> regions;
        regions.Add(region);
        return EnqueueBufferCopyRegions(staging, target, regions, priority, on_complete, user_data,
                                        owns_staging, owner_tag);
    }

    GpuUploadQueue::DispatchOutcome GpuUploadQueue::DispatchBufferToBuffer(GpuUploadTask *task)
    {
        if (!task || !task->staging_buffer || !task->target_buffer || !device_)
        {
            LogErrorF("[GpuUploadQueue] BufferToBuffer dispatch: missing staging({:p}) or target({:p})",
                     task ? (void *)task->staging_buffer : nullptr,
                     task ? (void *)task->target_buffer : nullptr);
            return DispatchOutcome::Failed;
        }

        EnsureResources();

        const bool via_transfer = (task->backend == UploadBackendType::GpuTransferDma);
        ::hgl::render::vulkan::Queue *queue      = via_transfer ? transfer_queue_      : graphics_queue_;
        ::hgl::render::vulkan::TextureCmdBuffer *cmd_buf = via_transfer ? transfer_cmd_buf_  : graphics_cmd_buf_;
        if (!queue || !cmd_buf)
        {
            LogErrorF("[GpuUploadQueue] BufferToBuffer missing {} queue or command buffer",
                     via_transfer ? u8"transfer" : u8"graphics");
            return DispatchOutcome::Failed;
        }
        // 同一命令单元的用途账必须先由本队列回报完成，才能再次 Begin。
        // `Begin` 内部的 `PollUseCompletions` 会先行证明并随后被 reset 清空提交
        // 记账；若队列之后才回报，就会得到“未知提交”，任务永远无法终结
        // （共享 staging 的多个上传任务正好会踩到）。
        // 未知提交不参与此判据：它的终态由 Quiesce 统一给出。
        for (int i = 0; i < task_scheduler.InFlightTasks().GetCount(); ++i)
        {
            GpuUploadTask *const other = task_scheduler.InFlightTasks()[i];

            if (!other || other == task || other->submit_cmd_buf != cmd_buf)
                continue;

            if (other->uses_recorded && !other->completion_reported && !other->submit_unknown
                && !other->settled)
            {
                LogDebugF("[GpuUploadQueue] BufferToBuffer still holds unreported evidence; retry next update");
                return DispatchOutcome::Deferred;
            }
        }

        if (!queue->WaitLastSubmitFence())
        {
            LogDebugF("[GpuUploadQueue] BufferToBuffer prior submission still in flight; retry next update");
            return DispatchOutcome::Deferred;
        }

        const VkBuffer src = task->staging_buffer->GetBuffer();
        const VkBuffer dst = task->target_buffer->GetBuffer();
        if (src == VK_NULL_HANDLE || dst == VK_NULL_HANDLE)
            return DispatchOutcome::Failed;

        const ValueArray<BufferCopyRegion> &regions = task->ResolveCopyRegions();
        const VkDeviceSize src_cap = task->staging_buffer->GetSize();
        const VkDeviceSize dst_cap = task->target_buffer->GetSize();
        VkDeviceSize region_total = 0;
        for (int i = 0; i < regions.GetCount(); ++i)
        {
            const BufferCopyRegion &r = regions[i];
            if (r.size == 0 || r.src_offset + r.size > src_cap || r.dst_offset + r.size > dst_cap)
            {
                LogErrorF("[GpuUploadQueue] BufferToBuffer region {} out of range (src={}+{}/{} dst={}+{}/{})",
                         i,
                         (unsigned long long)r.src_offset, (unsigned long long)r.size, (unsigned long long)src_cap,
                         (unsigned long long)r.dst_offset, (unsigned long long)r.size, (unsigned long long)dst_cap);
                return DispatchOutcome::Failed;
            }
            region_total += r.size;
        }
        if (task->staging_bytes == 0)
            task->staging_bytes = region_total;

        task_scheduler.AddStagingBytes(task->staging_bytes);

        if (!cmd_buf->Begin())
        {
            LogErrorF("[GpuUploadQueue] BufferToBuffer command buffer begin failed task={}",
                     static_cast<unsigned long long>(task->task_id));
            return DispatchOutcome::Failed;
        }

        // ── R3：登记源/目标用途 ────────────────────────────────────────────
        //
        // 「命令实际读写目标」必须由用途集合证明，而不是靠调用方自觉：
        //  - 源 = Read（可与他人复用同一槽位）；
        //  - 目标 = Write（独占），并把源纳入依赖闭包 ⇒ 退休门要等两者都证明完成。
        //
        // Begin() 内部已做「所有者确认重置」，但**在飞提交未证明完成前拒绝重置**，
        // 此时集合停在 Submitted 而非 Recording。绝不猜完成、绝不静默丢弃旧用途：
        // 收口本轮录制后按 Deferred 交回下一轮 Update（那时完成证明已回报）。
        if (cmd_buf->GetUseSet().GetState() != ::hgl::render::vulkan::ResourceUseSetState::Recording)
        {
            cmd_buf->End();

            if (cmd_buf->GetUseSet().IsFrozen())
            {
                // 不可判定提交已把本命令单元隔离：用途再也登记不进去，证据链断了。
                // 诚实终态失败 —— 既不静默无限重试，也不「无证据继续上传」。
                LogErrorF("[GpuUploadQueue] BufferToBuffer use-set frozen (state={}); refusing to upload without evidence",
                         ::hgl::render::vulkan::ResourceUseSetStateName(cmd_buf->GetUseSet().GetState()));
                return DispatchOutcome::Failed;
            }

            LogDebugF("[GpuUploadQueue] BufferToBuffer use-set not recording (state={}); retry next update",
                     ::hgl::render::vulkan::ResourceUseSetStateName(cmd_buf->GetUseSet().GetState()));
            return DispatchOutcome::Deferred;
        }

        task->src_key = task->staging_buffer->GetResourceIdentity();
        task->dst_key = task->target_buffer->GetResourceIdentity();

        const ::hgl::render::vulkan::FrameDiag src_diag = cmd_buf->RecordResourceUse(task->src_key, ::hgl::render::vulkan::ResourceUsage::Read, task->src_lease);
        if (!src_diag.Ok())
        {
            LogErrorF("[GpuUploadQueue] BufferToBuffer source use rejected task={} status={} reason={}",
                     static_cast<unsigned long long>(task->task_id),
                     ::hgl::render::vulkan::FrameSubmitStatusName(src_diag.status), src_diag.reason);
            cmd_buf->End();
            cmd_buf->RequestUseDiscard("buffer-copy-source-use-rejected");
            cmd_buf->ConfirmUseDiscard("buffer-copy-source-use-rejected");
            return DispatchOutcome::Failed;
        }

        const ::hgl::render::vulkan::ResourceIdentity copy_deps[1] = { task->src_key };
        const ::hgl::render::vulkan::FrameDiag dst_diag = cmd_buf->RecordResourceUseWithDeps(
            task->dst_key, ::hgl::render::vulkan::ResourceUsage::Write, copy_deps, 1u, task->dst_lease);
        if (!dst_diag.Ok())
        {
            LogErrorF("[GpuUploadQueue] BufferToBuffer target use rejected task={} status={} reason={}",
                     static_cast<unsigned long long>(task->task_id),
                     ::hgl::render::vulkan::FrameSubmitStatusName(dst_diag.status), dst_diag.reason);
            cmd_buf->End();
            cmd_buf->RequestUseDiscard("buffer-copy-target-use-rejected");
            cmd_buf->ConfirmUseDiscard("buffer-copy-target-use-rejected");
            return DispatchOutcome::Failed;
        }
        task->uses_recorded = true;

        // 目标缓冲可见性屏障。与纹理支路的 ImageMemoryBarrier2 同一套约定：
        // 跨队列次序统一由 upload lane（timeline semaphore）保证，屏障仅描述访问/阶段依赖。
        cmd_buf->BufferMemoryBarrier2(dst,
            VK_PIPELINE_STAGE_2_NONE,
            VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_NONE,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            0, VK_WHOLE_SIZE);

        AutoDeleteArray<VkBufferCopy> copies(regions.GetCount());
        copies.zero();
        for (int i = 0; i < regions.GetCount(); ++i)
        {
            copies[i].srcOffset = regions[i].src_offset;
            copies[i].dstOffset = regions[i].dst_offset;
            copies[i].size      = regions[i].size;
        }
        vkCmdCopyBuffer(*cmd_buf, src, dst, static_cast<uint32_t>(regions.GetCount()), copies.data());

        cmd_buf->BufferMemoryBarrier2(dst,
            VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT,
            0, VK_WHOLE_SIZE);

        if (!cmd_buf->End())
        {
            LogErrorF("[GpuUploadQueue] BufferToBuffer command buffer end failed task={}",
                     static_cast<unsigned long long>(task->task_id));
            // 录制收口失败 ⇒ 本批次绝不会进驱动。已登记的用途必须走未提交 discard，
            // 否则 FailTask 销毁 staging 时用途集合还认为 GPU 在读它。
            cmd_buf->RequestUseDiscard("buffer-copy-end-failed");
            cmd_buf->ConfirmUseDiscard("buffer-copy-end-failed");
            task->uses_recorded = false;
            return DispatchOutcome::Failed;
        }

        // 与纹DMA支路一致：预览 signal 值，提交成功后才落地；主帧使用目标缓冲前等待最新值
        const uint64_t lane_signal = upload_lane_ ? upload_lane_->PeekNextValue() : 0;
        ::hgl::render::vulkan::SemaphoreSubmit buffer_signal = ::hgl::render::vulkan::SemaphoreSubmit::Signal(upload_lane_, lane_signal);

        // 三态提交：`SubmitDetailed` 在驱动返回后按真实结论把本命令单元的用途集合
        // 推进到 Commit（绑定真实 token）/ Cancel（确定未提交）/ MarkUnknown（可能已发出），
        // 并把凭据原样交出。旧的布尔 `Submit` 把这三件事压成一个 false：既丢凭据，
        // 也丢证据交接，于是「源/目标是否还被 GPU 使用」永远不可判定。
        const ::hgl::render::vulkan::SubmitResult submit_result = queue->SubmitDetailed(cmd_buf, nullptr, 0, &buffer_signal, 1);

        if (submit_result.IsSubmitted())
        {
            task->submission_token = submit_result.token;
            task->submit_queue     = queue;
            task->submit_cmd_buf   = cmd_buf;

            // 目标字节已由 GPU copy 改写：任何已有的 CPU 镜像都不再是最新内容。
            // 镜像只能由调用方按新内容重新捕获（含上传输入版本），不能沿用旧镜像。
            task->target_buffer->InvalidateContent();

            if (lane_signal != 0)
            {
                upload_lane_->CommitSignalValue(lane_signal);
                upload_lane_value_ = lane_signal;
            }
        }
        else if (submit_result.IsDeterministicNotSubmitted())
        {
            // 驱动确定未被调用 ⇒ 这是「未提交」，走 discard 协议而不是「提交失败」。
            // 预留已由 SubmitDetailed 取消；这里由所有者确认丢弃，使下一轮 Begin
            // 能重新 Open。lane 信号值绝不提交（没有批次会 signal 它）。
            cmd_buf->RequestUseDiscard(submit_result.reason);
            cmd_buf->ConfirmUseDiscard(submit_result.reason);
            task->uses_recorded = false;

            LogErrorF("[GpuUploadQueue] BufferToBuffer not submitted task={} reason={}",
                     static_cast<unsigned long long>(task->task_id), submit_result.reason);
            return DispatchOutcome::Failed;
        }
        else
        {
            // Failed / Unknown：驱动可能已发出 ⇒ 用途集合已被 SubmitDetailed 冻结为
            // Quarantined（绝不回滚成「未提交」）。staging 可能仍被 GPU 读取，
            // 因此**不在此销毁**：任务登记进在飞表并打不可判定标记，由 Update 保守
            // 收敛（终态回调照发，缓冲留到设备空闲证明之后随任务一起释放）。
            // 不可判定：copy 可能已经执行，目标内容因此可能已变。
            task->target_buffer->InvalidateContent();

            task->submit_unknown = true;
            task->submit_queue   = queue;
            task->submit_cmd_buf = cmd_buf;
            task->state = UploadTaskState::InFlight;
            task_scheduler.MarkInFlight(task);

            LogErrorF("[GpuUploadQueue] BufferToBuffer submit undeterminable task={} status={} reason={}",
                     static_cast<unsigned long long>(task->task_id),
                     ::hgl::render::vulkan::SubmitStatusName(submit_result.status), submit_result.reason);
            return DispatchOutcome::Submitted;
        }

        task->state = UploadTaskState::InFlight;
        task_scheduler.MarkInFlight(task);

        // Immediate 的同步等待与完成结算统一由 WaitTask 在锁外等待后完成，
        // Dispatch 只提交并登记在飞，不能持锁回调或提前销毁 staging。
        return DispatchOutcome::Submitted;
    }

    bool GpuUploadQueue::SettleTask(GpuUploadTask *task)
    {
        if (!task)
            return false;

        // 幂等：同一任务只允许一次预算退还与一次终态回调。
        if (task->settled)
            return true;

        // 证据未闭合 ⇒ 什么都不改：staging、目标与预算继续保活，下轮重试。
        // 这就是 WaitTask/Immediate 过去忽略返回值所造成的提前回收。
        if (task->kind == GpuUploadKind::BufferToImage && task->require_submission_proof)
        {
            if (!task->submission_token.IsValid() || !task->submit_queue ||
                !task->submit_queue->IsSubmissionComplete(task->submission_token))
                return false;
            task->completion_reported = true;
        }
        else if (!ReportBufferTaskCompletion(task))
            return false;

        if (task->staging_buffer)
        {
            task_scheduler.ReleaseStagingBytes(task->staging_bytes);

            if (!task->is_ring_staging && task->owns_staging)
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(task->staging_buffer);

            task->staging_buffer = nullptr;
        }

        if (task->is_ring_staging)
        {
            if (task->backend == UploadBackendType::GpuTransferDma && transfer_ring_)
                transfer_ring_->Free(task->task_id);
            else if (graphics_ring_)
                graphics_ring_->Free(task->task_id);
        }

        if (task->state == UploadTaskState::InFlight)
        {
            task->state = UploadTaskState::Completed;
        }
        else if (task->state == UploadTaskState::Discarded)
        {
            // 撤销也是终态：恰好通知一次（与 FailTask/析构同口径）
        }

        task->settled = true;
        if (task->state == UploadTaskState::Completed)
            task_scheduler.RecordCompletedId(task->task_id);
        task_scheduler.Unregister(task);
        // 完成表登记与回调由调用方在解锁后执行。
        return true;
    }

    bool GpuUploadQueue::ReportBufferTaskCompletion(GpuUploadTask *task)
    {
        if (!task || !task->uses_recorded)
            return true;

        if (task->completion_reported)
            return true;

        if (!task->submission_token.IsValid() || !task->submit_cmd_buf || !task->submit_queue)
            return false;

        // 只认本次提交的真实凭据：水位说的是「最后一次提交」，不是「这一次提交」。
        if (!task->submit_queue->IsSubmissionComplete(task->submission_token))
            return false;

        const ::hgl::render::vulkan::FrameDiag diag = task->submit_cmd_buf->GetUseSet().ReportCompletion(
            task->submission_token.queue_instance,
            task->submission_token.submit_serial,
            ::hgl::render::vulkan::DependencyCompletion::Complete);

        if (!diag.Ok() && diag.status != ::hgl::render::vulkan::FrameSubmitStatus::Already)
        {
            // 回报被拒 ≠ 完成：保留在飞状态下轮重试，绝不把证据缺口当成可回收。
            if (!task->completion_report_logged)
            {
                task->completion_report_logged = true;
                LogErrorF("[GpuUploadQueue] BufferToBuffer completion report rejected task={} status={} reason={}",
                         static_cast<unsigned long long>(task->task_id),
                         ::hgl::render::vulkan::FrameSubmitStatusName(diag.status), diag.reason);
            }
            return false;
        }

        // `Already` 同样是合法结算：该提交已由真实 oracle 证明过（可能是本轮 Poll
        // 证明后由 reset 换代收进有界收据环）。把它当失败会让任务永远无法终结。
        task->completion_reported = true;
        return true;
    }

    void GpuUploadQueue::Update()
    {
        ValueArray<GpuUploadTask *> cancelled_notify;
        ValueArray<GpuUploadTask *> completed_notify;
        ValueArray<GpuUploadTask *> failed_notify;

        {
            MutexLock lock(&mutex_);

            // 1. 检查已在飞任务的完成状态
            if (task_scheduler.InFlightTasks().GetCount() > 0)
            {
                bool transfer_done = (!transfer_queue_ || transfer_queue_->IsLastSubmitComplete());
                bool graphics_done = (!graphics_queue_ || graphics_queue_->IsLastSubmitComplete());

                for (int i = task_scheduler.InFlightTasks().GetCount() - 1; i >= 0; --i)
                {
                    GpuUploadTask *task = task_scheduler.InFlightTasks()[i];

                    if (task->submit_unknown)
                    {
                        // 驱动可能已发出但结果不可判定：既不能按水位猜完成，也不能在
                        // 这里发业务终态。调用方收到终态就会回收共享 staging / 目标载荷，
                        // 而此时 GPU 可能仍在读写它们 —— 队列自己不删 staging 也保护不了
                        // 外部 owner。终态推迟到 `Quiesce()`（设备级 WaitIdle 之后）恰好发一次。
                        //
                        // staging 预算也保持占用：提前退还等于宣称「这份显存可以再分配」，
                        // 与保活语义矛盾。背压由关闭/静默点解除。
                        continue;
                    }

                    bool done;
                    if (task->kind == GpuUploadKind::BufferToBuffer && task->uses_recorded)
                    {
                        // 缓冲支路已接入用途登记：完成判据只认本次提交的真实凭据。
                        // 水位（IsLastSubmitComplete）说的是「最后一次提交」，多任务
                        // 共用一条队列时它会把别的批次的完成算到本资源头上。
                        ReportBufferTaskCompletion(task);
                        done = task->completion_reported;
                    }
                    else if (task->kind == GpuUploadKind::BufferToImage && task->require_submission_proof)
                    {
                        done = task->submission_token.IsValid() && task->submit_queue
                            && task->submit_queue->IsSubmissionComplete(task->submission_token);
                    }
                    else
                    {
                        done = (task->backend == UploadBackendType::GpuTransferDma) ? transfer_done : graphics_done;
                    }

                    if (done && SettleTask(task))
                    {
                        task_scheduler.RemoveInFlight(i);
                        completed_notify.Add(task);
                    }
                }
            }

            // 2. 按优先级由高到低调度就绪任务
            for (int p = 0; p < static_cast<int>(UploadPriority::Count); ++p)
            {
                bool stop_priority = false;

                while (task_scheduler.QueuedCount(size_t(p)) > 0)
                {
                    GpuUploadTask *task = task_scheduler.QueuedHead(size_t(p));
                    if (task->state == UploadTaskState::Cancelled)
                    {
                        // 就绪任务被取消：必须先在锁内弹出并注销，再于锁外派发回调，
                        // 杜绝回调重入导致重复调度与 Double-Free
                        task_scheduler.PopQueued(size_t(p));
                        task_scheduler.Unregister(task);
                        cancelled_notify.Add(task);
                        continue;
                    }

                    // Staging 显存背压控制
                    if (task_scheduler.WouldExceedBudget(task))
                    {
                        // 显存预算达上限，暂缓派发本批 DMA 任务
                        break;
                    }

                    task_scheduler.PopQueued(size_t(p));

                    switch (DispatchTask(task))
                    {
                        case DispatchOutcome::Submitted:
                            break;

                        case DispatchOutcome::Failed:
                            FailTask(task, u8"dispatch failed");
                            failed_notify.Add(task);
                            break;

                        case DispatchOutcome::Deferred:
                            // 队列暂时忙：放回队首，结束本优先级本轮调度（下轮 Update 再试）。
                            DeferTask(task);
                            stop_priority = true;
                            break;
                    }

                    if (stop_priority)
                        break;
                }
            }
        }

        // 3. 终态回调一律在 mutex_ 外派发；此时任务已离开就绪/在飞/任务表，
        //    回调可安全重入查询、取消或入队。完成任务要等回调结束才登记完成表。
        for (int i = 0; i < completed_notify.GetCount(); ++i)
        {
            GpuUploadTask *task = completed_notify[i];
            if (task->on_complete)
                task->on_complete(task, task->user_data);
            MutexLock lock(&mutex_);
            task_scheduler.PushCompleted(task);
        }

        for (int i = 0; i < failed_notify.GetCount(); ++i)
        {
            GpuUploadTask *task = failed_notify[i];
            if (task->on_complete)
                task->on_complete(task, task->user_data);
            delete task;
        }

        for (int i = 0; i < cancelled_notify.GetCount(); ++i)
        {
            GpuUploadTask *task = cancelled_notify[i];
            if (task->on_complete)
                task->on_complete(task, task->user_data);
            delete task;
        }
    }

    void GpuUploadQueue::ExtractCompletedTasks(ValueArray<GpuUploadTask *> &out_completed)
    {
        MutexLock lock(&mutex_);
        task_scheduler.ExtractCompleted(out_completed);
    }
}

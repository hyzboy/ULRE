#include<hgl/scene/geo/VertexDataManager.h>
#include <hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/vk/buffer/VertexAttribBuffer.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/VertexBufferAllocator.h>
#include<hgl/vk/VKQueue.h>



DEFINE_LOGGER_MODULE(VertexDataManager)

namespace hgl::scene
{
    VertexDataManager::VertexDataManager(vk::VulkanDevice *dev,const GeometryVertexFormat &gvf)
    {
        allocator=nullptr;
        device=dev;

        geometry_vertex_format=gvf;
        vi_count=geometry_vertex_format.GetCount();

        vab_max_size=0;
        vab_cur_size=0;
        vab=zero_new<vk::VAB *>(vi_count);

        ibo_cur_size=0;
        ibo=nullptr;

        LogVerbose(OS_TEXT("VertexDataManager constructed: vi_count=") + OSString::numberOf(vi_count));
    }

    VertexDataManager::VertexDataManager(vk::VertexBufferAllocator *alloc,const GeometryVertexFormat &gvf)
    {
        allocator=alloc;
        device=alloc?alloc->GetAllocatorDevice():nullptr;

        geometry_vertex_format=gvf;
        vi_count=geometry_vertex_format.GetCount();

        vab_max_size=0;
        vab_cur_size=0;
        vab=zero_new<vk::VAB *>(vi_count);

        ibo_cur_size=0;
        ibo=nullptr;

        LogVerbose(OS_TEXT("VertexDataManager constructed: vi_count=") + OSString::numberOf(vi_count));
    }

    VertexDataManager::~VertexDataManager()
    {
        LogVerbose(OS_TEXT("VertexDataManager destroying: vab_cur_size=") + OSString::numberOf(vab_cur_size) + OS_TEXT(", ibo_cur_size=") + OSString::numberOf(ibo_cur_size));

        // L3-3b：池即将销毁，挂起的子范围已不存在「被新几何复用」的风险；
        // 在这里一次性交回，保持 allocator 账目完整（不把挂起项带进析构后）。
        if(!pending_ranges.IsEmpty())
        {
            const uint32_t collected=CollectRetiredRanges(UINT64_MAX);

            LogVerbose(OS_TEXT("VertexDataManager: collected pending ranges=") + OSString::numberOf(static_cast<int64>(collected)));
        }

        if (allocator)
        {
            for (uint i=0;i<vi_count;i++)
            {
                if (vab[i])
                    allocator->ReleaseAllocatedBuffer(vab[i]);
            }
            // 先归还借用再请求释放：否则 ReleaseSlot 只会把身份置失效并推迟销毁。
            ibo_borrow.Reset();
            ibo = nullptr;
            if (ibo_handle.IsValid())
            {
                // 析构是最后一次请求；未被受理（无权威）时如实记录，不把
                // 「调用过释放」当成「责任已移交」。
                if (!allocator->ReleaseAllocatorIBO(ibo_handle))
                    LogError(u8"VertexDataManager: IBO 释放未被受理，责任未能移交");

                ibo_handle = BufferHandle();
            }

            if (vab)
            {
                delete[] vab;
                vab = nullptr;
            }
        }
        else
        {
            for(uint j=0;j<vi_count;j++)
                if(vab[j])
                    vk::BufferLifecycleAccess::Destroy(vab[j]);

            delete[] vab;
            vab = nullptr;

            vk::BufferLifecycleAccess::Destroy(ibo);
            ibo = nullptr;
        }

        LogVerbose(OS_TEXT("VertexDataManager destroyed."));
    }

    /**
    * 初始化顶点数据管理器
    * @param vbo_size VAB大小
    * @param ibo_size IBO大小
    * @param index_type 索引类型
    */
    bool VertexDataManager::Init(const VkDeviceSize vbo_size,const VkDeviceSize ibo_size,const vk::IndexType index_type)
    {
        MLogInfo(VertexDataManager, OS_TEXT("Init called: vbo_size=") + OSString::numberOf(vbo_size) + OS_TEXT(", ibo_size=") + OSString::numberOf(ibo_size) + OS_TEXT(", index_type=") + OSString::numberOf((int)index_type));

        if(vab[0]||ibo)     //已经初始化过了
        {
            LogWarning(OS_TEXT("Init skipped: already initialized."));
            return(false);
        }

        if(vbo_size<=0)
        {
            LogError(OS_TEXT("Init failed: invalid vbo_size=") + OSString::numberOf(vbo_size));
            return(false);
        }

        vab_max_size=vbo_size;
        ibo_cur_size=ibo_size;

        vab_cur_size=0;
        ibo_cur_size=0;

        for(uint i=0;i<vi_count;i++)
        {
            const GeometryVertexAttributeFormat *attribute=geometry_vertex_format.Get(i);
            if(!attribute)
            {
                LogError(OS_TEXT("Init failed: missing geometry vertex attribute for index=") + OSString::numberOf(i));
                return(false);
            }

            LogVerbose(OS_TEXT("Creating VAB[") + OSString::numberOf(i) + OS_TEXT("] format=") + OSString::numberOf((int)attribute->format) + OS_TEXT(", size=") + OSString::numberOf(vab_max_size));

            if (allocator)
                vab[i]=allocator->CreateAllocatorVAB(attribute->format,vab_max_size);
            else
                vab[i]=device->CreateVAB(attribute->format,vab_max_size);
            if(!vab[i])
            {
                LogError(OS_TEXT("CreateVAB failed for index=") + OSString::numberOf(i));

                // cleanup any created VABs
                for(uint j=0;j<i;j++)
                {
                    if (vab[j])
                    {
                        if (allocator)
                            allocator->ReleaseAllocatedBuffer(vab[j]);
                        else
                        {
                            vk::BufferLifecycleAccess::Destroy(vab[j]);
                            vab[j] = nullptr;
                        }
                    }
                }

                return(false);
            }

            LogVerbose(OS_TEXT("VAB[") + OSString::numberOf(i) + OS_TEXT("] created."));
        }

        vbo_data_chain.Init(vab_max_size);
        LogVerbose(OS_TEXT("vbo_data_chain initialized with size=") + OSString::numberOf(vab_max_size));

        if(ibo_size>0)
        {
            if (allocator)
            {
                ibo_handle=allocator->CreateAllocatorIBO(index_type,ibo_size,nullptr);
                ibo_borrow=allocator->BorrowAllocatorIBO(ibo_handle);
                ibo=static_cast<vk::IndexBuffer *>(ibo_borrow.Get());
            }
            else
            {
                ibo=device->CreateIBO(index_type,ibo_size);
            }
            if(!ibo)
            {
                LogError(OS_TEXT("CreateIBO failed: size=") + OSString::numberOf(ibo_size));

                ibo_borrow.Reset();
                ibo_handle=BufferHandle();

                // cleanup VABs
                for(uint i=0;i<vi_count;i++)
                {
                    if (allocator)
                        allocator->ReleaseAllocatedBuffer(vab[i]);
                    else
                    {
                        vk::BufferLifecycleAccess::Destroy(vab[i]);
                        vab[i] = nullptr;
                    }
                }

                return(false);
            }

            ibo_data_chain.Init(ibo_size);
            MLogInfo(VertexDataManager, OS_TEXT("IBO created and ibo_data_chain initialized with size=") + OSString::numberOf(ibo_size));
        }

        LogVerbose(OS_TEXT("VertexDataManager Init success."));

        return(true);
    }

    BlockAllocator::UserNode *VertexDataManager::AcquireIB(const VkDeviceSize count)
    {
        LogVerbose(OS_TEXT("AcquireIB requested: count=") + OSString::numberOf(count));

        if(count<=0)
        {
            LogWarning(OS_TEXT("AcquireIB: invalid count=") + OSString::numberOf(count));
            return(nullptr);
        }

        // L3-3b：复用前先按已证明水位线回收挂起区间——「再次分配」是唯一会让旧数据
        // 被覆盖的时刻，因此在这里把关等价于「未证明完成就不复用」。
        if(retire_clock_queue && !pending_ranges.IsEmpty())
            CollectRetiredRanges(retire_clock_queue->GetProvenCompletedSerial());

        BlockAllocator::UserNode *un=ibo_data_chain.Acquire(hgl_align<int>(count,4));

        if(!un)
        {
            LogError(OS_TEXT("AcquireIB failed: no space for count=") + OSString::numberOf(count));
            return(nullptr);
        }

        ibo_cur_size+=un->GetCount();

        LogVerbose(OS_TEXT("AcquireIB success: allocated=") + OSString::numberOf(un->GetCount()) + OS_TEXT(", ibo_cur_size=") + OSString::numberOf(ibo_cur_size));

        return(un);
    }

    bool VertexDataManager::ReleaseIB(BlockAllocator::UserNode *un)
    {
        if(!un)
        {
            LogWarning(OS_TEXT("ReleaseIB called with null node."));
            return(false);
        }

        const auto count=un->GetCount();

        if(!ibo_data_chain.Release(un))
        {
            LogError(OS_TEXT("ReleaseIB failed for count=") + OSString::numberOf(count));
            return(false);
        }

        // L3-3a：归还一次即减一次；计数不得跌破 0（重复归还/越界归还会让
        // 「当前占用」失真，掩盖真实泄漏）。
        if(static_cast<int64>(ibo_cur_size) < static_cast<int64>(count))
        {
            LogError(OS_TEXT("ReleaseIB accounting underflow: released=") + OSString::numberOf(static_cast<int64>(count))
                   + OS_TEXT(", ibo_cur_size=") + OSString::numberOf(static_cast<int64>(ibo_cur_size)));
            ibo_cur_size=0;
        }
        else
            ibo_cur_size-=count;

        LogVerbose(OS_TEXT("ReleaseIB success: released=") + OSString::numberOf(count) + OS_TEXT(", ibo_cur_size=") + OSString::numberOf(ibo_cur_size));
        return(true);
    }

    BlockAllocator::UserNode *VertexDataManager::AcquireVAB(const VkDeviceSize count)
    {
        LogVerbose(OS_TEXT("AcquireVAB requested: count=") + OSString::numberOf(count));

        if(count<=0)
        {
            LogWarning(OS_TEXT("AcquireVAB: invalid count=") + OSString::numberOf(count));
            return(nullptr);
        }

        // L3-3b：与 AcquireIB 同一口径——未证明完成的区间不得复用。
        if(retire_clock_queue && !pending_ranges.IsEmpty())
            CollectRetiredRanges(retire_clock_queue->GetProvenCompletedSerial());

        BlockAllocator::UserNode *un=vbo_data_chain.Acquire(hgl_align<int>(count,4));

        if(!un)
        {
            LogError(OS_TEXT("AcquireVAB failed: no space for count=") + OSString::numberOf(count));
            return(nullptr);
        }

        vab_cur_size+=un->GetCount();

        LogVerbose(OS_TEXT("AcquireVAB success: allocated=") + OSString::numberOf(un->GetCount()) + OS_TEXT(", vab_cur_size=") + OSString::numberOf(vab_cur_size));

        return(un);
    }

    bool VertexDataManager::ReleaseVAB(BlockAllocator::UserNode *un)
    {
        if(!un)
        {
            LogWarning(OS_TEXT("ReleaseVAB called with null node."));
            return(false);
        }

        const auto count=un->GetCount();

        if(!vbo_data_chain.Release(un))
        {
            LogError(OS_TEXT("ReleaseVAB failed for count=") + OSString::numberOf(count));
            return(false);
        }

        // L3-3a：与 ReleaseIB 同一口径——计数不得跌破 0。
        if(static_cast<int64>(vab_cur_size) < static_cast<int64>(count))
        {
            LogError(OS_TEXT("ReleaseVAB accounting underflow: released=") + OSString::numberOf(static_cast<int64>(count))
                   + OS_TEXT(", vab_cur_size=") + OSString::numberOf(static_cast<int64>(vab_cur_size)));
            vab_cur_size=0;
        }
        else
            vab_cur_size-=count;

        LogVerbose(OS_TEXT("ReleaseVAB success: released=") + OSString::numberOf(count) + OS_TEXT(", vab_cur_size=") + OSString::numberOf(vab_cur_size));
        return(true);
    }

    bool VertexDataManager::RetireIB(BlockAllocator::UserNode *un, const uint64_t retire_epoch)
    {
        if(!un)
        {
            LogWarning(OS_TEXT("RetireIB called with null node."));
            return(false);
        }

        PendingRange pending;
        pending.node  = un;
        pending.epoch = retire_epoch;
        pending.is_ibo= true;
        pending.queue = retire_clock_queue;

        pending_ranges.Add(pending);

        LogVerbose(OS_TEXT("RetireIB deferred: count=") + OSString::numberOf(static_cast<int64>(un->GetCount()))
                 + OS_TEXT(", epoch=") + OSString::numberOf(static_cast<int64>(retire_epoch))
                 + OS_TEXT(", pending=") + OSString::numberOf(static_cast<int64>(pending_ranges.GetCount())));
        return(true);
    }

    bool VertexDataManager::RetireVAB(BlockAllocator::UserNode *un, const uint64_t retire_epoch)
    {
        if(!un)
        {
            LogWarning(OS_TEXT("RetireVAB called with null node."));
            return(false);
        }

        PendingRange pending;
        pending.node  = un;
        pending.epoch = retire_epoch;
        pending.is_ibo= false;
        pending.queue = retire_clock_queue;

        pending_ranges.Add(pending);

        LogVerbose(OS_TEXT("RetireVAB deferred: count=") + OSString::numberOf(static_cast<int64>(un->GetCount()))
                 + OS_TEXT(", epoch=") + OSString::numberOf(static_cast<int64>(retire_epoch))
                 + OS_TEXT(", pending=") + OSString::numberOf(static_cast<int64>(pending_ranges.GetCount())));
        return(true);
    }

    uint32_t VertexDataManager::CollectRetiredRanges(const uint64_t proven_epoch)
    {
        uint32_t released = 0;

        // `UINT64_MAX` 是终局排空：调用方已证明设备静默（或池即将销毁），
        // 不再需要逐条水位，任何队列的待退休项都可以交回。
        const bool final_drain = (proven_epoch == UINT64_MAX);

        for(int i = 0; i < pending_ranges.GetCount(); )
        {
            const PendingRange pending = pending_ranges[i];

            if(!final_drain)
            {
                // 队列身份优先：序号只在同一队列内有意义。时钟未绑定、或待退休项
                // 属于别的队列时，本水位不构成任何证明 —— 保留责任，不放行。
                const bool same_clock = pending.queue && (pending.queue == retire_clock_queue);

                // 证明尚未覆盖该范围 ⇒ 继续保留，绝不提前交回 allocator。
                if(!same_clock || proven_epoch < pending.epoch)
                {
                    ++i;
                    continue;
                }
            }

            const bool ok = pending.is_ibo ? ReleaseIB(pending.node) : ReleaseVAB(pending.node);
            if(!ok)
            {
                // 归还被拒（节点已不在本表/重复归还）：不删除待办项以外的状态，
                // 但也不能无限重试同一个坏节点 —— 记录后丢弃该待办项。
                LogError(OS_TEXT("CollectRetiredRanges: release rejected, dropping pending range (ibo=")
                       + OSString::numberOf(pending.is_ibo ? 1 : 0) + OS_TEXT(")"));
            }
            else
            {
                ++released;
            }

            pending_ranges.DeleteSwap(i);
        }

        return released;
    }

    uint32_t VertexDataManager::PendingRangeCount() const
    {
        return static_cast<uint32_t>(pending_ranges.GetCount());
    }

    uint64_t VertexDataManager::GetRetireEpoch() const
    {
        // 未绑定时钟 ⇒ 没有可用阈值：调用方必须退回立刻归还（不假装有证据）。
        if(!retire_clock_queue)
            return UINT64_MAX;

        // 提交序号 0 表示该队列从未成功提交：此时也没有可证明的覆盖关系。
        const uint64_t serial=retire_clock_queue->GetSubmitCount();

        return serial?serial:UINT64_MAX;
    }

    uint64_t VertexDataManager::GetProvenCompletedEpoch() const
    {
        return retire_clock_queue?retire_clock_queue->GetProvenCompletedSerial():0ull;
    }
}//namespace hgl::scene

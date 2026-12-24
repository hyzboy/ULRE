#include<hgl/scene/geo/GeometryBufferPool.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/GeometryBufferAllocator.h>
#include<hgl/render/vulkan/Queue.h>



DEFINE_LOGGER_MODULE(GeometryBufferPool)

namespace hgl::scene
{
    GeometryBufferPool::GeometryBufferPool(::hgl::vulkan::Device *dev,const GeometryVertexFormat &gvf)
    {
        allocator=nullptr;
        device=dev;

        geometry_vertex_format=gvf;
        vi_count=geometry_vertex_format.GetCount();

        vab_max_size=0;
        vab=zero_new<::hgl::vulkan::VertexAttribBuffer *>(vi_count);

        ibo=nullptr;

        LogVerbose(OS_TEXT("GeometryBufferPool constructed: vi_count=") + OSString::numberOf(vi_count));
    }

    GeometryBufferPool::GeometryBufferPool(::hgl::vulkan::GeometryBufferAllocator *alloc,const GeometryVertexFormat &gvf)
    {
        allocator=alloc;
        device=alloc?alloc->GetAllocatorDevice():nullptr;

        geometry_vertex_format=gvf;
        vi_count=geometry_vertex_format.GetCount();

        vab_max_size=0;
        vab=zero_new<::hgl::vulkan::VertexAttribBuffer *>(vi_count);

        ibo=nullptr;

        LogVerbose(OS_TEXT("GeometryBufferPool constructed: vi_count=") + OSString::numberOf(vi_count));
    }

    GeometryBufferPool::~GeometryBufferPool()
    {
        LogVerbose(OS_TEXT("GeometryBufferPool destroying: vab_allocated=") + OSString::numberOf(vbo_data_chain.GetAllocatorStats().allocated) + OS_TEXT(", ibo_allocated=") + OSString::numberOf(ibo_data_chain.GetAllocatorStats().allocated));

        // L3-3b：池即将销毁，挂起的子范围已不存在「被新几何复用」的风险；
        // 在这里一次性交回，保持 allocator 账目完整（不把挂起项带进析构后）。
        if(!pending_ranges.IsEmpty())
        {
            const uint32_t collected=CollectRetiredRanges(UINT64_MAX);

            LogVerbose(OS_TEXT("GeometryBufferPool: collected pending ranges=") + OSString::numberOf(static_cast<int64>(collected)));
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
                if (!allocator->ReleaseAllocatorIndexBuffer(ibo_handle))
                    LogErrorF("GeometryBufferPool: IBO 释放未被受理，责任未能移交");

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
                    ::hgl::vulkan::BufferLifecycleAccess::Destroy(vab[j]);

            delete[] vab;
            vab = nullptr;

            ::hgl::vulkan::BufferLifecycleAccess::Destroy(ibo);
            ibo = nullptr;
        }

        LogVerboseF("GeometryBufferPool destroyed.");
    }

    /**
    * 初始化顶点数据管理器
    * @param vbo_size VertexAttribBuffer大小
    * @param ibo_size 索引缓冲大小
    * @param index_type 索引类型
    */
    bool GeometryBufferPool::Init(const VkDeviceSize vbo_size,const VkDeviceSize ibo_size,const ::hgl::vulkan::IndexType index_type)
    {
        MLogInfo(GeometryBufferPool, OS_TEXT("Init called: vbo_size=") + OSString::numberOf(vbo_size) + OS_TEXT(", ibo_size=") + OSString::numberOf(ibo_size) + OS_TEXT(", index_type=") + OSString::numberOf((int)index_type));

        if(vab[0]||ibo)     //已经初始化过了
        {
            LogWarningF("Init skipped: already initialized.");
            return(false);
        }

        if(vbo_size==0 || vbo_size>UINT32_MAX || ibo_size>UINT32_MAX)
        {
            LogError(OS_TEXT("Init failed: invalid vbo/ibo size (element counts must be non-zero for VBO and fit in uint32)"));
            return(false);
        }

        vab_max_size=vbo_size;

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
                vab[i]=allocator->CreateAllocatorVertexAttribBuffer(attribute->format,vab_max_size);
            else
                vab[i]=device->CreateVertexAttribBuffer(attribute->format,vab_max_size);
            if(!vab[i])
            {
                LogError(OS_TEXT("CreateVAB failed for index=") + OSString::numberOf(i));

                // cleanup any created VertexAttribBuffers
                for(uint j=0;j<i;j++)
                {
                    if (vab[j])
                    {
                        if (allocator)
                            allocator->ReleaseAllocatedBuffer(vab[j]);
                        else
                        {
                            ::hgl::vulkan::BufferLifecycleAccess::Destroy(vab[j]);
                            vab[j] = nullptr;
                        }
                    }
                }

                return(false);
            }

            LogVerbose(OS_TEXT("VAB[") + OSString::numberOf(i) + OS_TEXT("] created."));
        }

        vbo_data_chain.Initialize(vab_max_size,4);
        LogVerbose(OS_TEXT("vbo_data_chain initialized with size=") + OSString::numberOf(vab_max_size));

        if(ibo_size>0)
        {
            if (allocator)
            {
                ibo_handle=allocator->CreateAllocatorIndexBuffer(index_type,ibo_size,nullptr);
                ibo_borrow=allocator->BorrowAllocatorIndexBuffer(ibo_handle);
                ibo=static_cast<::hgl::vulkan::IndexBuffer *>(ibo_borrow.Get());
            }
            else
            {
                ibo=device->CreateIndexBuffer(index_type,ibo_size);
            }
            if(!ibo)
            {
                LogError(OS_TEXT("CreateIBO failed: size=") + OSString::numberOf(ibo_size));

                ibo_borrow.Reset();
                ibo_handle=BufferHandle();

                // cleanup VertexAttribBuffers
                for(uint i=0;i<vi_count;i++)
                {
                    if (allocator)
                        allocator->ReleaseAllocatedBuffer(vab[i]);
                    else
                    {
                        ::hgl::vulkan::BufferLifecycleAccess::Destroy(vab[i]);
                        vab[i] = nullptr;
                    }
                }

                return(false);
            }

            ibo_data_chain.Initialize(ibo_size,4);
            MLogInfo(GeometryBufferPool, OS_TEXT("IBO created and ibo_data_chain initialized with size=") + OSString::numberOf(ibo_size));
        }

        LogVerboseF("GeometryBufferPool Init success.");

        return(true);
    }

    RangeAllocation GeometryBufferPool::AcquireIB(const VkDeviceSize count)
    {
        LogVerbose(OS_TEXT("AcquireIB requested: count=") + OSString::numberOf(count));

        if(count==0)
        {
            LogWarning(OS_TEXT("AcquireIB: invalid count=") + OSString::numberOf(count));
            return(RangeAllocation());
        }

        // L3-3b：复用前先按已证明水位线回收挂起区间——「再次分配」是唯一会让旧数据
        // 被覆盖的时刻，因此在这里把关等价于「未证明完成就不复用」。
        if(retire_clock_queue && !pending_ranges.IsEmpty())
            CollectRetiredRanges(retire_clock_queue->GetProvenCompletedSerial());

        RangeAllocation allocation;
        const VkDeviceSize aligned_count=hgl::align_to<VkDeviceSize>(count,4);

        if(!ibo_data_chain.AcquireRange(aligned_count,allocation))
        {
            LogError(OS_TEXT("AcquireIB failed: no space for count=") + OSString::numberOf(count));
            return(RangeAllocation());
        }

        LogVerbose(OS_TEXT("AcquireIB success: allocated=") + OSString::numberOf(allocation.GetSize()) + OS_TEXT(", ibo_allocated=") + OSString::numberOf(ibo_data_chain.GetAllocatorStats().allocated));

        return(allocation);
    }

    bool GeometryBufferPool::ReleaseIB(const RangeAllocation &allocation)
    {
        if(!allocation.IsValid())
        {
            LogWarningF("ReleaseIB called with invalid allocation.");
            return(false);
        }

        if(!ibo_data_chain.ReleaseRange(allocation))
        {
            LogError(OS_TEXT("ReleaseIB failed: allocation is not active or has been released."));
            return(false);
        }

        LogVerbose(OS_TEXT("ReleaseIB success: released=") + OSString::numberOf(allocation.GetSize()) + OS_TEXT(", ibo_allocated=") + OSString::numberOf(ibo_data_chain.GetAllocatorStats().allocated));
        return(true);
    }

    RangeAllocation GeometryBufferPool::AcquireVertexAttribBuffer(const VkDeviceSize count)
    {
        LogVerbose(OS_TEXT("AcquireVAB requested: count=") + OSString::numberOf(count));

        if(count==0)
        {
            LogWarning(OS_TEXT("AcquireVAB: invalid count=") + OSString::numberOf(count));
            return(RangeAllocation());
        }

        // L3-3b：与 AcquireIB 同一口径——未证明完成的区间不得复用。
        if(retire_clock_queue && !pending_ranges.IsEmpty())
            CollectRetiredRanges(retire_clock_queue->GetProvenCompletedSerial());

        RangeAllocation allocation;
        const VkDeviceSize aligned_count=hgl::align_to<VkDeviceSize>(count,4);

        if(!vbo_data_chain.AcquireRange(aligned_count,allocation))
        {
            LogError(OS_TEXT("AcquireVAB failed: no space for count=") + OSString::numberOf(count));
            return(RangeAllocation());
        }

        LogVerbose(OS_TEXT("AcquireVAB success: allocated=") + OSString::numberOf(allocation.GetSize()) + OS_TEXT(", vab_allocated=") + OSString::numberOf(vbo_data_chain.GetAllocatorStats().allocated));

        return(allocation);
    }

    bool GeometryBufferPool::ReleaseVertexAttribBuffer(const RangeAllocation &allocation)
    {
        if(!allocation.IsValid())
        {
            LogWarningF("ReleaseVAB called with invalid allocation.");
            return(false);
        }

        if(!vbo_data_chain.ReleaseRange(allocation))
        {
            LogError(OS_TEXT("ReleaseVAB failed: allocation is not active or has been released."));
            return(false);
        }

        LogVerbose(OS_TEXT("ReleaseVAB success: released=") + OSString::numberOf(allocation.GetSize()) + OS_TEXT(", vab_allocated=") + OSString::numberOf(vbo_data_chain.GetAllocatorStats().allocated));
        return(true);
    }

    bool GeometryBufferPool::RetireIB(const RangeAllocation &allocation, const uint64_t retire_epoch)
    {
        if(!allocation.IsValid())
        {
            LogWarningF("RetireIB called with invalid allocation.");
            return(false);
        }

        PendingRange pending;
        pending.allocation = allocation;
        pending.epoch = retire_epoch;
        pending.is_ibo= true;
        pending.queue = retire_clock_queue;

        pending_ranges.Add(pending);

        LogVerbose(OS_TEXT("RetireIB deferred: count=") + OSString::numberOf(allocation.GetSize())
                 + OS_TEXT(", epoch=") + OSString::numberOf(retire_epoch)
                 + OS_TEXT(", pending=") + OSString::numberOf(pending_ranges.GetCount()));
        return(true);
    }

    bool GeometryBufferPool::RetireVertexAttribBuffer(const RangeAllocation &allocation, const uint64_t retire_epoch)
    {
        if(!allocation.IsValid())
        {
            LogWarningF("RetireVAB called with invalid allocation.");
            return(false);
        }

        PendingRange pending;
        pending.allocation = allocation;
        pending.epoch = retire_epoch;
        pending.is_ibo= false;
        pending.queue = retire_clock_queue;

        pending_ranges.Add(pending);

        LogVerbose(OS_TEXT("RetireVAB deferred: count=") + OSString::numberOf(allocation.GetSize())
                 + OS_TEXT(", epoch=") + OSString::numberOf(retire_epoch)
                 + OS_TEXT(", pending=") + OSString::numberOf(pending_ranges.GetCount()));
        return(true);
    }

    uint32_t GeometryBufferPool::CollectRetiredRanges(const uint64_t proven_epoch)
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

            const bool ok = pending.is_ibo ? ReleaseIB(pending.allocation) : ReleaseVertexAttribBuffer(pending.allocation);
            if(!ok)
            {
                // 归还被拒（句柄已失效或重复归还）：不把拒绝当成成功，
                // 但也不能无限重试同一个坏句柄 —— 记录后丢弃该待办项。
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

    uint32_t GeometryBufferPool::PendingRangeCount() const
    {
        return static_cast<uint32_t>(pending_ranges.GetCount());
    }

    uint64_t GeometryBufferPool::GetRetireEpoch() const
    {
        // 未绑定时钟 ⇒ 没有可用阈值：调用方必须退回立刻归还（不假装有证据）。
        if(!retire_clock_queue)
            return UINT64_MAX;

        // 提交序号 0 表示该队列从未成功提交：此时也没有可证明的覆盖关系。
        const uint64_t serial=retire_clock_queue->GetSubmitCount();

        return serial?serial:UINT64_MAX;
    }

    uint64_t GeometryBufferPool::GetProvenCompletedEpoch() const
    {
        return retire_clock_queue?retire_clock_queue->GetProvenCompletedSerial():0ull;
    }
}//namespace hgl::scene

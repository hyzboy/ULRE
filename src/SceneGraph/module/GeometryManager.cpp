#include<hgl/graph/module/GeometryManager.h>
#include<hgl/graph/core/GraphicsContext.h>
#include<hgl/graph/module/BufferManager.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/log/Log.h>
#include<hgl/vk/VKQueue.h>

namespace hgl::graph{

GRAPH_MODULE_CONSTRUCT(GeometryManager){}

VertexDataManager *GeometryManager::CreateVertexDataManager(const GeometryVertexFormat &format)
{
    GraphicsContext *context=GetGraphicsContext();
    if(!context)
    {
        GLogError(u8"[GeometryManager] shared vertex pool requires GraphicsContext");
        return nullptr;
    }
    if(!context->AdmissionsAllowed("GeometryManager::CreateVertexDataManager"))
        return nullptr;

    BufferManager *buffers=context->GetBufferManager();
    if(!buffers)
    {
        GLogError(u8"[GeometryManager] shared vertex pool requires BufferManager");
        return nullptr;
    }

    VertexDataManager *vdm=vertex_data_managers.Create(buffers,format);

    // L3-3b：时钟先于池创建时也必须对新池生效 —— 模块级时钟是唯一权威来源，
    // 否则「帧泵之前新建的池」会在未绑定状态下把子范围立刻交回复用池。
    if(vdm && retire_clock_queue_)
        vdm->SetRetireClockQueue(retire_clock_queue_);

    return vdm;
}

void GeometryManager::SetRetireClockQueue(DeviceQueue *queue)
{
    retire_clock_queue_=queue;

    for(int i=0;i<vertex_data_managers.GetCount();++i)
    {
        VertexDataManager *vdm=vertex_data_managers[i];

        if(vdm)
            vdm->SetRetireClockQueue(queue);
    }
}

void GeometryManager::Release()
{
    if(!vertex_data_managers.IsEmpty())
    {
        VulkanDevice *device=GetDevice();
        if(device && !device->IsQuiesceProven())
        {
            // L3-3c：静默未证明 ⇒ 一个都不拆：几何（持有 VDM 子范围）与共享池
            // 都保留，并留下可查询的推迟状态，让关闭流程能在可重试阶段再来。
            release_deferred_ = true;
            retained_pools_   = static_cast<uint32_t>(vertex_data_managers.GetCount());

            GLogError(u8"[GeometryManager] shared vertex pools retained: device quiesce not proven "
                        u8"(pools=%u, geometries=%d); geometry and pools are both kept for retry",
                      retained_pools_, rm_geometry.GetCount());
            return;
        }

        // L3-3b：静默已证明 ⇒ 待回收子范围可以全部交回；否则只按已证明水位线回收。
        if (device && device->IsQuiesceProven())
            CollectRetiredRanges(UINT64_MAX);
        else
            PumpRetiredRanges();
    }

    // 顺序不可交换：几何先走（`GeometryDataVDM` 析构会访问 raw `vdm` 指针归还子范围），
    // 之后才销毁共享池本身（L3-3c）。
    if(rm_geometry.GetCount()>0)
        rm_geometry.Clear();

    vertex_data_managers.Clear();

    release_deferred_ = false;
    retained_pools_   = 0;
}

uint32_t GeometryManager::CollectRetiredRanges(const uint64_t proven_epoch)
{
    uint32_t released=0;

    for(int i=0;i<vertex_data_managers.GetCount();++i)
    {
        VertexDataManager *vdm=vertex_data_managers[i];

        if(vdm)
            released+=vdm->CollectRetiredRanges(proven_epoch);
    }

    return released;
}

void GeometryManager::PumpRetiredRanges()
{
    // L3-3b：用已证明水位线收一次挂起子范围；未绑定时钟时什么都不做
    //（没有证据就不能声称任何区间可以复用）。
    if(!retire_clock_queue_ || vertex_data_managers.IsEmpty())
        return;

    CollectRetiredRanges(retire_clock_queue_->GetProvenCompletedSerial());
}

}//namespace hgl::graph

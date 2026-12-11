#include<hgl/graph/module/GeometryManager.h>
#include<hgl/graph/core/GraphicsContext.h>
#include<hgl/graph/module/BufferManager.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/log/Log.h>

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

    return vertex_data_managers.Create(buffers,format);
}

void GeometryManager::Release()
{
    if(!vertex_data_managers.IsEmpty())
    {
        VulkanDevice *device=GetDevice();
        if(device && !device->IsQuiesceProven())
        {
            GLogError(u8"[GeometryManager] shared vertex pools retained: device quiesce not proven");
            return;
        }

        // L3-3b：走到这里静默已证明 ⇒ 所有待退休子范围都可以交回 allocator，
        // 不留「池还活着、节点却永远挂着」的隐性泄漏。
        CollectRetiredRanges(UINT64_MAX);
    }

    if(rm_geometry.GetCount()>0)
        rm_geometry.Clear();
    vertex_data_managers.Clear();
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

}//namespace hgl::graph

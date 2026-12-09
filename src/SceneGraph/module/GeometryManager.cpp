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
    }

    if(rm_geometry.GetCount()>0)
        rm_geometry.Clear();
    vertex_data_managers.Clear();
}

}//namespace hgl::graph

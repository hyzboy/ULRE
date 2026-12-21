#include<hgl/log/LogModules.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/geo/detail/GeometryDataLifecycleAccess.h>
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/scene/geo/GeometryBufferPool.h>
#include<hgl/math/geometry/BoundingVolumes.h>
#include<hgl/scene/geo/VKGeometryData.h>
#include<hgl/scene/geo/MeshletGeometryData.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>



namespace hgl::scene{
GeometryCreater::GeometryCreater(::hgl::render::vulkan::Device *dev,const GeometryVertexFormat &gvf,BufferManager *bm)
{
    device          =dev;
    buffer_manager  =bm;
    buffer_pool             =nullptr;
    geometry_vertex_format=gvf;

    has_index       =false;
    geometry_data   =nullptr;

    Clear();
}

GeometryCreater::GeometryCreater(GeometryBufferPool *_pool)
    :GeometryCreater(_pool->GetDevice(),_pool->GetGeometryVertexFormat(),
                     dynamic_cast<BufferManager *>(_pool->GetAllocator()))
{
    buffer_pool=_pool;

    has_index=buffer_pool->GetIBO();

    index_type=buffer_pool->GetIndexType();
}

GeometryCreater::~GeometryCreater()
{
    SAFE_CLEAR(geometry_data);
}

void GeometryCreater::Clear()
{
    SAFE_CLEAR(geometry_data);
    meshlet_positions.Clear();
    meshlet_indices.Clear();
    meshlet_build_enabled = true;

    vertices_number =0;

    index_number    =0;
    index_type      =::hgl::render::vulkan::IndexType::ERR;
    ibo             =nullptr;
}

bool GeometryCreater::Init(const AnsiString &pname,const uint32_t vertex_count,const uint32_t index_count,::hgl::render::vulkan::IndexType it)
{
    if(geometry_data)
    {
        Clear();
        return(false);
    }

    // R2-C：设备已关闭准入 ⇒ 不再新建几何（注册点 Create() 里含 mesh draw param，
    // 属于 GPU 依赖资源）。`device` 为空（纯 CPU 用法）时不受影响。
    if(device && !device->AdmissionsAllowed("GeometryCreater::Init"))
        return(false);

    if(pname.IsEmpty())return(false);
    if(vertex_count<=0)return(false);
    if(geometry_vertex_format.GetCount()==0)return(false);

    if(index_count>0)
    {
        if(it==::hgl::render::vulkan::IndexType::AUTO)
        {
            it=device->ChooseIndexType(vertex_count);

            if(!::hgl::render::vulkan::IsIndexType(it))
                return(false);
        }
        else
        {
            if(!device->CheckIndexType(it,vertex_count))
                return(false);
        }

        index_type=it;
        index_number=index_count;
    }

    vertices_number=vertex_count;

    if(buffer_pool)
    {
        geometry_data=CreateGeometryData(buffer_pool,geometry_vertex_format,vertices_number);

        index_type=buffer_pool->GetIndexType();
    }
    else
    {
        if (buffer_manager)
            geometry_data=CreateGeometryData(buffer_manager,geometry_vertex_format,vertices_number,buffer_policy);
        else
            geometry_data=CreateGeometryData(device,geometry_vertex_format,vertices_number,buffer_policy);
    }

    if(!geometry_data)return(false);

    if(index_number>0)
    {
        ibo=geometry_data->InitIBO(index_number,index_type,geometry_name+":IBO");

        if(!ibo)
        {
            delete geometry_data;
            geometry_data=nullptr;
            return(false);
        }
    }

    geometry_name=pname;

    return(true);
}

const int GeometryCreater::InitVertexAttribBuffer(const ::hgl::render::VertexSemantic semantic,const VkFormat format,const void *data)
{
    if(!geometry_data)return(-1);

    const int vab_index=geometry_data->GetVertexAttribBufferIndex(semantic);

    if(vab_index<0||vab_index>=int(geometry_data->GetVertexAttribBufferCount()))
        return(-1);

    if(format!=VK_FORMAT_UNDEFINED)
    {
        const GeometryVertexAttributeFormat *attribute=geometry_data->GetGeometryVertexFormat().Find(semantic);
        if(!attribute||attribute->format!=format)
            return(-2);
    }

    ::hgl::render::vulkan::VertexAttribBuffer *vab=geometry_data->GetVertexAttribBuffer(vab_index);

    if(!vab)
    {
        AnsiString vab_name = geometry_name + ":" + ::hgl::render::GetVertexSemanticName(semantic);
        vab=geometry_data->InitVertexAttribBuffer(vab_index,data,vab_name);

        if(!vab)
            return(-1);
    }

    return(vab_index);
}

::hgl::render::vulkan::VertexAttribBuffer *GeometryCreater::GetVertexAttribBuffer(const ::hgl::render::VertexSemantic semantic,const VkFormat format)
{
    const int vab_index=InitVertexAttribBuffer(semantic,format,nullptr);

    if(vab_index<0)return nullptr;

    return geometry_data->GetVertexAttribBuffer(vab_index);
}

bool GeometryCreater::WriteVertexAttribBuffer(const ::hgl::render::VertexSemantic semantic,const VkFormat format,const void *data)
{
    if(!geometry_data)return(false);
    if(!data)return(false);

    if (InitVertexAttribBuffer(semantic,format,data) < 0)
        return false;

    if (semantic == ::hgl::render::VertexSemantic::Position)
    {
        meshlet_positions.Clear();
        if (format == VK_FORMAT_R32G32B32_SFLOAT)
        {
            meshlet_positions.Add(static_cast<const float *>(data),
                                  static_cast<int>(vertices_number * 3u));
        }
        else if (format == VK_FORMAT_R32G32B32A32_SFLOAT)
        {
            const float *source = static_cast<const float *>(data);
            for (uint32_t i = 0; i < vertices_number; ++i)
            {
                meshlet_positions.Add(source[i * 4u]);
                meshlet_positions.Add(source[i * 4u + 1u]);
                meshlet_positions.Add(source[i * 4u + 2u]);
            }
        }
    }

    return true;
}

void GeometryCreater::RecordMeshletPosition(const float x, const float y, const float z)
{
    meshlet_positions.Add(x);
    meshlet_positions.Add(y);
    meshlet_positions.Add(z);
}

static void CaptureMeshletSources(GeometryData *geometry_data,
                                  const uint32_t vertex_count,
                                  const uint32_t index_count,
                                  hgl::ValueArray<float> &positions,
                                  hgl::ValueArray<uint32_t> &indices)
{
    if (positions.GetCount() != static_cast<int>(vertex_count * 3u))
    {
        ::hgl::render::vulkan::VertexAttribBuffer *position_vab = geometry_data->GetVertexAttribBuffer(::hgl::render::VertexSemantic::Position);
        void *mapped = position_vab ? position_vab->Map(geometry_data->GetVertexOffset(), vertex_count) : nullptr;
        if (mapped)
        {
            positions.Clear();
            const auto *source = static_cast<const float *>(mapped);
            switch (position_vab->GetFormat())
            {
            case VK_FORMAT_R32G32B32_SFLOAT:
                positions.Add(source, static_cast<int>(vertex_count * 3u));
                break;
            case VK_FORMAT_R32G32B32A32_SFLOAT:
                for (uint32_t i = 0; i < vertex_count; ++i)
                {
                    positions.Add(source[i * 4u]);
                    positions.Add(source[i * 4u + 1u]);
                    positions.Add(source[i * 4u + 2u]);
                }
                break;
            case VK_FORMAT_R32G32_SFLOAT:
                for (uint32_t i = 0; i < vertex_count; ++i)
                {
                    positions.Add(source[i * 2u]);
                    positions.Add(source[i * 2u + 1u]);
                    positions.Add(0.0f);
                }
                break;
            default:
                break;
            }
            position_vab->Unmap();
        }
    }

    if (indices.GetCount() != static_cast<int>(index_count))
    {
        ::hgl::render::vulkan::IndexBuffer *ibo = geometry_data->GetIBO();
        void *mapped = ibo ? ibo->Map(geometry_data->GetFirstIndex(), index_count) : nullptr;
        if (!mapped)
            return;

        indices.Clear();
        switch (ibo->GetType())
        {
        case ::hgl::render::vulkan::IndexType::U8:
        {
            const auto *source = static_cast<const uint8_t *>(mapped);
            for (uint32_t i = 0; i < index_count; ++i)
                indices.Add(source[i]);
            break;
        }
        case ::hgl::render::vulkan::IndexType::U16:
        {
            const auto *source = static_cast<const uint16_t *>(mapped);
            for (uint32_t i = 0; i < index_count; ++i)
                indices.Add(source[i]);
            break;
        }
        case ::hgl::render::vulkan::IndexType::U32:
        {
            const auto *source = static_cast<const uint32_t *>(mapped);
            indices.Add(source, static_cast<int>(index_count));
            break;
        }
        default:
            break;
        }
        ibo->Unmap();
    }
}

int32_t GeometryCreater::GetVertexOffset()const
{
    return geometry_data?geometry_data->GetVertexOffset():0;
}

::hgl::render::vulkan::IndexBuffer *GeometryCreater::GetIBO()
{
    return geometry_data?geometry_data->GetIBO():nullptr;
}

int32_t GeometryCreater::GetFirstIndex()const
{
    return geometry_data?geometry_data->GetFirstIndex():0;
}

bool GeometryCreater::WriteIBO(const void *data,const uint32_t count)
{
    if(!data)return(false);
    if(!geometry_data)return(false);
    if(count > index_number)
        return false;

    ::hgl::render::vulkan::IndexBuffer *ibo=geometry_data->GetIBO();
    if (!ibo)
        return false;

    if (!ibo->Write(data, geometry_data->GetFirstIndex(), count))
        return false;

    // 只有「整条缓冲一次写完」才能证明镜像是完整内容；分段写入、共享池段或
    // 偏移非零时缓冲区里还存在别的区段，局部捕获会让镜像看起来像全量，
    // 因此保持 NoSource（无损卸载被拒）。几何索引数不等于底层容量，
    // 必须核对实际分配范围。
    if (geometry_data->GetFirstIndex() == 0 &&
        count == static_cast<uint32_t>(index_number) &&
        count == ibo->GetCount() &&
        ibo->IsWholeAllocation())
    {
        const uint64 content_bytes = uint64_t(ibo->GetStride()) * uint64_t(count);

        if (content_bytes != 0 &&
            !ibo->CaptureContent(data, content_bytes, ibo->GetContentSource().NextVersion()))
            MLogWarningF(SceneGeo,"[GeometryCreater] IBO content mirror capture failed: {}",
                        geometry_name.c_str());
    }

    meshlet_indices.Clear();
    meshlet_indices.Add(static_cast<const uint32_t *>(data), static_cast<int>(count));
    return true;
}

Geometry *GeometryCreater::Create()
{
    if(!geometry_data)
        return(nullptr);

    // R2-C：注册 mesh draw param 属 GPU 依赖新建，准入关闭后一律拒绝。
    // 注意 `Create()` 会消耗 `geometry_data`：拒绝时保留数据，调用方可稍后重试。
    if(device && !device->AdmissionsAllowed("GeometryCreater::Create"))
        return(nullptr);

    geometry_data->UnmapAll();
    if (meshlet_build_enabled && index_number >= 3 && index_number % 3 == 0)
        CaptureMeshletSources(geometry_data, vertices_number, index_number,
                              meshlet_positions, meshlet_indices);

    Geometry *geometry=GeometryFactory::Create(geometry_name,geometry_data);

    if(!geometry)
        return(nullptr);

    if (meshlet_build_enabled
        && index_number >= 3
        && index_number % 3 == 0
        && meshlet_positions.GetCount() == static_cast<int>(vertices_number * 3u)
        && meshlet_indices.GetCount() == static_cast<int>(index_number))
    {
        MeshletGeometryData meshlet_data;
        if (!BuildMeshletGeometryData(meshlet_positions.GetData(),
                                      vertices_number,
                                      meshlet_indices.GetData(),
                                      index_number,
                                      meshlet_data)
            || !geometry->SetMeshletData(meshlet_data))
        {
            MLogErrorF(SceneGeo,"[GeometryCreater] Meshlet build failed: {}", geometry_name.c_str());
            GeometryFactoryInternal::Destroy(geometry);
            geometry_data = nullptr;
            Clear();
            return nullptr;
        }
    }
    else if (meshlet_build_enabled && index_number >= 3 && index_number % 3 == 0)
        MLogWarningF(SceneGeo,"[GeometryCreater] Meshlet omitted because CPU source data is unavailable: {}",
                    geometry_name.c_str());

    auto *bm = buffer_manager;
    if (bm && bm->GetGraphicsContext())
    {
        auto *gc = bm->GetGraphicsContext();
        auto *dev = device ? device : (buffer_pool ? buffer_pool->GetDevice() : nullptr);
        if (gc && dev)
        {
            if (auto *ssbo_registry = gc->GetGlobalSSBOBufferRegistry())
                geometry->RegisterMeshDrawParams(ssbo_registry, dev);
        }
    }

    geometry_data=nullptr;      //带入Geometry后，不在这里删除

    Clear();

    return geometry;
}

// -----------------------------------------------------------------------------
//  新增：直接创建 Geometry 的便捷函数
// -----------------------------------------------------------------------------
Geometry *CreateGeometry(::hgl::render::vulkan::Device *device, const GeometryVertexFormat &geometry_vertex_format, const AnsiString &name, const uint32_t vertex_count, const uint32_t index_count , ::hgl::render::vulkan::IndexType it, BufferManager *bm, ::hgl::render::vulkan::BufferAllocPolicy policy)
{
    if(!device || name.IsEmpty() || vertex_count==0)
        return nullptr;

    if(geometry_vertex_format.GetCount()==0)
        return nullptr;

    ::hgl::render::vulkan::IndexType index_type = ::hgl::render::vulkan::IndexType::ERR;

    if(index_count>0)
    {
        // 索引 buffer 统一使用 U32：mesh shader 的 SSBO 顶点取索按 uint[]（4 字节
        // 步长）读取 sbo_vertex_index（MeshShaderModeVertexPassthrough），U16/U8
        // buffer 会被错读出乱值索引；引擎已无 vkCmdDrawIndexed 路径，U32 化无副作用。
        it=::hgl::render::vulkan::IndexType::U32;

        if(!device->CheckIndexType(it, vertex_count))
            return nullptr;

        index_type = it;
    }

// 创建 GeometryData（使用 device 分配私有缓冲）
    GeometryData *pd = bm ? CreateGeometryData(bm, geometry_vertex_format, vertex_count, policy)
                          : CreateGeometryData(device, geometry_vertex_format, vertex_count, policy);

    if(!pd)
        return nullptr;

    // 创建所有 VertexAttribBuffer（内容为空）并传递 geometry 名字以追踪来源
    if(!pd->CreateAllVertexAttribBuffers(name))
    {
        GeometryDataLifecycleAccess::Destroy(pd);
        return nullptr;
    }

    // 创建索引缓冲（如果需要）
    if(index_count>0)
    {
        ::hgl::render::vulkan::IndexBuffer *ibo = pd->InitIBO(index_count, index_type, name+":IBO");

        if(!ibo)
        {
            GeometryDataLifecycleAccess::Destroy(pd);
            return nullptr;
        }
    }

    // Unmap just in case
    pd->UnmapAll();

    Geometry *geometry = GeometryFactory::Create(name, pd);

    if(!geometry)
    {
        GeometryDataLifecycleAccess::Destroy(pd);
        return nullptr;
    }

    if (bm && bm->GetGraphicsContext())
    {
        auto *gc = bm->GetGraphicsContext();
        if (gc && device)
        {
            if (auto *ssbo_registry = gc->GetGlobalSSBOBufferRegistry())
                geometry->RegisterMeshDrawParams(ssbo_registry, device);
        }
    }

    return geometry;
}

Geometry* GeometryCreater::CreateWithAABB(const math::Vector3f& min_bounds, const math::Vector3f& max_bounds)
{
    Geometry *p = Create();
    if(!p)
        return nullptr;

    math::BoundingVolumes bv;
    bv.SetFromAABB(min_bounds, max_bounds);
    p->SetBoundingVolumes(bv);

    return p;
}

}//namespace hgl::scene

#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include <vector>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene{

class BufferManager;
/*
    1.截止2024.4.27，根据vulkan.gpuinfo.org统计，只有9%的设备maxVertexInputAttributes为16，不存在低于16的设备。
         9.0%的设备为28 - 31
        70.7%的设备为32
         9.6%的设备为64

        由于我们暂时没有发现需要使用16个以上属性的情况，所以这里暂定使用16。
        (如果时间过去久远，可再次查询此值是否可改成更高的值，以及是否需要)

    2.为何va_name使用char[][]而不是String以及动态分配内存？

        就是为了必避动态分配内存，以及可以直接memcpy处理，所以此处这样定义。
*/

class GeometryData
{
protected:

    GeometryVertexFormat geometry_vertex_format;

    uint32_t        vertex_count;
    uint32_t        index_count;

    std::vector<::hgl::render::vulkan::VertexAttribBuffer *> vab_list;

    virtual ::hgl::render::vulkan::VertexAttribBuffer * CreateVertexAttribBuffer(const int vab_index,const VkFormat format,const void *data,const AnsiString &name)=0;

protected:

    /// 索引缓冲的**非拥有观察指针**：真正的所有权由派生类按创建路径持有
    /// （device 直连自持裸指针 / BufferManager 句柄表 / GeometryBufferPool 共享块）。
    ::hgl::render::vulkan::IndexBuffer *   ibo;

    virtual ::hgl::render::vulkan::IndexBuffer *CreateIndexBuffer(const uint32_t ic,const ::hgl::render::vulkan::IndexType &it,const AnsiString &name)=0;

    /**
     * 交回上一次 `CreateIndexBuffer` 得到的索引缓冲，并把 `ibo` 置空。
     *
     * 基类**不得**直接 `delete ibo`：BM 路径那样会绕过登记留下悬空身份，
     * GeometryBufferPool 路径那样会销毁多个几何共享的同一块索引缓冲（跨几何双 free）。
     */
    virtual void DestroyIBO()=0;

public:

    GeometryData(const GeometryVertexFormat &gvf,const uint32_t vc);

protected:

    /**
     * G-5：析构收为 protected —— 几何数据的物理销毁权只在持有它的几何对象与
     * 创建它的工厂/构建器一侧（`Geometry` / `GeometryCreater` /
     * `CreateGeometryData` 的失败回滚）。
     *
     * 业务层拿到的只有 `Geometry` 的观察指针，不存在「谁都能 delete 一份
     * 几何数据」的第二条路。
     */
    virtual ~GeometryData();

    friend class Geometry;
    friend class GeometryCreater;
    friend class GeometryLoader;
    friend struct GeometryDataLifecycleAccess;

public:

    const   uint32_t        GetVertexCount  ()const{return vertex_count;}
    const   uint32_t        GetVertexAttribBufferCount     ()const;
    const   int             GetVertexAttribBufferIndex     (const ::hgl::render::VertexSemantic semantic)const;
    const   GeometryVertexFormat &GetGeometryVertexFormat()const{return geometry_vertex_format;}
            int             DeclareVertexAttribute(const ::hgl::render::VertexSemantic semantic,const VkFormat format,const uint8_t vec_size=0,const uint32_t stride=0);
            int             DeclareVertexAttribute(const ::hgl::render::vulkan::VertexInputFormat *vif);

            bool            CreateAllVertexAttribBuffers(const AnsiString &geometry_name="Geometry");     //根据 GeometryVertexFormat 创建所有 VertexAttribBuffer

            ::hgl::render::vulkan::VertexAttribBuffer *           GetVertexAttribBuffer          (const int index)const;
            ::hgl::render::vulkan::VertexAttribBuffer *           GetVertexAttribBuffer          (const ::hgl::render::VertexSemantic semantic)const;

            ::hgl::render::vulkan::VertexAttribBuffer *           InitVertexAttribBuffer         (const int vab_index,const void *data,const AnsiString &name="VAB");

            ::hgl::render::vulkan::IndexBuffer *   InitIBO         (const int index_count,::hgl::render::vulkan::IndexType it,const AnsiString &name="IBO");
            ::hgl::render::vulkan::IndexBuffer *   GetIBO          (){return ibo;}
            uint32_t        GetIndexCount   ()const{return index_count;}

            /**
             * 本索引缓冲的托管句柄（没有托管身份时返回无效句柄）。
             *
             * 基类只观察裸指针；句柄是 `BufferTag` 粒度的访问身份，与本体
             * `BufferObjectHandle` 不是同一个东西，也不能由裸指针反推。派生类
             * 若通过句柄表持有所有权就覆写本方法，原始观察指针与托管身份因此
             * 能同时被表达，而不用假设二者数值相等。
             */
            virtual BufferHandle GetIBOHandle()const{return BufferHandle();}

    virtual int32_t         GetVertexOffset ()const=0;                      ///<取得顶点偏移(注意是顶点不是字节)
    virtual uint32_t        GetFirstIndex   ()const=0;                      ///<取得第一个索引

    virtual GeometryBufferPool * GetGeometryBufferPool()const=0;                            ///<取得顶点数据管理器

            void            UnmapAll();

};//class GeometryData

GeometryData *CreateGeometryData(::hgl::render::vulkan::Device *dev,const GeometryVertexFormat &gvf,const uint32_t vc);
GeometryData *CreateGeometryData(::hgl::render::vulkan::Device *dev,const GeometryVertexFormat &gvf,const uint32_t vc,::hgl::render::vulkan::BufferAllocPolicy policy);
GeometryData *CreateGeometryData(BufferManager *bm,const GeometryVertexFormat &gvf,const uint32_t vc);
GeometryData *CreateGeometryData(BufferManager *bm,const GeometryVertexFormat &gvf,const uint32_t vc,::hgl::render::vulkan::BufferAllocPolicy policy);
GeometryData *CreateGeometryData(GeometryBufferPool *pool,const GeometryVertexFormat &gvf,const uint32_t vc);
/// L3-3b：带完成证据阈值的 GeometryBufferPool 几何数据。`retire_epoch` 是覆盖本几何子范围的
/// 最后一条用途的提交序号；销毁时按该阈值推迟归还（见 `GeometryBufferPool::RetireIB/RetireVertexAttribBuffer`）。
GeometryData *CreateGeometryData(GeometryBufferPool *pool,const GeometryVertexFormat &gvf,const uint32_t vc,
                                 const uint64_t retire_epoch);
}//namespace hgl::scene

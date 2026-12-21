#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/render/vulkan/pipeline/VKPipeline.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/contracts/VertexAttribDef.h>
#include<hgl/scene/mesh/GeometryDataBuffer.h>
#include<hgl/scene/mesh/GeometryDrawRange.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene{
class PrimitiveAsset;

/*
 * A-4 审计结论（统一资源生命周期收口，勿重复评估）：
 *
 * 本类**不**纳入「受管资源」收口。理由不是"漏了"，而是它与资产域的 GPU 资源
 * 有本质区别：
 *   · 它是**运行期绘制单元**（geometry + material_program + pipeline 的组合视图），
 *     不是某一种可退休的 GPU 载荷；
 *   · 它里面的每个成员各有自己的所有者与释放路径：`geometry` 归资产注册表、
 *     `material_program` 归 `ShaderProgramManager`、`pipeline` 归通道，
 *     本类只持观察指针，析构里也只回收自己 new 的 `data_buffer`；
 *   · 因此「谁能销毁一个 Primitive」的答案是：**创建它的宿主**（世界/依赖树），
 *     不经 `BufferManager` 句柄退休，也不经资产注册表。
 *
 * `StaticMesh` 是 `Primitive` 的**合法所有者**（聚合语义），不是受管 GPU 资源。
 * 对这两个类型加 `!is_destructible_v` 栅栏会与实际所有权打架，故不加。
 */

/**
* 图元 — 运行时绘制单元（geometry + material_program + pipeline）
* 不持有 DescriptorBindingSet；所有资源绑定由 ECS recipe runtime 负责。
*/
class Primitive
{
    ::hgl::render::vulkan::Pipeline *          pipeline;
    ::hgl::render::vulkan::ShaderProgram *   material_program;
    Geometry *          geometry;

    GeometryDataBuffer *data_buffer;
    GeometryDrawRange   draw_range;

private:

    friend Primitive *DirectCreatePrimitive(Geometry *,::hgl::render::vulkan::ShaderProgram *,::hgl::render::vulkan::Pipeline *);

    Primitive(Geometry *,::hgl::render::vulkan::ShaderProgram *,::hgl::render::vulkan::Pipeline *,GeometryDataBuffer *);

public:

    virtual ~Primitive()
    {
        SAFE_CLEAR(data_buffer);
    }

            ::hgl::render::vulkan::Pipeline *          GetPipeline         (){return pipeline;}
            VkPipelineLayout    GetPipelineLayout   (){return material_program ? material_program->GetPipelineLayout() : VK_NULL_HANDLE;}
            ::hgl::render::vulkan::ShaderProgram *   GetShaderProgram  (){return material_program;}
            Geometry *          GetGeometry         (){return geometry;}
            AnsiString          GetGeometryName     (){return geometry->GetName();}
    const   BoundingVolumes &   GetBoundingVolumes  ()const{return geometry->GetBoundingVolumes();}

    const   GeometryDataBuffer *GetDataBuffer       ()const{return data_buffer;}
    const   GeometryDrawRange * GetRenderData       ()const{return &draw_range;}

            ::hgl::render::vulkan::VertexAttribBuffer *               GetVertexAttribBuffer              (const int index)const{return geometry->GetVertexAttribBuffer(index);}
            ::hgl::render::vulkan::VertexAttribBuffer *               GetVertexAttribBuffer              (const ::hgl::render::VertexSemantic semantic)const{return geometry->GetVertexAttribBuffer(semantic);}
            ::hgl::render::vulkan::IndexBuffer *       GetIBO              (){return geometry->GetIBO();}
            BufferHandle        GetIBOHandle        (){return geometry->GetIBOHandle();}

    virtual bool                UpdateGeometry      ();     ///<更新Geometry,一般用于Geometry改变数据后需要通知Mesh的情况

public:

            // 设置绘制数量（vertex/index），若大于数据量会被裁剪至数据量
            bool                SetDrawCounts(uint32_t draw_vertex_count,uint32_t draw_index_count=0);

            // 设置绘制范围和数量
            bool                SetDrawRange(int32_t vertex_offset,uint32_t first_index,uint32_t draw_vertex_count,uint32_t draw_index_count=0);

            // 取得缓冲区实际数据数量
            uint32_t            GetDataVertexCount()const{return draw_range.data_vertex_count;}
            uint32_t            GetDataIndexCount()const{return draw_range.data_index_count;}
};//class Primitive

Primitive *DirectCreatePrimitive(Geometry *,::hgl::render::vulkan::ShaderProgram *,::hgl::render::vulkan::Pipeline * = nullptr);
Primitive *CreatePrimitiveRuntime(Geometry *,::hgl::render::vulkan::ShaderProgram *,::hgl::render::vulkan::Pipeline * = nullptr);
}//namespace hgl::scene

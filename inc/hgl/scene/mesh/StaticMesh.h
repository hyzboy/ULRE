#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/type/ManagedArray.h>
#include <hgl/type/OrderedSet.h>
#include <hgl/type/ValueArray.h>
#include <hgl/scene/mesh/Primitive.h>
#include <hgl/scene/mesh/StaticMeshModelMeta.h>
#include <string>
#include <vector>
#include <cstdint>

#include<hgl/vk/VkFwd.h>

namespace hgl::scene{

/**
 * StaticMeshNode - 场景树节点
 * 描述一个场景节点的变换、包围体和引用到primitive_list的图元索引
 *
 * 变换真源是**局部 TRS**（`.scene` V2 的 TRSTable，GLTFConvert 无损导出）+
 * `parentIndex`/`children` 层级；两个矩阵字段仅为 `ComposeNodeMatrices`
 * 组合出的派生便利值，消费方（如 ECS 实例化）不应再从矩阵反分解 TRS。
 */
struct StaticMeshNode
{
    std::string          name;
    int32_t              parentIndex     = -1;              ///< -1 表示根节点
    std::vector<int32_t> children;                          ///< 子节点在 nodes_ 中的索引
    Matrix4f             localMatrix     { 1.0f };          ///< 派生值：由局部 TRS 组合
    Matrix4f             worldMatrix     { 1.0f };          ///< 派生值：沿父链组合
    bool                 hasTRS          = false;           ///< 局部 TRS 是否有效（无则单位变换）
    Vector3f             translation     {};
    Quatf                rotation        { 1.0f, 0.0f, 0.0f, 0.0f };  ///< w,x,y,z
    Vector3f             scale           { 1.0f, 1.0f, 1.0f };
    BoundingVolumes      nodeBounds;
    bool                 boundsValid     = false;
    std::vector<int32_t> primitiveIndices;                  ///< 引用 StaticMesh::primitive_list 的下标
};//struct StaticMeshNode

using GeometryPtrSet        =OrderedSet<Geometry *>;
using PipelinePtrSet        =OrderedSet<vk::Pipeline *>;
using PrimitiveList         =ManagedArray<Primitive>;

/**
* StaticMesh
* 多个Primitive的集合体
*
* A-4 审计结论（见 `Primitive.h` 同名结论）：`StaticMesh` 是 `Primitive` 的
* **合法所有者**（`PrimitiveList = ManagedArray<Primitive>`，聚合语义），
* 它是运行期场景对象而不是资产域的受管 GPU 资源：
*   · `geometry_set` / `pipeline_set` 只持引用，销毁归各自的所有者；
*   · 本类的析构负责回收自己持有的 `Primitive` 列表，因此**不适合**加
*     `!is_destructible_v` 栅栏 —— 那会与真实所有权打架。
*/
class StaticMesh
{
    // Primitive / 资源集合
    GeometryPtrSet          geometry_set;                                                                               ///< 关联的 Geometry 集合(仅持引用)
    PipelinePtrSet          pipeline_set;                                                                               ///< 使用到的管线集合(仅持引用)

    PrimitiveList           primitive_list;                                                                             ///< Primitive列表

    BoundingVolumes   bounding_volumes;                                                                           ///< 所有 Primitive 合并的本地包围体

    // 场景树
    std::vector<StaticMeshNode> nodes_;
    std::vector<int32_t>        rootNodes_;                                                                       ///< nodes_ 中根节点的下标

    ModelMeta                   model_meta_;                                                                   ///< `.model` 描述合集（空接口默认空）

public:

    StaticMesh();
    virtual ~StaticMesh();

public: // Geometry / Pipeline (仅保存引用，便于统计/查询)

    bool                        AttachGeometry      (Geometry *geometry);
    void                        DetachGeometry      (Geometry *geometry);
    const GeometryPtrSet &      GetGeometries       () const { return geometry_set; }
    const PipelinePtrSet &      GetPipelines        () const { return pipeline_set; }

public: // Primitive 管理

    const int                   GetPrimitiveCount   ()const{ return primitive_list.GetCount(); }
    const PrimitiveList &       GetPrimitiveList    ()const{ return primitive_list; }

    Primitive *                 CreatePrimitive     (Geometry *geometry, vk::ShaderProgram *material, vk::Pipeline *p=nullptr); ///< 创建并添加一个 Primitive

    bool                        AddPrimitive        (Primitive *sm);                                                    ///< 添加一个已有的 Primitive(StaticMesh 将接管其生命周期)

    void                        RemovePrimitive     (Primitive *sm);                                                    ///< 从 StaticMesh 中移除并销毁一个 Primitive

    void                        ClearPrimitives     ();                                                                 ///< 清空并销毁所有 Primitive

    void                        UpdatePrimitives  ();                                                                   ///< 当 Geometry/顶点绑定数据发生变化时,更新所有 Primitive 的渲染数据

public: // 包围盒

    void                        RefreshBoundingVolumes  ();
    const BoundingVolumes &     GetBoundingVolumes      () const { return bounding_volumes; }

private:

    void                        RebuildResourceSets ();

public: // 场景树

    int32_t                                 AddNode         (StaticMeshNode &&node);            ///< 追加节点，返回其在 nodes_ 里的下标
    void                                    SetRootNodes    (std::vector<int32_t> roots){ rootNodes_ = std::move(roots); }

    bool                                    HasSceneTree    ()const{ return !nodes_.empty(); }
    const std::vector<StaticMeshNode> &     GetNodes        ()const{ return nodes_; }
    const std::vector<int32_t> &            GetRootNodes    ()const{ return rootNodes_; }

public: // 描述合集（只读空接口；未装载/不支持时返回空）

    const ModelMeta &                       GetModelMeta    ()const{ return model_meta_; }

};//class StaticMesh
}//namespace hgl::scene

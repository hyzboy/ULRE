#pragma once

#include<hgl/type/String.h>
#include<hgl/math/geometry/BoundingVolumes.h>
#include<hgl/vk/VK.h>
#include<hgl/log/Log.h>
#include<hgl/graph/geo/GeometryVertexFormat.h>
#include<hgl/graph/geo/MeshletGeometryData.h>

namespace hgl::graph{

// 本头直接使用 CMMath 的 BoundingVolumes / 矩阵类型；此前靠 ViewportInfo.h 的
// `using namespace hgl::math` 传递可见性（契约层移走后该路径不再成立）。
using namespace hgl::math;

// forward declare GeometryData to avoid including heavy headers
class GeometryData;
class DeviceBuffer;
class GlobalSSBOBufferRegistry;

/**
 * 几何体数据访问接口<br>
 * Geometry的存为是为了屏蔽GeometryData的初始化之类的访问接口，以便于更好的管理和使用
 */
class Geometry
{
    OBJECT_LOGGER

protected:

    AnsiString      geometry_name;

    GeometryData *  geometry_data;

protected:

    BoundingVolumes bounding_volumes;    ///<包围体

public:

    Geometry(const AnsiString &pn,GeometryData *pd);
    virtual ~Geometry();

          void             SetBoundingVolumes(const BoundingVolumes &bv)
          {
              bounding_volumes=bv;

              // 一号双表：AABB 行的来源就是本包围体 ⇒ 来源一变必须刷新行。
              // （实测坑：GeometryCreater::CreateWithAABB 是"先 Create() 后 SetBoundingVolumes"，
              //   只在创建期写一次会让 AABB 行永远停在"未设"状态 —— 即始终可见哨兵。）
              RefreshGeometryAABBRow();
          }

    const BoundingVolumes &GetBoundingVolumes()const{return bounding_volumes;}

public:

    const   AnsiString &    GetName         ()const{ return geometry_name; }

    const   bool            IsValid         ()const{ return geometry_data!=nullptr; }///<是否有效

            virtual
            const   VkDeviceSize    GetVertexCount  ()const;

            const   uint32_t        GetVABCount     ()const;
            const   int             GetVABIndex     (const VertexSemantic semantic)const;

            VAB *           GetVAB          (const int)const;
            VAB *           GetVAB          (const VertexSemantic semantic)const;
            VkBuffer        GetVkBuffer     (const int index)const;
            VkBuffer        GetVkBuffer     (const VertexSemantic semantic)const;

    const   int32_t         GetVertexOffset ()const;                        ///<取得顶点偏移(注意是顶点不是字节)

    const   uint32_t        GetIndexCount   ()const;
            IndexBuffer *   GetIBO          ()const;
    const   uint32_t        GetFirstIndex   ()const;                        ///<取得第一个索引
    const   GeometryVertexFormat &GetGeometryVertexFormat()const;

    VertexDataManager *     GetVDM          ()const;                        ///<取得顶点数据管理器

protected:

    uint32_t            geometry_id = 0;
    GlobalSSBOBufferRegistry *mesh_draw_params_pool = nullptr;
    MeshletGeometryData meshlet_data;
    uint32_t meshlet_descriptor_offset = 0;
    uint32_t meshlet_bounds_offset = 0;
    uint32_t meshlet_vertex_offset = 0;
    uint32_t meshlet_triangle_offset = 0;
    uint32_t meshlet_count = 0;
    uint32_t meshlet_vertex_count = 0;
    uint32_t meshlet_triangle_count = 0;

    // 阶段 C1：Cluster DAG 全量表的池区间。行号 = 稳定 cluster / group ID（不是发布行号），
    // 因此 C2/C3 的 cut 可以按 ID 直接寻址；全 0 = 无 DAG 或未上传。
    uint32_t cluster_meta_offset = 0;
    uint32_t cluster_descriptor_offset = 0;
    uint32_t cluster_bounds_offset = 0;
    uint32_t cluster_group_offset = 0;
    uint32_t cluster_member_offset = 0;
    uint32_t cluster_leaf_id_offset = 0;
    uint32_t cluster_count = 0;
    uint32_t cluster_group_count = 0;
    uint32_t cluster_member_count = 0;
    uint32_t cluster_leaf_count = 0;

    /// C1 上传：把 clusters 的六张全量表写进池并自证（失败自动回滚，可重试）。
    /// mesh_vertex_base / mesh_triangle_base = 本次已申请的 Meshlet 顶点/三角形池基址。
    bool UploadClusterTables(GlobalSSBOBufferRegistry *pool,
                             uint32_t mesh_vertex_base, uint32_t mesh_vertex_count,
                             uint32_t mesh_triangle_base, uint32_t mesh_triangle_count);
    void ReleaseClusterTables(GlobalSSBOBufferRegistry *pool);

public:

    /// 刷新 GeometryAABB 行（一号双表的 AABB 行**唯一写入口**）：从当前包围体生成 AABB 行。
    /// 无效包围体 ⇒ 写「始终可见」哨兵（radius < 0）；无池/无行号时静默跳过（尚未注册）。
    void                RefreshGeometryAABBRow();

    /// Cluster 基址行写入口（C3-W5，**第二个一号双表**）：把本几何六段池偏移/计数写进
    /// ClusterGeometryBasePool 的 geometry_id 行，供「工作项生成内核」填 ClusterWorkItem 基址段。
    /// 同样是清空入口：ReleaseClusterTables 之后重刷 ⇒ 无 DAG 几何恒为全 0 行，
    /// 不会留下指向已释放池段的脏基址。仅在已注册池且 geometry_id != 0 时写。
    void                RefreshClusterGeometryBaseRow();

    uint32_t            GetGeometryID() const { return geometry_id; }
    uint32_t            GetMeshletOffset() const { return meshlet_descriptor_offset; }
    uint32_t            GetMeshletCount() const { return meshlet_count; }
    bool                SetMeshletData(const MeshletGeometryData &data);

    /// Geometry v2 的 Cluster DAG 是否已随几何体载入（阶段 B 仅驻留 CPU，不参与绘制）。
    bool                HasClusterDag() const { return meshlet_data.HasClusterDag(); }
    /// DAG 全量数据；上传后依然存在（上传只回收四个池数组）。
    const ClusterGeometryData &GetClusterData() const { return meshlet_data.clusters; }

    /// C1：全量表已上传到 GPU（行号 = 稳定 cluster ID）。
    bool                HasClusterGpuTables() const { return cluster_count != 0; }
    uint32_t            GetClusterDescriptorOffset() const { return cluster_descriptor_offset; }
    uint32_t            GetClusterBoundsOffset() const { return cluster_bounds_offset; }
    // C3-3：cut/NF/闭包按**池内绝对行号**寻址，四个基址必须对外可读（见 contract §4.2f）。
    // 未上传（无 DAG）时全为 0，与 HasClusterGpuTables()==false 同判。
    uint32_t            GetClusterMetaOffset() const { return cluster_meta_offset; }
    uint32_t            GetClusterGroupOffset() const { return cluster_group_offset; }
    uint32_t            GetClusterMemberOffset() const { return cluster_member_offset; }
    uint32_t            GetClusterMemberCount() const { return cluster_member_count; }
    uint32_t            GetClusterLeafIdOffset() const { return cluster_leaf_id_offset; }
    uint32_t            GetClusterCount() const { return cluster_count; }
    uint32_t            GetClusterGroupCount() const { return cluster_group_count; }
    uint32_t            GetClusterLeafCount() const { return cluster_leaf_count; }
    const GlobalSSBOBufferRegistry *GetMeshDrawParamsRegistry() const { return mesh_draw_params_pool; }
    void                SetGeometryID(uint32_t id) { geometry_id = id; }

    bool                RegisterMeshDrawParams(GlobalSSBOBufferRegistry *pool, VulkanDevice *dev);
    bool                EnsureMeshDrawParams(GlobalSSBOBufferRegistry *pool, VulkanDevice *dev)
    {
        if (geometry_id != 0)
            return true;
        return RegisterMeshDrawParams(pool, dev);
    }

};//class Geometry
}//namespace hgl::graph

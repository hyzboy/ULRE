// ModelPackFormat.h — MDL4 模型包（`.model` minipack）二进制词汇表
//
// `.model` 是模型描述合集（Prefab Descriptor）：只保存场景节点树、材质/几何
// 引用以及包围体、碰撞、阴影代理、灯光、挂点、骨骼与动画等描述元数据。
// 渲染几何的唯一数据源是独立 `.geometry` 资产；PrimitiveTable 只存 geometry_index，
// GeometryTable 与 MaterialTable 通过 128 位 AssetID 引用资产，不存物理路径。
// 本项目从 0 到 1 使用当前格式，不保留旧模型包格式或兼容读取路径。
// 扩展表仍为可选，但已存在扩展表的布局必须合法。
//
// 作者态路径由 GLTFConvert 输出到 .model.toml；本结构只描述 bake 后二进制。

#pragma once

#include <cstdint>
#include <cstring>
#include <hgl/asset/AssetID.h>
#include <hgl/math/Quaternion.h>

namespace hgl::scene::modelpack
{
    constexpr uint32_t kModelPackV4Magic = 0x344C444Du; // 'MDL4'
    constexpr uint16_t kModelPackVersionMajor = 4;
    constexpr uint16_t kModelPackVersionMinor = 0;
    constexpr uint32_t kModelPackFlagLittleEndian = 1u;

    // MiniPack 条目名：头部与表载荷分开存储。
    constexpr const char *kModelPackHeaderEntry = "ModelPackHeader";
    constexpr const char *kModelPayloadEntry    = "ModelPayload";

    enum class ModelTableType : uint32_t
    {
        NameTable         = 1,
        NodeTable         = 2,
        NodePrimIndex     = 3,
        NodeChildIndex    = 4,
        RootIndex         = 5,
        TRSTable          = 6,
        BoundsTable       = 7,
        PrimitiveTable    = 8,
        MaterialTable     = 9,
        GeometryTable     = 10,
        StringPool        = 11,
        // ── 描述扩展表（20..59）：全部可选；未知/缺失表按空描述处理 ──
        ModelBoundsSummary = 20, // PackedModelBoundsSummary：整模型局部 AABB + BoundingSphere
        ShadowProxyDesc    = 21, // PackedShadowProxyDesc：阴影代理指定
        SimpleColliderTable = 30, // PackedSimpleCollider：JoltPhysics 基础碰撞体
        ConvexHullLodTable  = 31, // PackedConvexHullLod：多级凸包分级描述
        ConvexHullTable     = 32, // PackedConvexHull：单个凸包条目
        ConvexHullVertexBlob = 33, // float[3] 紧凑凸包顶点流
        ConvexHullIndexBlob  = 34, // uint32 凸包索引流（可选）
        CollisionRefTable    = 35, // PackedCollisionRef：外部复杂 .collision 内容哈希引用
        LightTable         = 40, // PackedModelLight：glTF KHR_lights_punctual
        SocketTable        = 41, // PackedModelSocket：命名挂点
        SkeletonTable      = 50, // PackedSkeleton：骨骼蒙皮骨架描述（预留）
        JointTable         = 51, // PackedJoint：关节节点、父关节与逆绑定矩阵（预留）
        AnimationClipTable = 52, // PackedAnimClip：关键帧/帧动画片段描述（预留）
        AnimChannelTable   = 53, // PackedAnimChannel：TRS/Weights 动画通道（预留）
        AnimKeyframeBlob   = 54, // float[]：动画时间与关键帧值数据块（预留）
        SkeletonAssetTable = 55, // PackedSkeletonRef：外部 .skeleton 资产的 GUID 引用
        AnimAssetTable     = 56, // PackedAnimRef：外部 .anim 资产的 GUID 引用
    };

    // 扩展描述中的枚举均固定为 uint8_t，便于跨工具链与未来扩展。
    enum class ModelShadowProxyMode : uint8_t
    {
        Self             = 0, // 直接使用原渲染几何
        SimpleCollider   = 1, // 引用 SimpleColliderTable
        ConvexHull       = 2, // 引用 ConvexHullLodTable / ConvexHullTable
        ExternalGeometry = 3, // 引用 StringPool 中的外部低模 .geometry
    };

    enum class ModelColliderShape : uint8_t
    {
        Sphere         = 0,
        Box            = 1,
        Capsule        = 2,
        Cylinder       = 3,
        TaperedCapsule = 4,
    };

    enum class ModelLightType : uint8_t
    {
        Directional = 0,
        Point       = 1,
        Spot        = 2,
    };

    enum class ModelAnimTargetPath : uint8_t
    {
        Translation = 0,
        Rotation    = 1,
        Scale       = 2,
        Weights     = 3, // glTF morph target weights
    };

    enum class ModelAnimInterpolation : uint8_t
    {
        Step        = 0,
        Linear      = 1,
        CubicSpline = 2,
    };

    struct ModelPackHeader
    {
        uint32_t magic;
        uint16_t version_major;
        uint16_t version_minor;
        uint32_t flags;
        int32_t  model_name_index;

        uint32_t node_count;
        uint32_t root_count;
        uint32_t primitive_count;
        uint32_t material_count;
        uint32_t geometry_count;

        uint32_t dir_offset;
        uint32_t dir_count;
        uint32_t payload_size;
        uint32_t reserved;
    };

    struct ModelTableDesc
    {
        uint32_t type;
        uint32_t offset;
        uint32_t size;
        uint32_t stride;
    };

#pragma pack(push, 1)
    // 与 exporters::TRS 一致（glm::vec3 + glm::quat + glm::vec3 = 40 字节）。
    // 用裸 float 数组而不是 glm 类型，避免 GLM_FORCE_DEFAULT_ALIGNED_GENTYPES 引入填充。
    struct PackedTRS
    {
        float translation[3];   // 12
        float rotation[4];      // 16: quaternion [w, x, y, z]
        float scale[3];         // 12
    };

    inline hgl::math::Quatf PackedTRSToQuat(const PackedTRS &trs)
    {
        return hgl::math::Quatf(
            trs.rotation[0],
            trs.rotation[1],
            trs.rotation[2],
            trs.rotation[3]);
    }

    struct PackedNode
    {
        int32_t original_index;
        int32_t name_index;
        int32_t trs_index;          // 局部 TRS 表下标；<0 = 单位变换（产物不存矩阵）
        int32_t bounds_index;
        int32_t first_primitive;
        int32_t primitive_count;
        int32_t first_child;
        int32_t child_count;
    };

    struct PackedPrimitive
    {
        int32_t  original_index;
        // 唯一几何引用：PrimitiveTable -> GeometryTable[geometry_index]。
        int32_t  geometry_index;
        // -1 = 图元无材质（合法默认材质）；否则 MaterialTable 行号。
        int32_t  material_index;
        uint32_t reserved;          // 必须为 0
    };

    struct PackedAssetID
    {
        uint8_t bytes[hgl::asset::AssetID::kByteCount];
    };

    inline PackedAssetID PackAssetID(const hgl::asset::AssetID &id)
    {
        PackedAssetID packed{};
        id.ToBytes(packed.bytes);
        return packed;
    }

    inline hgl::asset::AssetID UnpackAssetID(const PackedAssetID &packed)
    {
        return hgl::asset::AssetID::FromBytes(packed.bytes);
    }

    // MaterialTable 行（行序 = material_index）。零 data_id + data_row=-1 表示无数据块。
    struct PackedMaterial
    {
        int32_t  original_index;
        int32_t  name_index;        // NameTable 行号；-1 = 无名
        PackedAssetID recipe_id;
        PackedAssetID data_id;
        int32_t  data_row;
    };

    // GeometryTable 行：geometry_id 指向独立 .geometry 资产。
    struct PackedGeometry
    {
        int32_t  original_index;
        PackedAssetID geometry_id;
    };

    struct PackedGeometryView
    {
        int32_t  original_index;
        uint32_t blob_offset;
        uint32_t blob_size;
        uint32_t blob_align;
    };

    // ── 描述扩展表（20..54）────────────────────────────────────────────────
    // ModelBoundsSummary(20)：整模型局部空间的汇总包围体；无有效几何时可省略。
    struct PackedModelBoundsSummary
    {
        float aabb_min[3];       // 12
        float aabb_max[3];       // 12
        float sphere_center[3];  // 12
        float sphere_radius;     // 4，<0 表示无效
    };

    // ShadowProxyDesc(21)：为整模型（node=-1, primitive=-1）或指定节点/图元选择阴影代理。
    // proxy_mode=Self 时忽略 ref_*；SimpleCollider/ConvexHull 的 ref_index 指向对应表行；
    // ExternalGeometry 时 ref_index/ref_length 指向 StringPool 中的 .geometry 文件名。
    struct PackedShadowProxyDesc
    {
        int32_t  target_node_index;
        int32_t  target_primitive_index;
        uint8_t  proxy_mode;         // ModelShadowProxyMode
        uint8_t  convex_lod_level;   // 多级凸包等级（0=最精细）
        uint8_t  flags;              // bit0: cast_only（只参与阴影，不替代主渲染）
        uint8_t  reserved;
        uint32_t ref_index;
        uint32_t ref_length;
    };

    // SimpleColliderTable(30)：可直接映射 JoltPhysics Shape 的基础碰撞体。
    // params 解释：
    //   Sphere: params[0]=radius
    //   Box: params[0..2]=half_extents(x,y,z)
    //   Capsule/Cylinder: params[0]=radius, params[1]=half_height
    //   TaperedCapsule: params[0]=top_radius, params[1]=bottom_radius, params[2]=half_height
    struct PackedSimpleCollider
    {
        int32_t   node_index;        // -1 = 模型根
        uint8_t   shape_type;        // ModelColliderShape
        uint8_t   flags;             // 预留（trigger/query only 等）
        uint16_t  material_tag;      // 物理材质标签（索引由物理层定义）
        PackedTRS local_trs;         // 相对挂载节点的局部变换（40B）
        float     params[4];         // 尺寸参数
    };

    // CollisionRefTable(35)：外部复杂碰撞文件的内容哈希引用。
    // 同内容哈希的 .collision 可跨模型复用同一份物理资产/形状缓存。
    struct PackedCollisionRef
    {
        uint64_t content_hash;       // FNV1a-64 of .collision file bytes
        uint32_t flags;              // 预留
        uint32_t reserved;           // 必须 0
    };

    // ConvexHullLodTable(31)：多级凸包（Multi-Level Convex Hulls）分级描述。
    // 同一个 node 可有多行不同 lod_level；每行指向 ConvexHullTable 的 hull_count 个凸包。
    // lod_level=0 为最精细，数值越大越粗；max_error 为该级相对源网格的最大允许误差。
    struct PackedConvexHullLod
    {
        int32_t  node_index;         // -1 = 模型根
        uint16_t lod_level;
        uint16_t flags;              // 预留
        float    max_error;
        uint32_t first_hull;
        uint32_t hull_count;
    };

    // ConvexHullTable(32)：单个凸包；索引指向前两个 Blob 表。
    struct PackedConvexHull
    {
        uint32_t first_vertex;
        uint32_t vertex_count;
        uint32_t first_index;
        uint32_t index_count;        // 0 = 未提供面索引（仅点云/凸包构建用）
        float    aabb_min[3];
        float    aabb_max[3];
    };

    // LightTable(40)：glTF KHR_lights_punctual 导出的灯光描述（占位）。
    struct PackedModelLight
    {
        int32_t  node_index;         // 灯光挂载的节点
        uint8_t  light_type;         // ModelLightType
        uint8_t  flags;
        uint16_t reserved;
        float    color[3];           // 线性 RGB
        float    intensity;
        float    range;              // 点光/聚光衰减范围
        float    inner_cone_angle;   // 弧度
        float    outer_cone_angle;   // 弧度
    };

    // SocketTable(41)：命名挂点（武器/特效/UI 锚点）；name_index 指向 NameTable。
    struct PackedModelSocket
    {
        int32_t   node_index;
        int32_t   name_index;
        PackedTRS local_trs;
    };

    // SkeletonTable(50)：骨骼蒙皮骨架描述（预留；不要求当前运行时消费）。
    struct PackedSkeleton
    {
        int32_t  node_index;         // 骨架关联的节点（-1 = 模型根）
        int32_t  skeleton_root_node; // 根关节节点下标（-1 = 无）
        uint32_t first_joint;
        uint32_t joint_count;
        uint32_t flags;
        uint32_t reserved;
    };

    // JointTable(51)：关节条目；inverse_bind_matrix 为列主序 4x4（glTF 约定）。
    struct PackedJoint
    {
        int32_t node_index;
        int32_t parent_joint;        // 指向 JointTable 的下标；-1 = 根
        float   inverse_bind_matrix[16];
    };

    // AnimationClipTable(52)：关键帧/帧动画片段描述（预留）。
    // 通道采用统一的时间/值布局，骨骼动画（node TRS）与 glTF morph weights 均复用。
    struct PackedAnimClip
    {
        int32_t  name_index;         // 指向 NameTable
        float    duration;           // 秒
        uint32_t flags;              // bit0: loop
        uint32_t first_channel;
        uint32_t channel_count;
        uint32_t reserved;
    };

    // AnimChannelTable(53)：单个动画通道；time/value 偏移均以 float 元素计，
    // 指向 AnimKeyframeBlob（float[]）。CubicSpline 的 value 每关键帧存
    // (in_tangent, value, out_tangent) 三元组；其余插值每关键帧存一个值。
    struct PackedAnimChannel
    {
        int32_t  target_node_index;
        uint8_t  target_path;        // ModelAnimTargetPath
        uint8_t  interpolation;      // ModelAnimInterpolation
        uint16_t flags;
        uint32_t time_offset;        // float 元素下标
        uint32_t time_count;         // 关键帧时间数量
        uint32_t value_offset;       // float 元素下标
        uint32_t value_count;        // 值/切线 float 数量
    };

    // SkeletonAssetTable(55)：外部骨架资产引用；skeleton_id 指向 .skeleton 资产 GUID。
    struct PackedSkeletonRef
    {
        int32_t  name_index;         // NameTable 行号；-1 = 无名
        int32_t  skeleton_root_node; // 模型节点下标；-1 = 无根
        PackedAssetID skeleton_id;
    };

    // AnimAssetTable(56)：外部动画片段资产引用；anim_id 指向 .anim 资产 GUID。
    struct PackedAnimRef
    {
        int32_t  name_index;         // NameTable 行号；-1 = 无名
        uint32_t flags;              // 预留，必须为 0
        PackedAssetID anim_id;
    };
#pragma pack(pop)

    static_assert(sizeof(PackedTRS) == 40, "PackedTRS size mismatch");
    static_assert(sizeof(PackedPrimitive) == 16, "PackedPrimitive size mismatch");
    static_assert(sizeof(PackedAssetID) == 16, "PackedAssetID size mismatch");
    static_assert(sizeof(PackedMaterial) == 44, "PackedMaterial size mismatch");
    static_assert(sizeof(PackedGeometry) == 20, "PackedGeometry size mismatch");
    static_assert(sizeof(PackedModelBoundsSummary) == 40, "PackedModelBoundsSummary size mismatch");
    static_assert(sizeof(PackedShadowProxyDesc) == 20, "PackedShadowProxyDesc size mismatch");
    static_assert(sizeof(PackedSimpleCollider) == 64, "PackedSimpleCollider size mismatch");
    static_assert(sizeof(PackedCollisionRef) == 16, "PackedCollisionRef size mismatch");
    static_assert(sizeof(PackedConvexHullLod) == 20, "PackedConvexHullLod size mismatch");
    static_assert(sizeof(PackedConvexHull) == 40, "PackedConvexHull size mismatch");
    static_assert(sizeof(PackedModelLight) == 36, "PackedModelLight size mismatch");
    static_assert(sizeof(PackedModelSocket) == 48, "PackedModelSocket size mismatch");
    static_assert(sizeof(PackedSkeleton) == 24, "PackedSkeleton size mismatch");
    static_assert(sizeof(PackedJoint) == 72, "PackedJoint size mismatch");
    static_assert(sizeof(PackedAnimClip) == 24, "PackedAnimClip size mismatch");
    static_assert(sizeof(PackedAnimChannel) == 24, "PackedAnimChannel size mismatch");
    static_assert(sizeof(PackedSkeletonRef) == 24, "PackedSkeletonRef size mismatch");
    static_assert(sizeof(PackedAnimRef) == 24, "PackedAnimRef size mismatch");

    inline const ModelTableDesc *FindTableDesc(const ModelTableDesc *dir, uint32_t dir_count, ModelTableType type)
    {
        const uint32_t t = static_cast<uint32_t>(type);
        for (uint32_t i = 0; i < dir_count; ++i)
        {
            if (dir[i].type == t)
                return dir + i;
        }
        return nullptr;
    }

    inline bool TryGetTableRange(const uint8_t *payload, uint32_t payload_size, const ModelTableDesc *td, const uint8_t *&ptr, uint32_t &size)
    {
        if (!td)
            return false;
        if (!payload)
            return false;
        if (td->offset > payload_size || td->size > payload_size - td->offset)
            return false;
        ptr = payload + td->offset;
        size = td->size;
        return true;
    }
}//namespace hgl::scene::modelpack

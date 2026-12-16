// StaticMeshModelMeta.h — `.model` 描述合集的运行时只读视图
//
// 与 `ModelPackFormat.h` 的 Packed* 表一一对应，但使用引擎自有数学与 HGL 容器。
// 当前仅 `ModelBoundsSummary` 由装载器填充；碰撞、阴影代理、灯光、挂点、骨骼与
// 动画均为预留空接口：未消费的字段保持为空，未来接入 JoltPhysics / ShadowPass /
// 动画系统时直接读取，不需要改动 `.model` 资产格式。

#pragma once

#include<hgl/scene/SceneIncludes.h>
#include<hgl/CoreType.h>

#include<hgl/math/geometry/BoundingVolumes.h>
#include<hgl/math/Vector.h>
#include<hgl/math/Quaternion.h>
#include<hgl/type/ValueArray.h>
#include<hgl/asset/AssetID.h>

namespace hgl::scene
{
    /// 整模型局部空间的汇总包围体（来自 MDL4 `ModelBoundsSummary(20)`）。
    struct ModelBoundsSummary
    {
        bool valid = false;
        math::AABB aabb;
        math::BoundingSphere sphere;

        ModelBoundsSummary() { Clear(); }

        void Clear()
        {
            valid = false;
            aabb.Clear();
            sphere.Clear();
        }
    };

    /// 阴影代理指定（来自 `ShadowProxyDesc(21)`）。
    struct ModelShadowProxyDesc
    {
        int32 target_node_index = -1;
        int32 target_primitive_index = -1;
        uint8 proxy_mode = 0;        // ModelShadowProxyMode
        uint8 convex_lod_level = 0;
        uint8 flags = 0;
        uint32 ref_index = 0;
        uint32 ref_length = 0;
    };

    /// 简单碰撞体描述（来自 `SimpleColliderTable(30)`，面向 JoltPhysics）。
    struct ModelSimpleColliderDesc
    {
        int32 node_index = -1;
        uint8 shape_type = 0;        // ModelColliderShape
        uint8 flags = 0;
        uint16 material_tag = 0;
        math::Vector3f translation { 0.0f, 0.0f, 0.0f };
        math::Quatf rotation { 1.0f, 0.0f, 0.0f, 0.0f };
        math::Vector3f scale { 1.0f, 1.0f, 1.0f };
        float params[4] { 0.0f, 0.0f, 0.0f, 0.0f };
    };

    /// 多级凸包分级描述（来自 `ConvexHullLodTable(31)`）。
    struct ModelConvexHullLodDesc
    {
        int32 node_index = -1;
        uint16 lod_level = 0;
        uint16 flags = 0;
        float max_error = 0.0f;
        uint32 first_hull = 0;
        uint32 hull_count = 0;
    };

    /// 单个凸包条目（来自 `ConvexHullTable(32)`）。
    struct ModelConvexHullDesc
    {
        uint32 first_vertex = 0;
        uint32 vertex_count = 0;
        uint32 first_index = 0;
        uint32 index_count = 0;
        math::Vector3f aabb_min { 0.0f, 0.0f, 0.0f };
        math::Vector3f aabb_max { 0.0f, 0.0f, 0.0f };
    };

    /// 灯光描述（来自 `LightTable(40)`，占位）。
    struct ModelLightDesc
    {
        int32 node_index = -1;
        uint8 light_type = 0;        // ModelLightType
        uint8 flags = 0;
        math::Vector3f color { 1.0f, 1.0f, 1.0f };
        float intensity = 1.0f;
        float range = 0.0f;
        float inner_cone_angle = 0.0f;
        float outer_cone_angle = 0.0f;
    };

    /// 命名挂点（来自 `SocketTable(41)`，占位）。
    struct ModelSocketDesc
    {
        int32 node_index = -1;
        int32 name_index = -1;
        math::Vector3f translation { 0.0f, 0.0f, 0.0f };
        math::Quatf rotation { 1.0f, 0.0f, 0.0f, 0.0f };
        math::Vector3f scale { 1.0f, 1.0f, 1.0f };
    };

    /// 骨架描述（来自 `SkeletonTable(50)`，占位）。
    struct ModelSkeletonDesc
    {
        int32 node_index = -1;
        int32 skeleton_root_node = -1;
        uint32 first_joint = 0;
        uint32 joint_count = 0;
        uint32 flags = 0;
    };

    /// 关节描述（来自 `JointTable(51)`，占位）。
    struct ModelJointDesc
    {
        int32 node_index = -1;
        int32 parent_joint = -1;
        float inverse_bind_matrix[16] { 0.0f };
    };

    /// 动画片段描述（来自 `AnimationClipTable(52)`，占位）。
    struct ModelAnimClipDesc
    {
        int32 name_index = -1;
        float duration = 0.0f;
        uint32 flags = 0;
        uint32 first_channel = 0;
        uint32 channel_count = 0;
    };

    /// 动画通道描述（来自 `AnimChannelTable(53)`，占位）。
    struct ModelAnimChannelDesc
    {
        int32 target_node_index = -1;
        uint8 target_path = 0;       // ModelAnimTargetPath
        uint8 interpolation = 0;     // ModelAnimInterpolation
        uint16 flags = 0;
        uint32 time_offset = 0;
        uint32 time_count = 0;
        uint32 value_offset = 0;
        uint32 value_count = 0;
    };

    /// 外部骨架资产引用（来自 `SkeletonAssetTable(55)`）。
    struct ModelSkeletonAssetRef
    {
        int32 name_index = -1;
        int32 skeleton_root_node = -1;
        asset::AssetID skeleton_id;
    };

    /// 外部动画片段资产引用（来自 `AnimAssetTable(56)`）。
    struct ModelAnimAssetRef
    {
        int32 name_index = -1;
        asset::AssetID anim_id;
    };

    /**
     * `.model` 描述合集的运行时视图。
     *
     * 设计约定：
     *  - 所有列表默认空，查询接口永远可安全调用（不支持/未导出即空集合）；
     *  - 仅 P0 已实现 `bounds` 的装载；其余为格式与接口预留，不驱动渲染/物理；
     *  - 容器使用 HGL `ValueArray`，元素均为可平凡复制的 POD 描述。
     */
    struct ModelMeta
    {
        ModelBoundsSummary bounds;

        ValueArray<ModelShadowProxyDesc> shadow_proxies;
        ValueArray<ModelSimpleColliderDesc> simple_colliders;
        ValueArray<ModelConvexHullLodDesc> convex_hull_lods;
        ValueArray<ModelConvexHullDesc> convex_hulls;
        ValueArray<math::Vector3f> convex_hull_vertices;
        ValueArray<uint32> convex_hull_indices;
        ValueArray<ModelLightDesc> lights;
        ValueArray<ModelSocketDesc> sockets;
        ValueArray<ModelSkeletonDesc> skeletons;
        ValueArray<ModelJointDesc> joints;
        ValueArray<ModelAnimClipDesc> anim_clips;
        ValueArray<ModelAnimChannelDesc> anim_channels;
        ValueArray<float> anim_keyframe_data;
        ValueArray<ModelSkeletonAssetRef> skeleton_asset_refs;
        ValueArray<ModelAnimAssetRef> anim_asset_refs;

        void Clear()
        {
            bounds.Clear();
            shadow_proxies.Clear();
            simple_colliders.Clear();
            convex_hull_lods.Clear();
            convex_hulls.Clear();
            convex_hull_vertices.Clear();
            convex_hull_indices.Clear();
            lights.Clear();
            sockets.Clear();
            skeletons.Clear();
            joints.Clear();
            anim_clips.Clear();
            anim_channels.Clear();
            anim_keyframe_data.Clear();
            skeleton_asset_refs.Clear();
            anim_asset_refs.Clear();
        }

        bool IsEmpty() const
        {
            return !bounds.valid
                && shadow_proxies.IsEmpty()
                && simple_colliders.IsEmpty()
                && convex_hull_lods.IsEmpty()
                && convex_hulls.IsEmpty()
                && convex_hull_vertices.IsEmpty()
                && convex_hull_indices.IsEmpty()
                && lights.IsEmpty()
                && sockets.IsEmpty()
                && skeletons.IsEmpty()
                && joints.IsEmpty()
                && anim_clips.IsEmpty()
                && anim_channels.IsEmpty()
                && anim_keyframe_data.IsEmpty()
                && skeleton_asset_refs.IsEmpty()
                && anim_asset_refs.IsEmpty();
        }

        const ModelBoundsSummary &                GetBounds              () const { return bounds; }
        const ValueArray<ModelShadowProxyDesc> &   GetShadowProxies       () const { return shadow_proxies; }
        const ValueArray<ModelSimpleColliderDesc>& GetSimpleColliders     () const { return simple_colliders; }
        const ValueArray<ModelConvexHullLodDesc> & GetConvexHullLods      () const { return convex_hull_lods; }
        const ValueArray<ModelConvexHullDesc> &    GetConvexHulls         () const { return convex_hulls; }
        const ValueArray<math::Vector3f> &         GetConvexHullVertices  () const { return convex_hull_vertices; }
        const ValueArray<uint32> &                 GetConvexHullIndices   () const { return convex_hull_indices; }
        const ValueArray<ModelLightDesc> &         GetLights             () const { return lights; }
        const ValueArray<ModelSocketDesc> &        GetSockets            () const { return sockets; }
        const ValueArray<ModelSkeletonDesc> &      GetSkeletons          () const { return skeletons; }
        const ValueArray<ModelJointDesc> &         GetJoints             () const { return joints; }
        const ValueArray<ModelAnimClipDesc> &      GetAnimClips          () const { return anim_clips; }
        const ValueArray<ModelAnimChannelDesc> &   GetAnimChannels       () const { return anim_channels; }
        const ValueArray<float> &                  GetAnimKeyframeData   () const { return anim_keyframe_data; }
        const ValueArray<ModelSkeletonAssetRef> &  GetSkeletonAssetRefs  () const { return skeleton_asset_refs; }
        const ValueArray<ModelAnimAssetRef> &      GetAnimAssetRefs      () const { return anim_asset_refs; }
    };
}//namespace hgl::scene

#pragma once

#include <hgl/graph/BufferAnnotation.h>
#include <hgl/math/Vector.h>
#include <cstddef>
#include <cstdint>

// Cluster DAG（Meshlet LOD）GPU 共享表契约。
// 见 doc/meshlet-lod-build-contract.md §4：文件 ABI 与 GPU ABI 不同，
// 转换在 GeometryLoader 内一次性完成（i32 -1 哨兵 -> 0xFFFFFFFF）。
// 阶段 B 只定义结构与断言，阶段 C/D 才参与上传与着色。
namespace hgl::graph::ssbo
{
    using hgl::math::Vector4f;

    // 无引用哨兵（文件里写 int32 -1，读取后规范化为该值）。
    inline constexpr uint32_t kClusterGroupNone = 0xFFFFFFFFu;

    // ClusterMetaRow 与既有 MeshletDescriptorRow 平行索引：
    // 几何访问（vertex_offset / triangle_offset / bounds_index / counts）仍走描述符表，
    // 本行只承载 DAG 链接信息，避免放大热路径描述符。
    struct alignas(16) HGL_SSBO_ROW ClusterMetaRow
    {
        uint32_t owner_group = 0;
        uint32_t refined_group = kClusterGroupNone;  // kClusterGroupNone = 原始表面叶 cluster
        // bits 0..7: depth; bits 8..15: flags; bits 16..31: 保留(0)
        uint32_t depth_flags = 0;
        uint32_t reserved = 0;
    };

    inline constexpr uint32_t kClusterDepthShift = 0u;
    inline constexpr uint32_t kClusterDepthMask = 0xFFu;
    inline constexpr uint32_t kClusterFlagsShift = 8u;
    inline constexpr uint32_t kClusterFlagsMask = 0xFFu;

    // ClusterMetaRow.depth_flags / ClusterGroupRow.flags 位定义（与文件 ABI 一致）
    inline constexpr uint32_t kClusterFlagLeaf = 1u << 0;      // refined_group == none
    inline constexpr uint32_t kClusterGroupFlagTerminal = 1u << 0;  // 不可被更粗替代（其 error 为 FLT_MAX）

    inline uint32_t GetClusterDepth(const ClusterMetaRow &meta)
    {
        return (meta.depth_flags >> kClusterDepthShift) & kClusterDepthMask;
    }

    inline uint32_t GetClusterFlags(const ClusterMetaRow &meta)
    {
        return (meta.depth_flags >> kClusterFlagsShift) & kClusterFlagsMask;
    }

    inline void SetClusterDepthFlags(ClusterMetaRow &meta, uint32_t depth, uint32_t flags)
    {
        meta.depth_flags = ((depth & kClusterDepthMask) << kClusterDepthShift)
            | ((flags & kClusterFlagsMask) << kClusterFlagsShift);
    }

    // 每个 group 一行：粗替代物的误差 sphere（局部空间），是 cut 判定真源。
    // error_ext.x 沿用上游 clodGroup::simplified.error 语义 =「本组简化出的更粗 cluster 的累计误差」；
    // terminal 组（flags bit0）无更粗替代，写出 FLT_MAX（不是 0），判定不依赖 flags。
    // 渲染 cluster x 的唯一规则（threshold 为像素预算换算出的世界误差）：
    //   groups[x.owner_group].error > threshold
    //   && (x.refined_group == kClusterGroupNone || groups[x.refined_group].error <= threshold)
    // 即：本组的更粗替代超预算，且本 cluster 自身（来自更细的生产者组）在预算内。
    // 注意禁止把 Inf/NaN 用作除 FLT_MAX 之外的标记；FLT_MAX 是契约内的合法 terminal 标记。
    struct alignas(16) HGL_SSBO_ROW ClusterGroupRow
    {
        Vector4f center_radius = Vector4f(0.0f);  // xyz 中心，w 半径
        Vector4f error_ext = Vector4f(0.0f);       // x 更粗替代的累计误差(terminal=FLT_MAX)，y/z/w 保留(0)
        int32_t depth = 0;
        uint32_t member_first = 0;   // cluster_members 起点
        uint32_t member_count = 0;   // >= 1
        uint32_t flags = 0;
    };

    static_assert(sizeof(ClusterMetaRow) == 16);
    static_assert(alignof(ClusterMetaRow) == 16);
    static_assert(offsetof(ClusterMetaRow, owner_group) == 0);
    static_assert(offsetof(ClusterMetaRow, refined_group) == 4);
    static_assert(offsetof(ClusterMetaRow, depth_flags) == 8);
    static_assert(offsetof(ClusterMetaRow, reserved) == 12);

    static_assert(sizeof(ClusterGroupRow) == 48);
    static_assert(alignof(ClusterGroupRow) == 16);
    static_assert(offsetof(ClusterGroupRow, center_radius) == 0);
    static_assert(offsetof(ClusterGroupRow, error_ext) == 16);
    static_assert(offsetof(ClusterGroupRow, depth) == 32);
    static_assert(offsetof(ClusterGroupRow, member_first) == 36);
    static_assert(offsetof(ClusterGroupRow, member_count) == 40);
    static_assert(offsetof(ClusterGroupRow, flags) == 44);

    // cluster_members / cluster_leaf_ids 的 GPU 行：裸 u32 索引表，与文件段同布局。
    struct HGL_SSBO_ROW ClusterMemberRow
    {
        uint32_t cluster_index = 0;
    };

    static_assert(sizeof(ClusterMemberRow) == 4);
}

#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/render/contracts/BufferAnnotation.h>
#include <hgl/math/Vector.h>
#include <cstddef>
#include <cstdint>

// Cluster DAG（Meshlet LOD）GPU 共享表契约。
// 见 doc/meshlet-lod-build-contract.md §4：文件 ABI 与 GPU ABI 不同，
// 转换在 GeometryLoader 内一次性完成（i32 -1 哨兵 -> 0xFFFFFFFF）。
// 阶段 B 只定义结构与断言，阶段 C/D 才参与上传与着色。
namespace hgl::scene::ssbo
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

    // ── C3-W5：geometry 基址表（ClusterGeometryBasePool）────────────────────────
    // **一号双表**：与 MeshDrawParams 同 ID 索引（行号 = geometry_id），本池从不 Acquire，
    // 只由 Geometry::RegisterMeshDrawParams 成对静态写入；行 0 恒为「无 DAG」哨兵。
    // 7 张几何明细池（Meta/Descriptor/Bounds/Group/Member/Vertex/Triangle）各自独立分配，
    // 一个几何拿到的是 7 个互不相干的基址；GPU 侧只有 geometry_id，必须一次查全基址才能寻址。
    // 叶 cluster 恒位于 ClusterDescriptorPool 本几何区间的 [0, leaf_count)，因此不再有独立叶池；
    // descriptor/bounds/vertex/triangle 中的偏移均为几何内 0 基相对偏移，GPU 侧加本表基址。
    struct alignas(16) HGL_SSBO_ROW ClusterGeometryBaseRow
    {
        uint32_t cluster_first = 0;      // ClusterMetaPool 起始行（行号 = 稳定 cluster ID）
        uint32_t cluster_count = 0;      // 0 = 本几何没有 Cluster DAG（生成内核据此跳过）
        uint32_t group_first = 0;        // ClusterGroupPool 起始行
        uint32_t group_count = 0;
        uint32_t descriptor_first = 0;   // ClusterDescriptorPool 起始行（与 cluster 平行索引）
        uint32_t bounds_first = 0;       // ClusterBoundsPool 起始行（与 cluster 平行索引）
        uint32_t member_first = 0;       // ClusterMemberPool 起始行
        uint32_t member_count = 0;
        uint32_t vertex_first = 0;       // MeshletVertexPool 起始行（全局池绝对行号）；DGF 模式为顶点映射表基址
        uint32_t leaf_count = 0;         // 叶 cluster 数（叶恒位于本几何 ClusterDescriptorPool 的 [0, leaf_count)）
        uint32_t flags = 0;              // kClusterGeometryBaseFlag* 位掩码
        uint32_t triangle_first = 0;     // MeshletTrianglePool 起始行（Standard 模式；DGF 模式为 0）
        uint32_t dgf_first = 0;          // ClusterDgfBlockPool 起始行（DGF 模式；Standard 模式为 0）
        uint32_t reserved[3] = { 0, 0, 0 };
    };

    inline constexpr uint32_t kClusterGeometryBaseFlagHasDag = 1u << 0;   // cluster_count != 0
    inline constexpr uint32_t kClusterGeometryBaseFlagDgf = 1u << 1;      // DGF 几何（descriptor.geometry_format == DGF）

    static_assert(sizeof(ClusterGeometryBaseRow) == 64);
    static_assert(alignof(ClusterGeometryBaseRow) == 16);
    static_assert(offsetof(ClusterGeometryBaseRow, cluster_first) == 0);
    static_assert(offsetof(ClusterGeometryBaseRow, cluster_count) == 4);
    static_assert(offsetof(ClusterGeometryBaseRow, group_first) == 8);
    static_assert(offsetof(ClusterGeometryBaseRow, group_count) == 12);
    static_assert(offsetof(ClusterGeometryBaseRow, descriptor_first) == 16);
    static_assert(offsetof(ClusterGeometryBaseRow, bounds_first) == 20);
    static_assert(offsetof(ClusterGeometryBaseRow, member_first) == 24);
    static_assert(offsetof(ClusterGeometryBaseRow, member_count) == 28);
    static_assert(offsetof(ClusterGeometryBaseRow, vertex_first) == 32);
    static_assert(offsetof(ClusterGeometryBaseRow, leaf_count) == 36);
    static_assert(offsetof(ClusterGeometryBaseRow, flags) == 40);
    static_assert(offsetof(ClusterGeometryBaseRow, triangle_first) == 44);
    static_assert(offsetof(ClusterGeometryBaseRow, dgf_first) == 48);
    static_assert(offsetof(ClusterGeometryBaseRow, reserved) == 52);
}

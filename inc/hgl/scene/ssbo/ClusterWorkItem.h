#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/render/contracts/BufferAnnotation.h>
#include <cstddef>
#include <cstdint>

// 单 cluster 工作项：Cluster DAG 选择完成后，dispatch 侧按「已选 cluster 区间」派工。
// 见 doc/meshlet-lod-build-contract.md §4。阶段 B 只定义契约，不接入任何上传/绘制路径；
// 阶段 D 用它取代既有 32 字节 MeshletWorkItem（后者是「一组 meshlet 的连续区间」，
// 无法表达 LOD cut 之后非连续的选中集）。
namespace hgl::scene::ssbo
{
    // 每个「实例 × part × cluster 段」一行；cluster_first/cluster_count 指向
    // ClusterMetaPool 的连续段（同一 Geometry 内 cluster 按深度重排后即可保持连续）。
    struct alignas(16) HGL_SSBO_ROW ClusterWorkItem
    {
        uint32_t instance_row = 0;
        uint32_t part_row = 0;         // 0 for standalone geometry
        uint32_t geometry_id = 0;
        uint32_t cluster_first = 0;    // 绝对 ClusterMetaPool 行
        uint32_t cluster_count = 0;    // 该 part 实例的 cluster 总数（选中集在其内）
        uint32_t material_variant = 0; // 0 inherits the Part material
        uint32_t flags = 0;            // bit0 = 该 Geometry 有 LOD DAG（0 = leaf-only，等价旧路径）
        uint32_t entity_index = 0;     // EntityGPU row，诊断用稳定代际解析

        uint32_t group_first = 0;      // 绝对 ClusterGroupPool 行
        uint32_t group_count = 0;      // DAG group 数
        uint32_t view_error_scale = 0; // 16.16 定点 `|proj11|*viewport_height*0.5`（§4.2e），越界饱和；cut 判定输入
        uint32_t descriptor_first = 0; // 绝对 ClusterDescriptorPool 行（= 本 part 的 cluster 0）
                                       // Selected/Visible 行的 descriptor_row = 本值 + cluster_index
    };

    inline constexpr uint32_t kClusterWorkItemFlagHasLod = 1u << 0;
    inline constexpr uint32_t kClusterWorkItemFlagOrtho = 1u << 1;   // contract §4.2e：正交投影（无距离分母）

    static_assert(sizeof(ClusterWorkItem) == 48);
    static_assert(alignof(ClusterWorkItem) == 16);
    static_assert(offsetof(ClusterWorkItem, cluster_first) == 12);
    static_assert(offsetof(ClusterWorkItem, cluster_count) == 16);
    static_assert(offsetof(ClusterWorkItem, material_variant) == 20);
    static_assert(offsetof(ClusterWorkItem, flags) == 24);
    static_assert(offsetof(ClusterWorkItem, entity_index) == 28);
    static_assert(offsetof(ClusterWorkItem, group_first) == 32);
    static_assert(offsetof(ClusterWorkItem, group_count) == 36);
    static_assert(offsetof(ClusterWorkItem, view_error_scale) == 40);
    static_assert(offsetof(ClusterWorkItem, descriptor_first) == 44);
}

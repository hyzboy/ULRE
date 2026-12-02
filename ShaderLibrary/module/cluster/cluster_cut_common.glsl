#ifndef HGL_SHADERLIB_MODULE_CLUSTER_CUT_COMMON_GLSL
#define HGL_SHADERLIB_MODULE_CLUSTER_CUT_COMMON_GLSL

// ─────────────────────────────────────────────────────────────────────────────
// 阶段 C3-2：相机 cut 三个核（NF / 闭包 / cut）共享的 push 布局、NF 表访问与逐组判定式。
//
// 逐字段与 C++ 侧 `ClusterCutPushConstants` 同序同型（contract §4.2f 的表是口径真源）；
// 改这里必须同步改 §4.2f 与 C++ 结构 —— C++ 侧的 static_assert 只挡宽度，不挡字段顺序。
//
// 判定式与 contract §4.2e 逐式同构，唯一差别是 GPU 用 float 中间量、CPU 参考用 double；
// 两侧只在「判定余量足够大」时才保证同一结果（`ClusterCameraDecisionMargin`，§4.2f）。
// ─────────────────────────────────────────────────────────────────────────────

// 判定式要用到 group 行镜像；各核自行 include 其余行镜像（有 include guard，重复无害）
#include "module/descriptor/ssbo/cluster_group_row.glsl"

// 三个核共用同一个 push block：8×u64 + 10×u32 = 104B（标量布局无隐式填充，≤128B 上限）
layout(push_constant) uniform ClusterCutPush
{
    uint64_t addr_work_item;        // ClusterWorkItem 池（行号 = 本 work item 序号）
    uint64_t addr_meta;             // ClusterMetaPool 基址
    uint64_t addr_group;            // ClusterGroupPool 基址
    uint64_t addr_descriptor;       // ClusterDescriptorPool 基址（cut 暂未读，留作三角形统计）
    uint64_t addr_selected;         // Selected 表
    uint64_t addr_header;           // ClusterSelectionHeader（单行）
    uint64_t addr_nf;               // NF 表：uint32 × (work_item_count * nf_stride)，值只允许 0/1
    uint64_t addr_diag;             // 闭包诊断表：uint32 × 4

    uint threshold_bits;            // float 位模式：mode0 = 世界误差阈值 T；mode1 = 目标像素误差
    uint selected_capacity;         // Selected 表容量
    uint mode_flags;                // bit0：0=统一阈值（C3b-2 冻结基线）、1=相机；bit1：保留（必须为 0）
    uint work_item_count;           // 本次派发的 work item 行数
    uint nf_stride;                 // NF 表每组步长（= 本批 max(group_count)）
    uint near_plane_bits;           // mode1：近裁剪面距离
    uint eye_x_bits;                // mode1：世界空间视点 x
    uint eye_y_bits;                // mode1：世界空间视点 y
    uint eye_z_bits;                // mode1：世界空间视点 z
    uint view_scale_bits;           // mode1：局部→世界一致缩放 s（阶段 C；W5 换逐实例 L2W）
} pc;

// NF 表与诊断表都是裸 uint32 数组（不是 BufferGen 行类型，故不进 §4.2a 的冻结 ABI）
layout(buffer_reference, scalar, buffer_reference_align=4) buffer ClusterNfRef
{
    uint values[];
};

// [0]=closure_flips（GPU 闭包补真次数）  [1]=invalid_balls（误差球字段非法，§4.2f）
// [2]=nf_stride 不足 / 组号越界 / 闭包未收敛（三者都意味着数据或调用非法）  [3]=保留，必须恒为 0
layout(buffer_reference, scalar, buffer_reference_align=4) buffer ClusterDiagRef
{
    uint values[];
};

const uint kClusterGroupNone        = 0xFFFFFFFFu;   // refined_group == none ⇒ 叶子组
const uint kClusterGroupFlagTerminal = 1u << 0;      // ClusterRows.h
const uint kClusterWorkItemFlagOrtho = 1u << 1;      // ClusterWorkItem.h（§4.2e：正交走无分母分支）
const uint kClusterOverflowSelect   = 1u << 0;       // kClusterOverflowSelected（§4.2a）
const uint kClusterPushModeCamera   = 1u << 0;       // mode_flags.bit0
const float kViewErrorScaleDivisor  = 65536.0;       // 16.16 定点分母（2 的幂 ⇒ 除法逐位精确）

// 本 work item 的 NF 段基址（NF 表按 work item 分行；两个核的 dispatch 轴不同，故显式传行号）
uint ClusterNfBase(const uint wi_index)
{
    return wi_index * pc.nf_stride;
}

bool ClusterIsFinite(const vec3 v)
{
    return !(isnan(v.x) || isinf(v.x) || isnan(v.y) || isinf(v.y) || isnan(v.z) || isinf(v.z));
}

// §4.2e 的逐组 needs_finer（float 版）。短路顺序与 CPU 一致：terminal → 非法球 → 近裁剪 → 像素比较。
// 非法球在 CPU 侧是硬错误（cut 作废），GPU 无法回报布尔，故「保守置真 + 计入 diag[1]」（§4.2f）。
bool ClusterGroupNeedsFiner(const ClusterGroupData group, const vec3 eye, const float s,
                            const float px, const float near_plane, const float thr,
                            const bool ortho)
{
    if ((group.flags & kClusterGroupFlagTerminal) != 0u)
        return true;

    const float radius = group.center_radius.w;
    const float error  = group.error_ext.x;

    // 与 CPU 的 isfinite/负值判据逐条对应（!(x >= 0) 同时抓住负值与 NaN）
    if (isnan(error) || isinf(error) || error < 0.0
        || isnan(radius) || isinf(radius) || radius < 0.0
        || !ClusterIsFinite(group.center_radius.xyz))
    {
        atomicAdd(ClusterDiagRef(pc.addr_diag).values[1], 1u);
        return true;
    }

    const vec3  delta = group.center_radius.xyz * s - eye;
    const float r_world = radius * s;
    const float dist    = sqrt(dot(delta, delta));

    // 相机在误差球内、或球跨近裁剪面 ⇒ 必须细化（分母 dist-r 已被该守卫保证 > near > 0）
    if (!(dist > r_world + near_plane))
        return true;

    const float e_world = error * s;
    const float pixel   = ortho ? e_world * px : e_world * px / (dist - r_world);

    return pixel > thr;
}

#endif // HGL_SHADERLIB_MODULE_CLUSTER_CUT_COMMON_GLSL

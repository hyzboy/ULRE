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
// W5：逐实例 LocalToWorld。只取类型声明（LocalToWorldDataRef），不用 l2w 宏 ——
// 宏写死 pc_root.addr_l2w，而探针的 push block 叫 pc.addr_l2w（同一 ABI、不同地址来源）。
#include "module/descriptor/l2w_ssbo.glsl"

// 三个核共用同一个 push block：9×u64 + 12×u32 = 120B（标量布局无隐式填充，≤128B 上限）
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
    uint64_t addr_l2w;              // W5：逐实例 LocalToWorld 表基址（0 = 无，退回统一缩放 s）

    uint threshold_bits;            // float 位模式：mode0 = 世界误差阈值 T；mode1 = 目标像素误差
    uint selected_capacity;         // Selected 表容量
    uint mode_flags;                // bit0：0=统一阈值（C3b-2 冻结基线）、1=相机；bit1：1=逐实例 L2W（W5）
    uint work_item_count;           // 本次派发的 work item 行数
    uint nf_stride;                 // NF 表每组步长（= 本批 max(group_count)）
    uint near_plane_bits;           // mode1：近裁剪面距离
    uint eye_x_bits;                // mode1：世界空间视点 x
    uint eye_y_bits;                // mode1：世界空间视点 y
    uint eye_z_bits;                // mode1：世界空间视点 z
    uint view_scale_bits;           // mode1：局部→世界一致缩放 s（bit1=0 时的口径；bit1=1 时忽略）
    uint l2w_base_row;              // W5：本批实例在 L2W 表里的起始行（生产 = arena.l2w_base_row）
    uint l2w_capacity;              // W5：从 base 起可用的行数（生产 = arena.l2w_row_capacity）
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
const uint kClusterPushModeL2W      = 1u << 1;       // mode_flags.bit1：W5 逐实例 LocalToWorld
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

// 误差球字段合法性（与 CPU 的 isfinite/负值判据逐条对应；!(x >= 0) 同时抓住负值与 NaN）。
// 非法球在 CPU 侧是硬错误（cut 作废），GPU 无法回报布尔，故「保守置真 + 计入 diag[1]」（§4.2f）。
bool ClusterGroupBallValid(const ClusterGroupData group)
{
    const float radius = group.center_radius.w;
    const float error  = group.error_ext.x;

    return !(isnan(error) || isinf(error) || error < 0.0
             || isnan(radius) || isinf(radius) || radius < 0.0
             || !ClusterIsFinite(group.center_radius.xyz));
}

// 世界空间判定核心：§4.2e 的「近裁剪守卫 → 像素比较」，短路顺序与 CPU 一致。
// 调用方保证三个量都已是世界空间（由下面的 ClusterGroupNeedsFiner* 负责换算）。
bool ClusterNeedsFinerFromBall(const vec3 center_w, const float r_w, const float e_w,
                               const vec3 eye, const float px, const float near_plane,
                               const float thr, const bool ortho)
{
    const vec3  delta = center_w - eye;
    const float dist  = sqrt(dot(delta, delta));

    // 相机在误差球内、或球跨近裁剪面 ⇒ 必须细化（分母 dist-r 已被该守卫保证 > near > 0）
    if (!(dist > r_w + near_plane))
        return true;

    const float pixel = ortho ? e_w * px : e_w * px / (dist - r_w);

    return pixel > thr;
}

// §4.2e 的逐组 needs_finer（float 版，统一缩放 s）。短路顺序：terminal → 非法球 → 近裁剪 → 像素比较。
bool ClusterGroupNeedsFiner(const ClusterGroupData group, const vec3 eye, const float s,
                            const float px, const float near_plane, const float thr,
                            const bool ortho)
{
    if ((group.flags & kClusterGroupFlagTerminal) != 0u)
        return true;

    if (!ClusterGroupBallValid(group))
    {
        atomicAdd(ClusterDiagRef(pc.addr_diag).values[1], 1u);
        return true;
    }

    return ClusterNeedsFinerFromBall(group.center_radius.xyz * s,
                                     group.center_radius.w * s,
                                     group.error_ext.x * s,
                                     eye, px, near_plane, thr, ortho);
}

// §4.2g（W5）：逐实例 L2W 版本。世界球心 = M·(center,1)；缩放取基向量列长
// `sqrt(dot(M[0].xyz, M[0].xyz))` —— 与 `topology/meshlet.task` 同口径，因此同样
// **只支持均匀缩放、无切变**（§4.2g 已把这条写成调用前置条件）。
// 矩阵非法（非有限 / 零缩放）属于「数据或调用非法」：计入 diag[2] 并保守置真。
bool ClusterGroupNeedsFinerL2W(const ClusterGroupData group, const mat4 M, const vec3 eye,
                               const float px, const float near_plane, const float thr,
                               const bool ortho)
{
    if ((group.flags & kClusterGroupFlagTerminal) != 0u)
        return true;

    if (!ClusterGroupBallValid(group))
    {
        atomicAdd(ClusterDiagRef(pc.addr_diag).values[1], 1u);
        return true;
    }

    const float s = sqrt(dot(M[0].xyz, M[0].xyz));

    if (!(s > 0.0) || !ClusterIsFinite(M[0].xyz) || !ClusterIsFinite(M[1].xyz)
        || !ClusterIsFinite(M[2].xyz) || !ClusterIsFinite(M[3].xyz))
    {
        atomicAdd(ClusterDiagRef(pc.addr_diag).values[2], 1u);
        return true;
    }

    return ClusterNeedsFinerFromBall((M * vec4(group.center_radius.xyz, 1.0)).xyz,
                                     group.center_radius.w * s,
                                     group.error_ext.x * s,
                                     eye, px, near_plane, thr, ortho);
}

#endif // HGL_SHADERLIB_MODULE_CLUSTER_CUT_COMMON_GLSL

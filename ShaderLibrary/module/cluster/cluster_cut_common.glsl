#ifndef HGL_SHADERLIB_MODULE_CLUSTER_CUT_COMMON_GLSL
#define HGL_SHADERLIB_MODULE_CLUSTER_CUT_COMMON_GLSL

// ─────────────────────────────────────────────────────────────────────────────
// 相机 cut 三个核（NF / 闭包 / cut）共享的参数、NF 表访问与逐组判定式。
//
// 判定式与 contract §4.2e 逐式同构，唯一差别是 GPU 用 float 中间量、CPU 参考用 double；
// 两侧只在「判定余量足够大」时才保证同一结果（`ClusterCameraDecisionMargin`，§4.2f）。
// ─────────────────────────────────────────────────────────────────────────────

// 判定式要用到 group 行镜像；各核自行 include 其余行镜像（有 include guard，重复无害）
#include "module/descriptor/ssbo/cluster_group_row.glsl"
#include "module/descriptor/ssbo/cluster_cut_params.glsl"
// W5：逐实例 LocalToWorld。只取类型声明（LocalToWorldDataRef），不用 l2w 宏 ——
// 宏写死 pc_root.addr_l2w，而探针的 push block 叫 pc.addr_l2w（同一 ABI、不同地址来源）。
#include "module/descriptor/l2w_ssbo.glsl"

#ifndef HGL_CLUSTER_CAMERA_ONLY
layout(push_constant) uniform ClusterCutPush
{
    uint64_t addr_params;
} pc_root;

#define pc ClusterCutParamsBufferRef(pc_root.addr_params).rows[0]
#endif

#ifndef CLUSTER_DIAG_ADDRESS
#define CLUSTER_DIAG_ADDRESS pc.addr_diag
#endif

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
#ifndef HGL_CLUSTER_CAMERA_ONLY
uint ClusterNfBase(const uint wi_index)
{
    return wi_index * pc.nf_stride;
}

// W6 计数表：与 cluster_work_item_gen.comp / MeshletWorkItemCountRef 同布局
//   [0]=count（已发射行数） [1]=overflow [2]=capacity [3]=rejected
layout(buffer_reference, scalar, buffer_reference_align=16) buffer ClusterWiCountRef
{
    uint values[4];
};

// 本 invocation 的 work item 行是否有效（三核共用的第一道早退，contract §4.2h）。
//
// 两层门，缺一不可：
//   1. pc.work_item_count —— **派发上限**，GPU 生成链里宿主只能填 capacity（宿主在
//      提交前不知道 count），它挡的是「越出缓冲写域」；
//   2. 计数表 values[0] —— **活行数**，挡的是「没被生成核写入的槽位」。这些槽位的内容
//      是宿主预置的 0xDEADBEEF 哨兵（或上一帧残值），拿它去索引 cluster/group 池就是
//      越界读，绝不允许。
// addr_wi_count == 0 ⇒ 第 2 层关闭：工作项由宿主直接给定且行数精确，行为与 §4.2f/§4.2g 逐位一致。
// 注意：三核必须用**同一个**门（NF / 闭包 / cut 的行号口径一致），否则会出现
// 「NF 写了行 k、cut 没读行 k」这种静默半批。
bool ClusterWorkItemLive(const uint wi_index)
{
    if (wi_index >= pc.work_item_count)
        return false;
    if (pc.addr_wi_count == 0ul)
        return true;
    return wi_index < ClusterWiCountRef(pc.addr_wi_count).values[0];
}
#endif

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
                               const vec3 eye, const vec3 forward, const float px, const float near_plane,
                               const float thr, const bool ortho)
{
    const vec3 delta = center_w - eye;
    const float direction_length_sq = dot(forward, forward);
    const float depth = dot(delta, forward) * inversesqrt(direction_length_sq);
    const float guard = 1.9073486328125e-6
        * (1.0 + dot(abs(center_w), vec3(1.0)) + dot(abs(eye), vec3(1.0)) + r_w + near_plane);
    const float nearest_depth = depth - r_w;
    const float near_limit = near_plane + guard;
    if (!ClusterIsFinite(center_w) || !ClusterIsFinite(delta) || !ClusterIsFinite(forward)
        || isnan(r_w) || isinf(r_w) || isnan(e_w) || isinf(e_w)
        || isnan(depth) || isinf(depth) || isnan(guard) || isinf(guard)
        || isnan(nearest_depth) || isinf(nearest_depth) || isnan(near_limit) || isinf(near_limit)
        || !(abs(direction_length_sq - 1.0) <= 1e-4))
    {
        atomicAdd(ClusterDiagRef(CLUSTER_DIAG_ADDRESS).values[2], 1u);
        return true;
    }

    if (!(nearest_depth > near_limit))
        return true;

    const float pixel = ortho ? e_w * px : e_w * px / nearest_depth;
    if (isnan(pixel) || isinf(pixel))
    {
        atomicAdd(ClusterDiagRef(CLUSTER_DIAG_ADDRESS).values[2], 1u);
        return true;
    }

    return pixel > thr;
}

// §4.2e 的逐组 needs_finer（float 版，统一缩放 s）。短路顺序：terminal → 非法球 → 近裁剪 → 像素比较。
bool ClusterGroupNeedsFiner(const ClusterGroupData group, const vec3 eye, const vec3 forward, const float s,
                            const float px, const float near_plane, const float thr,
                            const bool ortho)
{
    if ((group.flags & kClusterGroupFlagTerminal) != 0u)
        return true;

    if (!ClusterGroupBallValid(group))
    {
        atomicAdd(ClusterDiagRef(CLUSTER_DIAG_ADDRESS).values[1], 1u);
        return true;
    }

    return ClusterNeedsFinerFromBall(group.center_radius.xyz * s,
                                     group.center_radius.w * s,
                                     group.error_ext.x * s,
                                     eye, forward, px, near_plane, thr, ortho);
}

// 逐实例 L2W 使用线性 3×3 的 Frobenius 范数上界。
bool ClusterGroupNeedsFinerL2W(const ClusterGroupData group, const mat4 M, const vec3 eye, const vec3 forward,
                               const float px, const float near_plane, const float thr,
                               const bool ortho)
{
    if (!ClusterIsFinite(M[0].xyz) || !ClusterIsFinite(M[1].xyz)
        || !ClusterIsFinite(M[2].xyz) || !ClusterIsFinite(M[3].xyz)
        || M[0].w != 0.0 || M[1].w != 0.0 || M[2].w != 0.0 || M[3].w != 1.0)
    {
        atomicAdd(ClusterDiagRef(CLUSTER_DIAG_ADDRESS).values[2], 1u);
        return true;
    }

    const mat3 A = mat3(M);
    const vec3 largest_per_axis = max(max(abs(A[0]), abs(A[1])), abs(A[2]));
    const float largest = max(max(largest_per_axis.x, largest_per_axis.y), largest_per_axis.z);
    if (!(largest > 0.0))
    {
        atomicAdd(ClusterDiagRef(CLUSTER_DIAG_ADDRESS).values[2], 1u);
        return true;
    }
    const mat3 N = mat3(A[0] / largest, A[1] / largest, A[2] / largest);
    const float s = largest * sqrt(dot(N[0], N[0]) + dot(N[1], N[1]) + dot(N[2], N[2]))
                  * 1.00000095367431640625;
    if (!(abs(determinant(N)) > 1e-7) || !(s > 0.0) || isnan(s) || isinf(s))
    {
        atomicAdd(ClusterDiagRef(CLUSTER_DIAG_ADDRESS).values[2], 1u);
        return true;
    }

    if ((group.flags & kClusterGroupFlagTerminal) != 0u)
        return true;

    if (!ClusterGroupBallValid(group))
    {
        atomicAdd(ClusterDiagRef(CLUSTER_DIAG_ADDRESS).values[1], 1u);
        return true;
    }

    return ClusterNeedsFinerFromBall((M * vec4(group.center_radius.xyz, 1.0)).xyz,
                                     group.center_radius.w * s,
                                     group.error_ext.x * s,
                                     eye, forward, px, near_plane, thr, ortho);
}

#endif // HGL_SHADERLIB_MODULE_CLUSTER_CUT_COMMON_GLSL

#include<hgl/graph/geo/ClusterReferenceCut.h>

#include <algorithm>
#include <cmath>
#include <cfloat>

namespace hgl::graph{

namespace
{
    constexpr uint32_t kNoClusterGroup = 0xFFFFFFFFu;

    /// ClusterGroupRow 与离线 oracle 记录之间的字段差异很大，这里只做只读取值，不复制 DAG。
    inline bool IsTerminalGroup(const ClusterGeometryData &clusters, const uint32_t group)
    {
        if (group >= uint32_t(clusters.groups.GetCount()))
            return false;
        return (clusters.groups[int(group)].flags & ssbo::kClusterGroupFlagTerminal) != 0;
    }

    inline uint32_t ClusterTriangles(const ClusterGeometryData &clusters, const uint32_t cluster_index)
    {
        if (cluster_index >= uint32_t(clusters.descriptors.GetCount()))
            return 0;
        return (clusters.descriptors[int(cluster_index)].packed_counts >> 8) & 0xFFu;
    }

    float GroupError(const ClusterGeometryData &clusters, const uint32_t group)
    {
        if (group >= uint32_t(clusters.groups.GetCount()))
            return 0.0f;
        return clusters.groups[int(group)].error_ext.x;
    }

    inline bool GroupNF(const hgl::ValueArray<uint8_t> &needs_finer, const uint32_t group)
    {
        return group < uint32_t(needs_finer.GetCount()) && needs_finer[int(group)] != 0;
    }

    /// 相机逐组判定的出口类型（§4.2e）。只有 Numeric 参与 CPU/GPU 可比性余量统计：
    /// Terminal / NearForced 两侧都是无条件 `nf=1`，不存在数值分歧。
    enum class ClusterCameraEval : uint8_t { Invalid, Terminal, NearForced, Numeric };

    /// 局部误差球 → 世界量（contract §4.2g）。
    bool ClusterAffineScale(const double *m, double &scale)
    {
        for (int k = 0; k < 16; ++k)
            if (!std::isfinite(m[k]))
                return false;
        if (m[3] != 0.0 || m[7] != 0.0 || m[11] != 0.0 || m[15] != 1.0)
            return false;

        const int indices[] = {0, 1, 2, 4, 5, 6, 8, 9, 10};
        double largest = 0.0;
        for (int i = 0; i < 9; ++i)
            largest = std::fmax(largest, std::fabs(m[indices[i]]));
        if (!(largest > 0.0))
            return false;

        double a[9];
        double sum = 0.0;
        for (int i = 0; i < 9; ++i)
        {
            a[i] = m[indices[i]] / largest;
            sum += a[i] * a[i];
        }
        const double determinant = a[0] * (a[4] * a[8] - a[7] * a[5])
                                 - a[3] * (a[1] * a[8] - a[7] * a[2])
                                 + a[6] * (a[1] * a[5] - a[4] * a[2]);
        scale = largest * std::sqrt(sum) * 1.00000095367431640625;
        return std::fabs(determinant) > 1e-7 && std::isfinite(scale) && scale > 0.0;
    }

    /// 列主序仿射变换的 Frobenius 范数是线性变换的保守尺度上界。
    bool ClusterWorldBall(const ClusterCameraParams &camera,
                          double cx, double cy, double cz,
                          double &wx_out, double &wy_out, double &wz_out, double &scale_out)
    {
        if (camera.l2w == nullptr)
        {
            const double s = camera.scale;
            if (!std::isfinite(s) || s <= 0.0)
                return false;
            wx_out = cx * s;
            wy_out = cy * s;
            wz_out = cz * s;
            scale_out = s;
            return std::isfinite(wx_out) && std::isfinite(wy_out) && std::isfinite(wz_out);
        }

        const double *m = camera.l2w;
        double s = 0.0;
        if (!ClusterAffineScale(m, s))
            return false;

        // 列主序：col0 = m[0..3]，col1 = m[4..7]，col2 = m[8..11]，col3 = m[12..15]
        wx_out = m[0] * cx + m[4] * cy + m[8] * cz + m[12];
        wy_out = m[1] * cx + m[5] * cy + m[9] * cz + m[13];
        wz_out = m[2] * cx + m[6] * cy + m[10] * cz + m[14];
        scale_out = s;
        return std::isfinite(wx_out) && std::isfinite(wy_out) && std::isfinite(wz_out);
    }

    /// 单个 group 的相机判定：nf 与 pixel 一起算出，供 `ComputeClusterNeedsFinerCamera`
    /// 与 `ClusterCameraDecisionMargin` 共用，避免两份公式各自漂移。
    /// 局部→世界的换算走 `ClusterWorldBall`（§4.2g）：`camera.l2w` 非空时逐实例变换，
    /// 否则用统一缩放 `camera.scale`（C3-2 冻结口径）。
    ClusterCameraEval EvalClusterGroupCamera(const ClusterGeometryData &clusters,
                                             const uint32_t g,
                                             const ClusterCameraParams &camera,
                                             const double px,
                                             const double thr,
                                             uint8_t &nf_out,
                                             double &pixel_out)
    {
        nf_out = 0u;
        pixel_out = 0.0;

        const ssbo::ClusterGroupRow &grp = clusters.groups[int(g)];
        if (IsTerminalGroup(clusters, g))
        {
            nf_out = 1u;      // terminal 的 error 是 FLT_MAX 标记，不参与数值比较
            return ClusterCameraEval::Terminal;
        }

        const double err = double(grp.error_ext.x);
        const double radius = double(grp.center_radius.w);
        const double cx = double(grp.center_radius.x);
        const double cy = double(grp.center_radius.y);
        const double cz = double(grp.center_radius.z);

        if (!(std::isfinite(err) && err >= 0.0) ||
            !(std::isfinite(radius) && radius >= 0.0) ||
            !(std::isfinite(cx) && std::isfinite(cy) && std::isfinite(cz)))
            return ClusterCameraEval::Invalid;

        // 世界球心与缩放（与 GPU 的 ClusterGroupNeedsFinerL2W / ClusterGroupNeedsFiner 同源）
        double wx = 0.0, wy = 0.0, wz = 0.0, s = 0.0;
        if (!ClusterWorldBall(camera, cx, cy, cz, wx, wy, wz, s))
            return ClusterCameraEval::Invalid;

        const double r_world = radius * s;
        const double e_world = err * s;
        const double dx = wx - camera.eye[0];
        const double dy = wy - camera.eye[1];
        const double dz = wz - camera.eye[2];
        const double direction_length = std::sqrt(camera.forward[0] * camera.forward[0]
                                                + camera.forward[1] * camera.forward[1]
                                                + camera.forward[2] * camera.forward[2]);
        const double depth = (dx * camera.forward[0] + dy * camera.forward[1]
                            + dz * camera.forward[2]) / direction_length;
        const double guard = 1.9073486328125e-6 * (1.0 + std::fabs(wx) + std::fabs(wy)
            + std::fabs(wz) + std::fabs(camera.eye[0]) + std::fabs(camera.eye[1])
            + std::fabs(camera.eye[2]) + r_world + camera.near_plane);
        const double nearest_depth = depth - r_world;
        const double near_limit = camera.near_plane + guard;
        if (!std::isfinite(r_world) || !std::isfinite(e_world)
            || !std::isfinite(depth) || !std::isfinite(guard)
            || !std::isfinite(nearest_depth) || !std::isfinite(near_limit))
            return ClusterCameraEval::Invalid;

        if (nearest_depth <= near_limit)
        {
            nf_out = 1u;
            return ClusterCameraEval::NearForced;
        }

        pixel_out = camera.ortho
            ? e_world * px
            : e_world * px / nearest_depth;
        if (!std::isfinite(pixel_out))
            return ClusterCameraEval::Invalid;
        nf_out = (pixel_out > thr) ? 1u : 0u;
        return ClusterCameraEval::Numeric;
    }

    /// 覆盖上界（全叶）与下界（全 terminal 组成员）的三角形数，与 nf 无关。
    void ComputeClusterCoverage(const ClusterGeometryData &clusters, const uint32_t cluster_count,
                                ClusterCutStats &stats)
    {
        stats.tri_leaf = 0;
        stats.tri_lowest = 0;
        for (uint32_t c = 0; c < cluster_count; ++c)
        {
            const ssbo::ClusterMetaRow &meta = clusters.metas[int(c)];
            const uint32_t tri = ClusterTriangles(clusters, c);
            if (meta.refined_group == kNoClusterGroup)
                stats.tri_leaf += tri;
            if (IsTerminalGroup(clusters, meta.owner_group))
                stats.tri_lowest += tri;
        }
    }

    void RecordViolation(ClusterCutStats &stats, const char *what, const uint32_t index)
    {
        if (!stats.first_violation.IsEmpty())
            return;
        stats.first_violation = AnsiString(what) + " group " + AnsiString::numberOf(index);
        stats.violation_index = index;
    }

    /// 合法替代审计（contract §6.18/§4.2e）：从完整叶集出发，按深度**由细到粗**，
    /// 对 nf[g]==0 且 M(g) 全活动的组做「移除 M(g)、加入 R(g)」的原子替代；
    /// 最终活动集必须与 flat 选择规则逐 ID 相同。
    void AuditClusterSubstitution(const ClusterGeometryData &clusters,
                                  const ClusterGroupIndex &index,
                                  const hgl::ValueArray<uint8_t> &needs_finer,
                                  const uint32_t cluster_count,
                                  ClusterCutStats &stats)
    {
        ComputeClusterCoverage(clusters, cluster_count, stats);
        stats.valid = false;

        if (uint32_t(needs_finer.GetCount()) < index.group_count)
        {
            RecordViolation(stats, "needs_finer 长度不足", index.group_count);
            return;
        }

        hgl::ValueArray<uint8_t> active;
        active.Resize(int(cluster_count));
        for (uint32_t c = 0; c < cluster_count; ++c)
            active[int(c)] = (clusters.metas[int(c)].refined_group == kNoClusterGroup) ? 1u : 0u;

        for (uint32_t i = 0; i < index.order_fine_first.GetCount(); ++i)
        {
            const uint32_t g = index.order_fine_first[int(i)];
            if (needs_finer[int(g)])
                continue;                       // 该组仍要细化，覆盖由更细的层负责

            bool all_active = true;
            for (uint32_t k = index.ProducerBegin(g); k < index.ProducerEnd(g); ++k)
            {
                if (!active[int(index.producer_clusters[int(k)])]) { all_active = false; break; }
            }
            if (!all_active)
                continue;                       // cut 已经走在比 g 更细的位置

            if (index.ConsumerBegin(g) == index.ConsumerEnd(g))
            {
                // 没有更粗的表示可以接管：替代会留下空洞（链断裂 / 非单调 nf）
                stats.hole_leaves += index.ProducerEnd(g) - index.ProducerBegin(g);
                RecordViolation(stats, "替代后出现空洞", g);
                continue;
            }

            for (uint32_t k = index.ProducerBegin(g); k < index.ProducerEnd(g); ++k)
            {
                const uint32_t c = index.producer_clusters[int(k)];
                if (!active[int(c)]) ++stats.double_removals;
                active[int(c)] = 0;
            }
            for (uint32_t k = index.ConsumerBegin(g); k < index.ConsumerEnd(g); ++k)
            {
                const uint32_t c = index.consumer_clusters[int(k)];
                if (active[int(c)]) ++stats.double_additions;
                active[int(c)] = 1;
            }
        }

        stats.duplicate_leaves = stats.double_removals + stats.double_additions;

        for (uint32_t c = 0; c < cluster_count; ++c)
        {
            const ssbo::ClusterMetaRow &meta = clusters.metas[int(c)];
            const bool expected = GroupNF(needs_finer, meta.owner_group)
                && !GroupNF(needs_finer, meta.refined_group);
            if (bool(active[int(c)]) != expected)
            {
                ++stats.substitute_mismatches;
                RecordViolation(stats, "替代活动集与 flat 规则不一致", meta.owner_group);
            }
        }

        stats.valid = stats.hole_leaves == 0 && stats.duplicate_leaves == 0
            && stats.substitute_mismatches == 0;
    }
}//namespace

bool IsClusterSelectedAtThreshold(const ClusterGeometryData &clusters,
                                  const uint32_t cluster_index, const float threshold)
{
    if (cluster_index >= uint32_t(clusters.metas.GetCount()))
        return false;

    const ssbo::ClusterMetaRow &meta = clusters.metas[int(cluster_index)];

    // 本 cluster 所属的组还在预算外（需要更细的表示）
    if (!(GroupError(clusters, meta.owner_group) > threshold))
        return false;

    // 它所要替代的那个粗层表示在预算内（否则应当继续细化）
    if (meta.refined_group != kNoClusterGroup
        && !(GroupError(clusters, meta.refined_group) <= threshold))
        return false;

    return true;
}

ClusterAbiResult BuildClusterReferenceCut(const ClusterGeometryData &clusters,
                                          const float threshold,
                                          const ssbo::ClusterWorkItem &work_item,
                                          const uint32_t capacity,
                                          ssbo::ClusterSelectedRow *rows,
                                          ClusterCutStats &stats)
{
    ClusterAbiResult result;
    stats = ClusterCutStats{};

    if (clusters.IsEmpty())
    {
        result.error = "几何没有 Cluster DAG";
        return result;
    }

    const uint32_t cluster_count = static_cast<uint32_t>(clusters.metas.GetCount());
    if (cluster_count > work_item.cluster_count)
    {
        result.error = "WorkItem 的 cluster 段小于几何的 cluster 数";
        return result;
    }

    // 第一遍只计数：容量不足时**一行都不写**（全有或全无），避免调用方拿到半张 cut。
    uint32_t count = 0;
    for (uint32_t c = 0; c < cluster_count; ++c)
    {
        if (!IsClusterSelectedAtThreshold(clusters, c, threshold))
            continue;

        if (count >= capacity || !rows)
        {
            stats = ClusterCutStats{};
            result.error = "选中集合超过容量";
            return result;
        }
        ++count;
    }

    // 第二遍落行（按 cluster ID 升序，与 ID 判等口径一致）
    uint32_t written = 0;
    for (uint32_t c = 0; c < cluster_count; ++c)
    {
        if (!IsClusterSelectedAtThreshold(clusters, c, threshold))
            continue;

        const ssbo::MeshletDescriptorRow &desc = clusters.descriptors[int(c)];

        ssbo::ClusterSelectedRow &row = rows[written];
        row.instance_row = work_item.instance_row;
        row.part_row = work_item.part_row;
        row.cluster_index = c;
        // 局部 cluster ID → 池内绝对描述符行（唯一合法映射，C2 单测已钉住）
        row.descriptor_row = work_item.descriptor_first + c;
        ++written;

        stats.selected_triangles += (desc.packed_counts >> 8) & 0xFFu;
        if (clusters.metas[int(c)].refined_group == kNoClusterGroup)
            ++stats.leaf_selected;
        else
            ++stats.coarse_selected;

        const uint32_t depth = clusters.metas[int(c)].depth_flags & 0xFFu;
        if (depth > stats.max_depth)
            stats.max_depth = depth;
    }

    stats.selected_clusters = written;
    result.ok = true;

    // C3-1：统一阈值路径同样填覆盖上下界与合法替代审计（contract §4.2e）。
    // 只写诊断字段，不改动上面已经落好的行集合，因此 C3b-2 的逐 ID 基线不受影响。
    hgl::ValueArray<uint8_t> needs_finer;
    AnsiString nf_error;
    if (ComputeClusterNeedsFinerUniform(clusters, threshold, needs_finer, nf_error))
    {
        ClusterGroupIndex index;
        if (index.Build(clusters))
            AuditClusterSubstitution(clusters, index, needs_finer, cluster_count, stats);
    }
    return result;
}

ClusterAbiResult VerifyClusterReferenceCut(const ClusterGeometryData &clusters,
                                           const float threshold,
                                           const ssbo::ClusterWorkItem &work_item,
                                           const ssbo::ClusterSelectedRow *rows,
                                           const uint32_t count)
{
    ClusterAbiResult result;

    if (count != 0 && !rows)
    {
        result.error = "rows 为空但 count 非 0";
        return result;
    }

    uint32_t previous = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const ssbo::ClusterSelectedRow &row = rows[i];

        if (i != 0 && row.cluster_index <= previous)
        {
            result.error = "选中集合未按 cluster ID 严格升序（或含重复）";
            return result;
        }
        previous = row.cluster_index;

        if (!IsClusterSelectedAtThreshold(clusters, row.cluster_index, threshold))
        {
            result.error = "选中项不满足单条判据";
            return result;
        }

        const ClusterAbiResult mapped = CheckClusterItemMapping(work_item, row);
        if (!mapped.ok)
        {
            result.error = mapped.error;
            return result;
        }
    }

    result.ok = true;
    return result;
}

ClusterCutParityReport CompareClusterCutSets(const ssbo::ClusterSelectedRow *gpu_rows,
                                            const uint32_t gpu_count,
                                            const ssbo::ClusterSelectedRow *reference_rows,
                                            const uint32_t reference_count)
{
    ClusterCutParityReport report;

    if ((gpu_count != 0 && !gpu_rows) || (reference_count != 0 && !reference_rows))
        return report;   // 指针与计数不匹配：equal 保持 false

    // 键 = (instance_row, part_row, cluster_index)，打包成 64+32 位比较键。
    struct Key
    {
        uint32_t instance_row;
        uint32_t part_row;
        uint32_t cluster_index;
        uint32_t descriptor_row;
    };

    auto key_of = [](const ssbo::ClusterSelectedRow &row) -> Key
    {
        return Key{ row.instance_row, row.part_row, row.cluster_index, row.descriptor_row };
    };

    auto less = [](const Key &a, const Key &b)
    {
        if (a.instance_row != b.instance_row) return a.instance_row < b.instance_row;
        if (a.part_row != b.part_row) return a.part_row < b.part_row;
        return a.cluster_index < b.cluster_index;
    };

    hgl::ValueArray<Key> gpu;
    hgl::ValueArray<Key> reference;
    gpu.Resize(int(gpu_count));
    reference.Resize(int(reference_count));
    for (uint32_t i = 0; i < gpu_count; ++i)
        gpu[int(i)] = key_of(gpu_rows[i]);
    for (uint32_t i = 0; i < reference_count; ++i)
        reference[int(i)] = key_of(reference_rows[i]);

    std::sort(gpu.GetData(), gpu.GetData() + gpu_count, less);
    std::sort(reference.GetData(), reference.GetData() + reference_count, less);

    uint32_t gi = 0;
    uint32_t ri = 0;
    while (gi < gpu_count || ri < reference_count)
    {
        const bool take_ref = (gi >= gpu_count)
            || (ri < reference_count && less(reference[int(ri)], gpu[int(gi)]));
        const bool take_gpu = (ri >= reference_count)
            || (gi < gpu_count && less(gpu[int(gi)], reference[int(ri)]));

        if (take_ref)
        {
            ++report.missing;
            ++ri;
            continue;
        }
        if (take_gpu)
        {
            ++report.extra;
            ++gi;
            continue;
        }

        // 同一个 (instance_row, part_row, cluster_index)：再比描述符行
        const Key &g = gpu[int(gi)];
        const Key &r = reference[int(ri)];
        if (g.descriptor_row != r.descriptor_row)
            ++report.descriptor_mismatch;
        ++gi;
        ++ri;
    }

    report.equal = report.missing == 0 && report.extra == 0
        && report.descriptor_mismatch == 0;
    return report;
}

// ─────────────────────────────────────────────────────────────────────────────
// C3-1：相机驱动的逐组判定 + 单调闭包 + 合法替代审计（contract §4.2e）
// ─────────────────────────────────────────────────────────────────────────────

bool ClusterCameraParams::IsValid() const
{
    if (!(std::isfinite(eye[0]) && std::isfinite(eye[1]) && std::isfinite(eye[2])))
        return false;
    if (!(std::isfinite(forward[0]) && std::isfinite(forward[1]) && std::isfinite(forward[2])))
        return false;
    const double forward_length_sq = forward[0] * forward[0] + forward[1] * forward[1]
                                   + forward[2] * forward[2];
    if (!std::isfinite(forward_length_sq) || std::fabs(forward_length_sq - 1.0) > 1e-4)
        return false;
    if (!std::isfinite(scale) || scale <= 0.0)
        return false;
    if (!std::isfinite(proj11) || proj11 == 0.0)
        return false;
    if (!std::isfinite(viewport_height) || viewport_height <= 0.0)
        return false;
    if (!std::isfinite(near_plane) || near_plane <= 0.0)
        return false;
    if (!std::isfinite(double(pixel_threshold)) || pixel_threshold < 0.0f)
        return false;
    if (l2w != nullptr)
    {
        double bound = 0.0;
        if (!ClusterAffineScale(l2w, bound))
            return false;
    }
    return true;
}

double ClusterCameraParams::PixelScale() const
{
    if (!IsValid())
        return 0.0;
    return std::fabs(proj11) * viewport_height * 0.5;
}

uint32_t EncodeViewErrorScale(const double pixel_scale, bool *overflowed)
{
    const double scaled = std::isfinite(pixel_scale) ? pixel_scale * 65536.0 : 0.0;
    if (scaled <= 0.0)
    {
        if (overflowed) *overflowed = scaled < 0.0;
        return 0u;
    }
    if (scaled >= 4294967295.0)     // 饱和到 u32 上限，调用方须记录（§4.2e）
    {
        if (overflowed) *overflowed = true;
        return 0xFFFFFFFFu;
    }
    if (overflowed) *overflowed = false;
    return uint32_t(scaled + 0.5);
}

double DecodeViewErrorScale(const uint32_t encoded)
{
    return double(encoded) / 65536.0;
}

bool ClusterGroupIndex::Build(const ClusterGeometryData &clusters)
{
    Clear();

    group_count = uint32_t(clusters.groups.GetCount());
    const uint32_t cluster_count = uint32_t(clusters.metas.GetCount());
    if (group_count == 0 || cluster_count == 0)
        return false;

    // 深度分桶计数排序（DAG 深度上限即 8 bit，无需通用排序）
    hgl::ValueArray<uint32_t> bucket;
    bucket.Resize(int(group_count));
    for (uint32_t g = 0; g < group_count; ++g)
    {
        const int32_t d = clusters.groups[int(g)].depth;
        bucket[int(g)] = d < 0 ? 0u : uint32_t(d);
    }

    uint32_t max_depth = 0;
    for (uint32_t g = 0; g < group_count; ++g)
        if (bucket[int(g)] > max_depth) max_depth = bucket[int(g)];

    hgl::ValueArray<uint32_t> hist;
    hist.Resize(int(max_depth) + 2);
    for (uint32_t i = 0; i < hist.GetCount(); ++i) hist[int(i)] = 0;
    for (uint32_t g = 0; g < group_count; ++g) ++hist[int(bucket[int(g)])];
    for (uint32_t d = 1; d <= max_depth; ++d)
        hist[int(d)] += hist[int(d - 1)];

    order_fine_first.Resize(int(group_count));
    hgl::ValueArray<uint32_t> cursor;
    cursor.Resize(int(max_depth) + 2);
    for (uint32_t d = 0; d <= max_depth; ++d) cursor[int(d)] = hist[int(d)];
    for (uint32_t g = group_count; g > 0; --g)   // 逆序填充以保持组内稳定（细→粗）
    {
        const uint32_t gg = g - 1;
        const uint32_t depth = bucket[int(gg)];
        order_fine_first[int(--cursor[int(depth)])] = gg;
    }

    producer_offsets.Resize(int(group_count) + 1);
    consumer_offsets.Resize(int(group_count) + 1);
    for (uint32_t g = 0; g <= group_count; ++g)
    {
        producer_offsets[int(g)] = 0;
        consumer_offsets[int(g)] = 0;
    }

    for (uint32_t c = 0; c < cluster_count; ++c)
    {
        const ssbo::ClusterMetaRow &meta = clusters.metas[int(c)];
        if (meta.owner_group < group_count) ++producer_offsets[int(meta.owner_group) + 1];
        if (meta.refined_group < group_count) ++consumer_offsets[int(meta.refined_group) + 1];
    }
    for (uint32_t g = 0; g < group_count; ++g)
    {
        producer_offsets[int(g) + 1] += producer_offsets[int(g)];
        consumer_offsets[int(g) + 1] += consumer_offsets[int(g)];
    }

    producer_clusters.Resize(int(producer_offsets[int(group_count)]));
    consumer_clusters.Resize(int(consumer_offsets[int(group_count)]));
    hgl::ValueArray<uint32_t> pcur, ccur;
    pcur.Resize(int(group_count));
    ccur.Resize(int(group_count));
    for (uint32_t g = 0; g < group_count; ++g)
    {
        pcur[int(g)] = producer_offsets[int(g)];
        ccur[int(g)] = consumer_offsets[int(g)];
    }
    for (uint32_t c = 0; c < cluster_count; ++c)
    {
        const ssbo::ClusterMetaRow &meta = clusters.metas[int(c)];
        if (meta.owner_group < group_count) producer_clusters[int(pcur[int(meta.owner_group)]++)] = c;
        if (meta.refined_group < group_count) consumer_clusters[int(ccur[int(meta.refined_group)]++)] = c;
    }
    return true;
}

void ClusterGroupIndex::Clear()
{
    producer_offsets.Clear();
    producer_clusters.Clear();
    consumer_offsets.Clear();
    consumer_clusters.Clear();
    order_fine_first.Clear();
    group_count = 0;
}

bool ComputeClusterNeedsFinerUniform(const ClusterGeometryData &clusters,
                                     const float threshold,
                                     hgl::ValueArray<uint8_t> &needs_finer,
                                     AnsiString &error)
{
    error.Clear();

    if (!std::isfinite(double(threshold)) || threshold >= FLT_MAX)
    {
        error = "runtime cut: 统一阈值必须有限且 < FLT_MAX";
        return false;
    }

    const uint32_t group_count = uint32_t(clusters.groups.GetCount());
    if (group_count == 0)
    {
        error = "runtime cut: 几何没有 Cluster group";
        return false;
    }

    needs_finer.Resize(int(group_count));
    for (uint32_t g = 0; g < group_count; ++g)
    {
        // terminal 组恒需细化（其成员是全叶表示）；error == FLT_MAX 只是它的标记值
        needs_finer[int(g)] = (IsTerminalGroup(clusters, g) || GroupError(clusters, g) > threshold)
            ? 1u : 0u;
    }
    return true;
}

bool ComputeClusterNeedsFinerCamera(const ClusterGeometryData &clusters,
                                    const ClusterCameraParams &camera,
                                    hgl::ValueArray<uint8_t> &needs_finer,
                                    AnsiString &error)
{
    error.Clear();

    if (!camera.IsValid())
    {
        error = "runtime cut: 相机参数无效";
        return false;
    }

    const uint32_t group_count = uint32_t(clusters.groups.GetCount());
    if (group_count == 0)
    {
        error = "runtime cut: 几何没有 Cluster group";
        return false;
    }

    const double px = camera.PixelScale();
    const double thr = double(camera.pixel_threshold);

    needs_finer.Resize(int(group_count));
    for (uint32_t g = 0; g < group_count; ++g)
    {
        uint8_t nf = 0u;
        double pixel = 0.0;
        const ClusterCameraEval eval = EvalClusterGroupCamera(clusters, g, camera, px, thr, nf, pixel);
        if (eval == ClusterCameraEval::Invalid)
        {
            needs_finer.Clear();
            error = "runtime cut: group " + AnsiString::numberOf(g) + " 误差球字段非有限或为负";
            return false;
        }
        needs_finer[int(g)] = nf;
    }
    return true;
}

double ClusterCameraDecisionMargin(const ClusterGeometryData &clusters,
                                   const ClusterCameraParams &camera,
                                   uint32_t *group_out)
{
    if (group_out)
        *group_out = kNoClusterGroup;

    // 与 NF 同样的前置条件：参数或数据非法时没有「可比性」可言，返回 -1 让调用方拒绝用例
    if (!camera.IsValid())
        return -1.0;

    const uint32_t group_count = uint32_t(clusters.groups.GetCount());
    if (group_count == 0)
        return -1.0;

    const double px = camera.PixelScale();
    const double thr = double(camera.pixel_threshold);

    double margin = 1.0;   // 一个由数值决定的组都没有 ⇒ 两侧必然同判，余量视作无穷
    bool any = false;

    for (uint32_t g = 0; g < group_count; ++g)
    {
        uint8_t nf = 0u;
        double pixel = 0.0;
        const ClusterCameraEval eval = EvalClusterGroupCamera(clusters, g, camera, px, thr, nf, pixel);
        if (eval == ClusterCameraEval::Invalid)
            return -1.0;
        if (eval != ClusterCameraEval::Numeric)
            continue;

        const double denom = (std::max)(std::fabs(pixel), (std::max)(std::fabs(thr), 1.0));
        const double m = std::fabs(pixel - thr) / denom;
        if (!any || m < margin)
        {
            margin = m;
            if (group_out)
                *group_out = g;
        }
        any = true;
    }

    return margin;
}

bool CollectClusterCameraPixelErrors(const ClusterGeometryData &clusters,
                                     const ClusterCameraParams &camera,
                                     hgl::ValueArray<double> &pixel_sorted,
                                     AnsiString &error)
{
    pixel_sorted.Clear();

    if (!camera.IsValid())
    {
        error = "像素误差统计: 相机参数无效";
        return false;
    }

    const uint32_t group_count = uint32_t(clusters.groups.GetCount());
    const double px = camera.PixelScale();
    const double thr = double(camera.pixel_threshold);   // 本函数不判定，仅占位

    for (uint32_t g = 0; g < group_count; ++g)
    {
        uint8_t nf = 0u;
        double pixel = 0.0;
        const ClusterCameraEval eval = EvalClusterGroupCamera(clusters, g, camera, px, thr, nf, pixel);
        if (eval == ClusterCameraEval::Invalid)
        {
            pixel_sorted.Clear();
            error = "像素误差统计: group " + AnsiString::numberOf(g) + " 误差球字段非有限或为负";
            return false;
        }
        if (eval == ClusterCameraEval::Numeric)
            pixel_sorted.Add(pixel);
    }

    if (pixel_sorted.GetCount() > 1)
    {
        double *first = pixel_sorted.GetData();
        std::sort(first, first + pixel_sorted.GetCount());
    }
    return true;
}

uint32_t MonotoneClusterClosure(const ClusterGeometryData &clusters,
                                const ClusterGroupIndex &index,
                                hgl::ValueArray<uint8_t> &needs_finer)
{
    if (uint32_t(needs_finer.GetCount()) < index.group_count)
        return 0;

    // 工作表法求最小不动点：算子单调（只把 0 变 1）且有限步 ⇒ 结果与取出顺序无关，
    // 因此与 GPU 的「按 depth 逐层扫描」实现必然逐位一致。
    hgl::ValueArray<uint32_t> stack;
    stack.Resize(int(index.group_count));
    uint32_t top = 0;
    for (uint32_t g = 0; g < index.group_count; ++g)
    {
        if (needs_finer[int(g)]) stack[int(top++)] = g;
    }

    uint32_t flips = 0;
    while (top > 0)
    {
        const uint32_t g = stack[int(--top)];
        for (uint32_t k = index.ConsumerBegin(g); k < index.ConsumerEnd(g); ++k)
        {
            const uint32_t owner = clusters.metas[int(index.consumer_clusters[int(k)])].owner_group;
            if (owner >= index.group_count || needs_finer[int(owner)])
                continue;
            needs_finer[int(owner)] = 1u;
            ++flips;
            stack[int(top++)] = owner;
        }
    }
    return flips;
}

ClusterAbiResult BuildClusterCameraCut(const ClusterGeometryData &clusters,
                                       const ClusterCameraParams &camera,
                                       const ssbo::ClusterWorkItem &work_item,
                                       const uint32_t capacity,
                                       ssbo::ClusterSelectedRow *rows,
                                       ClusterCutStats &stats)
{
    ClusterAbiResult result;
    stats = ClusterCutStats{};

    if (clusters.IsEmpty())
    {
        result.error = "几何没有 Cluster DAG";
        return result;
    }

    const uint32_t cluster_count = static_cast<uint32_t>(clusters.metas.GetCount());
    if (cluster_count > work_item.cluster_count)
    {
        result.error = "WorkItem 的 cluster 段小于几何的 cluster 数";
        return result;
    }

    AnsiString error;
    hgl::ValueArray<uint8_t> needs_finer;
    if (!ComputeClusterNeedsFinerCamera(clusters, camera, needs_finer, error))
    {
        result.error = "相机逐组判定失败";
        stats.first_violation = error;
        return result;
    }

    ClusterGroupIndex index;
    if (!index.Build(clusters))
    {
        result.error = "Cluster group 索引构建失败";
        return result;
    }

    // 相机 NF 不保证单调（§6.22）：必须先闭包，否则链上同时出现空洞与重复覆盖
    stats.closure_flips = MonotoneClusterClosure(clusters, index, needs_finer);

    // 第一遍只计数：容量不足时一行都不写（全有或全无）
    uint32_t count = 0;
    for (uint32_t c = 0; c < cluster_count; ++c)
    {
        const ssbo::ClusterMetaRow &meta = clusters.metas[int(c)];
        if (!GroupNF(needs_finer, meta.owner_group) || GroupNF(needs_finer, meta.refined_group))
            continue;

        if (count >= capacity || !rows)
        {
            stats = ClusterCutStats{};
            result.error = "选中集合超过容量";
            return result;
        }
        ++count;
    }

    // 第二遍落行（按 cluster ID 升序）
    uint32_t written = 0;
    for (uint32_t c = 0; c < cluster_count; ++c)
    {
        const ssbo::ClusterMetaRow &meta = clusters.metas[int(c)];
        if (!GroupNF(needs_finer, meta.owner_group) || GroupNF(needs_finer, meta.refined_group))
            continue;

        ssbo::ClusterSelectedRow &row = rows[written];
        row.instance_row = work_item.instance_row;
        row.part_row = work_item.part_row;
        row.cluster_index = c;
        row.descriptor_row = work_item.descriptor_first + c;
        ++written;

        stats.selected_triangles += ClusterTriangles(clusters, c);
        if (meta.refined_group == kNoClusterGroup)
            ++stats.leaf_selected;
        else
            ++stats.coarse_selected;

        const uint32_t depth = meta.depth_flags & 0xFFu;
        if (depth > stats.max_depth) stats.max_depth = depth;
    }

    stats.selected_clusters = written;
    AuditClusterSubstitution(clusters, index, needs_finer, cluster_count, stats);
    result.ok = true;
    return result;
}

}//namespace hgl::graph

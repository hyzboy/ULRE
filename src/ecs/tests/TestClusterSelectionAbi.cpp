// C2：ClusterWorkItem / Selected / Visible 的冻结 ABI 单测。
//
// 钉住四类东西：
//   1. 布局（sizeof / alignof / 关键字段偏移 + Selected 与 Visible 前四字段同构）；
//   2. WorkItem 构造的硬拒（无 DAG、未知 flags 位、三个池区间越界）；
//   3. Selected/Visible 行的唯一合法映射 descriptor_row == descriptor_first + cluster_index；
//   4. 追加/溢出/收敛语义（满即置 overflow 且不部分写；溢出批次不得进 Ready）。

#include <hgl/graph/geo/ClusterSelectionBuilder.h>
#include <hgl/ecs/support/cull/ClusterWorkItemGen.h>

#include <hgl/log/Log.h>

#include <cstddef>

namespace
{
    using namespace hgl::graph;

    int g_failed = 0;
    int g_checks = 0;

    void Check(const bool cond, const char *what)
    {
        ++g_checks;
        if (!cond)
        {
            ++g_failed;
            GLogError("[TestClusterSelectionAbi] %s", what);
        }
    }

    /// 2 个 cluster、2 个 group 的最小 DAG（只有计数被用到这里）。
    ClusterGeometryData MakeClusters()
    {
        ClusterGeometryData clusters;
        clusters.metas.Resize(2);
        clusters.bounds.Resize(2);
        clusters.descriptors.Resize(2);
        clusters.groups.Resize(2);
        clusters.members.Resize(2);
        clusters.leaf_ids.Resize(2);
        return clusters;
    }

    ClusterWorkItemRequest MakeRequest()
    {
        ClusterWorkItemRequest req;
        req.instance_row = 7;
        req.part_row = 3;
        req.geometry_id = 42;
        req.material_variant = 1;
        req.entity_index = 99;
        req.view_error_scale = 65536;
        req.flags = ssbo::kClusterWorkItemFlagHasLod;
        return req;
    }

    ClusterGeometryPoolRows MakeRows()
    {
        ClusterGeometryPoolRows rows;
        rows.cluster_meta_base = 10;
        rows.cluster_descriptor_base = 20;
        rows.cluster_group_base = 5;
        return rows;
    }

    ClusterPoolRanges MakePools()
    {
        ClusterPoolRanges pools;
        pools.meta_capacity = 12;
        pools.descriptor_capacity = 22;
        pools.group_capacity = 8;
        return pools;
    }
}//namespace

int main()
{
    // ── 1. 布局 ──
    Check(sizeof(ssbo::ClusterWorkItem) == 48, "ClusterWorkItem 必须 48B");
    Check(offsetof(ssbo::ClusterWorkItem, descriptor_first) == 44, "descriptor_first 必须在 44");
    Check(sizeof(ssbo::ClusterSelectedRow) == 16, "ClusterSelectedRow 必须 16B");
    Check(sizeof(ssbo::ClusterVisibleRow) == 16, "ClusterVisibleRow 必须 16B");
    Check(offsetof(ssbo::ClusterVisibleRow, descriptor_row)
              == offsetof(ssbo::ClusterSelectedRow, descriptor_row),
          "Selected/Visible 的 descriptor_row 偏移必须一致");
    Check(sizeof(ssbo::ClusterSelectionHeader) == 32, "ClusterSelectionHeader 必须 32B");

    // ── 1b. C3-W5：geometry 基址行（**第二个一号双表**，行号 = geometry_id）──
    // 它是工作项生成内核唯一的基址来源：字段顺序 = 池偏移语义，改动即 ABI 破坏。
    Check(sizeof(ssbo::ClusterGeometryBaseRow) == 48, "ClusterGeometryBaseRow 必须 48B");
    Check(alignof(ssbo::ClusterGeometryBaseRow) == 16, "ClusterGeometryBaseRow 必须 16B 对齐");
    Check(offsetof(ssbo::ClusterGeometryBaseRow, cluster_first) == 0
              && offsetof(ssbo::ClusterGeometryBaseRow, cluster_count) == 4,
          "cluster_first/count 必须在 0/4");
    Check(offsetof(ssbo::ClusterGeometryBaseRow, group_first) == 8
              && offsetof(ssbo::ClusterGeometryBaseRow, group_count) == 12,
          "group_first/count 必须在 8/12");
    Check(offsetof(ssbo::ClusterGeometryBaseRow, descriptor_first) == 16
              && offsetof(ssbo::ClusterGeometryBaseRow, bounds_first) == 20,
          "descriptor_first/bounds_first 必须在 16/20");
    Check(offsetof(ssbo::ClusterGeometryBaseRow, member_first) == 24
              && offsetof(ssbo::ClusterGeometryBaseRow, leaf_first) == 32,
          "member_first/leaf_first 必须在 24/32");
    Check(offsetof(ssbo::ClusterGeometryBaseRow, flags) == 40
              && offsetof(ssbo::ClusterGeometryBaseRow, reserved) == 44,
          "flags/reserved 必须在 40/44");
    Check(ssbo::kClusterGeometryBaseFlagHasDag == 1u, "HasDag 位必须是 bit0");

    // ── 2. WorkItem 构造 ──
    ssbo::ClusterWorkItem wi;
    {
        const ClusterAbiResult r = BuildClusterWorkItem(MakeClusters(), MakeRows(), MakePools(),
                                                       MakeRequest(), wi);
        Check(r.ok, "正例应通过");
        Check(r.error == nullptr, "正例不应带错误串");
        Check(wi.instance_row == 7 && wi.part_row == 3, "实例/部件身份应透传");
        Check(wi.cluster_first == 10 && wi.cluster_count == 2, "cluster 段应指向 pool 基址");
        Check(wi.descriptor_first == 20, "descriptor_first 应透传池基址");
        Check(wi.group_first == 5 && wi.group_count == 2, "group 段应指向 pool 基址");
        Check(wi.view_error_scale == 65536, "view_error_scale 应透传");
    }

    {
        ClusterGeometryData empty;
        const ClusterAbiResult r = BuildClusterWorkItem(empty, MakeRows(), MakePools(),
                                                       MakeRequest(), wi);
        Check(!r.ok, "无 DAG 必须拒绝");
    }

    {
        ClusterWorkItemRequest req = MakeRequest();
        req.flags = 0x80000000u;
        const ClusterAbiResult r = BuildClusterWorkItem(MakeClusters(), MakeRows(), MakePools(),
                                                       req, wi);
        Check(!r.ok, "未知 flags 位必须拒绝");
    }

    {
        // meta 容量 11 < 基址 10 + 2 ⇒ 越界
        ClusterPoolRanges pools = MakePools();
        pools.meta_capacity = 11;
        const ClusterAbiResult r = BuildClusterWorkItem(MakeClusters(), MakeRows(), pools,
                                                       MakeRequest(), wi);
        Check(!r.ok, "meta 区间越界必须拒绝");
    }

    {
        ClusterPoolRanges pools = MakePools();
        pools.descriptor_capacity = 21;
        const ClusterAbiResult r = BuildClusterWorkItem(MakeClusters(), MakeRows(), pools,
                                                       MakeRequest(), wi);
        Check(!r.ok, "descriptor 区间越界必须拒绝");
    }

    {
        ClusterPoolRanges pools = MakePools();
        pools.group_capacity = 6;
        const ClusterAbiResult r = BuildClusterWorkItem(MakeClusters(), MakeRows(), pools,
                                                       MakeRequest(), wi);
        Check(!r.ok, "group 区间越界必须拒绝");
    }

    // ── 3. Selected/Visible 映射 ──
    // wi: descriptor_first = 20, cluster_count = 2 ⇒ cluster_index 0/1 ⇒ descriptor_row 20/21
    {
        ssbo::ClusterSelectedRow row;
        row.instance_row = 7;
        row.part_row = 3;
        row.cluster_index = 1;
        row.descriptor_row = 21;
        Check(CheckClusterItemMapping(wi, row).ok, "合法映射应通过");

        row.descriptor_row = 22;
        Check(!CheckClusterItemMapping(wi, row).ok, "descriptor_row 偏移错必须拒绝");

        row.descriptor_row = 21;
        row.cluster_index = 2;
        Check(!CheckClusterItemMapping(wi, row).ok, "cluster_index 超出 cluster_count 必须拒绝");

        row.cluster_index = 1;
        row.instance_row = 8;
        Check(!CheckClusterItemMapping(wi, row).ok, "实例不一致必须拒绝");
    }

    {
        ssbo::ClusterVisibleRow row;
        row.instance_row = 7;
        row.part_row = 3;
        row.cluster_index = 0;
        row.descriptor_row = 20;
        ClusterAbiResult r;
        Check(CheckClusterItemMapping(wi, row, r), "Visible 合法映射应通过");

        row.descriptor_row = 19;
        Check(!CheckClusterItemMapping(wi, row, r), "Visible descriptor_row 错必须拒绝");
    }

    // ── 4. 追加 / 溢出 / 收敛 ──
    {
        ssbo::ClusterSelectionHeader header;
        ssbo::ClusterSelectedRow rows[2]{};

        ssbo::ClusterSelectedRow r0;
        r0.instance_row = 7; r0.part_row = 3; r0.cluster_index = 0; r0.descriptor_row = 20;
        ssbo::ClusterSelectedRow r1 = r0;
        r1.cluster_index = 1; r1.descriptor_row = 21;

        Check(AppendClusterSelected(header, rows, 2, r0), "第 1 行应追加成功");
        Check(AppendClusterSelected(header, rows, 2, r1), "第 2 行应追加成功");
        Check(header.selected_count == 2, "计数应为 2");
        Check(rows[1].descriptor_row == 21, "行内容应按序落位");

        // 第 3 行：满 ⇒ 置 overflow 且不写
        ssbo::ClusterSelectedRow r2 = r1;
        r2.cluster_index = 1; r2.descriptor_row = 21;
        const ssbo::ClusterSelectedRow before = rows[1];
        Check(!AppendClusterSelected(header, rows, 2, r2), "满表追加必须失败");
        Check((header.overflow_flags & ssbo::kClusterOverflowSelected) != 0, "必须置 Selected 溢出位");
        Check(header.selected_count == 2, "溢出不得增加计数");
        Check(rows[1].descriptor_row == before.descriptor_row, "溢出不得部分写");
    }

    {
        ssbo::ClusterSelectionHeader header;
        ssbo::ClusterVisibleRow rows[1]{};
        ssbo::ClusterVisibleRow r0;
        r0.instance_row = 7; r0.part_row = 3; r0.cluster_index = 0; r0.descriptor_row = 20;
        Check(AppendClusterVisible(header, rows, 1, r0), "第 1 行应追加成功");
        Check(!AppendClusterVisible(header, rows, 1, r0), "满表追加必须失败");
        Check((header.overflow_flags & ssbo::kClusterOverflowVisible) != 0, "必须置 Visible 溢出位");
    }

    {
        // 无溢出 ⇒ Ready
        ssbo::ClusterSelectionHeader header;
        header.selected_count = 3;
        header.visible_count = 2;
        header.work_item_count = 1;
        Check(FinalizeClusterSelectionHeader(header, 4, 4, 1), "无溢出应可提交");
        Check(header.stage == ssbo::kClusterStageReady, "应推进到 Ready");
        Check(header.overflow_flags == 0, "不应有溢出位");
    }

    {
        // 已有溢出 ⇒ 不得 Ready
        ssbo::ClusterSelectionHeader header;
        header.selected_count = 3;
        header.visible_count = 2;
        header.overflow_flags = ssbo::kClusterOverflowWorkItem;
        Check(!FinalizeClusterSelectionHeader(header, 4, 4, 4), "溢出批次不得提交");
        Check(header.stage != ssbo::kClusterStageReady, "溢出批次不得进入 Ready");
    }

    {
        // 可见集不得多于选中集
        ssbo::ClusterSelectionHeader header;
        header.selected_count = 2;
        header.visible_count = 3;
        Check(!FinalizeClusterSelectionHeader(header, 8, 8, 8), "visible > selected 必须拒绝");
        Check((header.overflow_flags & ssbo::kClusterOverflowVisible) != 0, "应置 Visible 溢出位");
    }

    //── C3-W6（contract §4.2h）：容量界与帧槽口径 ─────────────────────────────
    {
        using hgl::ecs::ClusterWorkItemGen;

        Check(ClusterWorkItemGen::kEmittedWordsPerRow == 12,
              "发射表一行的字数必须与 ClusterWorkItem 的 48B 一致");
        Check(ClusterWorkItemGen::kStreamSlots == HGL_FRAME_SLOT_TOTAL,
              "生成流的常驻槽数必须与在飞帧上限一致");

        uint64_t v = 1;
        Check(ClusterWorkItemGen::WorstCaseSelectedCapacity(0, 1024, v) && v == 0,
              "容量 0 ⇒ 选中表 0 行");
        Check(ClusterWorkItemGen::WorstCaseSelectedCapacity(4, 0, v) && v == 0,
              "单行 cluster_count 0 ⇒ 选中表 0 行");
        Check(ClusterWorkItemGen::WorstCaseSelectedCapacity(4, 1024, v) && v == 4096,
              "选中表上界 = 容量 × max(cluster_count)");
        Check(ClusterWorkItemGen::WorstCaseSelectedCapacity(0x7FFFFFFFu, 2u, v) &&
              v == 0xFFFFFFFEull, "u32 上界的精确通过");
        Check(!ClusterWorkItemGen::WorstCaseSelectedCapacity(0x80000000u, 2u, v),
              "超出 u32 行号空间必须返回 false");
        Check(!ClusterWorkItemGen::WorstCaseSelectedCapacity(0xFFFFFFFFu, 2u, v),
              "刚过 u32 上界必须返回 false");
        Check(!ClusterWorkItemGen::WorstCaseSelectedCapacity(0xFFFFFFFFu, 0xFFFFFFFFu, v),
              "极大乘积必须返回 false（不得截断成小值）");

        Check(ClusterWorkItemGen::WorstCaseNfWords(8, 64, v) && v == 512,
              "NF 表上界 = 容量 × max_group_count");
        Check(!ClusterWorkItemGen::WorstCaseNfWords(0x40000000u, 64u, v),
              "NF 字数超出 u32 必须返回 false");
        Check(ClusterWorkItemGen::WorstCaseNfWords(0x04000000u, 63u, v) && v == 0xFC000000ull,
              "NF 字数的边界通过");

        // 容量口径必须是**上界**：链式派发按容量而非发射数，少算一行就会静默截断
        uint64_t sel = 0, nf = 0;
        ClusterWorkItemGen::WorstCaseSelectedCapacity(64, 4096, sel);
        ClusterWorkItemGen::WorstCaseNfWords(64, 256, nf);
        Check(sel >= 64 && nf >= 64, "容量非 0 时上界不得为 0");
    }

    if (g_failed != 0)
    {
        GLogError("[TestClusterSelectionAbi] %d/%d 项检查失败", g_failed, g_checks);
        return 1;
    }

    GLogInfo("[TestClusterSelectionAbi] %d 项断言，失败 0", g_checks);
    return 0;
}

// C2：ClusterWorkItem / Selected / Visible 的冻结 ABI 单测。
//
// 钉住四类东西：
//   1. 布局（sizeof / alignof / 关键字段偏移 + Selected 与 Visible 前四字段同构）；
//   2. WorkItem 构造的硬拒（无 DAG、未知 flags 位、三个池区间越界）；
//   3. Selected/Visible 行的唯一合法映射 descriptor_row == descriptor_first + cluster_index；
//   4. 追加/溢出/收敛语义（满即置 overflow 且不部分写；溢出批次不得进 Ready）。

#include <hgl/scene/geo/ClusterSelectionBuilder.h>
#include <hgl/ecs/support/cull/ClusterWorkItemGen.h>
#include <hgl/ecs/support/cull/ClusterSelectionSlot.h>

#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;



namespace
{
    using namespace hgl::scene;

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

    // ── S5-A：接线前提的源码契约工具（源码匹配串必须纯 ASCII） ──
    bool ReadSource(const hgl::OSString &path, hgl::AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream opener(path);
        if (!opener || opener->GetSize() <= 0)
            return false;

        char chunk[4096];
        char filtered[4096];
        int64_t got;
        while ((got = static_cast<int64_t>(opener->Read(chunk, static_cast<int64_t>(sizeof(chunk))))) > 0)
        {
            int f = 0;
            for (int64_t i = 0; i < got; ++i)
            {
                if (chunk[i] != '\r')
                    filtered[f++] = chunk[i];
            }
            if (f > 0)
                out_text.Strcat(filtered, f);
        }

        return true;
    }

    bool ContainsToken(const hgl::AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    bool SegmentContains(const hgl::AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const hgl::AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    bool OrderedAfter(const hgl::AnsiString &src, const char *anchor,
                      const char *first, const char *second)
    {
        const char *base = strstr(src.c_str(), anchor);
        if (!base)
            return false;

        const char *p1 = strstr(base, first);
        if (!p1)
            return false;

        const char *p2 = strstr(base, second);
        if (!p2)
            return false;

        return p1 < p2;
    }

    /**
     * S5-A：生产选择流的**接线前提**。
     *
     * 审计结论（本测试把它固定下来）：
     * 1. 调度器已支持 compute pass，且 compute 在 `BeginRendering` **之前**录制并
     *    直接返回 —— 所以选择核不需要改 dynamic rendering 边界，也不需要自建 queue；
     * 2. 既有 GPU cull 就是走 `AddComputePass` 接线的，选择流必须复用同一条路；
     * 3. 唯一的合法录制入口是 `WorldRenderRunner` 的调度序列（ResetFrame → 注册
     *    pass → Execute），选择槽不得自行 submit/reset 外部命令缓冲。
     */
    void TestSelectionPassWiringContract()
    {
        using hgl::AnsiString;
        using hgl::OSString;

        AnsiString sched_hdr, sched_src, cull_src, runner_src, slot_src;

        if (!ReadSource(OS_TEXT("inc/hgl/ecs/support/render/FramePassScheduler.h"), sched_hdr)
            || !ReadSource(OS_TEXT("src/ecs/support/render/FramePassScheduler.cpp"), sched_src)
            || !ReadSource(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp"), cull_src)
            || !ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderRunner.cpp"), runner_src)
            || !ReadSource(OS_TEXT("src/ecs/support/cull/ClusterSelectionSlot.cpp"), slot_src))
        {
            Check(false, "S5-A 相关源文件必须可读（从仓库根运行本测试）");
            return;
        }

        // ① 调度器提供 compute 通道
        Check(ContainsToken(sched_hdr, "bool AddComputePass(const char *name,"),
              "FramePassScheduler 必须提供 AddComputePass（选择核的唯一合法注册通道）");

        // ② compute 在 BeginRendering 之前录制并返回（不需要 rendering scope）
        Check(OrderedAfter(sched_src, "bool FramePassScheduler::ExecutePass(",
                           "if(pass.type==PassType::Compute)",
                           "cmd->BeginRendering(pass.render_target,&options)"),
              "compute pass 必须先于 BeginRendering 分支处理");
        Check(SegmentContains(sched_src, "if(pass.type==PassType::Compute)",
                              "graphics before_rendering",
                              "return record_ok;"),
              "compute 分支必须自行返回（不进入 graphics 的 BeginRendering/EndRendering）");

        // ③ 既有 cull 已走 AddComputePass；选择流必须复用同一路径
        Check(SegmentContains(cull_src, "bool GPUCullSystem::AddScheduledCull(",
                              "bool GPUCullSystem::SetupScheduledCull(",
                              "return scheduler.AddComputePass(pass_name,"),
              "GPU cull 已经用 AddComputePass 接线（选择流复用同一模式，不自建 queue）");

        // ④ 唯一录制入口：runner 注册 + Execute，选择槽不得自己提交/重置
        Check(OrderedAfter(runner_src, "bool WorldRenderRunner::ExecuteScheduledGraphicsPass(",
                           "frame_pass_scheduler.ResetFrame();",
                           "frame_pass_scheduler.Execute(cmd)"),
              "runner 必须先 ResetFrame 再注册 pass，最后统一 Execute");
        Check(!ContainsToken(slot_src, "vkQueueSubmit"),
              "选择槽不得直接调用 vkQueueSubmit（提交只属于生产调用方）");
        Check(!ContainsToken(slot_src, "CreateSSBO"),
              "选择槽不得自行创建 GPU 缓冲（owner 由世界/视图/帧槽持有）");
        Check(!ContainsToken(slot_src, "AdvanceRenderSubmissionSerial"),
              "选择槽不得推进提交序号（凭据只能来自真实提交）");
    }

    /**
     * S3-A（回归）：scheduled cull / HZB 上下文的「每帧重置」键必须是帧序数，
     * 不能是 `GetFrameIndex()` 返回的**帧槽号**。
     *
     * 帧槽号对离屏 RT 恒为同一个值（见 SKILL_TASK_SYSTEM_AND_ASYNC_IO §10.6），
     * 用槽号当键 ⇒ 计数永不归零 ⇒ 「主世界 + 离屏世界」这类双世界场景几帧后
     * 每帧报 "Too many scheduled cull phases"，ForwardPass 直接失败。
     */
    void TestScheduledCullFrameKeyContract()
    {
        hgl::AnsiString cull_src;
        if (!ReadSource(hgl::OSString(OS_TEXT("src/ecs/support/cull/GPUCullSystem.cpp")), cull_src))
        {
            Check(false, "GPUCullSystem.cpp 必须可读（从仓库根运行本测试）");
            return;
        }

        Check(SegmentContains(cull_src,
                              "bool GPUCullSystem::AddScheduledCull(",
                              "bool GPUCullSystem::SetupScheduledCull(",
                              "context_->Runner().FrameCache().frame_serial"),
              "scheduled cull 的每帧重置键必须是帧序数 frame_serial（离屏 RT 的帧槽号恒定）");

        Check(!SegmentContains(cull_src,
                               "bool GPUCullSystem::AddScheduledCull(",
                               "bool GPUCullSystem::SetupScheduledCull(",
                               "context_ ? context_->Runner().GetFrameIndex()"),
              "scheduled cull 不得退回用帧槽号做重置键");

        Check(SegmentContains(cull_src,
                              "bool GPUCullSystem::AddScheduledHZBReduction(",
                              "VkDeviceSize GPUCullSystem::CullDrawCountOffset(",
                              "context_->Runner().FrameCache().frame_serial"),
              "scheduled HZB 归约的每帧重置键必须同为帧序数");

        Check(!SegmentContains(cull_src,
                               "bool GPUCullSystem::AddScheduledHZBReduction(",
                               "VkDeviceSize GPUCullSystem::CullDrawCountOffset(",
                               "context_ ? context_->Runner().GetFrameIndex()"),
              "scheduled HZB 归约不得退回用帧槽号做重置键");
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
    Check(sizeof(ssbo::ClusterGeometryBaseRow) == 64, "ClusterGeometryBaseRow 必须 64B");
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
              && offsetof(ssbo::ClusterGeometryBaseRow, vertex_first) == 32,
          "member_first/vertex_first 必须在 24/32");
    Check(offsetof(ssbo::ClusterGeometryBaseRow, flags) == 40
              && offsetof(ssbo::ClusterGeometryBaseRow, triangle_first) == 44,
          "flags/triangle_first 必须在 40/44");
    Check(offsetof(ssbo::ClusterGeometryBaseRow, dgf_first) == 48,
          "dgf_first 必须在 48");
    Check(ssbo::kClusterGeometryBaseFlagHasDag == 1u, "HasDag 位必须是 bit0");
    Check(ssbo::kClusterGeometryBaseFlagDgf == 2u, "Dgf 位必须是 bit1");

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

    //── C4-A（contract §0.1b）：不可变提交凭据的最小状态语义 ───────────────────
    {
        Check(sizeof(GpuSubmissionToken) == 32, "GpuSubmissionToken 必须 32B");

        GpuSubmissionToken token;
        Check(!token.IsValid(), "默认 token 必须无效");

        token.queue_instance = 1;
        token.device_generation = 2;
        token.submit_serial = 3;
        token.fence_index = 1;
        token.submitted = 1;
        Check(token.IsValid(), "四元身份齐全且 submitted 时必须有效");

        GpuSubmissionToken missing_queue = token;
        missing_queue.queue_instance = 0;
        Check(!missing_queue.IsValid(), "queue instance 0 必须无效");

        GpuSubmissionToken missing_device = token;
        missing_device.device_generation = 0;
        Check(!missing_device.IsValid(), "device generation 0 必须无效");

        GpuSubmissionToken missing_serial = token;
        missing_serial.submit_serial = 0;
        Check(!missing_serial.IsValid(), "submit serial 0 必须无效");

        GpuSubmissionToken not_submitted = token;
        not_submitted.submitted = 0;
        Check(!not_submitted.IsValid(), "submitted=0 必须无效");

        GpuSubmissionToken reset = token;
        reset.Reset();
        Check(!reset.IsValid() && reset.queue_instance == 0 && reset.device_generation == 0
              && reset.submit_serial == 0 && reset.fence_index == 0,
              "Reset 必须清空全部字段");
    }

    //── C4-B（contract §0.1b）：生产选择槽的状态/容量/finalize 契约 ─────────────
    {
        using hgl::ecs::ClusterSelectionDispatchLimits;
        using hgl::ecs::ClusterSelectionPrepareInput;
        using hgl::ecs::ClusterSelectionSlot;
        using hgl::ecs::ClusterSelectionSlotState;

        const ClusterSelectionDispatchLimits limits{1024, 1024};
        hgl::AnsiString error;

        // 空候选是合法空结果
        {
            ClusterSelectionSlot slot;
            ClusterSelectionPrepareInput in{};
            Check(slot.Prepare(in, limits, error), "空候选 Prepare 必须成功");
            Check(slot.GetState() == ClusterSelectionSlotState::Prepared, "空候选应进入 Prepared");
            Check(slot.GetSelectedCapacity() == 0 && slot.GetNfWordCount() == 0,
                  "空候选的容量上界必须为 0");
            Check(!slot.Prepare(in, limits, error), "Prepared 状态必须拒绝重复 Prepare");
        }

        // 正常容量与参数一致性
        {
            ClusterSelectionSlot slot;
            ClusterSelectionPrepareInput in{};
            in.frame_slot = 0;
            in.candidate_count = 4;
            in.work_item_capacity = 4;
            in.max_cluster_count = 100;
            in.max_group_count = 8;
            in.params.selected_capacity = 400;
            in.params.nf_stride = 8;
            in.params.work_item_count = 4;
            Check(slot.Prepare(in, ClusterSelectionDispatchLimits{4, 4}, error),
                  "合法容量/派发必须 Prepare 成功");
            Check(slot.GetSelectedCapacity() == 400 && slot.GetNfWordCount() == 32,
                  "selected/NF 上界必须按容量 × max 计算");
            hgl::ecs::ClusterSelectionDispatchPlan plan;
            Check(slot.GetDispatchPlan(plan) && plan.nf_groups_x == 1 && plan.cut_groups_x == 2
                  && plan.closure_groups_x == 4 && plan.work_item_capacity == 4,
                  "派发网格必须按 max cluster/group 与容量计算");
            Check(!slot.MarkRecording(VK_NULL_HANDLE, error), "空 command buffer 必须拒绝");
            Check(slot.MarkRecording(reinterpret_cast<VkCommandBuffer>(uintptr_t(1)), error), "合法 cmd 必须进入 Recording");
            Check(!slot.MarkRecording(reinterpret_cast<VkCommandBuffer>(uintptr_t(1)), error), "重复 MarkRecording 必须拒绝");
            Check(slot.MarkRecorded(error), "Recording → Recorded");
            Check(!slot.BindSubmission(GpuSubmissionToken{}, error), "无效 token 必须拒绝");
            Check(slot.GetState() == ClusterSelectionSlotState::Recorded,
                  "拒绝 token 后状态必须保持 Recorded");
            GpuSubmissionToken token;
            token.queue_instance = 1;
            token.device_generation = 2;
            token.submit_serial = 3;
            token.fence_index = 0;
            token.submitted = 1;
            Check(slot.BindSubmission(token, error), "有效 token 必须绑定");
            Check(slot.GetState() == ClusterSelectionSlotState::Submitted, "应进入 Submitted");
            Check(!slot.IsReusable(), "在途槽不可复用");
            Check(!slot.Cancel(error), "已提交批次不可取消");
            ClusterSelectionPrepareInput next = in;
            Check(!slot.Prepare(next, limits, error), "在途槽必须拒绝 Prepare");
            ssbo::ClusterSelectionHeader header{};
            header.stage = ssbo::kClusterStageReady;
            uint32_t diag[4] = {};
            Check(!slot.ApplyFinalize(header, diag, error)
                  && slot.GetState() == ClusterSelectionSlotState::Submitted,
                  "提交未完成时禁止 finalize 且不得改变状态");
            slot.Invalidate("in-flight test");
            Check(slot.HasInFlightSubmission() && slot.GetSubmissionToken().submit_serial == token.submit_serial,
                  "作废在途批次必须保留提交凭据");
            Check(!slot.ResetInvalid(error) && !slot.Prepare(next, limits, error),
                  "在途作废批次不得重置或复用");
        }

        // 容量/派发/参数不一致必须 Prepare 前拒绝
        {
            ClusterSelectionSlot slot;
            ClusterSelectionPrepareInput in{};
            in.candidate_count = 1;
            in.work_item_capacity = 2;
            in.max_cluster_count = 0xFFFFFFFFu;
            in.max_group_count = 1;
            in.params.selected_capacity = 0;
            in.params.nf_stride = 1;
            in.params.work_item_count = 2;
            Check(!slot.Prepare(in, ClusterSelectionDispatchLimits{0xFFFFFFFFu, 0xFFFFFFFFu}, error),
                  "selected 上界超出 u32 必须拒绝");

            in.max_cluster_count = 100;
            in.max_group_count = 8;
            in.params.selected_capacity = 200;
            in.params.nf_stride = 8;
            Check(!slot.Prepare(in, ClusterSelectionDispatchLimits{1, 4}, error),
                  "派发 x 超限必须拒绝");

            Check(!slot.Prepare(in, ClusterSelectionDispatchLimits{2, 1}, error),
                  "派发 y 超限必须拒绝");

            in.frame_slot = 1u;
            Check(!slot.Prepare(in, ClusterSelectionDispatchLimits{2, 4}, error),
                  "帧槽号越界必须拒绝");

            in.frame_slot = 0;
            in.params.selected_capacity = 201;
            Check(!slot.Prepare(in, ClusterSelectionDispatchLimits{2, 4}, error),
                  "参数块容量与 Prepare 输入不一致必须拒绝");
        }

        // u32 边界及各个 x 维派发上限
        {
            ClusterSelectionSlot slot;
            ClusterSelectionPrepareInput in{};
            in.candidate_count = 0xFFFFFFFFu;
            in.work_item_capacity = 1;
            in.max_cluster_count = 0xFFFFFFFFu;
            in.max_group_count = 1;
            in.params.selected_capacity = 0xFFFFFFFFu;
            in.params.nf_stride = 1;
            in.params.work_item_count = 1;
            Check(!slot.Prepare(in, ClusterSelectionDispatchLimits{0x03FFFFFFu, 1}, error),
                  "u32 边界向上取整不得回绕绕过 x 上限");
            Check(slot.Prepare(in, ClusterSelectionDispatchLimits{0x04000000u, 1}, error),
                  "u32 边界派发精确上限应通过");
            hgl::ecs::ClusterSelectionDispatchPlan plan;
            Check(slot.GetDispatchPlan(plan) && plan.gen_groups_x == 0x04000000u
                  && plan.cut_groups_x == 0x04000000u,
                  "u32 最大值的派发组数必须精确");
            Check(slot.Cancel(error), "取消边界用例");

            in.candidate_count = 65;
            in.max_cluster_count = 1;
            in.params.selected_capacity = 1;
            Check(!slot.Prepare(in, ClusterSelectionDispatchLimits{1, 1}, error),
                  "生成核 x 派发超限必须拒绝");
            in.candidate_count = 1;
            in.work_item_capacity = 2;
            in.params.selected_capacity = 2;
            in.params.work_item_count = 2;
            Check(!slot.Prepare(in, ClusterSelectionDispatchLimits{1, 2}, error),
                  "闭包核 x 派发超限必须拒绝");
        }

        // 未提交批次作废后由命令缓冲所有者丢弃录制结果，再显式重置。
        {
            ClusterSelectionSlot slot;
            ClusterSelectionPrepareInput in{};
            Check(!slot.ResetInvalid(error), "非 Invalid 不可重置");
            Check(slot.Prepare(in, limits, error), "作废用例 Prepare");
            slot.Invalidate("test");
            Check(slot.IsInvalid() && !slot.IsReusable(), "作废后不得自动复用");
            Check(slot.ResetInvalid(error) && slot.IsReusable(), "无在途提交时可确认并重置");
            Check(slot.Prepare(in, limits, error), "重置后可重新 Prepare");
        }
    }

    //── C3-W6（contract §4.2h）：容量界与帧槽口径 ─────────────────────────────
    {
        using hgl::ecs::ClusterWorkItemGen;

        Check(ClusterWorkItemGen::kEmittedWordsPerRow == 12,
              "发射表一行的字数必须与 ClusterWorkItem 的 48B 一致");
        Check(ClusterWorkItemGen::kStreamSlots == 1u,
              "生成流使用单提交切片，不再绑定全局帧槽");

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

    TestSelectionPassWiringContract();
    TestScheduledCullFrameKeyContract();

    if (g_failed != 0)
    {
        GLogError("[TestClusterSelectionAbi] %d/%d 项检查失败", g_failed, g_checks);
        return 1;
    }

    GLogInfo("[TestClusterSelectionAbi] %d 项断言，失败 0", g_checks);
    return 0;
}

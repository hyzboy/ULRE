// TestTextureCandidateUpload.cpp —— sc-texsync：候选纹理整图上传事务的 CPU 契约。
//
// 验证（无需图形设备）：
//   1. 候选整图规格 -> 逐层/逐 mip 子资源表与字节数（含块压缩、越界/溢出/未知格式拒绝）；
//   2. 候选子资源 layout 记账（只记候选图，初始 UNDEFINED，边界检查）；
//   3. 事务核心：
//      - 成功提交原样保存真实 SubmitResult token，Pending 不得宣称完成；
//      - 证据 Complete + 完成回报后才允许发布；发布前复核身份/修订/规格；
//      - 确定性未提交（NotSubmitted）立即丢弃且不可发布；
//      - Failed/Unknown 以及 Invalid/DeviceLost/Error 查询一律隔离，未证明设备静默
//        前不得释放或发布；证明后才能收口。

#include <hgl/scene/module/TextureCandidateUpload.h>
#include <hgl/render/vulkan/Format.h>
#include <hgl/log/Log.h>

#include <cstring>

using namespace hgl;
using namespace hgl::scene;
using hgl::render::vulkan::GpuSubmissionToken;
using hgl::render::vulkan::SubmitResult;
using hgl::render::vulkan::SubmissionQueryResult;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    void Check(const bool condition, const char *what)
    {
        ++g_checks;
        if (condition)
            return;

        ++g_failed;
        GLogError(u8"TestTextureCandidateUpload 失败: %s", what);
    }

    TextureCandidateImageSpec MakeRGBA8Spec(uint32 width, uint32 height, uint32 layers, uint32 mips)
    {
        TextureCandidateImageSpec spec;
        spec.width = width;
        spec.height = height;
        spec.layers = layers;
        spec.mip_levels = mips;
        spec.format = PF_RGBA8UN;
        return spec;
    }

    GpuSubmissionToken MakeToken(uint64 queue, uint64 device_gen, uint64 serial, uint32 fence)
    {
        GpuSubmissionToken token;
        token.queue_instance = queue;
        token.device_generation = device_gen;
        token.submit_serial = serial;
        token.fence_index = fence;
        token.submitted = 1;
        return token;
    }

    void TestSubresourcePlan()
    {
        TextureCandidateImageSpec spec = MakeRGBA8Spec(4, 4, 2, 3);
        ValueArray<TextureCandidateSubresource> subs;
        uint64 total = 0;
        const char *reason = nullptr;

        Check(BuildTextureCandidateSubresources(spec, subs, total, &reason),
              "4x4x2 RGBA8 3 mip 子资源表必须成功");
        Check(total == 168u, "4x4 RGBA8 单层 3 mip = 64+16+4，两层共 168");
        Check(subs.GetCount() == 6, "2 层 x 3 mip = 6 个子资源");

        if (subs.GetCount() == 6)
        {
            Check(subs[0].layer == 0 && subs[0].mip == 0 && subs[0].offset == 0 && subs[0].size == 64,
                  "layer0 mip0 偏移/大小正确");
            Check(subs[1].layer == 0 && subs[1].mip == 1 && subs[1].offset == 64 && subs[1].size == 16,
                  "layer0 mip1 偏移/大小正确");
            Check(subs[2].layer == 0 && subs[2].mip == 2 && subs[2].offset == 80 && subs[2].size == 4,
                  "layer0 mip2 偏移/大小正确");
            Check(subs[3].layer == 1 && subs[3].mip == 0 && subs[3].offset == 84 && subs[3].size == 64,
                  "layer1 从 84 开始（层内连续 mip 链）");
            Check(subs[5].layer == 1 && subs[5].mip == 2 && subs[5].offset == 164 && subs[5].size == 4,
                  "layer1 mip2 末尾偏移/大小正确");
            Check(subs[1].extent.width == 2 && subs[1].extent.height == 2, "mip1 尺寸 2x2");
            Check(subs[2].extent.width == 1 && subs[2].extent.height == 1, "mip2 尺寸 1x1");
        }

        TextureCandidateImageSpec bc7 = MakeRGBA8Spec(8, 8, 1, 2);
        bc7.format = PF_BC7UN;
        subs.Clear();
        total = 0;
        reason = nullptr;
        Check(BuildTextureCandidateSubresources(bc7, subs, total, &reason),
              "BC7 8x8 2 mip 子资源表必须成功");
        Check(total == 80u, "BC7 8x8 = 64B，4x4 = 16B，共 80B");
        Check(subs.GetCount() == 2 && subs[0].size == 64 && subs[1].size == 16,
              "BC7 两级大小正确");

        // 非法输入：分配前明确拒绝。
        subs.Clear();
        total = 0;
        reason = nullptr;
        TextureCandidateImageSpec bad = MakeRGBA8Spec(0, 4, 1, 1);
        Check(!BuildTextureCandidateSubresources(bad, subs, total, &reason)
              && reason && std::strcmp(reason, "invalid-spec-dimension") == 0,
              "零宽度必须拒绝");

        bad = MakeRGBA8Spec(4, 4, 0, 1);
        reason = nullptr;
        Check(!BuildTextureCandidateSubresources(bad, subs, total, &reason),
              "零层数必须拒绝");

        bad = MakeRGBA8Spec(4, 4, 1, 1);
        bad.format = VK_FORMAT_UNDEFINED;
        reason = nullptr;
        Check(!BuildTextureCandidateSubresources(bad, subs, total, &reason)
              && reason && std::strcmp(reason, "unknown-format") == 0,
              "未知格式必须拒绝");

        bad = MakeRGBA8Spec(4, 4, 1, 4);
        reason = nullptr;
        Check(!BuildTextureCandidateSubresources(bad, subs, total, &reason)
              && reason && std::strcmp(reason, "too-many-mip-levels") == 0,
              "超过有效 mip 级数必须拒绝");

        bad = MakeRGBA8Spec(0xffffffffu, 0xffffffffu, 1, 1);
        reason = nullptr;
        Check(!BuildTextureCandidateSubresources(bad, subs, total, &reason)
              && reason && (std::strcmp(reason, "level-size-overflow") == 0
                            || std::strcmp(reason, "snapshot-size-overflow") == 0
                            || std::strcmp(reason, "snapshot-size-limit") == 0),
              "巨大尺寸必须溢出拒绝而非截断");
        Check(subs.GetCount() == 0 && total == 0,
              "失败后输出表/总字节必须保持为空");
    }

    void TestLayoutTable()
    {
        TextureCandidateLayout layout;
        Check(!layout.IsInitialized(), "空 layout 未初始化");
        Check(!layout.AllShaderReadable(), "空 layout 不得声称可采样");

        Check(layout.Init(3, 2), "3x2 layout 初始化成功");
        Check(layout.GetMipLevels() == 3 && layout.GetLayers() == 2, "layout 尺寸正确");
        Check(layout.Get(0, 0) == VK_IMAGE_LAYOUT_UNDEFINED
              && layout.Get(2, 1) == VK_IMAGE_LAYOUT_UNDEFINED,
              "初始化后所有子资源为 UNDEFINED");
        Check(layout.Get(3, 0) == VK_IMAGE_LAYOUT_UNDEFINED
              && layout.Get(0, 2) == VK_IMAGE_LAYOUT_UNDEFINED,
              "越界查询返回 UNDEFINED");
        Check(!layout.Set(3, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
              "越界写入必须拒绝");
        Check(!layout.Set(0, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)
              || layout.Get(0, 0) == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
              "合法子资源可单独记账");

        for (uint32 mip = 0; mip < 3; ++mip)
            for (uint32 layer = 0; layer < 2; ++layer)
            {
                if (mip == 2 && layer == 1)
                    continue;
                Check(layout.Set(mip, layer, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL),
                      "写入合法子资源 layout 成功");
            }

        Check(!layout.AllShaderReadable(), "缺一个子资源时不得声称整图可采样");
        Check(layout.Set(2, 1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL),
              "补全最后一个子资源");
        Check(layout.AllShaderReadable(), "全部子资源完成后才可声称可采样");
        Check(layout.AllInLayout(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) == false,
              "AllInLayout 对非目标布局为 false");

        layout.Reset();
        Check(!layout.IsInitialized() && !layout.AllShaderReadable(), "Reset 后清空");
        Check(!layout.Init(0, 2), "零 mip 初始化拒绝");
        Check(!layout.Init(2, 0), "零层初始化拒绝");
    }

    void TestCorePrepareAndSuccess()
    {
        const TextureCandidateImageSpec spec = MakeRGBA8Spec(4, 4, 1, 2);
        ValueArray<TextureCandidateSubresource> subs;
        uint64 total = 0;
        const char *plan_reason = nullptr;
        Check(BuildTextureCandidateSubresources(spec, subs, total, &plan_reason) && total == 80u,
              "准备测试规格总字节 = 80");

        TextureCandidateTransactionCore core;
        const char *reason = nullptr;
        Check(!core.Prepare(spec, 0, 7, 80, &reason)
              && reason && std::strcmp(reason, "invalid-target-identity") == 0,
              "无效目标身份必须拒绝");
        Check(core.GetState() == TextureCandidateState::Empty, "拒绝后保持 Empty");

        Check(!core.Prepare(spec, 1001, 7, 79, &reason)
              && reason && std::strcmp(reason, "snapshot-size-mismatch") == 0,
              "快照字节数不匹配必须拒绝");
        Check(core.GetState() == TextureCandidateState::Empty, "字节不匹配后保持 Empty");

        Check(core.Prepare(spec, 1001, 7, 80, &reason), "合法准备成功");
        Check(core.GetState() == TextureCandidateState::Prepared, "准备态为 Prepared");
        Check(core.GetSubresources().GetCount() == 2, "核心持有子资源计划");
        Check(core.GetLayout().Get(0, 0) == VK_IMAGE_LAYOUT_UNDEFINED
              && core.GetLayout().Get(1, 0) == VK_IMAGE_LAYOUT_UNDEFINED,
              "候选 layout 初始 UNDEFINED");
        Check(!core.Prepare(spec, 1001, 7, 80, &reason)
              && reason && std::strcmp(reason, "already-prepared") == 0,
              "重复 Prepare 拒绝");

        Check(!core.ValidatePublish(1001, 7, spec, &reason)
              && reason && std::strcmp(reason, "not-submitted") == 0,
              "未提交不得发布");

        const GpuSubmissionToken token = MakeToken(11, 22, 3, 2);
        Check(token.IsValid(), "测试 token 有效");
        const SubmitResult result = SubmitResult::Success(token, 11);
        Check(result.IsSubmitted(), "Success 结果自洽");
        Check(core.MarkDiscarded("early-discard", &reason), "Prepared 可主动丢弃");
        Check(core.GetState() == TextureCandidateState::Discarded, "丢弃后状态 Discarded");
        Check(!core.BindSubmitResult(result), "Discarded 后不再接受提交结果");

        // 成功提交路径。
        TextureCandidateTransactionCore ok;
        Check(ok.Prepare(spec, 1001, 7, 80, &reason), "成功路径准备");
        Check(ok.BindSubmitResult(result), "Prepared 接受真实提交结果");
        Check(ok.GetState() == TextureCandidateState::Submitted, "成功提交进入 Submitted");
        Check(ok.HasSubmissionToken(), "成功提交保存 token");
        const GpuSubmissionToken &saved = ok.GetSubmissionToken();
        Check(saved.queue_instance == 11 && saved.device_generation == 22
              && saved.submit_serial == 3 && saved.fence_index == 2 && saved.submitted == 1,
              "token 原样保存（不按水位重建）");
        Check(ok.GetLayout().AllShaderReadable(), "提交后候选 layout 记为可采样");
        Check(!ok.ValidatePublish(1001, 7, spec, &reason), "已提交未完成不得发布");
        Check(ok.ApplyCompletionQuery(SubmissionQueryResult::Pending) == false
              && ok.GetState() == TextureCandidateState::Submitted,
              "Pending 保持 Submitted");
        Check(ok.ApplyCompletionQuery(SubmissionQueryResult::Complete),
              "Complete 查询进入完成态");
        Check(ok.GetState() == TextureCandidateState::Complete, "完成态为 Complete");
        Check(!ok.ValidatePublish(1001, 7, spec, &reason)
              && reason && std::strcmp(reason, "completion-not-reported") == 0,
              "完成回报前不得发布");

        ok.MarkCompletionReported();
        Check(!ok.ValidatePublish(1002, 7, spec, &reason)
              && reason && std::strcmp(reason, "target-identity-changed") == 0,
              "目标身份变化必须拒绝发布");
        Check(!ok.ValidatePublish(1001, 8, spec, &reason)
              && reason && std::strcmp(reason, "stale-base-revision") == 0,
              "基准修订过期必须拒绝发布");
        TextureCandidateImageSpec changed = spec;
        changed.height = 8;
        Check(!ok.ValidatePublish(1001, 7, changed, &reason)
              && reason && std::strcmp(reason, "target-spec-changed") == 0,
              "目标规格变化必须拒绝发布");
        Check(ok.ValidatePublish(1001, 7, spec, &reason), "完成+复核通过才可发布");
        Check(ok.MarkPublished(&reason), "发布成功");
        Check(ok.GetState() == TextureCandidateState::Published, "发布后状态 Published");
        Check(!ok.MarkPublished(&reason), "重复发布拒绝");
        Check(!ok.ValidatePublish(1001, 7, spec, &reason)
              && reason && std::strcmp(reason, "already-published") == 0,
              "已发布不可再次发布");
        Check(!ok.MarkDiscarded("after-publish", &reason), "Published 不可丢弃");
    }

    void TestDeterministicNotSubmitted()
    {
        const TextureCandidateImageSpec spec = MakeRGBA8Spec(4, 4, 1, 2);
        TextureCandidateTransactionCore core;
        const char *reason = nullptr;
        Check(core.Prepare(spec, 2002, 3, 80, &reason), "确定性未提交用例准备");
        const SubmitResult result = SubmitResult::NotSubmitted(11, "injected-not-submitted");
        Check(result.IsDeterministicNotSubmitted(), "NotSubmitted 结果判定");
        Check(core.BindSubmitResult(result), "Prepared 接受确定性未提交结果");
        Check(core.GetState() == TextureCandidateState::Discarded, "确定性未提交立即丢弃");
        Check(!core.HasSubmissionToken() && !core.GetSubmissionToken().IsValid(),
              "丢弃后不得残留 token");
        Check(!core.GetLayout().IsInitialized() && !core.GetLayout().AllShaderReadable(),
              "丢弃后候选 layout 清空");
        Check(!core.ValidatePublish(2002, 3, spec, &reason)
              && reason && std::strcmp(reason, "discarded") == 0,
              "已丢弃候选不可发布");
        Check(core.MarkDiscarded("again", &reason), "Discarded 丢弃幂等");
    }

    void TestUnknownAndFailedQuarantine()
    {
        const TextureCandidateImageSpec spec = MakeRGBA8Spec(4, 4, 1, 2);

        const SubmitResult unknown = SubmitResult::Unknown(11, "injected-unknown");
        const SubmitResult failed = SubmitResult::Failed(11, "injected-driver-failed");
        Check(!unknown.IsSubmitted() && !unknown.IsDeterministicNotSubmitted(),
              "Unknown 属于可能已发出");
        Check(!failed.IsSubmitted() && !failed.IsDeterministicNotSubmitted(),
              "Failed 属于可能已发出");

        for (int pass = 0; pass < 2; ++pass)
        {
            TextureCandidateTransactionCore core;
            const char *reason = nullptr;
            Check(core.Prepare(spec, 3003, 1, 80, &reason), "隔离用例准备");
            const SubmitResult &result = (pass == 0) ? unknown : failed;
            Check(core.BindSubmitResult(result), "Prepared 接受不可判定结果");
            Check(core.GetState() == TextureCandidateState::Quarantined,
                  "Failed/Unknown 必须隔离而非丢弃");
            Check(!core.HasSubmissionToken(), "不可判定不得持有效 token");
            Check(!core.ValidatePublish(3003, 1, spec, &reason)
                  && reason && std::strcmp(reason, "quarantined") == 0,
                  "隔离候选不可发布");
            Check(!core.MarkDiscarded("force", &reason), "隔离候选不可绕过静默证明丢弃");
            Check(!core.FinalizeQuarantined(false, &reason)
                  && reason && std::strcmp(reason, "device-quiesce-not-proven") == 0,
                  "未证明设备静默时不得收口隔离候选");
            Check(core.GetState() == TextureCandidateState::Quarantined,
                  "收口失败后仍保持隔离");
            Check(core.FinalizeQuarantined(true, &reason), "设备静默证明后可收口");
            Check(core.GetState() == TextureCandidateState::Discarded, "收口后进入 Discarded");
            Check(!core.ValidatePublish(3003, 1, spec, &reason), "收口后不可发布");
        }
    }

    void TestQueryLossQuarantine()
    {
        const TextureCandidateImageSpec spec = MakeRGBA8Spec(4, 4, 1, 2);
        const GpuSubmissionToken token = MakeToken(11, 22, 4, 0);
        const SubmitResult result = SubmitResult::Success(token, 11);

        const SubmissionQueryResult loss_queries[] =
        {
            SubmissionQueryResult::Invalid,
            SubmissionQueryResult::DeviceLost,
            SubmissionQueryResult::Error,
        };

        for (int i = 0; i < int(sizeof(loss_queries) / sizeof(loss_queries[0])); ++i)
        {
            TextureCandidateTransactionCore core;
            const char *reason = nullptr;
            Check(core.Prepare(spec, 4004, 9, 80, &reason), "查询丢失用例准备");
            Check(core.BindSubmitResult(result), "查询丢失用例提交");
            Check(core.ApplyCompletionQuery(loss_queries[i]) == false, "非 Complete 查询不宣称完成");
            Check(core.GetState() == TextureCandidateState::Quarantined,
                  "Invalid/DeviceLost/Error 查询导致隔离");
            Check(!core.ValidatePublish(4004, 9, spec, &reason)
                  && reason && std::strcmp(reason, "quarantined") == 0,
                  "查询丢失隔离后不可发布");
            Check(!core.MarkDiscarded("x", &reason), "查询丢失隔离后不可直接丢弃");
            Check(!core.FinalizeQuarantined(false, &reason), "未证明静默拒绝收口");
            Check(core.FinalizeQuarantined(true, &reason), "静默证明后收口");
            Check(core.GetState() == TextureCandidateState::Discarded, "查询丢失收口完成");
        }
    }

    void TestCompleteCanStillBeDiscarded()
    {
        const TextureCandidateImageSpec spec = MakeRGBA8Spec(4, 4, 1, 2);
        TextureCandidateTransactionCore core;
        const char *reason = nullptr;
        Check(core.Prepare(spec, 5005, 2, 80, &reason), "完成后丢弃用例准备");
        const GpuSubmissionToken token = MakeToken(12, 23, 1, 0);
        Check(core.BindSubmitResult(SubmitResult::Success(token, 12)), "完成后丢弃用例提交");
        Check(core.ApplyCompletionQuery(SubmissionQueryResult::Complete), "查询完成");
        Check(core.MarkDiscarded("obsolete-after-complete", &reason), "Complete 可安全丢弃");
        Check(core.GetState() == TextureCandidateState::Discarded, "完成态丢弃进入 Discarded");
        Check(!core.GetLayout().IsInitialized(), "丢弃后候选 layout 清空");

        TextureCandidateTransactionCore pending;
        Check(pending.Prepare(spec, 5006, 2, 80, &reason), "Submitted 不可丢弃用例准备");
        Check(pending.BindSubmitResult(SubmitResult::Success(token, 12)), "用例提交");
        Check(!pending.MarkDiscarded("cannot-drop-in-flight", &reason)
              && reason && std::strcmp(reason, "state-not-discardable") == 0,
              "Submitted 在飞不得直接丢弃");
        Check(pending.GetState() == TextureCandidateState::Submitted, "拒绝丢弃后保持 Submitted");
    }
}//namespace

int main()
{
    TestSubresourcePlan();
    TestLayoutTable();
    TestCorePrepareAndSuccess();
    TestDeterministicNotSubmitted();
    TestUnknownAndFailedQuarantine();
    TestQueryLossQuarantine();
    TestCompleteCanStillBeDiscarded();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestTextureCandidateUpload: %d 项检查，%d 项失败 ===", g_checks, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestTextureCandidateUpload: %d 项全部通过 ===", g_checks);
    return 0;
}

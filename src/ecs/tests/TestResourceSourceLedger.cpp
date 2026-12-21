// TestResourceSourceLedger.cpp —— rh8-source-ledger：资源来源账本
//
// 背景：`ResourceTelemetryLedger` 按资源大类汇总「活着多少槽位」，
// 但回答不了「这些资源是谁产出的」。一旦某个来源（资产解析、模板装配、
// 材质编译、几何提交……）停止归还，汇总行只会显示 live 很高，
// 没有名字可以追。来源账本给每个来源一条身份与取用/归还计数，
// 为后续 rh8-lifecycle-metrics / rh8-snapshots / rh8-dangling-audit 提供依据。
//
// 本测试钉住的语义（纯 CPU，无需 GPU）：
//   SL-1 登记幂等：同 kind 同名返回同一 id；不同 kind 同名是不同来源
//   SL-2 计数：acquired/released/live 随取用归还推进
//   SL-3 过度归还：归还多于取用不回绕成负数，计入 over_release
//   SL-4 拒绝：非法 kind / 空名 / 未登记 id 均被拒并计数
//   SL-5 快照聚合：total_sources / total_live / total_over_release 与逐行一致
//   SL-6 按 kind 过滤：只返回该大类的行
//   SL-7 泄漏候选：任一来源 live>0 即 HasLiveLeak
//   SL-8 Reset：清表后不可解析、拒绝计数归零
//   SL-9 快照解耦：已取出的快照不随后续计数变化而改变（POD 按值拷贝）
//
// 运行：`TestResourceSourceLedger`，退出码 0 = 全部通过；非零 = 首个失败阶段。

#include <hgl/core/ResourceSourceLedger.h>
#include <hgl/log/Log.h>
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



namespace
{
    using namespace hgl;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;
    int g_first_fail = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            if (g_failed == 0)
                g_first_fail = g_phase;

            ++g_failed;
            GLogError(u8"TestResourceSourceLedger 失败（阶段 %d）: %s", g_phase, what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── SL-1 登记幂等 ────────────────────────────────────────────────────
    void TestRegisterIdempotent()
    {
        ResourceSourceLedger ledger;

        const ResourceKind kind = ResourceKind::Texture;

        const uint32 a = ledger.RegisterSource(kind, AnsiString("asset:/tex/a.png"));
        const uint32 b = ledger.RegisterSource(kind, AnsiString("asset:/tex/a.png"));
        const uint32 c = ledger.RegisterSource(kind, AnsiString("asset:/tex/b.png"));

        Check(a != ResourceSourceLedger::kInvalidSource, "SL-1 首次登记返回有效 id");
        Check(a == b, "SL-1 同 kind 同名重复登记返回同一 id");
        Check(c != a, "SL-1 同名不同源得到不同 id");
        Check(ledger.GetSnapshot().total_sources == 2, "SL-1 两条来源各占一行");

        // 不同 kind、同名：仍是不同来源。
        const uint32 other = ledger.RegisterSource(ResourceKind::ModelAsset,
                                                   AnsiString("asset:/tex/a.png"));
        Check(other != a, "SL-1 不同 kind 同名是不同来源");
        Check(ledger.Has(other), "SL-1 新 kind 的来源可解析");
        Check(ledger.Get(other).kind == ResourceKind::ModelAsset, "SL-1 行的 kind 正确");
    }

    // ── SL-2 计数 ────────────────────────────────────────────────────────
    void TestCounters()
    {
        ResourceSourceLedger ledger;

        const uint32 id = ledger.RegisterSource(ResourceKind::Pipeline, AnsiString("mtl:/program/main"));

        Check(ledger.RecordAcquire(id, 3), "SL-2 取用 3 次成功");
        Check(ledger.Get(id).acquired == 3, "SL-2 acquired 累计为 3");
        Check(ledger.Get(id).live == 3, "SL-2 live 为 3");

        Check(ledger.RecordRelease(id, 1), "SL-2 归还 1 次成功");
        Check(ledger.Get(id).released == 1, "SL-2 released 累计为 1");
        Check(ledger.Get(id).live == 2, "SL-2 live 降为 2");

        Check(ledger.RecordAcquire(id), "SL-2 默认单次取用");
        Check(ledger.Get(id).live == 3, "SL-2 默认取用计 1");

        Check(ledger.RecordRelease(id, 3), "SL-2 归还 3 次");
        Check(ledger.Get(id).live == 0, "SL-2 归零");
        Check(ledger.Get(id).over_release == 0, "SL-2 恰好归还时无过度归还");
    }

    // ── SL-3 过度归还 ────────────────────────────────────────────────────
    void TestOverRelease()
    {
        ResourceSourceLedger ledger;

        const uint32 id = ledger.RegisterSource(ResourceKind::Buffer, AnsiString("gpu:/buffer/params"));

        Check(ledger.RecordAcquire(id, 2), "SL-3 取用 2 次");
        Check(ledger.RecordRelease(id, 5), "SL-3 归还 5 次（多于取用）");

        Check(ledger.Get(id).live == 0, "SL-3 live 不被压成负数");
        Check(ledger.Get(id).over_release == 3, "SL-3 过度归还量被记录（5-2=3）");
        Check(ledger.Get(id).released == 5, "SL-3 released 如实累计");

        const auto snapshot = ledger.GetSnapshot();
        Check(snapshot.total_over_release == 3, "SL-3 快照聚合过度归还量");
        Check(snapshot.total_live == 0, "SL-3 快照 live 为 0");
    }

    // ── SL-4 拒绝 ────────────────────────────────────────────────────────
    void TestRejects()
    {
        ResourceSourceLedger ledger;

        const uint64 before = ledger.GetRejectedCount();

        Check(ledger.RegisterSource(ResourceKind::Invalid, AnsiString("bad")) ==
                  ResourceSourceLedger::kInvalidSource,
              "SL-4 非法 kind 被拒");
        Check(ledger.RegisterSource(ResourceKind::Count, AnsiString("bad")) ==
                  ResourceSourceLedger::kInvalidSource,
              "SL-4 Count 哨兵被拒");
        Check(ledger.RegisterSource(ResourceKind::Texture, AnsiString()) ==
                  ResourceSourceLedger::kInvalidSource,
              "SL-4 空来源名被拒");
        Check(!ledger.RecordAcquire(ResourceSourceLedger::kInvalidSource),
              "SL-4 未登记 id（0）取用被拒");
        Check(!ledger.RecordRelease(999), "SL-4 越界 id 归还被拒");
        Check(!ledger.RecordAcquire(1, 0), "SL-4 取用计数 0 不成立");
        Check(!ledger.RecordRelease(1, 0), "SL-4 归还计数 0 不成立");

        Check(ledger.GetRejectedCount() == before + 7, "SL-4 拒绝计数准确累计 7 次（含两次 count 0）");
        Check(ledger.GetSnapshot().total_sources == 0, "SL-4 被拒操作不产生来源行");
    }

    // ── SL-5/SL-6/SL-7 快照、过滤、泄漏候选 ──────────────────────────────
    void TestSnapshotAndFilters()
    {
        ResourceSourceLedger ledger;

        const uint32 tex_a = ledger.RegisterSource(ResourceKind::Texture, AnsiString("asset:/a"));
        const uint32 tex_b = ledger.RegisterSource(ResourceKind::Texture, AnsiString("asset:/b"));
        const uint32 mdl   = ledger.RegisterSource(ResourceKind::ModelAsset, AnsiString("asset:/m"));

        ledger.RecordAcquire(tex_a, 4);
        ledger.RecordRelease(tex_a, 1);
        ledger.RecordAcquire(tex_b, 2);
        ledger.RecordRelease(tex_b, 2);
        ledger.RecordAcquire(mdl, 1);

        const auto all = ledger.GetSnapshot();

        Check(all.total_sources == 3, "SL-5 全量快照含 3 条来源");
        Check(all.rows.GetCount() == 3, "SL-5 快照行数一致");
        Check(all.total_live == 4, "SL-5 total_live = 3 + 0 + 1");

        const auto textures = ledger.GetByKind(ResourceKind::Texture);

        Check(textures.total_sources == 2, "SL-6 纹理过滤得到 2 条");
        Check(textures.total_live == 3, "SL-6 纹理 live 合计为 3");

        bool only_textures = true;
        for (int i = 0; i < textures.rows.GetCount(); ++i)
            if (textures.rows[i].kind != ResourceKind::Texture)
                only_textures = false;
        Check(only_textures, "SL-6 过滤结果只含目标 kind");

        const auto pipelines = ledger.GetByKind(ResourceKind::Pipeline);
        Check(pipelines.rows.GetCount() == 0, "SL-6 无匹配 kind 返回空快照");

        Check(ledger.HasLiveLeak(), "SL-7 有未归还来源时报泄漏候选");

        ledger.RecordRelease(tex_a, 3);
        ledger.RecordRelease(mdl, 1);

        Check(!ledger.HasLiveLeak(), "SL-7 全部归还后无泄漏候选");
    }

    // ── SL-8 Reset ───────────────────────────────────────────────────────
    void TestReset()
    {
        ResourceSourceLedger ledger;

        const uint32 id = ledger.RegisterSource(ResourceKind::Geometry, AnsiString("geo:/quad"));
        ledger.RecordAcquire(id, 1);
        ledger.RegisterSource(ResourceKind::Invalid, AnsiString("bad"));

        ledger.Reset();

        Check(!ledger.Has(id), "SL-8 Reset 后旧 id 不再解析");
        Check(ledger.GetSnapshot().total_sources == 0, "SL-8 Reset 后无来源行");
        Check(ledger.GetRejectedCount() == 0, "SL-8 Reset 后拒绝计数归零");
        Check(!ledger.HasLiveLeak(), "SL-8 Reset 后无泄漏候选");

        const uint32 again = ledger.RegisterSource(ResourceKind::Geometry, AnsiString("geo:/quad"));
        Check(again != ResourceSourceLedger::kInvalidSource, "SL-8 Reset 后可重新登记");
        Check(again != id, "SL-8 Reset 后重新登记不得复用旧 id（旧计数不得嫁接给新来源）");
        Check(!ledger.Has(id), "SL-8 新来源登记后旧 id 仍不解析");
    }

    // ── SL-10 超额归还后的 live 公式 ─────────────────────────────────────
    void TestLiveFormulaAfterOverRelease()
    {
        ResourceSourceLedger ledger;

        const uint32 id = ledger.RegisterSource(ResourceKind::Texture, AnsiString("asset:/t"));
        ledger.RecordAcquire(id, 2);
        ledger.RecordRelease(id, 5);          // over_release = 3，live 停在 0

        Check(ledger.Get(id).live == 0, "SL-10 超额归还后 live 不为负");
        Check(ledger.Get(id).over_release == 3, "SL-10 超额部分被记录");

        ledger.RecordAcquire(id, 1);

        // 公式：live = acquired - released + over_release
        Check(ledger.Get(id).live == 1, "SL-10 再次取用后 live 必须回到 1");
        Check(ledger.Get(id).acquired - ledger.Get(id).released + ledger.Get(id).over_release
                  == ledger.Get(id).live,
              "SL-10 live 必须满足 acquired - released + over_release");
    }

    // ── SL-9 快照解耦 ────────────────────────────────────────────────────
    void TestSnapshotIsDetached()
    {
        ResourceSourceLedger ledger;

        const uint32 id = ledger.RegisterSource(ResourceKind::RenderTarget, AnsiString("rt:/main"));
        ledger.RecordAcquire(id, 2);

        const auto before = ledger.GetSnapshot();

        ledger.RecordAcquire(id, 5);
        ledger.RecordRelease(id, 1);

        Check(before.rows.GetCount() == 1, "SL-9 快照行数");
        Check(before.rows[0].live == 2, "SL-9 已取出的快照不随后续取用变化");
        Check(before.total_live == 2, "SL-9 快照聚合值同样冻结");
        Check(ledger.Get(id).live == 6, "SL-9 账本当前值已推进（2+5-1）");
    }
}//namespace

int main(int, char **)
{
    g_phase = 1; TestRegisterIdempotent();
    g_phase = 2; TestCounters();
    g_phase = 3; TestOverRelease();
    g_phase = 4; TestRejects();
    g_phase = 5; TestSnapshotAndFilters();
    g_phase = 6; TestReset();
    g_phase = 7; TestSnapshotIsDetached();
    g_phase = 8; TestLiveFormulaAfterOverRelease();

    if (g_failed == 0)
    {
        GLogInfo(u8"TestResourceSourceLedger 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestResourceSourceLedger 失败 %d 项（通过 %d 项），首个失败阶段 %d",
              g_failed, g_passed, g_first_fail);
    return g_first_fail;
}

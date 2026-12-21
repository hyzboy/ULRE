// TestTelemetryPublisherLifetime.cpp —— 遥测发布者/来源生命周期路线（纯 CPU，无设备）
//
// 为什么单独成测：
//   2026-12-09 的 MaterialErrorFallback 崩溃在 `~RenderPass` 尾段，形态是
//   `delete` 一个已被释放的多态对象；该段只剩 `Publish → PruneSafetySources →
//   ManagedArray<SafetySource>::DeleteAt` 会删多态对象。于是把「发布者/来源在各种
//   销毁顺序下都必须安全」单独固化成门禁，而不是靠跑材质示例去撞。
//
// 断言口径（全部使用生产实现）：
//   1. 两张表各登记一行 → 销毁其中一张 → 另一张再登记（触发 PruneSafetySources）→
//      `RefreshAll`：不崩，发布者计数归零。
//   2. 对同一 owner 重复 `Unpublish`：幂等，不崩。
//   3. 有活跃发布者时 `Reset()`，随后重新登记：不读到已释放行。
//   4. 表析构后再 `RefreshAll`：不得重读旧表（与 PL1 同口径，这里作为独立守卫）。
//
// 运行：`TestTelemetryPublisherLifetime`，退出码 0 = 全部通过。

#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/scene/module/TextureAssetTable.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestTelemetryPublisherLifetime 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── 1. 表销毁 + 另一张表继续发布（触发来源裁剪）────────────────────────
    void TestDestroyOneTableThenPublishOnAnother()
    {
        auto &ledger = GetResourceTelemetryLedger();
        ledger.Reset();

        {
            auto *a = new scene::TextureAssetTable(nullptr);
            auto *b = new scene::TextureAssetTable(nullptr);

            a->GetOrCreateRenderTarget(OS_TEXT("TL2A0"), OS_TEXT("color"));
            b->GetOrCreateRenderTarget(OS_TEXT("TL2B0"), OS_TEXT("color"));

            Check(2 == ledger.GetPublisherCount(), "TL2-1 两张表必须各登记一行发布者");

            // 销毁 A：它的来源此后只剩「表已死」状态
            delete a;

            Check(1 == ledger.GetPublisherCount(), "TL2-1 A 析构后只剩 B 的发布者行");

            // B 再登记一次：Publish 会先 PruneSafetySources，再沿用/新建来源
            Check(b->GetOrCreateRenderTarget(OS_TEXT("TL2B1"), OS_TEXT("color")).IsValid(),
                  "TL2-1 B 的第二次登记必须成功");

            ledger.RefreshAll();
            Check(1 == ledger.GetPublisherCount(), "TL2-1 刷新期间发布者行不得丢失");

            delete b;
        }

        Check(0 == ledger.GetPublisherCount(), "TL2-1 全部表析构后发布者必须归零");

        ledger.RefreshAll();   // 若残留悬垂行，这一步会按旧地址重读已释放内存
        Check(0 == ledger.GetRefreshablePublisherCount(), "TL2-1 析构后帧边界不得再重读旧表");
    }

    // ── 2. 重复 Unpublish 幂等 ─────────────────────────────────────────────
    void TestRepeatedUnpublish()
    {
        auto &ledger = GetResourceTelemetryLedger();
        ledger.Reset();

        auto *table = new scene::TextureAssetTable(nullptr);
        table->GetOrCreateRenderTarget(OS_TEXT("TL2C0"), OS_TEXT("color"));
        Check(1 == ledger.GetPublisherCount(), "TL2-2 前置：必须登记一行发布者");

        ledger.Unpublish(table);
        Check(0 == ledger.GetPublisherCount(), "TL2-2 首次注销必须成功");

        // 第二次：不得崩、不得把计数减成负数
        ledger.Unpublish(table);
        Check(0 == ledger.GetPublisherCount(), "TL2-2 重复注销必须幂等");

        // 析构里的第三次注销（表已注销过）同样必须安全
        delete table;
        Check(0 == ledger.GetPublisherCount(), "TL2-2 已注销的表析构后仍为 0");
    }

    // ── 3. 有活跃发布者时 Reset，再重新登记 ────────────────────────────────
    void TestResetWithLivePublishers()
    {
        auto &ledger = GetResourceTelemetryLedger();
        ledger.Reset();

        auto *table = new scene::TextureAssetTable(nullptr);
        table->GetOrCreateRenderTarget(OS_TEXT("TL2D0"), OS_TEXT("color"));
        Check(1 == ledger.GetPublisherCount(), "TL2-3 前置：必须登记一行发布者");

        ledger.Reset();
        Check(0 == ledger.GetPublisherCount(), "TL2-3 Reset 必须清空发布者行");

        // Reset 之后同一张表继续登记：不得借着旧来源指针读已释放内存
        Check(table->GetOrCreateRenderTarget(OS_TEXT("TL2D1"), OS_TEXT("color")).IsValid(),
              "TL2-3 Reset 后同一张表必须能重新登记");

        ledger.RefreshAll();
        Check(1 == ledger.GetPublisherCount(), "TL2-3 重新登记后必须恰有一行发布者");

        delete table;
        Check(0 == ledger.GetPublisherCount(), "TL2-3 表析构后发布者归零");
    }

    // ── 4. 表先死、帧边界后刷新 ────────────────────────────────────────────
    void TestRefreshAfterTableDeath()
    {
        auto &ledger = GetResourceTelemetryLedger();
        ledger.Reset();

        auto *table = new scene::TextureAssetTable(nullptr);
        table->GetOrCreateRenderTarget(OS_TEXT("TL2E0"), OS_TEXT("color"));

        // 故意不注销：直接销毁，模拟属主违约（漏 Unpublish）
        delete table;

        // 刷新会走「租约失效 ⇒ 跳过」的路径，绝不能解引用已释放的表
        ledger.RefreshAll();
        Check(0 == ledger.GetRefreshablePublisherCount(), "TL2-4 表死后不得留下可重读的发布者");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTelemetryPublisherLifetime"));

    TestDestroyOneTableThenPublishOnAnother();
    TestRepeatedUnpublish();
    TestResetWithLivePublishers();
    TestRefreshAfterTableDeath();

    GLogInfo(u8"=== TestTelemetryPublisherLifetime: %d 通过, %d 失败 ===", g_passed, g_failed);

    return (g_failed == 0) ? 0 : 1;
}

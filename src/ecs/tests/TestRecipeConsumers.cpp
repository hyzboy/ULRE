// TestRecipeConsumers.cpp —— rh4-recipe-consumers：配方消费者用借用而不是裸解析
//
// 背景：`PrimitiveVariant` 等消费方跨帧持 `const MaterialRecipe*`。注册表 `Clear()`
// 或摘除失败记录时那个指针就悬空；句柄失效后 `Resolve()` 返回 nullptr（fail-closed），
// 但 `Resolve()` 走的是 `PeekForDiagnostics`（无租约），它**不能**推迟物理销毁 ——
// 借用方拿到指针后注册表照样可以删掉对象。
//
// 本测试钉住：
//   RC-1 行为：借用期内清理被阻塞、载荷不被销毁；归还后（或再次清理）载荷恰好交出一次
//   RC-2 契约：注册表暴露借用/关闭/收割入口；析构走「关闭 + 移交」，Clear（rh-p2-4）
//        保持域 admitted：先整体 DetachAll 断开所有权，再逐条三态分流 + InvalidateAll
//
// 运行：`TestRecipeConsumers`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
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

    AnsiString g_fail_log;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestRecipeConsumers 失败（阶段 %d）: %s", g_phase, what);

            g_fail_log += AnsiString("[phase ");
            g_fail_log += AnsiString::numberOf(g_phase);
            g_fail_log += "] ";
            g_fail_log += what;
            g_fail_log += "\n";
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if (!fis || fis->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    // ── RC-1 行为：借用期清理被阻塞，载荷不提前销毁 ──────────────────────
    struct FakeRecipe
    {
        int tag = 0;
    };

    using FakeMap    = GenerationalSlotMap<MaterialRecipeTag, FakeRecipe>;
    using FakeBorrow = ResourceBorrow<MaterialRecipeTag, FakeRecipe>;

    void TestCloseDefersWhileBorrowed()
    {
        FakeMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::MaterialRecipe)));

        FakeRecipe a;
        FakeRecipe b;
        const MaterialRecipeHandle ha = map.Acquire(&a);
        const MaterialRecipeHandle hb = map.Acquire(&b);
        Check(ha.IsValid() && hb.IsValid(), "RC-1 前置：两条配方身份必须有效");

        ValueArray<FakeRecipe *> handed;
        FakeMap::CloseBlockers blockers;

        {
            FakeBorrow borrow(map, ha);
            Check(borrow.IsValid(), "RC-1 前置：借用必须成功");

            Check(FakeMap::CloseResult::BlockedByUses == map.TryCloseAndTakeAlive(handed, nullptr, &blockers),
                  "RC-1 有借用时清理必须被阻塞");
            Check(1 == blockers.borrow_slots, "RC-1 阻塞必须归因到借用槽数");
            Check(1 == handed.GetCount() && handed[0] == &b,
                  "RC-1 无借用载荷必须随清理移交，借用中的不得移交");
            Check(borrow.Get() == &a, "RC-1 借用方载荷必须仍可读");
            Check(!map.IsAlive(ha) && !map.IsAlive(hb), "RC-1 清理尝试必须让全部身份失效");
        }

        ValueArray<FakeRecipe *> pending;
        map.TakePendingReleased(pending);
        Check(1 == pending.GetCount() && pending[0] == &a,
              "RC-1 借用归还后载荷恰好交出一份");

        ValueArray<FakeRecipe *> again;
        map.TakePendingReleased(again);
        Check(0 == again.GetCount(), "RC-1 重复收割不得重复交出");
    }

    // ── RC-2 契约：注册表入口与清理路径 ─────────────────────────────────
    void TestRegistryContract(const AnsiString &hdr)
    {
        Check(strstr(hdr.c_str(), "using MaterialRecipeBorrow = ResourceBorrow<MaterialRecipeTag,MaterialRecipeAsset>;") != nullptr,
              "RC-2 注册表暴露配方借用类型");
        Check(strstr(hdr.c_str(), "MaterialRecipeBorrow Borrow(const MaterialRecipeHandle handle)") != nullptr,
              "RC-2 注册表暴露借用入口");
        Check(strstr(hdr.c_str(), "RecipeSlotMap::CloseResult CloseAll(") != nullptr,
              "RC-2 注册表暴露借用感知的清理入口");
        Check(strstr(hdr.c_str(), "void DrainDeferredDestroy()") != nullptr,
              "RC-2 注册表暴露推迟收割入口");

        Check(SegmentContains(hdr, "RecipeSlotMap::CloseResult CloseAll(", "\n        }",
                              "slot_map.TryCloseAndTakeAlive(handed, nullptr, out_blockers)"),
              "RC-2 清理必须走原子「关闭 + 移交」");
        Check(SegmentContains(hdr, "RecipeSlotMap::CloseResult CloseAll(", "\n        }",
                              "files.DetachAll()"),
              "RC-2 移交前必须一次性断开全部所有权（否则双重所有权）");
        Check(!SegmentContains(hdr, "RecipeSlotMap::CloseResult CloseAll(", "\n        }",
                               "files.DetachByValue("),
              "RC-2 CloseAll 不得前向逐条摘（erase 左移跳项 → 残留双份释放）");
        Check(!SegmentContains(hdr, "RecipeSlotMap::CloseResult CloseAll(", "\n        }",
                               "slot_map.InvalidateAll()"),
              "RC-2 清理不得再用会丢弃载荷的 InvalidateAll");

        Check(!SegmentContains(hdr, "bool Clear()", "\n        }", "CloseAll();"),
              "RC-2 Clear 不得走 CloseAll（关闭域会破坏同名重建 R3 / 在途落地 R6）");
        Check(SegmentContains(hdr, "bool Clear()", "\n        }", "files.DetachAll()"),
              "RC-2 Clear 必须先整体断开所有权（否则 delete 与 files.Clear 双份销毁）");
        Check(SegmentContains(hdr, "bool Clear()", "\n        }", "slot_map.InvalidateAll()"),
              "RC-2 Clear 必须失效全部旧身份");
        Check(SegmentContains(hdr, "~MaterialRecipeRegistry()", "\n        }", "CloseAll();"),
              "RC-2 析构必须先做关闭+移交（借用中的按 fail-closed 保留）");
    }
}//namespace

int main(int, char **)
{
    AnsiString hdr;

    if (!ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/MaterialRecipeRegistry.h"), hdr))
    {
        GLogError(u8"TestRecipeConsumers: 读取注册表头文件失败");
        return 9;
    }

    g_phase = 1; TestCloseDefersWhileBorrowed();
    g_phase = 2; TestRegistryContract(hdr);

    if (g_failed == 0)
    {
        GLogInfo(u8"TestRecipeConsumers 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestRecipeConsumers 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);

    {
        AutoDelete<hgl::io::FileOutputStream> fos(
            hgl::io::CreateFileOutputStream(OS_TEXT("TestRecipeConsumers.failures.txt")));

        if (fos)
            fos->Write(g_fail_log.c_str(), static_cast<int64>(g_fail_log.Length()));
    }

    return g_phase;
}

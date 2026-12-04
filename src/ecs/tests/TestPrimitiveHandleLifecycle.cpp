// TestPrimitiveHandleLifecycle.cpp —— P2-2：图元资产引用从裸指针迁到代际句柄
//
// 判据分两类：
//   1) 结构契约（编译期）：`GeometryData` 的跨帧身份是 `PrimitiveHandle`；
//      `GetPrimitiveAsset()` 仍是唯一读取入口（返回解析结果，不缓存裸指针）。
//   2) 失效行为（运行期，无需设备）：
//      · 内联资产（示例里成员自持的 `PrimitiveAsset`）语义必须与改造前**完全一致**；
//      · 有句柄但**没有注册表可解析**时必须返回 nullptr —— 这正是 fail-closed：
//        宁可不画，也不拿一个无法证明有效的指针去解引用。
//
// 运行：`TestPrimitiveHandleLifecycle`，退出码 0 = 全部通过。

#include <hgl/ecs/components/GeometryData.h>
#include <hgl/graph/asset/PrimitiveAssetRegistry.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestPrimitiveHandleLifecycle 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── 结构契约（编译期）────────────────────────────────────────────────
    static_assert(std::is_same_v<decltype(((const GeometryData *)nullptr)->GetPrimitiveHandle()),
                                 PrimitiveHandle>,
                  "P2-2 GeometryData 对外的资产身份必须是 PrimitiveHandle");

    static_assert(!std::is_pointer_v<decltype(((const GeometryData *)nullptr)->GetPrimitiveHandle())>,
                  "P2-2 资产身份不得再以裸指针形式暴露");

    static_assert(std::is_same_v<decltype(((const GeometryData *)nullptr)->GetPrimitiveAsset()),
                                 const hgl::graph::PrimitiveAsset *>,
                  "P2-2 GetPrimitiveAsset 仍是唯一读取入口（返回解析结果）");

    static_assert(PrimitiveHandle::Kind == ResourceKind::Primitive,
                  "P2-2 PrimitiveHandle 的 kind 必须是 Primitive");

    // ── 内联资产：语义必须与改造前一致 ───────────────────────────────────
    void TestInlineAssetPath()
    {
        // 无 owner/context ⇒ 只能是内联资产路径（示例的绝大多数用法）。
        hgl::graph::PrimitiveAsset asset;

        GeometryData data;

        Check(nullptr == data.GetPrimitiveAsset(), "P2-2 新组件不得有资产");
        Check(!data.GetPrimitiveHandle().IsValid(), "P2-2 新组件的句柄必须无效");

        data.SetPrimitiveAsset(&asset);
        Check(data.GetPrimitiveAsset() == &asset, "P2-2 内联资产必须原样可读");
        Check(!data.GetPrimitiveHandle().IsValid(), "P2-2 内联资产不得产生句柄");

        data.ClearPrimitiveAsset();
        Check(nullptr == data.GetPrimitiveAsset(), "P2-2 解绑后必须读不到资产");
        Check(!data.GetPrimitiveHandle().IsValid(), "P2-2 解绑后句柄必须仍无效");
    }

    // ── 句柄路径：没有可解析的注册表时必须 fail-closed ────────────────────
    void TestHandleWithoutRegistryFailsClosed()
    {
        GeometryData data;

        const PrimitiveHandle handle = PrimitiveHandle::Make(0x7FFFFFFF, PrimitiveHandle::SlotRef{2, 5});
        data.SetPrimitiveAssetHandle(handle);

        Check(data.GetPrimitiveHandle() == handle, "P2-2 显式设置的句柄必须原样保存");

        // 关键判据：拿不到注册表 ⇒ 无法证明句柄仍有效 ⇒ 必须返回 nullptr。
        // 若这里返回非空，说明实现里回退到了某个缓存的裸指针（悬空风险回来了）。
        Check(nullptr == data.GetPrimitiveAsset(),
              "P2-2 无注册表可解析时必须返回 nullptr（fail-closed，不得回退到缓存指针）");

        data.ClearPrimitiveAsset();
        Check(!data.GetPrimitiveHandle().IsValid(), "P2-2 清除必须同时清空句柄");
    }

    // ── 注册表句柄机制 ───────────────────────────────────────────────────
    void TestRegistryHandleMechanics()
    {
        hgl::graph::PrimitiveAssetRegistry registry;

        Check(0 == registry.GetCount(), "P2-2 新注册表必须为空");

        hgl::graph::PrimitiveAsset foreign;

        Check(!registry.HandleOf(nullptr).IsValid(), "P2-2 空指针反查必须无效");
        Check(!registry.HandleOf(&foreign).IsValid(), "P2-2 表外资产反查必须无效");
        Check(nullptr == registry.Resolve(PrimitiveHandle::Make(0x7FFFFFFF, PrimitiveHandle::SlotRef{0, 1})),
              "P2-2 空表必须拒绝解析（不存在凭空有效的句柄）");
        Check(1u == registry.GetHandleStats().stale_resolve_count,
              "P2-2 失败解析必须计入失配拦截");

        registry.Clear(); // 空表 Clear 必须安全（关闭路径会走到）
        Check(0 == registry.GetCount(), "P2-2 空表 Clear 后仍为空");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestPrimitiveHandleLifecycle"));

    TestInlineAssetPath();
    TestHandleWithoutRegistryFailsClosed();
    TestRegistryHandleMechanics();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestPrimitiveHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestPrimitiveHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}

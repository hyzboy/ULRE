// TestTextureHandleLifecycle.cpp —— P2-1：纹理资产引用从裸指针迁到代际句柄
//
// 判据分两类，缺一不可：
//   1) **结构契约**（编译期）：`Sprite2DComponent` 不再暴露裸 `Texture*` /
//      `TextureAsset*` 的取值入口，覆盖纹理的唯一载体是 `TextureHandle`。
//      结构契约必须编译期钉死 —— 否则一次"顺手加个 getter"就能把悬空风险放回来。
//   2) **失效行为**（运行期）：句柄表释放/换代后 `ResolveAsset()` 必须返回 nullptr，
//      消费方因此 fail-closed。这条不需要设备：空表本身就是"全部句柄失效"的状态。
//
// 运行：`TestTextureHandleLifecycle`，退出码 0 = 全部通过。

#include <hgl/ecs/components/Sprite2DComponent.h>
#include <hgl/graph/module/TextureAssetTable.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>

using namespace hgl;
using namespace hgl::graph;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestTextureHandleLifecycle 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── 结构契约（编译期）────────────────────────────────────────────────
    static_assert(std::is_same_v<decltype(((ecs::Sprite2DComponent *)nullptr)->GetTextureHandle()),
                                 TextureHandle>,
                  "P2-1 Sprite2DComponent 的覆盖纹理必须只以 TextureHandle 形式暴露");

    static_assert(std::is_same_v<decltype(ecs::Sprite2DComponent::texture_handle), TextureHandle>,
                  "P2-1 Sprite2DComponent::texture_handle 必须是 TextureHandle");

    static_assert(!std::is_pointer_v<decltype(ecs::Sprite2DComponent::texture_handle)>,
                  "P2-1 覆盖纹理不得再以裸指针持有");

    // ── 失效行为（运行期）────────────────────────────────────────────────
    void TestEmptyTableResolvesNothing()
    {
        // owner 可为 nullptr：本用例不创建任何资产，只验证"解析入口不会凭空成功"。
        TextureAssetTable table(nullptr);

        Check(0 == table.GetAssets().GetCount(), "P2-1 新表必须为空");

        const TextureHandle made_up = TextureHandle::Make(0x7FFFFFFF, TextureHandle::SlotRef{0, 1});
        Check(nullptr == table.ResolveAsset(made_up), "P2-1 空表必须拒绝解析（不存在凭空有效的句柄）");
        Check(1u == table.GetHandleStats().stale_resolve_count, "P2-1 失败解析必须计入失配拦截");

        Check(!table.HandleOf(nullptr).IsValid(), "P2-1 空指针反查必须得到无效句柄");
        Check(!table.HandleOf(reinterpret_cast<const TextureAsset *>(0x1)).IsValid(),
              "P2-1 表外资产反查必须得到无效句柄");

        Check(0u == table.GetHandleStats().slot_count, "P2-1 未登记资产时不得占用槽位");

        table.ReleaseAll(); // 空表释放必须安全（关闭路径会走到）
        Check(0 == table.GetAssets().GetCount(), "P2-1 空表 ReleaseAll 后仍为空");
    }

    void TestComponentSetterSemantics()
    {
        ecs::Sprite2DComponent sprite;

        Check(!sprite.HasTextureOverride(), "P2-1 初始状态不得声称有覆盖");
        Check(!sprite.GetTextureHandle().IsValid(), "P2-1 初始句柄必须无效");

        const TextureHandle h = TextureHandle::Make(0x7FFFFFFF, TextureHandle::SlotRef{3, 7});

        sprite.SetTextureHandle(h);
        Check(sprite.GetTextureHandle() == h, "P2-1 设置的句柄必须原样保存");
        Check(sprite.HasTextureOverride(), "P2-1 有效句柄必须被识别为覆盖");
        Check(1u == sprite.texture_generation, "P2-1 设置句柄必须递增授权代");

        sprite.SetTextureHandle(h);
        Check(1u == sprite.texture_generation, "P2-1 重复设置同一句柄不得递增授权代（避免重复下发）");

        const TextureHandle h2 = TextureHandle::Make(0x7FFFFFFF, TextureHandle::SlotRef{4, 7});
        sprite.SetTextureHandle(h2);
        Check(2u == sprite.texture_generation, "P2-1 换句柄必须递增授权代");

        sprite.ClearTextureOverride();
        Check(!sprite.GetTextureHandle().IsValid(), "P2-1 清除后句柄必须无效");
        Check(!sprite.HasTextureOverride(), "P2-1 清除后不得声称有覆盖");
        Check(3u == sprite.texture_generation, "P2-1 清除必须递增授权代（停止后续下发）");

        sprite.ClearTextureOverride();
        Check(3u == sprite.texture_generation, "P2-1 空清除不得递增授权代");
    }

    void TestUriClearsHandle()
    {
        ecs::Sprite2DComponent sprite;

        const TextureHandle h = TextureHandle::Make(0x7FFFFFFF, TextureHandle::SlotRef{5, 1});
        sprite.SetTextureHandle(h);

        // 切到 URI 路径：句柄必须被清掉（两条来源互斥，不允许同时生效）。
        sprite.SetTextureURI(OS_TEXT("res/image/PeachHouse.Tex2D"));

        Check(!sprite.GetTextureHandle().IsValid(), "P2-1 设置 URI 必须清空句柄（两条来源互斥）");
        Check(sprite.HasTextureOverride(), "P2-1 URI 本身也是覆盖意图");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextureHandleLifecycle"));

    TestEmptyTableResolvesNothing();
    TestComponentSetterSemantics();
    TestUriClearsHandle();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestTextureHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestTextureHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}

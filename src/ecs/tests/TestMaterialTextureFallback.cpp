#include<hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

/**
 * 判据：**必需纹理**的就绪结论（`EvaluateRequiredTextureReadiness`）。
 *
 * 为什么值得单独立测：这条规则写错的后果极不对称 ——
 *
 * | 规则写错 | 现场表现 |
 * |----------|----------|
 * | `LoadFailed` 仍算「在途」 | 一个坏贴图 ⇒ 整个图元**永久消失**，画面只少一块，没有任何提示 |
 * | `Loading` 也算「失败」 | 图元用句柄 0 占位**先画出来**，贴图到位后不会自动变好（材质链已 clean） |
 *
 * 而 `TextureStreamingSystem` 对 `LoadFailed` **不自动重试**（坏文件每帧重读只会刷屏），
 * 所以「永久失败」在现场确实是终态，必须由渲染门禁显式降级为「当它不在」，
 * 交给 GLSL 侧 `SampleOptional()` / `if (handle == 0u)` 的 fallback 兜底。
 *
 * 本文件不碰设备：`SetupFromTexture()` 只做状态置位、不解引用纹理指针，因此用一个
 * **哨兵指针**就能造出 `Resident` 句柄；`MarkAsyncRequested()` / `FailAsyncLoad()`
 * 同样只改状态机。
 */

static int g_fail = 0;

#define EXPECT(cond)                                                            \
    do                                                                          \
    {                                                                           \
        if (!(cond))                                                            \
        {                                                                       \
            GLogError(u8"判据失败：%s（%s:%d）", #cond, __FILE__, __LINE__);    \
            ++g_fail;                                                           \
        }                                                                       \
    } while (0)

namespace
{
    using namespace hgl;
    using namespace hgl::ecs;

    using TextureTable = hgl::scene::TextureManager;

    /// 只用作「句柄已就绪」的标记值：没有任何代码路径会解引用它
    /// （`IsReady()`/`GetTexture()` 只比较与返回指针）。
    ::hgl::render::vulkan::Texture *const kReadySentinel = reinterpret_cast<::hgl::render::vulkan::Texture *>(uintptr_t(1));

    // T3a：授权记录只存 `TextureHandle`，因此样本必须**真的登记在表里**才有身份。
    // 表拥有资产，用例只经句柄借用 —— 这也顺带钉住「跨帧身份唯一来源是句柄表」。

    /// 造一个**只有来源、尚未加载**的句柄（`MetaOnly`）
    TextureHandle MakeMetaOnly(TextureTable &textures,
                               const os_char *uri = OS_TEXT("texfile:missing.Tex2D"))
    {
        return textures.CreateTextureAsset(OSString(uri), false);
    }

    /// 造一个**已就绪**的句柄（`Resident`）
    TextureHandle MakeReady(TextureTable &textures)
    {
        return textures.WrapTextureAsset(kReadySentinel);
    }

    /// 造一个**在途**的句柄（`Loading`）
    TextureHandle MakeLoading(TextureTable &textures,
                              const os_char *uri = OS_TEXT("texfile:loading.Tex2D"))
    {
        const TextureHandle handle = MakeMetaOnly(textures, uri);
        if (scene::TextureAsset *asset = textures.ResolveTextureAsset(handle))
            asset->MarkAsyncRequested(1);
        return handle;
    }

    /// 造一个**永久失败**的句柄（`LoadFailed`，流送系统不会重试）
    TextureHandle MakeFailed(TextureTable &textures,
                             const os_char *uri = OS_TEXT("texfile:failed.Tex2D"))
    {
        const TextureHandle handle = MakeMetaOnly(textures, uri);
        if (scene::TextureAsset *asset = textures.ResolveTextureAsset(handle))
            asset->FailAsyncLoad("判据构造的失败样本");
        return handle;
    }

    MaterialTextureAuthoringResource Bind(TextureHandle texture,
                                         bool required)
    {
        MaterialTextureAuthoringResource resource;
        resource.texture  = texture;
        resource.required = required;
        return resource;
    }

    using Readiness = RequiredTextureReadiness;

    // ── 判据 1：没有旁表条目 / 条目为空 ⇒ 无必需纹理可等 ──────────────────

    void TestNoResources()
    {
        TextureTable textures(nullptr);

        // 无水材质 / 无授权资源：不该把图元钉死。
        EXPECT(EvaluateRequiredTextureReadiness(nullptr, &textures) == Readiness::Ready);

        MaterialData empty_entry;
        EXPECT(EvaluateRequiredTextureReadiness(&empty_entry, &textures) == Readiness::Ready);
    }

    // ── 判据 2：单个条目的三种结论 ────────────────────────────────────────

    void TestSingleResource()
    {
        TextureTable textures(nullptr);

        const TextureHandle meta_only = MakeMetaOnly(textures);
        const TextureHandle ready     = MakeReady(textures);
        const TextureHandle failed    = MakeFailed(textures);

        // 前提自检：造出来的样本确实是三种状态，否则后面全是空测。
        const scene::TextureAsset *meta_asset = textures.ResolveTextureAsset(meta_only);
        const scene::TextureAsset *ready_asset = textures.ResolveTextureAsset(ready);
        const scene::TextureAsset *failed_asset = textures.ResolveTextureAsset(failed);

        EXPECT(meta_asset && !meta_asset->IsReady()
            && meta_asset->GetPayloadState() == PayloadState::MetaOnly);
        EXPECT(ready_asset && ready_asset->IsReady());
        EXPECT(failed_asset && !failed_asset->IsReady()
            && failed_asset->GetPayloadState() == PayloadState::LoadFailed);

        {
            MaterialData entry;
            entry.named_texture_resources.Add(AnsiString("base_color"), Bind(meta_only, true));

            // 已声明来源但还没读到 ⇒ 等它，本帧不渲染（这是原语义，不能退化成占位）。
            EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Pending);
        }

        {
            MaterialData entry;
            entry.named_texture_resources.Add(AnsiString("base_color"), Bind(ready, true));
            EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Ready);
        }

        {
            MaterialData entry;
            entry.named_texture_resources.Add(AnsiString("base_color"), Bind(failed, true));

            // 核心判据：终态失败 ⇒ 降级占位保底，而不是永久阻断。
            EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Degraded);
        }

        {
            // 非必需（optional）不参与门禁：失败与否都算 Ready。
            MaterialData entry;
            entry.named_texture_resources.Add(AnsiString("detail"), Bind(failed, false));
            EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Ready);
        }

        {
            // 空条目（无有效句柄）：本来就收集不到绑定，不该影响门禁。
            MaterialData entry;
            entry.named_texture_resources.Add(AnsiString("ghost"), Bind(TextureHandle{}, true));
            EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Ready);
        }

        {
            // 跨表句柄（另一份管理器签发）⇒ 本表解析失败。这条钉住 T3a 的核心：
            // 身份只在**签发它的表**内有意义，解析失败必须 fail-closed，不能当成「已就绪」。
            TextureTable other(nullptr);
            const TextureHandle foreign = MakeMetaOnly(other);

            MaterialData entry;
            entry.named_texture_resources.Add(AnsiString("blank"), Bind(foreign, true));

            EXPECT(textures.ResolveTextureAsset(foreign) == nullptr);
            EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Ready);
        }
    }

    // ── 判据 3：多条目时「在途」优先于「失败」 ────────────────────────────

    void TestMixedResources()
    {
        TextureTable textures(nullptr);

        const TextureHandle loading  = MakeLoading(textures);
        const TextureHandle failed_a = MakeFailed(textures, OS_TEXT("texfile:failed_a.Tex2D"));
        const TextureHandle failed_b = MakeFailed(textures, OS_TEXT("texfile:failed_b.Tex2D"));
        const TextureHandle ready    = MakeReady(textures);

        const scene::TextureAsset *loading_asset = textures.ResolveTextureAsset(loading);
        EXPECT(loading_asset && loading_asset->GetPayloadState() == PayloadState::Loading);

        {
            // 一张失败挂在另一张在途上：仍应等 —— 在途那张可能马上就好，
            // 现在就画出来会在它到位后继续用旧占位（材质链已 clean，不会自动重算）。
            MaterialData entry;
            entry.named_texture_resources.Add(AnsiString("base_color"), Bind(failed_a, true));
            entry.named_texture_resources.Add(AnsiString("normal"),     Bind(loading,  true));
            EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Pending);
        }

        {
            // 全部有结论、且至少一张失败 ⇒ 降级。
            MaterialData entry;
            entry.named_texture_resources.Add(AnsiString("base_color"), Bind(failed_a, true));
            entry.named_texture_resources.Add(AnsiString("normal"),     Bind(failed_b, true));
            EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Degraded);
        }

        {
            // 失败 + 就绪（无在途）⇒ 仍是降级，不是 Ready：不能让失败被就绪掩盖掉。
            MaterialData entry;
            entry.named_texture_resources.Add(AnsiString("base_color"), Bind(failed_a, true));
            entry.named_texture_resources.Add(AnsiString("normal"),     Bind(ready,    true));
            EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Degraded);
        }

        {
            // 非必需的失败不得把整体拖进 Degraded。
            MaterialData entry;
            entry.named_texture_resources.Add(AnsiString("base_color"), Bind(ready,    true));
            entry.named_texture_resources.Add(AnsiString("detail"),     Bind(failed_a, false));
            EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Ready);
        }
    }

    // ── 判据 4：状态迁移后结论必须跟着变（不得缓存） ──────────────────────

    void TestStateTransitions()
    {
        TextureTable textures(nullptr);
        const TextureHandle handle = MakeMetaOnly(textures);

        MaterialData entry;
        entry.named_texture_resources.Add(AnsiString("base_color"), Bind(handle, true));

        EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Pending);

        scene::TextureAsset *asset = textures.ResolveTextureAsset(handle);
        EXPECT(asset != nullptr);
        if (!asset)
            return;

        asset->MarkAsyncRequested(7);
        EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Pending);

        asset->FailAsyncLoad("判据构造的失败样本");
        EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Degraded);

        // 失败后被外部重试并成功（`LoadFailed` 只是流送系统「不自动重试」，
        // 不是「不可重试」）⇒ 门禁必须立刻回到 Ready。
        EXPECT(asset->CommitAsyncTexture(kReadySentinel));
        EXPECT(EvaluateRequiredTextureReadiness(&entry, &textures) == Readiness::Ready);
    }

    // 包装纹理没有 source_path：空 U8String/OSString 的 c_str() 为 nullptr，
    // 失败日志不得把空指针交给 std::format（否则触发 CRT invalid-parameter 快速失败）。
    void TestWrappedAssetEmptyPathFailure()
    {
        TextureTable textures(nullptr);
        scene::TextureAsset *asset = textures.ResolveTextureAsset(MakeReady(textures));
        EXPECT(asset != nullptr);
        if (!asset)
            return;

        EXPECT(asset->GetFilename().IsEmpty());
        asset->FailAsyncLoad("wrapped texture failure with empty source path");
        EXPECT(!asset->IsReady() && asset->GetPayloadState() == PayloadState::LoadFailed);
        asset->FailAsyncLoadPreservingTexture("wrapped texture partial failure with empty source path");
        EXPECT(!asset->IsContentReady() && asset->GetPayloadState() == PayloadState::LoadFailed);

        EXPECT(asset->CommitAsyncTexture(kReadySentinel));
        EXPECT(asset->IsReady());
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestMaterialTextureFallback"));

    TestNoResources();
    TestSingleResource();
    TestMixedResources();
    TestStateTransitions();
    TestWrappedAssetEmptyPathFailure();

    if (g_fail != 0)
    {
        GLogError(u8"TestMaterialTextureFallback：%d 项判据失败", g_fail);
        return 1;
    }

    GLogInfo(u8"TestMaterialTextureFallback：全部判据通过");
    return 0;
}

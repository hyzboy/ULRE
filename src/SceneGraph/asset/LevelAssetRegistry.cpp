#include <hgl/graph/asset/LevelAssetRegistry.h>
#include <hgl/graph/asset/LevelAssetFile.h>
#include <hgl/asset/LoadedFile.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>

DEFINE_LOGGER_MODULE(LevelAssetRegistry)
USE_MODULE_LOGGER(LevelAssetRegistry)

namespace hgl::graph
{
    LevelAssetRegistry::LevelAssetRegistry()
    {
        // 独立注册域：同类型的两张表（或表销毁后重建）必须得到不同身份，
        // 否则跨表旧句柄会静默命中新表的对象。
        slot_map.BindDomain(
            GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Level)));
    }

    LevelAssetRegistry::~LevelAssetRegistry()
    {
        closing = true;

        // 析构没有"下一次重试"：借用未归时**绝不能**走 `assets.Clear()`（那会
        // delete 借用者手上的载荷）。这里先让身份失效，再把载荷从拥有型容器摘出；
        // 有借用 ⇒ 保留内存不销毁（O1 = leak_and_report），无借用 ⇒ 正常销毁。
        const uint32 borrowed = slot_map.GetStats().borrowed_count;

        slot_map.InvalidateAll();

        while (assets.GetCount() > 0)
        {
            LevelAsset *const asset = assets.DetachAt(assets.GetCount() - 1);

            if (!asset)
                continue;

            if (borrowed == 0)
                delete asset;
        }

        if (borrowed != 0)
        {
            MLogError(LevelAssetRegistry,
                      "析构时仍有 %u 份关卡定义被借用：定义按残留保留（不销毁），"
                      "旧句柄已失效", borrowed);
        }

        // 定义表消失后，任何仍被别处持有的 LevelHandle 都必须确定解析失败。
        slot_map.CloseDomain();
    }

    LevelAsset *LevelAssetRegistry::FindByResourceKey(
        const OSString &resource_key) const
    {
        if (resource_key.IsEmpty())
            return nullptr;

        for (LevelAsset *asset : assets)
            if (asset && asset->resource_key == resource_key)
                return asset;

        return nullptr;
    }

    LevelAsset *LevelAssetRegistry::FindByFilename(const OSString &filename) const
    {
        return FindByResourceKey(MakeLoadedFileKey(filename));
    }

    LevelHandle LevelAssetRegistry::GetOrLoadHandle(const OSString &filename)
    {
        // R2-a：关闭准入后不得再装载/发身份，否则会在关闭途中重新长出定义。
        if (closing)
        {
            MLogError(LevelAssetRegistry, "GetOrLoadHandle 被拒绝：定义表已进入关闭准入");
            return LevelHandle();
        }

        if (filename.IsEmpty())
        {
            MLogError(LevelAssetRegistry, "GetOrLoad received an empty filename");
            return LevelHandle();
        }

        const OSString resource_key = MakeLoadedFileKey(filename);

        // 已缓存：返回**缓存条目的身份**，不凭空发新身份。
        if (LevelAsset *cached = FindByResourceKey(resource_key))
            return slot_map.FindHandle(cached);

        LevelAsset *asset = assets.Create();
        if (!asset)
            return LevelHandle();

        if (!LoadLevelSpecFromFile(filename, asset->spec))
        {
            assets.DeleteAt(assets.GetCount() - 1);
            return LevelHandle();
        }

        asset->filename     = filename;
        asset->resource_key = resource_key;

        const LevelHandle handle = slot_map.Acquire(asset);

        if (!handle.IsValid())
        {
            // 身份发不出来 ⇒ 定义不得留在表里（否则出现「表里有、句柄没有」的半状态）。
            assets.DeleteAt(assets.GetCount() - 1);
            return LevelHandle();
        }

        return handle;
    }

    LevelAsset *LevelAssetRegistry::GetOrLoad(const OSString &filename)
    {
        const LevelHandle handle = GetOrLoadHandle(filename);

        if (!handle.IsValid())
            return nullptr;

        // 同步用法：裸指针只在本次调用内有效（跨帧请执句柄 + BorrowLevel）。
        return slot_map.PeekForDiagnostics(handle);
    }

    LevelAssetRegistry::ClearResult LevelAssetRegistry::Clear()
    {
        // 借用期内**不得**释放载荷：借用者拿到的是 `assets` 里的对象地址。
        // fail-closed —— 原样保留（身份、定义都不动），并让调用方拿到可判定的结论。
        const uint32 borrowed = slot_map.GetStats().borrowed_count;

        if (borrowed != 0)
        {
            MLogError(LevelAssetRegistry,
                      "Clear 被拒绝：仍有 %u 份关卡定义被借用（保留定义，待归还后重试）",
                      borrowed);
            return ClearResult::BlockedBorrowed;
        }

        slot_map.InvalidateAll();
        assets.Clear();

        return ClearResult::Cleared;
    }
}

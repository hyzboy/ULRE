// LevelAssetRegistry.h — 规格化场景（`LevelSpec`）的句柄表
//
// ── 名字里为什么要带 Spec ────────────────────────────────────────────────────
//
// 引擎里有两种「场景」，彼此不共享任何格式，也不共享加载路径：
//
// | | 本文件的 `LevelAsset` | `ModelAsset`（`ModelAsset.h`） |
// |---|---|---|
// | 数据来源 | 手写/生成的 `LevelSpec`（TOML 或 FlatBuffers） | MDL4 GUID 二进制模型包（`.model` MiniPack） |
// | 内容 | 节点名 + 材质参数 + 按名字引用几何/配方 | 节点/TRS/描述表与资产 GUID，几何独立存储 |
// | 加载形态 | 同步解析（纯文本/小二进制） | 异步流送（读盘在后台，GPU 在主线程） |
// | 实例化 | `LevelLoader::Instantiate` → `LevelInstance` | `StaticMeshModelInstance` → `PrimitiveAsset` |
//
// 两者都是「场景资产」，但「场景资产」这个名字只能给一个类，因此骨架更轻、
// 只是规格书的那一种让出名字，明确叫 `LevelAsset`。

#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/scene/assets/LevelSpec.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/type/ManagedArray.h>

namespace hgl::scene
{
    class LevelAsset
    {
        OSString filename;
        OSString resource_key;
        LevelSpec spec;

        friend class LevelAssetRegistry;

    public:
        const OSString &GetFilename() const { return filename; }
        const OSString &GetResourceKey() const { return resource_key; }
        const LevelSpec &GetSpec() const { return spec; }
    };

    /**
     * 关卡定义表（c51）。
     *
     * 定义是纯 CPU 的 `LevelSpec`，因此只做**轻量身份层**（代际句柄 + 短借用），
     * 不接重型 GPU 依赖图：
     *   · `GetOrLoadHandle()` 是跨帧持有定义的唯一入口；
     *   · `LevelLoader::Instantiate(handle, ...)` 在实例化期间借用定义，
     *     结束后自动归还 —— 定义被卸载/清表后旧句柄确定解析失败；
     *   · `GetOrLoad()` 保留给同一次调用内的同步用法（不得跨帧保存返回值）。
     */
    class LevelAssetRegistry
    {
    public:

        using HandleSlotMap = GenerationalSlotMap<LevelTag, LevelAsset>;
        using LevelAssetBorrow = ResourceBorrow<LevelTag, LevelAsset>;

        /**
         * 清表结论（R2-a）。
         *
         * 旧实现是 `void`：借用未归时直接 `return`，调用方无从得知，宿主继续关闭，
         * 随后本表析构把 `assets` 里的载荷 delete 掉 —— 借用者手上的指针当场悬垂。
         */
        enum class ClearResult : uint8_t
        {
            Cleared = 0,        ///< 定义已全部清空、身份已失效
            BlockedBorrowed     ///< 仍有借用未归还：**一个字节都没动**，可重试
        };

    private:

        ManagedArray<LevelAsset> assets;
        HandleSlotMap            slot_map;

        /// 关闭准入：置位后拒绝新借用/新装载（已持有借用仍可读完）。
        bool                     closing = false;

        LevelAsset *FindByResourceKey(const OSString &resource_key) const;

    public:
        LevelAssetRegistry();
        ~LevelAssetRegistry();

        LevelAssetRegistry(const LevelAssetRegistry &) = delete;
        LevelAssetRegistry &operator=(const LevelAssetRegistry &) = delete;

        /// 同步取（无则同步装载）；返回的裸指针只在本次调用内有效。
        LevelAsset *GetOrLoad(const OSString &filename);
        LevelAsset *FindByFilename(const OSString &filename) const;

        /// 取身份（无则同步装载）。跨帧持有必须用它。
        LevelHandle GetOrLoadHandle(const OSString &filename);

        /// 实例化期间的短借用；句柄失效 / 已进入关闭准入 ⇒ 空借用。
        LevelAssetBorrow BorrowLevel(const LevelHandle handle)
        {
            if (closing)
                return LevelAssetBorrow();

            return LevelAssetBorrow::Borrow(slot_map, handle);
        }

        LevelHandle HandleOf(const LevelAsset *asset) const
        {
            return slot_map.FindHandle(asset);
        }

        bool IsLevelHandleAlive(const LevelHandle handle) const
        {
            return slot_map.IsAlive(handle);
        }

        int GetCount() const { return assets.GetCount(); }

        /**
         * 关闭准入（幂等）：此后拒绝新的 `GetOrLoad*` 与 `BorrowLevel`。
         *
         * 已持有的借用不受影响 —— 借用是 CPU 端 RAII，必须在它归还之后再清表。
         */
        void BeginClose() { closing = true; }
        bool IsClosing() const { return closing; }

        /// 仍有未归还借用的数量（关闭报告/诊断用）。
        uint32 BorrowedCount() const { return slot_map.GetStats().borrowed_count; }

        /// 清空定义。仍有借用时**拒绝并原样保留**（fail-closed：不得在借用期释放载荷）。
        ClearResult Clear();

        HandleSlotMap::Stats GetHandleStats() const { return slot_map.GetStats(); }
    };
}

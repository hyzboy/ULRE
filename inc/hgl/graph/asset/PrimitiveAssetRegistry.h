#pragma once

#include <hgl/graph/asset/PrimitiveAsset.h>
#include <hgl/graph/asset/PrimitiveAssetSpec.h>
#include <hgl/graph/core/AssetAdmissionGate.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/ValueArray.h>

namespace hgl
{
    namespace graph
    {
        class GeometryAssetRegistry;
    }

    namespace graph::mtl
    {
        class MaterialRecipeRegistry;
    }
}

namespace hgl::graph
{
    /**
     * 图元资产注册器 —— 「几何 + 材质配方」绑定结果的**唯一真值**。
     *
     * 它刻意不做解析，只做**装配**：几何来自 `GeometryAssetRegistry`（按路径/规约，
     * 该给的 GPU 资源由几何句柄自己负责异步就绪），配方来自 `MaterialRecipeRegistry`
     * （按名）。于是同一份几何或配方可以被任意多个图元资产共享，各自只是一份
     * 「指向谁的指针数组」。
     *
     * 所有权与生命周期：
     * - 本表拥有 `PrimitiveAsset` 及其变体数组；
     * - 表里的几何/配方指针都是**裸观察指针**，指向两个注册器 —— 因此本表必须在
     *   那两个注册器清空之前清空（`GraphicsContext::Shutdown` 里顺序已保证）。
     *
     * 线程约定：只在主线程使用（首次装配可能触发几何创建）。
     */
    class PrimitiveAssetRegistry : public AssetAdmissionGate
    {
    private:
        struct Entry
        {
            PrimitiveAsset                  asset;      ///<对外可见的绑定
            hgl::ValueArray<PrimitiveVariant> variants; ///<变体存储(asset 里存的是本数组的裸指针)
            OSString                        source_path;///<来源 `.primitive.toml`(可为空)
            U8String                        resource_id;
        };

        GeometryAssetRegistry *                 geometry_registry = nullptr;
        hgl::graph::mtl::MaterialRecipeRegistry *recipe_registry = nullptr;

        hgl::ValueArray<Entry *> entries;

        /// 代际句柄槽表（P2-2）：跨帧引用图元资产必须持句柄，不得持裸指针。
        GenerationalSlotMap<PrimitiveAssetTag, PrimitiveAsset> slot_map;

    private:

        Entry *FindEntry(const U8String &resource_id)const;

        /// 统一入表点：维护 `entries` 与句柄槽表的一致性（禁止两处各加一次）
        ///
        /// 两阶段登记（rh2-registry-commit）：身份预留 + 提交全部成功后才入表。
        /// 返回 false ⇒ 条目没有入表也没有句柄，所有权仍在调用方手里。
        bool RegisterEntry(Entry *entry);

        /// 把规约装配成一条 Entry（几何 + 配方全部解析成功才算数）
        Entry *BuildEntry(const PrimitiveAssetSpec &spec,const U8String &resource_id);

    public:

        PrimitiveAssetRegistry()
        {
            // R1：本注册器是一个独立的注册域（跨表/重建后身份必须可区分）。
            slot_map.BindDomain(
                GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Primitive)));
        }
        ~PrimitiveAssetRegistry();

        PrimitiveAssetRegistry(const PrimitiveAssetRegistry &)=delete;
        PrimitiveAssetRegistry &operator=(const PrimitiveAssetRegistry &)=delete;

    public:

        void SetSources(GeometryAssetRegistry *geo,
                        hgl::graph::mtl::MaterialRecipeRegistry *recipe)
        {
            geometry_registry=geo;
            recipe_registry=recipe;
        }

        bool IsReady()const{return geometry_registry&&recipe_registry;}

    public:     // 装配入口

        /**
         * @brief 按 `*.primitive.toml` 路径取（无则建）。
         *
         * 规约里的 `geometry` 相对路径按**该 TOML 文件所在目录**解析 —— 与
         * `*.recipe.toml` 里纹理路径的约定一致：资产搬到别处不必改内容。
         */
        PrimitiveAsset *GetOrLoad(const OSString &filename);

        /// 按内存规约建（同名去重）。
        PrimitiveAsset *GetOrCreate(const PrimitiveAssetSpec &spec);

    public:     // 查询

        int GetCount()const{return entries.GetCount();}

        /// 按索引取绑定结果（越界返回 nullptr）
        const PrimitiveAsset *GetAt(const int index)const;

        /// 按资源身份查（`prmfile:<path>` / `prm:@<name>`）
        const PrimitiveAsset *FindByUri(const U8String &resource_id)const;

    public:     // 代际句柄（P2-2）
        //
        // 跨帧持有 `const PrimitiveAsset*` 在本表 `Clear()` 后悬空。改为持有
        // `PrimitiveHandle`：`Clear()` 先让全部句柄失效，此后 `Resolve()` 返回
        // nullptr ⇒ 消费方 fail-closed。内联资产（示例里成员自持的 `PrimitiveAsset`）
        // 不走本表，仍由调用方按所有权约定保证寿命，见 `GeometryData` 的说明。

        /// 由句柄解析资产；失效（已 Clear / 设备换代 / 非本表）返回 nullptr。
        PrimitiveAsset *Resolve(const PrimitiveHandle handle)
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        const PrimitiveAsset *Resolve(const PrimitiveHandle handle) const
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        /// 由资产反查句柄；不在表中返回无效句柄。
        PrimitiveHandle HandleOf(const PrimitiveAsset *asset) const
        {
            return slot_map.FindHandle(asset);
        }

        GenerationalSlotMap<PrimitiveAssetTag, PrimitiveAsset>::Stats GetHandleStats() const
        {
            return slot_map.GetStats();
        }

    public:

        void Clear();
    };//class PrimitiveAssetRegistry
}//namespace hgl::graph

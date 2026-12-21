#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

/**
 * 材质数据块资产的 `AssetObject` 外壳与工厂加载器（`AssetType::MaterialData`）。
 *
 * 为什么需要外壳：`MaterialDataBlockAsset` 本身已经是 `AssetObject` 派生，但它是
 * **注册表拥有**的句柄（表负责析构、上传、区间归还）。`AssetFactory` 吐的是
 * `SharedPtr<AssetObject>`，若直接把句柄塞进去就会出现双重所有权（外壳析构时把
 * 注册表里的对象删掉）。所以这里和 `GeometryAssetObject` 采用同一套做法：
 *
 * ```
 * "mtldata:file:res/.../grid.material_data.toml"   // 直连磁盘：写真实文件名
 * "mtldata:pack(res):material/grid"                // 包裹寻址：不写扩展名，由索引裁决 .toml/.fb
 *        ──AssetFactory──▶ MaterialDataBlockObject  （不拥有）
 *                                │
 *                                └─▶ MaterialDataBlockAsset*  ← 注册表持有
 * ```
 *
 * 外壳只转发身份与规约，不管生命周期；`GetMaterialDataBlockAsset()` 才是要
 * 交给渲染侧的句柄（行区间、首行号都在它身上）。
 */

#include <hgl/core/AssetDomainFacade.h>
#include <hgl/asset/AssetFactory.h>
#include <hgl/asset/AssetObject.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockAsset.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>

namespace hgl::mtl
{
    /// `MaterialDataBlockAsset` 的 `AssetObject` 外壳（不拥有载荷，持一份身份 + 份额）
    class MaterialDataBlockObject final : public hgl::asset::AssetObject
    {
    private:

        MaterialDataBlockRegistry *registry = nullptr;  ///<不拥有（由上下文持有）；用前必须过活信标
        uint64                     domain   = 0;        ///<注册域身份（活信标键）
        MaterialDataHandle         handle;              ///<身份（跨帧持有）
        ResourceHolderShare<MaterialDataTag> share;     ///<消费者份额（挡住退休）
        hgl::asset::AssetURI       uri;                 ///<请求时用的原始定位
        AnsiString                 asset_name;

        /// 仍存活的注册表；未登记/已析构 ⇒ nullptr（不解引用旧指针）。
        MaterialDataBlockRegistry *LiveRegistry() const
        {
            if (!registry || domain == 0)
                return nullptr;

            return AssetDomainFacade::Get().Resolve(domain) == registry ? registry : nullptr;
        }

    public:

        /**
         * 取身份 + 份额。
         *
         * 句柄不可解析 / 份额取得失败 ⇒ 返回一个「空外壳」，`IsValid()` 为假；
         * 加载器必须据此返回 `false`，让 `AssetFactory` 走降级路径。
         */
        MaterialDataBlockObject(MaterialDataBlockRegistry *in_registry,
                                const MaterialDataHandle in_handle,
                                const hgl::asset::AssetURI &request_uri)
            : registry(in_registry), handle(in_handle), uri(request_uri)
        {
            if (!registry || !handle.IsValid())
                return;

            domain = registry->GetHandleDomain();

            if (!registry->AcquireShare(handle, share))
                return;

            if (const MaterialDataBlockAsset *asset = registry->Resolve(handle))
                asset_name = asset->GetAssetName();
        }

        ~MaterialDataBlockObject() override = default;

        const hgl::asset::ClassMetaInfo *GetClassMetaInfo() const override;

        const AnsiString &GetAssetName() const override { return asset_name; }

        /// 外壳是否成立（身份 + 份额都在，注册表仍存活，且身份**当前仍可解析**）。
        ///
        /// R6-b：注册表 `Clear()` 之后活信标仍在、份额字段仍真，但载荷已不可解析。
        /// `IsValid()` 必须与 `GetMaterialDataBlockAsset()` 同判据，否则调用方会
        /// 以"有效"为前提解引用空指针。
        bool IsValid() const
        {
            if (!handle.IsValid() || !share.IsValid())
                return false;

            MaterialDataBlockRegistry *live = LiveRegistry();
            return live != nullptr && live->Resolve(handle) != nullptr;
        }

        /// 当次解析取载荷：指针**不得外存**（跨帧请用 `GetHandle()`）
        MaterialDataBlockAsset *GetMaterialDataBlockAsset() const
        {
            MaterialDataBlockRegistry *live = LiveRegistry();
            return live ? live->Resolve(handle) : nullptr;
        }

        const MaterialDataHandle &GetHandle() const { return handle; }

        const hgl::asset::AssetURI &GetURI() const { return uri; }

        /// 已上船才算真能用（`Parsed` 只是数据读进来了）
        bool IsReady() const override
        {
            const MaterialDataBlockAsset *asset = GetMaterialDataBlockAsset();
            return asset && asset->IsUploaded();
        }
    };

    /**
     * 给 `AssetFactory` 装上数据块加载器。
     *
     * `registry` 不拥有，必须比工厂里的注册活得久。传 nullptr 等同
     * `UnregisterMaterialDataBlockAssetLoader()`。
     */
    bool RegisterMaterialDataBlockAssetLoader(MaterialDataBlockRegistry *registry);

    /// 摘掉加载器（之后 `MaterialData` 走 `GenericAssetObject` 降级路径）
    bool UnregisterMaterialDataBlockAssetLoader();
}//namespace hgl::mtl

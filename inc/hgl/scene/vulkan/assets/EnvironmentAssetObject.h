#pragma once

#include<hgl/scene/SceneIncludes.h>

/**
 * 环境资产的 `AssetObject` 外壳与工厂加载器（`AssetType::Environment`）。
 *
 * 遵循与 `GeometryAssetObject`、`MaterialDataBlockObject` 完全一致的轻量适配设计：
 *
 * ```
 * "env:file:res/.../sky.env"
 *        ──AssetFactory──▶ EnvironmentAssetObject  （持一份份额）
 *                                │
 *                                └─▶ EnvironmentHandle  ← 注册表持有载荷
 * ```
 *
 * `AssetObject` 的寿命由调用方决定（可能跨很多帧），所以它是清单里的 `L`
 * （跨帧长期观察）。只存裸指针无法自证「注册表里那份东西还在」—— 这里改持
 * `EnvironmentHandle` + 一份消费者份额（c52b），退休会被这份份额挡住，直到
 * 外壳析构归还。外壳自身仍不拥有载荷。
 */

#include <hgl/core/AssetDomainFacade.h>
#include <hgl/asset/AssetFactory.h>
#include <hgl/asset/AssetObject.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/scene/assets/EnvironmentAsset.h>
#include <hgl/scene/vulkan/assets/EnvironmentAssetRegistry.h>

namespace hgl::scene
{
    /// `EnvironmentAsset` 的 `AssetObject` 外壳（不拥有载荷，持一份身份 + 份额）
    class EnvironmentAssetObject final : public hgl::asset::AssetObject
    {
    private:

        EnvironmentAssetRegistry *registry = nullptr;   ///<不拥有（由系统持有）；用前必须过活信标
        uint64                    domain   = 0;         ///<注册域身份（活信标键）
        EnvironmentHandle         handle;               ///<身份（跨帧持有）
        ResourceHolderShare<EnvironmentTag> share;      ///<消费者份额（挡住退休）
        hgl::asset::AssetURI      uri;                  ///<请求时用的原始定位
        AnsiString                asset_name;

        /// 仍存活的注册表；未登记/已析构 ⇒ nullptr（不解引用旧指针）。
        EnvironmentAssetRegistry *LiveRegistry() const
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
        EnvironmentAssetObject(EnvironmentAssetRegistry *in_registry,
                               const EnvironmentHandle in_handle,
                               const hgl::asset::AssetURI &request_uri)
            : registry(in_registry), handle(in_handle), uri(request_uri)
        {
            if (!registry || !handle.IsValid())
                return;

            domain = registry->GetHandleDomain();

            if (!registry->AcquireShare(handle, share))
                return;

            if (EnvironmentAsset *asset = registry->Resolve(handle))
                asset_name = asset->GetEnvironmentName();
        }

        ~EnvironmentAssetObject() override = default;

        const hgl::asset::ClassMetaInfo *GetClassMetaInfo() const override;

        const AnsiString &GetAssetName() const override { return asset_name; }

        bool Serialize(hgl::serialize::Archive &ar) override
        {
            EnvironmentAsset *asset = GetEnvironmentAsset();
            return asset ? asset->Serialize(ar) : false;
        }

        /// 外壳是否成立（身份 + 份额都在，注册表仍存活，且身份**当前仍可解析**）。
        ///
        /// R6-b：只查 `share.IsValid()` 与活信标不够 —— 注册表 `Clear()` 之后
        /// 活信标仍在、份额字段仍真，载荷却已不可解析。`IsValid()` 与
        /// `GetEnvironmentAsset()` 必须给出同一结论，否则调用方会以"有效"为前提
        /// 解引用一个空指针。
        bool IsValid() const
        {
            if (!handle.IsValid() || !share.IsValid())
                return false;

            EnvironmentAssetRegistry *live = LiveRegistry();
            return live != nullptr && live->Resolve(handle) != nullptr;
        }

        /// 当次解析取载荷：指针**不得外存**（跨帧请用 `GetHandle()`）
        EnvironmentAsset *GetEnvironmentAsset() const
        {
            EnvironmentAssetRegistry *live = LiveRegistry();
            return live ? live->Resolve(handle) : nullptr;
        }

        const EnvironmentHandle &GetHandle() const { return handle; }

        const hgl::asset::AssetURI &GetURI() const { return uri; }
    };

    /**
     * 给 `AssetFactory` 装上环境配置加载器。
     *
     * `registry` 不拥有，必须比工厂里的注册活得久。传 nullptr 等同
     * `UnregisterEnvironmentAssetLoader()`。
     */
    bool RegisterEnvironmentAssetLoader(EnvironmentAssetRegistry *registry);

    /// 摘掉加载器（之后 `Environment` 走 `GenericAssetObject` 降级路径）
    bool UnregisterEnvironmentAssetLoader();
}//namespace hgl::scene

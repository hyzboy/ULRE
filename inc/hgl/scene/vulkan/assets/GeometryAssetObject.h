#pragma once

#include<hgl/scene/SceneIncludes.h>

/**
 * 几何资产的 `AssetObject` 外壳与工厂加载器。
 *
 * ── 为什么要这一层 ────────────────────────────────────────────────────────────
 * `GeometryAsset` 是 GPU 侧句柄（持 `Geometry*`、有流送状态），不是值语义规约，
 * 因此它**不继承** `AssetObject`。但 `AssetFactory` 统一入口只吐出
 * `AssetObjectPtr`，于是这里提供一层薄适配：
 *
 * ```
 * "geo:builtin:cube"  ──AssetFactory──▶  GeometryAssetObject(AssetObject)
 *                                              │ 不拥有 ↓
 *                                        GeometryAsset*  ← 由 GeometryAssetRegistry 持有
 * ```
 *
 * 适配层**不拥有** `GeometryAsset*`：所有权仍在 `GeometryAssetRegistry`，
 * 外壳只是把「注册器里那个句柄」暴露成一个可放进通用容器的东西。
 * 因此外壳析构不会释放 GPU 资源，句柄生命周期由注册器 `Clear()` 决定。
 *
 * ── 加载器的注册时机 ─────────────────────────────────────────────────────────
 * 几何加载需要设备与注册器，所以在 `GraphicsContext::Initialize()` 之后调用
 * `RegisterGeometryAssetLoader()`。在那之前 `AssetFactory` 对 `AssetType::Geometry`
 * 没有加载器 ⇒ 走 `GenericAssetObject` 降级路径（只记 URI），这正好是离线工具
 * 想要的「不建 GPU 资源也能读元数据」。
 */

#include <hgl/asset/AssetFactory.h>
#include <hgl/asset/AssetObject.h>
#include <hgl/core/AssetDomainFacade.h>
#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>

namespace hgl::scene
{
    /**
     * `GeometryAsset` 的 `AssetObject` 外壳（**不拥有**底层句柄）。
     *
     * `GetClassMetaInfo()` 返回生成物里的 `Class_GeometryAssetSpec` —— 让通用工具
     * 知道「这个对象对应哪种规约结构」，从而能用同一张属性表做检查器/diff。
     *
     * 寿命（fix-asset-object-shells）：只持 `GeometryHandle` + 注册域 ID + 活信标，
     * 不再保存裸 `GeometryAsset*`。注册表析构后活信标失效 ⇒ 本外壳一律 fail-closed，
     * 绝不拿悬垂指针调用成员。
     */
    class GeometryAssetObject final : public asset::AssetObject
    {
    private:

        GeometryAssetRegistry * registry = nullptr;   ///<不拥有；用前必须过活信标核对
        GeometryHandle          handle;               ///<身份（跨帧持有）
        uint64                  domain = 0;           ///<注册域身份（活信标键）
        asset::AssetURI         uri;                  ///<请求时用的原始定位
        AnsiString              asset_name;           ///<规约里的 `name`（可空）

        /// 仍存活的注册表；未登记/已析构 ⇒ nullptr（不解引用旧指针）。
        GeometryAssetRegistry * LiveRegistry() const
        {
            if (!registry || domain == 0)
                return nullptr;

            return AssetDomainFacade::Get().Resolve(domain) == registry ? registry : nullptr;
        }

    public:

        GeometryAssetObject(GeometryAssetRegistry *in_registry,
                            const GeometryHandle in_handle,
                            const asset::AssetURI &request_uri)
            : registry(in_registry), handle(in_handle), uri(request_uri)
        {
            if (!registry || !handle.IsValid())
                return;

            domain = registry->GetHandleDomain();

            if (const GeometryAsset *asset = registry->PeekGeometryAsset(handle))
                asset_name = asset->GetSpec().name;
        }

        ~GeometryAssetObject() override = default;

        const asset::ClassMetaInfo *GetClassMetaInfo() const override;

        const AnsiString &GetAssetName() const override { return asset_name; }

        /// 底层 GPU 句柄（不拥有；不要在外部 delete）。注册表已亡/句柄失效 ⇒ nullptr。
        GeometryAsset * GetGeometryAsset() const
        {
            GeometryAssetRegistry *live = LiveRegistry();
            return live ? live->PeekGeometryAsset(handle) : nullptr;
        }

        /// 外壳是否成立：注册表仍存活且身份当前可解析（与 `GetGeometryAsset()` 同判据）。
        ///
        /// R6-b：注册表 `Clear()` 之后活信标仍在，但载荷已不可解析；调用方必须能
        /// 在解引用之前拿到与取用入口一致的结论。
        bool IsValid() const
        {
            if (!handle.IsValid())
                return false;

            GeometryAssetRegistry *live = LiveRegistry();
            return live != nullptr && live->PeekGeometryAsset(handle) != nullptr;
        }

        /// 该外壳请求时使用的定位 URI
        const asset::AssetURI &GetURI() const { return uri; }

        const GeometryHandle &GetHandle() const { return handle; }

        /// 几何是否已就绪可画（`file:` 来源可能还在流送）
        bool IsReady() const override
        {
            const GeometryAsset *asset = GetGeometryAsset();
            return asset && asset->IsReady();
        }
    };

    /**
     * 给 `AssetFactory` 装上几何加载器（`AssetType::Geometry`）。
     *
     * `registry` 不拥有，必须比工厂里的注册活得久（正常就是 `GraphicsContext` 的那个）。
     * 传入 nullptr 等同 `UnregisterGeometryAssetLoader()`。
     *
     * 线程约定：与 `GeometryAssetRegistry` 一致，只在主线程调用。
     */
    bool RegisterGeometryAssetLoader(GeometryAssetRegistry *registry);

    /// 摘掉几何加载器（`AssetFactory` 之后对 `Geometry` 走降级路径）
    bool UnregisterGeometryAssetLoader();
}//namespace hgl::scene

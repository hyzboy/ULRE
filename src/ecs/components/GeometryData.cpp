#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include<vector>
#include<memory>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/math/geometry/BoundingVolumes.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/Macro.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::ecs
{
    void GeometryData::SetPrimitiveAsset(const hgl::scene::PrimitiveAsset *asset)
    {
        // 统一入口：先判断它是不是注册表资产 —— 是则升级为句柄，否则按内联资产借用。
        hgl::PrimitiveHandle handle;

        if (asset)
        {
            Entity *owner = GetOwner();
            ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;

            if (context)
            {
                if (auto *gc = context->Environment().GetGraphicsContext())
                {
                    if (auto *registry = gc->GetPrimitiveAssetRegistry())
                    {
                        // 表外资产返回无效句柄 ⇒ 自动落到下面的内联资产路径，
                        // 行为与改造前完全一致（示例里大量成员自持的 asset 走这条）。
                        handle = registry->HandleOf(asset);
                    }
                }
            }
        }

        if (handle.IsValid())
        {
            SetPrimitiveAssetHandle(handle);
            return;
        }

        // 内联资产（或解绑）：重复设置同一指针不得再触发管线失效/拓扑变更，
        // 否则逐帧调用的调用点会制造假重建。
        if (inline_asset == asset && !primitive_handle.IsValid())
            return;

        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;
        if (context)
            context->GeometryBindings().ReleaseBinding(owner->GetEntityID(), false);

        primitive_handle = hgl::PrimitiveHandle();
        inline_asset = asset;

        if (context)
            context->GeometryBindings().NotifyBindingChanged(owner->GetEntityID());
    }

    void GeometryData::SetPrimitiveAssetHandle(const hgl::PrimitiveHandle handle)
    {
        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;

        if (context)
        {
            const EntityID entity_id = owner->GetEntityID();
            GeometryBindingAdapter &bindings = context->GeometryBindings();

            // 去重以「已有份额证明」为前提：失败后重绑同一句柄必须能重试。
            if (primitive_handle == handle && inline_asset == nullptr
             && (!handle.IsValid() || bindings.HasShare(entity_id, handle)))
                return;

            // 份额获取、旧绑定归还、失效通知均由世界执行适配完成。
            primitive_handle = bindings.BindRegistry(entity_id, handle);
            inline_asset = nullptr;
            return;
        }

        if (primitive_handle == handle && inline_asset == nullptr && !handle.IsValid())
            return;

        primitive_handle = handle;
        inline_asset = nullptr;
    }

    GeometryData::PrimitiveAssetView GeometryData::BorrowPrimitiveAsset() const
    {
        if (!primitive_handle.IsValid())
            return PrimitiveAssetView(inline_asset);

        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;
        if (!context)
            return PrimitiveAssetView();

        return context->GeometryBindings().Borrow(owner->GetEntityID(),
                                                  primitive_handle,
                                                  inline_asset);
    }

    bool GeometryData::AcquirePrimitiveAssetShare(hgl::ResourceHolderShare<hgl::PrimitiveAssetTag> &out_share) const
    {
        if (!primitive_handle.IsValid())
            return false;
        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;
        if (!context)
            return false;
        return context->GeometryBindings().AcquireShare(owner->GetEntityID(), primitive_handle, out_share);
    }

    void GeometryData::SetPrimitiveVariantPurpose(const hgl::scene::PrimitiveVariantPurpose purpose)
    {
        if (primitiveVariantPurpose == purpose)
            return;

        primitiveVariantPurpose = purpose;

        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;
        if (context)
            context->GeometryBindings().NotifyBindingChanged(owner->GetEntityID());
    }

    void GeometryData::SetPrimitiveVariantIndex(const uint32_t index)
    {
        // 2026-10 P1：原先是内联裸 setter、不触发任何失效。变体索引参与
        // `FindVariantByPurpose`（决定几何变体与默认材质配方），改它等同于换资产 ⇒
        // 必须同时让运行期管线与材质授权代失效，并记一次拓扑变更。
        if (primitiveVariantIndex == index)
            return;

        primitiveVariantIndex = index;

        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;
        if (context)
            context->GeometryBindings().NotifyBindingChanged(owner->GetEntityID());
    }

    const hgl::mtl::MaterialRecipe *GeometryData::GetAssetMaterialRecipe() const
    {
        const auto view = BorrowPrimitiveAsset();
        const hgl::scene::PrimitiveAsset *asset = view.Get();
        if (!asset)
            return nullptr;

        const auto *variant =
            asset->FindVariantByPurpose(primitiveVariantPurpose, primitiveVariantIndex);

        if (!variant)
            return asset->GetMaterialRecipe();

        // 注册表来源的配方：句柄是权威身份。失效（表已 Clear / 记录被摘除）或
        // 拿不到注册表时一律返回 nullptr —— 不拿无法证明有效的指针去解析材质。
        if (variant->recipe_handle.IsValid())
        {
            Entity *owner = GetOwner();
            ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;

            auto *gc = context ? context->Environment().GetGraphicsContext() : nullptr;
            auto *registry = gc ? gc->GetMaterialRecipeRegistry() : nullptr;
            if (!registry)
                return nullptr;

            const auto *recipe_asset = registry->Resolve(variant->recipe_handle);
            return recipe_asset ? &recipe_asset->GetRecipe() : nullptr;
        }

        // 内联/调用方自持配方：沿用改造前的借用语义。
        return variant->material_recipe;
    }

    bool GeometryData::GetLocalAABB(hgl::math::AABB& outAABB) const
    {
        const auto view = BorrowPrimitiveAsset();
        const hgl::scene::PrimitiveAsset *asset = view.Get();
        if (!asset || !asset->GetGeometry())
            return false;

        const auto &bv = asset->GetGeometry()->GetBoundingVolumes();
        outAABB = bv.aabb;
        return true;
    }

    uint32_t GeometryData::GetGeometryID() const
    {
        const auto view = BorrowPrimitiveAsset();
        const hgl::scene::PrimitiveAsset *asset = view.Get();
        if (!asset || !asset->GetGeometry())
            return 0;

        // S2：本值会被 collect 写进跨帧快照（MainFrameTopologySnapshot::draw_geometry_id）
        // 并参与缓存哈希，因此只认「已发布」行号（不变量 I1）。
        return asset->GetGeometry()->GetPublishedGeometryID();
    }

    float GeometryData::GetBoundingRadius() const
    {
        const auto view = BorrowPrimitiveAsset();
        const hgl::scene::PrimitiveAsset *asset = view.Get();
        if (!asset || !asset->GetGeometry())
            return 0.0f;

        // 与 GeometryAABB 行的写入同式：本地 AABB 的半对角线长
        return asset->GetGeometry()->GetBoundingVolumes().aabb.GetDiagonal() * 0.5f;
    }

    void GeometryData::OnDetach()
    {
        // 不删几何资源：它们归资源管理器所有。
        // 句柄在此失效（组件卸载后不再引用），内联资产借用随之结束 —— 两者都不析构。
        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;

        primitive_handle = hgl::PrimitiveHandle();
        inline_asset = nullptr;
        primitiveVariantIndex = 0;

        // 世界执行适配归还注册表份额恰好一次；随后记几何绑定类别拓扑变化。
        if (context)
            context->GeometryBindings().ReleaseBinding(owner->GetEntityID(), true);
    }
}//namespace hgl::ecs

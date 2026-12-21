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
    void GeometryData::InvalidateOwnerRuntimePipeline()
    {
        // 几何/变体变化只让**同实体**的运行期管线缓存失效：A5b 起管线缓存归
        // 世界的每实例 slot（经 Context::InvalidateEntityRuntimePipeline）。
        Entity *owner = GetOwner();
        if (!owner)
            return;

        ECSContext *context = owner->GetContextAs<hgl::ecs::ECSContext>();
        if (!context)
            return;

        context->RenderData().InvalidateEntityRuntimePipeline(owner->GetEntityID());
    }

    void GeometryData::NotifyAssetBindingChanged()
    {
        // asset 默认配方是材质解析的基底来源：换 asset ⇒ 让本实体材质授权记录的
        // 授权代数前进，渲染侧的重解析快路径据此失配（原先由组件级 generation
        // 承担的失效点，A2 随授权状态一并迁入 MaterialData）。
        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;
        MaterialData *material_data = context
            ? context->RenderData().GetMaterialData(owner)
            : nullptr;
        if (material_data)
            material_data->BumpAuthoredGeneration();

        // P1：换资产 ⇒ 图元→几何 ID 绑定变了，主帧拓扑（成员、材质基底、包围盒行）都变。
        if (context)
            context->MarkTopologyChanged(TopologyChange::GeometryBinding);
    }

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

        InvalidateOwnerRuntimePipeline();

        primitive_share = hgl::ResourceHolderShare<hgl::PrimitiveAssetTag>();
        primitive_handle = hgl::PrimitiveHandle();
        inline_asset = asset;

        NotifyAssetBindingChanged();
    }

    void GeometryData::SetPrimitiveAssetHandle(const hgl::PrimitiveHandle handle)
    {
        // 句柄路径：内联借用必须同时清掉（两条来源互斥）。
        // 去重只在「已有证明」（无效句柄或已持份额）时生效：上次取份额失败后
        // 重建同一绑定必须能重试。
        if (primitive_handle == handle && inline_asset == nullptr
         && (!handle.IsValid() || primitive_share.IsValid()))
            return;

        hgl::scene::PrimitiveAssetRegistry *registry = nullptr;

        if (handle.IsValid())
        {
            Entity *owner = GetOwner();
            ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;
            auto *gc = context ? context->Environment().GetGraphicsContext() : nullptr;
            registry = gc ? gc->GetPrimitiveAssetRegistry() : nullptr;
        }

        // 有注册表就必须取到消费者份额：跨帧持有句柄而没有份额，管理侧退休
        // 看不到这个实体（c43d）。取不到（身份不可解析 / 已受理退休 / 未接线）
        // ⇒ 绑定不成立，不得退化成「有句柄、无保护」。
        hgl::ResourceHolderShare<hgl::PrimitiveAssetTag> next_share;
        hgl::PrimitiveHandle bind_handle = handle;

        if (registry && handle.IsValid() && !registry->AcquireShare(handle, next_share))
        {
            MLogErrorF(ECSCore,"[GeometryData] 图元份额获取失败，拒绝建立绑定（已受理退休或身份失效）");
            bind_handle = hgl::PrimitiveHandle();
        }

        InvalidateOwnerRuntimePipeline();

        primitive_share = hgl::ResourceHolderShare<hgl::PrimitiveAssetTag>();
        primitive_handle = bind_handle;
        inline_asset = nullptr;

        if (next_share.IsValid())
            primitive_share = std::move(next_share);

        NotifyAssetBindingChanged();
    }

    GeometryData::PrimitiveAssetView GeometryData::BorrowPrimitiveAsset() const
    {
        // 句柄优先：每次都作用域借用，缓存裸指针等于把悬空风险请回来。
        if (primitive_handle.IsValid())
        {
            Entity *owner = GetOwner();
            ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;

            auto *gc = context ? context->Environment().GetGraphicsContext() : nullptr;
            auto *registry = gc ? gc->GetPrimitiveAssetRegistry() : nullptr;

            if (registry)
            {
                // R3-a：本实体是**既有份额持有者**。退休受理后普通借用入口会拒绝，
                // 但那正是"新消费者准入"的语义；已持份额的一轮读取必须继续可用，
                // 否则实体在退休等待期内会突然失去几何/包围盒/材质。
                if (primitive_share.IsValid())
                    return PrimitiveAssetView(
                        registry->BorrowPrimitiveForShare(primitive_handle, primitive_share));

                return PrimitiveAssetView();
            }

            // 注册表不可用（设备已关闭 / 换代）：句柄无法证明仍有效 ⇒ 一律空视图。
            return PrimitiveAssetView();
        }

        return PrimitiveAssetView(inline_asset);
    }

    bool GeometryData::AcquirePrimitiveAssetShare(hgl::ResourceHolderShare<hgl::PrimitiveAssetTag> &out_share) const
    {
        if (!primitive_handle.IsValid())
            return false;
        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;
        auto *gc = context ? context->Environment().GetGraphicsContext() : nullptr;
        auto *registry = gc ? gc->GetPrimitiveAssetRegistry() : nullptr;
        return registry && registry->AcquireShare(primitive_handle, out_share);
    }

    void GeometryData::SetPrimitiveVariantPurpose(const hgl::scene::PrimitiveVariantPurpose purpose)
    {
        if (primitiveVariantPurpose == purpose)
            return;

        primitiveVariantPurpose = purpose;
        InvalidateOwnerRuntimePipeline();

        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;
        if (context)
        {
            if (MaterialData *material_data = context->RenderData().GetMaterialData(owner))
                material_data->BumpAuthoredGeneration();
            context->MarkTopologyChanged(TopologyChange::GeometryBinding);
        }
    }

    void GeometryData::SetPrimitiveVariantIndex(const uint32_t index)
    {
        // 2026-10 P1：原先是内联裸 setter、不触发任何失效。变体索引参与
        // `FindVariantByPurpose`（决定几何变体与默认材质配方），改它等同于换资产 ⇒
        // 必须同时让运行期管线与材质授权代失效，并记一次拓扑变更。
        if (primitiveVariantIndex == index)
            return;

        primitiveVariantIndex = index;
        InvalidateOwnerRuntimePipeline();

        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;
        if (!context)
            return;

        if (MaterialData *material_data = context->RenderData().GetMaterialData(owner))
            material_data->BumpAuthoredGeneration();

        context->MarkTopologyChanged(TopologyChange::GeometryBinding);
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
        primitive_share = hgl::ResourceHolderShare<hgl::PrimitiveAssetTag>();
        primitive_handle = hgl::PrimitiveHandle();
        inline_asset = nullptr;
        primitiveVariantIndex = 0;

        // P1：卸载后该实体不再可渲染 ⇒ 主帧成员集合变化。
        // （`OnComponentRowRemoved` 也会记一次 EntityStructure，这里记的是
        //   几何绑定类别的归因，便于报表指出「是谁导致的重建」。）
        Entity *owner = GetOwner();
        ECSContext *context = owner ? owner->GetContextAs<hgl::ecs::ECSContext>() : nullptr;
        if (context)
            context->MarkTopologyChanged(TopologyChange::GeometryBinding);
    }
}//namespace hgl::ecs

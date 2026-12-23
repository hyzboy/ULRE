#include<hgl/ecs/support/pipeline/PrimitiveState.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/SplineMeshComponent.h>
#include<hgl/ecs/components/InstancedSplineMeshComponent.h>
#include<hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include<hgl/ecs/components/GPUModelRefComponent.h>
#include<hgl/ecs/support/material/MaterialRuntimeTable.h>
#include<hgl/scene/ssbo/ModelTemplateRows.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/render/vulkan/buffer/Buffer.h>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs
{
    // ── 能力判定 ──

    /// 配方级纹理就绪度：材质原型在 `MaterialRecipe::textures` 里声明的绑定（含 `texture` 句柄）
    /// 同样要等就绪才能画。实体级同名覆盖优先 —— 覆盖了就以覆盖句柄为准，不再看配方句柄。
    ///
    /// 配方来源两级：实体 `SetRecipe` 覆盖 > 几何默认资产的材质配方（与 `BuildResolvedRecipe`
    /// 的基底选择一致）。
    ///
    /// 句柄是跨帧身份，就绪度必须经 `textures` 现场解析成借用再判断；解析失败
    /// （无管理器 / 表已释放 / 换代）按「没有绑定」处理，与历史 `!texture.asset` 同义。
    static hgl::PrimitiveHandle GetSplinePrimitiveHandle(const Entity *entity)
    {
        if (!entity)
            return hgl::PrimitiveHandle();
        if (const auto *single = entity->GetComponent<SplineMeshComponent>())
            return single->primitive_handle;
        if (const auto *instanced = entity->GetComponent<InstancedSplineMeshComponent>())
            return instanced->primitive_handle;
        return hgl::PrimitiveHandle();
    }

    static bool IsRecipeTextureReady(const MaterialData *material_data,
                                     const GeometryData *geometry,
                                     const hgl::scene::TextureManager *textures)
    {
        const hgl::mtl::MaterialRecipe *recipe =
            (material_data && material_data->GetRecipeOverride())
            ? material_data->GetRecipeOverride()
            : (geometry ? geometry->GetAssetMaterialRecipe() : nullptr);

        if (!recipe)
            return true;

        for (const auto &texture : recipe->textures)
        {
            if (!texture.required)
                continue;

            if (material_data
             && material_data->GetTextureResource(texture.texture_name))
                continue;

            const hgl::scene::TextureAsset *asset =
                (textures && !texture.resource_id.empty())
                ? textures->ResolveTextureAssetByResourceId(texture.resource_id.c_str())
                : nullptr;

            if (!asset)
                continue;

            if (asset->IsReady())
                continue;

            // 永久失败（`LoadFailed` 是终态）⇒ 不再等它：该槽位留句柄 0，
            // 由 GLSL 侧 fallback 兜底（与实体级 `HasPendingRequiredTexture` 同口径）。
            if (asset->GetPayloadState() == hgl::PayloadState::LoadFailed)
                continue;

            return false;
        }

        return true;
    }

    /// 材质侧资源就绪度：任一**必需**纹理尚未加载完毕 ⇒ 本图元暂不可渲染。
    /// 没有材质数据覆盖时不做限制（由几何默认资产决定），保持既有行为。
    static bool IsMaterialResourceReady(ECSContext *context, const Entity *entity)
    {
        const MaterialData *material_data = context->RenderData().GetMaterialData(entity);

        if (!material_data)
            return true;

        if (material_data->HasPendingRequiredTexture())
            return false;

        // 配方（材质原型）里声明的纹理同样参与门禁 —— 用 `AddTexture` 挂在配方上的
        // 资源未就绪时，图元一样不该进收集。
        return IsRecipeTextureReady(material_data,
                                    context->GetGeometryData(entity),
                                    context->RenderData().GetTextureManager());
    }

    bool CanRender(const Entity *entity)
    {
        if (!entity)
            return false;

        const auto *model_ref = entity->GetComponent<GPUModelRefComponent>();
        if (model_ref && model_ref->GetTemplateID() != scene::ssbo::kInvalidModelTemplateID)
            return true;

        ECSContext *context = entity->GetContextAs<hgl::ecs::ECSContext>();
        if (!context)
            return false;

        const GeometryData *geometry = context->GetGeometryData(entity);
        const hgl::PrimitiveHandle spline_handle = GetSplinePrimitiveHandle(entity);
        if (!geometry && !spline_handle.IsValid())
            return false;

        scene::GraphicsContext *graphics = context->Environment().GetGraphicsContext();
        scene::GeometryAssetRegistry *geometry_registry =
            graphics ? graphics->GetGeometryAssetRegistry() : nullptr;
        GeometryData::PrimitiveAssetView spline_view;
        const scene::PrimitiveAsset *primitive_asset = nullptr;
        if (geometry)
        {
            const auto prim_view = geometry->BorrowPrimitiveAsset();
            primitive_asset = prim_view.Get();
        }
        else
        {
            scene::PrimitiveAssetRegistry *registry =
                graphics ? graphics->GetPrimitiveAssetRegistry() : nullptr;
            if (!registry)
                return false;
            spline_view = GeometryData::PrimitiveAssetView(registry->BorrowPrimitive(spline_handle));
            primitive_asset = spline_view.Get();
        }
        if (!primitive_asset)
            return false;

        // 几何侧门禁（4c 安全解析，§23.3）：注册几何经代际句柄作用域借用判就绪，
        // 借用失败 / 无注册表上下文一律 fail-closed；手工无句柄来源沿用 IsGeometryReady，
        // 因此既有示例行为不变。
        if (!scene::IsPrimitiveGeometryReady(*primitive_asset, geometry_registry))
            return false;

        // 资源未就绪不渲染：贴图仍在流式加载时该图元不进收集（不占实例槽、不产生 DrawCall），
        // 等必需句柄全部 Resident 后 `authored_generation` 前进，本判据自动放行。
        return IsMaterialResourceReady(context, entity);
    }

    bool HasPendingGeometryResource(const Entity *entity)
    {
        if (!entity)
            return false;

        ECSContext *context = entity->GetContextAs<hgl::ecs::ECSContext>();
        if (!context)
            return false;

        const GeometryData *geometry = context->GetGeometryData(entity);
        const hgl::PrimitiveHandle spline_handle = GetSplinePrimitiveHandle(entity);
        if (!geometry && !spline_handle.IsValid())
            return false;

        scene::GraphicsContext *graphics = context->Environment().GetGraphicsContext();
        scene::GeometryAssetRegistry *geometry_registry =
            graphics ? graphics->GetGeometryAssetRegistry() : nullptr;
        GeometryData::PrimitiveAssetView spline_view;
        const scene::PrimitiveAsset *primitive_asset = nullptr;
        if (geometry)
        {
            const auto prim_view = geometry->BorrowPrimitiveAsset();
            primitive_asset = prim_view.Get();
        }
        else
        {
            scene::PrimitiveAssetRegistry *registry =
                graphics ? graphics->GetPrimitiveAssetRegistry() : nullptr;
            if (!registry)
                return false;
            spline_view = GeometryData::PrimitiveAssetView(registry->BorrowPrimitive(spline_handle));
            primitive_asset = spline_view.Get();
        }
        if (!primitive_asset)
            return false;
        return !scene::IsPrimitiveGeometryReady(*primitive_asset, geometry_registry);
    }

    bool HasPendingMaterialResources(const Entity *entity)
    {
        if (!entity)
            return false;

        ECSContext *context = entity->GetContextAs<hgl::ecs::ECSContext>();
        if (!context)
            return false;

        return !IsMaterialResourceReady(context, entity);
    }

    bool HasAnyMaterialSource(const Entity *entity)
    {
        if (!entity)
            return false;

        const auto *model_ref = entity->GetComponent<GPUModelRefComponent>();
        if (model_ref && model_ref->GetTemplateID() != scene::ssbo::kInvalidModelTemplateID)
            return true;

        ECSContext *context = entity->GetContextAs<hgl::ecs::ECSContext>();
        if (!context)
            return false;

        // A7d：手里已有实体 ⇒ 走 `Entity*` 重载（不做「指针 → ID → 再解析回指针」的往返）
        const MaterialData *material_data = context->RenderData().GetMaterialData(entity);
        const GeometryData *geometry = context->GetGeometryData(entity);
        const bool has_material_override = material_data && material_data->HasRecipeOverride();
        if (has_material_override)
            return true;
        if (geometry)
            return geometry->GetAssetMaterialRecipe() != nullptr;

        const hgl::PrimitiveHandle spline_handle = GetSplinePrimitiveHandle(entity);
        if (!spline_handle.IsValid())
            return false;
        scene::GraphicsContext *graphics = context->Environment().GetGraphicsContext();
        scene::PrimitiveAssetRegistry *registry =
            graphics ? graphics->GetPrimitiveAssetRegistry() : nullptr;
        if (!registry)
            return false;
        const auto borrow = registry->BorrowPrimitive(spline_handle);
        const scene::PrimitiveAsset *asset = borrow.Get();
        return asset && asset->GetMaterialRecipe() != nullptr;
    }

}//namespace hgl::ecs

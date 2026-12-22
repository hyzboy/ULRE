#include<hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include<hgl/ecs/support/pipeline/RenderResource.h>
#include<hgl/ecs/support/render/WorldRenderData.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs
{
    namespace
    {
        bool UpsertTextureAuthoringResource(
            hgl::UnorderedMap<hgl::AnsiString,
                MaterialTextureAuthoringResource> &resources,
            const std::string &name,
            const MaterialTextureAuthoringResource &resource)
        {
            const hgl::AnsiString key(name.c_str());
            if (resources.GetValuePointer(key))
                return resources.Update(key, resource);
            return resources.Add(key, resource);
        }

        bool AppendTextureBinding(
            hgl::mtl::MaterialRecipe &recipe,
            const std::string &name,
            const MaterialTextureAuthoringResource &resource,
            const hgl::scene::TextureManager *textures)
        {
            // 统一句柄语义：只要有来源就产出绑定 —— 只有文件名的句柄同样产出绑定，
            // 身份用 `texfile:<path>`（就绪前后不变），图元就绪后即可直接命中 bindless 资源。
            // 采样器不参与绑定（Bindless 预设集中管理），故这里没有任何 sampler 判据。
            if (!resource.HasSource(textures))
                return true;

            // 装配边界就地借用：只用来推 `resource_id`；配方描述不保存句柄。
            const hgl::scene::TextureAsset *borrowed = resource.Borrow(textures);
            if (!borrowed)
                return false;

            const std::string resource_id = BuildTextureResourceId(borrowed);
            if (resource_id.empty())
                return false;

            return hgl::mtl::UpsertRecipeTextureBinding(
                recipe,
                name,
                resource_id,
                resource.required,
                resource.array_layer);
        }
    }

    void MaterialData::SetRecipe(const hgl::mtl::MaterialRecipe &recipe)
    {
        // 配方是重类型 ⇒ 直接写在旁表持有的本记录上。
        recipe_override = recipe;
        has_recipe_override = true;
        ++recipe_generation;

        TouchAuthored();
    }

    void MaterialData::ClearRecipeOverride()
    {
        if(!has_recipe_override)
            return;     // 本来就没有覆盖 ⇒ 不推进代数（避免无意义的重解析）

        recipe_override = hgl::mtl::MaterialRecipe{};
        has_recipe_override = false;
        ++recipe_generation;

        TouchAuthored();
    }

    const hgl::mtl::MaterialRecipe *MaterialData::GetRecipeOverride() const
    {
        return has_recipe_override ? &recipe_override : nullptr;
    }

    bool MaterialData::SetTextureResource(
        const std::string &name,
        const MaterialTextureAuthoringResource &resource)
    {
        if (!hgl::mtl::IsValidMaterialTextureName(name))
        {
            MLogErrorF(ECSCore,"[MaterialData] Texture authoring rejected invalid name={}",
                name.c_str());
            return false;
        }
        // 统一句柄：只拒绝「根本没表达纹理」（无句柄 / 句柄既无纹理也无文件名）。
        // **只有文件名的句柄是合法状态** —— 由 ECS 侧驱动异步加载。
        // 采样器不是授权数据（Bindless 预设统一管理）⇒ 这里不再校验。
        if (!resource.HasSource(GetTextureManager()))
        {
            MLogErrorF(ECSCore,"[MaterialData] Texture authoring rejected empty handle name={}",
                name.c_str());
            return false;
        }

        if (!UpsertTextureAuthoringResource(
                named_texture_resources,
                name,
                resource))
        {
            MLogErrorF(ECSCore,"[MaterialData] Texture authoring rejected upsert failed name={}",
                name.c_str());
            return false;
        }

        TouchAuthored();
        return true;
    }

    bool MaterialData::SetTextureResource(
        const std::string &name,
        hgl::render::vulkan::Texture *texture,
        MaterialTextureResourceKind kind,
        const uint32_t array_layer,
        const bool required)
    {
        if (!texture)
        {
            MLogErrorF(ECSCore,"[MaterialData] Texture authoring rejected null texture name={}",
                name.c_str());
            return false;
        }

        // 便捷重载不新增行为路径：把现成纹理包成句柄（Resident）后走统一入口。
        hgl::scene::TextureManager *tex_manager = nullptr;
        if (render_data)
            tex_manager = render_data->GetTextureManager();

        if (!tex_manager)
        {
            MLogErrorF(ECSCore,"[MaterialData] Texture authoring rejected no TextureManager name={}",
                name.c_str());
            return false;
        }

        const hgl::TextureHandle handle = tex_manager->WrapTextureAsset(texture);

        if (!handle.IsValid())
        {
            MLogErrorF(ECSCore,"[MaterialData] Texture authoring rejected wrap failed name={}",
                name.c_str());
            return false;
        }

        MaterialTextureAuthoringResource resource{};
        resource.texture      = handle;
        resource.kind         = kind;
        resource.array_layer  = array_layer;
        resource.required     = required;

        return SetTextureResource(name, resource);
    }

    bool MaterialData::SetTextureResource(
        const std::string &name,
        hgl::TextureHandle texture,
        MaterialTextureResourceKind kind,
        const uint32_t array_layer,
        const bool required)
    {
        if (!texture.IsValid() || !GetTextureManager())
        {
            MLogErrorF(ECSCore,"[MaterialData] Texture authoring rejected invalid handle name={}",
                name.c_str());
            return false;
        }

        // 与 Texture* 重载同理：不新增行为路径，只是把句柄直接落库。
        // 「只有文件名」的句柄在这里是**合法**的 —— 加载由 ECS 侧驱动。
        MaterialTextureAuthoringResource resource{};
        resource.texture      = texture;
        resource.kind         = kind;
        resource.array_layer  = array_layer;
        resource.required     = required;

        return SetTextureResource(name, resource);
    }

    const hgl::scene::TextureManager *
        MaterialData::GetTextureManager() const
    {
        return render_data ? render_data->GetTextureManager() : nullptr;
    }

    const MaterialTextureAuthoringResource *
        MaterialData::GetTextureResource(
            const std::string &name) const
    {
        if (!hgl::mtl::IsValidMaterialTextureName(name))
            return nullptr;

        const hgl::AnsiString key(name.c_str());
        if (const auto *entry = named_texture_resources.GetValuePointer(key))
        {
            // 只要求「表达了某个纹理」：只有文件名的句柄也要能被看到（渲染层据 IsReady(...)
            // 判断可否绑定，未就绪的图元由 CanRender 拦截，不会走到绑定路径）。
            if (entry->HasSource(GetTextureManager()))
                return entry;
        }
        return nullptr;
    }

    bool
        MaterialData::HasPendingRequiredTexture() const
    {
        return EvaluateRequiredTextureReadiness()
            == RequiredTextureReadiness::Pending;
    }

    bool
        MaterialData::HasFailedRequiredTexture() const
    {
        return EvaluateRequiredTextureReadiness()
            == RequiredTextureReadiness::Degraded;
    }

    RequiredTextureReadiness
        MaterialData::EvaluateRequiredTextureReadiness() const
    {
        // 规则本体在旁表头文件的自由函数里（可被单元测试直接钉住）；限定名调用，
        // 避免与同名成员的重载遮蔽纠缠。
        return hgl::ecs::EvaluateRequiredTextureReadiness(this, GetTextureManager());
    }

    // ── 内容行绑定（声明归记录，GPU 绑定归世界执行侧适配；设备组件行池已退役）───────

    bool MaterialData::SetDataResource(
        const MaterialDataResourceDeclaration &resource)
    {
        if (!render_data)
            return false;

        MaterialBindingAdapter &bindings = render_data->MaterialBindings();

        if (resource.IsEmpty())
        {
            // 清空路径：已绑就复位引用并推进代数；未绑 ⇒ 本来就没有 ⇒ 直接成功。
            if (bindings.Clear(entity_id))
                TouchAuthored();
            return true;
        }

        if (!resource.IsBound()
         || !bindings.Bind(entity_id, resource))
        {
            MLogErrorF(ECSCore,"[MaterialData] Material data resource rejected missing active row ID type={} ssbo_id={} data_index={}",
                resource.ssbo_type,
                resource.ssbo_id,
                resource.data_index);
            return false;
        }

        TouchAuthored();
        return true;
    }

    bool MaterialData::HasDataResource() const
    {
        return render_data
            && render_data->MaterialBindings().HasBinding(entity_id);
    }

    const hgl::scene::GlobalSSBOBinding *MaterialData::GetDataResourceBinding() const
    {
        return render_data
            ? render_data->MaterialBindings().Find(entity_id)
            : nullptr;
    }

    uint32_t MaterialData::GetAuthoredGeneration() const
    {
        return authored_generation;
    }

    void MaterialData::BumpAuthoredGeneration()
    {
        // 上游来源变化：只动代数，不改授权数据本体。
        ++authored_generation;

        // P1：上游来源变化（asset 默认配方 / 变体切换）会让解析结果与 shader 身份失配 ⇒
        // 材质批的键集合可能变化，按拓扑变更记账（而不是动态事实）。
        if (render_data)
            render_data->InvalidateMaterialAuthoring(entity_id);
    }

    // 授权变更唯一入口（见 .h 注释）：代数 +1 + 只清本实体运行期管线缓存 + 拓扑记账。
    void MaterialData::TouchAuthored()
    {
        ++authored_generation;

        // 授权状态变化只使本实体的管线缓存与运行期行失效；拓扑修订用于拒绝批计划快照。
        if (render_data)
            render_data->InvalidateMaterialAuthoring(entity_id);
    }

    bool MaterialData::BuildResolvedRecipe(hgl::mtl::MaterialRecipe &out_recipe,
                                           const hgl::render::vulkan::ShaderProgram *material_program,
                                           const hgl::mtl::MaterialRecipe *asset_default_recipe,
                                           hgl::scene::GlobalSSBOBinding *out_material_binding) const
    {
        (void)material_program;

        if (out_material_binding)
            *out_material_binding = {};

        const hgl::mtl::MaterialRecipe *override_recipe = GetRecipeOverride();

        if (asset_default_recipe)
            out_recipe = *asset_default_recipe;
        else
        if (override_recipe)
            out_recipe = *override_recipe;
        else
            return false;

        if (asset_default_recipe && override_recipe)
            out_recipe = *override_recipe;

        hgl::mtl::ResolvedMaterial definition{};
        const bool has_definition =
            hgl::mtl::ResolveMaterialFromRecipe(out_recipe, definition);

        // 具名纹理资源就住在本记录上（唯一真源）——解析路径直接读记录字段。
        for (const auto &[named_key, resource] : named_texture_resources)
        {
            const std::string name = named_key.c_str();
            if (!hgl::mtl::IsValidMaterialTextureName(name))
                return false;

            const int declaration_index = has_definition
                ? hgl::mtl::FindMaterialTextureDeclaration(
                    definition,
                    name)
                : -1;
            if (!has_definition || declaration_index < 0)
                return false;

            if (declaration_index >= 0)
            {
                const auto &declaration =
                    definition.texture_declarations[
                        static_cast<size_t>(declaration_index)];
                const bool declaration_uses_array =
                    hgl::mtl::IsMaterialTextureArraySampler(
                        declaration.sampler_type);
                const bool authoring_uses_array =
                    resource.kind
                    == MaterialTextureResourceKind::Texture2DArray;
                if ((!declaration_uses_array && authoring_uses_array)
                 || (!authoring_uses_array && resource.array_layer != 0))
                    return false;
            }
        }

        if (has_definition)
        {
            for (const auto &declaration : definition.texture_declarations)
            {
                const hgl::AnsiString key(declaration.name.c_str());
                const auto *resource =
                    named_texture_resources.GetValuePointer(key);
                if (resource
                 && !AppendTextureBinding(
                        out_recipe,
                        declaration.name,
                        *resource,
                        GetTextureManager()))
                    return false;

                bool has_recipe_binding = false;
                for (const auto &binding : out_recipe.textures)
                {
                    if (binding.texture_name == declaration.name)
                    {
                        has_recipe_binding = true;
                        if (!hgl::mtl::IsMaterialTextureArraySampler(
                                declaration.sampler_type)
                         && binding.array_layer != 0)
                            return false;
                        break;
                    }
                }
                if (!has_recipe_binding
                 && !hgl::mtl::UpsertRecipeTextureBinding(
                        out_recipe,
                        declaration.name,
                        std::string(),
                        declaration.required))
                    return false;
            }
        }

        // GPU 绑定真源 = 世界执行侧适配；授权记录不保存设备绑定副本。
        if (const hgl::scene::GlobalSSBOBinding *material_ssbo_binding =
                GetDataResourceBinding())
        {
            if (!material_ssbo_binding->IsValid())
                return false;

            if (out_material_binding)
                *out_material_binding = *material_ssbo_binding;
        }

        // 数据层边界规范化：写回领域契约默认值与解析后的渲染状态，
        // 下游（acquire / 管线创建）不再重复。
        hgl::mtl::NormalizeRecipe(out_recipe);

        // A7c：资源级材质错误 —— 定义声明了 `required` 纹理，但配方里没有实际纹理资源。
        // NormalizeRecipe 只认**定义 ID 级**错误（无来源 / ID 不可解析）；纹理是否真的给了
        // 资源要到本层才可见（具名纹理住在世界级旁表），所以判据挂在这里。
        //
        // 语义选择：这类错误**回退成错误棋盘格**（标记色青）而不是剔除图元 —— 作者写了
        // `required = true` 表达「该材质必须带这张纹理」，缺内容必须被看见，而不是让图元
        // 静默消失。（纹理名非法/重复/未声明仍是硬错误，见图元校验。）
        if (out_recipe.fallback_error_kind == hgl::mtl::MaterialErrorKind::None)
        {
            const hgl::mtl::MaterialErrorKind resource_error =
                hgl::mtl::ClassifyMaterialResourceError(definition, out_recipe);

            if (resource_error != hgl::mtl::MaterialErrorKind::None)
            {
                const hgl::mtl::FallbackMaterialRule &rule =
                    hgl::mtl::GetFallbackMaterialRule(resource_error);

                MLogErrorF(ECSCore,"[MaterialFallback] 材质 \"{}\" 声明为 required 的纹理缺少实际资源 => 回退错误材质 {}（棋盘格；错误种类 {}，颜色=({:.2f},{:.2f},{:.2f},{:.2f})）",
                          out_recipe.recipe_name.c_str(),
                          hgl::mtl::GetMaterialDomainName(rule.domain),
                          rule.marker_name,
                          rule.marker_color[0], rule.marker_color[1],
                          rule.marker_color[2], rule.marker_color[3]);

                hgl::mtl::BuildFallbackMaterialRecipe(out_recipe, resource_error);
            }
        }

        return true;
    }
}//namespace hgl::ecs

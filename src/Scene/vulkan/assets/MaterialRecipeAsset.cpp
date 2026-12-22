#include <hgl/scene/vulkan/assets/MaterialRecipeAsset.h>

#include <hgl/asset/generated/MaterialRecipeMeta.gen.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/filesystem/Path.h>
#include <hgl/mtl/MaterialRecipeFile.h>
#include <hgl/utf.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl
{
    MaterialRecipeAsset::MaterialRecipeAsset(const MaterialRecipeFileData &data,
                                             MaterialRecipeSpec            &&parsed_spec)
        : spec(std::move(parsed_spec)),
          recipe(data.recipe),
          parse_error(data.parse_error)
    {
        if (!recipe.recipe_name.empty())
            asset_name = recipe.recipe_name;
    }

    const hgl::asset::ClassMetaInfo *MaterialRecipeAsset::GetClassMetaInfo() const
    {
        return &hgl::asset::generated::Class_MaterialRecipeSpec;
    }

    void MaterialRecipeAsset::SetSource(const os_char *label)
    {
        if (!label || !label[0])
        {
            source_path.Clear();
            resource_id = U8String(u8"rcp:@");
            resource_id += ToU8String(asset_name);
            return;
        }

        source_path = label;

        if (!asset_name.IsEmpty())
        {
            resource_id = U8String(u8"rcp:@");
            resource_id += ToU8String(asset_name);
            return;
        }

        // 无名配方（解析器已拒绝，这里只做兜底）用路径做身份，保证身份唯一。
        resource_id = U8String(u8"rcpfile:");
        resource_id += ToU8String(source_path);
    }

    bool MaterialRecipeAsset::ApplyInheritedSpec(MaterialRecipeSpec &&merged_spec)
    {
        MaterialRecipe rebuilt;
        if (!BuildMaterialRecipe(merged_spec, rebuilt))
            return false;

        spec   = std::move(merged_spec);
        recipe = std::move(rebuilt);

        if (!recipe.recipe_name.empty())
            asset_name = recipe.recipe_name;

        return true;
    }

    void MaterialRecipeAsset::MarkReady() noexcept    {
        if (state == hgl::asset::AssetState::Ready)
            return;

        state = hgl::asset::AssetState::Ready;
        failure_reason.Clear();
    }

    void MaterialRecipeAsset::MarkFailed(const char *reason)
    {
        state = hgl::asset::AssetState::Failed;

        if (reason && reason[0])
            failure_reason = reason;
        else
            failure_reason.Clear();
    }

    int MaterialRecipeAsset::GetPendingTextureCount(const scene::TextureManager *textures) const
    {
        int pending = 0;

        for (const RecipeTextureBinding &binding : recipe.textures)
        {
            // 描述层只存资源身份；就绪度必须按 ID 从 Scene 句柄表现场解析（解析失败 = 表已释放/换代）。
            const scene::TextureAsset *asset =
                (textures && !binding.resource_id.empty())
                ? textures->ResolveTextureAssetByResourceId(binding.resource_id.c_str())
                : nullptr;

            if (!asset)
            {
                // 没有可解析的资产：必需槽 ⇒ 永远等不到就绪；可选槽 ⇒ 不参与门禁。
                if (binding.required)
                    ++pending;
                continue;
            }

            if (!asset->IsPayloadResident())
                ++pending;
        }

        return pending;
    }

    bool MaterialRecipeAsset::AreTexturesResident(const scene::TextureManager *textures) const
    {
        return GetPendingTextureCount(textures) == 0;
    }
}//namespace hgl::mtl

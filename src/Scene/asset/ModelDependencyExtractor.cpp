#include <hgl/scene/asset/ModelDependencyExtractor.h>

#include <hgl/scene/mesh/ModelPackFormat.h>
#include <hgl/scene/mesh/ModelPackView.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/mtl/MaterialRecipeFile.h>
#include <hgl/asset/generated/MaterialRecipeSerialize.gen.h>
#include <hgl/serialize/FlatCodec.h>
#include <hgl/log/Log.h>

#include<hgl/mtl/MtlIncludes.h>

using namespace hgl::asset;
using namespace hgl::scene::modelpack;

DEFINE_LOGGER_MODULE(SceneDep)
USE_MODULE_LOGGER(SceneDep)

namespace hgl::scene
{
    AnsiString JoinAssetRef(const AnsiString &base_dir, const AnsiString &name)
    {
        if(base_dir.IsEmpty())
            return name;

        int len = base_dir.Length();

        // 基准目录末尾的分隔符统一收成一个，避免 `dir//file`
        while(len > 0 && (base_dir[len - 1] == '/' || base_dir[len - 1] == '\\'))
            len--;

        if(len <= 0)
            return name;

        return base_dir.SubString(0, len) + AnsiString("/") + name;
    }

    namespace
    {
        AnsiString ToAnsi(const U8String &text)
        {
            return AnsiString(reinterpret_cast<const char *>(text.c_str()), text.Length());
        }

        /// 把一条引用加成 `edges` 的一条边。引用无法规范化（类型不明）时返回 false。
        bool PushEdge(ValueArray<AssetDepEdge> &edges,
                      const AnsiString &base_dir, const AnsiString &name,
                      AssetType declared_type, AssetDepKind kind)
        {
            if(name.IsEmpty())
                return false;

            const AnsiString ref = JoinAssetRef(base_dir, name);

            AssetDepKey key;

            if(!NormalizeAssetRef(ref, declared_type, key))
            {
                FLogWarning(u8"依赖引用无法规范化，已忽略：%s", ref.c_str());
                return false;
            }

            AssetDepEdge edge;
            edge.target = key;
            edge.kind   = kind;

            edges.Add(edge);
            return true;
        }

        bool PushIDEdge(ValueArray<AssetDepEdge> &edges,
                        const AssetID &id, AssetType type, AssetDepKind kind)
        {
            if (id.IsZero())
                return false;

            AssetDepKey key;
            key.type = type;
            if (!key.SetPath(id.ToString()))
                return false;

            AssetDepEdge edge;
            edge.target = key;
            edge.kind = kind;
            edges.Add(edge);
            return true;
        }

        OSString MakeAssetIDURI(const AnsiString &scene_ref, const AssetID &id,
                                const AssetType type)
        {
            const asset::AssetURI model_uri =
                asset::AssetURI::Parse(ToOSString(scene_ref.c_str()), AssetType::Model);
            if (model_uri.IsMounted())
                return asset::AssetURI::MakePackURI(
                    type, model_uri.pack_name,
                    ToOSString(asset::MakeAssetIDTarget(id)));
            return ToOSString(asset::MakeAssetIDTarget(id));
        }

    }//anonymous namespace

    bool ExtractModelDependencies(const void *pack_header_raw, uint32_t header_len,
                                  const void *payload_raw,    uint32_t payload_len,
                                  const AnsiString &base_dir,
                                  const AnsiString &scene_ref,
                                  AssetLoadGraph &graph,
                                  int *out_edge_count,
                                  ManagedArray<ModelMaterialEntry> *out_materials)
    {
        if(out_edge_count)
            *out_edge_count = 0;

        if(out_materials)
            out_materials->Clear();

        ModelPackView view;
        ModelPackDiagnostic diag;
        if(!ParseModelPack(pack_header_raw, header_len, payload_raw, payload_len, view, &diag))
        {
            FLogError(u8"提取模型包依赖失败：%s（table=%u row=%d）",
                      GetModelPackErrorName(diag.code), diag.table_type,
                      diag.row == 0xFFFFFFFFu ? -1 : static_cast<int>(diag.row));
            return false;
        }

        ValueArray<AssetDepEdge> edges;
        ValueArray<uint8_t> geometry_referenced;
        geometry_referenced.Resize(view.geometry_count);
        for(uint32_t i = 0; i < view.geometry_count; ++i)
            geometry_referenced[i] = 0;

        // 1. Geometry: Primitive -> GeometryTable is the only reference chain.
        for(uint32_t i = 0; i < view.primitive_count; ++i)
        {
            const int32_t gi = view.primitives[i].geometry_index;
            if(gi < 0 || static_cast<uint32_t>(gi) >= view.geometry_count)
                return false;
            geometry_referenced[gi] = 1;
        }
        for(uint32_t gi = 0; gi < view.geometry_count; ++gi)
        {
            if(!geometry_referenced[gi])
                continue;
            const AssetID geometry_id = UnpackAssetID(view.geometries[gi].geometry_id);
            if(!PushIDEdge(edges, geometry_id, AssetType::Geometry, AssetDepKind::Geometry))
                return false;
        }

        // 2. Materials: explicit recipe + optional material_data binding.
        for(uint32_t i = 0; i < view.material_count; ++i)
        {
            const PackedMaterial &pm = view.materials[i];
            const AssetID recipe_id = UnpackAssetID(pm.recipe_id);
            if(!PushIDEdge(edges, recipe_id, AssetType::MaterialRecipe, AssetDepKind::MaterialRecipe))
                return false;

            const AssetID data_id = UnpackAssetID(pm.data_id);
            if(!data_id.IsZero())
            {
                if(!PushIDEdge(edges, data_id, AssetType::MaterialData, AssetDepKind::MaterialData))
                    return false;
            }

            if(out_materials)
            {
                ModelMaterialEntry *entry = out_materials->Create();
                entry->name.Clear();
                if(pm.name_index >= 0)
                    GetModelPackName(view, pm.name_index, entry->name);
                entry->recipe_id = recipe_id;
                entry->data_id = data_id;
                entry->recipe_ref = recipe_id.ToString();
                entry->data_ref = data_id.IsZero() ? AnsiString() : data_id.ToString();
                entry->recipe_open_ref =
                    ToAnsi(ToU8String(MakeAssetIDURI(scene_ref, recipe_id,
                                                     AssetType::MaterialRecipe)));
                entry->data_open_ref = data_id.IsZero()
                    ? AnsiString()
                    : ToAnsi(ToU8String(MakeAssetIDURI(scene_ref, data_id,
                                                       AssetType::MaterialData)));
                entry->data_row = data_id.IsZero() ? -1 : pm.data_row;
                entry->key.type = AssetType::MaterialRecipe;
                if (!entry->key.SetPath(entry->recipe_ref))
                {
                    out_materials->DeleteAt(out_materials->GetCount() - 1);
                    return false;
                }
            }
        }

        // 3. External skeleton / animation asset GUID references.
        for(uint32_t i = 0; i < view.skeleton_ref_count; ++i)
        {
            const AssetID id = UnpackAssetID(view.skeleton_refs[i].skeleton_id);
            if(!PushIDEdge(edges, id, AssetType::Skeleton, AssetDepKind::Skeleton))
                return false;
        }
        for(uint32_t i = 0; i < view.anim_ref_count; ++i)
        {
            const AssetID id = UnpackAssetID(view.anim_refs[i].anim_id);
            if(!PushIDEdge(edges, id, AssetType::Animation, AssetDepKind::Animation))
                return false;
        }

        AssetDepKey root;

        if(!NormalizeAssetRef(scene_ref, AssetType::Model, root))
        {
            FLogError(u8"提取场景依赖失败：场景引用无法规范化 %s", scene_ref.c_str());
            return false;
        }

        const int written = graph.SetDependencies(root, edges.GetData(), edges.GetCount());

        if(out_edge_count)
            *out_edge_count = written;

        FLogInfo(u8"场景依赖已提取：%s 边=%d", root.MakeId().c_str(), written);

        return true;
    }

    bool ExtractRecipeDependencies(const char *content, int content_size,
                                   const AnsiString &base_dir,
                                   const AnsiString &recipe_ref,
                                   AssetLoadGraph &graph,
                                   int *out_edge_count)
    {
        if(out_edge_count)
            *out_edge_count = 0;

        if(!content || content_size <= 0)
        {
            FLogError(u8"提取配方依赖失败：内容为空 %s", recipe_ref.c_str());
            return false;
        }

        ::hgl::mtl::MaterialRecipeFileData data;
        ::hgl::mtl::MaterialRecipeSpec spec;
        AnsiString parse_error;
        bool parsed_flat = ::hgl::serialize::fb::VerifyAndDecodeFlatBuffers<
            ::hgl::mtl::MaterialRecipeSpec>(
                content, static_cast<size_t>(content_size), spec, nullptr, &parse_error);

        ::hgl::mtl::MaterialRecipeFileParseResult result =
            ::hgl::mtl::MaterialRecipeFileParseResult::OK;
        if (parsed_flat)
        {
            if (spec.schema != 1 || spec.name.IsEmpty())
            {
                FLogError(u8"提取配方依赖失败：FlatBuffers 配方身份字段非法 %s",
                          recipe_ref.c_str());
                return false;
            }
        }
        else
        {
            result = ::hgl::mtl::ParseMaterialRecipeFile(
                content, content_size, data, &spec);
        }

        if(!parsed_flat
           && result != ::hgl::mtl::MaterialRecipeFileParseResult::OK
           && result != ::hgl::mtl::MaterialRecipeFileParseResult::Skipped)
        {
            const char *detail = data.parse_error.detail.IsEmpty()
                               ? "-" : data.parse_error.detail.c_str();

            FLogError(u8"提取配方依赖失败：%s（%s，第 %d 行 %s）",
                      recipe_ref.c_str(),
                      ::hgl::mtl::GetMaterialRecipeFileParseResultName(result),
                      data.parse_error.line, detail);
            return false;
        }

        ValueArray<AssetDepEdge> edges;

        // `spec` 是字段契约的真源（差量配方也一定被填），`data.recipe` 只在无父配方时成型
        for(int i = 0; i < spec.textures.GetCount(); i++)
        {
            const ::hgl::mtl::RecipeTextureSpec *tex_ptr = spec.textures[i];

            if(!tex_ptr)
                continue;

            const ::hgl::mtl::RecipeTextureSpec &tex = *tex_ptr;

            if(!tex.resource_id.present || tex.resource_id.value.IsEmpty())
                continue;

            const AnsiString ref = tex.resource_id.value;
            const AssetURI texture_uri =
                AssetURI::Parse(ToOSString(ref.c_str()), AssetType::Texture);
            AssetID texture_id;
            if (texture_uri.IsMounted() && texture_uri.GetIDTarget(texture_id))
            {
                if (!PushIDEdge(edges, texture_id, AssetType::Texture, AssetDepKind::Texture))
                    return false;
                continue;
            }

            // 形如 `texfile:` / `rtex:` / `texarray:` 的资源 ID 不是包内路径，不参与依赖图
            if(ref.Length() > 1 && ref[0] != '/' && ref[0] != '.')
            {
                bool has_colon = false;

                for(int c = 0; c < ref.Length(); c++)
                    if(ref[c] == ':')
                    {
                        has_colon = true;
                        break;
                    }

                if(has_colon)
                    continue;
            }

            PushEdge(edges, base_dir, ref, AssetType::Texture, AssetDepKind::Texture);
        }

        if (!spec.parent.IsEmpty())
        {
            const AssetURI parent_uri =
                AssetURI::Parse(ToOSString(spec.parent.c_str()), AssetType::MaterialRecipe);
            AssetID parent_id;
            if (parent_uri.IsMounted() && parent_uri.GetIDTarget(parent_id)
                && !PushIDEdge(edges, parent_id, AssetType::MaterialRecipe,
                               AssetDepKind::MaterialRecipe))
                return false;
        }

        AssetDepKey root;

        const AssetURI recipe_uri =
            AssetURI::Parse(ToOSString(recipe_ref.c_str()), AssetType::MaterialRecipe);
        AssetID recipe_id;
        const bool has_id = (recipe_uri.IsMounted() && recipe_uri.GetIDTarget(recipe_id))
                         || asset::ParseAssetIDTarget(ToU8String(AnsiString(recipe_ref.c_str())),
                                                      recipe_id);
        if (has_id)
        {
            root.type = AssetType::MaterialRecipe;
            if (!root.SetPath(recipe_id.ToString()))
                return false;
        }
        else if (!NormalizeAssetRef(recipe_ref, AssetType::MaterialRecipe, root))
        {
            FLogError(u8"提取配方依赖失败：配方引用无法规范化 %s", recipe_ref.c_str());
            return false;
        }

        const int written = graph.SetDependencies(root, edges.GetData(), edges.GetCount());

        if(out_edge_count)
            *out_edge_count = written;

        FLogInfo(u8"配方依赖已提取：%s 边=%d", root.MakeId().c_str(), written);

        return true;
    }
}//namespace hgl::scene

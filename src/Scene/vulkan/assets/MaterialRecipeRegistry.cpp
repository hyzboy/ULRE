#include <hgl/scene/vulkan/assets/MaterialRecipeRegistry.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/mtl/MaterialRecipeInherit.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/DomainEntrySource.h>

#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Path.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>
#include <hgl/asset/LoadedFile.h>
#include <hgl/asset/AssetStream.h>
#include <hgl/asset/generated/MaterialRecipeSerialize.gen.h>
#include <hgl/serialize/FlatCodec.h>
#include <hgl/scene/assets/TextureURI.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/io/FileInputStream.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/utf.h>

#include <climits>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl
{
    namespace
    {
        bool IsRecipeFile(const OSString &name)
        {
            return name.EndsWith(OS_TEXT(".recipe.toml"));
        }

        /**
         * 纹理资源路径解析（配方同级相对引用的唯一入口）。
         *
         * 规则：`asset =` 相对 CWD 能命中时**原样使用**（存量配方零行为变化）；
         * 命中不了、且配方来自磁盘文件时，再按**配方文件所在目录**相对解析一次。
         * 这样模型目录（`res/<Model>.ModelAsset/`）里的配方可以直接引用同级纹理，
         * 资产与配方一起搬家，不需要任何安装前缀或 CWD 假设。
         * `rt:`/`texarray:` 等非文件 URI 原样交给 TextureManager 解释。
         */
        OSString ResolveTextureResourcePath(const OSString &raw,
                                            const OSString &source_path)
        {
            if (raw.IsEmpty())
                return raw;

            const scene::TextureURI uri = scene::TextureURI::Parse(raw);
            if (!uri.IsDiskFile() || uri.path.IsEmpty())
                return raw;
            if (hgl::filesystem::FileExist(uri.path))
                return raw;

            // 无扩展名写法：先按原文探测（pack 形态走挂载表索引，普通形态按 CWD 直查），
            // 命中即返回补全名 —— 优先级与上面「相对 CWD 命中就原样使用」一致。
            {
                const OSString probed = scene::ProbeTextureURI(raw);
                if (probed != raw)
                    return probed;
            }

            if (source_path.IsEmpty() || source_path == OS_TEXT("<memory>"))
                return raw;

            const OSString candidate =
                (hgl::filesystem::Path(source_path).GetParent() / uri.path).ToOSString();
            if (candidate == raw)
                return raw;

            scene::TextureURIKind assume;
            if (uri.IsCubeFile())
                assume = scene::TextureURIKind::CubeFile;
            else if (uri.IsOctaFile())
                assume = scene::TextureURIKind::OctaFile;
            else
                assume = scene::TextureURIKind::File;

            OSString resolved = candidate;

            if (!hgl::filesystem::FileExist(candidate))
            {
                // 配方目录相对的无扩展名写法：candidate 已是相对 CWD 的完整路径，直接探测。
                const OSString probed = scene::ProbeTextureURI(candidate, assume);
                if (probed == candidate)
                    return raw;
                resolved = probed;
            }

            // 保留 `cubefile:` scheme：丢了会被当成 2D 打开。
            // `file:` 无需保留 —— 裸路径本来就按 File 解析。
            if (uri.IsCubeFile())
                return OSString(OS_TEXT("cubefile:")) + resolved;
            if (uri.IsOctaFile())
                return OSString(OS_TEXT("texoct:")) + resolved;
            return resolved;
        }

        void LogRecipeParseFailure(
            const os_char *label,
            const MaterialRecipeFileParseResult result,
            const MaterialRecipeFileParseError &error)
        {
            const char *table = error.table.IsEmpty() ? "" : error.table.c_str();
            const char *key = error.key.IsEmpty() ? "" : error.key.c_str();
            const char *value = error.value.IsEmpty() ? "" : error.value.c_str();
            const char *detail = error.detail.IsEmpty() ? "" : error.detail.c_str();
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方解析失败: {} ({}) line={} table={} key={} value=\"{}\" detail={}",
                      label,
                      GetMaterialRecipeFileParseResultName(result),
                      error.line,
                      table,
                      key,
                      value,
                      detail);
        }
    }

    bool MaterialRecipeRegistry::ResolveAndValidate(
        MaterialRecipeAsset &asset,
        hgl::scene::TextureManager *texture_manager)
    {
        MaterialRecipe &recipe = asset.EditRecipe();

        // 配方自带 `domain` ⇒ 纹理槽按**领域契约**校验（契约是唯一真源）。
        const MaterialDomainContract *contract =
            GetMaterialDomainContract(recipe.domain);

        if (!contract)
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方未声明有效领域: recipe={} domain={}",
                      recipe.recipe_name.c_str(),
                      GetMaterialDomainName(recipe.domain));
            return false;
        }

        // 契约存在 ≠ 能编出着色器：入口源表里没有的领域只有「应该长什么样」，
        // 没有主着色器。加载期就拒绝，避免运行期才在构建里失败。
        if (!HasMaterialDomainEntrySource(recipe.domain))
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 该领域尚无固定主着色器入口: recipe={} domain={}",
                      recipe.recipe_name.c_str(),
                      contract->name);
            return false;
        }

        // 表面模块只有 `no_material_source` 领域可用，且必须是入口源认得的形态。
        if (!recipe.surface_module_name.empty())
        {
            DomainEntrySource probe{};
            if (!contract->no_material_source
             || !ResolveDomainEntrySource(recipe.domain,
                                          ShaderProgramPurpose::ForwardColor,
                                          false,
                                          probe,
                                          recipe.surface_module_name.c_str()))
            {
                MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方表面模块不可用: recipe={} surface={} domain={}",
                          recipe.recipe_name.c_str(),
                          recipe.surface_module_name.c_str(),
                          contract->name);
                return false;
            }
        }

        for (RecipeTextureBinding &binding : recipe.textures)
        {
            MaterialDomainTextureSlot domain_slot{};

            const MaterialDomainTextureSlot *slot =
                FindMaterialDomainTextureSlot(recipe.domain,
                                              binding.texture_name.c_str());
            if (!slot)
            {
                MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方纹理槽不在领域契约内: recipe={} slot={} domain={}",
                          recipe.recipe_name.c_str(),
                          binding.texture_name.c_str(),
                          contract->name);
                return false;
            }

            domain_slot = *slot;
            const ::hgl::render::SamplerType sampler_type = slot->sampler;

            if (binding.array_layer != 0
             && !IsMaterialTextureArraySampler(sampler_type))
            {
                MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 非数组纹理不能指定非零 layer: recipe={} slot={} layer={}",
                          recipe.recipe_name.c_str(),
                          binding.texture_name.c_str(),
                          binding.array_layer);
                return false;
            }

            // 契约要求必须声明的槽，配方给了就必须真的绑定资源
            // （`required = false` 是"可缺"语义，与契约的 must_declare 不是一回事）。
            if (domain_slot.must_declare && binding.resource_id.empty())
            {
                MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 领域契约要求该槽必须给出资源: recipe={} slot={} domain={}",
                          recipe.recipe_name.c_str(),
                          binding.texture_name.c_str(),
                          contract->name);
                return false;
            }
        }

        if (!recipe.textures.empty() && !texture_manager)
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方声明纹理但没有 TextureManager: recipe={}",
                      recipe.recipe_name.c_str());
            return false;
        }

        for (RecipeTextureBinding &binding : recipe.textures)
        {
            const OSString resource_path =
                ResolveTextureResourcePath(ToOSString(binding.resource_id.c_str()),
                                           asset.GetSourcePath());
            const hgl::TextureHandle texture_handle =
                texture_manager->CreateTextureAsset(
                    resource_path,
                    binding.auto_mipmaps);

            if (!texture_handle.IsValid())
            {
                MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 创建纹理句柄失败: recipe={} slot={} resource={}",
                          recipe.recipe_name.c_str(),
                          binding.texture_name.c_str(),
                          binding.resource_id.c_str());
                return false;
            }

            // 描述层只保存规范化后的资源身份；TextureHandle 由 Scene 侧句柄表按 ID 持有。
            // 资产只作为装配期临时借用，解析失败说明表已换代，按创建失败处理。
            const hgl::scene::TextureAsset *texture_asset =
                texture_manager->ResolveTextureAsset(texture_handle);

            if (!texture_asset)
            {
                MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 纹理句柄解析失败: recipe={} slot={} resource={}",
                          recipe.recipe_name.c_str(),
                          binding.texture_name.c_str(),
                          binding.resource_id.c_str());
                return false;
            }

            const U8String canonical_id = texture_asset->GetResourceId();
            if (canonical_id.IsEmpty())
            {
                MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 纹理资源身份为空: recipe={} slot={} resource={}",
                          recipe.recipe_name.c_str(),
                          binding.texture_name.c_str(),
                          binding.resource_id.c_str());
                return false;
            }

            binding.resource_id.assign(
                reinterpret_cast<const char *>(canonical_id.c_str()),
                static_cast<size_t>(canonical_id.Length()));

            // 每个纹理槽都会在 TextureManager 的句柄表里落一个句柄，之后
            // TextureStreamingSystem 会按整张表读盘。
            // 「场景里没人用的文件为什么被打开」的答案就在这一行的 recipe/source 上。
            MLogVerboseF(SceneAsset,"[MaterialRecipeRegistry] 配方建纹理句柄: recipe={} slot={} resource={} source={} required={} layer={}",
                      recipe.recipe_name.c_str(),
                      binding.texture_name.c_str(),
                      resource_path.c_str(),
                      asset.GetSourcePath().c_str(),
                      binding.required ? 1 : 0,
                      binding.array_layer);
        }

        NormalizeRecipe(recipe);
        if (!IsRecipeNormalized(recipe))
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方规范化失败: recipe={} domain={}",
                      recipe.recipe_name.c_str(),
                      GetMaterialDomainName(recipe.domain));
            return false;
        }
        return true;
    }

    bool MaterialRecipeRegistry::LoadFile(
        const OSString &path,
        hgl::scene::TextureManager *texture_manager)
    {
        const hgl::asset::AssetURI uri =
            hgl::asset::AssetURI::Parse(path, hgl::asset::AssetType::MaterialRecipe);
        if (uri.IsMounted())
        {
            AnsiString open_error;
            hgl::io::InputStream *stream =
                hgl::scene::OpenAssetInputStream(path, hgl::asset::AssetType::MaterialRecipe,
                                                 &open_error);
            if (!stream)
            {
                MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方 URI 取流失败: {} ({})",
                          path.c_str(), open_error.c_str());
                return false;
            }
            const bool result = LoadFromStream(stream, path.c_str(), texture_manager);
            delete stream;
            return result;
        }

        hgl::io::OpenFileInputStream opener(path);
        if (!opener)
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方文件打不开: {}", path.c_str());
            return false;
        }

        return LoadFromStream(opener.operator->(), path.c_str(), texture_manager);
    }

    bool MaterialRecipeRegistry::LoadFromStream(
        hgl::io::InputStream *stream,
        const os_char *label,
        hgl::scene::TextureManager *texture_manager,
        AnsiString *out_recipe_name)
    {
        if (!stream)
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方流为空: source={}",
                      label ? label : OS_TEXT("<memory>"));
            return false;
        }

        const int64 size = stream->CanSize() ? stream->GetSize() : -1;
        if (size <= 0 || size > INT_MAX)
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方流尺寸无效: source={} ({})",
                      label ? label : OS_TEXT("<memory>"),
                      static_cast<long long>(size));
            return false;
        }

        hgl::AutoDeleteArray<char> buffer(static_cast<size_t>(size) + 1);
        if (!buffer || stream->Read(buffer.data(), size) != size)
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方流读取失败: source={}",
                      label ? label : OS_TEXT("<memory>"));
            return false;
        }
        buffer[static_cast<size_t>(size)] = '\0';

        MaterialRecipeSpec flat_spec;
        AnsiString flat_error;
        if (hgl::serialize::fb::VerifyAndDecodeFlatBuffers<MaterialRecipeSpec>(
                buffer.data(), static_cast<size_t>(size), flat_spec, nullptr, &flat_error))
        {
            if (flat_spec.schema != 1 || flat_spec.name.IsEmpty())
            {
                MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方 FlatBuffers 身份字段非法: {}",
                          label ? label : OS_TEXT("<memory>"));
                return false;
            }

            MaterialRecipeFileData flat_data;
            if (flat_spec.parent.IsEmpty())
            {
                if (!BuildMaterialRecipe(flat_spec, flat_data.recipe))
                {
                    MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方 FlatBuffers 无法构建运行时定义: {}",
                              label ? label : OS_TEXT("<memory>"));
                    return false;
                }
            }
            else
                flat_data.recipe.recipe_name = flat_spec.name.c_str();

            return RegisterParsedRecipe(label, flat_data, std::move(flat_spec),
                                        texture_manager, out_recipe_name);
        }

        return RegisterRecipeSource(label,
                                    buffer.data(),
                                    static_cast<int>(size),
                                    texture_manager,
                                    out_recipe_name);
    }

    bool MaterialRecipeRegistry::LoadDirectory(
        const OSString &directory,
        hgl::scene::TextureManager *texture_manager,
        int *out_file_count,
        int *out_error_count)
    {
        if (!hgl::filesystem::Path(directory).IsDirectory())
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方目录不存在或不可访问: {}",
                      directory.c_str());
            return false;
        }

        hgl::ValueArray<hgl::filesystem::FileInfo> file_list;
        const int scan_count = hgl::filesystem::GetFileInfoList(
            file_list, directory, true, true, true);
        if (scan_count < 0)
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方目录扫描失败: {} (result={})",
                      directory.c_str(), scan_count);
            return false;
        }

        int file_count = 0;
        int error_count = 0;

        // 整目录扫描 = 目录里**每个**配方的纹理槽都会建句柄（不管本次运行有没有用到）。
        const int tex_handles_before =
            texture_manager ? texture_manager->GetTextureAssetCount() : 0;
        MLogDebugF(SceneAsset,"[MaterialRecipeRegistry] 开始加载配方目录: directory={} entries={} tex_handles_before={}",
                  directory.c_str(), file_list.GetCount(), tex_handles_before);

        for (int i = 0; i < file_list.GetCount(); ++i)
        {
            const hgl::filesystem::FileInfo &file = file_list[i];
            if (!file.is_file || !IsRecipeFile(OSString(file.name)))
                continue;

            if (LoadFile(OSString(file.fullname), texture_manager))
                ++file_count;
            else
                ++error_count;
        }

        // 目录是批次边界：扫完整目录后再收尾，父子配方同目录内谁先扫到都无所谓。
        const int unresolved = FinalizePending();
        file_count -= unresolved;
        error_count += unresolved;

        if (out_file_count)
            *out_file_count = file_count;
        if (out_error_count)
            *out_error_count = error_count;

        const int tex_handles_after =
            texture_manager ? texture_manager->GetTextureAssetCount() : 0;
        MLogInfoF(SceneAsset,"[MaterialRecipeRegistry] 配方目录加载完成: directory={} loaded={} errors={} total={} tex_handles_after={}（新增={}）",
                 directory.c_str(), file_count, error_count, files.GetCount(),
                 tex_handles_after, tex_handles_after - tex_handles_before);
        return true;
    }

    bool MaterialRecipeRegistry::RegisterRecipeSource(
        const os_char *label,
        const char *content,
        const int content_size,
        hgl::scene::TextureManager *texture_manager,
        AnsiString *out_recipe_name)
    {
        const os_char *source_label = label ? label : OS_TEXT("<memory>");

        MaterialRecipeFileData data;
        MaterialRecipeSpec spec;
        const MaterialRecipeFileParseResult parse_result =
            ParseMaterialRecipeFile(content, content_size, data, &spec);
        if (parse_result != MaterialRecipeFileParseResult::OK)
        {
            LogRecipeParseFailure(source_label, parse_result, data.parse_error);
            return false;
        }

        return RegisterParsedRecipe(source_label, data, std::move(spec),
                                    texture_manager, out_recipe_name);
    }

    bool MaterialRecipeRegistry::RegisterParsedRecipe(
        const os_char *label,
        const MaterialRecipeFileData &data,
        MaterialRecipeSpec &&spec,
        hgl::scene::TextureManager *texture_manager,
        AnsiString *out_recipe_name)
    {
        const os_char *source_label = label ? label : OS_TEXT("<memory>");

        if (const MaterialRecipeAsset *existing =
                FindAssetByName(data.recipe.recipe_name.c_str()))
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方名称重复: {} (source={})",
                      data.recipe.recipe_name.c_str(),
                      source_label);
            // 回填**已存在**的名字：按需加载的调用方拿着这个名字照样能查到配方，
            // 不必把「重名」当成「查不到」而反复重试取流。
            if (out_recipe_name)
                *out_recipe_name = existing->GetAssetName();
            return false;
        }

        MaterialRecipeAsset *asset = files.Create(data, std::move(spec));
        if (!asset)
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 无法分配配方记录: source={}", source_label);
            return false;
        }

        asset->SetSource(source_label);

        // 代际句柄（P2-4 / rh2-registry-commit）：两阶段登记，身份预留 + 提交全部
        // 成功才算入表。失败时把刚建的记录摘掉，绝不留下「表里有记录、身份没发」
        // 的半登记。
        ResourceRegistryTransaction<MaterialRecipeTag, MaterialRecipeAsset> tx;

        if (tx.PrepareUnnamed(slot_map, asset) != RegistryPrepareResult::Ok
            || !tx.Commit().IsValid())
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方身份登记失败，记录已摘除: source={}",
                      source_label);
            files.DeleteOwnedElementByPointer(asset);
            return false;
        }

        GetResourceTelemetryLedger().Publish(this, slot_map, sizeof(::hgl::mtl::MaterialRecipeAsset));

        // 名字取注册时定下的值：`ResolvePending` 可能摘掉别的记录（含本条的失败态），
        // 之后指针不再可信，只按名字回查。
        const AnsiString recipe_name = asset->GetAssetName();

        ResolvePending(texture_manager);

        const MaterialRecipeAsset *resolved = FindAssetByName(recipe_name.c_str());
        if (!resolved)
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方不可用（已摘除）: source={} recipe={}",
                      source_label, recipe_name.c_str());
            return false;
        }

        if (!resolved->IsReady())
        {
            // 有 `parent` 但父配方还没注册。留在表里，等父配方就绪后由多轮推进
            // 或 `FinalizePending` 收尾（见头文件「加载顺序与差量继承」）。
            const AnsiString &parent_text = resolved->GetSpec().parent;
            MLogWarningF(SceneAsset,"[MaterialRecipeRegistry] 配方等待父配方: source={} recipe={} parent={}",
                        source_label,
                        recipe_name.c_str(),
                        parent_text.IsEmpty() ? "" : parent_text.c_str());
        }

        // 就绪与 `Parsed` 等待态都回填：句柄确实在表里，调用方可以按名字继续
        // （等待态 ⇒ 由调用方按需补加载父配方，见头文件「按需加载」）。
        if (out_recipe_name)
            *out_recipe_name = recipe_name;

        return true;
    }

    int MaterialRecipeRegistry::ResolveOne(
        MaterialRecipeAsset &asset,
        hgl::scene::TextureManager *texture_manager)
    {
        const MaterialRecipeSpec &own_spec = asset.GetSpec();
        const char *parent_text = own_spec.parent.c_str();

        if (parent_text && parent_text[0])
        {
            MaterialRecipeParentRef parent_ref;
            if (!ParseMaterialRecipeParentRef(parent_text, parent_ref) || parent_ref.IsNone())
            {
                MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 父配方引用非法: recipe={} parent={}",
                          own_spec.name.c_str(), parent_text);
                asset.MarkFailed("parent 引用写法非法");
                return -1;
            }

            const MaterialRecipeAsset *parent =
                (parent_ref.kind == MaterialRecipeParentRefKind::ByPath)
                    ? FindAssetByPath(parent_ref.path)
                    : FindAssetByName(parent_ref.name.c_str());

            if (!parent || !parent->IsReady())
                return 0;   // 父配方还没就绪（可能根本不存在，收尾时统一判定）

            MaterialRecipeSpec merged;
            MergeMaterialRecipeSpec(parent->GetSpec(), own_spec, merged);

            if (!asset.ApplyInheritedSpec(std::move(merged)))
            {
                MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 合并父配方后无法构建配方: recipe={} parent={}",
                          own_spec.name.c_str(), parent_text);
                asset.MarkFailed("合并父配方后无法构建运行时配方");
                return -1;
            }
        }

        if (!ResolveAndValidate(asset, texture_manager))
        {
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方校验失败: recipe={} domain={}",
                      asset.GetRecipe().recipe_name.c_str(),
                      GetMaterialDomainName(asset.GetRecipe().domain));
            asset.MarkFailed("纹理槽与领域契约不符");
            return -1;
        }

        asset.MarkReady();
        return 1;
    }

    int MaterialRecipeRegistry::ResolvePending(hgl::scene::TextureManager *texture_manager)
    {
        int ready_count = 0;
        bool progressed = true;

        while (progressed)
        {
            progressed = false;

            for (int i = 0; i < files.GetCount(); ++i)
            {
                MaterialRecipeAsset *asset = files[i];
                if (!asset || asset->GetState() != hgl::asset::AssetState::Parsed)
                    continue;

                if (ResolveOne(*asset, texture_manager) > 0)
                {
                    ++ready_count;
                    progressed = true;
                }
            }
        }

        // 失败的句柄立刻摘掉：表里只留「已就绪」和「等父配方」两种，
        // `FindAssetByName` 因此永远不会返回一个用不了的配方。
        for (int i = files.GetCount() - 1; i >= 0; --i)
        {
            MaterialRecipeAsset *asset = files[i];
            if (asset && asset->GetState() == hgl::asset::AssetState::Failed)
            {
                // 先让句柄失效，再删对象：单条记录也可能已被 PrimitiveVariant 引用。
                const MaterialRecipeHandle handle = slot_map.FindHandle(asset);
                if (handle.IsValid())
                    slot_map.Release(handle);

                files.DeleteOwnedElementAtPosition(i);
            }
        }

        return ready_count;
    }

    bool MaterialRecipeRegistry::HasParentCycle(const MaterialRecipeAsset &asset) const
    {
        // 沿 `parent` 走，最多走「表内记录数 + 1」步：无环链的长度不可能超过记录数，
        // 走满即说明必有重复 —— 不需要额外的 visited 集合。
        const int step_limit = files.GetCount() + 1;
        const MaterialRecipeAsset *cursor = &asset;

        for (int step = 0; step < step_limit; ++step)
        {
            const MaterialRecipeSpec &spec = cursor->GetSpec();
            const char *parent_text = spec.parent.c_str();
            if (!parent_text || !parent_text[0])
                return false;

            MaterialRecipeParentRef parent_ref;
            if (!ParseMaterialRecipeParentRef(parent_text, parent_ref) || parent_ref.IsNone())
                return false;

            cursor = (parent_ref.kind == MaterialRecipeParentRefKind::ByPath)
                         ? FindAssetByPath(parent_ref.path)
                         : FindAssetByName(parent_ref.name.c_str());

            if (!cursor)
                return false;   // 父不存在 ≠ 成环
        }

        return true;
    }

    int MaterialRecipeRegistry::FinalizePending()
    {
        int failed_count = 0;

        // 先只标记、不摘除：环判定要能看见完整的父链，摘除会让「成环」退化成「缺失」。
        for (int i = 0; i < files.GetCount(); ++i)
        {
            MaterialRecipeAsset *asset = files[i];
            if (!asset || asset->GetState() != hgl::asset::AssetState::Parsed)
                continue;

            const bool cycle = HasParentCycle(*asset);
            const AnsiString &parent_text = asset->GetSpec().parent;
            MLogErrorF(SceneAsset,"[MaterialRecipeRegistry] 配方无法继承: recipe={} parent={} reason={}",
                      asset->GetAssetName().c_str(),
                      parent_text.IsEmpty() ? "" : parent_text.c_str(),
                      cycle ? "父链成环" : "父配方缺失或解析失败");

            asset->MarkFailed(cycle ? "父链成环" : "父配方缺失或解析失败");
            ++failed_count;
        }

        for (int i = files.GetCount() - 1; i >= 0; --i)
        {
            MaterialRecipeAsset *asset = files[i];
            if (asset && asset->GetState() == hgl::asset::AssetState::Failed)
            {
                // 先让句柄失效，再删对象：单条记录也可能已被 PrimitiveVariant 引用。
                const MaterialRecipeHandle handle = slot_map.FindHandle(asset);
                if (handle.IsValid())
                    slot_map.Release(handle);

                files.DeleteOwnedElementAtPosition(i);
            }
        }

        return failed_count;
    }

    const MaterialRecipeAsset *MaterialRecipeRegistry::FindAssetByName(
        const char *recipe_name) const
    {
        if (!recipe_name || !recipe_name[0])
            return nullptr;

        for (int i = 0; i < files.GetCount(); ++i)
        {
            const MaterialRecipeAsset *asset = files[i];
            if (asset && asset->GetRecipe().recipe_name == recipe_name)
                return asset;
        }
        return nullptr;
    }

    const MaterialRecipeAsset *MaterialRecipeRegistry::FindAssetByPath(
        const OSString &path) const
    {
        if (path.IsEmpty())
            return nullptr;

        OSString key_path = path;
        hgl::asset::AssetID requested_id;
        const hgl::asset::AssetURI uri =
            hgl::asset::AssetURI::Parse(path, hgl::asset::AssetType::MaterialRecipe);
        const bool has_id = uri.IsMounted() && uri.GetIDTarget(requested_id);
        if (has_id)
        {
            OSString physical_path;
            if (hgl::scene::ResolveAssetPhysicalPath(
                    path, hgl::asset::AssetType::MaterialRecipe, physical_path)
                && !physical_path.IsEmpty())
                key_path = physical_path;
        }

        // 相对 / 绝对、分隔符、大小写写法都可能不同：折成统一规范键再比。
        const OSString key = MakeLoadedFileAbsKey(key_path);

        for (int i = 0; i < files.GetCount(); ++i)
        {
            const MaterialRecipeAsset *asset = files[i];
            if (!asset || asset->GetSourcePath().IsEmpty())
                continue;
            if (MakeLoadedFileAbsKey(asset->GetSourcePath()) == key)
                return asset;
            if (has_id)
            {
                const hgl::asset::AssetURI source_uri =
                    hgl::asset::AssetURI::Parse(asset->GetSourcePath(),
                                                hgl::asset::AssetType::MaterialRecipe);
                hgl::asset::AssetID source_id;
                if (source_uri.IsMounted() && source_uri.GetIDTarget(source_id)
                    && source_id == requested_id
                    && source_uri.pack_name == uri.pack_name)
                    return asset;
            }
        }
        return nullptr;
    }

    const MaterialRecipe *MaterialRecipeRegistry::FindByName(
        const char *recipe_name) const
    {
        const MaterialRecipeAsset *asset = FindAssetByName(recipe_name);

        // 等待父配方的句柄（`Parsed`）还没有可信的运行时配方，不能对外给出。
        if (!asset || !asset->IsReady())
            return nullptr;

        return &asset->GetRecipe();
    }

    // ── c41-material-recipe：身份级退休与消费者份额 ───────────────────────────
    //
    // 最后归还**不安装钩子**（见头文件 `SetHolders` 的说明）。

    void MaterialRecipeRegistry::ReconcileLastReturns()
    {
        if (!recipe_holders_)
            return;

        if (recipe_holders_->PendingReturnCount() == 0)
            return;

        ValueArray<MaterialRecipeHandle> handles;
        SnapshotHandles(handles);

        for (int i = 0; i < handles.GetCount(); ++i)
        {
            const MaterialRecipeHandle handle = handles[i];

            if (IsClosing(handle))
                continue;

            if (recipe_holders_->HasPendingReturn(handle))
                recipe_holders_->WithdrawPendingReturn(handle);
        }
    }

    RetireExecuteStatus MaterialRecipeRegistry::OnExecuteRetirement(void *owner,
                                                                  const MaterialRecipeHandle handle,
                                                                  void *)
    {
        MaterialRecipeRegistry *const self = static_cast<MaterialRecipeRegistry *>(owner);

        if (!self || !handle.IsValid())
            return RetireExecuteStatus::RejectedStale;

        MaterialRecipeAsset *const asset = self->slot_map.PeekForDiagnostics(handle);

        if (!asset)
            return RetireExecuteStatus::RejectedStale;

        // 还有消费者声明要长期持有它 ⇒ 等最后一份归还。归零时**不会**自动重新受理
        // （没有最后归还钩子）：记录仍在簿里，下一次 `PumpRetirement()` 会在份额
        // 归零后重试到这里。
        if (self->HasShares(handle))
            return RetireExecuteStatus::Waiting;

        MaterialRecipeAsset *handed_back = nullptr;

        switch (self->slot_map.ReleaseSlot(handle, handed_back))
        {
            case RecipeSlotMap::ReleaseResult::Released:
                // 身份失效、载荷交还、无借用 ⇒ 先从拥有型数组摘掉，再销毁（责任唯一）。
                self->DetachFromFiles(handed_back ? handed_back : asset);

                if (handed_back)
                    delete handed_back;

                return RetireExecuteStatus::Retired;

            case RecipeSlotMap::ReleaseResult::DeferredUses:
                // 身份已失效，载荷被槽表扣留到借用归还 —— 那也算「退役已发生」：
                // 调用方再解析必然失败，物理销毁由 DrainDeferredDestroy 收尾。
                self->DetachFromFiles(asset);
                return RetireExecuteStatus::Retired;

            default:
                // 身份/容量未能变更 ⇒ 责任仍在，下一轮重试。
                return RetireExecuteStatus::Waiting;
        }
    }

    void MaterialRecipeRegistry::DetachFromFiles(MaterialRecipeAsset *asset)
    {
        if (!asset)
            return;

        // `DetachByValue` 只断开所有权、不 delete；erase 会让后续元素左移，
        // 因此本函数一次只处理一条（退休执行器每条只调一次）。
        MaterialRecipeAsset *detached = asset;
        files.DetachElementByPointer(detached);
    }
}

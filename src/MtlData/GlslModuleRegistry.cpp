#include <hgl/mtl/GlslModuleRegistry.h>
#include <hgl/mtl/GlslModuleMetadata.h>
#include <hgl/mtl/ShaderLibraryPath.h>
#include <hgl/mtl/ShaderLibraryPack.h>
#include <hgl/scene/asset/AssetSourceMount.h>

#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileInputStream.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/sync/Mutex.h>
#include <hgl/type/Smart.h>
#include <hgl/utf.h>

#include <cstring>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl
{
    namespace
    {
        bool IsGLSLFile(const OSString &file_name)
        {
            return file_name.EndsWith(OS_TEXT(".glsl"));
        }

        bool LoadFileContent(const OSString &path, AnsiString &out_code)
        {
            hgl::io::OpenFileInputStream opener(path);
            if (!opener)
                return false;

            const int64 size = opener->GetSize();
            if (size <= 0)
                return false;

            hgl::AutoDeleteArray<char> buffer(size_t(size) + 1);
            if (!buffer)
                return false;

            if (opener->Read(static_cast<void *>(buffer.data()), size) != size)
                return false;

            buffer[size_t(size)] = 0;
            out_code = AnsiString(buffer.data(), int(size));
            return true;
        }
    }

    bool GlslModuleRegistry::Register(const GlslModuleDefinition &definition)
    {
        if (!IsValidGlslModuleDefinition(definition))
            return false;

        if (FindByName(definition.name))
            return false;

        modules.Add(&definition);
        return true;
    }

    bool GlslModuleRegistry::LoadDirectory(const OSString &directory,
                                               int *out_file_count,
                                               int *out_error_count)
    {
        OSString source_root = filesystem::NormalizeFilename(directory);
        if (!source_root.IsEmpty()
         && source_root[0] != HGL_DIRECTORY_SEPARATOR
         && (source_root.Length() < 2 || source_root[1] != ':'))
        {
            OSString current_path;
            if (!filesystem::GetCurrentPath(current_path))
            {
                MLogError(MtlData, u8"[GlslModuleRegistry] Cannot resolve scan root");
                return false;
            }
            source_root = filesystem::NormalizeFilename(
                (filesystem::Path(current_path) / source_root).ToOSString());
        }
        while (source_root.Length() > 1
            && source_root[source_root.Length() - 1] == HGL_DIRECTORY_SEPARATOR
            && !(source_root.Length() == 3 && source_root[1] == ':'))
            source_root.Delete(source_root.Length() - 1, 1);
        const int relative_start = source_root.Length()
            + (!source_root.IsEmpty()
                && source_root[source_root.Length() - 1] != HGL_DIRECTORY_SEPARATOR ? 1 : 0);

        hgl::ValueArray<hgl::filesystem::FileInfo> file_list;

        const int scan_count = hgl::filesystem::GetFileInfoList(file_list, source_root, true, true, true);
        if (scan_count < 0)
        {
            MLogError(MtlData, u8"[GlslModuleRegistry] Failed to scan code-module directory: %ls",
                      directory.c_str());
            return false;
        }

        int file_count = 0;
        int error_count = 0;
        const int first_new_file_index = file_data.GetCount();

        // Pass 1: read, parse and register every file-backed module.
        for (int i = 0; i < file_list.GetCount(); ++i)
        {
            const hgl::filesystem::FileInfo &file_info = file_list[i];
            if (!file_info.is_file)
                continue;

            const OSString file_name(file_info.name);
            if (!IsGLSLFile(file_name))
                continue;

            const OSString full_name(file_info.fullname);

            AnsiString text;
            if (!LoadFileContent(full_name, text))
            {
                MLogError(MtlData, u8"[GlslModuleRegistry] Failed to read code-module file: %ls",
                          full_name.c_str());
                ++error_count;
                continue;
            }

            const OSString normalized = filesystem::NormalizeFilename(full_name);
            const U8String relative_utf8 = ToU8String(normalized.SubString(relative_start));
            AnsiString include_path(
                reinterpret_cast<const char *>(relative_utf8.c_str()),
                relative_utf8.Length());
            include_path.Replace('\\', '/');

            const int result = RegisterModuleText(text, include_path, source_root, normalized);
            if (result > 0)
                ++file_count;
            else if (result < 0)
                ++error_count;
        }

        FinishRegistration(first_new_file_index, file_count, error_count, directory);

        if (out_file_count)
            *out_file_count = file_count;
        if (out_error_count)
            *out_error_count = error_count;

        return true;
    }

    int GlslModuleRegistry::RegisterModuleText(const AnsiString &text,
                                               const AnsiString &include_path,
                                               const OSString &source_root,
                                               const OSString &source_path)
    {
        GlslModuleFileData *data = file_data.Create();
        if (!data)
        {
            return -1;
        }

        data->glsl_code = text;

        const GlslModuleParseResult result =
            ParseGlslModuleFile(data->glsl_code.c_str(), data->glsl_code.Length(), *data);

        if (result == GlslModuleParseResult::Skipped)
        {
            file_data.DeleteAt(file_data.GetCount() - 1);
            return 0;
        }

        if (result != GlslModuleParseResult::OK)
        {
            MLogError(MtlData, u8"[GlslModuleRegistry] Code-module metadata parse failed: file=%ls error=%s",
                      source_path.c_str(), GetGlslModuleParseResultName(result));
            file_data.DeleteAt(file_data.GetCount() - 1);
            return -1;
        }

        if (data->name.IsEmpty())
        {
            // @ulre name 是必填身份——模块身份统一为 name（T2 起），
            // 不接受"文件名即名字"的隐式特例
            MLogError(MtlData, u8"[GlslModuleRegistry] Code-module metadata missing @ulre name: file=%ls",
                      source_path.c_str());
            file_data.DeleteAt(file_data.GetCount() - 1);
            return -1;
        }

        if (FindByName(data->name.c_str()))
        {
            MLogError(MtlData, u8"[GlslModuleRegistry] Duplicate code-module name: %s (file=%ls)",
                      data->name.c_str(), source_path.c_str());
            file_data.DeleteAt(file_data.GetCount() - 1);
            return -1;
        }

        data->source_root = source_root;
        data->source_path = source_path;
        data->include_path = include_path;

        // Finalize the definition. Pointers reference stable members of the
        // heap-allocated entry, which are not mutated afterwards.
        data->definition.name = data->name.c_str();
        data->definition.glsl_code = data->glsl_code.c_str();
        data->definition.kind = data->kind;
        data->definition.priority = data->priority;
        data->definition.flags = data->flags;
        data->definition.slot_role = data->slot_role;
        data->definition.provided_capabilities =
            data->provided_capabilities;
        data->definition.required_capabilities =
            data->required_capabilities;
        data->definition.semantic_requirements = data->semantic_requirements.GetData();
        data->definition.semantic_requirement_count = static_cast<uint32>(data->semantic_requirements.GetCount());
        data->definition.semantic_provides = data->semantic_provides.GetData();
        data->definition.semantic_provide_count = static_cast<uint32>(data->semantic_provides.GetCount());
        for (int k = 0;
             k < data->texture_reference_requirements.GetCount();
             ++k)
        {
            data->texture_reference_requirements[k].texture_name =
                data->texture_reference_name_storage[k]->c_str();
        }
        data->definition.texture_reference_requirements =
            data->texture_reference_requirements.GetData();
        data->definition.texture_reference_requirement_count =
            static_cast<uint32>(
                data->texture_reference_requirements.GetCount());
        for (int k = 0;
             k < data->sampler_reference_requirements.GetCount();
             ++k)
        {
            data->sampler_reference_requirements[k].sampler_name =
                data->sampler_reference_name_storage[k]->c_str();
        }
        data->definition.sampler_reference_requirements =
            data->sampler_reference_requirements.GetData();
        data->definition.sampler_reference_requirement_count =
            static_cast<uint32>(
                data->sampler_reference_requirements.GetCount());
        data->metadata_resolution_valid = false;

        if (!Register(data->definition))
        {
            MLogError(MtlData, u8"[GlslModuleRegistry] Failed to register code module: %s",
                      data->name.c_str());
            file_data.DeleteAt(file_data.GetCount() - 1);
            return -1;
        }

        return 1;
    }

    void GlslModuleRegistry::FinishRegistration(int first_new_file_index,
                                                int &file_count,
                                                int &error_count,
                                                const OSString &origin)
    {
        // Pass 2: validate `uses <module-name>` references against the
        // now-complete registry and store dependency/conflict names.
        for (int i = 0; i < file_data.GetCount(); ++i)
        {
            GlslModuleFileData *data = file_data[i];
            if (!data || data->metadata_resolution_valid)
                continue;

            data->dependencies.Clear();
            data->metadata_resolution_valid = true;
            const int pending_count = data->pending_module_requirements.GetCount();
            for (int k = 0; k < pending_count; ++k)
            {
                const AnsiString &dependency_name = data->pending_module_requirements[k];
                const GlslModuleDefinition *dependency = FindByName(dependency_name.c_str());
                if (!dependency)
                {
                    MLogError(MtlData, u8"[GlslModuleRegistry] Unresolved code-module dependency: module=%s depends_on=%s",
                              data->name.c_str(), dependency_name.c_str());
                    ++error_count;
                    data->metadata_resolution_valid = false;
                    continue;
                }

                GlslModuleDependency resolved_dependency{};
                resolved_dependency.module_name = dependency->name;
                data->dependencies.Add(resolved_dependency);
            }

            data->definition.dependencies = data->dependencies.GetData();
            data->definition.dependency_count =
                static_cast<uint32>(data->dependencies.GetCount());

            // `@ulre uses` 是模块依赖的**唯一真源**：manifest 模块图、能力闭包、
            // 资源/采样器契约与模块冲突检查全部只沿 uses 边展开。正文里手写的
            // `#include` 若没有对应声明，该依赖模块就会整条从图里消失——它的
            // provides/require 不被计入、它声明的 texture/sampler 引用不被校验、
            // 它与其他模块的冲突不被检测（P4：provider 用 include 隐式拉入的
            // 模块正是这种情况）。因此这里强制两侧一致：正文 include 到的每个
            // 已注册模块，都必须在 uses 里自证。
            {
                AnsiStringList include_paths;
                CollectGlslModuleIncludePaths(
                    data->glsl_code.c_str(), data->glsl_code.Length(), include_paths);

                for (int k = 0; k < include_paths.GetCount(); ++k)
                {
                    const GlslModuleFileData *included = nullptr;
                    for (int m = 0; m < file_data.GetCount(); ++m)
                    {
                        const GlslModuleFileData *candidate = file_data[m];
                        if (!candidate || candidate == data)
                            continue;
                        if (!FindByName(candidate->name.c_str()))
                            continue;
                        if (!(candidate->include_path == include_paths[k]))
                            continue;

                        included = candidate;
                        break;
                    }

                    // 非 ShaderLibrary 模块（例如编译器内置注入）不参与模块图。
                    if (!included)
                        continue;

                    bool declared = false;
                    for (int d = 0; d < data->pending_module_requirements.GetCount(); ++d)
                    {
                        if (data->pending_module_requirements[d] == included->name)
                        {
                            declared = true;
                            break;
                        }
                    }

                    if (declared)
                        continue;

                    MLogError(MtlData, u8"[GlslModuleRegistry] Undeclared code-module dependency: module=%s includes=%s (@ulre uses %s missing)",
                              data->name.c_str(),
                              include_paths[k].c_str(),
                              included->name.c_str());
                    ++error_count;
                    data->metadata_resolution_valid = false;
                }
            }
        }

        for (int i = 0; i < file_data.GetCount(); ++i)
        {
            GlslModuleFileData *data = file_data[i];
            if (!data || data->metadata_resolution_valid)
                continue;

            if (RemoveByName(data->name.c_str())
             && i >= first_new_file_index)
                --file_count;
        }

        bool removed_incomplete_module = true;
        while (removed_incomplete_module)
        {
            removed_incomplete_module = false;

            for (int i = 0; i < file_data.GetCount(); ++i)
            {
                GlslModuleFileData *data = file_data[i];
                if (!data || !FindByName(data->name.c_str()))
                    continue;

                bool complete =
                    data->metadata_resolution_valid
                 && data->dependencies.GetCount()
                        == data->pending_module_requirements.GetCount();
                for (int k = 0;
                     complete
                        && k < data->dependencies.GetCount();
                     ++k)
                {
                    if (!FindByName(data->dependencies[k].module_name))
                    {
                        complete = false;
                        break;
                    }
                }

                if (!complete && RemoveByName(data->name.c_str()))
                {
                    data->metadata_resolution_valid = false;
                    if (i >= first_new_file_index)
                        --file_count;
                    ++error_count;
                    removed_incomplete_module = true;
                }
            }
        }

        // 生产侧收尾校验：单条定义的自述完整性 + 同优先级 provider 歧义。
        // 缺失依赖 / 缺失冲突目标已在上面的 incomplete 剔除环里处理；
        // 依赖环由 `BuildShaderCodeResourceManifest` 的 DFS 报 `CodeModuleCycle`。
        GlslModuleMetadataValidationDiagnostic validation_diagnostic{};
        if (!ValidateGlslModuleRegistryMetadata(
                *this, validation_diagnostic))
        {
            MLogError(MtlData, u8"[GlslModuleRegistry] Metadata validation failed: "
                      u8"module=%s related=%s error=%u",
                      validation_diagnostic.module_name.c_str(),
                      validation_diagnostic.related_module_name.c_str(),
                      static_cast<uint32>(validation_diagnostic.error));
            ++error_count;
        }

        MLogInfo(MtlData, u8"[GlslModuleRegistry] Loaded %d code modules from %ls (%d errors)",
                 file_count, origin.c_str(), error_count);
    }

    bool GlslModuleRegistry::LoadFromPack(const char *pack_name,
                                          int *out_file_count,
                                          int *out_error_count)
    {
        if (!pack_name || !*pack_name)
            return false;
        if (hgl::scene::GetMountedAssetSource(pack_name) == nullptr)
            return false;

        // ListAssetDirectory 只返回单层条目；自挂载根起 BFS 收集全部 .glsl。
        AnsiStringList dirs;
        AnsiStringList module_paths;   // '/'分隔的包内相对路径（含扩展名）
        dirs.Add(AnsiString());

        for (int d = 0; d < dirs.GetCount(); ++d)
        {
            ManagedArray<asset::SourceEntry> entries;
            const int listed = hgl::scene::ListAssetDirectory(dirs[d], entries, pack_name);
            if (listed < 0)
            {
                MLogError(MtlData, u8"[GlslModuleRegistry] Pack directory not enumerable: %s",
                          pack_name);
                return false;
            }

            for (int e = 0; e < entries.GetCount(); ++e)
            {
                const asset::SourceEntry *entry = entries[e];
                if (!entry)
                    continue;

                const AnsiString path(
                    reinterpret_cast<const char *>(entry->path.c_str()),
                    entry->path.Length());
                if (path.IsEmpty())
                    continue;

                if (entry->is_directory)
                {
                    dirs.Add(path);
                    continue;
                }

                if (path.EndsWith(".glsl"))
                    module_paths.Add(path);
            }
        }

        int file_count = 0;
        int error_count = 0;
        const int first_new_file_index = file_data.GetCount();

        OSString origin = ToOSString("pack(");
        origin += ToOSString(pack_name);
        origin += ToOSString(")");

        for (int i = 0; i < module_paths.GetCount(); ++i)
        {
            const AnsiString &include_path = module_paths[i];

            OSString uri = origin;
            uri += ToOSString(":");
            uri += ToOSString(include_path.c_str());

            AnsiString text;
            AnsiString err;
            hgl::io::InputStream *stream = hgl::scene::OpenAssetInputStream(
                uri, asset::AssetType::Unknown, &err);
            const bool ok = ReadStreamToText(stream, text);
            if (stream)
            {
                stream->Close();
                delete stream;
            }
            if (!ok)
            {
                MLogError(MtlData, u8"[GlslModuleRegistry] Failed to read pack code-module: %s (%s)",
                          include_path.c_str(), err.c_str());
                ++error_count;
                continue;
            }

            // source_root 留空、source_path 记包内相对路径：溯源日志不依赖物理盘路径。
            const int result = RegisterModuleText(
                text, include_path, OSString(), ToOSString(include_path.c_str()));
            if (result > 0)
                ++file_count;
            else if (result < 0)
                ++error_count;
        }

        FinishRegistration(first_new_file_index, file_count, error_count, origin);

        if (out_file_count)
            *out_file_count = file_count;
        if (out_error_count)
            *out_error_count = error_count;

        return true;
    }

    const GlslModuleDefinition *GlslModuleRegistry::FindByName(const char *name) const
    {
        if (!name || !*name)
            return nullptr;

        for (const auto *definition : modules)
        {
            if (definition && definition->name && std::strcmp(definition->name, name) == 0)
                return definition;
        }

        return nullptr;
    }

    const GlslModuleFileData *GlslModuleRegistry::FindFileByName(
        const char *name) const
    {
        const GlslModuleDefinition *definition = FindByName(name);
        if (!definition)
            return nullptr;
        for (int index = 0; index < file_data.GetCount(); ++index)
        {
            const GlslModuleFileData *data = file_data[index];
            if (&data->definition == definition)
                return data;
        }
        return nullptr;
    }

    bool GlslModuleRegistry::RemoveByName(const char *name)
    {
        if (!name || !*name)
            return false;

        for (int i = 0; i < modules.GetCount(); ++i)
        {
            const auto *definition = modules[i];
            if (definition && definition->name && std::strcmp(definition->name, name) == 0)
            {
                modules.Delete(i, 1);
                return true;
            }
        }

        return false;
    }

    const GlslModuleDefinition *GlslModuleRegistry::GetModuleByIndex(const int index) const
    {
        const int count = modules.GetCount();
        if (index < 0 || index >= count)
            return nullptr;

        return modules[index];
    }

    GlslModuleRegistry &GetGlslModuleRegistry()
    {
        // 单例对象本身由 C++11 magic static 保证线程安全构造；不安全的
        // 是「首次调用扫描目录」这步复合操作：loaded 检查与 LoadDirectory
        // 无锁时，并发首调会让追加式容器把整目录重复注册（条目翻倍、
        // file_data 白白多占一份且互相覆盖语义不明）。锁内完成首扫。
        static GlslModuleRegistry registry;
        static hgl::Mutex load_mutex;
        static bool loaded = false;

        {
            hgl::MutexLock lock(&load_mutex);
            if (!loaded)
            {
                // 包内访问优先：ShaderLibrary 已挂载时经 pack 枚举并取流；
                // 未挂载（离线工具/独立测试）回退物理目录扫描，行为不变。
                if (!registry.LoadFromPack(SHADER_LIBRARY_PACK_NAME))
                {
                    OSString root;
                    if (GetShaderLibraryRoot(root))
                        registry.LoadDirectory(root);
                    else
                        MLogError(MtlData, u8"[GlslModuleRegistry] ShaderLibrary unavailable: "
                                  u8"pack not mounted and physical root unresolved");
                }
                loaded = true;
            }
        }
        return registry;
    }
}

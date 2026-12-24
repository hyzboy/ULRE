#include <hgl/scene/assets/ShaderLibrarySource.h>

#include <hgl/asset/AssetSource.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Path.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/InputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <hgl/mtl/GlslModuleRegistry.h>
#include <hgl/mtl/ShaderLibraryPath.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/shader/RootIncludePath.h>
#include <hgl/sync/Mutex.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/Smart.h>
#include <hgl/type/StringList.h>
#include <hgl/utf.h>

namespace hgl::scene::assets
{
    namespace
    {
        bool IsAbsolutePath(const OSString &path)
        {
            return !path.IsEmpty()
                && (path[0] == HGL_DIRECTORY_SEPARATOR
                    || path[0] == '/'
                    || (path.Length() > 1 && path[1] == ':'));
        }

        bool ReadStreamToText(io::InputStream *stream, AnsiString &out_text)
        {
            out_text.Clear();
            if (!stream)
                return false;

            const int64 size = stream->GetSize();
            if (size <= 0 || size > 0x7FFFFFFF)
                return false;

            char *buffer = out_text.Resize(static_cast<int>(size));
            if (!buffer || stream->Read(buffer, size) != size)
            {
                out_text.Clear();
                return false;
            }
            return true;
        }

        bool ReadStreamToSource(io::InputStream *stream, shader::ShaderSource &out_text)
        {
            out_text.Clear();
            AnsiString raw;
            if (!ReadStreamToText(stream, raw))
                return false;
            if (!out_text.Assign(raw.c_str(), raw.Length()))
            {
                out_text.Clear();
                return false;
            }
            return true;
        }

        bool ReadPackModule(const AnsiString &raw_include_path,
                            mtl::GlslModuleTextInput &input)
        {
            if (!input.include_path.Assign(raw_include_path.c_str(), raw_include_path.Length()))
            {
                input.readable = false;
                input.read_error = AnsiString("invalid shader include path: ") + raw_include_path;
                return false;
            }

            const shader::ShaderIncludePath &include_path = input.include_path;
            input.source_path = ToOSString(include_path.c_str());

            OSString uri = OS_TEXT("pack(");
            uri += ToOSString(SHADER_LIBRARY_PACK_NAME);
            uri += OS_TEXT("):");
            uri += ToOSString(include_path.c_str());

            AnsiString error;
            AutoDelete<io::InputStream> stream(
                OpenAssetInputStream(uri, asset::AssetType::Unknown, &error));
            io::InputStream *stream_ptr = stream;
            const bool readable = stream_ptr != nullptr
                && ReadStreamToSource(stream_ptr, input.text);
            if (stream)
                stream->Close();

            input.readable = readable;
            if (!readable)
            {
                input.read_error = error.IsEmpty()
                    ? AnsiString("stream unavailable or incomplete")
                    : error;
            }
            return readable;
        }

        bool LoadMountedModules(mtl::GlslModuleRegistry &registry,
                                int &out_file_count,
                                int &out_error_count)
        {
            if (!GetMountedAssetSource(SHADER_LIBRARY_PACK_NAME))
                return false;

            AnsiStringList directories;
            AnsiStringList module_paths;
            directories.Add(AnsiString());

            for (int d = 0; d < directories.GetCount(); ++d)
            {
                ManagedArray<asset::SourceEntry> entries;
                const int listed = ListAssetDirectory(
                    directories[d], entries, SHADER_LIBRARY_PACK_NAME);
                if (listed < 0)
                {
                    MLogErrorF(SceneAsset,
                               "[ShaderLibrarySource] Pack directory not enumerable: {}",
                               SHADER_LIBRARY_PACK_NAME);
                    return false;
                }

                for (int e = 0; e < entries.GetCount(); ++e)
                {
                    const asset::SourceEntry *entry = entries[e];
                    if (!entry || entry->path.IsEmpty())
                        continue;

                    const AnsiString path(
                        reinterpret_cast<const char *>(entry->path.c_str()),
                        entry->path.Length());
                    if (entry->is_directory)
                        directories.Add(path);
                    else if (path.EndsWith(".glsl"))
                        module_paths.Add(path);
                }
            }

            ManagedArray<mtl::GlslModuleTextInput> inputs;
            int staging_errors = 0;
            for (int i = 0; i < module_paths.GetCount(); ++i)
            {
                mtl::GlslModuleTextInput *input = inputs.Create();
                if (!input)
                {
                    MLogErrorF(SceneAsset,
                               "[ShaderLibrarySource] Cannot stage module input: {}",
                               module_paths[i].c_str());
                    ++staging_errors;
                    continue;
                }
                ReadPackModule(module_paths[i], *input);
            }

            OSString origin = OS_TEXT("pack(");
            origin += ToOSString(SHADER_LIBRARY_PACK_NAME);
            origin += OS_TEXT(")");
            registry.LoadModuleTexts(inputs, origin, &out_file_count, &out_error_count);
            out_error_count += staging_errors;
            return true;
        }
    }

    bool GetShaderLibraryRoot(OSString &out_root)
    {
        out_root.Clear();

        OSString root;
        if (GetAssetMountRoot(AnsiString(SHADER_LIBRARY_PACK_NAME), root)
            && !root.IsEmpty())
        {
            if (!IsAbsolutePath(root))
            {
                OSString current_path;
                if (filesystem::GetCurrentPath(current_path))
                    root = (filesystem::Path(current_path) / root).ToOSString();
            }
            out_root = filesystem::NormalizeFilename(root);
            return !out_root.IsEmpty();
        }

        const OSString physical_root = mtl::GetShaderLibraryPath();
        if (physical_root.IsEmpty())
            return false;

        out_root = filesystem::NormalizeFilename(physical_root);
        return !out_root.IsEmpty();
    }

    bool ReadShaderLibraryText(const OSString &relative_path, AnsiString &out_text)
    {
        out_text.Clear();
        if (relative_path.IsEmpty())
            return false;

        if (GetMountedAssetSource(SHADER_LIBRARY_PACK_NAME))
        {
            OSString uri = OS_TEXT("pack(");
            uri += ToOSString(SHADER_LIBRARY_PACK_NAME);
            uri += OS_TEXT("):");
            uri += relative_path;

            AnsiString error;
            AutoDelete<io::InputStream> stream(
                OpenAssetInputStream(uri, asset::AssetType::Unknown, &error));
            const bool ok = stream && ReadStreamToText(stream, out_text);
            if (stream)
                stream->Close();
            if (!ok)
            {
                MLogErrorF(SceneAsset,
                           "[ShaderLibrarySource] Pack read failed: pack({}):{} ({})",
                           SHADER_LIBRARY_PACK_NAME, relative_path.c_str(),
                           error.IsEmpty() ? "stream unavailable or incomplete" : error.c_str());
            }
            return ok;
        }

        OSString root;
        if (!GetShaderLibraryRoot(root))
            return false;

        const OSString full_path = filesystem::NormalizeFilename(
            (filesystem::Path(root) / relative_path).ToOSString());
        io::OpenFileInputStream stream(full_path);
        if (!stream)
        {
            MLogErrorF(SceneAsset,
                       "[ShaderLibrarySource] Physical read failed: {}",
                       full_path.c_str());
            return false;
        }
        return ReadStreamToText(stream, out_text);
    }

    bool ReadShaderLibraryModuleText(const shader::ShaderIncludePath &include_path,
                                      shader::ShaderSource &out_text)
    {
        out_text.Clear();
        if (include_path.Length() == 0)
            return false;

        AnsiString raw_text;
        if (!ReadShaderLibraryText(ToOSString(include_path.c_str()), raw_text))
            return false;
        return out_text.Assign(raw_text.c_str(), raw_text.Length());
    }

    shader::ShaderSource LoadShaderLibrarySourceText(const char *relative_path)
    {
        shader::ShaderSource result;
        if (!relative_path || !relative_path[0])
            return result;

        AnsiString text;
        if (!ReadShaderLibraryText(ToOSString(relative_path), text) || text.IsEmpty())
        {
            MLogErrorF(SceneAsset,
                       "[ShaderLibrarySource] Failed to read shader source: {}",
                       relative_path);
            return result;
        }
        if (!result.Assign(text.c_str(), text.Length()))
            result.Clear();
        return result;
    }

    mtl::GlslModuleRegistry &GetShaderLibraryModuleRegistry()
    {
        static mtl::GlslModuleRegistry registry;
        static Mutex load_mutex;
        static bool loaded = false;

        MutexLock lock(&load_mutex);
        if (!loaded)
        {
            int file_count = 0;
            int error_count = 0;
            if (!LoadMountedModules(registry, file_count, error_count))
            {
                OSString root;
                if (GetShaderLibraryRoot(root))
                    registry.LoadDirectory(root, &file_count, &error_count);
                else
                    MLogErrorF(SceneAsset,
                               "[ShaderLibrarySource] ShaderLibrary unavailable: pack not mounted and physical root unresolved");
            }
            loaded = true;
        }
        return registry;
    }
}

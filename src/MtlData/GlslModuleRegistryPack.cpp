#include <hgl/mtl/GlslModuleRegistry.h>
#include <hgl/mtl/ShaderLibraryPath.h>
#include <hgl/mtl/ShaderLibraryPack.h>
#include <hgl/scene/assets/AssetSourceMount.h>

#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <hgl/sync/Mutex.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/StringList.h>
#include <hgl/utf.h>

namespace hgl::mtl
{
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
                MLogErrorF(MtlData,"[GlslModuleRegistry] Pack directory not enumerable: {}",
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
                MLogErrorF(MtlData,"[GlslModuleRegistry] Failed to read pack code-module: {} ({})",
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
                        MLogErrorF(MtlData,"[GlslModuleRegistry] ShaderLibrary unavailable: pack not mounted and physical root unresolved");
                }
                loaded = true;
            }
        }
        return registry;
    }
}

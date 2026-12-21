#pragma once
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/type/String.h>
#include <hgl/type/StdString.h>
#include <hgl/type/ValueArray.h>
#include <cstring>
#include <string>

namespace asset_example
{
    inline hgl::OSString ToOS(const char *path)
    {
        return hgl::ToOSString(std::string(path ? path : ""));
    }

    // Resolve an asset path relative to repo root (cwd) or by walking up from
    // the executable directory (build/out/<Config>/<exe>).
    inline bool ResolveAssetPath(const char *relative, hgl::OSString &out)
    {
        const std::string rel = relative ? relative : "";
        const std::string prefixes[] = { "", "../../../../", "../../../", "../../", "../" };
        for (int i = 0; i < 5; ++i)
        {
            const hgl::OSString candidate = hgl::ToOSString(prefixes[i] + rel);
            if (hgl::filesystem::FileExist(candidate))
            {
                out = candidate;
                return true;
            }
        }
        out = hgl::ToOSString(rel);
        return false;
    }

    inline bool FileContainsAll(const hgl::OSString &path, const char *const *tokens, int token_count)
    {
        hgl::io::OpenFileInputStream in(path);
        if (!in) { GLogError(u8"cannot open: %ls", path.c_str()); return false; }
        hgl::ValueArray<unsigned char> data;
        unsigned char buf[65536];
        for (;;)
        {
            const int64_t n = in->Read(buf, sizeof(buf));
            if (n <= 0) break;
            data.Add(buf, static_cast<int64_t>(n));
        }
        if (data.GetCount() == 0) { GLogError(u8"empty file: %ls", path.c_str()); return false; }
        const char *begin = reinterpret_cast<const char *>(data.GetData());
        const size_t size = static_cast<size_t>(data.GetCount());
        for (int i = 0; i < token_count; ++i)
        {
            const size_t len = std::strlen(tokens[i]);
            bool found = false;
            if (size >= len)
            {
                for (size_t p = 0; p + len <= size; ++p)
                    if (std::memcmp(begin + p, tokens[i], len) == 0) { found = true; break; }
            }
            if (!found) { GLogError(u8"token not found: %s in %ls", tokens[i], path.c_str()); return false; }
        }
        GLogInfo(u8"verified: %ls (%u bytes)", path.c_str(), static_cast<unsigned>(size));
        return true;
    }

    inline bool FileContainsAll(const char *relative_path, const char *const *tokens, int token_count)
    {
        hgl::OSString resolved;
        ResolveAssetPath(relative_path, resolved);
        return FileContainsAll(resolved, tokens, token_count);
    }
}



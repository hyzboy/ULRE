#pragma once
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <hgl/type/StdString.h>
#include <hgl/type/ValueArray.h>
#include <cstring>
#include <string>

namespace asset_example
{
    inline bool FileContainsAll(const char *path, const char *const *tokens, int token_count)
    {
        const hgl::OSString os_path = hgl::ToOSString(std::string(path));
        hgl::io::OpenFileInputStream in(os_path);
        if (!in) { GLogError(u8"cannot open: %s", path); return false; }
        hgl::ValueArray<unsigned char> data;
        unsigned char buf[65536];
        for (;;)
        {
            const int64_t n = in->Read(buf, sizeof(buf));
            if (n <= 0) break;
            data.Add(buf, static_cast<int64_t>(n));
        }
        if (data.GetCount() == 0) { GLogError(u8"empty file: %s", path); return false; }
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
            if (!found) { GLogError(u8"token not found: %s in %s", tokens[i], path); return false; }
        }
        GLogInfo(u8"verified: %s (%u bytes)", path, static_cast<unsigned>(size));
        return true;
    }
}

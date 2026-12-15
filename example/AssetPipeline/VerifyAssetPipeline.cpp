#include <hgl/log/Log.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <hgl/type/StdString.h>
#include <string>

int main(int argc, char **argv)
{
    if (argc < 2)
    {
        GLogError(u8"usage: VerifyAssetPipeline <file1> [file2 ...]");
        return 1;
    }
    int failed = 0;
    for (int i = 1; i < argc; ++i)
    {
        const hgl::OSString path = hgl::ToOSString(std::string(argv[i]));
        if (!hgl::filesystem::FileExist(path))
        {
            GLogError(u8"missing: %s", argv[i]);
            ++failed;
            continue;
        }
        hgl::io::OpenFileInputStream in(path);
        if (!in || in->Tell() <= 0)
        {
            GLogError(u8"empty or unreadable: %s", argv[i]);
            ++failed;
            continue;
        }
        GLogInfo(u8"ok: %s (bytes=%lld)", argv[i], static_cast<long long>(in->Tell()));
    }
    return failed == 0 ? 0 : 1;
}

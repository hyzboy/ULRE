#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <hgl/type/StdString.h>
#include <string>

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(hgl::OSString(OS_TEXT("VerifyAssetPipeline")));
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
        char probe = 0;
        if (!in || in->Read(&probe, 1) != 1)
        {
            GLogError(u8"empty or unreadable: %s", argv[i]);
            ++failed;
            continue;
        }
        GLogInfo(u8"ok: %s", argv[i]);
    }
    return failed == 0 ? 0 : 1;
}

#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>

#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Path.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/mtl/GlslModuleRegistry.h>
#include <hgl/mtl/ShaderLibraryPath.h>
#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/utf.h>

using namespace hgl;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool passed, const char *description)
    {
        ++g_checks;
        if (!passed)
        {
            ++g_failed;
            GLogError(u8"TestShaderLibrarySource 失败: %s", description);
        }
        return passed;
    }

    OSString Join(const OSString &root, const char *relative)
    {
        return (filesystem::Path(root) / ToOSString(relative)).ToOSString();
    }

    bool WriteBytes(const OSString &path, const char *data, const int size)
    {
        AutoDelete<io::FileOutputStream> stream(io::CreateFileOutputStream(path));
        if (!stream || !data || size < 0)
            return false;
        return stream->Write(data, size) == size;
    }

    bool WriteText(const OSString &path, const char *text)
    {
        if (!text)
            return false;
        const AnsiString value(text);
        return WriteBytes(path, value.c_str(), value.Length());
    }

    bool PrepareRoot(const OSString &root)
    {
        return filesystem::MakePath(Join(root, "domain"))
            && filesystem::MakePath(Join(root, "module"))
            && filesystem::MakePath(Join(root, "contract"));
    }

    bool Contains(const AnsiString &text, const char *expected)
    {
        return text.FindSubStringPosition(AnsiString(expected)) >= 0;
    }

    bool Contains(const shader::ShaderSource &text, const char *expected)
    {
        return text.ToAnsiString().FindSubStringPosition(AnsiString(expected)) >= 0;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestShaderLibrarySource"));

    OSString current_path;
    if (!filesystem::GetCurrentPath(current_path))
        return 1;

    const OSString pack_root =
        (filesystem::Path(current_path)
         / OSString(OS_TEXT("build/test_shader_library_pack"))).ToOSString();
    const OSString fallback_root =
        (filesystem::Path(current_path)
         / OSString(OS_TEXT("build/test_shader_library_fallback"))).ToOSString();

    PrepareRoot(pack_root);
    PrepareRoot(fallback_root);

    const char *provider_text =
        "// @ulre begin\n"
        "// @ulre name source_layer_provider\n"
        "// @ulre end\n"
        "float source_layer_value = 1.0;\n";
    const char *consumer_text =
        "// @ulre begin\n"
        "// @ulre name source_layer_consumer\n"
        "// @ulre uses source_layer_provider\n"
        "// @ulre end\n"
        "#include <module/provider.glsl>\n";
    const OSString provider_path = Join(pack_root, "module/provider.glsl");
    const OSString consumer_path = Join(pack_root, "module/consumer.glsl");
    const OSString missing_pack_path = Join(pack_root, "contract/shared.txt");
    const OSString binary_pack_path = Join(pack_root, "contract/binary.dat");
    const OSString fallback_path = Join(fallback_root, "contract/shared.txt");
    const char binary_payload[] = {'p', 'a', '\0', 'c', 'k'};

    Check(WriteText(provider_path, provider_text), "pack provider fixture created");
    Check(WriteText(consumer_path, consumer_text), "pack consumer fixture created");
    Check(WriteText(missing_pack_path, "pack copy\n"), "pack read-failure fixture created");
    Check(WriteBytes(binary_pack_path, binary_payload, int(sizeof(binary_payload))),
          "pack embedded-NUL fixture created");
    Check(WriteText(fallback_path, "physical fallback\n"), "physical fallback fixture created");

    const wchar_t *saved_env = _wgetenv(mtl::kShaderLibraryPathEnvironmentVariable);
    const OSString saved_env_value =
        saved_env && saved_env[0] ? OSString(saved_env) : OSString();
    const OSString env_name(OS_TEXT("ULRE_SHADERLIBRARY_PATH"));
    _wputenv((env_name + OS_TEXT("=") + fallback_root).c_str());

    scene::AssetSourceMountConfig config;
    config.name = AnsiString(scene::assets::SHADER_LIBRARY_PACK_NAME);
    config.root = pack_root;
    config.build_index = true;
    config.load_manifest = false;
    config.save_manifest = false;
    config.only_read = true;

    AnsiString mount_error;
    const bool mounted = scene::MountAssetSource(config, &mount_error);
    Check(mounted, "ShaderLibrary test source mounts");
    if (mounted)
    {
        OSString resolved_root;
        Check(scene::assets::GetShaderLibraryRoot(resolved_root)
                  && filesystem::NormalizeFilename(resolved_root)
                      == filesystem::NormalizeFilename(pack_root),
              "mounted package root takes precedence over the environment path");

        AnsiString provider;
        Check(scene::assets::ReadShaderLibraryText(OS_TEXT("module/provider.glsl"), provider)
                  && Contains(provider, "source_layer_value"),
              "mounted package text is read through the asset source");

        shader::ShaderSource normalized_module;
        shader::ShaderIncludePath module_path;
        Check(module_path.Assign("module/provider.glsl"),
              "module include path is constructed as typed semantic value");
        Check(scene::assets::ReadShaderLibraryModuleText(
                  module_path, normalized_module)
                  && Contains(normalized_module, "source_layer_value"),
              "normalized module include path reads package text");
        AnsiString binary_raw;
        Check(scene::assets::ReadShaderLibraryText(OS_TEXT("contract/binary.dat"), binary_raw)
                  && binary_raw.Length() == int(sizeof(binary_payload))
                  && binary_raw[2] == '\0',
              "package text read preserves embedded NUL bytes");
        shader::ShaderIncludePath binary_path;
        shader::ShaderSource binary_source;
        Check(binary_path.Assign("contract/binary.dat")
                  && scene::assets::ReadShaderLibraryModuleText(binary_path, binary_source)
                  && binary_source.Length() == int(sizeof(binary_payload))
                  && binary_source.ContainsNul() && !binary_source.IsAbiSafe(),
              "typed module text read preserves embedded NUL bytes");

        shader::ShaderIncludePath invalid_path;
        Check(!invalid_path.Assign("../escape.glsl")
                  && invalid_path.IsEmpty(),
              "module include path cannot escape its root");
        Check(!invalid_path.Assign("generated/temp.glsl")
                  && invalid_path.IsEmpty(),
              "generated module paths are rejected at the semantic boundary");

        mtl::GlslModuleRegistry &registry =
            scene::assets::GetShaderLibraryModuleRegistry();
        const auto *consumer = registry.FindByName("source_layer_consumer");
        Check(consumer && consumer->dependency_count == 1
                  && consumer->dependencies
                  && AnsiString(consumer->dependencies[0].module_name).Compare(
                         "source_layer_provider") == 0,
              "global module registry loads package texts in one dependency-aware batch");

        Check(filesystem::FileDelete(missing_pack_path),
              "remove indexed pack file to simulate a read failure");
        AnsiString shared_text;
        Check(!scene::assets::ReadShaderLibraryText(OS_TEXT("contract/shared.txt"), shared_text),
              "a mounted package read failure does not fall back to the physical root");

        scene::UnmountAssetSource(AnsiString(scene::assets::SHADER_LIBRARY_PACK_NAME));
        Check(scene::assets::GetShaderLibraryRoot(resolved_root)
                  && filesystem::NormalizeFilename(resolved_root)
                      == filesystem::NormalizeFilename(fallback_root),
              "unmounted source uses the validated environment root");
        Check(scene::assets::ReadShaderLibraryText(OS_TEXT("contract/shared.txt"), shared_text)
                  && Contains(shared_text, "physical fallback"),
              "physical root is used when the package is not mounted");
    }

    if (!saved_env_value.IsEmpty())
        _wputenv((env_name + OS_TEXT("=") + saved_env_value).c_str());
    else
        _wputenv(env_name.c_str());

    scene::UnmountAssetSource(AnsiString(scene::assets::SHADER_LIBRARY_PACK_NAME));
    filesystem::FileDelete(provider_path);
    filesystem::FileDelete(consumer_path);
    filesystem::FileDelete(missing_pack_path);
    filesystem::FileDelete(binary_pack_path);
    filesystem::FileDelete(fallback_path);
    filesystem::DeletePath(Join(pack_root, "module"));
    filesystem::DeletePath(Join(pack_root, "contract"));
    filesystem::DeletePath(Join(pack_root, "domain"));
    filesystem::DeletePath(Join(fallback_root, "contract"));
    filesystem::DeletePath(Join(fallback_root, "module"));
    filesystem::DeletePath(Join(fallback_root, "domain"));
    filesystem::DeletePath(pack_root);
    filesystem::DeletePath(fallback_root);

    if (g_failed != 0)
    {
        GLogError(u8"TestShaderLibrarySource 失败 %d 项 / %d 项", g_failed, g_checks);
        return 1;
    }
    GLogInfo(u8"TestShaderLibrarySource 全部通过：%d 项断言", g_checks);
    return 0;
}

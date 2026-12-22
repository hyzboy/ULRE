#pragma once

#include <hgl/type/String.h>

namespace hgl::mtl
{
    class GlslModuleRegistry;
}

namespace hgl::scene::assets
{
    inline constexpr const char *SHADER_LIBRARY_PACK_NAME = "ShaderLibrary";

    // Resolves to the mounted package root first, then to the configured physical root.
    bool GetShaderLibraryRoot(OSString &out_root);

    // Reads from the mounted package when present; read failures do not fall back.
    bool ReadShaderLibraryText(const OSString &relative_path, AnsiString &out_text);

    // Normalizes a root include path and rejects generated or escaping module paths.
    bool ReadShaderLibraryModuleText(const AnsiString &include_path, AnsiString &out_text);

    AnsiString LoadShaderLibrarySourceText(const char *relative_path);

    // Lazily loads the mounted package modules, or scans the physical root if unmounted.
    mtl::GlslModuleRegistry &GetShaderLibraryModuleRegistry();
}

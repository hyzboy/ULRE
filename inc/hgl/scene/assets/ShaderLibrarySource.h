#pragma once

#include <hgl/type/String.h>
#include <hgl/shader/ShaderSemanticTypes.h>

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

    // Reads a root-relative module; invalid/generated/escaping paths are rejected by ShaderIncludePath.
    bool ReadShaderLibraryModuleText(const shader::ShaderIncludePath &include_path, shader::ShaderSource &out_text);

    shader::ShaderSource LoadShaderLibrarySourceText(const char *relative_path);

    // Lazily loads the mounted package modules, or scans the physical root if unmounted.
    mtl::GlslModuleRegistry &GetShaderLibraryModuleRegistry();
}

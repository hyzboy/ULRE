#pragma once

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl {}

#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Path.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/shader/RootIncludePath.h>
#include <hgl/utf.h>

namespace hgl::mtl
{
    /// Resolve only against root; no common/local fallback or absolute/escaping includes.
    inline OSString ResolveShaderLibraryModulePath(
        const OSString &root, const AnsiString &include_path)
    {
        if (root.IsEmpty() || include_path.IsEmpty())
            return {};

        AnsiString relative = include_path;
        if (!hgl::shader::NormalizeRootIncludePath(relative.c_str()))
            return {};
        relative.Resize(hgl::strlen(relative.c_str()));
        const OSString candidate = filesystem::NormalizeFilename(
            (filesystem::Path(root) / ToOSString(relative.c_str())).ToOSString());
        if (filesystem::FileExist(candidate))
            return candidate;
        return {};
    }

    /// 环境变量覆盖项：优先级高于 requested_path 与向上搜索。
    /// 指向的目录必须本身是 ShaderLibrary 根（含 domain/ 与 module/ 子目录）。
    inline constexpr const wchar_t *kShaderLibraryPathEnvironmentVariable =
        L"ULRE_SHADERLIBRARY_PATH";

    inline AnsiString ShaderLibraryPathToUTF8(const OSString &path)
    {
        const U8String utf8 = ToU8String(path);
        return AnsiString(
            reinterpret_cast<const char *>(utf8.c_str()),
            static_cast<int>(utf8.Length()));
    }

    inline bool IsShaderLibraryRoot(const hgl::filesystem::Path &path)
    {
        return path.IsDirectory()
            && (path / OSString(OS_TEXT("domain"))).IsDirectory()
            && (path / OSString(OS_TEXT("module"))).IsDirectory();
    }

    inline OSString GetShaderLibraryPath(const OSString &requested_path)
    {
        // Resolved candidates visited across every lookup stage, reported in
        // full when the library root cannot be found.
        AnsiString search_chain;
        auto record_candidate = [&search_chain](const OSString &candidate)
        {
            if (!search_chain.IsEmpty())
                search_chain += "; ";
            search_chain += ShaderLibraryPathToUTF8(candidate);
        };

        // 1. Environment variable override (highest priority).
        const wchar_t *env_value = _wgetenv(kShaderLibraryPathEnvironmentVariable);
        if (env_value && env_value[0] != L'\0')
        {
            const hgl::filesystem::Path env_root(env_value);
            record_candidate(OSString(env_value));
            if (IsShaderLibraryRoot(env_root))
                return OSString(env_value);

            const AnsiString env_path = ShaderLibraryPathToUTF8(OSString(env_value));
            MLogWarningF(ECSCore,"[ShaderLibraryPath] ULRE_SHADERLIBRARY_PATH points to a non-ShaderLibrary root: {} (ignored)",
                env_path.c_str());
        }

        // 2. Explicit request.
        const OSString requested(requested_path);
        const hgl::filesystem::Path requested_root(requested);
        if (!requested.IsEmpty() && IsShaderLibraryRoot(requested_root))
            return requested;

        const OSString relative_name = requested.IsEmpty()
            ? OSString(OS_TEXT("ShaderLibrary"))
            : requested;

        auto search_from = [&](const OSString &start)
        {
            hgl::filesystem::Path current(start);
            for (uint32 depth = 0; depth < 64 && !current.IsEmpty(); ++depth)
            {
                const hgl::filesystem::Path candidate = current / relative_name;
                record_candidate(candidate.ToOSString());
                if (IsShaderLibraryRoot(candidate))
                    return candidate.ToOSString();

                const hgl::filesystem::Path parent = current.GetParent();
                if (parent == current)
                    break;
                current = parent;
            }
            return OSString();
        };

        OSString program_path;
        if (hgl::filesystem::GetCurrentProgramPath(program_path))
        {
            const OSString found = search_from(program_path);
            if (!found.IsEmpty())
                return found;
        }

        OSString current_path;
        if (hgl::filesystem::GetCurrentPath(current_path))
        {
            const OSString found = search_from(current_path);
            if (!found.IsEmpty())
                return found;
        }

        // 3. Failure: report the complete search chain.
        MLogErrorF(ECSCore,"[ShaderLibraryPath] ShaderLibrary root not found. Set ULRE_SHADERLIBRARY_PATH to the ShaderLibrary directory (or run from a location that contains it). Searched: {}",
            search_chain.IsEmpty() ? "<none>" : search_chain.c_str());
        return requested.IsEmpty() ? OSString(OS_TEXT("ShaderLibrary")) : requested;
    }

    inline OSString GetShaderLibraryPath(const char *requested_path = nullptr)
    {
        return GetShaderLibraryPath(
            ToOSString(requested_path ? requested_path : ""));
    }
}

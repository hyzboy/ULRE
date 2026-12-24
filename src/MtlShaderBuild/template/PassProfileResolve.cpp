#include <hgl/mtl/PassProfile.h>
#include <hgl/mtl/ResolvedPassProfile.h>
#include <hgl/mtl/GlslModuleRegistry.h>
#include <hgl/mtl/ShaderCodeResourceManifest.h>
#include <hgl/mtl/ShaderLibraryPath.h>

#include<hgl/mtl/MtlIncludes.h>

// 渲染模板的「生成期面」：只有这里才需要读 ShaderLibrary 里的 GLSL 模块清单，
// 用来核对 module root 的 include 路径、构建整张模块图、闭合能力声明。
//
// 发行形态（ULRE_ENABLE_SHADER_PROGRAM_BUILD=0）里 ShaderLibrary 根本不存在，所以这一侧
// 跟着 ULRE.ShaderProgramBuild 一起退出构建；运行时的结构校验在
// src/MtlData/PassProfile.cpp（同名重载，不吃 registry）。

namespace hgl::mtl
{
    namespace
    {
        bool SetFailure(
            PassProfileValidationDiagnostic &diagnostic,
            const PassProfileValidationError error,
            const PassProfileRequest &request,
            const ShaderModuleSlotRole role = ShaderModuleSlotRole::Unknown,
            const AnsiString &module_name = {}) noexcept
        {
            diagnostic.error = error;
            diagnostic.profile_id = request.profile_id;
            diagnostic.role = role;
            diagnostic.module_name = module_name;
            return false;
        }

        bool ResolveModuleRoot(
            const PassProfileRequest &request,
            const PassProfileModuleRoot &root,
            const GlslModuleRegistry &registry,
            PassProfileModuleRoot &out_root,
            PassProfileValidationDiagnostic &diagnostic)
        {
            const GlslModuleDefinition *module =
                registry.FindByName(root.module_name.c_str());
            const GlslModuleFileData *source =
                registry.FindFileByName(root.module_name.c_str());
            const auto fail = [&](const PassProfileValidationError error)
            {
                SetFailure(diagnostic, error, request, root.role, root.module_name);
                diagnostic.include_path = root.include_path;
                diagnostic.expected_include_path = source
                    ? source->include_path.ToAnsiString() : AnsiString();
                return false;
            };
            if (!module)
                return fail(PassProfileValidationError::ModuleNotFound);
            if (module->slot_role != root.role)
                return fail(PassProfileValidationError::ModuleSlotMismatch);
            if (!source)
                return fail(PassProfileValidationError::ModuleSourceMissing);

            const AnsiString source_include_path = source->include_path.ToAnsiString();
            const AnsiString &query_include =
                root.include_path.IsEmpty() ? source_include_path : root.include_path;

            OSString expected;
            OSString actual;
            if (source->source_root.IsEmpty())
            {
                // 包内来源（pack(...)）：没有物理根目录，身份就是归一化后的
                // '/'分隔 include 路径本身，与 source_path（同为相对包根）直接比对。
                const auto pack_identity = [](const AnsiString &include_path) -> OSString
                {
                    AnsiString relative = include_path;
                    if (!hgl::shader::NormalizeRootIncludePath(relative.c_str()))
                        return {};
                    int normalized_length = 0;
                    const char *const normalized_data = relative.c_str();
                    while (normalized_length < relative.Length() && normalized_data[normalized_length] != '\0')
                        ++normalized_length;
                    relative.Resize(normalized_length);
                    return ToOSString(relative.c_str());
                };
                expected = pack_identity(source_include_path);
                actual = pack_identity(query_include);
            }
            else
            {
                expected = ResolveShaderLibraryModulePath(
                    source->source_root, source_include_path);
                actual = ResolveShaderLibraryModulePath(
                    source->source_root, query_include);
            }
            if (expected.IsEmpty() || actual.IsEmpty())
                return fail(PassProfileValidationError::IncludePathNotFound);
#if HGL_OS == HGL_OS_Windows
            const bool same_file = actual.CompareCaseInsensitive(source->source_path) == 0
                && expected.CompareCaseInsensitive(source->source_path) == 0;
#else
            const bool same_file = actual == source->source_path
                && expected == source->source_path;
#endif
            if (!same_file)
                return fail(PassProfileValidationError::IncludePathNameMismatch);

            out_root = root;
            out_root.include_path = source_include_path;
            return true;
        }
    }

    bool ValidatePassProfileRequest(
        const PassProfileRequest &request,
        const GlslModuleRegistry &module_registry,
        PassProfileValidationDiagnostic &out_diagnostic,
        ShaderCodeResourceManifest *out_manifest) noexcept
    {
        // 先做结构校验（数据面），再核 GLSL 模块清单。
        if (!ValidatePassProfileRequest(request, out_diagnostic))
            return false;

        const char *root_names[MaxPassProfileModuleRoots]{};
        for (uint32 index = 0; index < request.module_root_count; ++index)
        {
            const PassProfileModuleRoot &root = request.module_roots[index];
            PassProfileModuleRoot resolved_root;
            if (!ResolveModuleRoot(
                    request, root, module_registry, resolved_root, out_diagnostic))
                return false;
            root_names[index] =
                module_registry.FindByName(root.module_name.c_str())->name;
        }

        // 校验过程必须构建整张模块图；调用方可复用该结果（见 out_manifest）。
        ShaderCodeResourceManifest local_manifest;
        ShaderCodeResourceManifest *manifest =
            out_manifest ? out_manifest : &local_manifest;

        if (!BuildShaderCodeResourceManifest(
                root_names,
                request.module_root_count,
                *manifest,
                &module_registry))
            return SetFailure(
                out_diagnostic,
                PassProfileValidationError::ModuleGraphInvalid,
                request);

        // 能力闭合必须基于整张依赖图（含传递依赖），不能只看 roots——
        // 仅统计 roots 会漏掉依赖模块声明的 required_capabilities。
        uint32 provided_capabilities = 0;
        uint32 required_capabilities = 0;
        for (uint32 index = 0; index < manifest->code_module_count; ++index)
        {
            const GlslModuleDefinition *definition =
                module_registry.FindByName(manifest->code_module_names[index]);
            if (!definition)
                return SetFailure(
                    out_diagnostic,
                    PassProfileValidationError::ModuleGraphInvalid,
                    request);
            provided_capabilities |= definition->provided_capabilities;
            required_capabilities |= definition->required_capabilities;
        }
        if ((required_capabilities & ~provided_capabilities) != 0)
            return SetFailure(
                out_diagnostic,
                PassProfileValidationError::MissingModuleCapability,
                request,
                ShaderModuleSlotRole::Unknown,
                "");
        return true;
    }

    bool ResolvePassProfile(
        const PassProfileRequest &request,
        const GlslModuleRegistry &module_registry,
        ResolvedPassProfile &out_profile,
        PassProfileValidationDiagnostic &out_diagnostic) noexcept
    {
        out_profile = {};
        // 校验内部已构建整张模块图，此处直接复用——不必再构建一次。
        if (!ValidatePassProfileRequest(
                request, module_registry, out_diagnostic,
                &out_profile.manifest))
            return false;

        const PassProfileDefinition *definition =
            FindPassProfile(request.profile_id);
        out_profile.definition = definition;
        out_profile.request = request;
        out_profile.module_root_count = request.module_root_count;
        for (uint32 index = 0; index < request.module_root_count; ++index)
        {
            if (!ResolveModuleRoot(
                    request, request.module_roots[index], module_registry,
                    out_profile.request.module_roots[index], out_diagnostic))
                return false;
            const GlslModuleDefinition *module =
                module_registry.FindByName(
                    request.module_roots[index].module_name.c_str());
            if (!module)
                return SetFailure(
                    out_diagnostic,
                    PassProfileValidationError::ModuleNotFound,
                    request,
                    request.module_roots[index].role,
                    request.module_roots[index].module_name);
            out_profile.module_roots[index] = module;
        }
        hgl::hash::FNV1aHasher64 hash;
        hash << out_profile.request.GetHash() << out_profile.manifest.stable_hash;
        out_profile.stable_hash = hash;
        return out_profile.IsValid();
    }
}

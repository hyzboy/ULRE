#include <hgl/mtl/ScenePassProfileResolver.h>
#include <hgl/mtl/ResolvedPassProfile.h>
#include <hgl/mtl/GlslModuleRegistry.h>
#include <hgl/mtl/ShaderLibraryPath.h>
#include <hgl/mtl/ShaderCompilerProfileAPI.h>
#include <hgl/ShaderCompilerAPI.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/time/Time.h>

#include<hgl/mtl/MtlIncludes.h>

using namespace hgl;
using namespace hgl::mtl;

namespace
{
    bool Check(const bool success, const char *message)
    {
        if (!success)
            GLogError(u8"[ProviderIdentityRegression] %s", message);
        return success;
    }

    class FixtureDirectory
    {
        ManagedArray<OSString> files;

    public:
        OSString root;

        bool Init()
        {
            OSString current;
            if (!filesystem::GetCurrentPath(current))
                return false;
            root = (filesystem::Path(current) / ToOSString(
                (AnsiString("provider-identity-")
                    + AnsiString::numberOf(GetTimeUs())).c_str())).ToOSString();
            return filesystem::MakePath(root);
        }

        bool Write(const AnsiString &relative, const AnsiString &code)
        {
            const filesystem::Path path =
                filesystem::Path(root) / ToOSString(relative.c_str());
            if (!filesystem::MakePath(path.GetParent().ToOSString()))
                return false;
            *files.Create() = path.ToOSString();
            return filesystem::SaveMemoryToFile(
                path.ToOSString(), code.c_str(), code.Length()) == code.Length();
        }

        ~FixtureDirectory()
        {
            for (int i = 0; i < files.GetCount(); ++i)
            {
                const OSString &file = *files[i];
                if (filesystem::FileExist(file) && !filesystem::FileDelete(file))
                    GLogWarning(u8"Cannot remove provider fixture: %ls", file.c_str());
            }
            if (!root.IsEmpty())
            {
                const OSString common =
                    (filesystem::Path(root) / OSString(OS_TEXT("common"))).ToOSString();
                if (filesystem::IsDirectory(common) && !filesystem::DeletePath(common))
                    GLogWarning(u8"Cannot remove fixture directory: %ls", common.c_str());
                if (!filesystem::DeletePath(root))
                    GLogWarning(u8"Cannot remove fixture directory: %ls", root.c_str());
            }
        }
    };

    AnsiString ModuleText(const AnsiString &name, const mtl::ShaderModuleSlotRole role)
    {
        return AnsiString("// @ulre begin\n// @ulre name ") + name
            + "\n// @ulre kind Utility\n// @ulre slot "
            + mtl::GetShaderModuleSlotRoleName(role) + "\n// @ulre end\n";
    }

    bool RunProviderIdentityRegression()
    {
        FixtureDirectory fixtures;
        if (!Check(fixtures.Init(), "create fixture directory"))
            return false;
        mtl::PassProfileRequest request;
        request.profile_id = mtl::PassProfileID::ForwardLitShadowedAO;
        request.profile_version = 1;
        const auto *definition = mtl::FindPassProfile(request.profile_id);
        for (uint32 i = 0; i < definition->slot_count; ++i)
        {
            const mtl::ShaderModuleSlotRole role = definition->slots[i].role;
            const AnsiString name =
                AnsiString("provider_") + mtl::GetShaderModuleSlotRoleName(role);
            if (!Check(fixtures.Write(
                    AnsiString("module_") + AnsiString::numberOf(i) + ".glsl",
                    ModuleText(name, role)), "write named provider")
             || !Check(request.AddModuleRoot(role, name), "add name-only root"))
                return false;
        }
        if (!Check(fixtures.Write(
                "common/shared.glsl",
                ModuleText("common_source", mtl::ShaderModuleSlotRole::MaterialSourceProvider)),
                "write common search fixture"))
            return false;

        mtl::GlslModuleRegistry registry;
        int count = 0, errors = 0;
        // 计数随 ForwardLitSlots 演进：每个槽一个模块文件 + common 一个
        const int expected_module_count = static_cast<int>(definition->slot_count) + 1;
        if (!Check(registry.LoadDirectory(
                filesystem::Path(fixtures.root).GetFilename(), &count, &errors)
                && errors == 0 && count == expected_module_count,
                "load file-backed providers"))
            return false;
        mtl::ResolvedPassProfile canonical;
        mtl::PassProfileValidationDiagnostic diagnostic;
        if (!Check(mtl::ResolvePassProfile(request, registry, canonical, diagnostic),
                "resolve name-only source/NTB/surface"))
            return false;
        for (uint32 i = 0; i < request.module_root_count; ++i)
        {
            const auto *source = registry.FindFileByName(
                request.module_roots[i].module_name.c_str());
            if (!Check(source && canonical.request.module_roots[i].include_path
                    == source->include_path.ToAnsiString(), "canonical include from registry"))
                return false;
        }
        FixtureDirectory relocated;
        if (!Check(relocated.Init(), "create relocated library"))
            return false;
        for (uint32 i = 0; i < request.module_root_count; ++i)
        {
            const auto *source = registry.FindFileByName(
                request.module_roots[i].module_name.c_str());
            if (!Check(relocated.Write(source->include_path.ToAnsiString(), source->glsl_code.ToAnsiString()),
                    "copy relocated provider"))
                return false;
        }
        mtl::GlslModuleRegistry relocated_registry;
        mtl::ResolvedPassProfile relocated_template;
        if (!Check(relocated_registry.LoadDirectory(relocated.root, &count, &errors)
                && errors == 0
                && mtl::ResolvePassProfile(
                    request, relocated_registry, relocated_template, diagnostic)
                && relocated_template.stable_hash == canonical.stable_hash,
                "physical library root does not affect stable identity"))
            return false;

        mtl::PassProfileRequest alias = canonical.request;
        alias.module_roots[0].include_path = "common\\..\\module_0.glsl";
        mtl::ResolvedPassProfile resolved;
        if (!Check(mtl::ResolvePassProfile(alias, registry, resolved, diagnostic)
                && resolved.stable_hash == canonical.stable_hash,
                "dot/backslash aliases preserve canonical identity"))
            return false;
        alias.module_roots[0].include_path = "../module_0.glsl";
        if (!Check(!mtl::ResolvePassProfile(alias, registry, resolved, diagnostic)
                && diagnostic.error == mtl::PassProfileValidationError::IncludePathNotFound,
                "reject escape above the include root"))
            return false;
        alias.module_roots[0].include_path = "module_1.glsl";
        if (!Check(!mtl::ResolvePassProfile(alias, registry, resolved, diagnostic)
                && diagnostic.error == mtl::PassProfileValidationError::IncludePathNameMismatch
                && diagnostic.expected_include_path == "module_0.glsl",
                "reject name/path mismatch with source context"))
            return false;
        alias.module_roots[0].include_path = "missing.glsl";
        if (!Check(!mtl::ResolvePassProfile(alias, registry, resolved, diagnostic)
                && diagnostic.error == mtl::PassProfileValidationError::IncludePathNotFound,
                "reject missing include"))
            return false;
        alias = request;
        alias.module_roots[0].module_name = request.module_roots[1].module_name;
        if (!Check(!mtl::ResolvePassProfile(alias, registry, resolved, diagnostic)
                && diagnostic.error == mtl::PassProfileValidationError::ModuleSlotMismatch,
                "reject wrong slot"))
            return false;
        alias.module_roots[0].module_name = "unknown_provider";
        if (!Check(!mtl::ResolvePassProfile(alias, registry, resolved, diagnostic)
                && diagnostic.error == mtl::PassProfileValidationError::ModuleNotFound,
                "reject unknown provider"))
            return false;

        const mtl::GlslModuleFileData *first = registry.FindFileByName(
            request.module_roots[0].module_name.c_str());
        if (!Check(registry.LoadDirectory(fixtures.root, &count, &errors)
                && count == 0 && errors == expected_module_count
                && registry.FindFileByName(first->name.c_str()) == first,
                "duplicate scan preserves original provenance"))
            return false;
        const mtl::GlslModuleDefinition *original = &first->definition;
        mtl::GlslModuleDefinition metadata_only = *original;
        if (!Check(registry.RemoveByName(original->name)
                && !registry.FindFileByName(original->name)
                && registry.Register(metadata_only)
                && !registry.FindFileByName(original->name),
                "removed/re-registered names cannot reuse stale provenance"))
            return false;
        if (!Check(!mtl::ResolvePassProfile(request, registry, resolved, diagnostic)
                && diagnostic.error == mtl::PassProfileValidationError::ModuleSourceMissing,
                "metadata-only roots have no include source"))
            return false;
        if (!Check(registry.RemoveByName(original->name) && registry.Register(*original),
                "restore file-backed provider"))
            return false;

        alias = request;
        // 槽表会演进（直接光已拆成 diffuse/specular 两槽），所以按角色查索引，
        // 不把 MaterialSourceProvider 的位置写死。
        uint32 source_index = UINT32_MAX;
        for (uint32 i = 0; i < alias.module_root_count; ++i)
            if (alias.module_roots[i].role == mtl::ShaderModuleSlotRole::MaterialSourceProvider)
            {
                source_index = i;
                break;
            }
        if (!Check(source_index != UINT32_MAX, "fixture source slot"))
            return false;
        const uint32 source_slot_index = source_index;
        auto &source_root = alias.module_roots[source_index];
        source_root.module_name = "common_source";
        source_root.include_path = "shared.glsl";
        if (!Check(!mtl::ResolvePassProfile(alias, registry, resolved, diagnostic)
                && diagnostic.error == mtl::PassProfileValidationError::IncludePathNotFound,
                "common requires an explicit root-relative prefix"))
            return false;
        source_root.include_path = "common/shared.glsl";
        if (!Check(mtl::ResolvePassProfile(alias, registry, resolved, diagnostic)
                && resolved.request.module_roots[source_slot_index].include_path
                    == "common/shared.glsl",
                "explicit common path resolves to its registered source"))
            return false;
        if (!Check(fixtures.Write("shared.glsl",
                ModuleText("direct_source", mtl::ShaderModuleSlotRole::MaterialSourceProvider)),
                "write root search collision"))
            return false;
        if (!Check(mtl::ResolvePassProfile(alias, registry, resolved, diagnostic),
                "explicit common path is not shadowed by a root basename"))
            return false;
        source_root.include_path = "shared.glsl";
        if (!Check(!mtl::ResolvePassProfile(alias, registry, resolved, diagnostic)
                && diagnostic.error == mtl::PassProfileValidationError::IncludePathNameMismatch,
                "root basename cannot substitute for a different registered source"))
            return false;

        FixtureDirectory invalid;
        if (!Check(invalid.Init() && invalid.Write("broken.glsl",
                "// @ulre begin\n// @ulre name broken\n// @ulre kind Utility\n"
                "// @ulre slot material_source_provider\n"
                "// @ulre uses missing_dependency\n// @ulre end\n"),
                "write invalid dependency fixture"))
            return false;
        if (!Check(registry.LoadDirectory(invalid.root, &count, &errors)
                && count == 0 && errors > 0 && !registry.FindFileByName("broken"),
                "failed dependency removes source lookup"))
            return false;
        if (!Check(filesystem::FileDelete(first->source_path)
                && !mtl::ResolvePassProfile(request, registry, resolved, diagnostic)
                && diagnostic.error == mtl::PassProfileValidationError::IncludePathNotFound,
                "removed physical source is rejected"))
            return false;
        registry.Clear();
        return Check(!registry.FindFileByName("common_source")
            && registry.GetCount() == 0, "clear removes provenance");
    }

    bool RunCompilerRootRegression()
    {
        FixtureDirectory fixtures;
        if (!Check(fixtures.Init(), "create compiler root fixture"))
            return false;
        const AnsiString value = "vec4 FixtureValue() { return vec4(1.0); }\n";
        const OSString previous_root = mtl::GetShaderIncludeRoot();
        struct RestoreCompilerRoot
        {
            OSString root;
            ~RestoreCompilerRoot()
            {
                hgl::render::CloseShaderCompiler();
                const U8String utf8 = ToU8String(root);
                if (!mtl::SetShaderIncludeRoot(reinterpret_cast<const char *>(utf8.c_str())))
                    GLogError(u8"Cannot restore shader include root");
            }
        } restore{previous_root};
        const auto compile = [](const AnsiString &include, const bool expected)
        {
            const AnsiString source = AnsiString("#version 460\n#include ") + include
                + "\nlayout(location=0) out vec4 color;\n"
                  "void main() { color = FixtureValue(); }\n";
            auto *spv = hgl::render::CompileShader(
                uint32(hgl::render::ShaderStage::Fragment), source.c_str());
            const bool success = spv != nullptr;
            if (spv)
                hgl::render::FreeSPVData(spv);
            return Check(success == expected, include.c_str());
        };
        const AnsiString quoted_shared = "\"shared.glsl\"";
        if (!Check(fixtures.Write("shared.glsl", value)
                && fixtures.Write("common/shared.glsl", "#error COMMON_MUST_NOT_SHADOW_ROOT\n")
                && fixtures.Write("common/entry.glsl", "#include \"shared.glsl\"\n"),
                "write nested include collision"))
            return false;
        const U8String fixture_utf8 = ToU8String(fixtures.root);
        if (!Check(mtl::SetShaderIncludeRoot(
                    reinterpret_cast<const char *>(fixture_utf8.c_str()))
                && hgl::render::InitShaderCompiler()
                && hgl::render::InitShaderCompiler(),
                "initialize root-only compiler idempotently"))
            return false;
        if (!compile("\"common/entry.glsl\"", true)
         || !compile("<common/entry.glsl>", true)
         || !compile("\"common/../shared.glsl\"", true)
         || !compile("\"common\\\\..\\\\shared.glsl\"", true)
         || !Check(mtl::ResolveShaderLibraryModulePath(fixtures.root, "shared.glsl")
                == filesystem::NormalizeFilename(
                    (filesystem::Path(fixtures.root) / OSString(OS_TEXT("shared.glsl"))).ToOSString()),
                "validator and real compiler choose the root file"))
            return false;

        const U8String fixture_name =
            ToU8String(filesystem::Path(fixtures.root).GetFilename());
        const AnsiString cwd_name = AnsiString(
            reinterpret_cast<const char *>(fixture_name.c_str()), fixture_name.Length()) + ".glsl";
        const AnsiString quoted_cwd = AnsiString("\"") + cwd_name + "\"";
        if (!Check(fixtures.Write(cwd_name, value)
                && fixtures.Write(AnsiString("../") + cwd_name, "#error CWD_MUST_NOT_SHADOW_ROOT\n"),
                "write current-directory collision")
         || !compile(quoted_cwd, true)
         || !Check(filesystem::FileDelete(
                (filesystem::Path(fixtures.root) / ToOSString(cwd_name.c_str())).ToOSString())
                && fixtures.Write(AnsiString("../") + cwd_name, value),
                "leave only a current-directory include")
         || !compile(quoted_cwd, false))
            return false;

        const AnsiString absolute = AnsiString("\"")
            + AnsiString(reinterpret_cast<const char *>(fixture_utf8.c_str()), fixture_utf8.Length())
            + "/shared.glsl\"";
        if (!compile(absolute, false)
         || !compile("\"/shared.glsl\"", false)
         || !compile(AnsiString("\"../") + cwd_name + "\"", false)
         || !compile("\"common/../../shared.glsl\"", false))
            return false;
        if (!Check(filesystem::FileDelete(
                (filesystem::Path(fixtures.root) / OSString(OS_TEXT("shared.glsl"))).ToOSString())
                && fixtures.Write("common/shared.glsl", value),
                "leave only the common-directory include")
         || !Check(mtl::ResolveShaderLibraryModulePath(fixtures.root, "shared.glsl").IsEmpty(),
                "validator has no common fallback")
         || !compile(quoted_shared, false)
         || !compile("\"common/entry.glsl\"", false)
         || !compile("\"common/shared.glsl\"", true))
            return false;
        return true;
    }

    bool RunSurfaceBindingRegression(const mtl::GlslModuleRegistry &registry)
    {
        // Sky 领域的表面来源只有一个出口：配方级 surface_module_name 覆盖。
        // 不写 ⇒ 沿用 MakeSkyProfile 默认的 surface_sky_minimal（不是领域契约给的）。
        struct SurfaceCase
        {
            const char *surface_module_name;    // nullptr = 不覆盖
            const char *expected_name;
        };
        const SurfaceCase cases[] =
        {
            { "surface_sky_cube",    "surface_sky_cube"    },
            { nullptr,               "surface_sky_minimal" },
        };
        for (const SurfaceCase & c : cases)
        {
            mtl::MaterialRecipe recipe;
            recipe.domain = mtl::MaterialDomain::Sky;
            if (c.surface_module_name)
                recipe.surface_module_name = c.surface_module_name;

            mtl::ResolvedMaterial definition;
            mtl::PassProfileRequest request;
            mtl::PassProfileValidationDiagnostic diagnostic;
            mtl::ResolvedPassProfile resolved;
            if (!Check(mtl::ResolveMaterialFromRecipe(recipe, definition)
                    && mtl::ResolveScenePassProfileRequest(
                        mtl::PassProfileID::Sky, hgl::render::ShaderStage::Fragment,
                        mtl::MakeSkyProfile(), request, diagnostic)
                    && mtl::AppendMaterialPassProfileRoots(definition, request)
                    && mtl::ResolvePassProfile(request, registry, resolved, diagnostic),
                    "shared Sky surface binding"))
                return false;
            const auto *root =
                resolved.request.FindModuleRoot(mtl::ShaderModuleSlotRole::SurfaceProvider);
            const auto *source = registry.FindFileByName(c.expected_name);
            if (!Check(root && source && root->module_name == c.expected_name
                    && root->include_path == source->include_path.ToAnsiString(),
                    "SkyCube override and SkyMinimal default use canonical sources"))
                return false;
        }
        return true;
    }
}

int main(int argc, char **argv)
{
    if (!logger::InitLogger(OS_TEXT("ScenePassProfileResolverRegression")))
        return 20;
    if (argc == 2 && AnsiString(argv[1]) == "--compiler-root")
        return RunCompilerRootRegression() ? 0 : 22;
    mtl::ScenePassProfile profile;
    if (!profile.AddModule(
            mtl::ShaderModuleSlotRole::SurfaceProvider, "surface_material",
            "module/provider/surface/surface_material.glsl")
     || !profile.AddModule(
            mtl::ShaderModuleSlotRole::OutputPolicy, "output_policy_flat",
            "module/provider/output_policy/output_policy_flat.glsl")
     || !profile.AddModule(
            mtl::ShaderModuleSlotRole::MaterialSourceProvider, "material_source_unlit",
            "module/provider/material_source/material_source_unlit.glsl")
     // NTBProvider 是 ForwardUnlit 的必需槽（material_surface.glsl 无条件调用
     // GetNTB），不需要法线扰动的模板用空对象 ntb_none 补位。
     || !profile.AddModule(
            mtl::ShaderModuleSlotRole::NTBProvider, "ntb_none",
            "module/provider/ntb/ntb_none.glsl"))
        return 1;

    mtl::PassProfileRequest request;
    mtl::PassProfileValidationDiagnostic diagnostic{};
    if (!mtl::ResolveScenePassProfileRequest(
            mtl::PassProfileID::ForwardUnlit, hgl::render::ShaderStage::Fragment,
            profile, request, diagnostic))
        return 2;
    if (request.profile_id != mtl::PassProfileID::ForwardUnlit
     || request.module_root_count != 4)
        return 3;
    mtl::GlslModuleRegistry registry;
    int load_errors = 0;
    if (!registry.LoadDirectory(mtl::GetShaderLibraryPath(), nullptr, &load_errors)
     || load_errors != 0)
        return 5;
    mtl::ResolvedPassProfile resolved{};
    if (!mtl::ResolvePassProfile(request, registry, resolved, diagnostic)
     || !resolved.IsValid()
     || resolved.request.module_roots[0].include_path
            != "module/provider/surface/surface_material.glsl")
        return 6;
    // 片段模板组装（FragmentTemplateComposer）已随「无生成器」终态删除：
    // 片段阶段的编排不再由本工具验证，改由领域固定主着色器文件本体承担。
    const mtl::ScenePassProfile sky_profile = mtl::MakeSkyProfile();
    if (sky_profile.module_count != 2
     || sky_profile.roles[0] != mtl::ShaderModuleSlotRole::SkyProvider)
        return 9;
    const mtl::ScenePassProfile shadow_profile =
        mtl::MakeShadowCasterProfile();
    if (shadow_profile.module_count != 3
     || shadow_profile.roles[0] != mtl::ShaderModuleSlotRole::SurfaceProvider)
        return 10;
    mtl::PassProfileRequest shadow_request;
    if (!mtl::ResolveScenePassProfileRequest(
            mtl::PassProfileID::ShadowCasterMasked,
            hgl::render::ShaderStage::Fragment, shadow_profile,
            shadow_request, diagnostic)
     || shadow_request.profile_id != mtl::PassProfileID::ShadowCasterMasked)
        return 11;
    mtl::PassProfileRequest opaque_request;
    if (!mtl::ResolveScenePassProfileRequest(
            mtl::PassProfileID::ShadowCasterOpaque,
            hgl::render::ShaderStage::Fragment,
            mtl::MakeShadowCasterProfile(), opaque_request, diagnostic)
     || opaque_request.profile_id != mtl::PassProfileID::ShadowCasterOpaque)
        return 12;

    mtl::ScenePassProfile duplicate;
    mtl::ScenePassProfile missing_path;
    if (missing_path.AddModule(
            mtl::ShaderModuleSlotRole::SurfaceProvider, "surface_material"))
        return 8;
    if (!duplicate.AddModule(
            mtl::ShaderModuleSlotRole::SurfaceProvider, "surface/a",
            "surface/a.glsl")
     || duplicate.AddModule(
            mtl::ShaderModuleSlotRole::SurfaceProvider, "surface/b",
            "surface/b.glsl"))
        return 4;
    return RunProviderIdentityRegression()
        && RunSurfaceBindingRegression(registry) ? 0 : 21;
}

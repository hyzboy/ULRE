/**
 * RuntimeFormProbe —— 「发行形态」可执行证明。
 *
 * 只链接 `ULRE::Runtime`（永不含 `ULRE.ShaderProgramBuild` / glslang），因此本文件能
 * 编出来、这一行链接能过，本身就是「运行时不依赖生成器」的硬断言。
 *
 * 它消费由开发形态烘焙出来的 shader-cache 夹具（`program_manifest.pmf` +
 * `compute_manifest.pmf` + 各 stage SPV + 两份 expectation），用
 * `ShaderCacheMode::ReadOnly` 打开，验证发行形态的真实路径：
 *
 *   1. 清单能从磁盘装载（冷启动，没有任何同进程残留状态）；
 *   2. 运行时自算的语义键与烘焙时一致；
 *   3. 命中后装配出的 build context 与原 program 身份完全一致，SPV 字节正确；
 *   4. compute 程序按名字查表能取到与烘焙期逐字节相同的 SPV；
 *   5. 未命中的键**硬失败**（发行形态没有编译器可回落）；
 *   6. ReadOnly 下不回写任何清单。
 *
 * 夹具由 `ShaderResourceSchemaRegressionGate emit-release-cache <dir>` 产出。
 */

#include <hgl/common/RenderOptions.h>
#include <hgl/CoreType.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/ScenePassProfileResolver.h>
#include <hgl/mtl/ShaderArtifactStore.h>
#include <hgl/mtl/ShaderBuildContext.h>
#include <hgl/mtl/ShaderComputeProgramManifest.h>
#include <hgl/mtl/ShaderCreateInfo.h>
#include <hgl/mtl/ShaderProgramBuildBackend.h>
#include <hgl/mtl/ShaderProgramManifest.h>
#include <hgl/mtl/ShaderProgramManifestBackend.h>
#include <hgl/mtl/ShaderProgramManifestKey.h>
#include <hgl/mtl/ShaderArtifactContract.h>
#include <hgl/mtl/contract/ShaderGenProfileTargetVersion.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/log/Log.h>
#include <hgl/utf.h>
#include <hgl/util/hash/FNV1a.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;

using namespace hgl;
using namespace hgl::scene;
using namespace hgl::mtl;

namespace
{
    struct Expectation
    {
        std::string name;
        std::string domain;
        std::string orientation;
        std::string geometry;
        uint64 program_digest = 0;
        uint64 lookup_key = 0;
        bool requires_recipe_runtime_rows = false;
        bool requires_recipe_payload_row = false;
    };

    /// expectation.txt 的字段名与
    /// ShaderResourceSchemaRegressionGate.cpp 的 WriteManifestExpectation() 严格对应。
    bool LoadExpectation(const std::filesystem::path &path,
                         std::vector<Expectation> &out)
    {
        out.clear();
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            std::fprintf(stderr,
                         "[FAIL] expectation file unreadable: %s\n",
                         path.string().c_str());
            return false;
        }

        size_t count = 0;
        bool has_count = false;
        std::map<size_t, std::map<std::string, std::string>> rows;
        std::string line;
        while (std::getline(in, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            const size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;
            const std::string key = line.substr(0, eq);
            const std::string value = line.substr(eq + 1);
            if (key == "count")
            {
                count = static_cast<size_t>(std::strtoull(value.c_str(), nullptr, 10));
                has_count = true;
                continue;
            }
            const size_t dot = key.find('.');
            if (dot == std::string::npos)
                continue;
            const size_t index = static_cast<size_t>(
                std::strtoull(key.substr(0, dot).c_str(), nullptr, 10));
            rows[index][key.substr(dot + 1)] = value;
        }

        if (!has_count || count == 0 || rows.size() != count)
        {
            std::fprintf(stderr,
                         "[FAIL] expectation file malformed (count=%zu, rows=%zu): %s\n",
                         count, rows.size(), path.string().c_str());
            return false;
        }

        out.resize(count);
        for (size_t i = 0; i < count; ++i)
        {
            const auto row_it = rows.find(i);
            if (row_it == rows.end())
            {
                std::fprintf(stderr, "[FAIL] expectation case %zu missing: %s\n",
                             i, path.string().c_str());
                return false;
            }
            const auto &fields = row_it->second;
            static const char *kRequired[] = {
                "name", "domain", "orientation", "geometry",
                "lookup_key", "program_digest",
                "requires_recipe_runtime_rows", "requires_recipe_payload_row"
            };
            for (const char *key : kRequired)
                if (fields.find(key) == fields.end())
                {
                    std::fprintf(stderr,
                                 "[FAIL] expectation case %zu missing '%s': %s\n",
                                 i, key, path.string().c_str());
                    return false;
                }
            Expectation &e = out[i];
            e.name = fields.at("name");
            e.domain = fields.at("domain");
            e.orientation = fields.at("orientation");
            e.geometry = fields.at("geometry");
            e.lookup_key = std::strtoull(fields.at("lookup_key").c_str(), nullptr, 10);
            e.program_digest =
                std::strtoull(fields.at("program_digest").c_str(), nullptr, 10);
            e.requires_recipe_runtime_rows =
                std::strtoull(fields.at("requires_recipe_runtime_rows").c_str(),
                              nullptr, 10) != 0;
            e.requires_recipe_payload_row =
                std::strtoull(fields.at("requires_recipe_payload_row").c_str(),
                              nullptr, 10) != 0;
        }
        return true;
    }

    /// compute_expectation.txt 的字段名与回归门 WriteComputeExpectation() 严格对应。
    struct ComputeExpectation
    {
        std::string program_name;
        uint64 spv_digest = 0;
        uint32 spv_bytes = 0;
        uint32 push_constant_size = 0;
        bool has_all = false;
    };

    bool LoadComputeExpectation(
        const std::filesystem::path &path, ComputeExpectation &out)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in)
        {
            std::fprintf(stderr,
                         "[FAIL] compute expectation file unreadable: %s\n",
                         path.string().c_str());
            return false;
        }

        int seen = 0;
        std::string line;
        while (std::getline(in, line))
        {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();

            const size_t eq = line.find('=');
            if (eq == std::string::npos)
                continue;

            const std::string key = line.substr(0, eq);
            const std::string value = line.substr(eq + 1);
            auto number = [&value]() -> unsigned long long
            {
                return std::strtoull(value.c_str(), nullptr, 10);
            };

            if (key == "program_name")
            {
                out.program_name = value;
                ++seen;
            }
            else if (key == "spv_digest")
            {
                out.spv_digest = number();
                ++seen;
            }
            else if (key == "spv_bytes")
            {
                out.spv_bytes = static_cast<uint32>(number());
                ++seen;
            }
            else if (key == "push_constant_size")
            {
                out.push_constant_size = static_cast<uint32>(number());
                ++seen;
            }
        }

        out.has_all = seen == 4 && !out.program_name.empty();
        if (!out.has_all)
        {
            std::fprintf(stderr,
                         "[FAIL] compute expectation file incomplete (%d/4 fields): %s\n",
                         seen, path.string().c_str());
            return false;
        }

        return true;
    }

    class Probe
    {
        std::vector<std::string> failures_;

    public:
        void Check(const bool ok, const char *what)
        {
            if (ok)
                return;

            failures_.push_back(what);
            std::fprintf(stderr, "  - %s\n", what);
        }

        bool Passed() const { return failures_.empty(); }
        size_t FailureCount() const { return failures_.size(); }
    };

    /// 与烘焙侧 EmitReleaseCacheVariants 逐字段相同的请求构造。
    /// 两侧一旦漂移，键对不上就会在这里炸出来 —— 这正是本探针要守的东西。
    bool BuildProbeRequest(
        const Expectation &expected,
        mtl::ResolvedMaterial &definition,
        mtl::MaterialBuildRequest &request,
        std::string &error)
    {
        static const scene::GeometryVertexFormat kLitGeometry{
            {::hgl::render::VertexSemantic::Position, VF_V3F},
            {::hgl::render::VertexSemantic::TexCoord, VF_V2F},
            {::hgl::render::VertexSemantic::Normal,   VF_V3F}
        };
        static const scene::GeometryVertexFormat kColorGeometry{
            {::hgl::render::VertexSemantic::Position, VF_V3F},
            {::hgl::render::VertexSemantic::Color,    VF_V4UN8}
        };

        mtl::MaterialDomain domain = mtl::MaterialDomain::Custom;
        if (!mtl::ParseMaterialDomain(expected.domain.c_str(), domain))
        {
            error = "expectation domain is not a known material domain: "
                + expected.domain;
            return false;
        }
        mtl::OrientationMode orientation = mtl::OrientationMode::World;
        if (!hgl::serialize::EnumParse(expected.orientation.c_str(), orientation))
        {
            error = "expectation orientation is not a known mode: "
                + expected.orientation;
            return false;
        }
        const bool color_geometry = expected.geometry == "vertex-color";
        if (!color_geometry && expected.geometry != "lit")
        {
            error = "expectation geometry is not a known mode: "
                + expected.geometry;
            return false;
        }

        mtl::MaterialRecipe recipe{};
        recipe.domain = domain;
        recipe.vertex_node_config.orientation = orientation;
        mtl::NormalizeRecipe(recipe);
        if (!mtl::ResolveMaterialFromRecipe(recipe, definition))
        {
            error = "material definition could not be synthesized: "
                + expected.domain;
            return false;
        }

        request = mtl::MaterialBuildRequest{};
        request.recipe = recipe;
        request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(
            color_geometry ? &kColorGeometry : &kLitGeometry);
        request.defer_finalize = true;
        request.shader_program_purpose = mtl::ShaderProgramPurpose::ForwardColor;
        if (!mtl::SelectScenePassProfileRequest(
                definition, request.shader_program_purpose,
                request.recipe, request.render_template_request, nullptr)
         || !mtl::AppendMaterialPassProfileRoots(
                definition, request.render_template_request))
        {
            error = "render template resolution failed (runtime-only API)";
            return false;
        }
        return true;
    }

    int Run(const std::filesystem::path &cache_root)
    {
        // 发行形态真实缓存模式：只读，命中即用，未命中硬失败，绝不回写。
        mtl::ShaderArtifactStore store(
            hgl::OSString(cache_root.wstring().c_str()),
            mtl::ShaderCacheMode::ReadOnly);

        if (store.GetCacheMode() != mtl::ShaderCacheMode::ReadOnly)
        {
            std::fprintf(stderr, "[FAIL] artifact store was not opened read-only\n");
            return 1;
        }

        // 清单与 expectation.txt 都放在 `<root>/shader-cache/` 下 —— 路径由
        // MakeShaderProgramManifestPath 唯一决定，探针不自己拼目录布局。
        const std::filesystem::path manifest_path(
            mtl::MakeShaderProgramManifestPath(store.GetRootPath()).c_str());

        std::vector<Expectation> expected_cases;
        if (!LoadExpectation(manifest_path.parent_path() / "expectation.txt", expected_cases))
            return 1;

        if (!std::filesystem::exists(manifest_path))
        {
            std::fprintf(stderr, "[FAIL] manifest missing: %s\n",
                         manifest_path.string().c_str());
            return 1;
        }

        const auto manifest_size_before =
            std::filesystem::file_size(manifest_path);
        const auto manifest_time_before =
            std::filesystem::last_write_time(manifest_path);

        Probe probe;

        probe.Check(mtl::EnsureShaderProgramManifestBackend(&store),
                    "release form: manifest backend could not be installed");
        probe.Check(mtl::GetShaderProgramManifestEntryCount()
                        == static_cast<uint32>(expected_cases.size()),
                    "release form: manifest did not load all expected entries");

        mtl::ShaderProgramBuildBackend *backend = mtl::GetShaderProgramBuildBackend();
        probe.Check(backend != nullptr,
                    "release form: no program build backend is installed");
        if (!backend)
            return 1;

        constexpr uint32 kFakeSpvBytes = sizeof(uint32_t) * 4u;
        for (const Expectation &expected : expected_cases)
        {
            mtl::ResolvedMaterial definition{};
            mtl::MaterialBuildRequest request{};
            std::string build_error;
            if (!BuildProbeRequest(expected, definition, request, build_error))
            {
                probe.Check(false,
                            ("release form: " + expected.name + ": " + build_error).c_str());
                continue;
            }

            // 运行时自算的语义键必须与烘焙侧一致 —— 这是「跨进程跨形态查表能对上」
            // 的唯一保证；不一致意味着键函数依赖了只有生成器才有的输入。
            probe.Check(mtl::ComputeMaterialProgramManifestKey(
                            definition, request, nullptr)
                            == expected.lookup_key,
                        "release form: runtime semantic key differs from the baked lookup key");

            std::unique_ptr<mtl::ShaderBuildContext> context(
                backend->CreateBuildContext(nullptr, definition, request));
            probe.Check(context != nullptr,
                        "release form: manifest backend failed to assemble a build context");
            if (!context)
                continue;

            probe.Check(context->HasProgramLink()
                            && context->GetProgramLink().BuildKey().GetDigest()
                                   == expected.program_digest,
                        "release form: assembled context carries a foreign program link");
            probe.Check(context->UsedCachedMeshStage()
                            && context->UsedCachedFragmentStage(),
                        "release form: assembled context did not use both cached stages");
            probe.Check(context->RequiresRecipeRuntimeRows()
                            == expected.requires_recipe_runtime_rows,
                        "release form: recipe runtime row requirement changed");
            // bit1 单独校验：发行形态没有生成器，这两位只能从清单读回 —— 若
            // 只验 bit0，把两类需求混回一起的回归在发行形态完全不可见。
            probe.Check(context->RequiresRecipePayloadRow()
                            == expected.requires_recipe_payload_row,
                        "release form: recipe payload row requirement changed");
            probe.Check(!context->RequiresRecipePayloadRow()
                            || context->RequiresRecipeRuntimeRows(),
                        "release form: manifest entry violates payload-row subset of runtime-rows");
            probe.Check(backend->FinalizeBuildContext(context.get()),
                        "release form: finalize rejected the manifest-assembled context");

            const mtl::ShaderCreateInfo *mesh =
                context->GetStageShader(::hgl::render::ShaderStage::Mesh);
            const mtl::ShaderCreateInfo *fragment =
                context->GetStageShader(::hgl::render::ShaderStage::Fragment);
            probe.Check(mesh && mesh->GetSPVSize() == kFakeSpvBytes,
                        "release form: mesh stage SPV size mismatch");
            probe.Check(fragment && fragment->GetSPVSize() == kFakeSpvBytes,
                        "release form: fragment stage SPV size mismatch");
            // 两个 stage 的假 SPV 共享魔数，只有第二个字不同 —— 跳过魔数比一格，
            // 确认装进来的是各自的 stage 数据，而不是同一份被装了两遍。
            probe.Check(mesh && fragment
                            && mesh->GetSPVSize() >= sizeof(uint64)
                            && fragment->GetSPVSize() >= sizeof(uint64)
                            && std::memcmp(mesh->GetSPVData(),
                                           fragment->GetSPVData(),
                                           sizeof(uint64)) != 0,
                        "release form: both stages loaded identical SPV payloads");
        }

        // 未命中的 ambient provider：发行形态必须硬失败，不能悄悄回落任何东西。
        {
            mtl::ResolvedMaterial definition{};
            mtl::MaterialBuildRequest request{};
            std::string build_error;
            if (!BuildProbeRequest(expected_cases[0], definition, request, build_error))
            {
                probe.Check(false,
                            ("release form: " + build_error).c_str());
            }
            else
            {
                mtl::MaterialBuildRequest miss = request;
                miss.ambient_module_name = "AmbientVertexGlobalColor";

                std::unique_ptr<mtl::ShaderBuildContext> miss_context(
                    backend->CreateBuildContext(nullptr, definition, miss));
                probe.Check(!miss_context,
                            "release form: unknown ambient provider must hard-fail");

                probe.Check(mtl::ComputeMaterialProgramManifestKey(
                                definition, miss, nullptr)
                                != expected_cases[0].lookup_key,
                            "release form: unknown ambient provider must not alias a baked key");
            }
        }

        // ReadOnly 下不回写：清单字节与时间戳都必须原样。
        {
            mtl::ShaderProgramManifestEntry entry{};
            entry.lookup_key = expected_cases[0].lookup_key;
            entry.requires_recipe_runtime_rows =
                expected_cases[0].requires_recipe_runtime_rows;
            entry.requires_recipe_payload_row =
                expected_cases[0].requires_recipe_payload_row;

            probe.Check(!mtl::RecordShaderProgramManifestEntry(&store, nullptr, entry),
                        "release form: read-only store must refuse manifest writes");
            probe.Check(std::filesystem::file_size(manifest_path)
                            == manifest_size_before,
                        "release form: manifest file changed size during a read-only run");
            probe.Check(std::filesystem::last_write_time(manifest_path)
                            == manifest_time_before,
                        "release form: manifest file was rewritten during a read-only run");
        }

        // ── compute 程序：按名字只读查表 ─────────────────────────────
        // compute 在发行形态既没有材质语义键，也没有 mesh/fragment 两段 link，
        // 所以走另一份清单（compute_manifest.pmf）。这里验的是同一件事：冷进程
        // 能从磁盘取到与烘焙期逐字节相同的 SPV，且未知名字硬失败。
        {
            ComputeExpectation compute{};
            const std::filesystem::path compute_manifest_path(
                mtl::MakeShaderComputeProgramManifestPath(store.GetRootPath()).c_str());

            if (!LoadComputeExpectation(
                    compute_manifest_path.parent_path() / "compute_expectation.txt",
                    compute))
                return 1;

            if (!std::filesystem::exists(compute_manifest_path))
            {
                std::fprintf(stderr, "[FAIL] compute manifest missing: %s\n",
                             compute_manifest_path.string().c_str());
                return 1;
            }

            const auto compute_size_before =
                std::filesystem::file_size(compute_manifest_path);
            const auto compute_time_before =
                std::filesystem::last_write_time(compute_manifest_path);

            ValueArray<uint8> spv;
            uint32 push_constant_size = 0;
            probe.Check(mtl::LoadShaderComputeProgramArtifact(
                            store, compute.program_name.c_str(), spv,
                            &push_constant_size),
                        "release form: compute program not found in compute manifest");
            probe.Check(spv.GetCount() == static_cast<int>(compute.spv_bytes),
                        "release form: compute SPV size mismatch");

            {
                hgl::hash::FNV1aHasher64 hasher;
                if (spv.GetCount() > 0)
                    hasher.AppendBytes(spv.GetData(),
                                       static_cast<size_t>(spv.GetCount()));

                probe.Check(static_cast<uint64>(hasher) == compute.spv_digest,
                            "release form: compute SPV bytes differ from the baked artifact");
            }

            probe.Check(push_constant_size == compute.push_constant_size,
                        "release form: compute push constant contract changed");

            // 未命中的程序名：发行形态没有编译器可回落，必须硬失败。
            {
                ValueArray<uint8> miss_spv;
                probe.Check(!mtl::LoadShaderComputeProgramArtifact(
                                store, "Probe.Missing.ComputeProgram", miss_spv,
                                nullptr),
                            "release form: unknown compute program must hard-fail");
                probe.Check(miss_spv.GetCount() == 0,
                            "release form: failed compute lookup must not return data");
            }

            // ReadOnly 下不回写：清单字节与时间戳都必须原样。
            {
                probe.Check(!mtl::RecordShaderComputeProgramArtifact(
                                store, compute.program_name.c_str(),
                                spv.GetData(), static_cast<uint64>(spv.GetCount()),
                                compute.push_constant_size),
                            "release form: read-only store must refuse compute manifest writes");
                probe.Check(std::filesystem::file_size(compute_manifest_path)
                                == compute_size_before,
                            "release form: compute manifest changed size during a read-only run");
                probe.Check(std::filesystem::last_write_time(compute_manifest_path)
                                == compute_time_before,
                            "release form: compute manifest was rewritten during a read-only run");
            }
        }

        mtl::UninstallShaderProgramManifestBackend();

        // 旧代清单必须被整体拒绝：把清单头的 codegen_generation 降一代写入临时
        // 只读缓存，后端装入后不应保留任何条目，按变体查表必须硬失败。
        {
            std::error_code ec;
            const std::filesystem::path old_root =
                cache_root / "old-generation-probe";
            std::filesystem::remove_all(old_root, ec);
            std::filesystem::create_directories(old_root / "shader-cache", ec);

            std::ifstream src(manifest_path, std::ios::binary);
            std::vector<char> bytes((std::istreambuf_iterator<char>(src)),
                                    std::istreambuf_iterator<char>());
            bool wrote_old = false;
            if (bytes.size() >= sizeof(mtl::ShaderArtifactFileHeader))
            {
                mtl::ShaderArtifactFileHeader header{};
                std::memcpy(&header, bytes.data(), sizeof(header));
                header.source_digest =
                    static_cast<uint64>(mtl::contract::MATERIAL_CODEGEN_GENERATION - 1u);
                std::memcpy(bytes.data(), &header, sizeof(header));

                const std::filesystem::path old_manifest_path(
                    mtl::MakeShaderProgramManifestPath(
                        hgl::OSString(old_root.wstring().c_str())).c_str());
                std::ofstream dst(old_manifest_path, std::ios::binary);
                if (dst)
                {
                    dst.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                    wrote_old = dst.good();
                }
            }
            probe.Check(wrote_old, "release form: failed to stage old-generation manifest");

            if (wrote_old)
            {
                mtl::ShaderArtifactStore old_store(
                    hgl::OSString(old_root.wstring().c_str()),
                    mtl::ShaderCacheMode::ReadOnly);
                probe.Check(mtl::EnsureShaderProgramManifestBackend(&old_store),
                            "release form: old-generation backend install failed");
                probe.Check(mtl::GetShaderProgramManifestEntryCount() == 0u,
                            "release form: old-generation manifest entries were accepted");

                mtl::ShaderProgramBuildBackend *old_backend =
                    mtl::GetShaderProgramBuildBackend();
                mtl::ResolvedMaterial definition{};
                mtl::MaterialBuildRequest request{};
                std::string build_error;
                const bool built = old_backend
                    && BuildProbeRequest(expected_cases[0], definition, request, build_error);
                probe.Check(built, "release form: old-generation probe request unavailable");
                if (built)
                {
                    std::unique_ptr<mtl::ShaderBuildContext> rejected(
                        old_backend->CreateBuildContext(nullptr, definition, request));
                    probe.Check(!rejected,
                                "release form: old-generation cache lookup was not rejected");
                }
                mtl::UninstallShaderProgramManifestBackend();
            }
            std::filesystem::remove_all(old_root, ec);
        }

        if (!probe.Passed())
        {
            std::fprintf(stderr,
                         "[FAIL] runtime-form-probe: %zu check(s) failed\n",
                         probe.FailureCount());
            return 1;
        }

        std::printf("[PASS] runtime-form-probe: release form resolved %zu baked "
                    "variants from a read-only cache and rejected old generation\n",
                    expected_cases.size());
        return 0;
    }
}//namespace

int main(const int argc, char **argv)
{
#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
    std::fprintf(stderr,
                 "[WARN] built with ULRE_ENABLE_SHADER_PROGRAM_BUILD=1; this probe is meant for "
                 "the release form (ULRE_ENABLE_SHADER_PROGRAM_BUILD=OFF).\n");
#endif

    if (argc != 2)
    {
        std::fprintf(stderr,
                     "Usage: RuntimeFormProbe <release-cache-root>\n"
                     "  <release-cache-root> is the ShaderArtifactStore root; the "
                     "manifest lives in <root>/shader-cache/.\n"
                     "  It must contain program_manifest.pmf, the stage SPVs and "
                     "expectation.txt, produced by\n"
                     "  ShaderResourceSchemaRegressionGate emit-release-cache <dir>\n"
                     "Must be run with the working directory containing ShaderLibrary/ "
                     "(material recipes are release-form data).\n");
        return 2;
    }

    const std::filesystem::path cache_root =
        std::filesystem::absolute(std::filesystem::path(argv[1]));

    if (!std::filesystem::is_directory(cache_root))
    {
        std::fprintf(stderr, "[FAIL] cache dir not found: %s\n",
                     cache_root.string().c_str());
        return 2;
    }

    if (!std::filesystem::is_directory(
            std::filesystem::path("ShaderLibrary") / "asset" / "recipe"))
    {
        std::fprintf(stderr,
                     "[FAIL] ShaderLibrary/asset/recipe not found under the working "
                     "directory; release form ships material recipes as data.\n");
        return 2;
    }

    return Run(cache_root);
}

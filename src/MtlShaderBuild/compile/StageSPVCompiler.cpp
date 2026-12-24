/// StageSPVCompiler.cpp — canonical material input compiler
///
/// 流程（BDA 终态，描述符分配器已退役）：
///   1. 求解层构建契约/schema（数据槽信号经 requires_runtime_data_rows 直判）
///   2. 使用 SetFinalGLSL；Finalize 时独立读取 stage 缓存并只编译 miss

#include <hgl/mtl/StageSPVCompiler.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/ShaderBuildContext.h>
#include <hgl/mtl/ShaderCreateInfo.h>
#include <hgl/mtl/ShaderProgramArtifactBuilder.h>
#include <hgl/mtl/ShaderBufferSources.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/mtl/SamplerPreset.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/scene/ssbo/MaterialSSBOLayout.h>
#include <hgl/mtl/GlslModule.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/mtl/ShaderCacheRoot.h>
#include <hgl/mtl/GlslModuleRegistry.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>
#include <hgl/type/StdString.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/debug/DebugChannel.h>
#include <hgl/ShaderCompilerAPI.h>
#include "ShaderReflectionData.h"
#include <algorithm>
#include <atomic>
#include <cstdlib>

#include <cstring>
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl {
// 发射层（文件末尾）里的判定函数，供本文件较早的调用点前向可见。
bool ResolvedMaterialRequiresPayloadRow(
    ::hgl::render::GlobalSSBOType material_private_data,
    const ResolvedMaterial *material_definition,
    bool &out_required) noexcept;

namespace
{
bool LoadCachedStage(
    ShaderArtifactStore *store,
    const ShaderStageKey &key,
    const ShaderCreateInfo *shader,
    ValueArray<hgl::uint8> &cached_spv)
{
    if (!store || !shader)
        return false;

    const shader::ShaderSource &glsl = shader->GetFinalGLSL();
    const uint64 expected_digest =
        ComputeGeneratedStageSourceDigest(
            glsl.Data(), static_cast<size_t>(glsl.Length()));
    uint64 stored_digest = 0;
    if (expected_digest != 0
     && store->LoadStageSPV(key, cached_spv, &stored_digest)
     && stored_digest == expected_digest)
        return true;

    if (stored_digest != 0 && stored_digest != expected_digest)
        MLogWarningF(MtlShaderBuild,"[ShaderArtifactStore] stage {} 命中后校验失败：source digest 不匹配，按 miss 重新编译",
            ToU8String(key.ToString()).c_str());
    cached_spv.Clear();
    return false;
}

bool ValidateInterStageInterfaceReflection(
    const uint32 *mesh_spv, size_t mesh_spv_size,
    const uint32 *frag_spv, size_t frag_spv_size,
    AnsiString &out_error)
{
    if (!mesh_spv || mesh_spv_size == 0 || !frag_spv || frag_spv_size == 0)
        return true;

    hgl::ValueArray<uint8> mesh_flat_storage;
    ::ShaderFlatView mesh_view{};
    if (!::hgl::render::ReflectSPVData(mesh_spv, mesh_spv_size,
                        static_cast<uint32>(::hgl::render::ShaderStage::Mesh),
                        "main", mesh_flat_storage, mesh_view))
    {
        out_error = "ReflectSPVData on mesh stage failed";
        return false;
    }
    ShaderReflectionData mesh_reflection;
    if (!mesh_reflection.Extract(mesh_view))
    {
        out_error = "ShaderReflectionData::Extract on mesh stage failed";
        return false;
    }

    hgl::ValueArray<uint8> frag_flat_storage;
    ::ShaderFlatView frag_view{};
    if (!::hgl::render::ReflectSPVData(frag_spv, frag_spv_size,
                        static_cast<uint32>(::hgl::render::ShaderStage::Fragment),
                        "main", frag_flat_storage, frag_view))
    {
        out_error = "ReflectSPVData on fragment stage failed";
        return false;
    }
    ShaderReflectionData frag_reflection;
    if (!frag_reflection.Extract(frag_view))
    {
        out_error = "ShaderReflectionData::Extract on fragment stage failed";
        return false;
    }

    for (int i = 0; i < frag_reflection.stage_inputs.GetCount(); ++i)
    {
        const auto &fin = frag_reflection.stage_inputs[i];
        const ShaderReflectionAttribute *match = nullptr;
        for (int j = 0; j < mesh_reflection.stage_outputs.GetCount(); ++j)
        {
            if (mesh_reflection.stage_outputs[j].location == fin.location)
            {
                match = &mesh_reflection.stage_outputs[j];
                break;
            }
        }

        if (!match)
        {
            out_error = AnsiString("Fragment stage input '")
                      + fin.name
                      + "' (location=" + AnsiString::numberOf(fin.location)
                      + ") has no matching mesh stage output";
            return false;
        }

        if (match->basetype != fin.basetype
         || match->vec_size != fin.vec_size
         || match->col_count != fin.col_count)
        {
            out_error = AnsiString("Interface type mismatch at location ")
                      + AnsiString::numberOf(fin.location)
                      + ": mesh(" + match->name + ") vs fragment(" + fin.name + ")";
            return false;
        }
    }

    return true;
}
} // namespace

bool FinalizeShaderBuildContext(
    ShaderBuildContext *build_spec)
{
    if (!build_spec)
        return false;

    ShaderArtifactStore *artifact_store =
        build_spec->GetArtifactStore();
    if (artifact_store
     && (!build_spec->HasProgramLink()
      || !build_spec->HasProgramArtifactMetadata()))
        return false;

    bool mesh_cache_hit = false;
    bool fragment_cache_hit = false;
    bool task_cache_hit = false;
    ShaderCreateInfo *task = build_spec->GetStageShader(::hgl::render::ShaderStage::Task);
    ShaderCreateInfo *mesh =
        build_spec->GetStageShader(::hgl::render::ShaderStage::Mesh);
    ShaderCreateInfo *fragment =
        build_spec->GetStageShader(::hgl::render::ShaderStage::Fragment);
    if (!mesh || !fragment)
        return false;
    if (build_spec->HasProgramLink()
     && build_spec->GetProgramLink().has_task_stage != (task != nullptr))
        return false;

    if (artifact_store)
    {
        const auto &link = build_spec->GetProgramLink();
        ValueArray<hgl::uint8> cached_vertex;
        ValueArray<hgl::uint8> cached_fragment;
        ValueArray<hgl::uint8> cached_task;
        if (task)
            task_cache_hit = LoadCachedStage(
                artifact_store, link.task_stage, task, cached_task)
                && task->SetCachedSPVData(cached_task.GetData(), cached_task.GetCount());
        mesh_cache_hit = LoadCachedStage(
            artifact_store, link.mesh_stage, mesh, cached_vertex)
            && mesh->SetCachedSPVData(
                cached_vertex.GetData(), cached_vertex.GetCount());
        fragment_cache_hit = LoadCachedStage(
            artifact_store, link.fragment_stage, fragment, cached_fragment)
            && fragment->SetCachedSPVData(
                cached_fragment.GetData(), cached_fragment.GetCount());
    }
    build_spec->SetUsedCachedStages(mesh_cache_hit, fragment_cache_hit, task_cache_hit);

    // ULRE_DEBUG.toml 的 channels.shadergen = true：落盘每次材质构建的最终 GLSL（mesh+fs）。
    // 输出目录由 DumpStageGLSL 解析（<ShaderCacheRoot>/glsldump，不绑定机器路径）。
    // 运行时可开关，Release 同样有效 —— 这里的调用本身不判断，判断在 DumpStageGLSL 内部。
    if (const ShaderCreateInfo *mesh_si =
            build_spec->GetStageShader(::hgl::render::ShaderStage::Mesh))
        DumpStageGLSL("mesh", mesh_si->GetFinalGLSL());

    if (const ShaderCreateInfo *frag_si =
            build_spec->GetStageShader(::hgl::render::ShaderStage::Fragment))
        DumpStageGLSL("fs", frag_si->GetFinalGLSL());
    if (task)
        DumpStageGLSL("task", task->GetFinalGLSL());
    if ((!mesh_cache_hit || !fragment_cache_hit || (task && !task_cache_hit))
     && artifact_store
     && artifact_store->GetCacheMode() == ShaderCacheMode::ReadOnly)
        return false;

    if (!build_spec->CreateShaderDirect())
        return false;

    // 双 SPV 接口反射校验只在**至少一个 stage 新鲜编译**时执行：
    // 缓存命中的字节在当初入库（即走下面新鲜编译+SaveStageSPV 路径）时
    // 已被同一校验把关；每次命中都重新反射既浪费编译期，也会让
    // 门禁的合成 SPV 夹具（非真实 SPIR-V）打进 SPIRV-Cross 的异常路径。
    if ((!mesh_cache_hit || !fragment_cache_hit))
    {
        AnsiString stage_interface_error;
        if (!ValidateInterStageInterfaceReflection(
                mesh->GetSPVData(), mesh->GetSPVSize(),
                fragment->GetSPVData(), fragment->GetSPVSize(),
                stage_interface_error))
        {
            MLogErrorF(MtlShaderBuild,"[StageSPVCompiler] 双 Stage 接口反射校验失败：{}",
                      stage_interface_error.c_str());
            return false;
        }
    }

    if (artifact_store)
    {
        const auto &link = build_spec->GetProgramLink();
        const uint64 mesh_source_digest =
            ComputeGeneratedStageSourceDigest(
                mesh->GetFinalGLSL().Data(),
                static_cast<size_t>(mesh->GetFinalGLSL().Length()));
        const uint64 fragment_source_digest =
            ComputeGeneratedStageSourceDigest(
                fragment->GetFinalGLSL().Data(),
                static_cast<size_t>(fragment->GetFinalGLSL().Length()));
        if ((task && !task_cache_hit && !artifact_store->SaveStageSPV(
                link.task_stage, task->GetSPVData(), task->GetSPVSize(),
                ComputeGeneratedStageSourceDigest(
                    task->GetFinalGLSL().Data(),
                    static_cast<size_t>(task->GetFinalGLSL().Length()))))
         || (!mesh_cache_hit && !artifact_store->SaveStageSPV(
                link.mesh_stage,
                mesh->GetSPVData(),
                mesh->GetSPVSize(),
                mesh_source_digest))
         || (!fragment_cache_hit && !artifact_store->SaveStageSPV(
                link.fragment_stage,
                fragment->GetSPVData(),
                fragment->GetSPVSize(),
                fragment_source_digest)))
            return false;

        if (!artifact_store->SaveProgramMetadata(
                link,
                build_spec->GetProgramArtifactMetadata()))
            MLogWarningF(MtlShaderBuild,"[ShaderArtifactStore] failed to save program link metadata: {}",
                ToU8String(link.BuildKey().ToString()).c_str());

        // 生成的最终 GLSL 源随 SPV 一起落盘：与 stage SPV 缓存文件
        // 同样的主文件名（同目录，扩展名按 stage 定——.mesh/.frag），
        // 便于日后对照分析。Best-effort：失败只记日志，不阻断 shader 缓存。
        const shader::ShaderSource &mesh_glsl = mesh->GetFinalGLSL();
        if (task && artifact_store->GetCacheMode() != ShaderCacheMode::ReadOnly
         && !artifact_store->SaveStageGLSL(link.task_stage,
                                          task->GetFinalGLSL().Data(),
                                          static_cast<size_t>(task->GetFinalGLSL().Length())))
            MLogWarningF(MtlShaderBuild,"[ShaderArtifactStore] failed to save Task GLSL source: {}",
                        ToU8String(link.task_stage.ToString()).c_str());
        if (!mesh_glsl.IsEmpty())
            artifact_store->SaveStageGLSL(link.mesh_stage,
                                          mesh_glsl.Data(),
                                          static_cast<size_t>(mesh_glsl.Length()));
        const shader::ShaderSource &fragment_glsl = fragment->GetFinalGLSL();
        if (!fragment_glsl.IsEmpty())
            artifact_store->SaveStageGLSL(
                link.fragment_stage,
                fragment_glsl.Data(),
                static_cast<size_t>(fragment_glsl.Length()));
    }

    return true;
}



// ═══════════════════════════════════════════════════════════════════════════
// CompileMaterialStages — 阶段源 → ShaderBuildContext
//
// 两个阶段都物理固定：`config.fixed_mesh_source` /
// `config.fixed_fragment_source` 原样直通（网格阶段=固定 .mesh 源，片段阶段=
// 领域主着色器），没有占位符、没有代码模块拼装、没有文档合并。
// 此处只负责把它们编译成 SPV + 反射。
// 使用 SetFinalGLSL + CreateShaderDirect 直接编译。
// ═══════════════════════════════════════════════════════════════════════════

// ═══════════════════════════════════════════════════════════════════════════
// CompileMaterialStages 内部辅助实现
//
// CompileMaterialStages 的 7 步流水线被拆分为多个静态辅助函数，
// 描述符注册 / 行表声明 / binding 宏注入改为配表驱动，主函数仅做编排。
// 所有失败路径统一走 CompileContext::Fail() + FailCompile()（打印并 delete ctx）。
// ═══════════════════════════════════════════════════════════════════════════

struct CompileContext
{
    const StageSPVCompilerInput *input = nullptr;
    ShaderBuildContext *ctx = nullptr;
    std::string last_error;

    bool Fail(const std::string &reason)
    {
        last_error = reason;
        return false;
    }
};

static ShaderBuildContext *FailCompile(CompileContext &c)
{
    if (!c.last_error.empty())
    {
        MLogErrorF(MtlShaderBuild,"[CompileMaterialStages] material={} failed: {}",
            c.input && c.input->debug_name ? c.input->debug_name : "<unnamed>",
            c.last_error.c_str());
    }
    delete c.ctx;
    c.ctx = nullptr;
    return nullptr;
}

// ── Step 2: 创建 ShaderBuildContext ─────────────────────────────────────────
static bool CreateBuildContext(
    const StageSPVCompileConfig &config,
    const uint32_t shader_stage_bits,
    CompileContext &c)
{
    c.ctx = new ShaderBuildContext(config.primitive_type, shader_stage_bits);
    if (config.program_link)
        c.ctx->SetProgramLink(*config.program_link);
    c.ctx->SetArtifactStore(config.artifact_store);
    return true;
}

// ── Step 3a: 解析有效材质私有数据 SSBO 类型（编译配置单一声明）──────────────
// 一个材质只有一个私有数据 SSBO（MaterialPrivateData，名字固定
// DefaultMaterialPrivateDataName），类型由 ResolvedMaterial/CompileConfig
// 传入，不再从 provider manifest 推导。
static bool ResolveEffectiveMaterialPrivateData(
    const StageSPVCompileConfig &config,
    CompileContext &c,
    ::hgl::render::GlobalSSBOType &out_material_private_data)
{
    (void)c;
    out_material_private_data = config.material_private_data;

    // Material payloads are tracked by the material-specific enum; the generic
    // SSBOType namespace is reserved for non-material resources only.
    return ::hgl::render::IsGlobalSSBOType(out_material_private_data);
}



// ── Step 5a: set/binding 宏 ──────────────────────────────────────────────────
// 固定 ABI 的 set/binding 宏（L2W/MESH_DRAW_PARAMS/VIEWPORT/CAMERA/SKY/COLOR_PALETTE
// 及顶点系列）不再由编译器注入：descriptor_macros.glsl 为生成物
//（DescriptorMacroGen，数值真源 DescriptorSetTypeDef.h 的绑定枚举），模板与模块
// #include 后直接使用默认值，单一真源。
//
// 行表（material_data_addresses / l2w_index）无 set/binding 概念：
// BDA 化后行表经 pc_root + buffer_reference 寻址，声明由 index table 生成器恒发射。


// ── Step 6b: ShaderProgram artifact metadata ─────────────────────────────────
static bool BuildArtifactMetadata(
    const contract::PhysicalDeviceProfileLite *profile,
    ShaderBuildContext *ctx,
    CompileContext &c)
{
    if (!ctx->HasProgramLink())
        return true;

    ShaderProgramArtifactMetadata metadata{};
    if (!BuildShaderProgramArtifactMetadata(profile, *ctx, metadata))
        return c.Fail("failed to build ShaderProgram artifact metadata");
    ctx->SetProgramArtifactMetadata(metadata);
    return true;
}

ShaderBuildContext *CompileMaterialStages(
    const contract::PhysicalDeviceProfileLite *profile,
    const StageSPVCompilerInput &input,
    const StageSPVCompileConfig &config)
{
    // ctx 尚未创建，此处 FailCompile 只负责统一报告（delete nullptr 安全）
    CompileContext c{&input};

    // ── 两个阶段都必须是物理固定源 ────────────────────────────────
    // 生成器与文档层删除后不再有"合并 → 序列化"环节：两份固定源就是最终
    // 编译单元。缺任一份都是硬失败——静默降级只会让网格阶段变成空壳，症状
    // 出现在下游的 FinalizeShaderBuildContext，看不出根因。
    if (!config.fixed_mesh_source || !config.fixed_mesh_source[0])
    {
        c.Fail("mesh stage requires a fixed GLSL source "
               "(ShaderLibrary/topology/<shape_name>.mesh)");
        return FailCompile(c);
    }
    if (!config.fixed_fragment_source || !config.fixed_fragment_source[0])
    {
        c.Fail("fragment stage requires a fixed GLSL source "
               "(the domain master shader)");
        return FailCompile(c);
    }

    // ── Step 1: Config ────────────────────────────────────────────
    const ::hgl::render::PrimitiveType primitive_type = config.primitive_type;
    if (input.primitive_type != primitive_type)
    {
        c.Fail("primitive_type mismatch (input="
               + std::to_string(int(input.primitive_type))
               + ", config="
               + std::to_string(int(primitive_type)) + ")");
        return FailCompile(c);
    }

    if (config.resource_manifest
     && config.resource_manifest->IsValid()
     && config.material_definition)
    {
        if (!ValidateShaderCodeResourceManifestTextureReferences(
                *config.resource_manifest,
                *config.material_definition))
        {
            c.Fail(
                "Resource manifest references a texture absent from its material definition");
            return FailCompile(c);
        }

        const char *missing_sampler = nullptr;
        if (!ValidateShaderCodeResourceManifestSamplerReferences(
                *config.resource_manifest,
                *config.material_definition,
                &missing_sampler))
        {
            c.Fail(std::string("Resource manifest requires sampler preset '")
                   + (missing_sampler ? missing_sampler : "<null>")
                   + "' that the material does not declare in "
                     "[resources].samplers");
            return FailCompile(c);
        }
    }

    const uint32_t shader_stage_bits = config.shader_stage_flag_bits != 0
        ? config.shader_stage_flag_bits
        : uint32_t(::hgl::render::ShaderStage::MeshFragment);
    const bool has_task = (shader_stage_bits & uint32_t(::hgl::render::ShaderStage::Task)) != 0;
    const bool has_task_source = config.fixed_task_source && config.fixed_task_source[0];
    if (has_task != has_task_source
     || (config.program_link
      && (!config.program_link->IsValid()
       || config.program_link->has_task_stage != has_task)))
    {
        c.Fail("Task stage, source and program link must agree");
        return FailCompile(c);
    }

    // ── Step 2: Create ShaderBuildContext ─────────────────────────
    if (!CreateBuildContext(config, shader_stage_bits, c))
        return FailCompile(c);

    ShaderBuildContext *ctx = c.ctx;

    // ── Step 3: 材质私有数据 SSBO 类型（编译配置单一声明）──
    ::hgl::render::GlobalSSBOType effective_material_private_data = ::hgl::render::GlobalSSBOType::PBRSurface;
    if (!ResolveEffectiveMaterialPrivateData(config, c, effective_material_private_data))
        return FailCompile(c);

    // ── Step 5: 两份固定源直接成为最终阶段文本 ───────────────────
    // 没有文档合并/序列化：文本本身即完整编译单元，再套一层 version/define
    // 前缀会写出重复指令。
    ShaderCreateInfo *mesh = ctx->GetStageShader(::hgl::render::ShaderStage::Mesh);
    ShaderCreateInfo *frag = ctx->GetStageShader(::hgl::render::ShaderStage::Fragment);
    ShaderCreateInfo *task = ctx->GetStageShader(::hgl::render::ShaderStage::Task);
    if (task)
    {
        if (!config.fixed_task_source || !config.fixed_task_source[0])
        {
            c.Fail("Task stage requires a fixed source");
            return FailCompile(c);
        }
        task->SetFinalGLSL(config.fixed_task_source);
    }
    if (mesh)
        mesh->SetFinalGLSL(config.fixed_mesh_source);
    if (frag)
        frag->SetFinalGLSL(config.fixed_fragment_source);


    // ── Step 6: 运行时数据行需求（编译期直判，唯一活信号）──
    // 2026-10-11（S1）：原资源条目载体与其校验已整体删除；这里只保留
    // 「本材质是否需要 per-instance 运行时数据行」这一条编译期直判信号。
    // Runtime address rows are required by payload data or an active
    // texture-reference consumer. Depth variants may retain the definition's
    // declarations while omitting every provider that samples them.
    const bool has_active_texture_reference_consumer =
        config.material_definition
        && !config.material_definition->texture_declarations.empty()
        && (!config.resource_manifest
         || config.resource_manifest->texture_reference_count != 0);
    const bool has_material_ssbo_payload =
        ::hgl::render::IsGlobalSSBOType(effective_material_private_data)
        && (!config.material_definition
         || config.material_definition->vertex_varying.emit_data_index_id);
    const bool requires_recipe_runtime_rows =
        has_material_ssbo_payload
        || (config.material_definition
         && (config.material_definition->vertex_varying.emit_data_index_id
          || has_active_texture_reference_consumer));

    ctx->SetRequiresRecipeRuntimeRows(requires_recipe_runtime_rows);

    // ── payload 行需求（合并信号里的一类，单独留痕给运行期）──
    // `requires_recipe_runtime_rows` 为真不代表需要 payload 行：纯纹理材质只需要
    // `MaterialInstanceAddresses` 行表 + 纹理引用行，payload_index 从不被读取。
    // 运行期 `material_ssbo_binding` 校验若读合并信号，会把这类材质误判为缺绑定。
    // 判据与发射层同源（模块元数据 `require Resource MaterialData`），在此折成
    // 程序级信号，运行期不再按定义反推。
    bool requires_recipe_payload_row = false;
    if (!ResolvedMaterialRequiresPayloadRow(
            effective_material_private_data,
            config.material_definition,
            requires_recipe_payload_row))
    {
        c.Fail("Material payload row requirement query failed");
        return FailCompile(c);
    }

    ctx->SetRequiresRecipePayloadRow(requires_recipe_payload_row);

    if (!BuildArtifactMetadata(profile, ctx, c))
        return FailCompile(c);

    // ── Step 7: Compile directly → SPV ────────────────────────────
    if (config.defer_finalize)
        return ctx;

    if (!FinalizeShaderBuildContext(ctx))
    {
        c.Fail("FinalizeShaderBuildContext() failed");
        return FailCompile(c);
    }

    return ctx;
}


// ═══════════════════════════════════════════════════════════════════════════
// 发射层（原 MaterialShaderEmitter.cpp，2026 阶段5.2-g 并入本文件）
//
// 纯函数、零决策。无生成器终态下仍有消费者的只剩：
// DumpStageGLSL / BuildSamplerMacros / ResolvedMaterialRequiresPayloadRow。
// 文档拼装与序列化（BuildMaterialStageDocument 及其全部子步骤）已随文档层删除。
// ═══════════════════════════════════════════════════════════════════════════

// ── 诊断用 GLSL 落盘（声明见 StageSPVCompiler.h）────────────────────────
// 开关：ULRE_DEBUG.toml 的 channels.shadergen = true。运行时可开关，Release 同样有效
// ——排障往往就发生在 Release 跑批上，编译期裁掉等于没有。
void DumpStageGLSL(const char *stage, const std::string &text)
{
    if (!stage || text.empty())
        return;

    if (!ULRE_DEBUG_ON(ShaderGen))
        return;

    const OSString root = GetShaderCacheRootPath();
    if (root.IsEmpty())
        return;

    filesystem::Path directory(root);
    directory /= ToOSString("glsldump");
    const OSString directory_path = directory.ToOSString();

    if (!filesystem::IsDirectory(directory_path)
     && !filesystem::MakePath(directory_path))
        return;

    static std::atomic<uint32_t> dump_seq{0};
    const uint32_t seq = dump_seq.fetch_add(1);

    std::string file_name = "ulre_dump_";
    file_name += std::to_string(seq);
    file_name += "_";
    file_name += stage;
    file_name += ".glsl";

    filesystem::Path file_path(directory_path);
    file_path /= ToOSString(file_name);

    filesystem::SaveMemoryToFile(
        file_path.ToOSString(),
        text.data(),
        static_cast<int64>(text.size()));
}

void DumpStageGLSL(const char *stage, const AnsiString &text)
{
    if (!stage || text.IsEmpty())
        return;

    DumpStageGLSL(
        stage,
        std::string(text.c_str(), static_cast<size_t>(text.Length())));
}

void DumpStageGLSL(const char *stage, const shader::ShaderSource &text)
{
    if (!stage || text.IsEmpty())
        return;

    if (!ULRE_DEBUG_ON(ShaderGen))
        return;

    const OSString root = GetShaderCacheRootPath();
    if (root.IsEmpty())
        return;

    filesystem::Path directory(root);
    directory /= ToOSString("glsldump");
    const OSString directory_path = directory.ToOSString();

    if (!filesystem::IsDirectory(directory_path)
     && !filesystem::MakePath(directory_path))
        return;

    static std::atomic<uint32_t> dump_seq{0};
    const uint32_t seq = dump_seq.fetch_add(1);

    std::string file_name = "ulre_dump_";
    file_name += std::to_string(seq);
    file_name += "_";
    file_name += stage;
    file_name += ".glsl";

    filesystem::Path file_path(directory_path);
    file_path /= ToOSString(file_name);

    filesystem::SaveMemoryToFile(
        file_path.ToOSString(),
        text.Data(),
        static_cast<int64>(text.Length()));
}

std::string BuildSamplerMacros(const std::vector<std::string> &sampler_names)
{
    std::string macros;
    for (const auto &name : sampler_names)
    {
        if (name.empty())
            continue;
        const uint32_t idx = SamplerPresetLibrary::Instance().GetIndex(name.c_str());
        if (idx == ~0u)
        {
            // contract/sampler.toml 无此名字——不生成宏，shader 编译会因未定义
            // 宏显式失败（vs 静默错位成 Nearest）
            MLogErrorF(MtlShaderBuild,"[StageSPVCompiler] sampler preset not found: {} — check contract/sampler.toml ordering",
                      name.c_str());
            continue;
        }
        macros += "#define ";
        macros += name;
        macros += "Sampler ";
        macros += std::to_string(idx);
        macros += "u\n";
    }
    return macros;
}

// 材质源是否读取 payload 行（MTL_ROW）——由模块元数据判定，而不是靠模块名
// 里是否含 "material_source_texture" 反推（旧实现的 std::strstr 会误命中任何名字里
// 含该子串的模块，且无法表达新模块的诉求）。
//
// 判定依据：模块注解声明 `require Resource MaterialData`，即它会读材质数据行。
//   有（如 material_source_pbr_surface，用 MTL_ROW）→ true
//   无（如 material_source_texture，只用 MTL_TEX）  → false
static bool MaterialSourceRequiresMaterialDataRow(
    const char *module_name, bool &out_required) noexcept
{
    const GlslModuleDefinition *module =
        scene::assets::GetShaderLibraryModuleRegistry().FindByName(module_name);
    if (!module)
    {
        MLogErrorF(MtlShaderBuild,"[StageSPVCompiler] Material source module not registered: {}",
                  module_name);
        return false;
    }

    out_required = false;
    for (uint32 i = 0; i < module->semantic_requirement_count; ++i)
    {
        const GlslModuleSemanticRequirement &requirement =
            module->semantic_requirements[i];

        if (requirement.source == GlslModuleCapabilitySource::Resource
         && requirement.semantic == GlslModuleSemantic::MaterialData)
        {
            out_required = true;
            break;
        }
    }

    return true;
}

// 单个 provider 槽位的 payload 行需求。
// 模块名缺省（nullptr/空串）= 该槽位没有模块，自然不读 payload 行；
// 只有「模块名存在但注册表查不到」才算查询失败。
static bool MaterialProviderRequiresPayloadRow(
    const char *module_name, bool &out_required) noexcept
{
    out_required = false;
    if (!module_name || !module_name[0])
        return true;

    return MaterialSourceRequiresMaterialDataRow(module_name, out_required);
}

bool ResolvedMaterialRequiresPayloadRow(
    const ::hgl::render::GlobalSSBOType material_private_data,
    const ResolvedMaterial *material_definition,
    bool &out_required) noexcept
{
    out_required = false;
    if (!::hgl::render::IsGlobalSSBOType(material_private_data))
        return true;

    if (!material_definition)
    {
        // 连定义都没有 ⇒ 无从判定，保守按「需要 payload 行」处理。
        out_required = true;
        return true;
    }

    // 判据只有一条：材质提供的 GLSL 模块里是否声明了
    // `@ulre require Resource MaterialData`（= 真的会读 payload 行/MTL_ROW）。
    // 与「有没有纹理声明」无关 —— 纹理引用行（MTL_TEX）与 payload 行（MTL_ROW）
    // 是两类互不相交的需求，无纹理材质（VertexColor / Checkerboard / 纯 Surface
    // 天空）同样不读 payload 行，因而也不该向 recipe 索要 material_ssbo_binding。
    // （旧实现在无纹理声明时直接返回 true，把「无纹理」当成「一定读 payload」，
    //  误杀了 VertexColor / VertexPaletteColor / Checkerboard2D/3D 一类材质。）
    bool source_requires = false;
    if (!MaterialProviderRequiresPayloadRow(
            material_definition->material_source_module_name,
            source_requires))
        return false;

    bool surface_requires = false;
    if (!MaterialProviderRequiresPayloadRow(
            material_definition->surface_module_name.c_str(),
            surface_requires))
        return false;

    out_required = source_requires || surface_requires;
    return true;
}


}  // namespace hgl::mtl

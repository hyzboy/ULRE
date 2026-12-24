#include<hgl/log/LogModules.h>
/// MaterialProgramAssembler.cpp — phase-split generic material compilation.
///
/// This file is the behavior-preserving decomposition of the former
/// AssembleMaterialProgram function in MaterialResolver.cpp. Every
/// statement executes in the original order; intermediate values travel via
/// MaterialProgramAssemblyPlan. Do not reorder statements here — stage keys and
/// resource contracts depend on the exact hash input sequence.

#include <hgl/mtl/contract/ShaderGenContract.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/DomainOptions.h>
#include <hgl/mtl/MaterialCoverageContract.h>
#include <hgl/mtl/StageSPVCompiler.h>
#include <hgl/scene/font/CharQuadConfig.h>
#include <hgl/mtl/ShaderBuildContext.h>
#include <hgl/mtl/ShaderLibraryPath.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>
#include <hgl/mtl/ShaderCompilerProfileAPI.h>
#include <hgl/mtl/ShaderKeyUtility.h>
#include <hgl/mtl/contract/ShaderGenProfileTargetVersion.h>
#include <hgl/mtl/MaterialStageInterface.h>
#include <hgl/mtl/InterStageVaryingOptions.h>
#include <hgl/mtl/MeshShaderLimits.h>
#include <hgl/mtl/VertexNodeConfigResolver.h>
#include <hgl/mtl/GlslModuleRegistry.h>
#include <hgl/mtl/SamplerPreset.h>
#include "builder/MaterialResourceManifestBuilder.h"
#include "builder/MaterialProgramAssembler.h"
#include "contract/MaterialNormalPolicy.h"

#include <hgl/io/FileInputStream.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/LoadDataArray.h>
#include <hgl/sync/Mutex.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/utf.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl
{
    // thread_local：并发装配时各线程读回各自的失败原因；getter 返回的引用
    // 不会指向被其它线程改写中的缓冲。
    static thread_local AnsiString s_last_material_program_assembly_error;

    // ── ShaderLibrary 依赖闭包哈希缓存 ────────────────────────────────
    // 原为 ComputeShaderLibraryDependencyHash 的函数内 static；提升为文件级
    // 以便提供显式清空接口（库热替换后必须失效，见头文件注释）。
    static hgl::Mutex s_dependency_hash_mutex;
    static hgl::UnorderedMap<uint64, uint64> s_dependency_hash_cache;

    /// 容量上限：键为「最终文档 + 根」的内容哈希，材质变体持续新增时
    //  缓存无限增长；触顶即全清（缓存只是加速器，重建无正确性代价）。
    constexpr int s_dependency_hash_cache_capacity = 4096;

    namespace
    {
        // 设备能力推导：group size ≤ min(max_mesh_work_group_size_x,
        //   floor(max_mesh_output_vertices / 每线程顶点数),
        //   floor(max_mesh_output_primitives / 每线程图元数))。
        // 拒绝生成侧硬编码——设备上限由主程序从物理设备实测后经 profile 传入；
        // profile 为 null 或 limits 未填（0）时退回理想值。
        // VertexPassthrough 采用跨步协作模型（64 线程处理 192 顶点 64 三角形）。
        uint32_t ClampMeshInvocationsByDevice(
            const contract::PhysicalDeviceProfileLite *profile,
            const MeshShaderMode mode,
            const uint32_t ideal) noexcept
        {
            if (!profile)
                return ideal;

            const auto &l = profile->limits;
            const uint32_t verts_per_inv =
                GetMeshModeVerticesPerInvocation(mode);
            const uint32_t prims_per_inv =
                GetMeshModePrimitivesPerInvocation(mode);

            // 上限填 0 一律视为「该维度未填/无约束」，不参与取小。
            // 此前先拿 max_mesh_work_group_size_x 作种子、再以合并后的
            // cap==0 整体放行 ideal：只要这一项是 0，另外两项已填的
            // output_vertices / output_primitives 上限就被跳过，
            // 生成侧会产出超设备能力的 workgroup 尺寸。
            uint32_t result = ideal;
            const auto take_min = [&result](const uint32_t candidate)
            {
                if (candidate < result)
                    result = candidate;
            };
            if (l.max_mesh_work_group_size_x > 0)
                take_min(l.max_mesh_work_group_size_x);
            if (l.max_mesh_output_vertices > 0 && verts_per_inv > 0)
                take_min(l.max_mesh_output_vertices / verts_per_inv);
            if (l.max_mesh_output_primitives > 0 && prims_per_inv > 0)
                take_min(l.max_mesh_output_primitives / prims_per_inv);

            return result > 0 ? result : ideal;
        }

        /// 去掉某条顶点语义需求（面法线降级用）。
        bool RemoveVertexSemanticRequirement(
            ResolvedMaterial &definition,
            const ::hgl::render::VertexSemantic semantic) noexcept
        {
            for (int i = definition.vertex_semantic_requirements.GetCount() - 1;
                 i >= 0;
                 --i)
            {
                if (GetVertexSemanticFromGlslModuleSemantic(
                        definition.vertex_semantic_requirements[i].semantic)
                    != semantic)
                    continue;

                definition.vertex_semantic_requirements.Delete(i);
                return true;
            }
            return false;
        }

        /// 委托 mtl 层单一口径（`MaterialRecipe.h::HasMaterialVertexSemanticRequirement`）：
        /// 同一个判据还被 ECS 渲染层（几何错配判定）与契约测试使用，不能各写一份。
        bool HasVertexSemanticRequirement(
            const ResolvedMaterial &definition,
            const ::hgl::render::VertexSemantic semantic) noexcept
        {
            return HasMaterialVertexSemanticRequirement(definition, semantic);
        }

        // Phase 1 — purpose / coverage / varying / stage interface
        // (originally MaterialResolver.cpp:235-305)
        // ═══════════════════════════════════════════════════════════════════
        bool ResolvePurposeAndCoverage(
            const ResolvedMaterial &definition,
            const MaterialBuildRequest &request,
            const MaterialCoverageContract &effective_coverage,
            MaterialProgramAssemblyPlan &plan)
        {
            plan.purpose = request.shader_program_purpose;
            const PassProfileRequest &resolved_request =
                request.render_template_request;
            if (resolved_request.profile_id == PassProfileID::Unknown)
            {
                MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Material build requires a resolved render template request: name={}",
                   definition.domain_name.c_str());
                return false;
            }
            plan.coverage = effective_coverage;

            {
                if ((plan.purpose == ShaderProgramPurpose::DepthOnly
                  || plan.purpose == ShaderProgramPurpose::ShadowDepth)
                 && resolved_request.profile_id
                     != (plan.coverage.requires_alpha_evaluation
                          ? PassProfileID::ShadowCasterMasked
                          : PassProfileID::ShadowCasterOpaque))
                {
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Render template request rejected: name={} template={} expected={}",
                       definition.domain_name.c_str(),
                       GetPassProfileName(resolved_request.profile_id),
                       GetPassProfileName(plan.coverage.requires_alpha_evaluation
                           ? PassProfileID::ShadowCasterMasked
                           : PassProfileID::ShadowCasterOpaque));
                    return false;
                }

                PassProfileValidationDiagnostic diagnostic{};
                if (!ResolvePassProfile(
                       resolved_request,
                       scene::assets::GetShaderLibraryModuleRegistry(),
                       plan.resolved_render_template,
                       diagnostic))
                {
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Render template resolution failed: name={} template={} validation={} role={} module={} include={} expected={}",
                       definition.domain_name.c_str(),
                       GetPassProfileName(resolved_request.profile_id),
                       GetPassProfileValidationErrorName(diagnostic.error),
                       GetShaderModuleSlotRoleName(diagnostic.role),
                       diagnostic.module_name.IsEmpty() ? "" : diagnostic.module_name.c_str(),
                       diagnostic.include_path.IsEmpty() ? "" : diagnostic.include_path.c_str(),
                       diagnostic.expected_include_path.IsEmpty() ? "" : diagnostic.expected_include_path.c_str());
                    return false;
                }
                plan.resolved_template_hash =
                    plan.resolved_render_template.request.GetHash();
            }
            plan.depth_purpose =
                plan.purpose == ShaderProgramPurpose::DepthOnly
             || plan.purpose == ShaderProgramPurpose::ShadowDepth;

            plan.effective_vertex_varying =
                ResolveMaterialVertexVaryingConfig(
                    definition,
                    plan.purpose,
                    plan.coverage);
            plan.vertex_definition = definition;
            plan.vertex_definition.vertex_varying =
                plan.effective_vertex_varying;
            if (plan.depth_purpose)
            {
                plan.vertex_definition.vertex_semantic_requirements.Clear();
                for (int i = 0;
                     i < definition.vertex_semantic_requirements.GetCount();
                     ++i)
                {
                    const auto &requirement =
                        definition.vertex_semantic_requirements[i];
                    const ::hgl::render::VertexSemantic semantic =
                        GetVertexSemanticFromGlslModuleSemantic(
                            requirement.semantic);
                    if (IsMaterialVertexSemanticRequiredForVarying(
                            semantic, plan.effective_vertex_varying))
                    {
                        plan.vertex_definition.vertex_semantic_requirements.Add(
                            requirement);
                    }
                }
            }

            hgl::ValueArray<mtl::InterStageSemanticContractEntry> stage_interface;
            MaterialStageInterfaceDiagnostic stage_interface_diagnostic{};
            if (!BuildMaterialStageInterface(
                    plan.effective_vertex_varying,
                    stage_interface,
                    stage_interface_diagnostic))
            {
                MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Material stage interface build failed: name={} error={}",
                    definition.domain_name.c_str(),
                    GetMaterialStageInterfaceErrorName(
                        stage_interface_diagnostic.error));
                return false;
            }

            return true;
        }

        // ═══════════════════════════════════════════════════════════════════
        // Phase 2 — resolved vertex ABI
        // (originally MaterialResolver.cpp:307-338)
        // ═══════════════════════════════════════════════════════════════════
        bool ResolveVertexABI(
            const ResolvedMaterial &definition,
            const MaterialBuildRequest &request,
            MaterialProgramAssemblyPlan &plan)
        {
            plan.vertex_node_config =
                ResolveMaterialVertexNodeConfig(definition, request);
            // 求解结果必须回写到 ABI 求解用的那份定义：`vertex_node_config` 有四个
            // 来源（request 覆盖 > recipe > definition > 默认），而 `definition` 里
            // 存的是**最弱的那一层**。不回写就会出现「mesh 发射器用 recipe 的
            // PixelToLocal，ABI 对账却用 definition 的 Passthrough3D」——
            // 位置分量数一个 2 一个 3，`CheckPositionComponentCount` 必然硬失败
            // （DrawTriangle 的 VertexColor 就是这么炸的）。
            plan.vertex_definition.vertex_node_config = plan.vertex_node_config;
            plan.resolved_vertex_input_glsl.Clear();

            // CharQuad / ParticleQuad: mesh shader self-declares all SSBOs; no vertex ABI needed.
            if (IsCharQuadMode(definition.mesh_shader_mode) || IsParticleQuadMode(definition.mesh_shader_mode))
                return true;

            {
                MaterialResolvedVertexABI resolved_abi;
                if (!BuildResolvedMaterialVertexABI(
                        plan.vertex_definition, request, resolved_abi))
                {
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Resolved vertex ABI build failed: name={}",
                              definition.domain_name.c_str());
                    return false;
                }
                plan.resolved_vertex_input_glsl = resolved_abi.vertex_input_glsl;
            }
            return true;
        }

        /// 资源布局身份 = manifest 内容哈希（契约层删除后的等价式，见 Phase 5 处注释）。
        inline uint64 ComputeResourceLayoutHash(
            const bool depth_purpose, const uint64 manifest_stable_hash) noexcept
        {
            hgl::hash::FNV1aHasher64 empty_entries;
            empty_entries << uint32(0);

            hgl::hash::FNV1aHasher64 h;
            h << (depth_purpose ? uint64(0) : manifest_stable_hash)
              << static_cast<uint64>(empty_entries);
            return h;
        }

        // ═══════════════════════════════════════════════════════════════════
        // Phase 2.5 — mesh stage 发射模式
        //
        // 模式与 invocation 上限只依赖 profile + definition + primitive，与
        // 生成的 GLSL 无关；但它们决定 max_vertices/max_primitives 与部分
        // #define，所以必须早于 Phase 4 定下来。
        // ═══════════════════════════════════════════════════════════════════
        bool ResolveMeshStageMode(
            const contract::PhysicalDeviceProfileLite *profile,
            const ResolvedMaterial &definition,
            MaterialProgramAssemblyPlan &plan)
        {
            // 模式选择优先级：definition.mesh_shader_mode > primitive_type 推断
            if (IsCharQuadMode(definition.mesh_shader_mode))
            {
                plan.mesh_shader_mode = MeshShaderMode::CharQuad;

                // ── CharQuad 的线程数是**锁死**契约，不能被钳到更小 ──
                //
                // CPU 端 dispatch（TextRenderPipeline）按 TEXT_CHARQUAD_MAX_INVOCATIONS
                // 整除算组数，它拿不到 shader 的 local_size_x。于是生成侧一旦出现
                // 更小的 group size，就变成「shader 每组处理不足 64 个字符，而 CPU
                // 仍按 64 派发」—— 尾部字符整段不显示，且没有任何报错。
                //
                // 两条会缩小的路径都在这里拦下：
                //   ① 材质 TOML 的 mesh_shader_max_invocations 不是 64；
                //   ② 设备能力上限（ClampMeshInvocationsByDevice）< 64。
                // ② 在符合 Vulkan 规范的设备上不会发生（保证 maxMeshOutputVertices
                // ≥ 256、max_mesh_work_group_size_x ≥ 128 ⇒ 64 恒可达），一旦发生
                // 说明设备不合规，宁可构建失败也不能发出与 CPU 派发不符的 shader。
                const uint32_t declared = definition.mesh_shader_max_invocations;
                if (declared != 0 && declared != TEXT_CHARQUAD_MAX_INVOCATIONS)
                {
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] CharQuad 线程数契约被破坏：definition={} mesh_shader_max_invocations={} 必须为 {}（CPU dispatch 固定按该常量算组数，改小会整段漏字）",
                        definition.domain_name.c_str(),
                        static_cast<unsigned>(declared),
                        static_cast<unsigned>(TEXT_CHARQUAD_MAX_INVOCATIONS));
                    return false;
                }

                const uint32_t clamped = ClampMeshInvocationsByDevice(
                    profile, plan.mesh_shader_mode,
                    TEXT_CHARQUAD_MAX_INVOCATIONS);
                if (clamped != TEXT_CHARQUAD_MAX_INVOCATIONS)
                {
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] CharQuad 线程数契约无法兑现：definition={} 设备能力上限折算后 group_size={} < {}（CPU dispatch 固定按 {} 算组数，退让会整段漏字）",
                        definition.domain_name.c_str(),
                        static_cast<unsigned>(clamped),
                        static_cast<unsigned>(TEXT_CHARQUAD_MAX_INVOCATIONS),
                        static_cast<unsigned>(TEXT_CHARQUAD_MAX_INVOCATIONS));
                    return false;
                }

                // CharQuad: 每线程 4 顶点，64 × 4 = 256 = Vulkan 保证的
                // maxMeshOutputVertices 下限（TEXT_CHARQUAD_MAX_INVOCATIONS 与
                // CPU dispatch 共享）。
                plan.mesh_max_invocations = TEXT_CHARQUAD_MAX_INVOCATIONS;
                // CharQuad 自声明所有 SSBO，不需要外部顶点输入/provider
            }
            else if (IsParticleQuadMode(definition.mesh_shader_mode))
            {
                plan.mesh_shader_mode = MeshShaderMode::ParticleQuad;
                const uint32_t declared = definition.mesh_shader_max_invocations;
                if (declared != 0 && declared != kMeshParticleQuadMaxInvocations)
                {
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] ParticleQuad 线程数契约被破坏：definition={} mesh_shader_max_invocations={} 必须为 {}",
                        definition.domain_name.c_str(),
                        static_cast<unsigned>(declared),
                        static_cast<unsigned>(kMeshParticleQuadMaxInvocations));
                    return false;
                }

                const uint32_t clamped = ClampMeshInvocationsByDevice(
                    profile, plan.mesh_shader_mode, kMeshParticleQuadMaxInvocations);
                if (clamped != kMeshParticleQuadMaxInvocations)
                {
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] ParticleQuad 线程数契约无法兑现：definition={} 设备能力上限折算后 group_size={} < {}",
                        definition.domain_name.c_str(),
                        static_cast<unsigned>(clamped),
                        static_cast<unsigned>(kMeshParticleQuadMaxInvocations));
                    return false;
                }

                plan.mesh_max_invocations = kMeshParticleQuadMaxInvocations;
            }
            else if (definition.mesh_shader_mode == MeshShaderMode::LineList)
            {
                plan.mesh_shader_mode = MeshShaderMode::LineList;

                // ── LineList 与 CharQuad 同理：线程数是 CPU 派发契约，锁死 64 ──
                // SimpleLineRenderPipeline 的 Draw 按 MESH_GROUP_SIZE=64 整除算组数，
                // 拿不到 shader 的 local_size_x；钳小会造成尾部线段整段缺失且无报错。
                const uint32_t declared = definition.mesh_shader_max_invocations;
                if (declared != 0 && declared != kMeshLineListMaxInvocations)
                {
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] LineList 线程数契约被破坏：definition={} mesh_shader_max_invocations={} 必须为 {}（CPU dispatch 固定按该常量算组数，改小会整段漏线）",
                        definition.domain_name.c_str(),
                        static_cast<unsigned>(declared),
                        static_cast<unsigned>(kMeshLineListMaxInvocations));
                    return false;
                }

                const uint32_t clamped = ClampMeshInvocationsByDevice(
                    profile, plan.mesh_shader_mode,
                    kMeshLineListMaxInvocations);
                if (clamped != kMeshLineListMaxInvocations)
                {
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] LineList 线程数契约无法兑现：definition={} 设备能力上限折算后 group_size={} < {}（CPU dispatch 固定按 {} 算组数，退让会整段漏线）",
                        definition.domain_name.c_str(),
                        static_cast<unsigned>(clamped),
                        static_cast<unsigned>(kMeshLineListMaxInvocations),
                        static_cast<unsigned>(kMeshLineListMaxInvocations));
                    return false;
                }

                plan.mesh_max_invocations = kMeshLineListMaxInvocations;
            }
            else if (plan.primitive_type == hgl::render::PrimitiveType::Lines)
            {
                plan.mesh_shader_mode = MeshShaderMode::LineQuad;
                plan.mesh_max_invocations = ClampMeshInvocationsByDevice(
                    profile, plan.mesh_shader_mode, kMeshLineQuadMaxInvocations);
            }
            else
            {
                plan.mesh_shader_mode = MeshShaderMode::VertexPassthrough;
                plan.mesh_max_invocations = ClampMeshInvocationsByDevice(
                    profile, plan.mesh_shader_mode, kMeshVertexPassthroughMaxInvocations);
            }

            return true;
        }

        // ═══════════════════════════════════════════════════════════════════
        // Phase 3 — resource manifest
        // (originally MaterialResolver.cpp:339-438)
        // ═══════════════════════════════════════════════════════════════════
        bool BuildResourceContract(
            const ResolvedMaterial &definition,
            MaterialProgramAssemblyPlan &plan)
        {
            plan.manifest = ShaderCodeResourceManifest{};
            ResolvedMaterial manifest_definition = definition;
            if (plan.depth_purpose)
                manifest_definition.code_module_requirements.clear();
            const char *provider_root_names[2]{};
            uint32 provider_root_count = 0;
            const GlslModuleRegistry &module_registry =
                scene::assets::GetShaderLibraryModuleRegistry();
            const bool include_coverage_providers =
                !plan.depth_purpose
             || plan.coverage.requires_alpha_evaluation;
            const ShaderModuleSlotRole provider_roles[] =
            {
                ShaderModuleSlotRole::MaterialSourceProvider,
                ShaderModuleSlotRole::NTBProvider
            };
            for (const ShaderModuleSlotRole role : provider_roles)
            {
                if (!include_coverage_providers
                 || (plan.depth_purpose
                  && role == ShaderModuleSlotRole::NTBProvider))
                    break;
                const PassProfileModuleRoot *root =
                    plan.resolved_render_template.request.FindModuleRoot(role);
                if (!root)
                    continue;
                const GlslModuleDefinition *provider =
                    module_registry.FindByName(root->module_name.c_str());
                if (!provider)
                {
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Selected provider has no registered metadata: {}",
                              root->module_name.c_str());
                    return false;
                }
                if (provider_root_count < 2)
                    provider_root_names[provider_root_count++] = provider->name;
            }
            if (!resource_manifest_builder::BuildMaterialShaderCodeResourceManifest(
                    manifest_definition, plan.manifest,
                    provider_root_names, provider_root_count, &module_registry))
            {
                MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Generic material resource manifest failed: name={}",
                          definition.domain_name.c_str());
                return false;
            }
            const char *invalid_texture_reference = nullptr;
            if (!ValidateShaderCodeResourceManifestTextureReferences(
                    plan.manifest,
                    manifest_definition,
                    &invalid_texture_reference))
            {
                MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Provider texture reference is not declared by material: material={} texture={}",
                    definition.domain_name.c_str(),
                    invalid_texture_reference
                        ? invalid_texture_reference
                        : "<invalid>");
                return false;
            }
            const char *missing_sampler_reference = nullptr;
            if (!ValidateShaderCodeResourceManifestSamplerReferences(
                    plan.manifest,
                    manifest_definition,
                    &missing_sampler_reference))
            {
                MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Provider sampler preset is not declared by material: material={} sampler={}",
                    definition.domain_name.c_str(),
                    missing_sampler_reference
                        ? missing_sampler_reference
                        : "<invalid>");
                return false;
            }
            if (!plan.manifest.IsValid())
            {
                MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Generic material resource contract failed: name={} error={}",
                          definition.domain_name.c_str(),
                          GetShaderCodeResourceManifestErrorName(plan.manifest.error));
                return false;
            }
            // 2026-10-11（S1）：原「由 definition 推导描述符条目 → 构建描述符契约」两步已整体删除 ——
            // 推导函数恒返回空（definition 侧不再声明任何描述符），契约与其校验/哈希随之无消费者。
            return true;
        }

        // ═══════════════════════════════════════════════════════════════════
        // Phase 4 — vertex + fragment stage sources
        // (originally MaterialResolver.cpp:439-531)
        // ═══════════════════════════════════════════════════════════════════

        // 网格阶段「物理固定」主着色器名
        //
        // 名字 = 几何模式前缀 + 拓扑容量，**仅此两项**。
        //
        // 输出接口（哪些 varying、location、插值）由
        // `module/stage/interstage_varying.glsl` 与 `generated/common_options.glsl`
        // 共同决定，与挑哪份 `.mesh` 无关，因此每种几何模式只剩一份主着色器：
        // `tri_192.mesh` / `linequad_256.mesh` / `charquad_256.mesh`。
        // 迁移前名字里还带 varying token 串（`linequad_256_dataid_lum` 之类），
        // 于是「材质要传什么」被物化成了磁盘文件，且名字必须与文件逐字对齐 ——
        // 拼错就是一次运行期「主着色器加载失败」。
        //
        // 名字就是 `ShaderLibrary/topology/<名>.mesh` 的文件名。容量进名字是
        // 为了让「layout 行的 max_vertices」与文件名保持同一份事实：改了拓扑容量
        // 就必须同时改文件名与文件内容，不可能只改一半。
        AnsiString BuildMeshShapeName(
            const MeshShaderMode mode,
            const uint32 max_vertices)
        {
            const char *prefix = "tri_";
            if (IsCharQuadMode(mode))
                prefix = "charquad_";
            else if (IsParticleQuadMode(mode))
                prefix = "particlequad_";
            else if (mode == MeshShaderMode::LineQuad)
                prefix = "linequad_";
            else if (mode == MeshShaderMode::LineList)
                prefix = "linelist_";

            AnsiString name(prefix);
            name += AnsiString::numberOf(max_vertices);
            return name;
        }

        /// 读 ShaderLibrary 下的一个模块（相对 include 路径）。
        bool LoadShaderLibraryModule(
            const shader::ShaderIncludePath &include_path,
            shader::ShaderSource &out_source)
        {
            return scene::assets::ReadShaderLibraryModuleText(include_path, out_source);
        }

        // ── 固定 mesh 源的拓扑字面量校验 ────────────────────────────────────
        //
        // 固定 `.mesh` 文件把 topology 三行（local_size_x / max_vertices /
        // max_primitives）写成了**字面量数据**。形状键只哈希「模式 + invocation 数」，
        // 不哈希这三行，于是手改文件里的数字不会让键失配：文件照样被找到、照样编译，
        // 然后 CPU 派发组数与 shader 执行规模/输出容量悄悄分叉——正是
        // `L0.charquad-workgroup-contract` 记录的历史缺陷（每组处理不足，尾部整段
        // 漏画且无报错），只是缺陷从代码搬到了数据里。
        //
        // 因此每次装配都把实际文本解析回数值，与 ResolveMeshModeTopology 的契约逐位
        // 比对；三条路径（request 覆盖 / 目录固定源 / 生成器）一视同仁。生成器侧
        // 按构造必然一致，多跑一次只多几次字符串查找。
        bool ValidateMeshSourceTopology(
            const shader::ShaderSource &source,
            const MaterialProgramAssemblyPlan &plan)
        {
            const AnsiString source_text = source.ToAnsiString();
            const char *const source_data = source_text.c_str();
            const int source_length = source_text.Length();
            const auto find_text = [&source_text](const char *needle) -> int
            {
                if (!needle || !needle[0])
                    return -1;
                return source_text.FindSubStringPosition(AnsiString(needle));
            };

            if (find_text("meshlet_64.mesh") >= 0
             || find_text("MeshletDescriptor") >= 0)
            {
                const char *prefixes[3] =
                {
                    "local_size_x = ",
                    ", max_vertices = ",
                    ", max_primitives = ",
                };
                const uint32_t expected[3] = { 64u, 64u, 124u };
                for (uint32_t i = 0; i < 3u; ++i)
                {
                    const int at = find_text(prefixes[i]);
                    if (at < 0)
                        return false;
                    int cursor = at + AnsiString(prefixes[i]).Length();
                    uint64_t actual = 0;
                    size_t digits = 0;
                    while (cursor < source_length
                        && source_data[cursor] >= '0'
                        && source_data[cursor] <= '9')
                    {
                        actual = actual * 10u
                               + static_cast<uint64_t>(source_data[cursor] - '0');
                        ++cursor;
                        ++digits;
                    }
                    if (digits == 0 || actual != expected[i])
                        return false;
                }
                return true;
            }
            const MeshModeCapacity capacity = ResolveMeshModeTopology(
                plan.mesh_shader_mode, plan.mesh_max_invocations);

            struct ExpectedToken
            {
                const char *label;
                const char *prefix;
                uint32_t    expected;
            };

            const ExpectedToken tokens[3] =
            {
                { "local_size_x", "local_size_x = ", plan.mesh_max_invocations },
                { "max_vertices", ", max_vertices = ", capacity.max_vertices },
                { "max_primitives", ", max_primitives = ", capacity.max_primitives },
            };

            for (const ExpectedToken &token : tokens)
            {
                const int at = find_text(token.prefix);
                if (at < 0)
                {
                    s_last_material_program_assembly_error =
                        "fixed mesh source is missing a topology declaration";
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Mesh source has no {} declaration: mode={} invocations={}",
                        token.label,
                        static_cast<unsigned>(plan.mesh_shader_mode),
                        static_cast<unsigned>(plan.mesh_max_invocations));
                    return false;
                }

                int cursor = at + AnsiString(token.prefix).Length();
                uint64_t actual = 0;
                size_t digits = 0;
                while (cursor < source_length
                    && source_data[cursor] >= '0' && source_data[cursor] <= '9')
                {
                    actual = actual * 10u
                           + static_cast<uint64_t>(source_data[cursor] - '0');
                    ++cursor;
                    ++digits;
                }

                if (digits == 0 || actual != token.expected)
                {
                    s_last_material_program_assembly_error =
                        "fixed mesh source topology disagrees with the build contract";
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Mesh source {} mismatch: declared={} expected={} mode={} invocations={}（CPU 侧按契约派发/取址，数值分叉会静默漏画或读越界）",
                        token.label,
                        static_cast<unsigned long long>(actual),
                        static_cast<unsigned>(token.expected),
                        static_cast<unsigned>(plan.mesh_shader_mode),
                        static_cast<unsigned>(plan.mesh_max_invocations));
                    return false;
                }
            }

            return true;
        }

        bool GenerateStageSources(
            const ResolvedMaterial &definition,
            const MaterialBuildRequest &request,
            const FixedStageInputs &fixed,
            MaterialProgramBuildCapture *build_capture,
            MaterialProgramAssemblyPlan &plan)
        {
            if (build_capture)
                build_capture->Clear();

            // 显式覆盖（离线/回归通道）：调用方保证文本与已解析的
            // mode / ABI / stage interface 相符。即便源文本是覆盖的，
            // options 的**摘要与 capture** 仍要照常计算——否则 digest 恒 0、
            // 缓存目录不重新发射 common_options.glsl / mesh_options.glsl，
            // 覆盖源引用这些生成头时会读到上一材质的陈旧残留文件。
            const bool using_override_mesh_source =
                fixed.mesh_source && fixed.mesh_source[0];
            AnsiString shape_name;      // 覆盖路径下为空（无形状名）
            if (using_override_mesh_source)
            {
                const AnsiString mesh_text(fixed.mesh_source);
                if (!plan.ms.Assign(mesh_text.c_str(), mesh_text.Length()))
                    return false;
                plan.mesh_source_was_fixed = true;
            }
            else
            {
                // ── 主路径：形状名 → ShaderLibrary/topology/<形状名>.mesh ──
                //
                // 三种几何模式（VertexPassthrough / LineQuad / CharQuad）走**同
                // 一条**路径：只按「模式 + 拓扑容量」算出形状名，加载唯一的拓扑
                // 主着色器。varying 集合由 common_options.glsl 决定，不再进入形状名。
                //
                // 主体对「同一输出接口」是逐字节相同的；顶点解码（s1_*）、位置
                // 映射（s2_*）、投影（s3_*）三件事全部由
                // `generated/mesh_options.glsl` 注入。构建器只负责算出这三者的
                // 路径、把内容交给 options 发射器，再把落盘交给后端。
                const MeshModeCapacity capacity = ResolveMeshModeTopology(
                    plan.mesh_shader_mode, plan.mesh_max_invocations);
                shape_name = BuildMeshShapeName(
                    plan.mesh_shader_mode, capacity.max_vertices);
                const AnsiString master_include_path =
                    AnsiString("topology/") + shape_name + AnsiString(".mesh");

                shader::ShaderIncludePath master_path;
                shader::ShaderSource master_source;
                if (!master_path.Assign(master_include_path.c_str(), master_include_path.Length())
                 || !LoadShaderLibraryModule(master_path, master_source))
                {
                    s_last_material_program_assembly_error =
                        AnsiString("fixed mesh master source is missing or unreadable: ")
                        + master_include_path;
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Generic material build cannot load fixed mesh master: name={} shape={} path={} mode={} invocations={}",
                        definition.domain_name.c_str(),
                        shape_name.c_str(),
                        master_include_path.c_str(),
                        static_cast<unsigned>(plan.mesh_shader_mode),
                        static_cast<unsigned>(plan.mesh_max_invocations));
                    return false;
                }

                plan.ms = master_source;
                plan.mesh_source_was_fixed = true;
                {
                    hgl::hash::FNV1aHasher64 shape_hasher;
                    shape_hasher.AppendBytes(
                        shape_name.c_str(),
                        static_cast<size_t>(shape_name.Length()));
                    plan.mesh_source_shape_key = shape_hasher;
                }
            }

            // ── 阶段间 varying 开关：`generated/common_options.glsl` ────────
            //
            // 与 `mesh_options` / `frag_options` 不同，这一份是**两个 stage 共用**
            // 的：网格阶段据它声明 out 数组并写值，片段阶段据它声明 in 并解包。
            // 一个文件同时决定了「传什么」和「两端怎么读」，接口错配从结构上消失
            // （此前 varying 集合散落在多份 .mesh 变体与各 .frag 的手写声明中）。
            //
            // 发射在模式判断之外：CharQuad 也走统一 varying 文件，只是它不消费
            // mesh_options（顶点链路自持）。
            {
                const mtl::InterStageSemanticMask mask =
                    mtl::GetMaterialInterStageSemanticMask(plan.effective_vertex_varying);

                AnsiString common_options_glsl;
                if (!mtl::EmitInterStageVaryingOptions(mask, common_options_glsl))
                {
                    s_last_material_program_assembly_error =
                        AnsiString("interstage varying options emit failed "
                                   "(mask has a semantic the unified varying file "
                                   "does not implement) for shape ")
                        + shape_name;
                    MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Generic material build failed to emit interstage varying options: name={} shape={} mask=0x{:08x}",
                        definition.domain_name.c_str(),
                        shape_name.c_str(),
                        static_cast<unsigned>(mask));
                    return false;
                }

                if (build_capture)
                    build_capture->interstage_varying_options =
                        common_options_glsl;

                // 语义集合决定 out/in 数组的**集合**，因此也决定网格阶段的编译
                // 输入：同一份主着色器文本 + 不同 common_options 就是两次编译。
                // 它和 mesh_options 一样不在 ShaderLibrary 的 include 闭包内。
                plan.interstage_varying_options_digest = HashFinalShaderSource(
                    common_options_glsl.c_str(),
                    static_cast<size_t>(common_options_glsl.Length()));
            }

            // ── CharQuad 不消费 options ────────────────────────────────
                //
                // CharQuad 的顶点 ABI 求解器在 `VertexInputMode::None` 上直接
                // 返回（没有 stream_*/position_*/transform_* 三段），options 只能是空文件；而主
                // 着色器自持全部 SSBO 与 2D 变换链（直接乘 viewport.ortho_matrix），
                // 也不需要它们。发一份空 options 只会多一次磁盘写入，故跳过。
                if (!IsCharQuadMode(plan.mesh_shader_mode) && !IsParticleQuadMode(plan.mesh_shader_mode))
                {
                    mtl::MeshOptionsInput mesh_options_input;
                    mesh_options_input.vertex_decode_includes =
                        plan.resolved_vertex_input_glsl.c_str();
                    mesh_options_input.position_mapping_module =
                        VertexNodeConfigResolver::GetMappingModulePath(
                            plan.vertex_node_config);
                    mesh_options_input.stage3_module =
                        VertexNodeConfigResolver::GetStage3ModulePath(
                            plan.vertex_node_config);
                    // 调色板身份类通道（MeshletID / GeometryID）都在网格阶段写
                    // fragVertexColor，因此宏必须进到 mesh_options；其余通道的着色
                    // 全部发生在片元阶段，网格阶段不需要知道。
                    constexpr int32 kMaxMeshDebugDefines = 2;
                    const char *mesh_compile_defines[kMaxMeshDebugDefines] = {};
                    uint32 mesh_compile_define_count = 0;
                    for (const auto &define : definition.compile_defines)
                    {
                        if (define != "HGL_DEBUG_VIEW_MESHLET"
                            && define != "HGL_DEBUG_VIEW_GEOMETRY_ID")
                            continue;
                        if (mesh_compile_define_count >= kMaxMeshDebugDefines)
                            break;
                        mesh_compile_defines[mesh_compile_define_count++] = define.c_str();
                    }
                    if (mesh_compile_define_count > 0)
                    {
                        mesh_options_input.mesh_compile_defines = mesh_compile_defines;
                        mesh_options_input.mesh_compile_define_count =
                            mesh_compile_define_count;
                    }

                    AnsiString mesh_options_glsl;
                    if (!mtl::EmitMeshOptions(mesh_options_input, mesh_options_glsl))
                    {
                        s_last_material_program_assembly_error =
                            AnsiString("mesh options emit failed (inconsistent vertex "
                                       "decode / position mapping / stage3 combination) "
                                       "for shape ")
                            + shape_name;
                        MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Generic material build failed to emit mesh options: name={} shape={} mapping={} stage3={}",
                            definition.domain_name.c_str(),
                            shape_name.c_str(),
                            VertexNodeConfigResolver::GetMappingModulePath(
                                plan.vertex_node_config),
                            VertexNodeConfigResolver::GetStage3ModulePath(
                                plan.vertex_node_config));
                        return false;
                    }

                    if (build_capture)
                        build_capture->mesh_options = mesh_options_glsl;

                    // ── stage key 必须覆盖 options 内容 ────────────────────
                    // 主着色器文本对「同形状」是**逐字节相同**的：两种完全不同的
                    // 顶点格式/位置映射会算出同一个 stage key，磁盘上旧 SPV 被永久
                    // 命中复用（症状：换了顶点格式却还是老几何）。options 文件的
                    // include 闭包不在 ShaderLibrary 下，闭包哈希自然抓不到它，
                    // 所以它的摘要显式进 compile_inputs_hash——它是**编译输入**，
                    // 不是文本的一部分，落地的主着色器保持纯 GLSL。
                    plan.mesh_options_digest = HashFinalShaderSource(
                        mesh_options_glsl.c_str(),
                        static_cast<size_t>(mesh_options_glsl.Length()));
                }

            // ── mesh 源拓扑与构建契约必须逐位一致（见 ValidateMeshSourceTopology）──
            if (!ValidateMeshSourceTopology(plan.ms, plan))
                return false;

            // ── 片段阶段：物理固定，永远不由本函数发射 ──────────────────────
            //
            // 固定源直接成为最终片段文本。它同时也喂 stage key 的
            // definition_hash——键与真正被编译的文本是同一份字节。
            //
            // 缺失即硬失败：片段拼装路径已经删掉，没有"退回去生成"这回事。
            // 让它留在空指针上静默产出空片段，症状会是下游的
            // `FinalizeShaderBuildContext` 悄悄 false，看不出根因。
            if (!fixed.fragment_source
             || !fixed.fragment_source[0])
            {
                s_last_material_program_assembly_error =
                    "fixed fragment source is required (fragment stage is physically fixed)";
                MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Generic material build has no fixed fragment source: name={}",
                    definition.domain_name.c_str());
                return false;
            }

            const AnsiString fragment_text(fixed.fragment_source);
            plan.fs.Assign(fragment_text.c_str(), fragment_text.Length());
            if (plan.fs.Length() == 0)
                return false;

            return true;
        }

        // ═══════════════════════════════════════════════════════════════════
        // ShaderLibrary 模块依赖内容哈希
        //
        // 最终文档（plan.ms / plan.fs）对 ShaderLibrary 里的 GLSL 模块只保留
        // `#include "path"` 指令，真正的展开发生在编译期（GLSLCompiler 按
        // 唯一的 ShaderLibrary 根目录解析并拼接源文件）。
        // 因此若只把文档正文纳入哈希，修改被 include 的模块 .glsl 不会改变
        // stage key，磁盘上旧的 SPV 产物会被永久命中复用（曾导致长时间静默
        // 运行陈旧阴影代码）。这里按同样的 include 搜索顺序递归遍历依赖闭包，
        // 把每个模块文件的正文并入哈希，使模块内容变化必然产生新的 stage key。
        // ═══════════════════════════════════════════════════════════════════

        /// 以「长度前缀 + 原始字节」方式并入哈希，保证拼接边界可区分
        void HashShaderLibraryText(
            hgl::hash::FNV1aHasher64 &hasher, const char *text, const size_t length)
        {
            hasher << static_cast<uint64>(length);

            if (text && length > 0)
                hasher.AppendBytes(text, length);
        }

        /// 递归把文档里 `#include "..."` 指向的模块**正文**并入哈希。
        ///
        /// 最终文档对 ShaderLibrary 里的 GLSL 模块只保留 include 指令，真正的
        /// 展开发生在编译期。因此只哈希文档正文不够：改一个被 include 的 .glsl
        /// 不会改变 stage key，磁盘上旧的 SPV 会被永久命中复用（曾导致长时间
        /// 静默运行陈旧阴影代码）。这里经与编译期同源的 ShaderLibrary 包访问递归遍历，
        /// 让「闭包内任何一个文件的任何一个字节变化」都必然换键。
        void AccumulateGLSLIncludeClosure(
            hgl::hash::FNV1aHasher64 &hasher,
            const char *text, const size_t length, const int depth)
        {
            if (!text || length == 0 || depth > 24)
                return;

            size_t line_begin = 0;

            while (line_begin < length)
            {
                size_t line_end = line_begin;
                while (line_end < length && text[line_end] != '\n')
                    ++line_end;

                size_t cursor = line_begin;
                while (cursor < line_end
                    && (text[cursor] == ' ' || text[cursor] == '\t'))
                    ++cursor;

                if (line_end - cursor > 9
                 && shader::detail::CompareBytes(text + cursor, 8, "#include", 8) == 0)
                {
                    cursor += 8;

                    while (cursor < line_end
                        && (text[cursor] == ' ' || text[cursor] == '\t'))
                        ++cursor;

                    if (cursor < line_end && (text[cursor] == '"' || text[cursor] == '<'))
                    {
                        const char closing = text[cursor] == '"' ? '"' : '>';
                        const size_t name_begin = ++cursor;
                        while (cursor < line_end && text[cursor] != closing)
                            ++cursor;

                        const char *const include_data = text + name_begin;
                        const int include_length =
                            static_cast<int>(cursor - name_begin);
                        HashShaderLibraryText(
                            hasher,
                            include_data,
                            static_cast<size_t>(include_length));

                        shader::ShaderIncludePath include_path;
                        shader::ShaderSource module_text;
                        if (!include_path.Assign(include_data, include_length)
                         || !scene::assets::ReadShaderLibraryModuleText(include_path, module_text))
                        {
                            HashShaderLibraryText(
                                hasher, "<module-missing>", 16);
                        }
                        else
                        {
                            const size_t module_len =
                                static_cast<size_t>(module_text.Length());

                            HashShaderLibraryText(
                                hasher,
                                module_text.Data(),
                                module_len);
                            AccumulateGLSLIncludeClosure(
                                hasher,
                                module_text.Data(),
                                module_len, depth + 1);
                        }
                    }
                }

                line_begin = line_end + 1;
            }
        }

        /// 一份最终文档的 ShaderLibrary 依赖闭包哈希（同一文档只算一次）
        uint64 ComputeShaderLibraryDependencyHash(const char *document, const size_t length)
        {
            if (!document || length == 0)
                return 0;

            const OSString root = GetShaderIncludeRoot();
            hgl::hash::FNV1aHasher64 key_hasher;
            key_hasher << HashFinalShaderSource(document, length);
            key_hasher.AppendBytes(root.c_str(), root.Length() * sizeof(os_char));
            const uint64 document_hash = key_hasher;

            {
                hgl::MutexLock lock(&s_dependency_hash_mutex);

                uint64 cached_hash = 0;
                if (s_dependency_hash_cache.TryGetValueByKey(document_hash, cached_hash))
                    return cached_hash;

                if (s_dependency_hash_cache.GetCount() >= s_dependency_hash_cache_capacity)
                    s_dependency_hash_cache.Clear();
            }

            hgl::hash::FNV1aHasher64 hasher;
            const char policy[] = "ShaderLibraryRootOnly.v1";
            hasher.AppendBytes(policy, sizeof(policy) - 1);
            AccumulateGLSLIncludeClosure(hasher, document, length, 0);
            const uint64 dependency_hash = hasher;

            {
                hgl::MutexLock lock(&s_dependency_hash_mutex);
                s_dependency_hash_cache.Add(document_hash, dependency_hash);
            }

            return dependency_hash;
        }

        /// 校验并归一化输出附件契约。
        bool BuildFragmentOutputContract(
            const ResolvedMaterial &definition,
            MaterialProgramAssemblyPlan &plan)
        {
            if (!BuildOutputContract(plan.purpose, plan.output_contract))
            {
                s_last_material_program_assembly_error =
                    "BuildOutputContract failed";
                MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Material output contract build failed: name={}",
                    definition.domain_name.c_str());
                return false;
            }

            return true;
        }

        // ═══════════════════════════════════════════════════════════════════
        // definition 预处理（Phase 0）
        //
        // 法线来源的归一化只在这里做一次：预处理结果参与 vertex ABI / resource
        // manifest / 最终发射，多处各自归一化必然分叉。
        // ═══════════════════════════════════════════════════════════════════
        // 法线需求的判据在 mtl 层单一口径（`MaterialRecipe.h::MaterialWantsNormalLighting` /
        // `MaterialRequiresVertexNormal` / `MaterialToleratesFaceNormalFallback`）—— 同一个
        // 判据还要被 ECS 渲染层用来判定几何顶点格式错配并回退错误棋盘格，两处口径必须同源。

        /// 归一化「法线从哪来」，由用途与覆盖契约共享策略决定是否需要法线：
        ///   · 需要法线且顶点格式有 Normal ⇒ 走顶点法线（补齐 Normal 需求 + `HGL_MATERIAL_HAS_VERTEX_NORMAL`）；
        ///   · 需要法线且顶点格式没有 Normal ⇒ 面法线降级（剥 N/T/B 需求 + `HGL_MATERIAL_FACE_NORMAL_FALLBACK`）；
        ///   · 当前用途与覆盖都不消费法线 ⇒ 不添加需求/宏，由后续 varying 裁剪清除无关输出。
        bool PrepareResolvedDefinition(
            const ResolvedMaterial &definition,
            const MaterialBuildRequest &request,
            const ShaderProgramPurpose purpose,
            const MaterialCoverageContract &coverage,
            ResolvedMaterial &out_resolved_definition)
        {
            out_resolved_definition = definition;

            const detail::MaterialNormalBuildPolicy normal_policy =
                detail::ResolveMaterialNormalBuildPolicy(
                    definition, request, purpose, coverage);

            if (!normal_policy.needs_normal
             || !request.vertex_input.has_format)
                return !out_resolved_definition.vertex_semantic_requirements.IsEmpty();

            if (normal_policy.vertex_normal_present)
            {
                out_resolved_definition.vertex_varying.emit_world_normal = true;
                if (!HasVertexSemanticRequirement(
                        out_resolved_definition, ::hgl::render::VertexSemantic::Normal))
                {
                    out_resolved_definition.vertex_semantic_requirements.Add(
                        MakeMaterialVertexSemanticRequirement(
                            ::hgl::render::VertexSemantic::Normal));
                }
                out_resolved_definition.compile_defines.push_back(
                    "HGL_MATERIAL_HAS_VERTEX_NORMAL");

                return !out_resolved_definition.vertex_semantic_requirements.IsEmpty();
            }

            // ── 面法线降级（顶点缺法线，但当前用途/覆盖需要法线）────────────────
            //
            // 顶点格式没有 Normal 语义时，绝不能保留 Normal/Tangent/Bitangent 需求：
            // `stream_ntb*.glsl` 会按 ABI 从顶点 SSBO 的 Normal 槽取数，而那条通道根本没上传
            // ⇒ 读到的是别的顶点数据/垃圾值（画面表现为随机明暗，比没光更坏）。
            // 因此三者一并剥掉，法线改由**片段着色器用屏幕空间导数求三角形面法线**
            //（`HGL_MATERIAL_FACE_NORMAL_FALLBACK`，在对应 Domain 的片元 master 中由 options 控制）。
            //
            // 语义定稿（2026-10-24 用户两次拍板，后者覆盖前者）：
            //   · 缺顶点法线**必须看得见** —— 面法线平面着色看起来「像正常的低模」，
            //     问题会被这层伪装掩掉 ⇒ ECS 渲染层把「材质要顶点法线、几何没有」判为
            //     `MissingVertexNormal` 几何错配，**整条配方换成错误棋盘格（黄）**，本函数
            //     根本不会被调用到（见 `RenderCollectSystem::BuildResolvedRecipe`）；
            //   · 这里的降级因此只剩两类合法/兜底场景：
            //       ① `normal_mode = OptionalFaceFallback` 的材质（棋盘格自身）——
            //          面法线就是它声明的行为，静默降级；
            //       ② ECS 层没拿到几何顶点格式（如离线/测试路径）—— 兜底，不剔除图元。
            RemoveVertexSemanticRequirement(
                out_resolved_definition, ::hgl::render::VertexSemantic::Normal);
            RemoveVertexSemanticRequirement(
                out_resolved_definition, ::hgl::render::VertexSemantic::Tangent);
            RemoveVertexSemanticRequirement(
                out_resolved_definition, ::hgl::render::VertexSemantic::Bitangent);

            // 面法线要用世界位置对屏幕导数求叉积 ⇒ 必须输出世界位置。
            out_resolved_definition.vertex_varying.emit_world_pos = true;
            out_resolved_definition.vertex_varying.emit_world_normal = false;
            out_resolved_definition.compile_defines.push_back(
                "HGL_MATERIAL_FACE_NORMAL_FALLBACK");

            // 容忍者（棋盘格）静默；必须顶点法线却走到这里 = ECS 层漏判 ⇒ 出声。
            if (normal_policy.requires_vertex_normal)
            {
                MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] 材质 {} 必须要顶点法线（normal_mode={}，ntb_module={}），但几何顶点格式缺少 Normal 语义 => 兜底降级为三角形面法线光照（cross(dFdx,dFdy)）。这是**几何顶点格式错配**，正常应已由 ECS 渲染层回退为错误棋盘格",
                    definition.domain_name.c_str(),
                    GetMaterialVertexNormalModeName(definition.vertex_normal_mode),
                    definition.ntb_module_name ? definition.ntb_module_name : "");
            }

            return !out_resolved_definition.vertex_semantic_requirements.IsEmpty();
        }

        // link 期才确定的三个派生维度。它们不再各自平铺成 program key 的字段：
        // resource/vertex-input/compiler 都折进 stage 键，输出契约折进 link 契约。
        struct ProgramLinkHashes
        {
            uint64 resource_contract_hash = 0;
            uint64 vertex_input_hash = 0;
            uint64 compiler_hash = 0;
        };

        ProgramLinkHashes ComputeProgramLinkHashes(
            const contract::PhysicalDeviceProfileLite *profile,
            const MaterialBuildRequest &request,
            const MaterialProgramAssemblyPlan &plan)
        {
            ProgramLinkHashes hashes;
            // 资源布局身份 = manifest 内容哈希（2026-10-11 S1：描述符契约层删除）。
            // 等价式保留：原「契约哈希(空契约, manifest_hash)」= FNV1a(manifest_hash, FNV1a(uint32(0)))
            // —— 空契约的条目哈希是常量 ⇒ 逐位同值，stage key 的 compile_inputs_hash 不变、
            // 不触发 SPV 与管线缓存整体失效。
            hashes.resource_contract_hash = ComputeResourceLayoutHash(
                plan.depth_purpose, plan.manifest.stable_hash);
            hashes.vertex_input_hash = request.vertex_input.GetVertexInputHash();
            hashes.compiler_hash = contract::GetShaderCompilerProfileHash(profile);
            return hashes;
        }

        // ═══════════════════════════════════════════════════════════════════
        // 文本之外的注入内容
        //
        // `compile_defines` 与 `sampler_names` 不是 Phase 4 文档的一部分：它们在
        // 收尾阶段（`BuildMaterialStageDocument`）才作为 Define 块插进最终 GLSL，
        // 因此只哈希文档文本**看不见**它们。两份仅在这两个列表上不同的材质会算出
        // 同一个 stage key，然后复用对方编译出的 SPV —— 静默、且看起来完全正常。
        //
        // sampler 名必须连带解析后的索引一起折：宏体是 `#define XSampler 7u`，
        // 换一行 contract/sampler.toml 就整体错位。
        // ═══════════════════════════════════════════════════════════════════
        uint64 ComputeInjectedSourceHash(const ResolvedMaterial &definition)
        {
            hgl::hash::FNV1aHasher64 hasher;

            hasher << static_cast<uint64>(definition.compile_defines.size());
            for (const auto &name : definition.compile_defines)
            {
                if (name.empty())
                    continue;
                const uint32 name_length = static_cast<uint32>(name.size());
                hasher << name_length;
                if (name_length > 0)
                    hasher.AppendBytes(name.data(), name_length);
            }

            hasher << static_cast<uint64>(definition.sampler_names.size());
            for (const auto &name : definition.sampler_names)
            {
                if (name.empty())
                    continue;
                const uint32 name_length = static_cast<uint32>(name.size());
                hasher << name_length;
                if (name_length > 0)
                    hasher.AppendBytes(name.data(), name_length);
                hasher << static_cast<uint64>(
                              SamplerPresetLibrary::Instance().GetIndex(
                                  name.c_str()));
            }

            return hasher;
        }

        // ═══════════════════════════════════════════════════════════════════
        // program link 装配 —— 唯一的键派生路径
        //
        // 键**只**从 Phase 4 发射出的文档文本 + 它的完整编译输入派生：
        // definition_hash 吃整份文本的摘要，compile_inputs_hash 吃文本之外的
        // `#include` 闭包、注入项与 options 文本，因此「发射出的任何字节」或
        // 「喂给编译器的任何输入」发生变化都必然改变键 —— 不需要再维护一份手写的
        // 「哪些文件算数」清单去跟发射器同步。
        //
        // 这里刻意不做「声明输入 ≈ 发射结果」的对齐假设：早期版本额外算一份
        // 预发射声明键并逐位比对两者，实际结果是同一份信息维护两遍、且两遍都
        // 会漂。文本是唯一事实。
        //
        // 代价是键必须等 Phase 4 发射完才能算；用不起早退的地方由上层用变体键
        //（`mtl::ComputeMaterialProgramManifestKey`，纯内存）做一级缓存补偿。
        // ═══════════════════════════════════════════════════════════════════
        bool AssembleProgramLinkFromSource(
            const contract::PhysicalDeviceProfileLite *profile,
            const ResolvedMaterial &definition,
            const MaterialBuildRequest &request,
            const FixedStageInputs &fixed,
            MaterialProgramAssemblyPlan &plan)
        {
            const ProgramLinkHashes hashes =
                ComputeProgramLinkHashes(profile, request, plan);
            const uint64 resource_contract_hash = hashes.resource_contract_hash;
            const uint64 vertex_input_hash = hashes.vertex_input_hash;
            const uint64 compiler_hash = hashes.compiler_hash;
            const uint64 injected_source_hash =
                ComputeInjectedSourceHash(definition);

            if (fixed.task_source && fixed.task_source[0])
            {
                const AnsiString task_text(fixed.task_source);
                const size_t task_size = static_cast<size_t>(task_text.Length());
                const uint64 task_definition_hash =
                    HashFinalShaderSource(task_text.c_str(), task_size);
                hgl::hash::FNV1aHasher64 task_inputs_hasher;
                task_inputs_hasher << injected_source_hash
                    << ComputeShaderLibraryDependencyHash(task_text.c_str(), task_size)
                    << plan.mesh_options_digest
                    << plan.interstage_varying_options_digest
                    << resource_contract_hash;
                plan.program_link.task_stage = BuildShaderStageKey(
                    ::hgl::render::ShaderStage::Task, task_definition_hash, task_inputs_hasher,
                    task_definition_hash, compiler_hash);
                plan.program_link.has_task_stage = true;
            }

            const uint64 mesh_definition_hash =
                HashFinalShaderSource(
                    plan.ms.Data(), static_cast<size_t>(plan.ms.Length()));

            // 文本之外的输入：注入项 + `#include` 闭包 + 网格 options 文本 +
            // 阶段间 varying 开关 + 资源布局契约。这五样任何一样变了，同一份
            // 工具文本就编出不同的 SPV。
            hgl::hash::FNV1aHasher64 mesh_compile_inputs_hasher;
            mesh_compile_inputs_hasher
                << injected_source_hash
                << ComputeShaderLibraryDependencyHash(
                       plan.ms.Data(), static_cast<size_t>(plan.ms.Length()))
                << plan.mesh_options_digest
                << plan.interstage_varying_options_digest
                << resource_contract_hash;
            const uint64 mesh_compile_inputs_hash = mesh_compile_inputs_hasher;

            // 顶点输入格式是 program_link 的独立维度，但与 mesh stage 的
            // varying 输出声明强耦合，仍然折进 interface_hash。
            hgl::hash::FNV1aHasher64 mesh_interface_hasher;
            mesh_interface_hasher << mesh_definition_hash << vertex_input_hash;
            const uint64 mesh_interface_hash = mesh_interface_hasher;

            plan.program_link.mesh_stage = BuildShaderStageKey(
                ::hgl::render::ShaderStage::Mesh,
                mesh_definition_hash,
                mesh_compile_inputs_hash,
                mesh_interface_hash,
                compiler_hash);

            const uint64 fragment_definition_hash =
                HashFinalShaderSource(
                    plan.fs.Data(), static_cast<size_t>(plan.fs.Length()));

            // 片元的编译输入额外吃掉 manifest、模板哈希、注入项与片段 options：
            // 模块集合相同的两份文档，只要资源绑定、模板骨架、注入宏或 options
            // 不同，也必须是不同的 stage。
            //
            // `interstage_varying_options_digest` 同样必须在这里：片段主着色器
            // `#include "module/stage/interstage_varying.glsl"`，它按 `HGL_VARYING_*`
            // 声明输入 —— 那是**阶段间接口**，不是片段 options 的子集。漏掉它，
            // 同 domain + 同 fragment options + 不同 varying 集合会撞键，第二个
            // 材质直接复用第一个的 SPV（接口与 pipeline 不匹配）。
            hgl::hash::FNV1aHasher64 fragment_compile_inputs_hasher;
            fragment_compile_inputs_hasher
                << plan.manifest.stable_hash
                << plan.resolved_template_hash
                << injected_source_hash
                << ComputeShaderLibraryDependencyHash(
                       plan.fs.Data(), static_cast<size_t>(plan.fs.Length()))
                << fixed.fragment_options_digest
                << plan.interstage_varying_options_digest
                << resource_contract_hash;
            const uint64 fragment_compile_inputs_hash =
                fragment_compile_inputs_hasher;

            // 接口维度：片元输入 varying + 输出附件 + alpha 写输出。它不吃源
            // 文本，只吃契约形状——把「接口变了」与「实现变了」在键里分开，
            // 排查失效原因时能一眼看出是哪一类。
            //
            // 领域固定主着色器路径没有 ComposeInput（片段不发射），接口形状由
            // 调用方按「领域 + purpose + 覆盖判定」给出，因此这里必须是硬输入：
            // 兜底成 0 会让所有覆盖形态在键里塌成同一个片段 stage。
            if (fixed.fragment_interface_hash == 0)
            {
                s_last_material_program_assembly_error =
                    "fixed fragment interface hash is required when the fragment stage is physically fixed";
                MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Generic material build has no fixed fragment interface hash: name={}",
                    definition.domain_name.c_str());
                return false;
            }

            const uint64 fragment_interface_hash =
                fixed.fragment_interface_hash;

            plan.program_link.fragment_stage = BuildShaderStageKey(
                ::hgl::render::ShaderStage::Fragment,
                fragment_definition_hash,
                fragment_compile_inputs_hash,
                fragment_interface_hash,
                compiler_hash);

            // link 层唯一装不下的维度：资源布局身份 + 输出契约（attachment /
            // render target 形状）。资源布局已各自进两个 stage 的 compile_inputs_hash，
            // 但它同样定义「这两个 stage 能不能连在一起」，故在 link 上也记一份；
            // 输出契约只有 link 期才知道，只能在这里汇总。
            hgl::hash::FNV1aHasher64 link_contract_hasher;
            link_contract_hasher
                << resource_contract_hash
                << GetOutputContractHash(plan.output_contract);
            plan.program_link.link_contract_hash = link_contract_hasher;
            return true;
        }

        // ═══════════════════════════════════════════════════════════════════
        // Phase 5 — compiler input / link spec
        // (originally MaterialResolver.cpp:533-596)
        // ═══════════════════════════════════════════════════════════════════
        bool FinalizeProgramLink(
            const contract::PhysicalDeviceProfileLite *profile,
            const ResolvedMaterial &definition,
            const MaterialBuildRequest &request,
            const FixedStageInputs &fixed,
            MaterialProgramAssemblyPlan &plan,
            StageSPVCompilerInput &out_compiler_input,
            StageSPVCompileConfig &out_config)
        {
            if (plan.ms.ContainsNul() || plan.fs.ContainsNul())
            {
                s_last_material_program_assembly_error =
                    "shader source contains embedded NUL; raw compiler boundary requires ABI-safe text";
                return false;
            }

            out_compiler_input = StageSPVCompilerInput{
                definition.domain_name.c_str(),
                request.primitive_type
            };
            StageSPVCompileConfig &config = out_config;
            config.primitive_type = request.primitive_type;
            config.shader_stage_flag_bits =
                uint32(::hgl::render::ShaderStage::MeshFragment);
            if (fixed.task_source && fixed.task_source[0])
                config.shader_stage_flag_bits |= uint32(::hgl::render::ShaderStage::Task);
            plan.contract_definition = definition;
            plan.contract_definition.vertex_varying =
                plan.effective_vertex_varying;
            config.material_definition = &plan.contract_definition;
            config.resource_manifest = plan.manifest.IsValid() ? &plan.manifest : nullptr;
            config.artifact_store = request.shader_artifact_store;

#ifdef _DEBUG
            DumpStageGLSL("mesh", plan.ms.ToAnsiString());
            DumpStageGLSL("fs", plan.fs.ToAnsiString());
#endif

            // ── stage key：从最终发射文本派生（唯一路径）──
            if (!AssembleProgramLinkFromSource(profile, definition, request, fixed, plan))
            {
                if (s_last_material_program_assembly_error.IsEmpty())
                    s_last_material_program_assembly_error =
                        "AssembleProgramLinkFromSource failed";
                MLogErrorF(MtlShaderBuild,"[AssembleMaterialProgram] AssembleProgramLinkFromSource failed");
                return false;
            }

            config.program_link = &plan.program_link;
            config.material_private_data = definition.material_private_data;
            config.defer_finalize = request.defer_finalize;
            config.fixed_fragment_source = fixed.fragment_source;
            config.fixed_task_source = fixed.task_source;
            config.fixed_mesh_source = plan.mesh_source_was_fixed
                ? plan.ms.c_str() : nullptr;
            return true;
        }
    }

    const AnsiString &GetLastMaterialProgramAssemblyError()
    {
        return s_last_material_program_assembly_error;
    }

    void ClearShaderLibraryDependencyHashCache()
    {
        hgl::MutexLock lock(&s_dependency_hash_mutex);
        s_dependency_hash_cache.Clear();
    }

    // ═══════════════════════════════════════════════════════════════════════
    // AssembleMaterialProgram — orchestration
    // (originally MaterialResolver.cpp:218-603)
    // ═══════════════════════════════════════════════════════════════════════
    ShaderBuildContext *AssembleMaterialProgram(
        const contract::PhysicalDeviceProfileLite *profile,
        const MaterialBuildRequest &request,
        const ResolvedMaterial &definition,
        MaterialProgramBuildCapture *build_capture,
        const FixedStageInputs &fixed)
    {
        s_last_material_program_assembly_error.Clear();

        // 覆盖契约必须从原始定义推导；法线归一化会改写 varying/默认需求。
        MaterialCoverageContract coverage{};
        if (!BuildMaterialCoverageContract(
                definition,
                request.recipe,
                request.render_template_request,
                request.shader_program_purpose,
                coverage))
        {
            s_last_material_program_assembly_error = "material coverage contract failed";
            MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Material coverage contract failed: name={}",
                      definition.domain_name.c_str());
            return nullptr;
        }

        ResolvedMaterial resolved_definition;
        if (!PrepareResolvedDefinition(
                definition, request, request.shader_program_purpose,
                coverage, resolved_definition))
        {
            s_last_material_program_assembly_error = "semantic_contract invalid";
            MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Generic material contract invalid: name={} semantic_requirements={}",
                      definition.domain_name.c_str(),
                      resolved_definition.vertex_semantic_requirements.GetCount());
            return nullptr;
        }

        MaterialProgramAssemblyPlan plan{};

        // Mesh shader 材质：mesh 是唯一顶点路径（不做触发标志/分支；
        // Lines 走 LineQuad，其余走 VertexPassthrough）
        plan.primitive_type = request.primitive_type;

        if (!ResolvePurposeAndCoverage(resolved_definition, request, coverage, plan))
        {
            if (s_last_material_program_assembly_error.IsEmpty())
                s_last_material_program_assembly_error = "ResolvePurposeAndCoverage failed";
            MLogErrorF(MtlShaderBuild,"[AssembleMaterialProgram] ResolvePurposeAndCoverage failed");
            return nullptr;
        }

        if (!ResolveVertexABI(resolved_definition, request, plan))
        {
            if (s_last_material_program_assembly_error.IsEmpty())
                s_last_material_program_assembly_error = "ResolveVertexABI failed";
            MLogErrorF(MtlShaderBuild,"[AssembleMaterialProgram] ResolveVertexABI failed");
            return nullptr;
        }

        if (!ResolveMeshStageMode(profile, resolved_definition, plan))
        {
            if (s_last_material_program_assembly_error.IsEmpty())
                s_last_material_program_assembly_error = "ResolveMeshStageMode failed";
            MLogErrorF(MtlShaderBuild,"[AssembleMaterialProgram] ResolveMeshStageMode failed");
            return nullptr;
        }

        if (!BuildResourceContract(resolved_definition, plan))
        {
            if (s_last_material_program_assembly_error.IsEmpty())
                s_last_material_program_assembly_error = "BuildResourceContract failed";
            MLogErrorF(MtlShaderBuild,"[AssembleMaterialProgram] BuildResourceContract failed");
            return nullptr;
        }

        // 片段发射输入已随 FragmentTemplateComposer 一并删除：片段阶段由领域
        // 主着色器物理固定，构建请求直接带来最终文本。
        if (!BuildFragmentOutputContract(resolved_definition, plan))
        {
            if (s_last_material_program_assembly_error.IsEmpty())
                s_last_material_program_assembly_error = "BuildFragmentOutputContract failed";
            MLogErrorF(MtlShaderBuild,"[AssembleMaterialProgram] BuildFragmentOutputContract failed");
            return nullptr;
        }

        if (!GenerateStageSources(
                resolved_definition, request, fixed, build_capture, plan))
        {
            if (s_last_material_program_assembly_error.IsEmpty())
                s_last_material_program_assembly_error = "GenerateStageSources failed";
            MLogErrorF(MtlShaderBuild,"[AssembleMaterialProgram] GenerateStageSources failed");
            return nullptr;
        }
        StageSPVCompilerInput compiler_input{};
        StageSPVCompileConfig config{};
        if (!FinalizeProgramLink(
                profile, resolved_definition, request, fixed, plan,
                                 compiler_input, config))
        {
            if (s_last_material_program_assembly_error.IsEmpty())
                s_last_material_program_assembly_error = "FinalizeProgramLink failed";
            MLogErrorF(MtlShaderBuild,"[AssembleMaterialProgram] FinalizeProgramLink failed");
            return nullptr;
        }

        ShaderBuildContext *result = CompileMaterialStages(
            profile, compiler_input, config);
        if (!result)
        {
            s_last_material_program_assembly_error = "CompileMaterialStages failed";
            MLogErrorF(MtlShaderBuild,"[MaterialProgramAssembler] Generic material compilation failed: name={}",
                      definition.domain_name.c_str());
            return nullptr;
        }

        if (build_capture)
        {
            build_capture->mesh_source_shape_key =
                plan.mesh_source_shape_key;
        }
        return result;
    }
}

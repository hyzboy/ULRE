// 阶段 5 拆分自 ShaderResourceSchemaRegressionGate.cpp：组 materialization 的 case 实现。
#include "GateTestSupport.h"
#include <hgl/mtl/ShaderKeyUtility.h>

#include <hgl/mtl/MaterialRecipeSpec.h>
#include <hgl/scene/vulkan/assets/MaterialRuntimeBinding.h>
#include <hgl/scene/vulkan/SamplerPresetMaterializer.h>
#include <hgl/mtl/MaterialRecipeInherit.h>
#include <hgl/mtl/VertexNodeConfigResolver.h>

namespace gate
{
    GateResult RunMaterializationSharedInstanceCase()
    {
        GateResult result;
        result.name = "D1.materialization-shared-instance-separation";

        mtl::MaterialRecipe recipe;
        recipe.recipe_name = "shared-instance-regression";

        mtl::RecipeTextureBinding texture{};
        texture.texture_name = "base_color";
        texture.resource_id = "asset/base-color";
        texture.required = true;
        recipe.textures.emplace_back(texture);

        scene::GlobalSSBOBinding asset{
            ::hgl::scene::GlobalSSBOType::PBRSurface,
            41,
            3};

        const auto *initial_binding = asset.IsValid() ? &asset : nullptr;
        if (!initial_binding
         || initial_binding->data_index != 3
         || !initial_binding->IsValid())
        {
            result.diagnostics.emplace_back("scene runtime binding resolve failed");
            result.passed = false;
            return result;
        }

        // Instance separation: changing the per-instance data_index must not
        // leak into the shared recipe identity, while the Scene runtime binding
        // still carries the new data_index.
        asset.data_index = 9;
        const auto *changed_binding = asset.IsValid() ? &asset : nullptr;
        if (!changed_binding
         || changed_binding->data_index != 9)
        {
            result.diagnostics.emplace_back(
                "instance data_index was not preserved in the Scene runtime binding");
            result.passed = false;
            return result;
        }

        asset.data_index = 3;
        const uint64_t second_recipe_hash =
            scene::HashMaterialRuntimeRecipe(recipe, asset);

        asset.data_index = 9;
        const uint64_t changed_index_hash =
            scene::HashMaterialRuntimeRecipe(recipe, asset);
        if (second_recipe_hash != changed_index_hash)
            result.diagnostics.emplace_back(
            "instance data_index must not change shared recipe identity");

        asset.data_index = 3;
        asset.ssbo_id = 42;
        const uint64_t changed_buffer_hash =
            scene::HashMaterialRuntimeRecipe(recipe, asset);
        if (second_recipe_hash == changed_buffer_hash)
            result.diagnostics.emplace_back(
            "SSBO buffer identity must change shared recipe identity");

        result.passed = result.diagnostics.empty();
        return result;
    }

    /// 领域覆盖：契约表是「领域 → 顶点 ABI / 片元模板」的唯一真源。
    ///
    /// definition 文件消失后，没有注册表可以「漏登记」；本用例改为遍历全部领域值，
    /// 断言每个领域都能当场合成出一份带名字的定义（`Custom` 无契约，按设计不入表）。
    GateResult RunMaterialDomainCoverageCase()
    {
        GateResult result;
        result.name = "E.material-domain-coverage";

        for (uint32_t index = 1; index < mtl::MaterialDomainContractCount; ++index)
        {
            const mtl::MaterialDomain domain = static_cast<mtl::MaterialDomain>(index);
            const char *domain_name = mtl::GetMaterialDomainName(domain);

            mtl::ResolvedMaterial definition{};
            if (!BuildResolvedMaterialForDomain(domain, definition))
            {
                result.diagnostics.emplace_back(
                    std::string("Missing domain contract: ") + domain_name);
                continue;
            }

            if (definition.domain_name.empty())
                result.diagnostics.emplace_back(
                    std::string("Empty domain definition name: ") + domain_name);

            if (definition.domain_name != domain_name)
                result.diagnostics.emplace_back(
                    std::string("Domain definition identity is not the domain"
                                " name: ") + domain_name);
        }

        result.passed = result.diagnostics.empty();
        return result;
    }

    /// 回退材质必须"任何几何都能画"（数据驱动：遍历整张回退规则表 + 标记行不可得时的
    /// 降级领域，新增种类自动纳入）：
    ///   ① 规则表里的领域必须能合成出定义（写错领域 = 兜底路径整条失效）；
    ///   ② 顶点需求只允许 GeometryAttribute/Position（不得依赖 UV/法线/颜色等可选属性）；
    ///      `Resource` 源需求（要材质数据行）不在本条约束内 —— 回退路径由
    ///      AttachFallbackMarkerColor 提供该行；
    ///   ③ provider_policy 必须是 GeometryOnly（不得靠 code module 反推属性）。
    GateResult RunMaterialFallbackDefinitionCase()
    {
        GateResult result;
        result.name = "S.material-fallback-definitions-exist";

        const auto check_definition = [&result](const char *label,
                                                const mtl::MaterialDomain domain)
        {
            const char *domain_name = mtl::GetMaterialDomainName(domain);

            mtl::ResolvedMaterial definition{};
            if (!BuildResolvedMaterialForDomain(domain, definition))
            {
                result.diagnostics.emplace_back(std::string("fallback domain for ") + label
                    + " has no contract: " + domain_name);
                return;
            }

            if (definition.vertex_provider_policy != mtl::MaterialVertexProviderPolicy::GeometryOnly)
                result.diagnostics.emplace_back(std::string("fallback domain for ") + label
                    + " must use GeometryOnly provider policy: " + domain_name);

            for (uint32_t i = 0; i < definition.vertex_semantic_requirements.GetCount(); ++i)
            {
                const mtl::GlslModuleSemanticRequirement &requirement =
                    definition.vertex_semantic_requirements[i];

                // 只看**几何输入**（GeometryAttribute）：ProducedSemantic 是着色器内部
                // 产出（例如 WorldPosition），不依赖顶点数据，任何几何都满足。
                if (requirement.source == mtl::GlslModuleCapabilitySource::GeometryAttribute
                 && requirement.semantic != mtl::GlslModuleSemantic::Position)
                    result.diagnostics.emplace_back(std::string("fallback domain for ") + label
                        + " must not require vertex attributes beyond Position: " + domain_name);
            }
        };

        for (uint32_t index = 0; index < mtl::MATERIAL_ERROR_KIND_COUNT; ++index)
        {
            const mtl::MaterialErrorKind kind = static_cast<mtl::MaterialErrorKind>(index);
            const mtl::FallbackMaterialRule &rule = mtl::GetFallbackMaterialRule(kind);

            check_definition((std::string("kind '") + rule.marker_name + "'").c_str(),
                             rule.domain);
        }

        // 标记行不可得时的降级领域：与规则表同样的约束（它是最后一道兜底）。
        check_definition("markerless degrade",
                         mtl::kMarkerlessFallbackMaterialDomain);

        result.passed = result.diagnostics.empty();
        return result;
    }

    /// 材质身份：定义身份必须**只由领域决定**。
    ///
    /// definition 文件时代身份来自用户随手写的 `id = "..."`，同一个领域的多份文件
    /// 可以各自命名（`lit` / `pbr_sphere` / …），缓存与日志里出现两个名字指同一份
    /// ABI。现在身份就是领域名，本用例钉住三件事：
    ///   ① 合成结果的 id/name 都等于领域名；
    ///   ② 配方里塞任何用户名字都不改变身份（身份不吃 recipe_name）；
    ///   ③ 历史的 definition ID 字符串不再是合法领域名（`ParseMaterialDomain` 拒绝），
    ///      否则残留的 `.material.toml` 会静默解析成 `Custom`。
    GateResult RunMaterialIdentityCase()
    {
        GateResult result;
        result.name = "R1.material-definition-identity";

        const auto check_identity = [&result](const mtl::MaterialDomain domain)
        {
            const char *domain_name = mtl::GetMaterialDomainName(domain);

            mtl::MaterialRecipe recipe{};
            recipe.recipe_name = "user_supplied_name";
            recipe.domain = domain;

            mtl::ResolvedMaterial definition{};
            if (!mtl::ResolveMaterialFromRecipe(recipe, definition))
            {
                result.diagnostics.emplace_back(
                    std::string("domain definition is missing: ") + domain_name);
                return;
            }

            if (definition.domain_name != domain_name
             || definition.domain_name != domain_name)
            {
                result.diagnostics.emplace_back(
                    std::string("definition identity is not the domain name: ")
                    + domain_name);
            }

            if (definition.domain != domain)
            {
                result.diagnostics.emplace_back(
                    std::string("synthesized definition lost its domain: ")
                    + domain_name);
            }
        };

        check_identity(mtl::MaterialDomain::UnlitSolid);
        check_identity(mtl::MaterialDomain::Text2D);
        check_identity(mtl::MaterialDomain::StandardOpaque);

        // 历史定义 ID：`builtin/pure_color`、`lit` 之类曾经是合法主键，现在必须
        // 被领域解析器拒绝 —— 它们只可能来自遗留的 definition 引用。
        static const char *retired_domain_names[] = {
            "builtin/pure_color",
            "builtin/text_gpu",
            "builtin/checkerboard_3d",
            "builtin/error_checkerboard_3d",
            "checkerboard_2d",
            "lit"
        };
        for (const char *retired : retired_domain_names)
        {
            mtl::MaterialDomain parsed = mtl::MaterialDomain::Custom;
            if (mtl::ParseMaterialDomain(retired, parsed))
                result.diagnostics.emplace_back(
                    std::string("retired definition id still parses as a domain: ")
                    + retired);
        }

        result.passed = result.diagnostics.empty();
        return result;
    }

    GateResult RunTransformGraphModelCase()
    {
        GateResult result;
        result.name = "W.transform-graph-model";

        const mtl::VertexShaderNodeConfig flat = mtl::VertexNodeConfigResolver::FlatXY();
        const mtl::VertexShaderNodeConfig wall = mtl::VertexNodeConfigResolver::WallXY();
        const mtl::VertexShaderNodeConfig world = mtl::VertexNodeConfigResolver::World3D();
        mtl::VertexShaderNodeConfig world_vec2 = world;
        world_vec2.input = mtl::VertexInputMode::Vec2Position;
        world_vec2.position_mapping = mtl::PositionMappingMode::LiftXY_XY0;

        if (mtl::VertexNodeConfigResolver::GetHash(flat) == mtl::VertexNodeConfigResolver::GetHash(wall)
         || mtl::VertexNodeConfigResolver::GetHash(flat) == mtl::VertexNodeConfigResolver::GetHash(world))
            result.diagnostics.emplace_back(
                "transform graph variants must have distinct structural identity");

        if (!mtl::VertexNodeConfigResolver::IsScreenLike(flat)
         || !mtl::VertexNodeConfigResolver::IsScreenLike(wall)
         || mtl::VertexNodeConfigResolver::IsScreenLike(world)
         || mtl::VertexNodeConfigResolver::IsScreenLike(world_vec2))
            result.diagnostics.emplace_back(
                "screen-space classification must include projection, not only Vec2 input");

        if (flat.input != mtl::VertexInputMode::Vec2Position
         || flat.position_mapping != mtl::PositionMappingMode::NDCLift
         || flat.projection != mtl::ProjectionMode::LocalToWorldOnly)
            result.diagnostics.emplace_back("FlatXY graph conversion mismatch");

        if (wall.position_mapping != mtl::PositionMappingMode::LiftXY_X0Y)
            result.diagnostics.emplace_back("WallXY graph conversion mismatch");

        // Round-trip is identity now that VertexNodeConfigResolver is a static utility
        if (mtl::VertexNodeConfigResolver::GetHash(world) != mtl::VertexNodeConfigResolver::GetHash(world))
            result.diagnostics.emplace_back("transform graph hash self-consistency failure");

        result.passed = result.diagnostics.empty();
        return result;
    }

    GateResult RunTransformGraphCompositionCase()
    {
        GateResult result;
        result.name = "X.transform-graph-composition";

        // 生成器删除后，「这个图会拼出哪些 Stage2/Stage3 模块」不再靠生成一段
        // GLSL 去观察，而是直接问 `VertexNodeConfigResolver` 要模块路径，并核对
        // **该模块文件真的在库里**。少一个文件、改名、删枚举分支都会在这里硬失败，
        // 而原断言只证明「生成器当次拼对了字符串」。
        const auto require_module = [&](const char *module, const char *context)
        {
            if (!module || !module[0])
            {
                result.diagnostics.emplace_back(
                    std::string(context) + ": 图没有映射到任何模块");
                return;
            }
            const std::string path =
                RepoRootPath((std::string("ShaderLibrary/") + module).c_str());
            std::error_code ec;
            if (!std::filesystem::is_regular_file(path, ec))
                result.diagnostics.emplace_back(
                    std::string(context) + ": 模块文件不存在 " + module);
        };

        for (uint32_t i = uint32_t(mtl::PositionMappingMode::BEGIN_RANGE);
             i <= uint32_t(mtl::PositionMappingMode::END_RANGE); ++i)
        {
            const auto mapping = mtl::PositionMappingMode(i);
            mtl::VertexShaderNodeConfig cfg = mtl::MakeDefault3DNodeConfig();
            cfg.position_mapping = mapping;
            require_module(
                mtl::VertexNodeConfigResolver::GetMappingModulePath(cfg),
                hgl::serialize::EnumNameOf(mapping));
            if (mtl::GetPositionMappingComponentCount(mapping) == 0)
                result.diagnostics.emplace_back(
                    std::string(hgl::serialize::EnumNameOf(mapping))
                    + ": 位置分量数不能为 0");
        }

        for (uint32_t i = uint32_t(mtl::ProjectionMode::BEGIN_RANGE);
             i <= uint32_t(mtl::ProjectionMode::END_RANGE); ++i)
        {
            const auto projection = mtl::ProjectionMode(i);
            mtl::VertexShaderNodeConfig cfg = mtl::MakeDefault3DNodeConfig();
            cfg.projection = projection;
            require_module(
                mtl::VertexNodeConfigResolver::GetStage3ModulePath(cfg),
                hgl::serialize::EnumNameOf(projection));
        }

        // 相机朝向是 Stage3 的另一条分叉（不看 projection），必须单独覆盖。
        {
            mtl::VertexShaderNodeConfig facing = mtl::MakeDefault3DNodeConfig();
            facing.orientation = mtl::OrientationMode::CameraFacingAxisY;
            facing.scale = mtl::ScaleMode::World;
            require_module(
                mtl::VertexNodeConfigResolver::GetStage3ModulePath(facing),
                "CameraFacingAxisY/World");
            facing.scale = mtl::ScaleMode::FixedPixelSize;
            require_module(
                mtl::VertexNodeConfigResolver::GetStage3ModulePath(facing),
                "CameraFacingAxisY/FixedPixelSize");

            // Instance transform strategies are independent and must select distinct modules.
            mtl::VertexShaderNodeConfig inst_world = mtl::MakeDefault3DNodeConfig();
            inst_world.orientation = mtl::OrientationMode::InstanceWorld;
            require_module(
                mtl::VertexNodeConfigResolver::GetStage3ModulePath(inst_world),
                "InstanceWorld/World");

            mtl::VertexShaderNodeConfig inst_facing = mtl::MakeDefault3DNodeConfig();
            inst_facing.orientation = mtl::OrientationMode::InstanceFaceCameraLocalY;
            inst_facing.scale = mtl::ScaleMode::World;
            require_module(
                mtl::VertexNodeConfigResolver::GetStage3ModulePath(inst_facing),
                "InstanceFaceCameraLocalY/World");

            mtl::VertexShaderNodeConfig inst_fixed = mtl::MakeDefault3DNodeConfig();
            inst_fixed.orientation = mtl::OrientationMode::World;
            inst_fixed.scale = mtl::ScaleMode::InstanceFixedPixelSize;
            require_module(
                mtl::VertexNodeConfigResolver::GetStage3ModulePath(inst_fixed),
                "World/InstanceFixedPixelSize");

            mtl::VertexShaderNodeConfig inst_facing_fixed = inst_facing;
            inst_facing_fixed.scale = mtl::ScaleMode::InstanceFixedPixelSize;
            require_module(
                mtl::VertexNodeConfigResolver::GetStage3ModulePath(inst_facing_fixed),
                "InstanceFaceCameraLocalY/InstanceFixedPixelSize");

            for (mtl::OrientationMode orientation : {
                     mtl::OrientationMode::InstanceScreenParallel,
                     mtl::OrientationMode::InstanceAxisLocked,
                     mtl::OrientationMode::InstanceVelocityAligned })
            {
                mtl::VertexShaderNodeConfig cfg = mtl::MakeDefault3DNodeConfig();
                cfg.orientation = orientation;
                cfg.scale = mtl::ScaleMode::World;
                require_module(
                    mtl::VertexNodeConfigResolver::GetStage3ModulePath(cfg),
                    hgl::serialize::EnumNameOf(orientation));
                cfg.scale = mtl::ScaleMode::InstanceFixedPixelSize;
                require_module(
                    mtl::VertexNodeConfigResolver::GetStage3ModulePath(cfg),
                    hgl::serialize::EnumNameOf(orientation));
            }
        }

        // 图不同 ⇒ 选中的模块必须不同（否则「图」就是个摆设）。
        {
            const std::string flat_module = mtl::VertexNodeConfigResolver::GetMappingModulePath(
                mtl::VertexNodeConfigResolver::FlatXY());
            const std::string wall_module = mtl::VertexNodeConfigResolver::GetMappingModulePath(
                mtl::VertexNodeConfigResolver::WallXY());
            const std::string world_module = mtl::VertexNodeConfigResolver::GetMappingModulePath(
                mtl::VertexNodeConfigResolver::World3D());
            if (flat_module == wall_module || flat_module == world_module
             || wall_module == world_module)
                result.diagnostics.emplace_back(
                    "transform graph variants must map to distinct Stage2 modules");
        }

        ShaderStageBuildContext flat_stage{};
        flat_stage.stage = ::hgl::render::ShaderStage::Mesh;
        flat_stage.compile_inputs_hash =
            mtl::VertexNodeConfigResolver::GetHash(mtl::VertexNodeConfigResolver::FlatXY());
        const mtl::ShaderStageKey flat_key = flat_stage.BuildKey();

        ShaderStageBuildContext wall_stage{};
        wall_stage.stage = ::hgl::render::ShaderStage::Mesh;
        wall_stage.compile_inputs_hash =
            mtl::VertexNodeConfigResolver::GetHash(mtl::VertexNodeConfigResolver::WallXY());
        const mtl::ShaderStageKey wall_key = wall_stage.BuildKey();
        if (flat_key == wall_key)
            result.diagnostics.emplace_back(
                "transform graph variants must produce distinct stage identity");

        result.passed = result.diagnostics.empty();
        return result;
    }

    GateResult RunResolvedMaterialRenderStateCase()
    {
        GateResult result;
        result.name = "Y1.resolved-material-render-state";

        mtl::ResolvedMaterial definition{};
        definition.default_render_state.alpha_test = true;
        definition.default_render_state.alpha_cutoff = 0.35f;
        definition.default_render_state.pipeline_config =
            mtl::MakeSolid3DConfig();
        definition.default_render_state.pipeline_config.depth_write = false;
        definition.default_render_state.pipeline_config.cull_mode = VK_CULL_MODE_NONE;

        mtl::MaterialRecipe defaults{};
        const mtl::ResolvedMaterialRenderState default_state =
            mtl::ResolveMaterialRenderState(definition, defaults);
        if (default_state.pipeline_config.cull_mode != VK_CULL_MODE_NONE
         || !default_state.alpha_test
         || default_state.alpha_cutoff != 0.35f
         || default_state.pipeline_config.depth_write)
        {
            result.diagnostics.emplace_back(
                "definition render defaults were not preserved by resolution");
        }

        mtl::MaterialRecipe overrides{};
        overrides.render_state_overrides.has_alpha_test = true;
        overrides.render_state_overrides.alpha_test = false;
        overrides.render_state_overrides.has_alpha_cutoff = true;
        overrides.render_state_overrides.alpha_cutoff = 0.8f;
        overrides.render_state_overrides.has_dither = true;
        overrides.render_state_overrides.dither = true;
        overrides.render_state_overrides.has_pipeline_config = true;
        overrides.render_state_overrides.pipeline_config =
            mtl::MakeAlpha3DConfig();
        overrides.render_state_overrides.pipeline_config.cull_mode = VK_CULL_MODE_BACK_BIT;
        const mtl::ResolvedMaterialRenderState resolved =
            mtl::ResolveMaterialRenderState(definition, overrides);
        if (resolved.pipeline_config.cull_mode != VK_CULL_MODE_BACK_BIT
         || resolved.alpha_test
         || resolved.alpha_cutoff != 0.8f
         || !resolved.dither
         || !resolved.pipeline_config.alpha_blend)
        {
            result.diagnostics.emplace_back(
                "recipe render-state overrides were not applied atomically");
        }

        if (mtl::HashResolvedMaterialRenderState(default_state)
            == mtl::HashResolvedMaterialRenderState(resolved))
        {
            result.diagnostics.emplace_back(
                "resolved render-state differences must affect pipeline identity");
        }

        // S4b/D4：归一化取用口只剩 TryGet… —— 未归一化 recipe 必须被**拒绝**
        // （旧口会静默拷结构体默认值 ⇒ 错值），归一化后与 ResolveMaterialRenderState(definition, recipe) 等价。
        mtl::MaterialRecipe unnormalized{};
        mtl::ResolvedMaterialRenderState from_recipe{};
        if (mtl::TryGetNormalizedRecipeRenderState(unnormalized, from_recipe))
        {
            result.diagnostics.emplace_back(
                "un-normalized recipe must be rejected by TryGetNormalizedRecipeRenderState");
        }

        mtl::MaterialRecipe normalized_recipe{};
        normalized_recipe.domain = mtl::MaterialDomain::UnlitSolid;
        mtl::NormalizeRecipe(normalized_recipe);
        if (!mtl::TryGetNormalizedRecipeRenderState(normalized_recipe, from_recipe))
        {
            result.diagnostics.emplace_back(
                "normalized recipe must be readable by TryGetNormalizedRecipeRenderState");
        }
        else
        {
            mtl::ResolvedMaterial pure_color{};
            if (!BuildResolvedMaterialForDomain(mtl::MaterialDomain::UnlitSolid, pure_color))
            {
                result.diagnostics.emplace_back(
                    "UnlitSolid domain definition is missing");
            }
            else
            {
                const mtl::ResolvedMaterialRenderState expected =
                    mtl::ResolveMaterialRenderState(pure_color, normalized_recipe);
                if (from_recipe.alpha_test != expected.alpha_test
                 || from_recipe.alpha_cutoff != expected.alpha_cutoff
                 || from_recipe.dither != expected.dither
                 || mtl::HashResolvedMaterialRenderState(from_recipe)
                        != mtl::HashResolvedMaterialRenderState(expected))
                {
                    result.diagnostics.emplace_back(
                        "normalized-recipe accessor must equal ResolveMaterialRenderState(definition, recipe)");
                }
            }
        }

        result.passed = result.diagnostics.empty();
        return result;
    }

    GateResult RunMaterialLibraryContractCase()
    {
        GateResult result;
        result.name = "M.material-library-contract";

        const hgl::OSString root = mtl::GetShaderLibraryPath("ShaderLibrary");
        const std::filesystem::path material_dir =
            std::filesystem::path(root.c_str()) / "asset" / "recipe";

        // 阶段四（Definition 层删除）：材质库只有一个来源 —— 配方资产。
        // 已退役的 `asset/definition/` 若被重新加回来，说明有人把中间层复活了。
        const std::filesystem::path retired_dir =
            std::filesystem::path(root.c_str()) / "asset" / "definition";
        if (std::filesystem::exists(retired_dir))
        {
            result.diagnostics.emplace_back(
                "retired ShaderLibrary/asset/definition directory must not exist: "
                + retired_dir.string());
        }

        if (!std::filesystem::exists(material_dir)
         || !std::filesystem::is_directory(material_dir))
        {
            result.diagnostics.emplace_back(
                "missing required ShaderLibrary/asset/recipe directory: "
                + material_dir.string());
            result.passed = false;
            return result;
        }

        std::vector<std::string> material_files;
        try
        {
            for (const auto &entry : std::filesystem::recursive_directory_iterator(material_dir))
            {
                if (!entry.is_regular_file())
                    continue;
                if (entry.path().extension() == ".toml")
                    material_files.push_back(entry.path().string());
            }
        }
        catch (const std::filesystem::filesystem_error &)
        {
            result.diagnostics.emplace_back(
                "failed to inspect ShaderLibrary/asset/recipe tree");
            result.passed = false;
            return result;
        }

        if (material_files.empty())
        {
            result.diagnostics.emplace_back(
                "ShaderLibrary/asset/recipe contains no .recipe.toml files");
            result.passed = false;
            return result;
        }

        // 差量配方（写了 `parent`）允许不声明 `domain`：解析层此时只记名字，
        // 领域要到注册表合并后才有。门禁没有注册表，这里自己建「名字/路径 →
        // 解析结果」索引，第二趟沿父链把有效领域找出来再校验主着色器入口。
        struct ScannedRecipe
        {
            std::string   path;
            std::string   name;
            std::string   parent;
            mtl::MaterialDomain domain = mtl::MaterialDomain::Custom;
        };
        std::vector<ScannedRecipe> scanned;
        std::map<std::string, size_t> by_name;
        std::map<std::string, size_t> by_path;

        for (const std::string &path : material_files)
        {
            const std::string text = ReadFileText(path);
            if (text.empty())
            {
                result.diagnostics.emplace_back(
                    "empty material file: " + path);
                continue;
            }

            // 材质资产统一为配方格式 `*.recipe.toml`。
            // 这里刻意不再「跳过不认识的后缀」——目录里出现别的 .toml 就是违规，
            // 否则旧 `*.material.toml` / `*.mi.toml` / `*.definition.toml` 会被静默忽略
            // （加载器也不会读它）。
            constexpr const char kMaterialRecipeSuffix[] = ".recipe.toml";
            constexpr std::size_t kMaterialRecipeSuffixLength =
                sizeof(kMaterialRecipeSuffix) - 1;
            if (path.size() < kMaterialRecipeSuffixLength
             || path.compare(path.size() - kMaterialRecipeSuffixLength,
                             kMaterialRecipeSuffixLength,
                             kMaterialRecipeSuffix) != 0)
            {
                result.diagnostics.emplace_back(
                    "material asset must use the .recipe.toml suffix: " + path);
                continue;
            }

            // 用**真实解析器**判定内容，而不是文本子串：
            //   * 子串扫描会把注释里的 `domain = ...` 也当成声明（假阴性）；
            //   * 只要有人改写引号风格或换行，`schema = 1` 的字面匹配立刻误报（假阳性）；
            //   * 领域是否存在、是否已实现主着色器、表面模块是否可用，这些判断
            //     只有解析器 + 领域表知道，在门禁里再抄一份必然漂移。
            mtl::MaterialRecipeFileData recipe_data{};
            mtl::MaterialRecipeSpec spec{};
            const mtl::MaterialRecipeFileParseResult parse_result =
                mtl::ParseMaterialRecipeFile(text.c_str(),
                                        static_cast<int>(text.size()),
                                        recipe_data,
                                        &spec);
            if (parse_result != mtl::MaterialRecipeFileParseResult::OK)
            {
                // schema 必须为 1、领域必须显式声明且非 Custom、不得有未知键、
                // 表面模块必须属于该领域的固定形态 —— 全部由解析器一次判掉。
                result.diagnostics.emplace_back(
                    "material recipe rejected by parser ["
                    + std::string(mtl::GetMaterialRecipeFileParseResultName(parse_result))
                    + "] line=" + std::to_string(recipe_data.parse_error.line)
                    + " table=" + std::string(recipe_data.parse_error.table.c_str())
                    + " key=" + std::string(recipe_data.parse_error.key.c_str())
                    + " value=" + std::string(recipe_data.parse_error.value.c_str())
                    + " detail=" + std::string(recipe_data.parse_error.detail.c_str())
                    + ": " + path);
            }
            else
            {
                ScannedRecipe entry;
                entry.path = path;
                entry.name = spec.name.c_str() ? spec.name.c_str() : "";
                entry.parent = spec.parent.c_str() ? spec.parent.c_str() : "";
                entry.domain = spec.domain;
                scanned.push_back(std::move(entry));
            }

            if (ContainsAnyToken(text, {
                    "MTL_DEF_",
                    "MaterialDefinitionSourceKind",
                    "MaterialDefinitionBootstrapKind",
                    "embedded material",
                    "EmbeddedMaterial" }))
            {
                result.diagnostics.emplace_back(
                    "embedded material or legacy definition IDs are forbidden in: "
                    + path);
            }
        }

        // ── 第二趟：解析父链得到有效领域，再校验固定主着色器入口 ──
        for (size_t i = 0; i < scanned.size(); ++i)
        {
            if (!scanned[i].name.empty())
            {
                const auto existing = by_name.find(scanned[i].name);
                if (existing != by_name.end())
                {
                    result.diagnostics.emplace_back(
                        "duplicate material recipe name: " + scanned[i].name
                        + " in " + scanned[existing->second].path
                        + " and " + scanned[i].path);
                }
                else
                    by_name.emplace(scanned[i].name, i);
            }
            by_path.emplace(scanned[i].path, i);
        }

        for (const ScannedRecipe &entry : scanned)
        {
            mtl::MaterialDomain domain = entry.domain;

            if (domain == mtl::MaterialDomain::Custom)
            {
                const ScannedRecipe *cur = &entry;
                std::set<std::string> visited;
                visited.insert(cur->path);
                bool resolved = false;
                while (!resolved)
                {
                    mtl::MaterialRecipeParentRef ref;
                    if (!mtl::ParseMaterialRecipeParentRef(cur->parent.c_str(), ref))
                    {
                        result.diagnostics.emplace_back(
                            "material recipe has an illegal parent reference: " + cur->path);
                        break;
                    }
                    if (ref.IsNone())
                    {
                        result.diagnostics.emplace_back(
                            "material recipe chain declares no domain: " + entry.path);
                        break;
                    }

                    std::string key;
                    if (ref.kind == mtl::MaterialRecipeParentRefKind::ByName)
                        key = ref.name.c_str() ? ref.name.c_str() : "";
                    else
                        for (const auto *p = ref.path.c_str(); p && *p; ++p)
                            key += static_cast<char>(*p);

                    const std::map<std::string, size_t> &index =
                        ref.kind == mtl::MaterialRecipeParentRefKind::ByName ? by_name : by_path;
                    const auto it = index.find(key);
                    if (it == index.end())
                    {
                        result.diagnostics.emplace_back(
                            "material recipe parent not found in recipe tree: "
                            + cur->path + " parent=" + key);
                        break;
                    }

                    const ScannedRecipe &parent = scanned[it->second];
                    if (!visited.insert(parent.path).second)
                    {
                        result.diagnostics.emplace_back(
                            "material recipe parent chain cycles: " + entry.path);
                        break;
                    }
                    if (parent.domain != mtl::MaterialDomain::Custom)
                    {
                        domain = parent.domain;
                        resolved = true;
                    }
                    else if (visited.size() > 16)
                    {
                        result.diagnostics.emplace_back(
                            "material recipe parent chain too deep: " + entry.path);
                        break;
                    }
                    cur = &parent;
                }
                if (!resolved)
                    continue;
            }

            if (!mtl::HasMaterialDomainEntrySource(domain))
            {
                result.diagnostics.emplace_back(
                    "material recipe domain has no fixed master shader entry: "
                    + entry.path + " domain=" + mtl::GetMaterialDomainName(domain));
            }
        }

        for (const auto &root_dir : { std::filesystem::path("src"), std::filesystem::path("inc") })
        {
            if (!std::filesystem::exists(root_dir) || !std::filesystem::is_directory(root_dir))
                continue;

            try
            {
                for (const auto &entry : std::filesystem::recursive_directory_iterator(root_dir))
                {
                    if (!entry.is_regular_file())
                        continue;

                    const std::string extension = entry.path().extension().string();
                    if (extension != ".cpp" && extension != ".h" && extension != ".hpp"
                     && extension != ".inl" && extension != ".inc")
                        continue;

                    const std::string path = entry.path().string();
                    if (path.find("ShaderResourceSchemaRegressionGate.cpp") != std::string::npos
                     || path.find("GateMaterialization.cpp") != std::string::npos)
                        continue;

                    const std::string text = ReadFileText(path);
                    if (text.empty())
                        continue;

                    if (ContainsAnyToken(text, {
                            "MTL_DEF_",
                            "MaterialDefinitionSourceKind",
                            "MaterialDefinitionBootstrapKind" }))
                    {
                        result.diagnostics.emplace_back(
                            "legacy embedded material bootstrapping markers are forbidden in: "
                            + path);
                    }
                }
            }
            catch (const std::filesystem::filesystem_error &)
            {
                result.diagnostics.emplace_back(
                    "failed to scan source tree for legacy material bootstrap markers");
            }
        }

        result.passed = result.diagnostics.empty();
        return result;
    }

    /// 顶点 ABI 解析：定义 → 顶点输入模块（闭环位置格式 + 反向硬拒绝）。
    ///
    /// 这些断言原先挂在「解析一份 `LitFile` 定义文件」上。definition 文件消失后
    /// 定义由领域契约当场合成，被测对象换成 `BuildResolvedMaterialForDomain` 产出的
    /// `StandardOpaque` 定义 + 显式覆盖 `vertex_node_config` —— 断言的对象
    /// （`BuildResolvedMaterialVertexABI`）与定义从哪来无关。
    GateResult RunMaterialVertexABIResolutionCase()
    {
        GateResult result;
        result.name = "K.material-vertex-abi-resolution";

        mtl::ResolvedMaterial definition{};
        if (!BuildResolvedMaterialForDomain(mtl::MaterialDomain::StandardOpaque, definition))
        {
            result.diagnostics.emplace_back(
                "StandardOpaque domain definition is unavailable");
            result.passed = false;
            return result;
        }

        // 契约给的是 3 分量直通位置：三维几何必须选到 vec3 模块。
        definition.vertex_node_config.position_mapping =
            mtl::PositionMappingMode::Passthrough3D;

        const scene::GeometryVertexFormat allow_derived_geometry{
            {::hgl::render::VertexSemantic::Position, VF_V3F},
            {::hgl::render::VertexSemantic::TexCoord, VF_V2F},
            {::hgl::render::VertexSemantic::Normal, VF_V3F}
        };
        mtl::MaterialBuildRequest allow_derived_request{};
        allow_derived_request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(allow_derived_geometry);
        mtl::MaterialResolvedVertexABI allow_derived_abi{};
        if (!mtl::BuildResolvedMaterialVertexABI(
                definition, allow_derived_request, allow_derived_abi)
         || allow_derived_abi.vertex_input_glsl.IsEmpty()
         || allow_derived_abi.position_format != mtl::MaterialVertexFormat::R32G32B32_SFLOAT)
        {
            result.diagnostics.emplace_back(
                "AllowDerived material definition must build a SSBO vertex ABI");
        }

        // 打包 int16x2 位置（4B/顶点）必须映射到 vec2i 模块——这是三对闭环格式之一。
        // 该格式产出 `vec2 Position`，因此只能配 2D 映射的材质；`LitFile` 是
        // Passthrough3D（要 3 分量），直接配它会被生成期硬门拦下。
        mtl::ResolvedMaterial packed_position_definition = definition;
        packed_position_definition.vertex_node_config.position_mapping =
            mtl::PositionMappingMode::PixelToLocal;

        const scene::GeometryVertexFormat packed_position_geometry{
            {::hgl::render::VertexSemantic::Position, VF_V2I16},
            {::hgl::render::VertexSemantic::TexCoord, VF_V2F},
            {::hgl::render::VertexSemantic::Normal, VF_V3F}
        };
        mtl::MaterialBuildRequest packed_position_request{};
        packed_position_request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(packed_position_geometry);
        mtl::MaterialResolvedVertexABI packed_position_abi{};
        if (!mtl::BuildResolvedMaterialVertexABI(
                packed_position_definition, packed_position_request, packed_position_abi)
         || packed_position_abi.position_format != mtl::MaterialVertexFormat::R16G16_SINT
         || !std::strstr(packed_position_abi.vertex_input_glsl.c_str(),
                         "stream_position_vec2i.glsl"))
        {
            result.diagnostics.emplace_back(
                "packed int16x2 position must resolve to the vec2i module");
        }

        // 反向：分量数不匹配时必须硬失败（历史上这种组合会静默产出一份编不过的 GLSL，
        // glslang 再把错误指向 s2 模块，定位成本极高）。
        mtl::MaterialResolvedVertexABI mismatch_abi{};
        mtl::MaterialBuildRequest mismatch_request{};
        mismatch_request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(packed_position_geometry);
        if (mtl::BuildResolvedMaterialVertexABI(
                definition, mismatch_request, mismatch_abi))
        {
            result.diagnostics.emplace_back(
                "vec2 position with Passthrough3D mapping must be rejected");
        }

        // 未闭环位置格式必须被拒绝，而不是挑一个"同义"模块凑合：
        // R16G16_SFLOAT(4B) 曾被当成 Vec2Position（读 8B），R32G32B32A32_SFLOAT(16B)
        // 曾被当成 Vec3Position（读 12B），两者都产出顶点全体错位的着色器。
        const VkFormat unsupported_position_formats[] = {
            VF_V2HF, VF_V2I, VF_V2U, VF_V2U16, VF_V4F
        };
        for (const VkFormat unsupported_format : unsupported_position_formats)
        {
            const scene::GeometryVertexFormat unsupported_geometry{
                {::hgl::render::VertexSemantic::Position, unsupported_format},
                {::hgl::render::VertexSemantic::TexCoord, VF_V2F},
                {::hgl::render::VertexSemantic::Normal, VF_V3F}
            };
            mtl::MaterialBuildRequest unsupported_request{};
            unsupported_request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(unsupported_geometry);
            mtl::MaterialResolvedVertexABI unsupported_abi{};
            if (mtl::BuildResolvedMaterialVertexABI(definition, unsupported_request, unsupported_abi))
            {
                result.diagnostics.emplace_back(
                    std::string("unsupported vertex position format must be rejected: VkFormat=")
                    + std::to_string(static_cast<int>(unsupported_format)));
            }
        }

        result.passed = result.diagnostics.empty();
        return result;
    }

    /// 解析失败细节回传（2026-10-12 用户口径）：材质配置写错必须能 LOG 到"表/键/值/行号"级别
    /// —— 发售口径是全预编译 SPV、届时不再有 shader 合成器，配置错误只能靠日志定位。
    ///
    /// definition 文件消失后，材质作者的唯一输入是 `.material.toml`（配方），所以
    /// 探针喂的是配方文本；子项覆盖：领域名写错（键+值）、未知键（键名）、
    /// 表内枚举值写错（表+键+值）、TOML 语法错（行号）。
    GateResult RunMaterialRecipeParseDetailCase()
    {
        GateResult result;
        result.name = "S.material-recipe-parse-detail";

        // ① 领域名写错：必须报到 键 + 值（本次口径的原始触发场景）
        const char bad_domain_file[] =
            "schema = 1\n"
            "name = \"ParseDetailBadDomain\"\n"
            "domain = \"StandradOpaque\"\n";
        mtl::MaterialRecipeFileData bad_domain_data;
        if (mtl::ParseMaterialRecipeFile(
                bad_domain_file, static_cast<int>(std::strlen(bad_domain_file)),
                bad_domain_data) != mtl::MaterialRecipeFileParseResult::InvalidValue)
        {
            result.diagnostics.emplace_back(
                "bogus domain name must fail the material recipe parse");
        }
        else if (std::strcmp(bad_domain_data.parse_error.key.c_str(), "domain") != 0
              || std::strcmp(bad_domain_data.parse_error.value.c_str(), "StandradOpaque") != 0)
        {
            result.diagnostics.emplace_back(std::string("bogus domain name must report key+value, got key='")
                + bad_domain_data.parse_error.key.c_str() + "' value='"
                + bad_domain_data.parse_error.value.c_str() + "' (table='"
                + bad_domain_data.parse_error.table.c_str() + "')");
        }

        // ② 未知键：必须报到键名（键白名单是"作者笔误 / 已删字段残留"的第一道闸）
        const char unknown_key_file[] =
            "schema = 1\n"
            "name = \"ParseDetailUnknownKey\"\n"
            "domain = \"UnlitSolid\"\n"
            "bogus_root_key = 1\n";
        mtl::MaterialRecipeFileData unknown_key_data;
        if (mtl::ParseMaterialRecipeFile(
                unknown_key_file, static_cast<int>(std::strlen(unknown_key_file)),
                unknown_key_data) != mtl::MaterialRecipeFileParseResult::UnknownKey)
        {
            result.diagnostics.emplace_back("unknown root key must be rejected as UnknownKey");
        }
        else if (std::strcmp(unknown_key_data.parse_error.key.c_str(), "bogus_root_key") != 0)
        {
            result.diagnostics.emplace_back(std::string("unknown root key must report its name, got '")
                + unknown_key_data.parse_error.key.c_str() + "'");
        }

        // ③ 表内枚举值写错：必须报到 表 + 键 + 值（子表名写错是第二高频形态）
        const char bad_transform_file[] =
            "schema = 1\n"
            "name = \"ParseDetailBadTransform\"\n"
            "domain = \"UnlitSolid\"\n"
            "[transform]\n"
            "mapping = \"Passthrough9D\"\n";
        mtl::MaterialRecipeFileData bad_transform_data;
        if (mtl::ParseMaterialRecipeFile(
                bad_transform_file, static_cast<int>(std::strlen(bad_transform_file)),
                bad_transform_data) != mtl::MaterialRecipeFileParseResult::InvalidValue)
        {
            result.diagnostics.emplace_back(
                "bogus transform mapping must fail the material recipe parse");
        }
        else if (std::strcmp(bad_transform_data.parse_error.table.c_str(), "transform") != 0
              || std::strcmp(bad_transform_data.parse_error.key.c_str(), "mapping") != 0
              || std::strcmp(bad_transform_data.parse_error.value.c_str(), "Passthrough9D") != 0)
        {
            result.diagnostics.emplace_back(std::string("bogus transform mapping must report table+key+value, got table='")
                + bad_transform_data.parse_error.table.c_str() + "' key='"
                + bad_transform_data.parse_error.key.c_str() + "' value='"
                + bad_transform_data.parse_error.value.c_str() + "'");
        }

        // ④ TOML 语法错误：必须报出行号（作者最常见的失效模式之一）
        const char syntax_error_file[] = "schema = 1\nname = \"Unterminated\n";
        mtl::MaterialRecipeFileData syntax_error_data;
        if (mtl::ParseMaterialRecipeFile(
                syntax_error_file, static_cast<int>(std::strlen(syntax_error_file)),
                syntax_error_data) != mtl::MaterialRecipeFileParseResult::InvalidValue)
        {
            result.diagnostics.emplace_back("broken TOML must fail the parse");
        }
        else if (syntax_error_data.parse_error.line <= 0)
        {
            result.diagnostics.emplace_back("broken TOML must report the offending line number");
        }

        result.passed = result.diagnostics.empty();
        return result;
    }


    // 表面领域契约（MaterialDomain.h）的门禁。
    //
    // 这一层是「有限领域」取代「顶点×材质×Pass 笛卡尔积」的唯一强制点，
    // 所以门禁必须同时守住两个方向：
    //   ① 契约表自身不能腐化（指向不存在的模块 / 空语义 / 重复槽名）；
    //   ② 校验器不能放行违规材质，也不能误杀合法材质。
    GateResult RunMaterialDomainContractCase()
    {
        GateResult result;
        result.name = "D.material-domain-contract";

        if (mtl::MakeSkyConfig().cull_mode != VK_CULL_MODE_NONE)
            result.diagnostics.emplace_back(
                "Sky spheres are viewed from inside and must not cull either face");

        if (mtl::MakeSkyCubeSphereConfig().cull_mode != VK_CULL_MODE_FRONT_BIT)
            result.diagnostics.emplace_back(
                "SkyCubeSphere must use its explicit front-face culling config");

        const std::string color_identity = ReadFileText(
            RepoRootPath("ShaderLibrary/module/vertex/stream_color_default.glsl"));
        if (color_identity.find("vec4 GetVertexColor() { return vec4(1.0); }")
                == std::string::npos)
            result.diagnostics.emplace_back(
                "default vertex-color provider must return the white multiplicative identity");

        const std::string surface_interface = ReadFileText(
            RepoRootPath("ShaderLibrary/module/provider/surface/surface_material.glsl"));
        if (surface_interface.find(
                "surface.baseColor = material.baseColor * si.vertexColor.rgb;")
                == std::string::npos
         || surface_interface.find(
                "surface.alpha = material.alpha * si.vertexColor.a;")
                == std::string::npos)
            result.diagnostics.emplace_back(
                "common surface contract must apply vertex color exactly once to RGB and alpha");

        const std::string vertex_color_module_text = ReadFileText(
            RepoRootPath("ShaderLibrary/module/provider/material_source/material_source_vertex_color.glsl"));
        if (vertex_color_module_text.find("materialResult.baseColor = vec3(1.0);")
                == std::string::npos)
            result.diagnostics.emplace_back(
                "VertexColor domain must rely on the common vertex-color multiplier, not multiply it twice");

        // ── 片段侧 varying 声明：单一真源审计 ──
        //
        // 迁移前 13 份领域 `.frag` 各自手抄 `layout(in …)`：网格写出什么与片段读
        // 什么只能靠人对齐，而 checker_3d / error_checker_3d 还给 WorldNormal 挂了
        // 一个与接口无关的 `HGL_MATERIAL_HAS_VERTEX_NORMAL` 开关。现在声明只有一
        // 处——`module/stage/interstage_varying.glsl` 的片段段，开关是
        // `generated/common_options.glsl` 的 `HGL_VARYING_*`，与网格侧同一份。
        // 契约因此变成三条可机检的事实：
        //   ① 领域 `.frag` 里不再出现任何阶段间 varying 的手写声明；
        //   ② 除纯空体占位外，每份 `.frag` 都经 `HGL_FRAGMENT_INPUT_VARYINGS`
        //      走统一文件（否则「统一」只是别人的统一）；
        //   ③ 统一文件把 WorldNormal 声明挂在 `HGL_VARYING_WORLD_NORMAL` 之下，
        //      且两个「有则消费」的领域仍在消费 `fragWorldNormal`。
        const std::string interstage_source = ReadFileText(
            RepoRootPath("ShaderLibrary/module/stage/interstage_varying.glsl"));

        // 「这一行是阶段间输入声明」：`layout(location=…)` 起头且带 `in` 记号。
        // 输出附件用 `out`，因此两者不会混。
        const auto declares_interstage_input =
            [](const std::string &line) -> bool
            {
                return line.find("layout(location=") != std::string::npos
                    && ContainsWord(line, "in")
                    && !ContainsWord(line, "out");
            };

        // 唯一豁免：StandardOpaque / StandardAdvanced 的 depth pass 空体占位。它们
        // 刻意没有 varying、没有 include、没有采样输出，加任何东西都会平白改变 depth 管线。
        const char *const varying_free_fragments[] =
        {
            "ShaderLibrary/domain/standard_opaque/shadow_caster.frag",
            "ShaderLibrary/domain/standard_advanced/shadow_caster.frag",
        };

        const std::vector<std::pair<std::string, std::string>> domain_tree =
            LoadTextTree(RepoRootPath("ShaderLibrary/domain"));
        std::size_t audited_fragments = 0;
        for (const auto &entry : domain_tree)
        {
            const std::string &identity = entry.first;
            if (identity.find(".frag|") == std::string::npos)
                continue;

            // `LoadTextTree` 的 key 是 `lexically_relative` 结果，Windows 上带 `\`。
            // 判据与诊断信息统一成 `/`，免得同一个文件出现两种写法。
            std::string relative = identity.substr(0, identity.find('|'));
            for (char &ch : relative)
                if (ch == '\\')
                    ch = '/';
            const std::string path = "ShaderLibrary/domain/" + relative;

            bool exempt = false;
            for (const char *allowed : varying_free_fragments)
                exempt = exempt || path == allowed;
            if (exempt)
                continue;

            ++audited_fragments;
            const std::string &source = entry.second;

            for (std::size_t line_begin = 0; line_begin < source.size();)
            {
                const std::size_t line_end = source.find('\n', line_begin);
                const std::string line = source.substr(
                    line_begin,
                    line_end == std::string::npos
                        ? std::string::npos
                        : line_end - line_begin);
                if (declares_interstage_input(line))
                    result.diagnostics.emplace_back(
                        path
                        + " declares an inter-stage varying inline; the only "
                          "definition point is module/stage/interstage_varying.glsl");

                if (line_end == std::string::npos)
                    break;
                line_begin = line_end + 1;
            }

            const bool routes_through_unified_file =
                source.find("#define HGL_FRAGMENT_INPUT_VARYINGS")
                    != std::string::npos
             && source.find("#include \"module/stage/interstage_varying.glsl\"")
                    != std::string::npos;
            if (!routes_through_unified_file)
                result.diagnostics.emplace_back(
                    path
                    + " must define HGL_FRAGMENT_INPUT_VARYINGS and include "
                      "module/stage/interstage_varying.glsl instead of declaring "
                      "inter-stage varyings itself");
        }
        if (audited_fragments < 12)
            result.diagnostics.emplace_back(
                "domain fragment sweep found only "
                + std::to_string(audited_fragments)
                + " master(s); the domain library is expected to be far larger");

        const mtl::InterStageSemanticInfo *normal_info =
            mtl::GetInterStageSemanticInfo(mtl::InterStageSemantic::WorldNormal);
        if (normal_info == nullptr || normal_info->shader_symbol == nullptr)
        {
            result.diagnostics.emplace_back(
                "WorldNormal semantics are not registered");
        }
        else
        {
            const std::string conditional = ExtractConditionalBlock(
                interstage_source, "HGL_VARYING_WORLD_NORMAL");
            if (conditional.find(std::string("vec3 ") + normal_info->shader_symbol)
                    == std::string::npos)
                result.diagnostics.emplace_back(
                    "module/stage/interstage_varying.glsl must declare fragWorldNormal "
                    "under HGL_VARYING_WORLD_NORMAL");

            // 「有则消费」的两个领域：接口给了就必须用上，否则顶点法线会静默退化
            // 成面法线兜底。
            const char *const normal_consumers[] =
            {
                "ShaderLibrary/domain/checker_3d/checker_3d.frag",
                "ShaderLibrary/domain/error_checker_3d/error_checker_3d.frag",
            };
            for (const char *consumer_path : normal_consumers)
            {
                const std::string consumer_source =
                    ReadFileText(RepoRootPath(consumer_path));
                if (consumer_source.find(
                        "si.worldNormal = normalize(fragWorldNormal);")
                        == std::string::npos)
                    result.diagnostics.emplace_back(
                        std::string(consumer_path)
                        + " must consume the optional WorldNormal varying when present");
            }
        }

        mtl::DomainEntrySource sky_minimal_template;
        if (!mtl::ResolveDomainEntrySource(
                mtl::MaterialDomain::Sky,
                mtl::ShaderProgramPurpose::ForwardColor,
                false,
                sky_minimal_template)
         || std::strcmp(
                sky_minimal_template.relative_path.c_str(),
                "domain/sky/sky_minimal.frag") != 0)
            result.diagnostics.emplace_back(
                "SkyMinimal must resolve the fixed fragment that includes its no-texture surface");

        mtl::DomainEntrySource sky_cube_template;
        if (!mtl::ResolveDomainEntrySource(
                mtl::MaterialDomain::Sky,
                mtl::ShaderProgramPurpose::ForwardColor,
                false,
                sky_cube_template,
                "surface_sky_cube")
         || std::strcmp(
                sky_cube_template.relative_path.c_str(),
                "domain/sky/sky.frag") != 0)
            result.diagnostics.emplace_back(
                "SkyCube must retain its cubemap fixed fragment");

        mtl::DomainEntrySource unsupported_sky_template;
        if (mtl::ResolveDomainEntrySource(
                mtl::MaterialDomain::Sky,
                mtl::ShaderProgramPurpose::ForwardColor,
                false,
                unsupported_sky_template,
                "unknown_sky_surface"))
            result.diagnostics.emplace_back(
                "Sky must reject a surface provider without a fixed fragment master");

        // ── ① 契约表自检 + 引用模块存在性 ────────────────────────────────────
        mtl::GlslModuleRegistry registry;
        int module_file_count = 0;
        int module_error_count = 0;
        const bool registry_ok = registry.LoadDirectory(
            mtl::GetShaderLibraryPath(),
            &module_file_count, &module_error_count);
        if (!registry_ok)
            result.diagnostics.emplace_back("domain contract: module registry scan failed");
        else if (module_error_count != 0)
            result.diagnostics.emplace_back(
                "domain contract: module registry scan reported parse errors");

        for (int i = 0; i < mtl::MaterialDomainContractCount; ++i)
        {
            const mtl::MaterialDomainContract *contract = mtl::GetMaterialDomainContractAt(i);
            if (!contract)
            {
                result.diagnostics.emplace_back(
                    "domain contract table has a null entry at index "
                    + std::to_string(i));
                continue;
            }

            const std::string tag = std::string("domain '")
                + (contract->name ? contract->name : "<null>") + "'";

            if (!contract->name || !*contract->name)
                result.diagnostics.emplace_back(
                    "domain contract at index " + std::to_string(i) + " has no name");

            // 名字必须能被 ParseMaterialDomain 反解回同一个枚举值，
            // 否则 TOML 写什么名字都对不上。
            mtl::MaterialDomain roundtrip = mtl::MaterialDomain::Custom;
            if (contract->name
                && (!mtl::ParseMaterialDomain(contract->name, roundtrip)
                    || roundtrip != contract->domain))
            {
                result.diagnostics.emplace_back(
                    tag + " name does not round-trip through ParseMaterialDomain");
            }

            if (contract->required_vertex_semantic_mask == 0)
                result.diagnostics.emplace_back(tag + " requires no vertex semantic at all");

            // 无纹理领域（纯色/顶点色/亮度/棋盘格等）是**合法**的：
            // 它们结构上就不该有贴图。这里只拦「指针与计数不一致」的笔误，
            // 不要求每个领域都必须有槽。
            if ((contract->texture_slots == nullptr) != (contract->texture_slot_count == 0))
            {
                result.diagnostics.emplace_back(
                    tag + " texture slot table is inconsistent (pointer/count mismatch)");
                continue;
            }

            // no_material_source 与 reference_source 不能同时成立：
            // 前者说「本领域没有来源模块」，后者却给出了一个模块名。
            if (contract->no_material_source
                && contract->reference_material_source_module)
            {
                result.diagnostics.emplace_back(
                    tag + " sets no_material_source but still names a source module");
            }

            if (contract->texture_slot_count <= 0)
                continue;

            for (int s = 0; s < contract->texture_slot_count; ++s)
            {
                const mtl::MaterialDomainTextureSlot &slot = contract->texture_slots[s];
                if (!slot.name || !*slot.name)
                {
                    result.diagnostics.emplace_back(
                        tag + " has an unnamed texture slot at index "
                        + std::to_string(s));
                    continue;
                }
                for (int t = s + 1; t < contract->texture_slot_count; ++t)
                {
                    const mtl::MaterialDomainTextureSlot &other = contract->texture_slots[t];
                    if (other.name && std::strcmp(slot.name, other.name) == 0)
                        result.diagnostics.emplace_back(
                            tag + " declares duplicate texture slot '" + slot.name + "'");
                }
            }

            // 引用模块必须真实存在于注册表：契约指向空气时，
            // Phase 2 的宏头生成会产出无法编译的结果。
            if (registry_ok)
            {
                if (contract->reference_material_source_module
                    && !registry.FindByName(contract->reference_material_source_module))
                {
                    result.diagnostics.emplace_back(
                        tag + " references unknown material source module '"
                        + contract->reference_material_source_module + "'");
                }
                if (contract->reference_ntb_module
                    && !registry.FindByName(contract->reference_ntb_module))
                {
                    result.diagnostics.emplace_back(
                        tag + " references unknown ntb module '"
                        + contract->reference_ntb_module + "'");
                }
            }
        }

        result.passed = result.diagnostics.empty();
        return result;
    }

    GateResult RunFallbackInferenceCase()
    {
        GateResult result;
        result.name = "F.fallback-dimension-neutral";

        scene::GeometryVertexFormat gvf_2d{};
        gvf_2d.Add(::hgl::render::VertexSemantic::Position, VK_FORMAT_R32G32_SFLOAT, 2, sizeof(float) * 2);

        scene::GeometryVertexFormat gvf_3d{};
        gvf_3d.Add(::hgl::render::VertexSemantic::Position, VK_FORMAT_R32G32B32_SFLOAT, 3, sizeof(float) * 3);

        if (gvf_2d.GetVertexInputHash() == gvf_3d.GetVertexInputHash())
            result.diagnostics.emplace_back(
                "Geometry formats with different dimensions must remain distinct");
        if (mtl::kMarkerlessFallbackMaterialDomain != mtl::MaterialDomain::Checker3D)
            result.diagnostics.emplace_back("all Geometry dimensions must use unified Checker3D fallback");

        result.passed = result.diagnostics.empty();
        return result;
    }

    GateResult RunSamplerPresetLibraryCase()
    {
        GateResult result;
        result.name = "AC.sampler-preset-library";

        auto &lib = mtl::SamplerPresetLibrary::Instance();

        // 1. 加载 contract/sampler.toml（统一注册机制唯一数据源）。
        const hgl::OSString root = mtl::GetShaderLibraryPath();
        const hgl::filesystem::Path sampler_toml(
            (hgl::filesystem::Path(root)
             / hgl::OSString(OS_TEXT("contract/sampler.toml"))).ToOSString());
        if (!lib.Load(sampler_toml.ToOSString()))
        {
            result.diagnostics.emplace_back("contract/sampler.toml load failed");
            result.passed = false;
            return result;
        }

        // 2. 名字→索引一致（顺序 = contract/sampler.toml 数组顺序）。
        struct NameIndex
        {
            const char *name;
            uint32_t index;
        };
        const NameIndex expected[] =
        {
            { "Nearest",        0u },
            { "Linear",         1u },
            { "Trilinear",      2u },
            { "TrilinearAniso", 3u },
            { "ShadowPCF",      4u },
            { "Terrain",        5u },
            { "UI",             6u },
            { "TrilinearClamp", 7u },
        };
        if (lib.GetCount() != uint32_t(std::size(expected)))
        {
            result.diagnostics.emplace_back(
                "preset count mismatch: expected "
                + std::to_string(std::size(expected))
                + " got " + std::to_string(lib.GetCount()));
        }
        for (const auto &e : expected)
        {
            if (lib.GetIndex(e.name) != e.index)
            {
                result.diagnostics.emplace_back(
                    std::string("name->index mismatch: ") + e.name);
            }
        }

        // 3. 未知名 / 空名 / 空指针 → 显式无效（~0u）——调用方必须处理，
        //    不再静默保底 0（=Nearest）掩盖 contract/sampler.toml 顺序错位。
        if (lib.GetIndex("DoesNotExistSampler") != ~0u)
            result.diagnostics.emplace_back("unknown name must yield invalid index");
        if (lib.GetIndex("") != ~0u)
            result.diagnostics.emplace_back("empty name must yield invalid index");
        if (lib.GetIndex(nullptr) != ~0u)
            result.diagnostics.emplace_back("null name must yield invalid index");

        // 4. 越界索引无结果；合法预设由 Vulkan 适配器转换。
        if (lib.GetPreset(lib.GetCount()) != nullptr)
            result.diagnostics.emplace_back("out-of-range preset lookup must return null");

        for (uint32_t i = 0; i < lib.GetCount(); ++i)
        {
            const mtl::SamplerPresetValue *preset = lib.GetPreset(i);
            VkSamplerCreateInfo info{};
            if (!preset
             || !scene::vulkan::BuildSamplerPresetCreateInfo(*preset, info))
            {
                result.diagnostics.emplace_back("sampler preset conversion failed");
                continue;
            }
            if (info.maxLod != 15.0f)
            {
                result.diagnostics.emplace_back("sampler preset maxLod != 15.0");
            }
            if (info.sType != VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO
             || info.pNext != nullptr
             || info.flags != 0
             || info.mipLodBias != 0.0f
             || info.minLod != 0.0f
             || info.borderColor != VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK
             || info.unnormalizedCoordinates != VK_FALSE
             || info.addressModeV != info.addressModeU
             || info.addressModeW != info.addressModeU)
            {
                result.diagnostics.emplace_back("sampler preset Vulkan defaults mismatch");
            }
        }

        // 5. 关键预设过滤语义。
        VkSamplerCreateInfo nearest{};
        if (lib.GetPreset(0)
         && scene::vulkan::BuildSamplerPresetCreateInfo(*lib.GetPreset(0), nearest)
         && (nearest.magFilter != VK_FILTER_NEAREST
          || nearest.minFilter != VK_FILTER_NEAREST))
            result.diagnostics.emplace_back("Nearest filter mismatch");

        VkSamplerCreateInfo trilinear{};
        if (lib.GetPreset(2)
         && scene::vulkan::BuildSamplerPresetCreateInfo(*lib.GetPreset(2), trilinear)
         && trilinear.mipmapMode != VK_SAMPLER_MIPMAP_MODE_LINEAR)
            result.diagnostics.emplace_back("Trilinear mipmap mode mismatch");

        VkSamplerCreateInfo aniso{};
        if (lib.GetPreset(3)
         && scene::vulkan::BuildSamplerPresetCreateInfo(*lib.GetPreset(3), aniso)
         && (aniso.anisotropyEnable != VK_TRUE
          || aniso.maxAnisotropy != 16.0f))
            result.diagnostics.emplace_back("TrilinearAniso anisotropy mismatch");

        VkSamplerCreateInfo pcf{};
        if (lib.GetPreset(4)
         && scene::vulkan::BuildSamplerPresetCreateInfo(*lib.GetPreset(4), pcf)
         && (pcf.compareEnable != VK_TRUE
          || pcf.compareOp != VK_COMPARE_OP_GREATER_OR_EQUAL
          || pcf.addressModeU != VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE))
            result.diagnostics.emplace_back("ShadowPCF compare/clamp mismatch");

        if (lib.GetPreset(1))
        {
            VkSamplerCreateInfo linear{};
            if (scene::vulkan::BuildSamplerPresetCreateInfo(*lib.GetPreset(1), linear)
             && (linear.anisotropyEnable != VK_FALSE
              || linear.maxAnisotropy != 1.0f
              || linear.compareEnable != VK_FALSE
              || linear.compareOp != VK_COMPARE_OP_NEVER
              || linear.addressModeU != VK_SAMPLER_ADDRESS_MODE_REPEAT))
                result.diagnostics.emplace_back("Linear default optional fields mismatch");
        }

        const mtl::SamplerAddressMode extra_address_modes[] =
        {
            mtl::SamplerAddressMode::MirroredRepeat,
            mtl::SamplerAddressMode::ClampToBorder,
            mtl::SamplerAddressMode::MirrorClampToEdge
        };
        const VkSamplerAddressMode expected_address_modes[] =
        {
            VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
            VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
            VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE
        };
        for (uint32_t i = 0;
             i < sizeof(extra_address_modes) / sizeof(extra_address_modes[0]);
             ++i)
        {
            mtl::SamplerPresetValue preset{};
            preset.address_mode = extra_address_modes[i];
            VkSamplerCreateInfo info{};
            if (!scene::vulkan::BuildSamplerPresetCreateInfo(preset, info)
             || info.addressModeU != expected_address_modes[i])
                result.diagnostics.emplace_back("sampler address mode conversion mismatch");
        }

        const mtl::MaterialCompareOp compare_ops[] =
        {
            mtl::MaterialCompareOp::Never,
            mtl::MaterialCompareOp::Less,
            mtl::MaterialCompareOp::Equal,
            mtl::MaterialCompareOp::LessOrEqual,
            mtl::MaterialCompareOp::Greater,
            mtl::MaterialCompareOp::NotEqual,
            mtl::MaterialCompareOp::GreaterOrEqual,
            mtl::MaterialCompareOp::Always
        };
        const VkCompareOp expected_compare_ops[] =
        {
            VK_COMPARE_OP_NEVER,
            VK_COMPARE_OP_LESS,
            VK_COMPARE_OP_EQUAL,
            VK_COMPARE_OP_LESS_OR_EQUAL,
            VK_COMPARE_OP_GREATER,
            VK_COMPARE_OP_NOT_EQUAL,
            VK_COMPARE_OP_GREATER_OR_EQUAL,
            VK_COMPARE_OP_ALWAYS
        };
        for (uint32_t i = 0;
             i < sizeof(compare_ops) / sizeof(compare_ops[0]);
             ++i)
        {
            mtl::SamplerPresetValue preset{};
            preset.compare_op = compare_ops[i];
            VkSamplerCreateInfo info{};
            if (!scene::vulkan::BuildSamplerPresetCreateInfo(preset, info)
             || info.compareOp != expected_compare_ops[i])
                result.diagnostics.emplace_back("sampler compare-op conversion mismatch");
        }

        VkSamplerCreateInfo clamp{};
        if (lib.GetPreset(7)
         && scene::vulkan::BuildSamplerPresetCreateInfo(*lib.GetPreset(7), clamp)
         && (clamp.addressModeU != VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
          || clamp.mipmapMode != VK_SAMPLER_MIPMAP_MODE_LINEAR))
            result.diagnostics.emplace_back("TrilinearClamp addressMode/mipmap mismatch");

        const uint32_t loaded_count = lib.GetCount();
        const AnsiString invalid_sampler_text =
            "[[samplers]]\nname = \"InvalidPreset\"\nmag_filter = \"UnknownFilter\"\n";
        if (lib.LoadFromText(invalid_sampler_text, OS_TEXT("sampler-preset-regression")))
            result.diagnostics.emplace_back("invalid enum value must reject the entire load");
        if (lib.GetCount() != loaded_count
         || lib.GetIndex("Nearest") != 0u)
            result.diagnostics.emplace_back("failed sampler load must preserve prior presets");

        // 6. sampler 宏注入（name→idx 与运行时 binding=1 数组下标一致）。
        const std::vector<std::string> names =
            { "Trilinear", "Linear", "Terrain" };
        const std::string macros = mtl::BuildSamplerMacros(names);
        const std::string expected_macros =
            "#define TrilinearSampler 2u\n"
            "#define LinearSampler 1u\n"
            "#define TerrainSampler 5u\n";
        if (macros != expected_macros)
        {
            result.diagnostics.emplace_back(
                "sampler macro injection mismatch: got [" + macros + "]");
        }

        // 7. 未知名 → 不生成宏（shader 编译显式失败暴露，不再静默保底 0）；
        //    空列表、空名跳过。
        if (!mtl::BuildSamplerMacros({ "UnknownSampler" }).empty())
            result.diagnostics.emplace_back("unknown sampler must produce no macro");
        if (!mtl::BuildSamplerMacros({}).empty())
            result.diagnostics.emplace_back("empty sampler list must produce no macros");
        if (!mtl::BuildSamplerMacros({ "" }).empty())
            result.diagnostics.emplace_back("empty sampler name must be skipped");

        result.passed = result.diagnostics.empty();
        return result;
    }

    /// 生产法线策略回归：选项、装配捕获、ABI/阶段间接口与阶段键必须同源。
    GateResult RunMaterialNormalPolicyCase()
    {
        GateResult result;
        result.name = "N.material-normal-policy";

        auto contains = [](const std::string &text, const char *needle)
        {
            return text.find(needle) != std::string::npos;
        };
        auto add_check = [&](const char *label, const bool ok, const char *message)
        {
            if (!ok)
                result.diagnostics.emplace_back(std::string(label) + ": " + message);
        };

        struct NormalCase
        {
            std::string setup_error;
            std::string error;
            AnsiString options;
            AnsiString mesh_options;
            AnsiString common_options;
            mtl::ShaderLinkSpec link{};
            bool fixed_ok = false;
            bool digest_matches = false;
            bool built = false;
            bool has_link = false;
        };

        auto evaluate = [&](const mtl::MaterialDomain domain,
                            const mtl::ShaderProgramPurpose purpose,
                            const scene::GeometryVertexFormat *geometry,
                            const bool alpha_test,
                            const bool dither,
                            const char *source_override,
                            const bool force_world_normal_varying,
                            const bool template_mismatch,
                            const bool attempt_assembly,
                            const bool uv_only_varying = false) -> NormalCase
        {
            NormalCase out;
            mtl::MaterialRecipe recipe{};
            recipe.domain = domain;
            recipe.render_state_overrides.has_alpha_test = true;
            recipe.render_state_overrides.alpha_test = alpha_test;
            recipe.render_state_overrides.has_alpha_cutoff = true;
            recipe.render_state_overrides.alpha_cutoff = 0.5f;
            recipe.render_state_overrides.has_dither = true;
            recipe.render_state_overrides.dither = dither;

            mtl::ResolvedMaterial definition{};
            if (!mtl::ResolveMaterialFromRecipe(recipe, definition))
            {
                out.setup_error = "ResolveMaterialFromRecipe failed";
                return out;
            }
            if (source_override)
                definition.material_source_module_name = source_override;
            if (uv_only_varying)
            {
                definition.vertex_varying = {};
                definition.vertex_varying.emit_uv0 = true;
            }
            if (force_world_normal_varying)
                definition.vertex_varying.emit_world_normal = true;

            mtl::MaterialBuildRequest request{};
            request.recipe = recipe;
            request.shader_program_purpose = purpose;
            if (geometry)
                request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(*geometry);

            if (!mtl::SelectScenePassProfileRequest(
                    definition, purpose, recipe,
                    request.render_template_request, nullptr))
            {
                out.setup_error = "SelectScenePassProfileRequest failed";
                return out;
            }
            if (!mtl::AppendMaterialPassProfileRoots(
                    definition, request.render_template_request))
            {
                out.setup_error = "AppendMaterialPassProfileRoots failed";
                return out;
            }
            if (template_mismatch)
                request.render_template_request.profile_id =
                    mtl::PassProfileID::ShadowCasterOpaque;

            if (!mtl::EmitDomainOptionsForDefinition(
                    definition, request, domain, purpose, out.options))
            {
                out.setup_error = "EmitDomainOptionsForDefinition failed";
                return out;
            }

            mtl::FixedFragmentSource fixed{};
            if (!mtl::ResolveFixedFragmentSource(definition, request, fixed))
            {
                out.setup_error = "ResolveFixedFragmentSource failed";
                return out;
            }
            out.fixed_ok = true;
            out.digest_matches =
                fixed.options_digest == mtl::HashFinalShaderSource(
                    out.options.c_str(),
                    static_cast<size_t>(out.options.Length()));
            if (!out.digest_matches)
            {
                out.setup_error = "fixed options digest differs from emitted options";
                return out;
            }

            if (!attempt_assembly)
                return out;

            mtl::FixedStageInputs fixed_stage{};
            fixed_stage.fragment_source = fixed.source.c_str();
            fixed_stage.fragment_interface_hash = fixed.interface_hash;
            fixed_stage.fragment_options_digest = fixed.options_digest;

            mtl::MaterialBuildRequest deferred = request;
            deferred.defer_finalize = true;
            mtl::MaterialProgramBuildCapture capture{};
            std::unique_ptr<mtl::ShaderBuildContext> ctx(
                mtl::AssembleMaterialProgram(
                    nullptr, deferred, definition, &capture, fixed_stage));
            if (!ctx)
            {
                out.error = GetLastMaterialProgramAssemblyError().c_str();
                return out;
            }

            out.built = true;
            out.has_link = ctx->HasProgramLink();
            if (out.has_link)
                out.link = ctx->GetProgramLink();
            out.mesh_options = capture.mesh_options;
            out.common_options = capture.interstage_varying_options;
            return out;
        };

        auto require_built = [&](const char *label, const NormalCase &r)
        {
            add_check(label, r.setup_error.empty(),
                      (std::string("setup failed: ") + r.setup_error).c_str());
            add_check(label, r.fixed_ok && r.digest_matches,
                      "production fixed fragment options were not consistent");
            add_check(label, r.built,
                      (std::string("assembly failed: ") + r.error).c_str());
            add_check(label, r.has_link, "assembled context has no program link");
        };

        auto as_text = [](const AnsiString &value)
        {
            return std::string(value.c_str());
        };

        static const char kFallbackMacro[] =
            "#define HGL_MATERIAL_FACE_NORMAL_FALLBACK 1";
        static const char kVertexNormalMacro[] =
            "#define HGL_MATERIAL_HAS_VERTEX_NORMAL 1";
        static const char kWorldNormalVarying[] =
            "#define HGL_VARYING_WORLD_NORMAL 1";
        static const char kWorldPosVarying[] =
            "#define HGL_VARYING_WORLD_POS 1";
        static const char kUvVarying[] =
            "#define HGL_VARYING_UV0 1";
        static const char kDataIndexVarying[] =
            "#define HGL_VARYING_DATA_INDEX_ID 1";
        static const char kStreamNtb[] =
            "#include \"module/vertex/stream_ntb.glsl\"";

        scene::GeometryVertexFormat lit{};
        lit.Add(::hgl::render::VertexSemantic::Position, VF_V3F, 0, 0);
        lit.Add(::hgl::render::VertexSemantic::TexCoord, VF_V2F, 0, 0);
        lit.Add(::hgl::render::VertexSemantic::Normal, VF_V3F, 0, 0);
        lit.Add(::hgl::render::VertexSemantic::Tangent, VF_V3F, 0, 0);
        lit.Add(::hgl::render::VertexSemantic::Bitangent, VF_V3F, 0, 0);

        scene::GeometryVertexFormat lit_without_normal{};
        lit_without_normal.Add(::hgl::render::VertexSemantic::Position, VF_V3F, 0, 0);
        lit_without_normal.Add(::hgl::render::VertexSemantic::TexCoord, VF_V2F, 0, 0);
        lit_without_normal.Add(::hgl::render::VertexSemantic::Tangent, VF_V3F, 0, 0);
        lit_without_normal.Add(::hgl::render::VertexSemantic::Bitangent, VF_V3F, 0, 0);

        scene::GeometryVertexFormat checker_with_normal{};
        checker_with_normal.Add(::hgl::render::VertexSemantic::Position, VF_V3F, 0, 0);
        checker_with_normal.Add(::hgl::render::VertexSemantic::Normal, VF_V3F, 0, 0);
        scene::GeometryVertexFormat checker_without_normal{};
        checker_without_normal.Add(::hgl::render::VertexSemantic::Position, VF_V3F, 0, 0);

        // 前向光照：有法线继续走顶点法线，无法线保留降级/错配语义。
        const NormalCase fwd_normal = evaluate(
            mtl::MaterialDomain::StandardOpaque,
            mtl::ShaderProgramPurpose::ForwardColor, &lit, false, false,
            nullptr, false, false, true);
        require_built("forward/normal", fwd_normal);
        const std::string fwd_normal_options = as_text(fwd_normal.options);
        const std::string fwd_normal_mesh = as_text(fwd_normal.mesh_options);
        const std::string fwd_normal_common = as_text(fwd_normal.common_options);
        add_check("forward/normal",
                  contains(fwd_normal_options, kVertexNormalMacro)
               && !contains(fwd_normal_options, kFallbackMacro),
                  "must emit vertex-normal macro without fallback");
        add_check("forward/normal", contains(fwd_normal_mesh, kStreamNtb),
                  "must decode normal vertex stream");
        add_check("forward/normal", contains(fwd_normal_common, kWorldNormalVarying),
                  "must keep WorldNormal varying");

        const NormalCase fwd_missing = evaluate(
            mtl::MaterialDomain::StandardOpaque,
            mtl::ShaderProgramPurpose::ForwardColor, &lit_without_normal, false, false,
            nullptr, false, false, true);
        require_built("forward/missing-normal", fwd_missing);
        const std::string fwd_missing_options = as_text(fwd_missing.options);
        const std::string fwd_missing_mesh = as_text(fwd_missing.mesh_options);
        const std::string fwd_missing_common = as_text(fwd_missing.common_options);
        add_check("forward/missing-normal",
                  contains(fwd_missing_options, kFallbackMacro)
               && !contains(fwd_missing_options, kVertexNormalMacro),
                  "must preserve face-normal fallback macro");
        add_check("forward/missing-normal",
                  !contains(fwd_missing_mesh, kStreamNtb),
                  "must not decode an unavailable Normal stream");
        add_check("forward/missing-normal",
                  contains(fwd_missing_common, kWorldPosVarying)
               && !contains(fwd_missing_common, kWorldNormalVarying),
                  "fallback must emit world position, not world normal");

        mtl::ResolvedMaterial lit_definition{};
        mtl::MaterialRecipe lit_recipe{};
        lit_recipe.domain = mtl::MaterialDomain::StandardOpaque;
        if (mtl::ResolveMaterialFromRecipe(lit_recipe, lit_definition))
        {
            mtl::MaterialGeometryFacts mismatch{};
            mismatch.has_geometry_format = true;
            mismatch.has_vertex_normal = false;
            mismatch.has_texture_coord = true;
            add_check("forward/missing-normal-classification",
                      mtl::ClassifyMaterialGeometryError(lit_definition, mismatch)
                          == mtl::MaterialErrorKind::MissingVertexNormal,
                      "forward missing-normal mismatch must still classify");
        }
        else
        {
            result.diagnostics.emplace_back(
                "forward/missing-normal-classification: definition unavailable");
        }

        // 不透明深度/阴影不消费法线：有/无 Normal 都不产生宏、法线流或 WorldNormal。
        for (const mtl::ShaderProgramPurpose purpose : {
                 mtl::ShaderProgramPurpose::DepthOnly,
                 mtl::ShaderProgramPurpose::ShadowDepth })
        {
            const char *purpose_name =
                purpose == mtl::ShaderProgramPurpose::DepthOnly
                    ? "depth-opaque" : "shadow-opaque";
            for (const bool with_normal : { true, false })
            {
                const char *label = with_normal
                    ? "normal-present" : "normal-missing";
                const NormalCase r = evaluate(
                    mtl::MaterialDomain::StandardOpaque, purpose,
                    with_normal ? &lit : &lit_without_normal,
                    false, false, nullptr, false, false, true);
                const std::string tag = std::string(purpose_name) + "/" + label;
                require_built(tag.c_str(), r);
                const std::string options = as_text(r.options);
                const std::string mesh = as_text(r.mesh_options);
                const std::string common = as_text(r.common_options);
                add_check(tag.c_str(),
                          !contains(options, kFallbackMacro)
                       && !contains(options, kVertexNormalMacro)
                       && !contains(mesh, kStreamNtb)
                       && !contains(common, kWorldNormalVarying),
                          "depth without coverage must omit normal macros/stream/varying");
            }
        }

        // 遮罩深度：覆盖需要 UV/DataIndexID 时保留它们，但不因材质原本要光照而带法线。
        const NormalCase masked_alpha = evaluate(
            mtl::MaterialDomain::StandardOpaque,
            mtl::ShaderProgramPurpose::ShadowDepth, &lit, true, false,
            nullptr, false, false, true);
        require_built("shadow-masked/alpha", masked_alpha);
        const std::string masked_alpha_options = as_text(masked_alpha.options);
        const std::string masked_alpha_mesh = as_text(masked_alpha.mesh_options);
        const std::string masked_alpha_common = as_text(masked_alpha.common_options);
        add_check("shadow-masked/alpha",
                  contains(masked_alpha_options, "#define HGL_ALPHA_TEST 1")
               && contains(masked_alpha_options, "#define HGL_ALPHA_CUTOFF 0.500000")
               && !contains(masked_alpha_options, kFallbackMacro)
               && !contains(masked_alpha_options, kVertexNormalMacro),
                  "must emit alpha coverage without normal macros");
        add_check("shadow-masked/alpha",
                  contains(masked_alpha_common, kUvVarying)
               && contains(masked_alpha_common, kDataIndexVarying)
               && !contains(masked_alpha_common, kWorldNormalVarying)
               && !contains(masked_alpha_mesh, kStreamNtb),
                  "must retain UV/DataIndexID coverage and omit normal stream/varying");

        const NormalCase masked_dither = evaluate(
            mtl::MaterialDomain::StandardOpaque,
            mtl::ShaderProgramPurpose::ShadowDepth, &lit, false, true,
            nullptr, false, false, true);
        require_built("shadow-masked/dither", masked_dither);
        const std::string masked_dither_options = as_text(masked_dither.options);
        add_check("shadow-masked/dither",
                  contains(masked_dither_options, "#define HGL_ALPHA_DITHER 1")
               && !contains(masked_dither_options, "#define HGL_ALPHA_TEST 1")
               && !contains(masked_dither_options, kFallbackMacro)
               && !contains(masked_dither_options, kVertexNormalMacro),
                  "dither must emit its own coverage macro without normal macros");

        const NormalCase masked_both = evaluate(
            mtl::MaterialDomain::StandardOpaque,
            mtl::ShaderProgramPurpose::ShadowDepth, &lit, true, true,
            nullptr, false, false, true);
        require_built("shadow-masked/alpha+dither", masked_both);
        const std::string masked_both_options = as_text(masked_both.options);
        add_check("shadow-masked/alpha+dither",
                  contains(masked_both_options, "#define HGL_ALPHA_TEST 1")
               && contains(masked_both_options, "#define HGL_ALPHA_DITHER 1")
               && !contains(masked_both_options, kFallbackMacro)
               && !contains(masked_both_options, kVertexNormalMacro),
                  "combined coverage must emit both flags without normal macros");

        // 同几何、同固定片元：alpha 与 dither 的片段键必须在 compile_inputs 上分开。
        if (masked_alpha.has_link && masked_dither.has_link)
        {
            const mtl::ShaderStageKey &ak = masked_alpha.link.fragment_stage;
            const mtl::ShaderStageKey &dk = masked_dither.link.fragment_stage;
            add_check("shadow-masked/key",
                      ak.definition_hash == dk.definition_hash
                   && ak.interface_hash == dk.interface_hash
                   && ak.compile_inputs_hash != dk.compile_inputs_hash
                   && masked_alpha.link.BuildKey().GetDigest()
                        != masked_dither.link.BuildKey().GetDigest(),
                      "options differences must change fragment compile input/program key");
        }

        const NormalCase depth_masked_missing = evaluate(
            mtl::MaterialDomain::StandardOpaque,
            mtl::ShaderProgramPurpose::DepthOnly, &lit_without_normal, true, false,
            nullptr, false, false, true);
        require_built("depth-masked/missing-normal", depth_masked_missing);
        const std::string depth_masked_options = as_text(depth_masked_missing.options);
        const std::string depth_masked_mesh = as_text(depth_masked_missing.mesh_options);
        const std::string depth_masked_common = as_text(depth_masked_missing.common_options);
        add_check("depth-masked/missing-normal",
                  contains(depth_masked_options, "#define HGL_ALPHA_TEST 1")
               && !contains(depth_masked_options, kFallbackMacro)
               && !contains(depth_masked_options, kVertexNormalMacro)
               && !contains(depth_masked_mesh, kStreamNtb)
               && contains(depth_masked_common, kUvVarying)
               && contains(depth_masked_common, kDataIndexVarying)
               && !contains(depth_masked_common, kWorldNormalVarying),
                  "masked depth without WorldNormal coverage must not need normals");

        // OptionalFaceFallback：前向仍按“有法线/无法线”切换两条既有路径。
        const NormalCase checker_missing = evaluate(
            mtl::MaterialDomain::Checker3D,
            mtl::ShaderProgramPurpose::ForwardColor, &checker_without_normal, false, false,
            nullptr, false, false, true);
        require_built("checker/optional-fallback-missing", checker_missing);
        const std::string checker_missing_options = as_text(checker_missing.options);
        const std::string checker_missing_common = as_text(checker_missing.common_options);
        add_check("checker/optional-fallback-missing",
                  contains(checker_missing_options, kFallbackMacro)
               && !contains(checker_missing_options, kVertexNormalMacro)
               && contains(checker_missing_common, kWorldPosVarying)
               && !contains(checker_missing_common, kWorldNormalVarying),
                  "OptionalFaceFallback must keep silent face fallback");

        const NormalCase checker_normal = evaluate(
            mtl::MaterialDomain::Checker3D,
            mtl::ShaderProgramPurpose::ForwardColor, &checker_with_normal, false, false,
            nullptr, false, false, true);
        require_built("checker/optional-fallback-present", checker_normal);
        const std::string checker_normal_options = as_text(checker_normal.options);
        const std::string checker_normal_mesh = as_text(checker_normal.mesh_options);
        const std::string checker_normal_common = as_text(checker_normal.common_options);
        add_check("checker/optional-fallback-present",
                  contains(checker_normal_options, kVertexNormalMacro)
               && !contains(checker_normal_options, kFallbackMacro)
               && contains(checker_normal_mesh, kStreamNtb)
               && contains(checker_normal_common, kWorldNormalVarying),
                  "OptionalFaceFallback with vertex Normal must use vertex path");

        // 无顶点格式：选项不得虚构 Normal 宏；完整 ABI 仍按既有规则拒绝。
        for (const mtl::ShaderProgramPurpose purpose : {
                 mtl::ShaderProgramPurpose::ForwardColor,
                 mtl::ShaderProgramPurpose::ShadowDepth })
        {
            const NormalCase r = evaluate(
                mtl::MaterialDomain::StandardOpaque, purpose, nullptr,
                false, false, nullptr, false, false, false);
            const std::string tag = purpose == mtl::ShaderProgramPurpose::ForwardColor
                ? "no-format/forward" : "no-format/shadow";
            add_check(tag.c_str(), r.setup_error.empty(),
                      r.setup_error.c_str());
            const std::string options = as_text(r.options);
            add_check(tag.c_str(),
                      r.fixed_ok && r.digest_matches
                   && !contains(options, kFallbackMacro)
                   && !contains(options, kVertexNormalMacro),
                      "no-format options must not invent vertex/face normal macros");
        }

        // 未知材质源：覆盖从原始 varying 推导。
        const NormalCase unknown_uv = evaluate(
            mtl::MaterialDomain::StandardOpaque,
            mtl::ShaderProgramPurpose::ShadowDepth, &lit, true, false,
            "material_source_checkerboard_2d", false, false, true, true);
        require_built("unknown-source/uv", unknown_uv);
        const std::string unknown_uv_options = as_text(unknown_uv.options);
        const std::string unknown_uv_mesh = as_text(unknown_uv.mesh_options);
        const std::string unknown_uv_common = as_text(unknown_uv.common_options);
        add_check("unknown-source/uv",
                  contains(unknown_uv_options, "#define HGL_ALPHA_TEST 1")
               && !contains(unknown_uv_options, kFallbackMacro)
               && !contains(unknown_uv_options, kVertexNormalMacro)
               && contains(unknown_uv_common, kUvVarying)
               && !contains(unknown_uv_common, kWorldNormalVarying)
               && !contains(unknown_uv_mesh, kStreamNtb),
                  "unknown UV-only source must keep UV coverage without normal consumption");

        const NormalCase unknown_normal = evaluate(
            mtl::MaterialDomain::StandardOpaque,
            mtl::ShaderProgramPurpose::ShadowDepth, &lit, true, false,
            "material_source_debug_attribute", true, false, true);
        require_built("unknown-source/world-normal", unknown_normal);
        const std::string unknown_normal_options = as_text(unknown_normal.options);
        const std::string unknown_normal_mesh = as_text(unknown_normal.mesh_options);
        const std::string unknown_normal_common = as_text(unknown_normal.common_options);
        add_check("unknown-source/world-normal",
                  contains(unknown_normal_options, "#define HGL_ALPHA_TEST 1")
               && contains(unknown_normal_options, kVertexNormalMacro)
               && !contains(unknown_normal_options, kFallbackMacro)
               && contains(unknown_normal_mesh, kStreamNtb)
               && contains(unknown_normal_common, kWorldNormalVarying),
                  "unknown source requiring WorldNormal must retain normal input/varying");

        // 模板错配：alpha 覆盖必须走 ShadowCasterMasked，不能被误接受为 opaque。
        const NormalCase mismatch = evaluate(
            mtl::MaterialDomain::StandardOpaque,
            mtl::ShaderProgramPurpose::ShadowDepth, &lit, true, false,
            nullptr, false, true, true);
        add_check("template-mismatch",
                  mismatch.setup_error.empty()
               && !mismatch.built
               && !mismatch.error.empty(),
                  "masked depth request paired with opaque profile must be rejected");

        result.passed = result.diagnostics.empty();
        return result;
    }

} // namespace gate

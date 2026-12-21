#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/mtl/VertexShaderNodeConfig.h>
#include <hgl/mtl/MaterialDomain.h>
#include <hgl/mtl/PipelineConfig.h>
#include <hgl/mtl/MeshShaderMode.h>
#include <hgl/scene/ssbo/SSBOTypes.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <hgl/render/contracts/VertexAttribDef.h>
#include <hgl/render/contracts/TextureSamplerTypeDef.h>
#include <hgl/render/vulkan/VK.h>
#include <hgl/mtl/GlslModule.h>
#include <hgl/mtl/VertexNodeConfigResolver.h>
#include <hgl/type/ValueArray.h>
#include <hgl/mtl/ShaderLinkSpec.h>
#include <hgl/mtl/MaterialVertexVaryingConfig.h>
#include <hgl/util/hash/FNV1a.h>
#include <hgl/type/String.h>
#include <hgl/type/StrChar.h>
#include <cstdint>
#include <string>
#include <vector>

// 纹理资源统一句柄。配方的纹理绑定持 `TextureHandle`（`RecipeTextureBinding::texture`），
// `MaterialRecipe::AddTexture` 需要从**装配期临时借用**的资产调 `GetResourceId()` 推出
// 资源身份，故必须完整类型（借用不进字段，见该函数的参数说明）。
// `TextureAsset.h` 的依赖链止于 `MetaObject` / `String` / `TextureURI`，不反向包含 mtl，无环。
#include <hgl/core/ResourceHandle.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>

namespace hgl::mtl
{
    constexpr const char DefaultMaterialPrivateDataName[] = "mtl_private_data";

    // Recipe 中按 material.toml 名称声明的纹理绑定（纯输入，不包含任何运行时句柄）。
    struct RecipeTextureBinding
    {
        std::string texture_name;                 // TOML/GLSL 纹理名（snake_case，如 "base_color"）
        std::string resource_id;                   // 资源标识（路径/资产ID/逻辑名）
        /// 可选的**配方级句柄**（2026-10-29）。
        ///
        /// 为什么需要：纹理是材质原型的固有属性，不该由每个实体在 `MaterialData` 上
        /// 重复声明一遍。配方直接持有句柄后，100 个球体共享同一个配方即可，实体只
        /// 按需做**覆盖**（实体级 `SetTextureResource` 按同名 upsert，优先级更高）。
        ///
        /// 与 `resource_id` 的关系：
        /// - 声明期二选一即可 —— 给句柄时 `resource_id` 由 `BuildTextureResourceId(asset)`
        ///   推出（`texfile:` / `rtex:`，就绪前后同一值），因此异步加载完成也不需要改写配方；
        /// - 二者等价时（句柄推出的身份 == `resource_id`）收集路径直接命中 bindless 句柄。
        ///
        /// 生命周期：`texture` 是**跨帧身份**（资产归 `TextureManager` 的句柄表所有）。
        /// 需要指针时在使用处 `ResolveTextureAsset()` 取**临时借用**，解析失败即视为没有来源；
        /// **不得**把解析结果存回配方 —— 表释放后裸指针悬空，而句柄会确定性失效。
        /// 未就绪（`MetaOnly` / `Loading`）是合法状态 —— `TextureStreamingSystem` 负责驱动，
        /// 就绪度由 `PrimitiveState::CanRender` 门禁判定。
        hgl::TextureHandle texture;
        bool required = false;                     // true 时缺失应触发显式错误
        uint32_t array_layer = 0;                 // Texture2DArray layer; non-array must be zero.
        bool auto_mipmaps = false;                 // 源无 mip 链时是否自动生成
    };

    // 一个 recipe 至多包含一个材质数据绑定。材质数据通过
    // GlobalSSBOBinding 的类型、物理 SSBO 和行 ID 定位。

    // 纹理槽位能力声明（由 ResolvedMaterial 显式列出）。
    // 无纹理材质此列表为空。

    // 采样器类型直接复用 hgl::render::SamplerType —— 唯一真源与名字表在
    // inc/hgl/render/contracts/TextureSamplerTypeDef.h（GetSamplerTypeName / ParseSamplerType，
    // 匹配大小写不敏感 ⇒ 材质 TOML 可继续写 "Sampler2DArray" 这种作者写法）。
    // 不要再在材质侧另建一份采样器类型枚举：两份枚举的数值不同，会让 layout 哈希与
    // 名字↔值映射各说一套（2026-10-11 S3b 收敛）。

    constexpr uint32_t DefaultMaterialTextureConfigurationCapacity = 1024u;


    struct MaterialTextureReference
    {
        uint32_t descriptor_index = 0;    // Bindless descriptor index; 0 = unbound.
        uint32_t array_layer = 0;         // Non-array textures must keep this at zero.
    };

    static_assert(sizeof(MaterialTextureReference) == 8);

    inline bool operator==(
        const MaterialTextureReference &lhs,
        const MaterialTextureReference &rhs) noexcept
    {
        return lhs.descriptor_index == rhs.descriptor_index
            && lhs.array_layer == rhs.array_layer;
    }

    struct MaterialTextureDeclaration
    {
        std::string      name;                                        // TOML/GLSL texture key, such as "base_color".
        ::hgl::render::SamplerType      sampler_type = ::hgl::render::SamplerType::Sampler2D;       // GLSL sampler kind（真源见 TextureSamplerTypeDef.h）。
        bool             required     = false;                         // Missing binding is an explicit error.
        uint32_t         channels     = 0;                             // 0 = 由纹素格式决定；2 = 双通道法线(XY)，Z 由 shader 还原
    };

    struct MaterialTextureReferenceLayout
    {
        uint64_t layout_hash = 0;                                     // Texture keys + declaration order + sampler/policy.
        uint32_t reference_count = 0;                                 // Number of uvec2 fields in one configuration row.
        uint32_t row_stride = 0;                                      // 16-byte aligned GPU row stride.
        uint32_t max_configuration_count =
            DefaultMaterialTextureConfigurationCapacity;              // Live rows; pool row zero is reserved.

        bool HasReferences() const noexcept
        {
            return reference_count > 0;
        }
    };

    // Policy for resolving a material vertex semantic. GeometryOnly and
    // AllowDerived share the same ABI builder; the resolver is activated when
    // a vertex code-module registry is supplied.
    enum class MaterialVertexProviderPolicy : uint8
    {
        Auto = 0,
        GeometryOnly,
        AllowDerived
    };

    // MaterialVertexNormalMode 已随领域契约归档到 MaterialDomain.h
    // （definition 中间层移除后，它是「领域是否容忍缺顶点法线」的性质）。

    inline GlslModuleSemantic GetGlslModuleSemanticFromVertexSemantic(
        const ::hgl::render::VertexSemantic semantic) noexcept
    {
        switch (semantic)
        {
        case ::hgl::render::VertexSemantic::Position:  return GlslModuleSemantic::Position;
        case ::hgl::render::VertexSemantic::Normal:    return GlslModuleSemantic::Normal;
        case ::hgl::render::VertexSemantic::Tangent:   return GlslModuleSemantic::Tangent;
        case ::hgl::render::VertexSemantic::Bitangent: return GlslModuleSemantic::Binormal;
        case ::hgl::render::VertexSemantic::Color:     return GlslModuleSemantic::Color;
        case ::hgl::render::VertexSemantic::Luminance: return GlslModuleSemantic::Luminance;
        case ::hgl::render::VertexSemantic::TexCoord:  return GlslModuleSemantic::UV0;
        case ::hgl::render::VertexSemantic::Size:      return GlslModuleSemantic::Size;
        case ::hgl::render::VertexSemantic::TransformID: return GlslModuleSemantic::TransformID;
        default:                        return GlslModuleSemantic::Unknown;
        }
    }

    inline GlslModuleSemanticRequirement MakeMaterialVertexSemanticRequirement(
        const ::hgl::render::VertexSemantic semantic) noexcept
    {
        GlslModuleSemanticRequirement requirement;
        requirement.source = GlslModuleCapabilitySource::ProducedSemantic;
        requirement.semantic = GetGlslModuleSemanticFromVertexSemantic(semantic);
        return requirement;
    }

    inline ::hgl::render::VertexSemantic GetVertexSemanticFromGlslModuleSemantic(
        const GlslModuleSemantic semantic) noexcept
    {
        switch (semantic)
        {
        case GlslModuleSemantic::Position:  return ::hgl::render::VertexSemantic::Position;
        case GlslModuleSemantic::Normal:    return ::hgl::render::VertexSemantic::Normal;
        case GlslModuleSemantic::Tangent:   return ::hgl::render::VertexSemantic::Tangent;
        case GlslModuleSemantic::Binormal:  return ::hgl::render::VertexSemantic::Bitangent;
        case GlslModuleSemantic::Color:     return ::hgl::render::VertexSemantic::Color;
        case GlslModuleSemantic::Luminance: return ::hgl::render::VertexSemantic::Luminance;
        case GlslModuleSemantic::UV0:       return ::hgl::render::VertexSemantic::TexCoord;
        case GlslModuleSemantic::TransformID: return ::hgl::render::VertexSemantic::TransformID;
        case GlslModuleSemantic::Size:        return ::hgl::render::VertexSemantic::Size;
        default:                                return ::hgl::render::VertexSemantic::Unknown;
        }
    }

    // MaterialVertexVaryingConfig — see <hgl/mtl/MaterialVertexVaryingConfig.h>

    struct ResolvedMaterial
    {
        // ── 构建期合成输入：DomainContract + MaterialRecipe ──────────────────────────
        // 由领域契约和配方合成的临时构建数据，不对应持久化文件或注册表。
        // 包含领域能力、静态资源声明和渲染选项包络，不含运行时句柄或 Vulkan 对象。
        // ─────────────────────────────────────────────────────────────────────────────

        // Part-A: 基础语义/元信息
        // `domain_name` 是合成身份，也是人类可读的领域名：同一个键既用于日志/诊断，
        // 也是 `ComputeMaterialProgramManifestKey` 与 `MaterialTextureReferencePool::MakePoolKey`
        // 的哈希输入。改取值 = 改烘焙缓存身份。
        std::string domain_name;

        // Part-B: 材质私有数据 SSBO（单一声明，名字为 DefaultMaterialPrivateDataName）。
        // ::hgl::scene::GlobalSSBOType：统一的全局 SSBO 池类型（材质表面字段与 MeshDrawParams 共用）。
        ::hgl::scene::GlobalSSBOType material_private_data = ::hgl::scene::GlobalSSBOType::PBRSurface;

        // Part-B0: 表面领域（Fixed-Code Domain Shaders）。
        // `domain = "StandardOpaque"` → 解析期按领域契约校验顶点语义与纹理槽
        // （见 <hgl/mtl/MaterialDomain.h>）。Custom 没有领域契约，配方解析与规范化
        // 会将其作为无效输入处理。
        MaterialDomain domain = MaterialDomain::Custom;

        // Part-B4: 由领域契约合成的 texture-reference declarations.
        // 无纹理材质（PureColor、VertexColor 等）此列表为空。
        // sampler_type 区分 "sampler2D" vs "sampler2DArray" 等 GLSL 采样器变体。
        std::vector<MaterialTextureDeclaration> texture_declarations;
        uint32_t texture_configuration_max_count =
            DefaultMaterialTextureConfigurationCapacity;

        // Part-B5: Sampler 预设能力声明（统一注册机制）。
        // 列出此材质在 GLSL 中实际用到的 sampler 预设名（对应 ShaderLibrary/contract/sampler.toml）。
        // 程序构建侧据此生成 "#define <name>Sampler <idx>u" 宏；名字缺失时保底索引 0。
        std::vector<std::string> sampler_names;

        // Part-B6: 编译期 GLSL 宏定义。
        // 列出此材质需要注入到 GLSL 源码中的 #define 宏名（如 "TEXT_SDF_ENABLED"）。
        // 程序构建侧据此生成 "#define <name> 1" 注入到 fragment shader。
        std::vector<std::string> compile_defines;

        // 材质根 GLSL 代码模块名（注册表唯一键；无数字 ID 轨道）。
        std::vector<AnsiString> code_module_requirements;

        // PCG 顶点节点配置（单一真源）
        VertexShaderNodeConfig vertex_node_config;

        // Unified shader ABI/program contract shared by all file-backed
        // definitions. The generator must not infer this from the material
        // name.
        //
        ValueArray<GlslModuleSemanticRequirement> vertex_semantic_requirements;
        MaterialVertexProviderPolicy vertex_provider_policy = MaterialVertexProviderPolicy::Auto;
        MaterialVertexNormalMode vertex_normal_mode = MaterialVertexNormalMode::None;
        // Material-source provider capability. Render preparation maps it into
        // the caller-selected MaterialSourceProvider template root.
        const char *material_source_module_name = nullptr;
        // Surface provider capability(Sky 渲染模板专用):声明后覆盖 Sky profile
        // 默认的 sky_minimal_surface,让纯 Surface 材质提供自己的天空采样。
        // 名字必须匹配 @ulre name；include 路径由注册表来源解析。
        //
        // 自持存储（不是借用配方的 `c_str()`）：合成结果必须能独立于 `MaterialRecipe`
        // 存活——配方可能是临时对象、可能被移动或改写字符串，借用指针会静默悬垂。
        AnsiString surface_module_name;
        // NTB provider capability. Render preparation maps it into the
        // caller-selected NTBProvider template root.
        const char *ntb_module_name = nullptr;
        // 注意：ambient light provider（`ambient_light_provider` 槽用哪个 GLSL 模块）
        // **不在材质里声明** —— 它是环境光的**算法轴**，由引擎/环境层决定
        // （`EnvironmentSystem::SetAmbientProvider` → `EnvironmentManager::Profile::ambient_module_name`），
        // 与同属环境层的 `ambient_env` 参数块配对。材质只声明表面能力。
        MaterialVertexVaryingConfig vertex_varying;
        ResolvedMaterialRenderState default_render_state;

        // Mesh shader 模式（来自 TOML [mesh_shader] 段；缺省 = VertexPassthrough）
        MeshShaderMode mesh_shader_mode = MeshShaderMode::VertexPassthrough;
        uint32_t mesh_shader_max_invocations = 0;  // 0 = 使用 EmitMeshShaderDocument 默认值

    };

    // 数组型采样器（声明需 array_layer / 走 texture2DArray 一族）。收敛到 SamplerType
    // 的 18 项域后，所有 array 形式一并覆盖（含 shadow / MS 数组变体）。
    inline bool IsMaterialTextureArraySampler(
        const ::hgl::render::SamplerType sampler_type) noexcept
    {
        switch (sampler_type)
        {
        case ::hgl::render::SamplerType::Sampler1DArray:
        case ::hgl::render::SamplerType::Sampler2DArray:
        case ::hgl::render::SamplerType::SamplerCubeArray:
        case ::hgl::render::SamplerType::Sampler1DArrayShadow:
        case ::hgl::render::SamplerType::Sampler2DArrayShadow:
        case ::hgl::render::SamplerType::SamplerCubeArrayShadow:
        case ::hgl::render::SamplerType::Sampler2DMSArray:
            return true;

        default:
            return false;
        }
    }

    inline bool IsValidMaterialTextureName(
        const std::string &name) noexcept
    {
        if (name.empty() || name.size() >= 64)
            return false;

        const auto is_first = [](const char c)
        {
            return (c >= 'a' && c <= 'z')
                || (c >= 'A' && c <= 'Z')
                || c == '_';
        };
        const auto is_rest = [&is_first](const char c)
        {
            return is_first(c) || (c >= '0' && c <= '9');
        };

        if (!is_first(name[0]))
            return false;

        for (size_t i = 1; i < name.size(); ++i)
        {
            if (!is_rest(name[i]))
                return false;
        }

        return true;
    }

    inline bool IsValidMaterialTextureName(
        const char *name) noexcept
    {
        return name && IsValidMaterialTextureName(std::string(name));
    }

    inline int FindMaterialTextureDeclaration(
        const ResolvedMaterial &definition,
        const std::string &name) noexcept
    {
        for (size_t i = 0; i < definition.texture_declarations.size(); ++i)
        {
            if (definition.texture_declarations[i].name == name)
                return static_cast<int>(i);
        }
        return -1;
    }

    inline bool BuildMaterialTextureReferenceLayout(
        const ResolvedMaterial &definition,
        MaterialTextureReferenceLayout &out_layout) noexcept
    {
        out_layout = {};

        const size_t declaration_count =
            definition.texture_declarations.size();

        // Textures are optional by definition: many built-in materials (e.g.
        // pure-color or debug-color surfaces) have no material texture refs at all.
        // In that case there is no reference row to allocate, and the layout must be
        // treated as a valid empty layout rather than a hard failure.
        if (declaration_count == 0)
        {
            out_layout.max_configuration_count =
                definition.texture_configuration_max_count > 0
                    ? definition.texture_configuration_max_count
                    : DefaultMaterialTextureConfigurationCapacity;
            return true;
        }

        out_layout.max_configuration_count =
            definition.texture_configuration_max_count;
        if (out_layout.max_configuration_count == 0)
            return false;

        const uint64_t raw_row_bytes =
            static_cast<uint64_t>(declaration_count)
            * sizeof(MaterialTextureReference);
        if (raw_row_bytes > static_cast<uint64_t>(hgl::HGL_U32_MAX) - 15u)
            return false;

        hgl::hash::FNV1aHasher64 hasher;
        hasher << static_cast<uint32_t>(declaration_count);
        for (size_t i = 0; i < declaration_count; ++i)
        {
            const MaterialTextureDeclaration &declaration =
                definition.texture_declarations[i];
            if (!IsValidMaterialTextureName(declaration.name))
                return false;

            for (size_t j = 0; j < i; ++j)
            {
                if (definition.texture_declarations[j].name
                    == declaration.name)
                    return false;
            }

            hasher << declaration.name
                   << declaration.sampler_type
                   << declaration.required
                   << declaration.channels;
        }

        out_layout.layout_hash = hasher;
        out_layout.reference_count =
            static_cast<uint32_t>(declaration_count);
        out_layout.row_stride = raw_row_bytes == 0
            ? 0
            : static_cast<uint32_t>((raw_row_bytes + 15u) & ~uint64_t(15u));
        return out_layout.layout_hash != 0;
    }

    // ── Layer 2: MaterialRecipe = Instance Input ──────────────────────────────────
    // 描述"这次渲染想要什么"。由上层作者按需填写，不含 Vulkan 句柄。
    // 配方声明的 `domain`（领域）决定顶点 ABI、纹理槽与片元模板；领域契约是唯一真源。
    // 调用 mtl::NormalizeRecipe() 后，领域契约的默认资源与渲染状态会被合入此结构。
    // ─────────────────────────────────────────────────────────────────────────────
    // 纯声明式材质输入（不含 Vulkan/运行时句柄），是材质 runtime 的上游输入。
    // ─────────────────────────────────────────────────────────────
    // 回退（错误）材质规则表（A7b）
    //
    // 语义（用户定稿）：「有几何但无材质来源」**不是剔除条件**，而是**材质错误** ——
    // 必须用保底材质渲染出来，并由**根颜色**标注错误种类。
    //
    // 本表是回退材质的唯一判据（数据驱动、有界枚举）：
    //   kind → 保底材质**领域** + 根颜色（RGBA）+ 稳定名。
    // 根颜色经 `MaterialRecipe::fallback_marker_color` 落到材质数据行
    // （`EmissiveSurface.color`）——与 `builtin/pure_color` 完全同一条下发路径，
    // 不新建并行机制。新增错误种类 = 加一行；下面的 static_assert 自动纳入检查。
    //
    // 保底外观（2026-10-12 用户拍板）：**材质错误**（除 `None` 外的全部种类）走**棋盘格**
    //   `builtin/error_checkerboard_3d` —— 它只
    //   依赖 Position 且 `provider_policy = GeometryOnly`（`normal_mode =
    //   OptionalFaceFallback`）⇒ 任意几何都画得出来；**非错误默认**（`None`）仍是
    //   纯色 `builtin/pure_color`（门 F.fallback-dimension-neutral 钉住）。
    //   口径来源（用户原话）：发售用全预编译 SPV、不再有 shader 合成器 ⇒ 材质配置
    //   写错只 LOG 报错 + 材质侧走错误材质处理路径（即棋盘格渲染）。
    //
    // 标记色（2026-10-24 完成，原 TODO ①）：本表的 `marker_color` 经材质数据行
    //   （`EmissiveSurface.color`）下发，由 `error_checkerboard_3d_source.glsl` 读回，
    //   作为棋盘格**两色的基色**（暗格 12% / 亮格 90%）⇒ 洋红 = 配方未声明领域、
    //   橙 = 领域无契约、青 = 声明 required 却没给纹理、黄 = 几何缺顶点法线、
    //   蓝 = 几何缺纹理 UV，肉眼可直接分辨错误种类。
    //   为什么另立一个材质而不是改 `builtin/checkerboard_3d`：那个领域必须保持
    //   **零资源依赖**（不读 payload 行 ⇒ 不需要 `material_ssbo_binding`），它是回退链
    //   的最后一环。带标记色的版本声明 `require Resource MaterialData`，只有在回退路径
    //   拿到 marker 行时才成立；拿不到时 `AttachFallbackMarkerColor` 会把配方降级到
    //   `Checker3D`（灰度、零依赖）⇒ 兜底永不失效。
    //
    // TODO(未来·2D/3D 分派)：② **2D/3D 必须区分**：2D 走 NDC/UV、3D 走面空间/三平面
    //   （沿用两者现有采样差异）⇒ 标记色要分别落到两套着色器，不能共用一套；届时回退
    //   规则表还需按绘制维度分派（现在全部错误种类共用 3D 版 ⇒ 仍是维度无关的单一领域）。
    //     ③ 门/契约：门 F 仍断言无参回退领域 == `UnlitSolid`（未动）；门 case
    //        `S.material-fallback-domains-exist` 自动遍历本表校验
    //        "领域有契约 + 只依赖 Position + GeometryOnly"（换领域写错它会兜底报红）。
    //   可肉眼验证的触发场景：`example/Material/MaterialErrorFallback.cpp`
    //   （2026-10-24 新增；此前跑遍全部示例触发 0 次，该路径只有契约测试覆盖）。
    // ─────────────────────────────────────────────────────────────
    enum class MaterialErrorKind : uint32_t
    {
        None = 0,                   ///< 无错误：正常配方（根颜色不参与着色）
        MissingMaterialSource,      ///< 有几何，但**无任何材质来源**（配方未声明领域 ⇒ `Custom`）
        UnknownMaterialDomain,      ///< 声明了领域，但该领域没有契约（数据层写坏 / 未知枚举值）
        MissingTextureResource,     ///< 领域契约声明了 `required` 纹理，但配方里没有实际纹理资源
        MissingVertexNormal,        ///< 材质要顶点法线光照（顶点法线 / NTB 模块），但几何顶点格式没有 Normal
        MissingTextureUV,           ///< 材质要纹理坐标（UV0），但几何顶点格式没有 TexCoord
        MissingMaterialData,        ///< 模型材质显式引用的 material_data 缺失或解析失败
        InvalidMaterialDataRow,     ///< material_data 行号越界或行绑定失败
        Count,
    };

    inline constexpr uint32_t MATERIAL_ERROR_KIND_COUNT =
        static_cast<uint32_t>(MaterialErrorKind::Count);

    struct FallbackMaterialRule
    {
        MaterialErrorKind kind;
        MaterialDomain    domain;           ///< 保底材质**领域**（唯一真源：构建链路只认这一项）
        float             marker_color[4];  ///< 根颜色：标注错误种类
        const char       *marker_name;      ///< 稳定名（日志 / 契约用）
    };

    inline constexpr FallbackMaterialRule kFallbackMaterialRules[MATERIAL_ERROR_KIND_COUNT] =
    {
        // 非错误回退：既有保底材质（`UnlitSolid` 纯色，门 F.fallback-dimension-neutral 钉住）。
        { MaterialErrorKind::None,
          MaterialDomain::UnlitSolid,
          { 1.0f, 1.0f, 1.0f, 1.0f },
          "none" },

        // 有几何、无材质来源：错误棋盘格（标记色洋红 → 棋盘格两色基色）
        { MaterialErrorKind::MissingMaterialSource,
          MaterialDomain::ErrorChecker3D,
          { 1.0f, 0.0f, 1.0f, 1.0f },
          "missing_material_source" },

        // 领域无契约（配置写错 / 未知领域）：错误棋盘格（标记色橙 → 棋盘格两色基色）
        { MaterialErrorKind::UnknownMaterialDomain,
          MaterialDomain::ErrorChecker3D,
          { 1.0f, 0.5f, 0.0f, 1.0f },
          "unknown_material_domain" },

        // 声明为 `required` 的纹理在配方里没有实际资源（写漏 / 资源 ID 为空）：
        // 错误棋盘格（标记色青 → 棋盘格两色基色）。
        //
        // 与另一类纹理错误的分工：**纹理名非法 / 重复 / 未声明** 仍是硬错误（图元剔除），
        // 那属于作者写坏 key（无法猜测意图）；而「声明了 required 却没给纹理」是
        // **缺内容**，读者需要看见它 ⇒ 用错误棋盘格标注出来。
        // 判据唯一来源见 `ClassifyMaterialResourceError`（本文件，紧随分类表）。
        { MaterialErrorKind::MissingTextureResource,
          MaterialDomain::ErrorChecker3D,
          { 0.0f, 1.0f, 1.0f, 1.0f },
          "missing_texture_resource" },

        // 几何级（顶点格式）错误 —— 与上面三种「配方/定义写错」不同，这两类的**定义与配方
        // 都合法**，错在**几何顶点格式与材质需求不匹配**（网格做错了 / 顶点格式选错了）。
        // 判据唯一来源见 `ClassifyMaterialGeometryError`（本文件，紧随资源级判据）。
        //
        // 语义（2026-10-24 用户定稿）：顶点法线缺失**也必须看得见** —— 它渲染出来会变成
        // 面法线平面着色，看起来「像正常的低模」，问题就被这层伪装掩掉了。所以走错误
        // 棋盘格（黄），而不是静默降级。
        { MaterialErrorKind::MissingVertexNormal,
          MaterialDomain::ErrorChecker3D,
          { 1.0f, 1.0f, 0.0f, 1.0f },
          "missing_vertex_normal" },

        // 「材质配了纹理 / 要采样纹理，但顶点没有 UV」：贴图会按垃圾 UV 采样（画面表现为
        // 随机花纹，比没贴图更难查）⇒ 错误棋盘格（蓝）。
        { MaterialErrorKind::MissingTextureUV,
          MaterialDomain::ErrorChecker3D,
          { 0.2f, 0.2f, 1.0f, 1.0f },
          "missing_texture_uv" },

        // 模型材质数据块缺失/损坏：红色棋盘格。
        { MaterialErrorKind::MissingMaterialData,
          MaterialDomain::ErrorChecker3D,
          { 1.0f, 0.25f, 0.25f, 1.0f },
          "missing_material_data" },

        // 数据块存在但行号无效/绑定失败：棕色棋盘格。
        { MaterialErrorKind::InvalidMaterialDataRow,
          MaterialDomain::ErrorChecker3D,
          { 0.6f, 0.25f, 0.1f, 1.0f },
          "invalid_material_data_row" },
    };

    /// 标记色行**不可得**时的降级保底领域：零资源依赖的灰度棋盘格。
    /// 与规则表的领域只差 fragment 模块（后者读标记色行，从而声明了
    /// `require Resource MaterialData`）⇒ 回退路径一旦拿不到 marker 行就必须退回这里，
    /// 否则"声明要 payload 行却没有 binding"会让图元被运行期校验剔除。
    /// 场景：无图形设备（单元测试）、SSBO 池未就绪或已满。
    inline constexpr MaterialDomain kMarkerlessFallbackMaterialDomain =
        MaterialDomain::Checker3D;

    namespace detail
    {
        /// 规则表自检：① 每个 kind 恰好一条规则且与枚举**同序** ② 名字非空
        /// ③ 根颜色四通道都在 [0,1]（越界值会写进 SSBO 行，属坏数据）
        constexpr bool CheckFallbackMaterialRules()
        {
            for (uint32_t i = 0; i < MATERIAL_ERROR_KIND_COUNT; ++i)
            {
                const FallbackMaterialRule &rule = kFallbackMaterialRules[i];

                if (static_cast<uint32_t>(rule.kind) != i)
                    return false;

                // 保底领域必须落在已闭环领域里：`Custom` 没有契约，构建期无从推导，
                // 到时候只能靠回退里再回退，必须在这里就拦下。
                if (rule.domain == MaterialDomain::Custom)
                    return false;

                if (!rule.marker_name || rule.marker_name[0] == '\0')
                    return false;

                for (uint32_t c = 0; c < 4; ++c)
                    if (!(rule.marker_color[c] >= 0.0f
                       && rule.marker_color[c] <= 1.0f))
                        return false;
            }

            return true;
        }
    }

    static_assert(detail::CheckFallbackMaterialRules(),
                  "回退（错误）材质规则表不自洽：kind 与枚举不同序/缺规则、名字为空、根颜色越界");

    inline const FallbackMaterialRule &GetFallbackMaterialRule(
        const MaterialErrorKind kind) noexcept
    {
        const uint32_t index = static_cast<uint32_t>(kind);

        return index < MATERIAL_ERROR_KIND_COUNT
            ? kFallbackMaterialRules[index]
            : kFallbackMaterialRules[0];
    }

    // ─────────────────────────────────────────────────────────────
    // 错误种类分类表（**事实 ⇒ 种类**）：同样数据驱动、无特例 if。
    // 未命中任何一行 = None（非材质错误 ⇒ 调用方保持既有失败语义）。
    // ─────────────────────────────────────────────────────────────
    struct MaterialErrorClassifyRule
    {
        bool              has_material_source;
        MaterialErrorKind kind;
    };

    inline constexpr MaterialErrorClassifyRule kMaterialErrorClassifyRules[] =
    {
        { false, MaterialErrorKind::MissingMaterialSource },
    };

    inline constexpr MaterialErrorKind ClassifyMaterialErrorKind(
        const bool has_material_source) noexcept
    {
        for (const MaterialErrorClassifyRule &rule : kMaterialErrorClassifyRules)
            if (rule.has_material_source == has_material_source)
                return rule.kind;

        return MaterialErrorKind::None;
    }

    struct MaterialRecipe
    {
        std::string recipe_name;               // 配方名称（人类可读）

        // 配方直连的材质领域。`Custom` = 未声明 ⇒ 材质错误（无契约可推导）。
        // 领域契约是纹理槽白名单、默认采样器/宏、默认渲染状态、顶点语义与规范模块
        // 的唯一真源。
        MaterialDomain domain = MaterialDomain::Custom;

        // 领域声明了 `no_material_source`（如 Sky）时，配方自行指定的表面函数模块名
        // （会让领域入口在主着色器上分裂出多种形态，如 sky_minimal / sky_cube）。
        // 其余情况留空：由领域契约的 reference_material_source_module 给出。
        std::string surface_module_name;

        // 采样器 / 编译宏的**配方级覆盖**（可选）。
        // 不覆盖（`has_* == false`）⇒ 用领域契约预设；覆盖（`has_* == true`）⇒
        // 整表替换契约预设（空表 = 全部清空，这是 Text2D 位图形态需要的写法：
        // 位图不解 SDF，必须去掉契约的 `TEXT_SDF_ENABLED`）。
        bool                     has_sampler_names = false;
        std::vector<std::string> sampler_names;
        bool                     has_compile_defines = false;
        std::vector<std::string> compile_defines;

        VertexShaderNodeConfig vertex_node_config = MakeDefault3DNodeConfig();

        // 引擎内部可选覆盖：默认 VertexPassthrough 表示沿用领域契约；
        // 非默认值用于专用自持拓扑（如 GPU 粒子直连 ParticleQuad）。
        MeshShaderMode mesh_shader_mode = MeshShaderMode::VertexPassthrough;

        MaterialRenderStateOverrides render_state_overrides;

        std::vector<RecipeTextureBinding> textures; // 所有纹理语义绑定
        ::hgl::scene::GlobalSSBOBinding material_ssbo_binding; // 可选的唯一材质数据运行时绑定

        // A7b：本配方是否是**回退（错误）材质** —— 种类与根颜色同属配方身份。
        // `None` = 正常配方；非 None 由 `kFallbackMaterialRules`（本文件）唯一决定
        // 定义 ID 与根颜色。根颜色经材质数据行（EmissiveSurface.color）下发到
        // 着色器，与 builtin/pure_color 完全同一条路径。
        MaterialErrorKind fallback_error_kind = MaterialErrorKind::None;
        float             fallback_marker_color[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

        /**
         * @brief 声明一条**配方级**纹理绑定：把语义名绑到一个已加载/待加载的纹理句柄。
         *
         * 这是纹理绑定的推荐写法 —— 纹理属于材质原型，不是每个实体的属性：
         *
         * @code
         *   const TextureHandle handle = textures.CreateTextureAsset(OS_TEXT("a.Tex2D"));
         *   recipe.AddTexture("base_color", handle, textures.ResolveTextureAsset(handle));
         * @endcode
         *
         * 句柄未就绪（`MetaOnly`/`Loading`）是合法状态：`TextureStreamingSystem` 会驱动加载，
         * 就绪度由 `PrimitiveState::CanRender` 门禁；`resource_id` 由借用资产的身份推出
         * （`texfile:` / `rtex:`，加载前后同一值），因此异步完成后无需改写配方。
         *
         * 实体级 `MaterialData::SetTextureResource` 同名绑定仍是**覆盖**（优先级更高），
         * 用于「同一配方下少数实体换图」。
         *
         * @param texture        **落库的跨帧身份**；配方不再保存裸指针
         * @param borrowed_asset 装配期临时借用，只用于推导 `resource_id` / `auto_mipmaps`
         *
         * @return false = 参数非法（空名 / 无效句柄 / 借用资产取不到来源身份）
         */
        bool AddTexture(const std::string &texture_name,
                        hgl::TextureHandle texture,
                        const hgl::scene::TextureAsset *borrowed_asset,
                        bool required = true,
                        uint32_t array_layer = 0);
    };

    inline ResolvedMaterialRenderState ResolveMaterialRenderState(
        const ResolvedMaterialRenderState &defaults,
        const MaterialRecipe &recipe) noexcept
    {
        ResolvedMaterialRenderState state = defaults;

        const MaterialRenderStateOverrides &overrides = recipe.render_state_overrides;
        if (overrides.has_alpha_test)
            state.alpha_test = overrides.alpha_test;
        if (overrides.has_alpha_cutoff)
            state.alpha_cutoff = overrides.alpha_cutoff;
        if (overrides.has_dither)
            state.dither = overrides.dither;

        // 管线配置是**局部覆盖**：掩码非空且非全字段 ⇒ 只盖已声明的字段；
        // 掩码为 0（C++ 直接赋值 / NormalizeRecipe 回写）或全字段 ⇒ 整份替换。
        if (overrides.pipeline_config_mask != 0
         && overrides.pipeline_config_mask != kMaterialPipelineAllFields)
            MergeMaterialPipelineConfig(state.pipeline_config,
                                        overrides.pipeline_config,
                                        overrides.pipeline_config_mask);
        else if (overrides.has_pipeline_config
              || overrides.pipeline_config != MaterialPipelineConfig{})
            state.pipeline_config = overrides.pipeline_config;

        return state;
    }

    inline ResolvedMaterialRenderState ResolveMaterialRenderState(
        const ResolvedMaterial &definition,
        const MaterialRecipe &recipe) noexcept
    {
        return ResolveMaterialRenderState(definition.default_render_state, recipe);
    }

    /** recipe 是否已经 Normalize（render_state_overrides 被写回为权威值）*/
    inline bool IsRecipeNormalized(const MaterialRecipe &recipe) noexcept
    {
        const auto &overrides = recipe.render_state_overrides;
        return overrides.has_alpha_test
            && overrides.has_alpha_cutoff
            && overrides.has_dither
            && overrides.has_pipeline_config;
    }

    /**
     * 从已 Normalize 的 recipe 重建解析后的渲染状态；**未归一化 ⇒ false**（S4b/D4）。
     *
     * 不静默给值：未归一化时拷出来的是结构体默认值（如 alpha_cutoff 0.5 / cull BACK），
     * 与作者定义的默认值可能不同 ⇒ 那是**错值**，比显式失败难查得多。
     * 调用方负责报错（管线创建侧沿用既有文案 + 返回 nullptr）；本口只回答「可不可用」。
     *
     * NormalizeRecipe 会把 ResolveMaterialRenderState 的结果写回
     * render_state_overrides（has_* 全 true），此后 definition 不再参与 ——
     * 本函数与 ResolveMaterialRenderState(definition, normalized_recipe) 等价，
     * 供管线创建侧使用，避免为取渲染状态反查材质定义。
     */
    inline bool TryGetNormalizedRecipeRenderState(
        const MaterialRecipe &recipe,
        ResolvedMaterialRenderState &out_state) noexcept
    {
        if (!IsRecipeNormalized(recipe))
            return false;

        const MaterialRenderStateOverrides &overrides = recipe.render_state_overrides;

        ResolvedMaterialRenderState state{};
        state.alpha_test = overrides.alpha_test;
        state.alpha_cutoff = overrides.alpha_cutoff;
        state.dither = overrides.dither;
        state.pipeline_config = overrides.pipeline_config;
        out_state = state;
        return true;
    }

    inline ::hgl::scene::GlobalSSBOType ResolveRecipeSSBOType(
        const MaterialRecipe &recipe,
        const ::hgl::scene::GlobalSSBOType authored_type) noexcept
    {
        if (authored_type != ::hgl::scene::GlobalSSBOType::PBRSurface)
            return authored_type;

        if (recipe.material_ssbo_binding.IsValid())
            return recipe.material_ssbo_binding.ssbo_type;

        return authored_type;
    }

    // 纹理绑定 upsert：texture_name 已存在则原位更新，否则追加。
    // `texture` 有效时同时记录配方级句柄（identity 由调用方保证与 `resource_id` 一致）。
    inline bool UpsertRecipeTextureBinding(MaterialRecipe &recipe,
                                           const std::string &texture_name,
                                           const std::string &resource_id,
                                           const bool required,
                                           const uint32_t array_layer = 0,
                                           const hgl::TextureHandle texture = {},
                                           const bool auto_mipmaps = false)
    {
        if (texture_name.empty())
            return false;

        for (auto &binding : recipe.textures)
        {
            if (binding.texture_name != texture_name)
                continue;

            binding.resource_id = resource_id;
            binding.array_layer = array_layer;
            binding.required = required;
            binding.auto_mipmaps = auto_mipmaps;

            if (texture.IsValid())
                binding.texture = texture;

            return true;
        }

        RecipeTextureBinding binding{};
        binding.texture_name = texture_name;
        binding.resource_id = resource_id;
        binding.array_layer = array_layer;
        binding.required = required;
        binding.texture = texture;
        binding.auto_mipmaps = auto_mipmaps;
        recipe.textures.emplace_back(std::move(binding));
        return true;
    }

    inline bool MaterialRecipe::AddTexture(const std::string &texture_name,
                                           const hgl::TextureHandle texture,
                                           const hgl::scene::TextureAsset *borrowed_asset,
                                           const bool required,
                                           const uint32_t array_layer)
    {
        // 句柄是跨帧身份；借用资产只用来推导身份，**不落库**。
        if (!texture.IsValid() || !borrowed_asset)
            return false;

        // 身份来自句柄的来源（文件路径 / RT 目标+附件 / 包装纹理的纹理 ID），加载前后一致。
        const U8String resource_id = borrowed_asset->GetResourceId();

        if (resource_id.IsEmpty())
            return false;

        return UpsertRecipeTextureBinding(
            *this,
            texture_name,
            std::string(reinterpret_cast<const char *>(resource_id.c_str()), resource_id.Length()),
            required,
            array_layer,
            texture,
            borrowed_asset->GetAutoMipmaps());
    }

    /**
     * 资源级材质错误判据（A7c）：材质定义声明了 `required` 纹理，但配方里没有实际资源。
     *
     * 判据**双向**（任一命中即错误）：
     *   1. 定义侧声明 `required` 的每个纹理名，配方里必须有绑定且 resource_id 非空；
     *   2. 配方侧自身标了 `required` 的绑定，其 resource_id 必须非空。
     *
     * **不在本函数判定**的纹理错误（仍属硬错误 ⇒ 图元剔除，不走回退）：
     * 纹理名非法 / 重复绑定 / 未声明的绑定 / 数组层错用 —— 那是作者写坏了 key，
     * 无法猜测意图；而「声明 required 却没给纹理」是**缺内容**，读者需要看见。
     *
     * 用量：数据层（`MaterialData::BuildResolvedRecipe`）在 NormalizeRecipe 之后调用，
     * 命中即 `BuildFallbackMaterialRecipe` 换成错误棋盘格（标记色青）。
     */
    inline MaterialErrorKind ClassifyMaterialResourceError(
        const ResolvedMaterial &definition,
        const MaterialRecipe &recipe) noexcept
    {
        for (const auto &declaration : definition.texture_declarations)
        {
            if (!declaration.required)
                continue;

            bool bound = false;

            for (const auto &binding : recipe.textures)
            {
                if (binding.texture_name != declaration.name)
                    continue;

                bound = !binding.resource_id.empty();
                break;
            }

            if (!bound)
                return MaterialErrorKind::MissingTextureResource;
        }

        for (const auto &binding : recipe.textures)
        {
            if (binding.required && binding.resource_id.empty())
                return MaterialErrorKind::MissingTextureResource;
        }

        return MaterialErrorKind::None;
    }

    // ─────────────────────────────────────────────────────────────
    // 顶点语义需求判据（材质侧，单一口径）
    //
    // 这些谓词被三处共用，口径必须只有一份：
    //   · 程序构建侧（`MaterialProgramAssembler::PrepareResolvedDefinition`）—— 决定发射
    //     顶点法线还是面法线降级；
    //   · ECS 渲染层（`RenderCollectSystem`）—— 判定几何顶点格式错配（回退棋盘格）；
    //   · 契约测试（`TestRenderStrategyTable`）—— 钉住语义边界。
    // ─────────────────────────────────────────────────────────────

    /// 定义是否声明了某条顶点语义需求（`requirements = [...]` 里的项）。
    inline bool HasMaterialVertexSemanticRequirement(
        const ResolvedMaterial &definition,
        const ::hgl::render::VertexSemantic semantic) noexcept
    {
        for (int i = 0; i < definition.vertex_semantic_requirements.GetCount(); ++i)
        {
            if (GetVertexSemanticFromGlslModuleSemantic(
                    definition.vertex_semantic_requirements[i].semantic)
                == semantic)
                return true;
        }
        return false;
    }

    /**
     * 某条顶点语义需求是否被**当前 varying 配置**真正需要。
     *
     * 用途：把「领域契约要求什么」与「这份材质实际发什么」取交集。领域契约的
     * 语义位是**超集**（同一领域里不同材质可以只用到其中一部分），所以推导出来的
     * 需求必须先过这一层，否则一个不发 `emit_world_normal` 的 `StandardOpaque`
     * 材质会被强行要求顶点法线属性 —— 领域契约的过度收紧。
     *
     * 语义真源只此一份：程序构建侧的深度 pass 重过滤与材质解析期的推导都调它。
     * `default: true` 是刻意的：语义表里没有对应 varying 开关的项（`Size` / `AO` /
     * `Rotation`）既然被领域契约要求了，就不该被静默丢掉。
     */
    inline bool IsMaterialVertexSemanticRequiredForVarying(
        const ::hgl::render::VertexSemantic semantic,
        const MaterialVertexVaryingConfig &varying) noexcept
    {
        switch (semantic)
        {
        case ::hgl::render::VertexSemantic::Position:   return true;
        case ::hgl::render::VertexSemantic::Normal:     return varying.emit_world_normal;
        case ::hgl::render::VertexSemantic::Tangent:
        case ::hgl::render::VertexSemantic::Bitangent:  return false;
        case ::hgl::render::VertexSemantic::TexCoord:   return varying.emit_uv0;
        case ::hgl::render::VertexSemantic::Color:      return varying.emit_vertex_color
                                             || varying.emit_vertex_color_from_palette;
        case ::hgl::render::VertexSemantic::Luminance:  return varying.emit_luminance;
        case ::hgl::render::VertexSemantic::TransformID:return varying.use_transform_id_attr;
        default:                         return true;
        }
    }

    /**
     * 定义是否**容忍**面法线兜底（`normal_mode = "OptionalFaceFallback"`）。
     *
     * 容忍者（`builtin/checkerboard_3d` / `builtin/error_checkerboard_3d`）自带
     * `cross(dFdx,dFdy)` 分支 ⇒ **缺顶点法线不是错误**，它们必须能在任何几何上画出来。
     */
    inline bool MaterialToleratesFaceNormalFallback(
        const ResolvedMaterial &definition) noexcept
    {
        return definition.vertex_normal_mode
            == MaterialVertexNormalMode::OptionalFaceFallback;
    }

    /**
     * 定义是否**必须要顶点法线**（缺了就是几何错配）。
     *
     * 判据：不容忍面法线兜底，**且**要法线光照 —— 声明了 Normal/Tangent/Bitangent
     * 任一语义，或挂了法线贴图模块（`ntb_module_name`）。
     *
     * 为什么不看 `normal_mode`：StandardOpaque 领域的规范 `normal_mode` 是 `None`，
     * 却声明了 `Normal` + `ntb_tangent_vbo_normalmap` ⇒ 它缺顶点法线时 `stream_ntb*.glsl`
     * 会从没上传的 SSBO 槽读垃圾值（画面随机明暗，比没光更坏）。
     */
    inline bool MaterialRequiresVertexNormal(
        const ResolvedMaterial &definition) noexcept
    {
        if (MaterialToleratesFaceNormalFallback(definition))
            return false;

        if (definition.ntb_module_name && *definition.ntb_module_name)
            return true;

        return HasMaterialVertexSemanticRequirement(definition, ::hgl::render::VertexSemantic::Normal)
            || HasMaterialVertexSemanticRequirement(definition, ::hgl::render::VertexSemantic::Tangent)
            || HasMaterialVertexSemanticRequirement(definition, ::hgl::render::VertexSemantic::Bitangent);
    }

    /// 定义是否**要法线光照**（含容忍面法线兜底者）：决定要不要输出世界法线 varying。
    /// `= 必须要顶点法线 ∨ 容忍面法线兜底`（后者也要 `si.worldNormal` 有个确定来源）。
    inline bool MaterialWantsNormalLighting(
        const ResolvedMaterial &definition) noexcept
    {
        return MaterialRequiresVertexNormal(definition)
            || MaterialToleratesFaceNormalFallback(definition);
    }

    /// 定义是否**要纹理坐标**（声明了 `UV0` 需求）。缺 UV 时贴图会按垃圾 UV 采样。
    inline bool MaterialRequiresTextureCoordinate(
        const ResolvedMaterial &definition) noexcept
    {
        return HasMaterialVertexSemanticRequirement(definition, ::hgl::render::VertexSemantic::TexCoord);
    }

    // ─────────────────────────────────────────────────────────────
    // 几何级材质错误判据（A7d）：**合法**定义 + **合法**配方，但几何顶点格式对不上需求。
    //
    // 事实由调用方从 `GeometryVertexFormat` 采集（本文件不认识 Vulkan 顶点格式）：
    // ECS 渲染层在 `RenderCollectSystem::BuildResolvedRecipe` 采集。
    // ─────────────────────────────────────────────────────────────
    struct MaterialGeometryFacts
    {
        bool has_geometry_format = false;   ///< false = 不知道顶点格式 ⇒ 不判定（宁可不报）
        bool has_vertex_normal   = false;   ///< 顶点格式含 Normal 语义
        bool has_texture_coord   = false;   ///< 顶点格式含 TexCoord 语义
    };

    /**
     * 判据顺序 = 严重度顺序：法线错配优先于 UV 错配（缺法线会连光照都不可信）。
     * 两者都命中只报第一个（一个图元一条标记色，颜色不可叠加）。
     *
     * 不在本函数判定：宏/着色器级别的缺失（纹理名非法、绑定重复等）—— 那些是硬错误，
     * 图元剔除，见 `ValidateMaterialRecipeForRuntime`。
     */
    inline MaterialErrorKind ClassifyMaterialGeometryError(
        const ResolvedMaterial &definition,
        const MaterialGeometryFacts &facts) noexcept
    {
        if (!facts.has_geometry_format)
            return MaterialErrorKind::None;

        if (!facts.has_vertex_normal && MaterialRequiresVertexNormal(definition))
            return MaterialErrorKind::MissingVertexNormal;

        if (!facts.has_texture_coord && MaterialRequiresTextureCoordinate(definition))
            return MaterialErrorKind::MissingTextureUV;

        return MaterialErrorKind::None;
    }

    inline uint64_t HashMaterialRecipe(const MaterialRecipe &recipe) noexcept
    {
        hgl::hash::FNV1aHasher64 h;

        h << recipe.recipe_name
          << static_cast<uint32_t>(recipe.domain)
          << recipe.surface_module_name;

        // 采样器 / 宏覆盖会改变发射出的 GLSL（`#define XSampler 1u`）⇒ 属于变体身份。
        h << recipe.has_sampler_names
          << static_cast<uint32_t>(recipe.sampler_names.size());
        for (const std::string &name : recipe.sampler_names)
            h << name;

        h << recipe.has_compile_defines
          << static_cast<uint32_t>(recipe.compile_defines.size());
        for (const std::string &define : recipe.compile_defines)
            h << define;

        h << recipe.vertex_node_config
          << recipe.render_state_overrides.has_alpha_test
          << recipe.render_state_overrides.alpha_test
          << recipe.render_state_overrides.has_alpha_cutoff
          << recipe.render_state_overrides.alpha_cutoff
          << recipe.render_state_overrides.has_dither
          << recipe.render_state_overrides.dither
          << recipe.render_state_overrides.has_pipeline_config
          << HashMaterialPipelineConfig(recipe.render_state_overrides.pipeline_config);

        const uint32_t texture_count = static_cast<uint32_t>(recipe.textures.size());
        h << texture_count;
        for (const auto &texture : recipe.textures)
        {
            h << texture.texture_name
              << texture.resource_id;
            h << texture.array_layer
              << texture.required;
        }

        const uint32_t ssbo_asset_count =
            recipe.material_ssbo_binding.IsValid() ? 1u : 0u;
        h << ssbo_asset_count;
        if (ssbo_asset_count != 0)
        {
            h << recipe.material_ssbo_binding.ssbo_type
              << recipe.material_ssbo_binding.ssbo_id;
        }

        // A7b：回退（错误）材质的种类与根颜色属于配方身份 —— 多个错误种类可能落到
        // **同一个**保底定义（builtin/pure_color），只按定义 ID 去重会让两种错误的
        // 运行时行互认（颜色串味）。data_index 不在本哈希内（见上），故种类必须显式入哈希。
        h << static_cast<uint32_t>(recipe.fallback_error_kind);
        for (uint32_t i = 0; i < 4; ++i)
            h << recipe.fallback_marker_color[i];

        return h;
    }

    /**
     * 着色器**变体**键 —— 与实例键 HashMaterialRecipe 分工不同，两者不可互换。
     *
     *  · HashMaterialRecipe            = 材质**实例行**身份（贴图、SSBO 行、回退标记色
     *                                    全都算）。换张贴图必须换行，所以这些字段必须在内。
     *  · HashMaterialRecipeShaderVariant = 材质**着色器变体**身份（只有会改变发射出的
     *                                    GLSL 字节的字段）。换张贴图 / 只改剔除模式
     *                                    **不得**换变体。
     *
     * 判据只有一条：该字段是否改变 GLSL 文本或 stage 接口。`src/MtlShaderBuild` 里真正
     * 被消费的配方字段只有（见 MaterialProgramAssembler::ResolvePurposeAndCoverage、
     * BuildMaterialCoverageContract、ResolveMaterialVertexNodeConfig）：
     *   · coverage：alpha_test / alpha_cutoff / dither（宏 + varying 需求 + 模板路由）
     *   · alpha_blend（决定片元是否写出 alpha —— plan.alpha_to_output）
     *   · vertex_node_config
     * 合成领域身份由调用方折叠，这里不重复。
     *
     * 一律**不进**变体键的字段及理由：
     *   · recipe_name / 贴图 resource_id、array_layer / SSBO 行绑定
     *     —— 改的是描述符绑定与运行时材质行，不是 SPV；
     *   · pipeline_config 的纯 PSO 字段（cull/depth/blend factor/line width/
     *     overlay/wireframe）—— 改的是 VkPipeline，不是 SPV；
     *   · fallback_error_kind / fallback_marker_color —— 经材质数据行下发，不是源码常量。
     *
     * 反面代价（这就是 Stage 1 缺陷 #1/#3 的根因）：这些字段若被误判进变体键，
     * 同一条 program_link 会在烘焙清单里分裂成多条 lookup_key —— 烘焙期只触碰到
     * 其中一条，发行期用另一条查表即 miss，表现为「发行版少了某一批材质」。
     *
     * resolved_state 必须是 ResolveMaterialRenderState(definition, recipe) 的结果，
     * 不能由 recipe.render_state_overrides 直接读 —— 未归一化的配方靠 definition
     * 的默认值补足。
     */
    inline uint64_t HashMaterialRecipeShaderVariant(
        const MaterialRecipe &recipe,
        const ResolvedMaterialRenderState &resolved_state) noexcept
    {
        hgl::hash::FNV1aHasher64 h;

        h << recipe.vertex_node_config;

        // 配方级覆盖直接生成 `#define <name>Sampler <idx>u` / `#define <X>` ⇒ 改变 GLSL 文本。
        h << recipe.has_sampler_names
          << static_cast<uint32_t>(recipe.sampler_names.size());
        for (const std::string &name : recipe.sampler_names)
            h << name;

        h << recipe.has_compile_defines
          << static_cast<uint32_t>(recipe.compile_defines.size());
        for (const std::string &define : recipe.compile_defines)
            h << define;

        h << resolved_state.alpha_test
          << resolved_state.alpha_cutoff
          << resolved_state.dither
          << resolved_state.pipeline_config.alpha_blend;

        // 默认值不参与哈希以保持既有烘焙键稳定；显式特殊拓扑（如粒子 quad）必须区分变体。
        if (recipe.mesh_shader_mode != MeshShaderMode::VertexPassthrough)
            h << static_cast<uint32_t>(recipe.mesh_shader_mode);

        return h;
    }

}

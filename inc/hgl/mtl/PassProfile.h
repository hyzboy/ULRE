#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/render/contracts/ShaderStageDef.h>
#include <hgl/type/String.h>
#include <hgl/util/hash/FNV1a.h>

namespace hgl::mtl
{
    class GlslModuleRegistry;
    // 仅作指针参数使用；完整定义见 ShaderCodeResourceManifest.h。
    // 不可在此 include——该头经 GlslModule.h 反向依赖本文件，会形成环。
    struct ShaderCodeResourceManifest;

    enum class PassProfileID : uint8
    {
        Unknown = 0,
        ForwardLitShadowedAO,
        ForwardLitShadowedIdentityAO,
        ForwardLitUnshadowedAO,
        ForwardUnlit,
        ShadowCasterOpaque,
        ShadowCasterMasked,
        Sky
    };

    enum class ShaderModuleSlotRole : uint8
    {
        Unknown = 0,
        SurfaceProvider,
        /// 直接光 — 漫反射项（`vec3 EvalDiffuseLight(LightingInput)`）。
        /// 与 SpecularLightProvider 是两条独立轴：写实高光可以配卡通漫反射，
        /// “无漫反射”也只是把实现换成 diffuse_none。
        DiffuseLightProvider,
        /// 直接光 — 高光项（`vec3 EvalSpecularLight(LightingInput)`）。
        SpecularLightProvider,
        ShadowProvider,
        AmbientLightProvider,
        AmbientOcclusionProvider,
        LightingModel,
        OutputPolicy,
        MaterialSourceProvider,
        NTBProvider,
        /// 天光数据源（如 module/provider/sky/sky_atmosphere.glsl）。
        /// 与 AmbientLightProvider 是两条独立数据链：Ambient 承担间接光
        /// （indirect_sky_ambient），天光提供太阳方向与大气参数，被
        /// ambient 模块与 sky surface 共同消费，故不能复用同一 slot。
        SkyProvider,
        /// 高级直接光 — 清漆层（`vec3 EvalClearCoatLight(LightingInput)`）。
        /// 基线 = clearcoat_light_none（恒 0），Filament 实现 = clearcoat_light_ggx。
        ClearCoatLightProvider,
        /// 高级直接光 — 绒面（`vec3 EvalSheenLight(LightingInput)`）。
        SheenLightProvider,
        /// 高级直接光 — 简易次表面（`vec3 EvalSubsurfaceLight(LightingInput)`）。
        SubsurfaceLightProvider,

        /// 哨兵：合法 role 个数。ParseSlotRole() 等遍历以它为上界——
        /// 新增 role 时插在本项之前即可，不必再改遍历代码。
        SlotRoleCount
    };

    // ForwardLit profile（9 个 scene 模块）+ MaterialSource + NTB = 11，
    // 高级直接光三槽（clearcoat/sheen/subsurface）再 +3 = 14，
    // 留 2 个余量，避免 AddModuleRoot() 静默失败（其返回值在 profile
    // 构造处未被检查）。直接光已拆成 diffuse/specular 两个槽（10 → 11）。
    constexpr uint32 MaxPassProfileModuleRoots = 16;

    struct PassProfileModuleRoot
    {
        ShaderModuleSlotRole role = ShaderModuleSlotRole::Unknown;
        AnsiString module_name;
        AnsiString include_path;
    };

    // 形状/内容契约（阶段 4 调研结论，勿再试图"收敛"掉）：
    // 生产请求的**槽角色集合**恒等于 FindPassProfile 模板表：请求只能由
    // ScenePassProfileResolver 的 4 个工厂构造（ecs 的 text/line 管线直接复用
    // ForwardUnlit 工厂），provider 名经 MaterialResolver 的追加逻辑填入。
    // 但**槽内模块名是有意动态的**——MaterialSourceProvider / NTBProvider /
    // AmbientLightProvider / Sky 的 SurfaceProvider 按材质定义替换实现，
    // 且 ShadowCasterOpaque 的 MaterialSourceProvider 是显式 optional 槽。
    // 因此下面的两级校验不可互相替代：
    //   数据面重载只校验基础字段与形状（Stage/Version/Unexpected/
    //   Duplicate/MissingRequired 等）；
    //   registry 重载（PassProfileResolve.cpp）校验内容（模块注册、include
    //   路径、依赖图、capability 闭合），与槽形状无关，删不掉。
    struct PassProfileRequest
    {
        PassProfileID profile_id = PassProfileID::Unknown;
        ::hgl::render::ShaderStage stage = ::hgl::render::ShaderStage::Fragment;
        uint32 profile_version = 0;
        PassProfileModuleRoot module_roots[
            MaxPassProfileModuleRoots]{};
        uint32 module_root_count = 0;

        bool AddModuleRoot(
            ShaderModuleSlotRole role,
            const AnsiString &module_name) noexcept;

        const PassProfileModuleRoot *FindModuleRoot(
            ShaderModuleSlotRole role) const noexcept;

        uint64 GetHash() const noexcept;
    };

    struct PassProfileSlot
    {
        ShaderModuleSlotRole role = ShaderModuleSlotRole::Unknown;
        bool required = true;
    };

    struct PassProfileDefinition
    {
        PassProfileID id = PassProfileID::Unknown;
        const char *name = nullptr;
        ::hgl::render::ShaderStage stage = ::hgl::render::ShaderStage::Fragment;
        uint32 version = 0;

        /// slots 的数组顺序即 fragment 模块的 #include 排列顺序，领域主着色器
        /// 按此顺序 include（见 ShaderLibrary/domain/）。
        /// 重排会改变生成的 GLSL 文本 → program hash 变化 → SPV 缓存失效。
        ///
        /// 硬约束：SurfaceProvider 必须排在 MaterialSourceProvider 与
        /// NTBProvider 之后——module/provider/surface/surface_material.glsl 直接调用
        /// EvalMaterialSource / EvalMaterialAlpha / GetNTB，GLSL 要求被调函数
        /// 先于调用点声明。
        ///
        /// 若某模板声明了但并不 include 某个 slot（当前仅 ShadowCaster 的
        /// OutputPolicy：WriteMaterialOutput 由模板内联生成），该 slot 排在
        /// 数组末尾并在定义处注明。Sky 曾同样声明 OutputPolicy，已在收声明闭包
        /// 过近似时整删——声明一个永不发射的模块只会让声明键跟着无关文件失效。
        const PassProfileSlot *slots = nullptr;
        uint32 slot_count = 0;
    };

    enum class PassProfileValidationError : uint8
    {
        None = 0,
        UnknownTemplate,
        StageMismatch,
        VersionMismatch,
        EmptyModuleRoot,
        UnknownSlotRole,
        UnexpectedSlotRole,
        DuplicateSlotRole,
        MissingRequiredSlot
        ,ModuleNotFound
        ,ModuleSlotMismatch
        ,MissingModuleCapability
        ,ModuleGraphInvalid
        ,ModuleSourceMissing
        ,IncludePathNotFound
        ,IncludePathNameMismatch
    };

    struct PassProfileValidationDiagnostic
    {
        PassProfileValidationError error =
            PassProfileValidationError::None;
        PassProfileID profile_id = PassProfileID::Unknown;
        ShaderModuleSlotRole role = ShaderModuleSlotRole::Unknown;
        AnsiString module_name;
        AnsiString include_path;
        AnsiString expected_include_path;
    };

    const char *GetPassProfileName(PassProfileID id) noexcept;

    const char *GetShaderModuleSlotRoleName(ShaderModuleSlotRole role) noexcept;
    const char *GetPassProfileValidationErrorName(
        PassProfileValidationError error) noexcept;

    const PassProfileDefinition *FindPassProfile(
        PassProfileID id) noexcept;

    bool ValidatePassProfileRequest(
        const PassProfileRequest &request,
        PassProfileValidationDiagnostic &out_diagnostic) noexcept;

    /// 校验渲染模板请求（含模块图与能力闭合）。
    ///
    /// out_manifest 可选：校验过程必须构建整张模块依赖图，调用方（如
    /// ResolvePassProfile）若同样需要该 manifest，可传入以避免重复构建。
    bool ValidatePassProfileRequest(
        const PassProfileRequest &request,
        const GlslModuleRegistry &module_registry,
        PassProfileValidationDiagnostic &out_diagnostic,
        ShaderCodeResourceManifest *out_manifest = nullptr) noexcept;

}

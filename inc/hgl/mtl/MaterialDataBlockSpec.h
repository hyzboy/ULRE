#pragma once

#include <hgl/CoreType.h>
#include <hgl/asset/AssetAnnotation.h>
#include <hgl/color/Color4f.h>
#include <hgl/serialize/EnumMeta.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

/**
 * 材质数据块规约（`*.material_data.toml` 的字段契约真源）。
 *
 * 数据块把「一堆材质内容行」变成可授权文件：
 *
 * ```toml
 * schema = 1
 * id     = "0190f2c1000070008000000000000001" # 可选；重命名后保持不变
 * name   = "PBRSpheresGrid"
 * target = "PBRSurface"        # 逻辑内容目标，决定哪些字段有意义
 *
 * [[rows]]
 * base_color = [0.35, 0.62, 0.31, 1.0]
 * metallic   = 0.0
 * roughness  = 0.05
 * ```
 *
 * ── 描述与 Scene 物理解耦 ────────────────────────────────────────────────────
 *
 * 本头只描述**逻辑内容目标**与行数据，不引用 Scene 物理池类型、SSBO 行号、
 * `GlobalSSBOBinding`、物理行宽或打包布局。`MaterialDataBlockTarget` 的枚举值
 * 与历史 `scene::GlobalSSBOType` 的四项保持一致（1..4），因此旧 `.material_data.fb`
 * 中按整数保存的 target 与历史文件语义不变；目标到物理池、行结构字节、MDB1
 * 二进制编码与打包全部由 Scene 的 `MaterialDataBlockPacking` 负责。
 *
 * GPU 侧有四套内容行（`PBRSurfaceRow` 32B / `EmissiveSurfaceRow` 16B /
 * `TransmissionSurfaceRow` 16B / `PBRAdvancedSurfaceRow` 64B），授权侧仍只用一个
 * 超集结构 `MaterialDataRowSpec`：`target` 决定哪些键有意义，其余键写给本 target
 * 用不到的行会被当作错误拒绝（`MaterialDataBlockFile.cpp` 的
 * `ValidateRowKeysForTarget`），不会被静默忽略。
 *
 * 注意 `trans_color` / `sheen_color` 在授权侧是 `Color4f`（可读、可写 0..1），
 * 物理侧是 `packUnorm4x8()` 打包后的 `uint32`。授权形态与物理形态的转换归 Scene
 * 打包层，不在规约里表达；运行期行号也不得写入文件。
 *
 * 生成器：`src/Tools/AssetGen/asset_gen.py`（`[group.MaterialDataBlock]`）。
 */

namespace hgl::mtl
{
    /// 与历史 `GlobalSSBOType` 的四个材质内容行数值保持逐值一致（旧 .fb 兼容）。
    enum class MaterialDataBlockTarget : uint8_t
    {
        PBRSurface           = 1,
        EmissiveSurface      = 2,
        TransmissionSurface  = 3,
        PBRAdvancedSurface   = 4,
    };

    /// 单个块的**逻辑行数上限**（与池容量无关，只挡住失控文件）。
    inline constexpr uint32 kMaterialDataBlockMaxRows = 1u << 16;

    /// PBR / PBRAdvanced 物理行共享的缺省值（物理行结构与打包字节统一引用此口径）。
    inline constexpr float kDefaultLitMaterialNormalStrength = 0.35f;
    inline constexpr float kDefaultLitMaterialFresnel = 0.04f;

    inline constexpr bool IsMaterialDataBlockTarget(const MaterialDataBlockTarget target) noexcept
    {
        switch (target)
        {
        case MaterialDataBlockTarget::PBRSurface:
        case MaterialDataBlockTarget::EmissiveSurface:
        case MaterialDataBlockTarget::TransmissionSurface:
        case MaterialDataBlockTarget::PBRAdvancedSurface:
            return true;
        default:
            return false;
        }
    }

    /**
     * 一行材质数据的**授权形态**（四种内容行的并集）。
     *
     * 缺省值与 `PBRSurfaceRow` / `EmissiveSurfaceRow` / `TransmissionSurfaceRow` /
     * `PBRAdvancedSurfaceRow` 的类内缺省值保持一致：文件里不写的键，落到 GPU 上
     * 必须与 C++ 直接构造该行得到的字节完全相同。
     */
    struct HGL_ASSET_STRUCT MaterialDataRowSpec
    {
        // ── PBRSurface 专用 ────────────────────────────────────────────────
        HGL_PROPERTY(EditAnywhere, Category = "PBR")
        Color4f base_color   = Color4f(1.0f);                        ///<基础颜色

        HGL_PROPERTY(EditAnywhere, Category = "PBR")
        float   metallic     = 0.0f;                                 ///<金属度

        HGL_PROPERTY(EditAnywhere, Category = "PBR")
        float   roughness    = 1.0f;                                 ///<粗糙度

        HGL_PROPERTY(EditAnywhere, Category = "PBR")
        float   normal_scale = kDefaultLitMaterialNormalStrength;    ///<法线强度

        HGL_PROPERTY(EditAnywhere, Category = "PBR")
        float   fresnel      = kDefaultLitMaterialFresnel;           ///<菲涅尔

        // ── EmissiveSurface 专用 ──────────────────────────────────────────
        HGL_PROPERTY(EditAnywhere, Category = "Emissive")
        Color4f color        = Color4f(1.0f);                        ///<自发光颜色

        // ── TransmissionSurface 专用 ──────────────────────────────────────
        HGL_PROPERTY(EditAnywhere, Category = "Transmission")
        Color4f trans_color  = Color4f(1.0f);                        ///<透射色（Scene 打包时编码为 unorm4x8）

        // ── PBRAdvancedSurface 专用（Filament 高级材质扩展）───────────────
        HGL_PROPERTY(EditAnywhere, Category = "PBRAdvanced")
        float   clearcoat    = 0.0f;                                 ///<清漆强度

        HGL_PROPERTY(EditAnywhere, Category = "PBRAdvanced")
        float   clearcoat_roughness = 0.0f;                          ///<清漆层粗糙度

        HGL_PROPERTY(EditAnywhere, Category = "PBRAdvanced")
        Color4f sheen_color  = Color4f(0.0f, 0.0f, 0.0f, 0.0f);      ///<绒毛色（Scene 打包时编码为 unorm4x8，默认全 0 禁用）

        HGL_PROPERTY(EditAnywhere, Category = "PBRAdvanced")
        float   sheen_roughness     = 0.0f;                          ///<绒毛粗糙度

        HGL_PROPERTY(EditAnywhere, Category = "PBRAdvanced")
        float   anisotropy          = 0.0f;                          ///<各向异性强度

        HGL_PROPERTY(EditAnywhere, Category = "PBRAdvanced")
        float   subsurface_power    = 0.0f;                          ///<次表面 wrap 权重（0 = 关闭）

        HGL_PROPERTY(EditAnywhere, Category = "PBRAdvanced")
        float   thickness           = 0.0f;                          ///<厚度（背光穿透衰减）
    };

    /**
     * 一个完整的数据块：**同一种**逻辑内容行的定长序列。
     *
     * `target` 只能是四个逻辑内容目标之一；运行期池、行号、`GlobalSSBOBinding`、
     * 物理行宽/字节打包均不属于本描述。
     */
    struct HGL_ASSET_STRUCT MaterialDataBlockSpec
    {
        HGL_PROPERTY(EditAnywhere, Category = "Block")
        uint32 schema = 1;                                          ///<结构版本，只接受 1

        HGL_PROPERTY(EditAnywhere, Category = "Block")
        AnsiString name;                                            ///<块名（注册表去重 / 诊断）

        HGL_PROPERTY(EditAnywhere, Category = "Block")
        MaterialDataBlockTarget target = MaterialDataBlockTarget::PBRSurface;  ///<逻辑内容目标（决定哪些字段有意义）

        HGL_PROPERTY(EditAnywhere, Category = "Block")
        ValueArray<MaterialDataRowSpec> rows;                       ///<行数据（顺序即文件内行序）

        HGL_PROPERTY(EditAnywhere, Category = "Block")
        AnsiString id;                                              ///<持久资产身份；旧资产可以为空
    };
}//namespace hgl::mtl

// ── 枚举登记（拼写与 GUI 说明的唯一真源）─────────────────────────────────────

HGL_ENUM_BEGIN(hgl::mtl::MaterialDataBlockTarget)
    HGL_ENUM_ITEM(PBRSurface,          "PBR 表面材质内容行")
    HGL_ENUM_ITEM(EmissiveSurface,     "自发光表面材质内容行")
    HGL_ENUM_ITEM(TransmissionSurface, "透射表面材质内容行")
    HGL_ENUM_ITEM(PBRAdvancedSurface,  "PBR 高级材质内容行")
HGL_ENUM_END(hgl::mtl::MaterialDataBlockTarget)

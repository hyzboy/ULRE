#pragma once

#include <hgl/mtl/MaterialDataBlockSpec.h>
#include <hgl/type/String.h>

/**
 * 材质数据块的**描述文件层**：TOML 授权文本 ⇄ 逻辑描述（`MaterialDataBlockSpec`）。
 *
 * 与 `MaterialRecipeFile.h` 的分工一致：
 *
 * · 字段抽取全部交给生成的 `StructSerializer<MaterialDataBlockSpec>`；
 * · 本层只做跨字段校验（schema 版本、target 必须是四个逻辑内容目标之一、
 *   本 target 用不到的键必须报错、行数上限）。
 *
 * 物理行宽、Scene 全局池类型、物理行字节打包与 `MDB1` 二进制形态不在此层：
 * 它们属于 Scene（`hgl/scene/assets/MaterialDataBlockPacking.h`）。
 *
 * 需要 FlatBuffers 形态的工具走通用 `hgl::serialize` 后端序列化
 * `MaterialDataBlockSpec`（见 `MaterialDataBlockFlat.h`），与物理打包互不干扰。
 */

namespace hgl::mtl
{
    enum class MaterialDataBlockParseResult : uint8
    {
        Skipped = 0,    ///< 空内容（调用方按「没有文件」处理）
        OK,
        InvalidValue,   ///< 语法/取值/跨字段校验失败
        UnknownKey      ///< 键名不在 schema 里（或不属于本 target 的行类型）
    };

    struct MaterialDataBlockParseError
    {
        AnsiString table;
        AnsiString key;
        AnsiString value;
        AnsiString detail;
        int line = 0;

        bool IsEmpty() const noexcept
        {
            return line == 0 && table.IsEmpty() && key.IsEmpty()
                && value.IsEmpty() && detail.IsEmpty();
        }
    };

    /// 解析结果中的诊断上下文；逻辑规约本体通过 `out_spec` 单独交付。
    struct MaterialDataBlockFileData
    {
        MaterialDataBlockParseError parse_error;
    };

    const char *GetMaterialDataBlockParseResultName(
        MaterialDataBlockParseResult result) noexcept;

    /**
     * TOML 文本 → 逻辑描述（`MaterialDataBlockSpec`）。
     *
     * `out_spec` 非空时，仅在解析成功后回填授权形态；失败诊断写入
     * `out_data.parse_error`。不生成物理行、不接触 Scene 全局池。
     */
    MaterialDataBlockParseResult ParseMaterialDataBlockFile(
        const char *content,
        int content_size,
        MaterialDataBlockFileData &out_data,
        MaterialDataBlockSpec *out_spec = nullptr) noexcept;

    /**
     * 授权形态 → TOML 文本（**按 `target` 投影**）。
     *
     * `MaterialDataRowSpec` 是四种内容行的并集，通用 `SaveToTomlText` 会把并集
     * 字段一个不落地写出来（PBR 块也会带上 `trans_color`），这样的文本再读回来
     * 会被跨类型键校验拒绝。本入口负责把「不属于本 target 的键」滤掉，是
     * 「程序批量生成数据块并落盘」的唯一写出口，与读入口严格互逆。
     */
    bool WriteMaterialDataBlockToml(const MaterialDataBlockSpec &spec,
                                    AnsiString &out_text) noexcept;
}//namespace hgl::mtl

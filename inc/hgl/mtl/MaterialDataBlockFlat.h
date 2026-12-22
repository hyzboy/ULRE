#pragma once

#include <hgl/mtl/MaterialDataBlockSpec.h>
#include <hgl/asset/generated/MaterialDataBlockSerialize.gen.h>
#include <hgl/asset/AssetID.h>
#include <hgl/serialize/FlatCodec.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

/**
 * 材质数据块的 **FlatBuffers 描述形态**（工具/描述侧）。
 *
 * 只做「逻辑描述 `MaterialDataBlockSpec` ⇄ 值树 ⇄ FlatBuffers 缓冲」；
 * 物理行摊平与 MDB1 编码属于 Scene（`hgl/scene/assets/MaterialDataBlockPacking.h`）。
 *
 * 与 TOML 入口的语义差异（有意为之）：TOML 是人工书写，`ParseMaterialDataBlockFile`
 * 会把「本 target 用不到的键」当错误报出来；FlatBuffers 是程序产出，`MaterialDataRowSpec`
 * 的并集字段一律会出现在缓冲里，因此这里不做跨类型键校验——物理打包时只读
 * target 认的那几个字段，其余字段不问。
 *
 * 旧 `.material_data.fb` 的 target 以历史 `GlobalSSBOType` 数值（PBRSurface=1 /
 * EmissiveSurface=2 / TransmissionSurface=3 / PBRAdvancedSurface=4）保存；
 * `MaterialDataBlockTarget` 保持同一组数值，旧文件无需重烘即可解码。
 */
namespace hgl::mtl
{
    /**
     * @brief 授权描述 → FlatBuffers 缓冲（完整缓冲，含根偏移）。
     *
     * `target` 必须是四个逻辑内容目标之一；否则写出口直接拒绝。
     */
    inline bool EncodeMaterialDataBlockFlat(const MaterialDataBlockSpec &spec,
                                           ValueArray<uint8> &out_bytes,
                                           AnsiString *out_error = nullptr)
    {
        out_bytes.Clear();

        hgl::asset::AssetID id;
        if (!spec.id.IsEmpty() && !hgl::asset::AssetID::Parse(spec.id, id))
        {
            if (out_error)
                *out_error = "invalid material data block asset ID";
            return false;
        }

        if (!IsMaterialDataBlockTarget(spec.target))
        {
            if (out_error)
                *out_error = "target 不是内容行类型（无可摊平的行布局）";
            return false;
        }

        return hgl::serialize::fb::EncodeToFlatBuffers<MaterialDataBlockSpec>(
            out_bytes, spec, nullptr, out_error);
    }

    /**
     * @brief FlatBuffers 缓冲 → 授权描述（**先校验再解码**）。
     *
     * 外部来源（文件、网络、共享内存）一律走这条：校验失败时不碰 `out_spec`。
     */
    inline bool DecodeMaterialDataBlockFlat(const uint8 *data,
                                           uint64 size,
                                           MaterialDataBlockSpec &out_spec,
                                           AnsiString *out_error = nullptr)
    {
        out_spec = MaterialDataBlockSpec{};

        if (!data || size < hgl::serialize::kFlatBufferMinSize)
        {
            if (out_error)
                *out_error = "缓冲长度不足一个 FlatBuffers 根表";
            return false;
        }

        if (!hgl::serialize::fb::VerifyAndDecodeFlatBuffers<MaterialDataBlockSpec>(
                data, static_cast<size_t>(size), out_spec, nullptr, out_error))
            return false;

        hgl::asset::AssetID id;
        if (!out_spec.id.IsEmpty() && !hgl::asset::AssetID::Parse(out_spec.id, id))
        {
            if (out_error)
                *out_error = "invalid material data block asset ID";
            return false;
        }

        if (!IsMaterialDataBlockTarget(out_spec.target))
        {
            if (out_error)
                *out_error = "target 不是内容行类型（无可摊平的行布局）";
            return false;
        }

        return true;
    }
}//namespace hgl::mtl

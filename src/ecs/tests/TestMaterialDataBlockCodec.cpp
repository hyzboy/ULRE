// TestMaterialDataBlockCodec.cpp —— 材质数据块（`*.material_data.toml` / `MDB1` / `.fb`）的契约门禁：
//
//   1. 元数据接线：字段数、结构大小、`rows` 的 `struct_meta` 递归指向行规约；
//   2. 授权行 → 物理行：逐字节等于 `MaterialDataRows.h` 的结构体（含缺省值）；
//   3. 四类内容目标的行宽（PBR 32B / Emissive 16B / Transmission 16B / PBRAdvanced 64B）
//      与打包口径（`trans_color`/`sheen_color` 走 `packUnorm4x8`，保留位必须清零）；
//   4. 文本 → 规约 → 文本 往返后 payload 逐字节不变（往返不改变 GPU 字节）；
//      `.fb` 旧文件与配对 `.toml` 的目标/行数/物理字节一致；
//   5. `MDB1` 二进制往返 + 视图零拷贝（`rows` 指向调用方缓冲区内部）；
//   6. 二进制坏输入（magic / 版本 / 行宽 / 截断 / 行数）必须被拒绝；
//   7. 文本坏输入（非内容行 target / 缺 target / schema 不符 / 跨类型行键 / 空 rows）
//      必须报错而不是静默忽略；非法目标不能打包。
//
// 纯数据往返，不依赖设备 / 窗口，因此在 CI 里也能跑。
#include <hgl/asset/AssetObject.h>
#include <hgl/asset/AssetID.h>
#include <hgl/asset/generated/MaterialDataBlockMeta.gen.h>
#include <hgl/asset/generated/MaterialDataBlockSerialize.gen.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/mtl/MaterialDataBlockSpec.h>
#include <hgl/scene/assets/MaterialDataBlock.h>
#include <hgl/scene/assets/MaterialDataBlockPacking.h>
#include <hgl/scene/ssbo/MaterialDataRows.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/mtl/MaterialDataBlockFile.h>
#include <hgl/mtl/MaterialDataBlockFlat.h>
#include <hgl/serialize/Archive.h>
#include <hgl/serialize/TomlCodec.h>

#include <cstring>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::scene;
namespace codec = hgl::asset::generated;
namespace mtl = hgl::mtl;
namespace ssbo = hgl::scene::ssbo;

namespace
{
    int g_failed = 0;

    void Check(const bool condition, const char *what)
    {
        if (condition)
            return;

        GLogError(u8"TestMaterialDataBlockCodec 失败: %s", what);
        ++g_failed;
    }

    bool ParseSpec(const char *text,
                   mtl::MaterialDataBlockSpec &out_spec,
                   mtl::MaterialDataBlockFileData *out_diag = nullptr)
    {
        mtl::MaterialDataBlockFileData local;
        mtl::MaterialDataBlockFileData &diag = out_diag ? *out_diag : local;
        const auto size = static_cast<int>(strlen(text));
        return mtl::ParseMaterialDataBlockFile(text, size, diag, &out_spec)
            == mtl::MaterialDataBlockParseResult::OK;
    }

    bool ParseBlock(const char *text,
                    mtl::MaterialDataBlockSpec &out_spec,
                    scene::MaterialDataBlock &out_block)
    {
        if (!ParseSpec(text, out_spec))
            return false;
        return scene::BuildMaterialDataBlock(out_spec, out_block) && out_block.IsValid();
    }

    /// 期望某段文本解析失败并得到指定结果类型。
    bool Rejected(const char *text, const mtl::MaterialDataBlockParseResult expected)
    {
        mtl::MaterialDataBlockFileData data;
        mtl::MaterialDataBlockSpec spec;
        const auto size = static_cast<int>(strlen(text));
        const auto result = mtl::ParseMaterialDataBlockFile(text, size, data, &spec);
        return result == expected;
    }

    bool ReadWholeFile(const OSString &path, ValueArray<uint8> &out_bytes)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;
        const int64 size = fis->GetSize();
        if (!out_bytes.Resize(static_cast<int>(size)))
            return false;
        return fis->Read(out_bytes.GetData(), size) == size;
    }

    const char *kPbrBlock =
        "schema = 1\n"
        "name = \"pbr_grid\"\n"
        "target = \"PBRSurface\"\n"
        "\n"
        "[[rows]]\n"
        "base_color = [0.0, 0.0, 0.0, 1.0]\n"
        "metallic = 0.0\n"
        "roughness = 0.05\n"
        "\n"
        "[[rows]]\n"
        "base_color = [0.5, 0.5, 0.5, 1.0]\n"
        "metallic = 0.5\n"
        "roughness = 0.5\n"
        "\n"
        "[[rows]]\n"
        "base_color = [1.0, 1.0, 1.0, 1.0]\n"
        "metallic = 1.0\n"
        "roughness = 1.0\n";

    bool TestMetaWiring()
    {
        // 行规约是 14 个并集字段（标准 7 + 高级 7）。
        if (codec::Class_MaterialDataRowSpec.property_count != 14)
            return false;
        if (codec::Class_MaterialDataBlockSpec.property_count != 5)
            return false;

        if (codec::Class_MaterialDataRowSpec.struct_size != sizeof(mtl::MaterialDataRowSpec))
            return false;
        if (codec::Class_MaterialDataBlockSpec.struct_size != sizeof(mtl::MaterialDataBlockSpec))
            return false;

        // rows 的 struct_meta 必须递归指向行规约：严格键校验与 FlatBuffers 元素
        // 类别判定都靠它。
        const auto &rows_meta = codec::Meta_MaterialDataBlockSpec[3];
        return rows_meta.kind == hgl::asset::PropertyKind::ValueArray
            && rows_meta.struct_meta == &codec::Class_MaterialDataRowSpec
            && rows_meta.elem_kind == hgl::asset::PropertyKind::Struct;
    }

    bool TestStrideTable()
    {
        // Scene 物理层：四类内容目标映射到四个全局池，行宽与物理结构一致。
        return scene::GetMaterialDataBlockRowBytes(mtl::MaterialDataBlockTarget::PBRSurface) == sizeof(ssbo::PBRSurfaceRow)
            && scene::GetMaterialDataBlockRowBytes(mtl::MaterialDataBlockTarget::EmissiveSurface) == sizeof(ssbo::EmissiveSurfaceRow)
            && scene::GetMaterialDataBlockRowBytes(mtl::MaterialDataBlockTarget::TransmissionSurface) == sizeof(ssbo::TransmissionSurfaceRow)
            && scene::GetMaterialDataBlockRowBytes(mtl::MaterialDataBlockTarget::PBRAdvancedSurface) == sizeof(ssbo::PBRAdvancedSurfaceRow)
            && GetGlobalSSBOTypeStructStride(::hgl::scene::GlobalSSBOType::PBRSurface) == sizeof(ssbo::PBRSurfaceRow)
            && GetGlobalSSBOTypeStructStride(::hgl::scene::GlobalSSBOType::EmissiveSurface) == sizeof(ssbo::EmissiveSurfaceRow)
            && GetGlobalSSBOTypeStructStride(::hgl::scene::GlobalSSBOType::TransmissionSurface) == sizeof(ssbo::TransmissionSurfaceRow)
            && GetGlobalSSBOTypeStructStride(::hgl::scene::GlobalSSBOType::PBRAdvancedSurface) == sizeof(ssbo::PBRAdvancedSurfaceRow)
            // 绘制参数行不是「可摊平的内容行」（原组件行 MaterialData 池已退役）。
            && GetGlobalSSBOTypeStructStride(::hgl::scene::GlobalSSBOType::MeshDrawParams) == 0
            && !scene::IsMaterialContentGlobalSSBOType(::hgl::scene::GlobalSSBOType::MeshDrawParams)
            && scene::GetMaterialDataBlockRowBytes(static_cast<mtl::MaterialDataBlockTarget>(0)) == 0
            && !mtl::IsMaterialDataBlockTarget(static_cast<mtl::MaterialDataBlockTarget>(99))
            && sizeof(ssbo::PBRSurfaceRow) % 16 == 0
            && sizeof(ssbo::EmissiveSurfaceRow) % 16 == 0
            && sizeof(ssbo::TransmissionSurfaceRow) % 16 == 0
            && sizeof(ssbo::PBRAdvancedSurfaceRow) % 16 == 0
            // 高级行前 32B 与标准行逐字节同构（偏移同构由 MaterialDataRows.h 的
            // static_assert 在编译期钉死；这里只运行期复核行宽口径）。
            && sizeof(ssbo::PBRAdvancedSurfaceRow) == 64
            && sizeof(ssbo::PBRSurfaceRow) == 32;
    }

    bool TestPbrBlock()
    {
        mtl::MaterialDataBlockSpec spec;
        scene::MaterialDataBlock block;
        if (!ParseBlock(kPbrBlock, spec, block))
            return false;

        if (spec.target != mtl::MaterialDataBlockTarget::PBRSurface)
            return false;
        if (block.type != ::hgl::scene::GlobalSSBOType::PBRSurface)
            return false;
        if (block.row_bytes != 32)
            return false;
        if (block.GetRowCount() != 3 || block.GetByteSize() != 96)
            return false;

        const auto *rows = reinterpret_cast<const ssbo::PBRSurfaceRow *>(block.GetData());

        // 第 1 行：显式全写。
        if (rows[0].metallic != 0.0f || rows[0].roughness != 0.05f)
            return false;
        if (rows[2].metallic != 1.0f || rows[2].roughness != 1.0f)
            return false;
        if (rows[1].base_color.r != 0.5f || rows[1].base_color.a != 1.0f)
            return false;

        // 第 1、2 行没写 normal_scale / fresnel ⇒ 必须落到物理行的类内缺省，
        // 与 C++ 直接构造该行逐字节相同。
        const ssbo::PBRSurfaceRow reference;
        for (int i = 0; i < 3; ++i)
        {
            if (rows[i].normal_scale != reference.normal_scale)
                return false;
            if (rows[i].fresnel != reference.fresnel)
                return false;
        }

        return true;
    }

    bool TestEmissiveAndTransmission()
    {
        const char *emissive =
            "schema = 1\n"
            "name = \"glow\"\n"
            "target = \"EmissiveSurface\"\n"
            "\n"
            "[[rows]]\n"
            "color = [1.0, 0.5, 0.25, 1.0]\n";

        mtl::MaterialDataBlockSpec emissive_spec;
        scene::MaterialDataBlock emissive_block;
        if (!ParseBlock(emissive, emissive_spec, emissive_block))
            return false;
        if (emissive_spec.target != mtl::MaterialDataBlockTarget::EmissiveSurface)
            return false;
        if (emissive_block.row_bytes != 16 || emissive_block.GetRowCount() != 1)
            return false;

        const auto *erow = reinterpret_cast<const ssbo::EmissiveSurfaceRow *>(
            emissive_block.GetData());
        if (erow[0].color.r != 1.0f || erow[0].color.g != 0.5f)
            return false;

        const char *transmission =
            "schema = 1\n"
            "name = \"glass\"\n"
            "target = \"TransmissionSurface\"\n"
            "\n"
            "[[rows]]\n"
            "trans_color = [0.25, 0.5, 0.75, 1.0]\n";

        mtl::MaterialDataBlockSpec transmission_spec;
        scene::MaterialDataBlock transmission_block;
        if (!ParseBlock(transmission, transmission_spec, transmission_block))
            return false;
        if (transmission_spec.target != mtl::MaterialDataBlockTarget::TransmissionSurface)
            return false;
        if (transmission_block.row_bytes != 16
            || transmission_block.GetRowCount() != 1)
            return false;

        const auto *trow = reinterpret_cast<const ssbo::TransmissionSurfaceRow *>(
            transmission_block.GetData());

        // 授权侧是 `Color4f`，物理侧是打包后的 `uint32`：转换只在 Scene 打包层发生。
        const Color4f authored(0.25f, 0.5f, 0.75f, 1.0f);
        if (trow[0].trans_color != authored.packUnorm4x8())
            return false;

        // 保留位必须清零（否则跨平台/跨版本比较会漂）。
        return trow[0].reserved0[0] == 0
            && trow[0].reserved0[1] == 0
            && trow[0].reserved0[2] == 0;
    }

    bool TestAdvancedBlock()
    {
        const char *advanced =
            "schema = 1\n"
            "name = \"clearcoat_grid\"\n"
            "target = \"PBRAdvancedSurface\"\n"
            "\n"
            "[[rows]]\n"
            "base_color = [0.2, 0.3, 0.4, 1.0]\n"
            "metallic = 0.25\n"
            "roughness = 0.6\n"
            "clearcoat = 0.75\n"
            "clearcoat_roughness = 0.1\n"
            "sheen_color = [0.5, 0.25, 0.125, 1.0]\n"
            "sheen_roughness = 0.2\n"
            "anisotropy = 0.8\n"
            "subsurface_power = 0.4\n"
            "thickness = 0.05\n"
            "\n"
            "[[rows]]\n"
            "metallic = 0.0\n";

        mtl::MaterialDataBlockSpec spec;
        scene::MaterialDataBlock block;
        if (!ParseBlock(advanced, spec, block))
            return false;

        if (spec.target != mtl::MaterialDataBlockTarget::PBRAdvancedSurface)
            return false;
        if (block.type != ::hgl::scene::GlobalSSBOType::PBRAdvancedSurface)
            return false;
        if (block.row_bytes != 64 || block.GetRowCount() != 2 || block.GetByteSize() != 128)
            return false;

        const auto *rows = reinterpret_cast<const ssbo::PBRAdvancedSurfaceRow *>(block.GetData());
        const Color4f sheen(0.5f, 0.25f, 0.125f, 1.0f);
        if (rows[0].clearcoat != 0.75f || rows[0].clearcoat_roughness != 0.1f
            || rows[0].sheen_roughness != 0.2f || rows[0].anisotropy != 0.8f
            || rows[0].subsurface_power != 0.4f || rows[0].thickness != 0.05f
            || rows[0].sheen_color != sheen.packUnorm4x8()
            || rows[0].reserved0 != 0)
            return false;

        // 缺省字段必须逐字节等于直接构造的高级物理行（含 reserved/shen_color=0）。
        const ssbo::PBRAdvancedSurfaceRow reference;
        const ssbo::PBRAdvancedSurfaceRow &second = rows[1];
        return second.base_color.r == reference.base_color.r
            && second.metallic == reference.metallic
            && second.roughness == reference.roughness
            && second.normal_scale == reference.normal_scale
            && second.fresnel == reference.fresnel
            && second.clearcoat == reference.clearcoat
            && second.sheen_color == reference.sheen_color
            && second.reserved0 == reference.reserved0;
    }

    bool TestTextRoundTrip()
    {
        mtl::MaterialDataBlockSpec first_spec;
        scene::MaterialDataBlock first_block;
        if (!ParseBlock(kPbrBlock, first_spec, first_block))
            return false;

        // 规约 → 文本 → 规约：往返不得改变落到 GPU 的字节。
        AnsiString text;
        if (!mtl::WriteMaterialDataBlockToml(first_spec, text))
            return false;

        mtl::MaterialDataBlockSpec second_spec;
        scene::MaterialDataBlock second_block;
        if (!ParseBlock(text.c_str(), second_spec, second_block))
        {
            GLogError(u8"往返文本无法解析:\n%s", text.c_str());
            return false;
        }

        if (second_block.type != first_block.type
            || second_block.row_bytes != first_block.row_bytes
            || second_block.GetRowCount() != first_block.GetRowCount())
        {
            GLogError(u8"往返文本结构漂移:\n%s", text.c_str());
            return false;
        }

        if (memcmp(second_block.GetData(), first_block.GetData(),
                   first_block.GetByteSize()) != 0)
        {
            const float *a = reinterpret_cast<const float *>(first_block.GetData());
            const float *b = reinterpret_cast<const float *>(second_block.GetData());
            const int count = first_block.GetByteSize() / 4;
            for (int i = 0; i < count; ++i)
            {
                if (a[i] != b[i])
                    GLogError(u8"第 %d 个 float 漂移: %.9g -> %.9g\n%s",
                              i, a[i], b[i], text.c_str());
            }
            return false;
        }

        return true;
    }

    bool TestPersistentIdentity()
    {
        mtl::MaterialDataBlockFileData data;
        mtl::MaterialDataBlockSpec spec;
        if (!ParseSpec(kPbrBlock, spec, &data) || !spec.id.IsEmpty())
            return false;

        const asset::AssetID id = asset::AssetID::Create();
        spec.id = id.ToString();
        AnsiString text;
        if (!mtl::WriteMaterialDataBlockToml(spec, text))
            return false;

        asset::AssetID extracted;
        if (!asset::ExtractAssetIDFromHeader(text.c_str(), strlen(text.c_str()), extracted)
            || extracted != id)
            return false;

        mtl::MaterialDataBlockSpec parsed;
        if (!ParseSpec(text.c_str(), parsed) || parsed.id != spec.id)
            return false;

        ValueArray<uint8> encoded;
        if (!mtl::EncodeMaterialDataBlockFlat(spec, encoded)
            || !mtl::DecodeMaterialDataBlockFlat(encoded.GetData(), encoded.GetCount(), parsed)
            || parsed.id != spec.id)
            return false;

        spec.id = "invalid";
        if (mtl::WriteMaterialDataBlockToml(spec, text)
            || mtl::EncodeMaterialDataBlockFlat(spec, encoded))
            return false;
        if (!serialize::fb::EncodeToFlatBuffers(encoded, spec)
            || mtl::DecodeMaterialDataBlockFlat(encoded.GetData(), encoded.GetCount(), parsed))
            return false;

        const char invalid[] =
            "id = \"00000000000000000000000000000000\"\n"
            "schema = 1\nname = \"bad\"\ntarget = \"PBRSurface\"\n[[rows]]\n";
        return Rejected(invalid, mtl::MaterialDataBlockParseResult::InvalidValue);
    }

    bool TestBinaryRoundTrip()
    {
        mtl::MaterialDataBlockSpec spec;
        scene::MaterialDataBlock block;
        if (!ParseBlock(kPbrBlock, spec, block))
            return false;

        ValueArray<uint8> bytes;
        if (!scene::WriteMaterialDataBlockBinary(block, bytes))
            return false;

        if (bytes.GetCount() != static_cast<int>(scene::kMaterialDataBlockBinaryHeaderSize)
                                    + block.GetByteSize())
            return false;

        // 视图是零拷贝：行区指针必须落在调用方缓冲区内部。
        scene::MaterialDataBlockView view;
        AnsiString error;
        if (!scene::ViewMaterialDataBlockBinary(bytes.GetData(),
                                                static_cast<uint64>(bytes.GetCount()),
                                                view, error))
            return false;

        if (view.rows != bytes.GetData() + scene::kMaterialDataBlockBinaryHeaderSize)
            return false;
        if (view.type != block.type || view.row_count != block.GetRowCount())
            return false;

        scene::MaterialDataBlock decoded;
        if (!scene::ReadMaterialDataBlockBinary(bytes.GetData(),
                                                static_cast<uint64>(bytes.GetCount()),
                                                decoded, error))
            return false;

        return decoded.type == block.type
            && decoded.row_bytes == block.row_bytes
            && decoded.GetByteSize() == block.GetByteSize()
            && memcmp(decoded.GetData(), block.GetData(),
                      block.GetByteSize()) == 0;
    }

    bool TestBinaryRejectsBadHeader()
    {
        mtl::MaterialDataBlockSpec spec;
        scene::MaterialDataBlock block;
        if (!ParseBlock(kPbrBlock, spec, block))
            return false;

        ValueArray<uint8> good;
        if (!scene::WriteMaterialDataBlockBinary(block, good))
            return false;

        const auto size = static_cast<uint64>(good.GetCount());
        scene::MaterialDataBlockView view;
        AnsiString error;

        // magic 损坏。
        ValueArray<uint8> broken = good;
        broken.GetData()[0] = 'X';
        if (scene::ViewMaterialDataBlockBinary(broken.GetData(), size, view, error))
            return false;

        // 版本不受支持。
        broken = good;
        broken.GetData()[4] = 2;
        if (scene::ViewMaterialDataBlockBinary(broken.GetData(), size, view, error))
            return false;

        // 行宽与类型的物理行宽不符（32 → 16）。
        broken = good;
        broken.GetData()[8] = 16;
        if (scene::ViewMaterialDataBlockBinary(broken.GetData(), size, view, error))
            return false;

        // 行区被截断。
        if (scene::ViewMaterialDataBlockBinary(good.GetData(), size - 1, view, error))
            return false;

        // 行数为 0。
        broken = good;
        broken.GetData()[12] = 0;
        broken.GetData()[13] = 0;
        broken.GetData()[14] = 0;
        broken.GetData()[15] = 0;
        return !scene::ViewMaterialDataBlockBinary(broken.GetData(), size, view, error);
    }

    bool TestTextRejects()
    {
        // 非内容行目标（原组件/模板枚举值）不再是合法逻辑目标。
        if (!Rejected("schema = 1\nname = \"x\"\ntarget = \"MaterialData\"\n"
                      "\n[[rows]]\nmetallic = 0.5\n",
                      mtl::MaterialDataBlockParseResult::InvalidValue))
            return false;
        if (!Rejected("schema = 1\nname = \"x\"\ntarget = \"ModelTemplatePool\"\n"
                      "\n[[rows]]\nmetallic = 0.5\n",
                      mtl::MaterialDataBlockParseResult::InvalidValue))
            return false;

        // target 必须显式声明：一个「什么都没写就默认 PBR」的块错起来无声无息。
        if (!Rejected("schema = 1\nname = \"x\"\n\n[[rows]]\nmetallic = 0.5\n",
                      mtl::MaterialDataBlockParseResult::InvalidValue))
            return false;

        // schema 只接受 1。
        if (!Rejected("schema = 2\nname = \"x\"\ntarget = \"PBRSurface\"\n"
                      "\n[[rows]]\nmetallic = 0.5\n",
                      mtl::MaterialDataBlockParseResult::InvalidValue))
            return false;

        // 块级未知键。
        if (!Rejected("schema = 1\nname = \"x\"\ntarget = \"PBRSurface\"\n"
                      "rows_count = 3\n",
                      mtl::MaterialDataBlockParseResult::UnknownKey))
            return false;

        // 跨类型行键：给 PBR 块写 trans_color、给高级块写 trans_color 都必须报错。
        if (!Rejected("schema = 1\nname = \"x\"\ntarget = \"PBRSurface\"\n"
                      "\n[[rows]]\ntrans_color = [1.0, 1.0, 1.0, 1.0]\n",
                      mtl::MaterialDataBlockParseResult::UnknownKey))
            return false;
        if (!Rejected("schema = 1\nname = \"x\"\ntarget = \"PBRAdvancedSurface\"\n"
                      "\n[[rows]]\ntrans_color = [1.0, 1.0, 1.0, 1.0]\n",
                      mtl::MaterialDataBlockParseResult::UnknownKey))
            return false;

        // 行级未知键。
        if (!Rejected("schema = 1\nname = \"x\"\ntarget = \"PBRSurface\"\n"
                      "\n[[rows]]\nmetallic_v2 = 0.5\n",
                      mtl::MaterialDataBlockParseResult::UnknownKey))
            return false;

        // 空 rows / 空 name。
        if (!Rejected("schema = 1\nname = \"x\"\ntarget = \"PBRSurface\"\n",
                      mtl::MaterialDataBlockParseResult::InvalidValue))
            return false;

        // 类型不符（metallic 写成字符串）必须失败。
        return Rejected("schema = 1\nname = \"x\"\ntarget = \"PBRSurface\"\n"
                        "\n[[rows]]\nmetallic = \"high\"\n",
                        mtl::MaterialDataBlockParseResult::InvalidValue);
    }

    bool TestBuildRejectsNonContentRow()
    {
        mtl::MaterialDataBlockSpec spec;
        spec.schema = 1;
        spec.name = "bad";
        spec.target = static_cast<mtl::MaterialDataBlockTarget>(0);
        spec.rows.Resize(1);

        scene::MaterialDataBlock block;
        return !scene::BuildMaterialDataBlock(spec, block);
    }

    bool TestFlatBuffersRejectsInvalidTarget()
    {
        mtl::MaterialDataBlockSpec bad;
        bad.schema = 1;
        bad.name = "bad";
        bad.target = static_cast<mtl::MaterialDataBlockTarget>(99);
        bad.rows.Resize(1);

        ValueArray<uint8> flat;
        AnsiString error;
        return !mtl::EncodeMaterialDataBlockFlat(bad, flat, &error);
    }

    /// 双后端一致性：TOML 直通得到的行字节，必须与「TOML → 规约 → FlatBuffers
    /// → 规约 → 摊平」逐字节相同。这是「批量生成用 FB、调试用手写 TOML」两条
    /// 路可以互相替换的前提。
    bool TestFlatBuffersParity()
    {
        mtl::MaterialDataBlockSpec spec;
        scene::MaterialDataBlock direct;
        if (!ParseBlock(kPbrBlock, spec, direct))
            return false;

        ValueArray<uint8> flat;
        AnsiString error;
        if (!mtl::EncodeMaterialDataBlockFlat(spec, flat, &error))
            return false;
        if (flat.GetCount() <= 0)
            return false;

        mtl::MaterialDataBlockSpec decoded;
        if (!mtl::DecodeMaterialDataBlockFlat(flat.GetData(),
                                              static_cast<uint64>(flat.GetCount()),
                                              decoded, &error))
            return false;

        // 规约层必须无损（含块名与 target）。
        if (decoded.name != spec.name || decoded.target != spec.target)
            return false;
        if (decoded.rows.GetCount() != spec.rows.GetCount())
            return false;

        // 物理层必须逐字节相同。
        scene::MaterialDataBlock via_flat;
        if (!scene::BuildMaterialDataBlock(decoded, via_flat))
            return false;

        if (via_flat.row_bytes != direct.row_bytes
            || via_flat.GetRowCount() != direct.GetRowCount())
            return false;

        return memcmp(via_flat.GetData(), direct.GetData(),
                      direct.GetByteSize()) == 0;
    }

    /// 一步到位入口：缓冲 → 物理块，结果与两段式完全相同。
    bool TestFlatBuffersDirectBuild()
    {
        mtl::MaterialDataBlockSpec spec;
        scene::MaterialDataBlock direct;
        if (!ParseBlock(kPbrBlock, spec, direct))
            return false;

        ValueArray<uint8> flat;
        if (!mtl::EncodeMaterialDataBlockFlat(spec, flat))
            return false;

        scene::MaterialDataBlock block;
        AnsiString error;
        if (!scene::BuildMaterialDataBlockFromFlat(flat.GetData(),
                                                   static_cast<uint64>(flat.GetCount()),
                                                   block, &error))
            return false;

        return block.type == direct.type
            && memcmp(block.GetData(), direct.GetData(),
                      direct.GetByteSize()) == 0;
    }

    bool TestFlatBuffersRejects()
    {
        mtl::MaterialDataBlockSpec spec;
        scene::MaterialDataBlock block;
        if (!ParseBlock(kPbrBlock, spec, block))
            return false;

        ValueArray<uint8> flat;
        if (!mtl::EncodeMaterialDataBlockFlat(spec, flat))
            return false;

        mtl::MaterialDataBlockSpec decoded;
        AnsiString error;

        // 截断缓冲：校验阶段必须挡住，不能读到越界。
        const uint64 truncated = static_cast<uint64>(flat.GetCount()) / 2;
        if (mtl::DecodeMaterialDataBlockFlat(flat.GetData(), truncated, decoded, &error))
            return false;

        // 根偏移被破坏。
        ValueArray<uint8> broken = flat;
        broken.GetData()[0] = 0xFF;
        broken.GetData()[1] = 0xFF;
        broken.GetData()[2] = 0xFF;
        broken.GetData()[3] = 0x7F;
        if (mtl::DecodeMaterialDataBlockFlat(broken.GetData(),
                                             static_cast<uint64>(broken.GetCount()),
                                             decoded, &error))
            return false;

        return TestFlatBuffersRejectsInvalidTarget();
    }

    /// 旧 `.fb` 文件往返：历史 target 用 GlobalSSBOType 数值（1..4）保存；
    /// 新逻辑目标的数值与其一致，旧文件必须无需重烘即可解码、并与配对 TOML
    /// 得到相同的物理行字节。
    bool TestLegacyFlatFiles()
    {
        ValueArray<filesystem::FileInfo> files;
        const int count = filesystem::GetFileInfoList(
            files, OS_TEXT("res"), true, true, true);
        if (count <= 0)
        {
            GLogError(u8"TestMaterialDataBlockCodec 失败: 枚举 res 旧数据块失败 count=%d", count);
            return false;
        }

        int checked = 0;
        for (int i = 0; i < count; ++i)
        {
            const os_char *name = files[i].name;
            const int len = static_cast<int>(hgl::strlen(name));
            const os_char *suffix = OS_TEXT(".material_data.fb");
            const int suffix_len = static_cast<int>(hgl::strlen(suffix));
            if (len <= suffix_len || hgl::strcmp(name + len - suffix_len, suffix) != 0)
                continue;

            ValueArray<uint8> fb_bytes;
            if (!ReadWholeFile(files[i].fullname, fb_bytes))
            {
                GLogError(u8"读旧 .fb 失败");
                return false;
            }

            mtl::MaterialDataBlockSpec spec;
            AnsiString error;
            if (!mtl::DecodeMaterialDataBlockFlat(fb_bytes.GetData(),
                                                  static_cast<uint64>(fb_bytes.GetCount()),
                                                  spec, &error)
                || !mtl::IsMaterialDataBlockTarget(spec.target)
                || spec.rows.GetCount() <= 0)
            {
                GLogError(u8"旧 .fb 解码失败: error=%s", error.IsEmpty() ? "" : error.c_str());
                return false;
            }

            // 回写再解码保持目标/行数/字节一致。
            ValueArray<uint8> re_encoded;
            if (!mtl::EncodeMaterialDataBlockFlat(spec, re_encoded, &error))
            {
                GLogError(u8"旧 .fb 重编码失败: error=%s", error.IsEmpty() ? "" : error.c_str());
                return false;
            }
            mtl::MaterialDataBlockSpec spec2;
            if (!mtl::DecodeMaterialDataBlockFlat(re_encoded.GetData(),
                                                  static_cast<uint64>(re_encoded.GetCount()),
                                                  spec2, &error)
                || spec2.target != spec.target
                || spec2.name != spec.name
                || spec2.rows.GetCount() != spec.rows.GetCount())
            {
                GLogError(u8"旧 .fb 重解码漂移");
                return false;
            }

            scene::MaterialDataBlock fb_block;
            if (!scene::BuildMaterialDataBlock(spec, fb_block) || !fb_block.IsValid())
            {
                GLogError(u8"旧 .fb 打包失败 target=%d", static_cast<int>(spec.target));
                return false;
            }

            // 配对 TOML 同步检查（同一份数据两条旧路径）。
            OSString toml_path(files[i].fullname);
            toml_path = toml_path.SubString(0, toml_path.Length() - 3) + OS_TEXT(".toml");
            hgl::io::OpenFileInputStream toml_in(toml_path);
            if (!toml_in || toml_in->GetSize() <= 0)
            {
                GLogError(u8"旧数据块配对 TOML 打不开");
                return false;
            }
            ValueArray<char> toml_text;
            const int64 toml_size = toml_in->GetSize();
            if (!toml_text.Resize(static_cast<int>(toml_size) + 1))
                return false;
            if (toml_in->Read(toml_text.GetData(), toml_size) != toml_size)
                return false;
            toml_text[toml_size] = 0;

            mtl::MaterialDataBlockSpec toml_spec;
            scene::MaterialDataBlock toml_block;
            if (!ParseBlock(toml_text.GetData(), toml_spec, toml_block))
            {
                GLogError(u8"旧数据块配对 TOML 解析失败");
                return false;
            }
            if (toml_spec.target != spec.target
                || toml_spec.name != spec.name
                || toml_block.type != fb_block.type
                || toml_block.row_bytes != fb_block.row_bytes
                || toml_block.GetByteSize() != fb_block.GetByteSize()
                || memcmp(toml_block.GetData(), fb_block.GetData(),
                          fb_block.GetByteSize()) != 0)
            {
                GLogError(u8"旧 .fb / TOML 不一致: fb_target=%d toml_target=%d fb_rows=%d toml_rows=%d fb_bytes=%d toml_bytes=%d",
                          static_cast<int>(spec.target), static_cast<int>(toml_spec.target),
                          static_cast<int>(spec.rows.GetCount()),
                          static_cast<int>(toml_spec.rows.GetCount()),
                          static_cast<int>(fb_block.GetByteSize()),
                          static_cast<int>(toml_block.GetByteSize()));
                return false;
            }

            ++checked;
        }

        if (checked <= 0)
        {
            GLogError(u8"TestMaterialDataBlockCodec 失败: res 下未找到 .material_data.fb (files=%d)", count);
            return false;
        }
        GLogInfo(u8"旧 .fb / .toml 数据块对照通过: %d 组", checked);
        return true;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMaterialDataBlockCodec"));

    Check(TestMetaWiring(), "元数据接线");
    Check(TestStrideTable(), "内容行行宽与目标映射表");
    Check(TestPbrBlock(), "PBR 块摊平");
    Check(TestEmissiveAndTransmission(), "Emissive / Transmission 行");
    Check(TestAdvancedBlock(), "PBRAdvanced 行与默认字节");
    Check(TestTextRoundTrip(), "文本往返不改变 GPU 字节");
    Check(TestPersistentIdentity(), "材质数据块持久身份往返和校验");
    Check(TestBinaryRoundTrip(), "MDB1 二进制往返 + 视图零拷贝");
    Check(TestBinaryRejectsBadHeader(), "MDB1 坏头必须被拒绝");
    Check(TestTextRejects(), "文本坏输入必须报错");
    Check(TestBuildRejectsNonContentRow(), "非法目标不能构建数据块");
    Check(TestFlatBuffersParity(), "TOML / FlatBuffers 双后端行字节一致");
    Check(TestFlatBuffersDirectBuild(), "缓冲一步摊平");
    Check(TestFlatBuffersRejects(), "FlatBuffers 坏输入必须被拒绝");
    Check(TestLegacyFlatFiles(), "旧 .fb 文件往返与配对 TOML 字节一致");

    if (g_failed > 0)
    {
        GLogError(u8"=== TestMaterialDataBlockCodec: %d 项失败 ===", g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestMaterialDataBlockCodec: 全部测试通过 ===");
    return 0;
}

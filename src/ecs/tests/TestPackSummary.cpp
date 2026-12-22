// TestPackSummary — `.asset_summary.bin` 二进制契约、二分查找与损坏拒绝（无 GPU）。
#include <hgl/scene/assets/PackSummaryFormat.h>
#include <hgl/asset/AssetID.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstring>

using namespace hgl;
using namespace hgl::asset;
using namespace hgl::scene;
using namespace hgl::scene::pack_summary;

namespace
{
    AssetID MakeID(const char *text)
    {
        AssetID id;
        if (!AssetID::Parse(text, id))
            GLogError(u8"测试 ID 解析失败: %s", text);
        return id;
    }

    TextureSummaryEntry MakeTexture(const char *id_text, uint32_t w, uint32_t h)
    {
        TextureSummaryEntry e{};
        e.id = MakeID(id_text);
        e.view_type = 1;
        e.mipmaps = 1;
        e.width = w;
        e.height = h;
        e.depth_or_layers = 1;
        e.pixel_format.channels = 4;
        e.pixel_format.colors[0] = 'R';
        e.pixel_format.colors[1] = 'G';
        e.pixel_format.colors[2] = 'B';
        e.pixel_format.colors[3] = 'A';
        e.pixel_format.bits[0] = 8;
        e.pixel_format.bits[1] = 8;
        e.pixel_format.bits[2] = 8;
        e.pixel_format.bits[3] = 8;
        e.payload_bytes = static_cast<uint64_t>(w) * h * 4u;
        e.tail_mip_offset = 32;
        e.tail_mip_size = static_cast<uint32_t>(e.payload_bytes);
        return e;
    }

    ModelSummaryEntry MakeModel(const char *id_text, float radius, bool bones)
    {
        ModelSummaryEntry e{};
        e.id = MakeID(id_text);
        e.local_aabb_min[0] = -1.0f;
        e.local_aabb_min[1] = -2.0f;
        e.local_aabb_min[2] = -3.0f;
        e.local_aabb_max[0] = 1.0f;
        e.local_aabb_max[1] = 2.0f;
        e.local_aabb_max[2] = 3.0f;
        e.sphere_radius = radius;
        e.geometry_count = 2;
        e.material_count = 3;
        e.skeleton_count = bones ? 1 : 0;
        e.anim_count = bones ? 1 : 0;
        e.flags = kModelSummaryFlagHasBounds
            | (bones ? (kModelSummaryFlagHasSkeleton | kModelSummaryFlagHasAnimation) : 0);
        return e;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestPackSummary"));

    // 1. tail mip 偏移/大小：32B 头 + 8x8 RGBA8 四级链（256+64+16+4）。
    {
        TextureSummaryEntry base = MakeTexture("33333333333373338000000000000003", 8, 8);
        uint32_t offset = 0, size = 0;
        if (!ComputeTexture2DTailMip(base.pixel_format, 8, 8, 256, 340, 4, offset, size)
            || offset != 32 + 336 || size != 4)
        {
            GLogError(u8"tail mip 计算不符: offset=%u size=%u", offset, size);
            return 1;
        }
        if (!ComputeTexture2DTailMip(base.pixel_format, 8, 8, 256, 256, 1, offset, size)
            || offset != 32 || size != 256)
        {
            GLogError(u8"单级 mip 计算不符");
            return 1;
        }

        const TexPixelFormat bc1{.channels = 0, .compress_format = "BC1"};
        const TexPixelFormat bc7{.channels = 0, .compress_format = "BC7"};
        // 7x5 -> 3x2 -> 1x1: four blocks at level zero and one per subsequent level.
        if (GetTextureCompressionFormat(bc1) != TextureCompressionFormat::BC1RGB
            || ComputeTexture2DMipmapChainBytes(bc1, 7, 5, 0, 3) != 48
            || !ComputeTexture2DTailMip(bc1, 7, 5, 32, 48, 3, offset, size)
            || offset != 72 || size != 8
            || ComputeTexture2DMipmapChainBytes(bc7, 7, 5, 0, 3) != 96
            || !ComputeTexture2DTailMip(bc7, 7, 5, 64, 96, 3, offset, size)
            || offset != 112 || size != 16)
        {
            GLogError(u8"压缩纹理 tail mip 计算不符: offset=%u size=%u", offset, size);
            return 1;
        }
    }

    // 2. 写入/排序/解析/二分查找。
    ValueArray<TextureSummaryEntry> textures;
    {
        TextureSummaryEntry e3 = MakeTexture("33333333333373338000000000000003", 8, 8);
        TextureSummaryEntry e1 = MakeTexture("11111111111171118000000000000001", 16, 16);
        TextureSummaryEntry e2 = MakeTexture("22222222222272228000000000000002", 32, 32);
        textures.Add(e3);
        textures.Add(e1);
        textures.Add(e2);
    }
    SortTextureSummaryEntries(textures);
    if (textures.GetCount() != 3
        || textures[0].id != MakeID("11111111111171118000000000000001")
        || textures[1].id != MakeID("22222222222272228000000000000002")
        || textures[2].id != MakeID("33333333333373338000000000000003"))
    {
        GLogError(u8"纹理摘要排序失败");
        return 1;
    }

    ValueArray<ModelSummaryEntry> models;
    {
        ModelSummaryEntry m5 = MakeModel("55555555555575558000000000000005", 2.0f, true);
        ModelSummaryEntry m4 = MakeModel("44444444444474448000000000000004", 1.5f, false);
        models.Add(m5);
        models.Add(m4);
    }
    SortModelSummaryEntries(models);

    ValueArray<uint8_t> bytes;
    PackSummaryError err = PackSummaryError::Ok;
    if (!BuildPackSummaryBytes(textures, models, 1797396000ull, bytes, &err))
    {
        GLogError(u8"构建摘要字节失败: %s", GetPackSummaryErrorName(err));
        return 1;
    }
    if (bytes.GetCount() != static_cast<int>(kPackSummaryHeaderSize
                                             + 3 * kTextureSummaryEntrySize
                                             + 2 * kModelSummaryEntrySize))
    {
        GLogError(u8"摘要文件总长度不符: %d", bytes.GetCount());
        return 1;
    }

    PackSummaryView view;
    if (!ParsePackSummary(bytes.GetData(), static_cast<size_t>(bytes.GetCount()), view, &err)
        || !view.valid || view.TextureCount() != 3 || view.ModelCount() != 2
        || view.header.generated_at_unix != 1797396000ull || view.header.reserved != 0)
    {
        GLogError(u8"解析摘要失败: %s", GetPackSummaryErrorName(err));
        return 1;
    }

    TextureSummaryEntry tex{};
    if (!view.FindTextureSummary(MakeID("22222222222272228000000000000002"), tex)
        || tex.width != 32 || tex.height != 32 || tex.payload_bytes != 32u * 32u * 4u)
    {
        GLogError(u8"纹理二分命中/字段不符");
        return 1;
    }
    if (view.FindTextureSummary(MakeID("99999999999979998000000000000009"), tex))
    {
        GLogError(u8"不存在的纹理 ID 不应命中");
        return 1;
    }
    if (!view.GetTextureSummary(0, tex)
        || tex.id != MakeID("11111111111171118000000000000001"))
    {
        GLogError(u8"纹理表索引顺序不符");
        return 1;
    }

    ModelSummaryEntry model{};
    if (!view.FindModelSummary(MakeID("55555555555575558000000000000005"), model)
        || model.sphere_radius != 2.0f || model.geometry_count != 2
        || model.material_count != 3 || model.skeleton_count != 1
        || (model.flags & kModelSummaryFlagHasSkeleton) == 0
        || (model.flags & kModelSummaryFlagHasAnimation) == 0)
    {
        GLogError(u8"模型二分命中/字段不符");
        return 1;
    }
    if (view.FindModelSummary(MakeID("66666666666676668000000000000006"), model))
    {
        GLogError(u8"不存在的模型 ID 不应命中");
        return 1;
    }

    // 3. 损坏文件拒绝。
    auto expect_parse_error = [&](ValueArray<uint8_t> &buf, PackSummaryError expected) -> bool
    {
        PackSummaryView bad_view;
        PackSummaryError bad_err = PackSummaryError::Ok;
        if (ParsePackSummary(buf.GetData(), static_cast<size_t>(buf.GetCount()), bad_view, &bad_err))
            return false;
        return bad_err == expected;
    };

    {
        ValueArray<uint8_t> bad = bytes;
        bad[0] ^= 0xFF;
        if (!expect_parse_error(bad, PackSummaryError::BadMagic)) { GLogError(u8"魔数损坏未拒绝"); return 1; }
    }
    {
        ValueArray<uint8_t> bad = bytes;
        bad[4] = 2;
        if (!expect_parse_error(bad, PackSummaryError::UnsupportedVersion)) { GLogError(u8"版本损坏未拒绝"); return 1; }
    }
    {
        ValueArray<uint8_t> bad = bytes;
        bad[6] = 1;
        if (!expect_parse_error(bad, PackSummaryError::BadFlags)) { GLogError(u8"flags 损坏未拒绝"); return 1; }
    }
    {
        ValueArray<uint8_t> bad = bytes;
        bad.Resize(bad.GetCount() - 1);
        if (!expect_parse_error(bad, PackSummaryError::BadSize)) { GLogError(u8"截断未拒绝"); return 1; }
    }
    {
        ValueArray<uint8_t> bad = bytes;
        // 交换前两条纹理记录 ⇒ ID 逆序。
        const int off0 = static_cast<int>(kPackSummaryHeaderSize);
        const int off1 = off0 + static_cast<int>(kTextureSummaryEntrySize);
        for (int k = 0; k < static_cast<int>(kTextureSummaryEntrySize); ++k)
        {
            const uint8_t tmp = bad[off0 + k];
            bad[off0 + k] = bad[off1 + k];
            bad[off1 + k] = tmp;
        }
        if (!expect_parse_error(bad, PackSummaryError::BadOrder)) { GLogError(u8"乱序未拒绝"); return 1; }
    }
    {
        ValueArray<uint8_t> bad = bytes;
        const int off0 = static_cast<int>(kPackSummaryHeaderSize);
        const int off1 = off0 + static_cast<int>(kTextureSummaryEntrySize);
        for (int k = 0; k < 16; ++k)
            bad[off1 + k] = bad[off0 + k];
        if (!expect_parse_error(bad, PackSummaryError::DuplicateID)) { GLogError(u8"重复 ID 未拒绝"); return 1; }
    }
    {
        ValueArray<uint8_t> bad = bytes;
        const int off0 = static_cast<int>(kPackSummaryHeaderSize);
        for (int k = 0; k < 16; ++k)
            bad[off0 + k] = 0;
        if (!expect_parse_error(bad, PackSummaryError::ZeroID)) { GLogError(u8"零 ID 未拒绝"); return 1; }
    }

    // 4. 写入端拒绝未排序/重复/零 ID。
    {
        ValueArray<TextureSummaryEntry> unsorted;
        unsorted.Add(MakeTexture("22222222222272228000000000000002", 2, 2));
        unsorted.Add(MakeTexture("11111111111171118000000000000001", 2, 2));
        ValueArray<uint8_t> out;
        PackSummaryError e = PackSummaryError::Ok;
        if (BuildPackSummaryBytes(unsorted, ValueArray<ModelSummaryEntry>{}, 0, out, &e)
            || e != PackSummaryError::NotSorted)
        {
            GLogError(u8"写入端未拒绝乱序纹理表");
            return 1;
        }
    }
    {
        ValueArray<TextureSummaryEntry> dup;
        dup.Add(MakeTexture("11111111111171118000000000000001", 2, 2));
        dup.Add(MakeTexture("11111111111171118000000000000001", 2, 2));
        ValueArray<uint8_t> out;
        PackSummaryError e = PackSummaryError::Ok;
        if (BuildPackSummaryBytes(dup, ValueArray<ModelSummaryEntry>{}, 0, out, &e)
            || e != PackSummaryError::DuplicateID)
        {
            GLogError(u8"写入端未拒绝重复纹理 ID");
            return 1;
        }
    }
    {
        ValueArray<ModelSummaryEntry> zero;
        ModelSummaryEntry e{};
        zero.Add(e);
        ValueArray<uint8_t> out;
        PackSummaryError e_code = PackSummaryError::Ok;
        if (BuildPackSummaryBytes(ValueArray<TextureSummaryEntry>{}, zero, 0, out, &e_code)
            || e_code != PackSummaryError::ZeroID)
        {
            GLogError(u8"写入端未拒绝零模型 ID");
            return 1;
        }
    }

    GLogInfo(u8"=== TestPackSummary: 全部测试通过 ===");
    return 0;
}

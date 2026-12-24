#include <hgl/scene/module/ProgramTextureArray.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/render/vulkan/Format.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <cstring>

using namespace hgl;
using namespace hgl::scene;

namespace
{
    int checks = 0;
    int failed = 0;

    void Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"TestProgramTextureArray FAIL: %s", what);
        }
    }

    TextureCandidateImageSpec MakeSpec(const uint32_t w, const uint32_t h,
                                       const uint32_t layers, const uint32_t mips,
                                       const VkFormat format)
    {
        TextureCandidateImageSpec spec;
        spec.width = w;
        spec.height = h;
        spec.layers = layers;
        spec.mip_levels = mips;
        spec.format = format;
        return spec;
    }

    bool ReadSource(const OSString &path, AnsiString &out)
    {
        out.Clear();
        io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;
        char chunk[4096];
        int64 got = 0;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out.Strcat(chunk, static_cast<int>(got));
        return !out.IsEmpty();
    }

    bool Contains(const AnsiString &text, const char *needle)
    {
        return std::strstr(text.c_str(), needle) != nullptr;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestProgramTextureArray"));
    GLogInfo(u8"=== sc-tex: CPU-authoritative program texture array ===");

    Check(GetProgramTextureArrayPixelBytes(PF_RGBA8UN) == 4u
          && GetProgramTextureArrayPixelBytes(PF_BGRA8UN) == 4u
          && GetProgramTextureArrayPixelBytes(PF_R8UN) == 1u
          && GetProgramTextureArrayPixelBytes(PF_RGBA16F) == 8u
          && GetProgramTextureArrayPixelBytes(PF_RGBA32F) == 16u
          && GetProgramTextureArrayPixelBytes(PF_BC7UN) == 0u,
          "uncompressed pixel byte helper distinguishes formats and block compression");

    const TextureCandidateImageSpec spec = MakeSpec(4u, 4u, 2u, 2u, PF_RGBA8UN);
    ValueArray<TextureCandidateSubresource> subs;
    uint64_t total = 0u;
    Check(BuildTextureCandidateSubresources(spec, subs, total)
          && total == 160u && subs.GetCount() == 4,
          "canonical subresource plan for 4x4x2x2 RGBA8");

    ValueArray<uint8_t> pixels;
    Check(pixels.Resize(static_cast<int>(total)), "snapshot allocation");
    for (uint64_t i = 0u; i < total; ++i)
        pixels[static_cast<int>(i)] = static_cast<uint8_t>(i);

    // Full mip0 layer1 replacement, tight rows.
    uint8_t layer1[64];
    for (uint32_t i = 0u; i < 64u; ++i)
        layer1[i] = static_cast<uint8_t>(200u + i);
    ProgramTextureArrayWrite full{};
    full.layer = 1u;
    full.mip = 0u;
    full.data = layer1;
    full.size = sizeof(layer1);
    const char *reason = nullptr;
    Check(ApplyProgramTextureArrayWrite(spec, subs, pixels.GetData(), total, full, &reason),
          "full mip0 layer1 replacement accepted");

    // Layer0 mip0 and layer1 mip1 must stay untouched.
    bool layer0_intact = true;
    bool layer1_mip1_intact = true;
    for (uint32_t i = 0u; i < 64u; ++i)
        layer0_intact = layer0_intact && (pixels[static_cast<int>(i)] == static_cast<uint8_t>(i));
    const uint64_t layer1_mip1 = 80u + 64u;
    for (uint32_t i = 0u; i < 16u; ++i)
        layer1_mip1_intact = layer1_mip1_intact
            && (pixels[static_cast<int>(layer1_mip1 + i)] == static_cast<uint8_t>(layer1_mip1 + i));
    Check(layer0_intact && layer1_mip1_intact,
          "other layer and other mip remain unchanged");
    Check(pixels[static_cast<int>(80u)] == layer1[0]
          && pixels[static_cast<int>(80u + 63u)] == layer1[63],
          "target layer1 mip0 receives candidate bytes");

    // Partial rectangle on layer0 mip0 with padded source rows.
    uint8_t rect[2][12] = {
        { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 },
        { 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32 }
    };
    ProgramTextureArrayWrite partial{};
    partial.layer = 0u;
    partial.mip = 0u;
    partial.x = 1u;
    partial.y = 1u;
    partial.width = 2u;
    partial.height = 2u;
    partial.data = rect;
    partial.size = sizeof(rect);
    partial.row_pitch = 12u;
    Check(ApplyProgramTextureArrayWrite(spec, subs, pixels.GetData(), total, partial, &reason),
          "partial rectangle with row pitch accepted");
    auto pixel = [&pixels](const uint32_t x, const uint32_t y, const uint32_t layer, const uint32_t mip)
    {
        const uint32_t row = 4u >> mip;
        const uint64_t base = layer * 80u + (mip == 0u ? 0u : 64u);
        const int index = static_cast<int>(base + (y * row + x) * 4u);
        return pixels[index];
    };
    Check(pixel(1u, 1u, 0u, 0u) == 1u && pixel(2u, 1u, 0u, 0u) == 5u
          && pixel(1u, 2u, 0u, 0u) == 21u && pixel(2u, 2u, 0u, 0u) == 25u,
          "rectangle pixels land at the intended offsets");
    Check(pixel(0u, 0u, 0u, 0u) == 0u && pixel(3u, 3u, 0u, 0u) == 60u
          && pixel(1u, 1u, 0u, 1u) == static_cast<uint8_t>(64u + 3u * 4u),
          "pixels outside the rectangle and other mips are preserved");

    // Block-compressed whole-subresource write only.
    const TextureCandidateImageSpec bc = MakeSpec(8u, 8u, 1u, 2u, PF_BC7UN);
    ValueArray<TextureCandidateSubresource> bc_subs;
    uint64_t bc_total = 0u;
    Check(BuildTextureCandidateSubresources(bc, bc_subs, bc_total) && bc_total == 80u,
          "BC7 subresource plan");
    ValueArray<uint8_t> bc_pixels;
    Check(bc_pixels.Resize(80), "BC7 snapshot allocation");
    for (int i = 0; i < 80; ++i)
        bc_pixels[i] = static_cast<uint8_t>(i);
    uint8_t bc_mips[16];
    for (int i = 0; i < 16; ++i)
        bc_mips[i] = static_cast<uint8_t>(100 + i);
    ProgramTextureArrayWrite bc_write{};
    bc_write.layer = 0u;
    bc_write.mip = 1u;
    bc_write.data = bc_mips;
    bc_write.size = sizeof(bc_mips);
    Check(ApplyProgramTextureArrayWrite(bc, bc_subs, bc_pixels.GetData(), 80u, bc_write, &reason)
          && bc_pixels[64] == 100u && bc_pixels[79] == 115u && bc_pixels[0] == 0u,
          "block-compressed whole mip replacement accepted");
    bc_write.x = 1u;
    bc_write.width = 2u;
    bc_write.height = 2u;
    bc_write.row_pitch = 8u;
    Check(!ApplyProgramTextureArrayWrite(bc, bc_subs, bc_pixels.GetData(), 80u, bc_write, &reason),
          "block-compressed partial rectangle rejected");

    // Rejections leave the snapshot untouched.
    uint8_t before[160];
    memcpy(before, pixels.GetData(), total);
    const uint64_t snapshot_hash_before = [&pixels, total]()
    {
        uint64_t h = 1469598103934665603ull;
        for (uint64_t i = 0u; i < total; ++i)
        {
            h ^= pixels[static_cast<int>(i)];
            h *= 1099511628211ull;
        }
        return h;
    }();

    ProgramTextureArrayWrite bad = full;
    bad.layer = 2u;
    Check(!ApplyProgramTextureArrayWrite(spec, subs, pixels.GetData(), total, bad, &reason),
          "layer out of range rejected");
    bad = full;
    bad.mip = 2u;
    Check(!ApplyProgramTextureArrayWrite(spec, subs, pixels.GetData(), total, bad, &reason),
          "mip out of range rejected");
    bad = full;
    bad.size = 63u;
    Check(!ApplyProgramTextureArrayWrite(spec, subs, pixels.GetData(), total, bad, &reason),
          "whole-subresource size mismatch rejected");
    bad = partial;
    bad.width = 4u;
    Check(!ApplyProgramTextureArrayWrite(spec, subs, pixels.GetData(), total, bad, &reason),
          "partial rect out of range rejected");
    bad = partial;
    bad.row_pitch = 4u;
    Check(!ApplyProgramTextureArrayWrite(spec, subs, pixels.GetData(), total, bad, &reason),
          "partial row pitch shorter than row rejected");
    bad = partial;
    bad.size = 10u;
    Check(!ApplyProgramTextureArrayWrite(spec, subs, pixels.GetData(), total, bad, &reason),
          "partial source size too short rejected");
    bad = partial;
    bad.data = nullptr;
    Check(!ApplyProgramTextureArrayWrite(spec, subs, pixels.GetData(), total, bad, &reason),
          "null source rejected");

    uint64_t snapshot_hash_after = 1469598103934665603ull;
    for (uint64_t i = 0u; i < total; ++i)
    {
        snapshot_hash_after ^= pixels[static_cast<int>(i)];
        snapshot_hash_after *= 1099511628211ull;
    }
    Check(memcmp(before, pixels.GetData(), total) == 0
          && snapshot_hash_after == snapshot_hash_before,
          "rejected writes leave snapshot unchanged");

    // Contract: manager owns CPU authority, candidate hook swaps binding and retires old data.
    AnsiString manager_h, impl_cpp;
    Check(ReadSource(OS_TEXT("inc/hgl/scene/module/TextureManager.h"), manager_h)
          && ReadSource(OS_TEXT("src/Scene/module/texture/ProgramTextureArray.cpp"), impl_cpp),
          "program texture array sources readable");
    Check(Contains(manager_h, "RegisterProgramTextureArray")
          && Contains(manager_h, "BeginProgramTextureArrayInitialUpload")
          && Contains(manager_h, "BeginProgramTextureArrayUpdate")
          && Contains(manager_h, "CopyProgramTextureArraySnapshot")
          && Contains(manager_h, "ReleaseProgramTextureArray"),
          "TextureManager exposes managed CPU-authority array API");
    Check(Contains(impl_cpp, "BuildTextureCandidateSubresources")
          && Contains(impl_cpp, "BeginTextureCandidateUpload")
          && Contains(manager_h, "OnProgramTextureArrayPublish")
          && Contains(impl_cpp, "CommitProgramTextureArrayPublish")
          && Contains(impl_cpp, "SwapDataWith")
          && Contains(impl_cpp, "RefreshRegisteredTexture")
          && Contains(impl_cpp, "pending_texture_deletes_")
          && Contains(impl_cpp, "candidate-budget-exceeded")
          && Contains(impl_cpp, "stale-base-revision"),
          "manager update uses copy-on-write candidate, atomic publish and deferred old image");

    const OSString example_paths[3] = {
        OS_TEXT("example/Billboard/BillboardShowcase.cpp"),
        OS_TEXT("example/Shadow/InstanceShadowShowcase.cpp"),
        OS_TEXT("example/Shadow/CardShadowSelfExclusion.cpp"),
    };
    for (int i = 0; i < 3; ++i)
    {
        AnsiString source;
        const bool readable = ReadSource(example_paths[i], source);
        Check(readable, "program texture example readable");
        if (!readable)
            continue;
        Check(Contains(source, "RegisterProgramTextureArray")
              && Contains(source, "BeginProgramTextureArrayInitialUpload")
              && !Contains(source, "ChangeTexture2DArray")
              && !Contains(source, "CreateSSBO"),
              "example initializes through managed program texture authority");
        if (i == 1)
            Check(Contains(source, "BeginProgramTextureArrayUpdate")
                  && Contains(source, "GetProgramTextureArrayInfo")
                  && Contains(source, "BuildMaskLayerPixels"),
                  "instance shadow example rewrites one layer via candidate transaction");
    }

    if (failed == 0)
    {
        GLogInfo(u8"=== sc-tex: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== sc-tex: %d checks, %d failed ===", checks, failed);
    return 1;
}

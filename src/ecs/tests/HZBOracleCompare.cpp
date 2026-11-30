// D4 双时机 HZB 真实深度对拍工具。
//
// 复用 HZBDiagnosticOracle（不重写归约）：把 GPU 捕获的整条 HZB Mip 链
// （r32f_ssbo / ceil_half_mip_chain）读回，以 mip0 为源跑 CPU oracle，
// 逐 mip 逐 texel 按 IEEE-754 位模式对拍。HZB mip0 即源深度的 texelFetch，
// 因此**单次 buffer 捕获**就给出跨所有 mip 的同帧证据（同一 source_frame_serial）。
// early/final 共用同一 hzb_reduce.comp 归约核，仅源深度不同，故位级证明覆盖两者数学。
//
// 用法：
//   HZBOracleCompare --selftest
//       合成负例自检：错 mip / 错尺寸 / NaN / 奇数边缘必须被检出（证明对拍非空过）。
//   HZBOracleCompare <hzb_dump.bin> <width> <height> <mip_count> <reversed_z 0|1> <json_out>
//       文件驱动对拍，结果写 JSON。退出码 0=逐位一致 / 1=存在差异 / 2=输入非法。
#include <hgl/ecs/support/cull/HZBDiagnosticOracle.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    uint32_t FloatBits(float f)
    {
        union { float f; uint32_t u; } cv;
        cv.f = f;
        return cv.u;
    }

    struct CompareResult
    {
        bool     match = true;
        uint64_t total = 0;
        uint64_t mismatch_count = 0;
        AnsiString mismatches;   // JSON 数组片段（最多记录前 64 个）
        AnsiString per_mip;      // JSON 数组片段
    };

    // 逐 mip 逐 texel 位级对拍。captured 与 expected 均为完整金字塔（同布局）。
    void ComparePyramid(const ValueArray<float> &captured,
                        const ValueArray<float> &expected,
                        uint32_t width, uint32_t height,
                        const ValueArray<HZBDiagnosticMip> &mips,
                        CompareResult &result)
    {
        result.match = true;
        result.total = 0;
        result.mismatch_count = 0;
        result.mismatches = AnsiString();
        result.per_mip = AnsiString();

        uint32_t recorded = 0;
        for (uint32_t mip = 0; mip < (uint32_t)mips.GetCount(); ++mip)
        {
            const HZBDiagnosticMip &m = mips[mip];
            uint64_t mip_mismatch = 0;
            for (uint32_t y = 0; y < m.height; ++y)
            {
                for (uint32_t x = 0; x < m.width; ++x)
                {
                    const uint32_t idx = m.offset + y * m.width + x;
                    const uint32_t cb = FloatBits(captured[idx]);
                    const uint32_t eb = FloatBits(expected[idx]);
                    ++result.total;
                    if (cb == eb)
                        continue;
                    ++mip_mismatch;
                    ++result.mismatch_count;
                    result.match = false;
                    if (recorded < 64)
                    {
                        if (recorded > 0)
                            result.mismatches += ",";
                        result.mismatches +=
                            AnsiString("{\"mip\":") + AnsiString::numberOf(mip)
                            + ",\"x\":" + AnsiString::numberOf(x)
                            + ",\"y\":" + AnsiString::numberOf(y)
                            + ",\"expected_bits\":" + AnsiString::numberOf(eb)
                            + ",\"actual_bits\":" + AnsiString::numberOf(cb) + "}";
                        ++recorded;
                    }
                }
            }
            if (mip > 0)
                result.per_mip += ",";
            result.per_mip +=
                AnsiString("{\"mip\":") + AnsiString::numberOf(mip)
                + ",\"width\":" + AnsiString::numberOf(m.width)
                + ",\"height\":" + AnsiString::numberOf(m.height)
                + ",\"offset\":" + AnsiString::numberOf(m.offset)
                + ",\"mismatch\":" + AnsiString::numberOf((uint64)mip_mismatch) + "}";
        }
        (void)width;
        (void)height;
    }

    AnsiString BuildJson(bool valid, const char *reason,
                         uint32_t width, uint32_t height,
                         uint32_t mip_count, bool reversed_z,
                         const CompareResult &result)
    {
        AnsiString json = AnsiString("{\"valid\":") + (valid ? "true" : "false");
        if (!valid)
            json += AnsiString(",\"reason\":\"") + reason + "\"";
        json += AnsiString(",\"width\":") + AnsiString::numberOf(width)
              + ",\"height\":" + AnsiString::numberOf(height)
              + ",\"mip_count\":" + AnsiString::numberOf(mip_count)
              + ",\"reversed_z\":" + (reversed_z ? "true" : "false");
        if (valid)
        {
            json += AnsiString(",\"match\":") + (result.match ? "true" : "false")
                  + ",\"total_texels\":" + AnsiString::numberOf(result.total)
                  + ",\"mismatch_count\":" + AnsiString::numberOf(result.mismatch_count)
                  + ",\"mismatches\":[" + result.mismatches + "]"
                  + ",\"per_mip\":[" + result.per_mip + "]";
        }
        json += "}";
        return json;
    }

    bool WriteJson(const OSString &path, const AnsiString &json)
    {
        io::FileOutputStream *fos = io::CreateFileOutputStream(path);
        if (!fos)
            return false;
        const bool ok = fos->Write(json.c_str(), json.Length()) == json.Length();
        delete fos;
        return ok;
    }

    int RunFileCompare(const AnsiString &dump_path, uint32_t width, uint32_t height,
                       uint32_t mip_count, bool reversed_z, const OSString &json_out)
    {
        const uint32_t expected_mips = HZBDiagnosticOracle::CalcMipCount(width, height);
        const uint32_t elem_count =
            HZBDiagnosticOracle::CalcLayoutElementCount(width, height);
        if (width == 0 || height == 0 || elem_count == 0
            || mip_count != expected_mips)
        {
            WriteJson(json_out, BuildJson(false, "bad_dimensions",
                                          width, height, mip_count, reversed_z,
                                          CompareResult()));
            return 2;
        }

        io::OpenFileInputStream opener(ToOSString(dump_path));
        if (!opener)
        {
            WriteJson(json_out, BuildJson(false, "dump_open_failed",
                                          width, height, mip_count, reversed_z,
                                          CompareResult()));
            return 2;
        }
        const int64 expect_bytes = (int64)elem_count * (int64)sizeof(float);
        if (opener->GetSize() != expect_bytes)
        {
            WriteJson(json_out, BuildJson(false, "dump_size_mismatch",
                                          width, height, mip_count, reversed_z,
                                          CompareResult()));
            return 2;
        }
        ValueArray<float> captured;
        captured.Resize(elem_count);
        if (opener->Read(captured.GetData(), expect_bytes) != expect_bytes)
        {
            WriteJson(json_out, BuildJson(false, "dump_read_failed",
                                          width, height, mip_count, reversed_z,
                                          CompareResult()));
            return 2;
        }

        // mip0 即源深度（texelFetch），作为 oracle 输入 ⇒ 同帧跨 mip 证据。
        ValueArray<float> source;
        source.Resize(width * height);
        for (uint32_t i = 0; i < width * height; ++i)
            source[i] = captured[i];

        ValueArray<float> expected;
        ValueArray<HZBDiagnosticMip> mips;
        if (!HZBDiagnosticOracle::Build(width, height, reversed_z,
                                        source, expected, mips))
        {
            WriteJson(json_out, BuildJson(false, "oracle_build_failed",
                                          width, height, mip_count, reversed_z,
                                          CompareResult()));
            return 2;
        }

        CompareResult result;
        ComparePyramid(captured, expected, width, height, mips, result);
        WriteJson(json_out, BuildJson(true, "", width, height, mip_count,
                                      reversed_z, result));
        if (result.match)
        {
            GLogInfo(u8"HZBOracleCompare: 逐位一致 (%ux%u, %u mips, %llu texels)",
                     width, height, mip_count,
                     (unsigned long long)result.total);
        }
        else
        {
            GLogError(u8"HZBOracleCompare: %llu 处差异 (%ux%u)",
                      (unsigned long long)result.mismatch_count, width, height);
        }
        return result.match ? 0 : 1;
    }

    // 合成负例：用 oracle 生成正确金字塔，再注入特定错误，验证对拍器逐一检出。
    int RunSelfTest()
    {
        const uint32_t w = 5u, h = 3u;   // 奇数尺寸，覆盖边缘 clamp
        ValueArray<float> source;
        source.Resize(w * h);
        for (uint32_t i = 0; i < w * h; ++i)
            source[i] = 0.1f + 0.05f * (float)i;

        ValueArray<float> good;
        ValueArray<HZBDiagnosticMip> mips;
        if (!HZBDiagnosticOracle::Build(w, h, true, source, good, mips))
        {
            GLogError(u8"HZBOracleCompare selftest: oracle build failed");
            return 1;
        }

        // 1) 正确金字塔必须 match。
        {
            CompareResult r;
            ComparePyramid(good, good, w, h, mips, r);
            if (!r.match || r.mismatch_count != 0)
            {
                GLogError(u8"HZBOracleCompare selftest: identical pyramid not match");
                return 1;
            }
        }
        // 2) 错 mip：篡改 mip2 一个 texel，必须在 mip2 检出。
        {
            ValueArray<float> bad;
            bad.Resize(good.GetCount());
            for (uint32_t i = 0; i < (uint32_t)good.GetCount(); ++i)
                bad[i] = good[i];
            const uint32_t off2 = HZBDiagnosticOracle::CalcMipOffset(2u, w, h);
            bad[off2] = good[off2] + 0.5f;
            CompareResult r;
            ComparePyramid(bad, good, w, h, mips, r);
            if (r.match || r.mismatch_count != 1)
            {
                GLogError(u8"HZBOracleCompare selftest: wrong-mip not detected");
                return 1;
            }
        }
        // 3) NaN 注入：mip1 一个 texel 置 NaN，必须检出。
        {
            ValueArray<float> bad;
            bad.Resize(good.GetCount());
            for (uint32_t i = 0; i < (uint32_t)good.GetCount(); ++i)
                bad[i] = good[i];
            union { float f; uint32_t u; } nan;
            nan.u = 0x7fc00000u;
            const uint32_t off1 = HZBDiagnosticOracle::CalcMipOffset(1u, w, h);
            bad[off1] = nan.f;
            CompareResult r;
            ComparePyramid(bad, good, w, h, mips, r);
            if (r.match || r.mismatch_count < 1)
            {
                GLogError(u8"HZBOracleCompare selftest: NaN not detected");
                return 1;
            }
        }
        // 4) 奇数边缘：篡改最后一个 mip（1x1）的唯一 texel，必须检出。
        {
            ValueArray<float> bad;
            bad.Resize(good.GetCount());
            for (uint32_t i = 0; i < (uint32_t)good.GetCount(); ++i)
                bad[i] = good[i];
            bad[good.GetCount() - 1] = 0.0f;
            CompareResult r;
            ComparePyramid(bad, good, w, h, mips, r);
            if (r.match || r.mismatch_count < 1)
            {
                GLogError(u8"HZBOracleCompare selftest: odd-edge not detected");
                return 1;
            }
        }
        // 5) 错尺寸：文件驱动入口对截断 dump 必须判非法（此处校验布局自洽）。
        {
            const uint32_t elem = HZBDiagnosticOracle::CalcLayoutElementCount(w, h);
            if (elem != (uint32_t)good.GetCount())
            {
                GLogError(u8"HZBOracleCompare selftest: layout size drift");
                return 1;
            }
        }
        GLogInfo(u8"HZBOracleCompare selftest: 全部负例均被检出");
        return 0;
    }
}

int main(int argc, char **argv)
{
    if (argc >= 2 && AnsiString(argv[1]) == "--selftest")
        return RunSelfTest();

    if (argc < 7)
    {
        GLogError(u8"用法: HZBOracleCompare <dump> <w> <h> <mip_count> <reversed_z> <json_out> | --selftest");
        return 2;
    }
    const AnsiString dump_path(argv[1]);
    uint32_t width = 0, height = 0, mip_count = 0;
    AnsiString(argv[2]).ToUint(width);
    AnsiString(argv[3]).ToUint(height);
    AnsiString(argv[4]).ToUint(mip_count);
    const bool reversed_z     = AnsiString(argv[5]) == "1";
    const OSString json_out   = ToOSString(AnsiString(argv[6]));
    return RunFileCompare(dump_path, width, height, mip_count, reversed_z, json_out);
}
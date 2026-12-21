// TestResourceHandleCodec.cpp —— R1-5：句柄文本编码/解码的严格契约
//
// 背景：128 位身份超过 JSON number 可精确表达的 53 位，任何"按数字传给工具端"
// 的做法都会静默丢低位 = 换成另一个资源。因此协议层必须用**定点小写 hex**。
//
// 契约：
//   H1 编码恰好 32 个小写 hex；缓冲区不足时拒绝且不写入；
//   H2 编码/解码往返逐位一致（含 domain 高位为 1 的极端值）；
//   H3 长度不是 32 一律拒绝（含旧的 16 字符 64-bit 形式、33 字符、空串）；
//   H4 非法字符拒绝（大写、g-z、空格、横线、路径分隔符）；
//   H5 kind 必须与目标 Tag 一致（严禁"解出来再当别的类型用"）；
//   H6 domain 为 0 的编码拒绝；
//   H7 资源 URI / 文件名形状的文本不会被当作句柄解释；
//   H8 哈希覆盖全部 128 位（domain 与低位两个方向都必须敏感）。
//
// 纯 CPU：不依赖设备。
// 运行：`TestResourceHandleCodec`，退出码 0 = 全部通过。

#include <hgl/core/ResourceHandleCodec.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

using namespace hgl;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    /// 复制固定长度文本缓冲区（避免引入 CRT 字符串函数）。
    void CopyBuffer(char *dst, const char *src, const uint32 count)
    {
        for (uint32 i = 0; i < count; ++i)
            dst[i] = src[i];
    }

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceHandleCodec 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    uint32 StrLen(const char *text)
    {
        uint32 n = 0;
        while (text && text[n] != '\0')
            ++n;
        return n;
    }

    // ── H1/H2：编码形状与往返 ────────────────────────────────────────────
    void TestEncodeAndRoundtrip()
    {
        const uint64 domain = 0xFFFFFFFFFFFFFFFFull;   // 高位全 1（16 位旧布局必然截断）
        const GeometryHandle handle = GeometryHandle::Make(domain, GeometryHandle::SlotRef{0xABCDEFu, 0x87654321u});

        Check(handle.IsValid(), "H2 前置：句柄必须有效");

        char text[kResourceHandleHexBufferSize] = {};

        Check(EncodeResourceHandleHex(handle, text, sizeof(text)), "H1 编码必须成功");
        Check(StrLen(text) == kResourceHandleHexLength, "H1 编码长度必须是 32");
        Check(kResourceHandleHexLength == 32, "H1 约定的编码长度必须是 32");

        // 全部小写 hex。
        bool all_lower_hex = true;
        for (uint32 i = 0; i < kResourceHandleHexLength; ++i)
            if (ResourceHandleHexValue(text[i]) < 0 || (text[i] >= 'A' && text[i] <= 'F'))
                all_lower_hex = false;

        Check(all_lower_hex, "H1 编码必须全部是小写 hex 字符");

        // 高字在前：前 16 字符应是 domain 的全 f。
        bool domain_first = true;
        for (uint32 i = 0; i < 16; ++i)
            if (text[i] != 'f')
                domain_first = false;

        Check(domain_first, "H1 前 16 字符必须是 domain（高字在前）");

        GeometryHandle decoded;
        Check(DecodeResourceHandleHex(text, decoded), "H2 解码必须成功");
        Check(decoded == handle, "H2 往返必须逐位一致");
        Check(decoded.Domain() == domain, "H2 domain 必须完整还原（不得截断）");
        Check(decoded.Index() == handle.Index(), "H2 index 必须一致");
        Check(decoded.Generation() == handle.Generation(), "H2 generation 必须一致");

        // 缓冲区不足：拒绝且不写入。
        char small[8];
        for (uint32 i = 0; i < sizeof(small); ++i)
            small[i] = 'x';

        Check(!EncodeResourceHandleHex(handle, small, sizeof(small)), "H1 缓冲区不足必须拒绝");
        Check(small[0] == 'x', "H1 缓冲区不足时不得写入");
    }

    // ── H3：长度严格 ─────────────────────────────────────────────────────
    void TestLengthIsStrict()
    {
        GeometryHandle out;

        Check(!DecodeResourceHandleHex("", out), "H3 空串必须拒绝");
        Check(!DecodeResourceHandleHex("0123456789abcdef", out),
              "H3 旧的 16 字符 64-bit 形式必须拒绝");
        Check(!DecodeResourceHandleHex("0123456789abcdef0123456789abcdef0", out),
              "H3 33 字符必须拒绝");

        // 显式长度参数同样严格。
        Check(!DecodeResourceHandleHex("0123456789abcdef", 16u, out),
              "H3 显式长度 16 必须拒绝");

        char text[kResourceHandleHexBufferSize] = {};
        const GeometryHandle handle = GeometryHandle::Make(1, GeometryHandle::SlotRef{2, 3});
        Check(EncodeResourceHandleHex(handle, text, sizeof(text)), "H3 前置：编码必须成功");
        Check(!DecodeResourceHandleHex(text, 31u, out), "H3 显式长度 31 必须拒绝");
        Check(!DecodeResourceHandleHex(text, 33u, out), "H3 显式长度 33 必须拒绝");
    }

    // ── H4：字符严格（小写 hex）───────────────────────────────────────────
    void TestCharactersAreStrict()
    {
        GeometryHandle out;

        char text[kResourceHandleHexBufferSize] = {};
        const GeometryHandle handle = GeometryHandle::Make(1, GeometryHandle::SlotRef{2, 3});
        Check(EncodeResourceHandleHex(handle, text, sizeof(text)), "H4 前置：编码必须成功");

        // 大写
        char upper[kResourceHandleHexBufferSize];
        CopyBuffer(upper, text, sizeof(text));
        upper[0] = 'A';
        Check(!DecodeResourceHandleHex(upper, out), "H4 大写 hex 必须拒绝（协议要求小写）");

        // 非 hex 字母
        char bad_letter[kResourceHandleHexBufferSize];
        CopyBuffer(bad_letter, text, sizeof(text));
        bad_letter[5] = 'g';
        Check(!DecodeResourceHandleHex(bad_letter, out), "H4 'g' 必须拒绝");

        // 分隔符 / 路径形状
        char dashed[kResourceHandleHexBufferSize];
        CopyBuffer(dashed, text, sizeof(text));
        dashed[8] = '-';
        Check(!DecodeResourceHandleHex(dashed, out), "H4 横线必须拒绝");

        char slashed[kResourceHandleHexBufferSize];
        CopyBuffer(slashed, text, sizeof(text));
        slashed[0] = '/';
        Check(!DecodeResourceHandleHex(slashed, out), "H4 路径分隔符必须拒绝");

        char spaced[kResourceHandleHexBufferSize];
        CopyBuffer(spaced, text, sizeof(text));
        spaced[0] = ' ';
        Check(!DecodeResourceHandleHex(spaced, out), "H4 空格必须拒绝");
    }

    // ── H5：类型严格 ─────────────────────────────────────────────────────
    void TestKindMustMatchTag()
    {
        const GeometryHandle geo = GeometryHandle::Make(7, GeometryHandle::SlotRef{1, 1});

        char text[kResourceHandleHexBufferSize] = {};
        Check(EncodeResourceHandleHex(geo, text, sizeof(text)), "H5 前置：编码必须成功");

        GeometryHandle geo_out;
        Check(DecodeResourceHandleHex(text, geo_out), "H5 同类型解码必须成功");
        Check(geo_out == geo, "H5 同类型往返必须一致");

        // 用纹理类型去解码几何句柄：必须失败，绝不"勉强接受"。
        TextureHandle tex_out;
        Check(!DecodeResourceHandleHex(text, tex_out), "H5 kind 不符必须拒绝");
        Check(!tex_out.IsValid(), "H5 失败时不得写出半个句柄");
    }

    // ── H6：domain 为 0 拒绝 ─────────────────────────────────────────────
    void TestZeroDomainRejected()
    {
        // 手工构造：低字 kind=Geometry，高字 0（无域）。
        char text[kResourceHandleHexBufferSize] = {};
        Check(EncodeResourceHandleWords(0x0000000000000001ull, 0ull, text, sizeof(text)),
              "H6 前置：词级编码必须成功");

        GeometryHandle out;
        Check(!DecodeResourceHandleHex(text, out), "H6 domain 为 0 必须拒绝");
    }

    // ── H6b：generation=0 与未知 kind 拒绝 ──────────────────────────────
    void TestInvalidBitPatternsRejected()
    {
        char text[kResourceHandleHexBufferSize] = {};

        // 低字 kind=Geometry(1)，index=1，generation=0 → 代际 0 保留给无效句柄。
        const uint64 zero_generation_low = 0x0000000000000001ull | (1ull << 8);
        Check(EncodeResourceHandleWords(zero_generation_low, 9ull, text, sizeof(text)),
              "H6b 前置：词级编码必须成功");

        GeometryHandle out;
        Check(!DecodeResourceHandleHex(text, out), "H6b generation=0 必须拒绝");
        Check(!out.IsValid(), "H6b 失败不得写出句柄");

        // 未知 kind = 200（不在已定义区间内）。
        const uint64 unknown_kind_low = 200ull | (1ull << 8) | (1ull << 32);
        Check(EncodeResourceHandleWords(unknown_kind_low, 9ull, text, sizeof(text)),
              "H6b 前置：未知 kind 的词级编码必须成功");

        Check(!DecodeResourceHandleHex(text, out), "H6b 未知 kind 必须拒绝");
        Check(!out.IsValid(), "H6b 失败不得写出句柄");
    }

    // ── H7：URI / 文件路径不会被当成句柄 ─────────────────────────────────
    void TestUriShapesAreNotHandles()
    {
        GeometryHandle out;

        const char *candidates[] =
        {
            "res/image/PeachHouse.Tex2D",
            "texfile:res/image/a.png",
            "rtex:main:color",
            "0123456789abcdef0123456789abcdef.Tex2D",
            "0000000000000000",
        };

        for (uint32 i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i)
            Check(!DecodeResourceHandleHex(candidates[i], out),
                  "H7 资源 URI / 路径形状的文本不得被解释为运行时句柄");
    }

    // ── H8：哈希覆盖全部 128 位 ──────────────────────────────────────────
    void TestHashCoversBothWords()
    {
        const ResourceHandleHasher hasher;

        const uint64 domain = 0x1234567890ABCDEFull;
        const GeometryHandle base = GeometryHandle::Make(domain, GeometryHandle::SlotRef{10, 20});

        const GeometryHandle other_index      = GeometryHandle::Make(domain, GeometryHandle::SlotRef{11, 20});
        const GeometryHandle other_generation = GeometryHandle::Make(domain, GeometryHandle::SlotRef{10, 21});
        const GeometryHandle other_domain     = GeometryHandle::Make(domain + 1u, GeometryHandle::SlotRef{10, 20});

        Check(hasher(base) != hasher(other_index), "H8 哈希必须对 index 敏感");
        Check(hasher(base) != hasher(other_generation), "H8 哈希必须对 generation 敏感");
        Check(hasher(base) != hasher(other_domain),
              "H8 哈希必须对 domain（高字）敏感 —— 低位相同也不得同桶");
        Check(hasher(base) == hasher(GeometryHandle::Make(domain, GeometryHandle::SlotRef{10, 20})),
              "H8 同一句柄的哈希必须稳定");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceHandleCodec"));

    TestEncodeAndRoundtrip();
    TestLengthIsStrict();
    TestCharactersAreStrict();
    TestKindMustMatchTag();
    TestZeroDomainRejected();
    TestInvalidBitPatternsRejected();
    TestUriShapesAreNotHandles();
    TestHashCoversBothWords();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceHandleCodec: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceHandleCodec: %d 项全部通过 ===", g_passed);
    return 0;
}

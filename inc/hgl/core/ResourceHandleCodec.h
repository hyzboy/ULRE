#pragma once

/**
 * ResourceHandleCodec —— 句柄的**文本/协议**编码。
 *
 * 为什么必须单独规定：
 *   - 128 位身份超过 IEEE-754 双精度可精确表达的 53 位，**不能**作为 JSON number
 *     传给 JavaScript/工具端（会静默丢低位，等于换成另一个资源）；
 *   - 十六进制定点长度让「截断」变成可判定的字符串长度错误，而不是数值误差；
 *   - 句柄不是资产 URI：它是**本进程本引擎实例**的运行时身份，禁止写进资源文件
 *     或当作跨进程持久标识。跨进程比较必须同时携带 engine/device 世代。
 *
 * 线格式：恰好 32 个小写十六进制字符，**高字在前**（domain 先读，便于人眼核对）：
 *
 *   [0..15]  = high word（domain_id）的 16 位 hex
 *   [16..31] = low  word（kind | slot | generation）的 16 位 hex
 *
 * 解码是**类型严格**的：解出的 kind 与目标 Tag 不符时返回 false，
 * 绝不「先解出来再当作别的类型用」—— 那与跨类型伪造没有任何区别。
 */

#include <hgl/core/ResourceHandle.h>

namespace hgl
{
    /// 合法编码长度（16 字节 × 2）。
    inline constexpr uint32 kResourceHandleHexLength = 32;
    /// 含结尾 NUL 的缓冲区长度。
    inline constexpr uint32 kResourceHandleHexBufferSize = kResourceHandleHexLength + 1;

    inline const char kResourceHandleHexDigits[17] = "0123456789abcdef";

    inline int ResourceHandleHexValue(const char c) noexcept
    {
        if (c >= '0' && c <= '9')
            return c - '0';

        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;

        // 大写不接受：协议要求定点小写，避免同一句柄出现两种文本形式。
        return -1;
    }

    /// 把两个字编码成 32 字符小写 hex + NUL。缓冲区不足返回 false 且不写入。
    inline bool EncodeResourceHandleWords(const uint64 low_word,
                                          const uint64 high_word,
                                          char *out,
                                          const uint32 out_size) noexcept
    {
        if (!out || out_size < kResourceHandleHexBufferSize)
            return false;

        const uint64 words[2] = { high_word, low_word };

        for (uint32 w = 0; w < 2; ++w)
        {
            const uint64 value = words[w];

            for (uint32 i = 0; i < 16; ++i)
            {
                const uint32 nibble = static_cast<uint32>((value >> ((15u - i) * 4u)) & 0xFu);
                out[w * 16u + i] = kResourceHandleHexDigits[nibble];
            }
        }

        out[kResourceHandleHexLength] = '\0';
        return true;
    }

    template<typename Tag>
    inline bool EncodeResourceHandleHex(const ResourceHandle<Tag> &handle,
                                        char *out,
                                        const uint32 out_size) noexcept
    {
        return EncodeResourceHandleWords(handle.LowWord(), handle.HighWord(), out, out_size);
    }

    /**
     * 解码 32 字符小写 hex。
     *
     * 拒绝：长度不是 32（含旧的 16 位 64-bit 形式）、任何非小写 hex 字符、
     * kind 与 Tag 不符、domain 为 0。
     */
    template<typename Tag>
    inline bool DecodeResourceHandleHex(const char *text,
                                        const uint32 length,
                                        ResourceHandle<Tag> &out) noexcept
    {
        if (!text || length != kResourceHandleHexLength)
            return false;

        uint64 words[2] = { 0, 0 };

        for (uint32 w = 0; w < 2; ++w)
        {
            uint64 value = 0;

            for (uint32 i = 0; i < 16; ++i)
            {
                const int digit = ResourceHandleHexValue(text[w * 16u + i]);
                if (digit < 0)
                    return false;

                value = (value << 4) | static_cast<uint64>(digit);
            }

            words[w] = value;
        }

        const ResourceHandle<Tag> decoded = ResourceHandle<Tag>::FromRaw(words[1], words[0]);

        // 类型严格 + 域非 0；不做「尽力而为」的转换。
        if (!decoded.IsValid() || !decoded.IsKindOfTag())
            return false;

        out = decoded;
        return true;
    }

    /// 以 NUL 结尾的字符串解码（长度必须恰为 32）。
    template<typename Tag>
    inline bool DecodeResourceHandleHex(const char *text, ResourceHandle<Tag> &out) noexcept
    {
        if (!text)
            return false;

        uint32 length = 0;
        while (text[length] != '\0')
        {
            if (length >= kResourceHandleHexLength)
                return false;   // 过长：不要继续读，直接拒绝。

            ++length;
        }

        return DecodeResourceHandleHex<Tag>(text, length, out);
    }
}//namespace hgl

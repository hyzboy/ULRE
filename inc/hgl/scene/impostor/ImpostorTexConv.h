#pragma once

#include<hgl/scene/impostor/ImpostorCapture.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene::impostor
{
    enum class ImpostorTexConvStatus : uint8_t
    {
        Ok = 0,
        InvalidInput,
        TexConvNotFound,
        RuntimeMissing,
        ProcessFailed,
        Timeout,
        OutputMissing,
        DecodeFailed,
        FormatMismatch,
        IoFailed,
    };

    enum class ImpostorTexConvFormat : uint8_t
    {
        RGBA8 = 0,
        R8 = 1,
    };

    struct ImpostorTexConvOptions
    {
        /// 为空时自动查找：环境变量 ULRE_TEXCONV_EXE、当前程序目录、仓库构建目录。
        OSString texconv_executable;
        uint32_t timeout_ms = 60000u;
        bool keep_temporary_files = false;
    };

    struct ImpostorTexConvResult
    {
        ImpostorTexConvStatus status = ImpostorTexConvStatus::Ok;
        AnsiString message;
        AnsiString log;
        AnsiString output_path;
        AnsiString format_name;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t mipmaps = 0u;
        /// 验证通过的 level0 像素字节（RGBA8 为 4 字节/像素，R8 为 1 字节/像素）。
        ValueArray<uint8_t> level0_bytes;

        bool IsOk() const noexcept { return status == ImpostorTexConvStatus::Ok; }
    };

    struct ImpostorTexConvRequest
    {
        OSString input_image;
        ImpostorTexConvFormat format = ImpostorTexConvFormat::RGBA8;
        /// 输出路径的基名（不带扩展名）；TexConv 会写出 <output_base>.Tex2D。
        OSString output_base_path;
        uint32_t expected_width = 0u;
        uint32_t expected_height = 0u;
    };

    const char *GetImpostorTexConvStatusName(ImpostorTexConvStatus status) noexcept;
    const char *GetImpostorTexConvFormatName(ImpostorTexConvFormat format) noexcept;

    /// 调用真实 TexConv CLI 将 PNG/TGA 转换为无 mip 的 `.Tex2D`（明确 no-mip 基线），
    /// 并用引擎 `DecodeTexture2DFromFileBytes` 校验格式、尺寸、头数据和像素字节。
    bool RunImpostorTexConv(const ImpostorTexConvRequest &request,
                            const ImpostorTexConvOptions &options,
                            ImpostorTexConvResult &out);

    /// 深度通道离线 R8 输入链：从捕获的 RGBA 深度图取 R 字节写临时单通道 8-bit TGA，
    /// 再经真实 TexConv `/gray /discard_alpha /R:R8`（无 mip）转换并逐字节校验
    /// `.Tex2D` 为 VK_FORMAT_R8_UNORM。
    /// 覆盖度不从 R8 深度纹理恢复（由 ShadedColor/BaseColor 的 alpha 提供）。
    bool ConvertImpostorDepthToR8WithTexConv(const ImpostorChannelImage &depth_image,
                                             const OSString &output_base_path,
                                             const ImpostorTexConvOptions &options,
                                             ImpostorTexConvResult &out);

    /// 语义化离线 mip 链：按通道语义做 2x2 盒式降采样。
    /// - 颜色/覆盖：只对有效覆盖像素平均 RGB，输出 alpha 为覆盖面积比例；
    /// - 法线：只平均有效覆盖像素的模型空间法线并重新归一化（保留负 Z 符号）；
    /// - 材质/自发光：可用 `coverage_source` 的 alpha 排除透明像素，再分别做 ORM 平均/发射与 fresnel 平均；
    /// - 深度：只平均 Depth.G 覆盖有效的 R 深度值。
    /// 输出 levels[0] 为 base 原图副本，之后逐级降至 1x1。
    bool GenerateImpostorSemanticMipLevels(const ImpostorChannelImage &base,
                                           ImpostorChannel channel,
                                           const ImpostorChannelImage *coverage_source,
                                           ManagedArray<ImpostorChannelImage> &out_levels,
                                           AnsiString &out_message);

    /// 将语义化 mip 链写成引擎 `.Tex2D`：Depth 写 R8 单通道，其余写 RGBA8；
    /// 含完整 mip 链并通过 `DecodeTexture2DFromFileBytes` 自检。
    /// 因引擎 `.Tex2D` mip 布局按 2 的幂计算，非 2 的幂尺寸返回 InvalidInput。
    bool WriteImpostorSemanticMipTex2D(const OSString &output_path,
                                       const ImpostorChannelImage &base,
                                       ImpostorChannel channel,
                                       const ImpostorChannelImage *coverage_source,
                                       ImpostorTexConvResult &out);
}

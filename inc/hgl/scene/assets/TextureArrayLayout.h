#pragma once

#include <hgl/scene/SceneIncludes.h>
#include <hgl/scene/assets/TextureArraySpec.h>
#include <hgl/scene/texture/TextureLoader.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

namespace hgl::scene
{
    enum class TextureArrayMipPolicy : uint8
    {
        Source = 0,
        Generate,
    };

    enum class TextureArrayLayerMode : uint8
    {
        CopySourceMips = 0,
        CopyBaseThenGenerate,
    };

    enum class TextureArrayLayerError : uint8
    {
        None = 0,
        InvalidContract,
        SizeMismatch,
        FormatMismatch,
        SourceMipsInvalid,
        SourceMipsInsufficient,
        CompressedGenerationUnsupported,
        DeviceCapabilityMissing,
    };

    /// 已验证的数组契约；格式映射到 Vulkan 格式只为运行时使用，写盘仍只写文本名。
    struct TextureArrayLayout
    {
        uint32              width = 0;
        uint32              height = 0;
        uint32              mipmaps = 0;
        TexPixelFormat      pixel_format{};
        VkFormat            format = VK_FORMAT_UNDEFINED;
        TextureArrayMipPolicy policy = TextureArrayMipPolicy::Source;
    };

    struct TextureArrayLayerPlan
    {
        TextureArrayLayerMode mode = TextureArrayLayerMode::CopySourceMips;
        uint32 copy_mips = 0;
        uint32 generate_mips = 0;
        uint64 logical_bytes = 0;
    };

    struct TextureArrayByteBudget
    {
        uint64 logical_bytes = 0;      ///< 目标数组全部目标 mip 的显存占用
        uint64 io_bytes = 0;           ///< 实际源文件读取量
        uint64 upload_bytes = 0;       ///< 进入 staging 的字节
        uint64 staging_peak_bytes = 0; ///< 按并发额度和对齐估算的峰值
    };

    /// 从规范文本名解析 TexPixelFormat；底层复用 TextureLoader 唯一格式表。
    bool ParseTexturePixelFormatName(const AnsiString &name, TexPixelFormat &out_pixel_format);
    const char *GetTexturePixelFormatName(const TexPixelFormat &pixel_format);

    /// 解析并校验模式 2 契约中的尺寸、格式、mip 级数和策略。
    bool MakeTextureArrayLayout(const TextureArraySpec &spec,
                                TextureArrayLayout &out_layout,
                                AnsiString *out_error = nullptr);

    const char *GetTextureArrayMipPolicyName(TextureArrayMipPolicy policy);
    const char *GetTextureArrayLayerErrorName(TextureArrayLayerError error);

    /// 单层是否可装配，以及拷贝/生成哪些 mip。纯函数，不读盘、不创建 GPU 对象。
    bool PlanTextureArrayLayer(const TextureArrayLayout &layout,
                               uint32 source_width,
                               uint32 source_height,
                               VkFormat source_format,
                               uint32 source_mipmaps,
                               bool device_can_generate,
                               TextureArrayLayerPlan *out_plan,
                               TextureArrayLayerError *out_error = nullptr);

    /// 计算单层目标 mip 链的逻辑字节数。
    bool ComputeTextureArrayLayerBytes(const TextureArrayLayout &layout,
                                       uint64 &out_bytes,
                                       AnsiString *out_error = nullptr);

    /**
     * 汇总字节预算。source_file_bytes 是各层实际文件大小（含容器头与可能不拷入的尾部 mip），
     * staging_bytes 是实际进入暂存缓冲的大小。peak 只统计最多 max_inflight_layers 个在途任务，
     * 每层按 staging_alignment 向上对齐后取最大的若干份之和。
     */
    bool ComputeTextureArrayBudget(const TextureArrayLayout &layout,
                                   const uint64 *source_file_bytes,
                                   const uint64 *staging_bytes,
                                   int layer_count,
                                   int max_inflight_layers,
                                   uint64 staging_alignment,
                                   TextureArrayByteBudget &out_budget,
                                   AnsiString *out_error = nullptr);
}

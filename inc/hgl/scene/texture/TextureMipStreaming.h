#pragma once

#include <hgl/scene/SceneIncludes.h>
#include <hgl/scene/texture/TextureLoader.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/String.h>

namespace hgl::scene
{
    /// 创建时的固定画质策略。它是资产/缓存身份的一部分；当前需求不改变它。
    struct TextureMipPolicy
    {
        uint32 max_dimension = 0;       ///< 0=非流送；否则为预计算分配上限
        uint32 initial_mip_limit = 64;  ///< 首次覆盖的低清尺寸
    };

    /// 严格 Mip 资产错误：运行时只诊断，不生成、缩放或退回整读。
    enum class TextureMipError : uint8
    {
        None = 0,
        InvalidHeader,
        InvalidDimensions,
        InvalidFormat,
        MissingRequiredMipChain,
        AllocationLevelUnsupported,
        InvalidQualityLimit,
        InvalidInitialTail,
        RangeOutOfBounds,
        TruncatedSource,
        UnsupportedSourceRange,
        InvalidChunk,
        InvalidBudget,
    };

    struct TextureMipLevel
    {
        uint32 width = 0;
        uint32 height = 0;
        uint64 face_bytes = 0;       ///< 单个面/层该级存储字节（含既有小级别最少 8 字节约定）
        uint64 stored_bytes = 0;     ///< 文件中该级总字节（Cube=face_bytes*6，其余=face_bytes）
        uint64 file_offset = 0;      ///< 从文件起点计，包含 TextureFileHeader
    };

    struct TextureMipLayout
    {
        uint32 source_width = 0;
        uint32 source_height = 0;
        uint32 source_mipmaps = 0;
        uint32 faces = 1;            ///< 2D=1，Cube=6
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32 pixel_bits = 0;
        uint32 required_mipmaps = 0;
        uint64 payload_bytes = 0;
        ValueArray<TextureMipLevel> levels;
    };

    /// 固定分配方案：分配尺寸创建后不变；当前需求只决定加载进度。
    struct TextureMipPlan
    {
        uint32 allocated_width = 0;
        uint32 allocated_height = 0;
        uint32 allocated_mipmaps = 0;       ///< 非 Sparse 完整图像链
        uint32 base_source_mip = 0;         ///< 源 Mip 映射到目标 Mip0
        uint32 initial_tail_mip = 0;        ///< 首次覆盖加载的目标级别起点（加载至链尾）
        uint64 allocated_bytes = 0;         ///< 目标图像链逻辑分配量（含 faces/layers）
        uint64 initial_payload_bytes = 0;   ///< 首次覆盖实际读取/上传的像素字节
    };

    struct TextureMipChunk
    {
        uint32 target_mip = 0;
        uint32 target_width = 0;
        uint32 target_height = 0;
        uint32 y = 0;                       ///< 目标区域起始行/块行
        uint32 face = 0;                    ///< Cube 单面分块时的目标层/面
        uint32 width = 0;
        uint32 height = 0;
        uint64 source_offset = 0;           ///< 从文件起点计的精确读取起点
        uint64 payload_bytes = 0;           ///< 紧凑行/块行的字节数
    };

    const char *GetTextureMipErrorName(TextureMipError error);
    AnsiString DescribeTextureMipError(TextureMipError error, const OSString &source);

    /// 从头部/已解码格式构造权威源链。只做纯 CPU 计算，不读盘。
    bool BuildTextureMipLayout(const TextureFileHeader &header, VkFormat format,
                               TextureMipLayout &out, TextureMipError *error = nullptr);

    /// 校验声明的源链是否与真实级别相符；file_size 为 0 只校验声明完整性。
    bool ValidateTextureMipLayout(const TextureMipLayout &layout, uint64 file_size,
                                  TextureMipError *error = nullptr);

    /// 要求完整 Mip 分类必须提供完整链。按上限映射到真实级别；找不到就报错。
    bool PlanTextureMipAllocation(const TextureMipLayout &layout, uint32 max_dimension,
                                  uint32 initial_mip_limit, uint32 layers,
                                  TextureMipPlan &out, TextureMipError *error = nullptr);

    /// 取得单个目标 Mip 在主线程用于上传的紧凑区域，可拆分为多个严格预算任务。
    bool PlanTextureMipChunk(const TextureMipLayout &layout, const TextureMipPlan &plan,
                             uint32 target_mip, uint32 start_y, uint32 max_y, uint32 max_bytes,
                             TextureMipChunk &out, TextureMipError *error = nullptr, uint32 face = 0);

    /// 计算屏幕占用估算的目标尺寸（不超过分配上限，返回 2 的幂/裁剪后实际尺寸）。
    uint32 EstimateTextureDemandDimension(float world_size, float distance_to_camera,
                                         float vertical_fov_radians, uint32 viewport_height,
                                         float texels_per_screen_pixel, uint32 allocated_max_dimension);
}
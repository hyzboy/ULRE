#pragma once

#include<hgl/CoreType.h>
#include<hgl/serialize/EnumMeta.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene::impostor
{
    inline constexpr uint32_t kImpostorSpecSchema = 1u;
    /// explicit_approximate 的 Material.A 编码算法版本；发布资产通过 material_policy 识别该语义。
    inline constexpr uint32_t kImpostorMaterialApproximationVersion = 1u;

    enum class ImpostorStorageKind : uint8_t
    {
        TextureArray = 0,
        Atlas2D = 1,
    };

    enum class ImpostorMaterialPolicy : uint8_t
    {
        Strict = 0,
        ExplicitApproximate = 1,
    };

    inline constexpr const char *GetImpostorStorageKindName(ImpostorStorageKind kind) noexcept
    {
        return kind == ImpostorStorageKind::Atlas2D ? "atlas_2d" : "texture_array";
    }

    inline constexpr const char *GetImpostorMaterialPolicyName(ImpostorMaterialPolicy policy) noexcept
    {
        return policy == ImpostorMaterialPolicy::ExplicitApproximate ? "explicit_approximate" : "strict";
    }
    inline constexpr uint32_t kImpostorViewLimit = 2048u;
    inline constexpr uint32_t kImpostorChannelCount = 6u;

    enum class ImpostorMaterialMode : uint8_t
    {
        FixedColor = 0,
        PBRSurface = 1,
    };

    enum class ImpostorViewDistribution : uint8_t
    {
        HorizontalRing = 0,
        LimitedPitchBand = 1,
        UpperHemisphere = 2,
        FullSphere = 3,
        Octahedral = 4,
    };

    enum class ImpostorCoverageMode : uint8_t
    {
        Opaque = 0,
        AlphaTest = 1,
        AlphaBlendRejected = 2,
        DitherRejected = 3,
    };

    enum class ImpostorDepthEncoding : uint8_t
    {
        None = 0,
        Unorm8 = 1,
    };

    /// 运行时快照纹理的 GPU 输出格式。生成路径在 VRAM 内由 compute shader
    /// 直接转换到目标格式，不回读 CPU，也不写任何 .Tex2D 文件。
    enum class ImpostorOutputFormat : uint8_t
    {
        RGBA8UN = 0,
        RGB5A1 = 1,
        R8UN = 2,
    };

    enum class ImpostorOutsidePolicy : uint8_t
    {
        FallbackToModel = 0,
        NearestEdge = 1,
    };

    enum class ImpostorGenerationStrategy : uint8_t
    {
        Full = 0,
        OnDemand = 1,
    };

    enum class ImpostorViewState : uint8_t
    {
        Missing = 0,
        Queued = 1,
        Capturing = 2,
        Ready = 3,
        Failed = 4,
    };

    enum class ImpostorMissingViewPolicy : uint8_t
    {
        FallbackToModel = 0,
        NearestReadyWithinAngle = 1,
    };

    enum class ImpostorChannel : uint8_t
    {
        ShadedColor = 0,
        BaseColor = 1,
        Normal = 2,
        Material = 3,
        Emissive = 4,
        Depth = 5,
    };

    enum class ImpostorStatus : uint8_t
    {
        Idle = 0,
        Queued,
        Capturing,
        Ready,
        Cancelled,
        Failed,
    };

    enum class ImpostorStatusReason : uint8_t
    {
        None = 0,
        InvalidSpec,
        UnsupportedMaterial,
        ResourceNotReady,
        GpuFailed,
        Cancelled,
        DeviceLost,
        IoFailed,
        OutOfMemory,
    };

    struct ImpostorViewDistributionSpec
    {
        ImpostorViewDistribution distribution = ImpostorViewDistribution::UpperHemisphere;
        uint32_t azimuth_count = 8u;
        uint32_t elevation_count = 4u;
        float base_elevation_deg = 0.0f;
        float min_elevation_deg = 0.0f;
        float max_elevation_deg = 0.0f;
    };

    struct ImpostorGenerateSpec
    {
        uint32_t schema = kImpostorSpecSchema;
        AnsiString name;
        AnsiString model_uri;
        ImpostorMaterialMode mode = ImpostorMaterialMode::PBRSurface;
        ImpostorViewDistributionSpec views;
        ImpostorDepthEncoding depth = ImpostorDepthEncoding::None;
        ImpostorGenerationStrategy strategy = ImpostorGenerationStrategy::Full;
        uint64_t source_version = 1u;
        ImpostorMaterialPolicy material_policy = ImpostorMaterialPolicy::Strict;
        ImpostorOutputFormat channel_formats[kImpostorChannelCount] = {
            ImpostorOutputFormat::RGBA8UN,
            ImpostorOutputFormat::RGBA8UN,
            ImpostorOutputFormat::RGBA8UN,
            ImpostorOutputFormat::RGBA8UN,
            ImpostorOutputFormat::RGBA8UN,
            ImpostorOutputFormat::RGBA8UN,
        };
        uint32_t width = 256u;
        uint32_t height = 256u;
        float alpha_cutoff = 0.5f;
        float light_direction[3] = { 0.2f, 0.7f, 0.68f };
        float light_color[3] = { 1.0f, 0.98f, 0.94f };
        float ambient_color[3] = { 0.22f, 0.24f, 0.28f };

        constexpr ImpostorOutputFormat GetChannelFormat(const ImpostorChannel channel) const noexcept
        {
            const uint32_t idx = static_cast<uint32_t>(channel);
            return idx < kImpostorChannelCount ? channel_formats[idx] : ImpostorOutputFormat::RGBA8UN;
        }

        constexpr void SetChannelFormat(const ImpostorChannel channel, const ImpostorOutputFormat format) noexcept
        {
            const uint32_t idx = static_cast<uint32_t>(channel);
            if (idx < kImpostorChannelCount)
                channel_formats[idx] = format;
        }

        constexpr void SetAllChannelFormats(const ImpostorOutputFormat format) noexcept
        {
            for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
                channel_formats[i] = format;
        }
    };

    constexpr bool ImpostorChannelRequired(const ImpostorMaterialMode mode, const ImpostorChannel channel) noexcept
    {
        if (channel < ImpostorChannel::ShadedColor || channel >= ImpostorChannel::Depth)
            return false;
        if (channel == ImpostorChannel::ShadedColor)
            return true;
        return mode == ImpostorMaterialMode::PBRSurface;
    }

    constexpr const char *GetImpostorMaterialModeName(const ImpostorMaterialMode mode) noexcept
    {
        return mode == ImpostorMaterialMode::FixedColor ? "fixed_color" : "pbr_surface";
    }

    constexpr const char *GetImpostorDistributionName(const ImpostorViewDistribution distribution) noexcept
    {
        switch (distribution)
        {
        case ImpostorViewDistribution::HorizontalRing: return "horizontal_ring";
        case ImpostorViewDistribution::LimitedPitchBand: return "limited_pitch_band";
        case ImpostorViewDistribution::UpperHemisphere: return "upper_hemisphere";
        case ImpostorViewDistribution::FullSphere: return "full_sphere";
        case ImpostorViewDistribution::Octahedral: return "octahedral";
        default: return "unknown";
        }
    }

    constexpr const char *GetImpostorOutputFormatName(const ImpostorOutputFormat format) noexcept
    {
        switch (format)
        {
        case ImpostorOutputFormat::RGB5A1: return "rgb5a1";
        case ImpostorOutputFormat::R8UN: return "r8un";
        default: return "rgba8un";
        }
    }

    constexpr uint32_t GetImpostorOutputBytesPerPixel(const ImpostorOutputFormat format) noexcept
    {
        switch (format)
        {
        case ImpostorOutputFormat::RGB5A1: return 2u;
        case ImpostorOutputFormat::R8UN: return 1u;
        default: return 4u;
        }
    }

    constexpr const char *GetImpostorChannelName(const ImpostorChannel channel) noexcept
    {
        switch (channel)
        {
        case ImpostorChannel::ShadedColor: return "shaded_color";
        case ImpostorChannel::BaseColor: return "base_color";
        case ImpostorChannel::Normal: return "normal";
        case ImpostorChannel::Material: return "material";
        case ImpostorChannel::Emissive: return "emissive";
        case ImpostorChannel::Depth: return "depth";
        default: return "unknown";
        }
    }

    constexpr const char *GetImpostorStatusName(const ImpostorStatus status) noexcept
    {
        switch (status)
        {
        case ImpostorStatus::Idle: return "idle";
        case ImpostorStatus::Queued: return "queued";
        case ImpostorStatus::Capturing: return "capturing";
        case ImpostorStatus::Ready: return "ready";
        case ImpostorStatus::Cancelled: return "cancelled";
        case ImpostorStatus::Failed: return "failed";
        default: return "unknown";
        }
    }

    inline constexpr ImpostorChannel ImpostorViewChannels[] = {
        ImpostorChannel::ShadedColor,
        ImpostorChannel::BaseColor,
        ImpostorChannel::Normal,
        ImpostorChannel::Material,
        ImpostorChannel::Emissive,
        ImpostorChannel::Depth,
    };
}

HGL_ENUM_BEGIN(hgl::scene::impostor::ImpostorMaterialMode)
    HGL_ENUM_ITEM_NAME(FixedColor, "fixed_color", "固定捕获光照 RGBA")
    HGL_ENUM_ITEM_NAME(PBRSurface, "pbr_surface", "多通道 PBR 前向重建")
HGL_ENUM_END(hgl::scene::impostor::ImpostorMaterialMode)

HGL_ENUM_BEGIN(hgl::scene::impostor::ImpostorViewDistribution)
    HGL_ENUM_ITEM_NAME(HorizontalRing, "horizontal_ring", "水平环")
    HGL_ENUM_ITEM_NAME(LimitedPitchBand, "limited_pitch_band", "有限俯仰带")
    HGL_ENUM_ITEM_NAME(UpperHemisphere, "upper_hemisphere", "上半球")
    HGL_ENUM_ITEM_NAME(FullSphere, "full_sphere", "全方向球面")
    HGL_ENUM_ITEM_NAME(Octahedral, "octahedral", "八面体分布")
HGL_ENUM_END(hgl::scene::impostor::ImpostorViewDistribution)

HGL_ENUM_BEGIN(hgl::scene::impostor::ImpostorDepthEncoding)
    HGL_ENUM_ITEM_NAME(None, "none", "无深度")
    HGL_ENUM_ITEM_NAME(Unorm8, "unorm8", "8-bit UNORM 量化深度")
HGL_ENUM_END(hgl::scene::impostor::ImpostorDepthEncoding)

HGL_ENUM_BEGIN(hgl::scene::impostor::ImpostorOutputFormat)
    HGL_ENUM_ITEM_NAME(RGBA8UN, "rgba8un", "RGBA8 UNORM 32-bit")
    HGL_ENUM_ITEM_NAME(RGB5A1, "rgb5a1", "R5G5B5A1 UNORM 16-bit 打包")
    HGL_ENUM_ITEM_NAME(R8UN, "r8un", "R8 UNORM 8-bit 单通道")
HGL_ENUM_END(hgl::scene::impostor::ImpostorOutputFormat)

HGL_ENUM_BEGIN(hgl::scene::impostor::ImpostorStorageKind)
    HGL_ENUM_ITEM_NAME(TextureArray, "texture_array", "纹理数组逐层存储")
    HGL_ENUM_ITEM_NAME(Atlas2D, "atlas_2d", "二维纹理图集")
HGL_ENUM_END(hgl::scene::impostor::ImpostorStorageKind)

HGL_ENUM_BEGIN(hgl::scene::impostor::ImpostorMaterialPolicy)
    HGL_ENUM_ITEM_NAME(Strict, "strict", "不支持的高级材质字段明确拒绝")
    HGL_ENUM_ITEM_NAME(ExplicitApproximate, "explicit_approximate", "显式允许有损近似")
HGL_ENUM_END(hgl::scene::impostor::ImpostorMaterialPolicy)

HGL_ENUM_BEGIN(hgl::scene::impostor::ImpostorChannel)
    HGL_ENUM_ITEM_NAME(ShadedColor, "shaded_color", "固定光照颜色")
    HGL_ENUM_ITEM_NAME(BaseColor, "base_color", "线性基础色")
    HGL_ENUM_ITEM_NAME(Normal, "normal", "模型空间法线")
    HGL_ENUM_ITEM_NAME(Material, "material", "粗糙度/金属度/AO")
    HGL_ENUM_ITEM_NAME(Emissive, "emissive", "自发光/Fresnel")
    HGL_ENUM_ITEM_NAME(Depth, "depth", "量化深度")
HGL_ENUM_END(hgl::scene::impostor::ImpostorChannel)

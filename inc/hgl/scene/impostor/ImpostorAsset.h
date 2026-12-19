#pragma once

#include<hgl/scene/impostor/ImpostorAssetData.h>
#include<hgl/scene/impostor/ImpostorViews.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene::impostor
{
    enum class ImpostorAssetError : uint8_t
    {
        Ok = 0,
        IoError,
        ParseError,
        InvalidSchema,
        InvalidSpec,
        UnsupportedChannel,
        MetadataMismatch,
        EncodeFailed,
        DecodeFailed,
    };

    struct ImpostorChannelAssetDesc
    {
        const char *semantic;
        const char *color_space;
        const char *encoding;
    };

    const char *GetImpostorAssetErrorName(ImpostorAssetError error) noexcept;
    bool GetImpostorChannelAssetDesc(ImpostorChannel channel, ImpostorChannelAssetDesc &out) noexcept;
    const char *GetImpostorChannelAssetFormat(ImpostorChannel channel) noexcept;

    /// 按模式/深度要求给出有序的必需通道列表（ShadedColor 始终存在，PBR 增加 1..4，
    /// Unorm8 深度追加 Depth）。
    int GetRequiredImpostorChannels(ImpostorMaterialMode mode,
                                    ImpostorDepthEncoding depth,
                                    ImpostorChannel *out_channels) noexcept;

    /// 严格解析作者态 `.impostor.toml`：拒绝未知键、错误 schema、非法通道/分布/尺寸。
    /// 不要求工具字段（id/guid/content_hash/views）已同步；同步校验由 ValidateImpostorSourceData 完成。
    bool ParseImpostorAssetSourceText(const char *text, int text_size,
                                      ImpostorSourceData &out,
                                      AnsiString *out_error = nullptr);
    bool ParseImpostorAssetSourceFile(const OSString &path,
                                      ImpostorSourceData &out,
                                      AnsiString *out_error = nullptr);

    /// 由分布参数与 bounds 计算确定性视角记录（含环数）。
    bool BuildImpostorViewRecords(const ImpostorSourceData &source,
                                  ValueArray<ImpostorViewRecord> &out_views,
                                  uint32_t &out_ring_count,
                                  AnsiString *out_error = nullptr);

    /// 校验作者态结构；require_synced=true 时还要求所有工具字段齐全并与契约一致
    /// （通道图层数/格式/尺寸、必需通道集合、视角记录、content_hash 等）。
    bool ValidateImpostorSourceData(const ImpostorSourceData &source,
                                    bool require_synced,
                                    AnsiString *out_error = nullptr);

    /// 使用指定哈希算法对完整作者态语义（参数、bounds、依赖、通道图层 GUID/内容哈希、视角）
    /// 生成稳定 content_hash；内容哈希字段本身不参与摘要。
    bool ComputeImpostorAssetContentHash(const ImpostorSourceData &source,
                                         const AnsiString &hash_algorithm,
                                         AnsiString &out_hash,
                                         AnsiString *out_error = nullptr);

    /// 从已同步的作者态构造紧凑发布态（不携带作者 URI/路径/内容哈希/层名）。
    bool BuildImpostorBakedData(const ImpostorSourceData &source,
                                ImpostorBakedData &out,
                                AnsiString *out_error = nullptr);

    bool ValidateImpostorBakedData(const ImpostorBakedData &baked,
                                   AnsiString *out_error = nullptr);

    bool EncodeImpostorBakedData(const ImpostorBakedData &baked,
                                 ValueArray<uint8_t> &out_bytes,
                                 AnsiString *out_error = nullptr);

    /// 解码 `.imp.fb` 并做完整发布态校验（版本、必需通道、格式、GUID、视角记录）。
    bool DecodeImpostorBakedData(const void *data, size_t size,
                                 ImpostorBakedData &out,
                                 AnsiString *out_error = nullptr);

    /// 通过已挂载资产流（`imp:pack(...):...` / 身份 URI）读取并验证发布态 `.imp.fb`。
    bool LoadImpostorAsset(const AnsiString &uri,
                           ImpostorBakedData &out,
                           AnsiString *out_error = nullptr);
}

#pragma once

/**
 * 模型/纹理元信息提取（供离线工具与独立索引库共用）。
 *
 * 契约见 doc/asset-metadata-contract.md：
 *   · authored 来自作者态 TOML（.model.toml / 可选 .Tex2D.texmeta.toml）；
 *   · observed 来自实际产物（.model MiniPack / .Tex2D 文件头）；
 *   · 两者分开保存，不一致时只报告不覆盖。
 */

#include <hgl/asset/AssetID.h>
#include <hgl/type/String.h>

namespace hgl::asset::tools
{
    struct ModelMetadata
    {
        bool        has_authored = false;

        AnsiString  source_gltf;
        int32       scene_index = 0;
        bool        meshlet_enabled = false;
        bool        cluster_lod = false;
        int32       lod_max_depth = 0;
        uint32      collision_primitive_count = 0;
        uint32      collision_file_count = 0;

        bool        has_observed = false;
        bool        has_bounds = false;
        float       aabb_min[3] = { 0.0f, 0.0f, 0.0f };
        float       aabb_max[3] = { 0.0f, 0.0f, 0.0f };
        float       sphere_center[3] = { 0.0f, 0.0f, 0.0f };
        float       sphere_radius = 0.0f;
        uint32      geometry_count = 0;
        uint32      material_count = 0;
        uint32      skeleton_count = 0;
        uint32      anim_count = 0;
        uint32      simple_collider_count = 0;
        uint32      collision_ref_count = 0;
    };

    struct TextureMetadata
    {
        bool        has_authored = false;
        bool        authored_has_format = false;
        bool        authored_has_width = false;
        bool        authored_has_height = false;
        bool        authored_has_mip_levels = false;
        AnsiString  authored_format;
        uint32      authored_width = 0;
        uint32      authored_height = 0;
        uint32      authored_mip_levels = 0;

        bool        has_observed = false;
        AnsiString  format;
        uint32      view_type = 0;
        uint32      width = 0;
        uint32      height = 0;
        uint32      depth_or_layers = 0;
        uint32      mip_levels = 0;
        uint64      payload_bytes = 0;

        bool        format_mismatch = false;
        bool        width_mismatch = false;
        bool        height_mismatch = false;
        bool        mip_levels_mismatch = false;
    };

    /// 纹理伴生作者态元信息的命名约定：`<physical_path>.texmeta.toml`
    /// （例如 `foo.Tex2D` -> `foo.Tex2D.texmeta.toml`）。该后缀不会被 AssetIndex
    /// 识别为资产，因此不会与 `.Tex2D` 逻辑路径冲突。
    OSString GetTextureMetadataSidecarPath(const OSString &texture_path);

    /// 提取模型元信息：toml_path 读 authored，model_path 读 observed（可为空）。
    bool ExtractModelMetadata(const OSString &toml_path,
                              const OSString &model_path,
                              ModelMetadata &out,
                              AnsiString &error);

    /// 提取纹理元信息：texture_path 读 observed (.Tex2D 头)，
    /// sidecar_path 读 authored（不存在视为无 authored）。
    bool ExtractTextureMetadata(const OSString &texture_path,
                                const OSString &sidecar_path,
                                TextureMetadata &out,
                                AnsiString &error);

    /// 使用默认 sidecar 路径调用 ExtractTextureMetadata。
    bool ExtractTextureMetadataAuto(const OSString &texture_path,
                                    TextureMetadata &out,
                                    AnsiString &error);
}//namespace hgl::asset::tools

#pragma once

#include <hgl/scene/module/TextureCandidateUpload.h>
#include <hgl/type/ValueArray.h>

namespace hgl::scene
{
    /// One CPU-authoritative edit applied to a program texture array candidate.
    /// width/height == 0 means the whole mip extent. Block-compressed formats
    /// only accept whole-subresource replacement (tight block layout).
    struct ProgramTextureArrayWrite
    {
        uint32_t layer = 0u;
        uint32_t mip = 0u;
        uint32_t x = 0u;
        uint32_t y = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        const void *data = nullptr;
        uint64_t size = 0u;
        uint64_t row_pitch = 0u; ///< 0 = tight rows
    };

    struct ProgramTextureArrayInfo
    {
        uint64_t target_unique_id = 0u;
        TextureCandidateImageSpec spec;
        uint64_t revision = 0u;
        uint64_t snapshot_bytes = 0u;
        uint64_t pending_upload_id = 0u;
    };

    /// Bytes per pixel for uncompressed formats supported by rectangle writes.
    /// Returns 0 when the format is block-compressed or not supported here.
    uint32_t GetProgramTextureArrayPixelBytes(VkFormat format) noexcept;

    /// Apply one validated write to a canonical CPU snapshot (layer-major, and
    /// mip-compact inside each layer, matching BuildTextureCandidateSubresources).
    bool ApplyProgramTextureArrayWrite(const TextureCandidateImageSpec &spec,
                                       const ValueArray<TextureCandidateSubresource> &subresources,
                                       uint8_t *pixels,
                                       uint64_t pixel_bytes,
                                       const ProgramTextureArrayWrite &write,
                                       const char **out_reason = nullptr);
}

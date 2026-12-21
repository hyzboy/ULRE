#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/render/contracts/BufferAnnotation.h>
#include <cstddef>
#include <cstdint>

namespace hgl::scene::ssbo
{
    struct alignas(16) HGL_SSBO_BDA ClusterCutParams
    {
        uint64_t addr_work_item = 0;
        uint64_t addr_meta = 0;
        uint64_t addr_group = 0;
        uint64_t addr_descriptor = 0;
        uint64_t addr_selected = 0;
        uint64_t addr_header = 0;
        uint64_t addr_nf = 0;
        uint64_t addr_diag = 0;
        uint64_t addr_l2w = 0;
        uint64_t addr_wi_count = 0;
        uint32_t threshold_bits = 0;
        uint32_t selected_capacity = 0;
        uint32_t mode_flags = 0;
        uint32_t work_item_count = 0;
        uint32_t nf_stride = 0;
        uint32_t near_plane_bits = 0;
        uint32_t eye_x_bits = 0;
        uint32_t eye_y_bits = 0;
        uint32_t eye_z_bits = 0;
        uint32_t view_scale_bits = 0;
        uint32_t l2w_base_row = 0;
        uint32_t l2w_capacity = 0;
        uint32_t forward_x_bits = 0;
        uint32_t forward_y_bits = 0;
        uint32_t forward_z_bits = 0;
        uint32_t reserved = 0;
    };

    static_assert(sizeof(ClusterCutParams) == 144);
    static_assert(alignof(ClusterCutParams) == 16);
    static_assert(offsetof(ClusterCutParams, addr_wi_count) == 72);
    static_assert(offsetof(ClusterCutParams, threshold_bits) == 80);
    static_assert(offsetof(ClusterCutParams, l2w_capacity) == 124);
    static_assert(offsetof(ClusterCutParams, forward_x_bits) == 128);
}

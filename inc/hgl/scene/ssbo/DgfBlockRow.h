#pragma once

#include <hgl/render/contracts/BufferAnnotation.h>
#include <cstddef>
#include <cstdint>

namespace hgl::scene::ssbo
{
    // AMD DGF（Dense Geometry Format）128B 固定块行。
    // 96 字节头/顶点/几何属性前向缓冲 + 24 字节拓扑索引缓冲 + 8 字节余量；
    // 行号 = 几何内局部 cluster 下标（DGF 模式 1 Cluster = 1 块）。
    struct alignas(128) HGL_SSBO_BDA DgfBlockRow
    {
        uint32_t words[32];
    };

    static_assert(sizeof(DgfBlockRow) == 128, "DgfBlockRow must be 128 bytes (DGF::BLOCK_SIZE)");
    static_assert(alignof(DgfBlockRow) == 128, "DgfBlockRow must be 128-byte aligned");
    static_assert(offsetof(DgfBlockRow, words) == 0, "DgfBlockRow words offset");
}

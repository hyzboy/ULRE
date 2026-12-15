#pragma once

#include <hgl/CoreType.h>
#include <cstddef>

namespace hgl::scene::ssbo
{
    /// 单关节蒙皮矩阵行（64 B，列主序 mat4 的 16 个 float）。
    struct alignas(16) BoneMatrixRow
    {
        float m[16];
    };

    static_assert(sizeof(BoneMatrixRow) == 64, "BoneMatrixRow must be 64 bytes");
}

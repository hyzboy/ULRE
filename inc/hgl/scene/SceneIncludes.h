#pragma once

// 场景域依赖聚合头（仅引入编译所需契约头；不向其它域注入命名空间）。
// hgl::scene 代码一律显式限定 render:: / ::hgl::render::vulkan::。

#include<hgl/mtl/MtlIncludes.h>
#include<hgl/render/contracts/ViewportInfo.h>

namespace hgl::scene
{
    using namespace ::hgl::math;
}

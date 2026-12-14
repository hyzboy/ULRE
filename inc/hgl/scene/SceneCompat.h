#pragma once

// 场景域对下层图形契约/后端的依赖入口。
// 仅负责把契约头引入编译单元；不做 namespace using-directive 注入。
// hgl::scene 代码一律显式限定 graph:: / vk::。

#include<hgl/mtl/MtlCompat.h>
#include<hgl/graph/contracts/ViewportInfo.h>

namespace hgl::scene
{
    using namespace ::hgl::math;
}

#pragma once

#include<hgl/mtl/MtlCompat.h>

// TEMPORARY A-phase bridge (removed in Phase B).
//
// 1) 保证 hgl::graph / hgl::vk / hgl::graph / hgl::mtl / hgl::scene::ssbo 已声明；
// 2) 把上层类型引入 hgl::world（A 阶段 world 仍大量使用 graph 的相机/几何/渲染类型）。
//
// 注意：不要在这里反向 `namespace hgl::graph { using namespace hgl::world; }`——
// 会与其它 using-directive 形成环，MSVC 下会让 world 内的非限定查找失效。

#include<hgl/vk/VkFwd.h>
#include<hgl/graphics/contracts/ViewportInfo.h>

namespace hgl::mtl {}
namespace hgl::scene { namespace ssbo {} }


namespace hgl::world
{
    namespace mtl  = ::hgl::mtl;
    namespace ssbo = ::hgl::scene::ssbo;

    using namespace ::hgl::scene;
    using namespace ::hgl::graph;
    using namespace ::hgl::vk;
}

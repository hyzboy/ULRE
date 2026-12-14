#pragma once

// TEMPORARY Phase-B bridge (B2: hgl::graph -> hgl::scene). Removed in B6.
//
// 场景图原来是 hgl::graph，靠自身命名空间看到契约层（hgl::graph 中的
// common GPU 描述类型 + CMMath CameraInfo）、hgl::graph 契约与 hgl::vk 后端。
// 剥离到 hgl::scene 后这层“隐式父命名空间可见性”消失，这里显式补回。
//
// 只做单向注入：不允许任何 namespace 反向 using hgl::scene。

#include<hgl/mtl/MtlCompat.h>
#include<hgl/graphics/contracts/ViewportInfo.h>

namespace hgl::graph {}   // 契约层（common GPU 类型 + CameraInfo）已存在时为空操作

namespace hgl::scene
{
    using namespace ::hgl::graph;
    using namespace ::hgl::vk;
}

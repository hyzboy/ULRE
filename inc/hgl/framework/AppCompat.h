#pragma once

// TEMPORARY A-phase bridge (removed in Phase B).
// hgl::app 内的代码继续以非限定名使用 graph / vk / graphics 类型；
// 同时把 hgl::app 暴露回 hgl，保住 hgl::AppFramework 等旧写法。

#include<hgl/vk/VkFwd.h>

namespace hgl::app
{
    using namespace ::hgl::scene;
    using namespace ::hgl::graph;
    using namespace ::hgl::vk;
}

namespace hgl
{
    using namespace ::hgl::app;
}

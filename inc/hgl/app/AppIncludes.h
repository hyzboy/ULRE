#pragma once

// 应用域依赖聚合头；hgl::app 代码显式限定 scene:: / render:: / vk::。

#include<hgl/vk/VkFwd.h>
#include<hgl/render/contracts/ViewportInfo.h>

namespace hgl::app
{
    using namespace ::hgl::math;
}

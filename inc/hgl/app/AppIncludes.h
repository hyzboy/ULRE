#pragma once

// 应用域依赖聚合头；hgl::app 代码显式限定 scene:: / render:: / ::hgl::render::vulkan::。

#include<hgl/render/vulkan/VkFwd.h>
#include<hgl/render/contracts/ViewportInfo.h>

namespace hgl::app
{
    using namespace ::hgl::math;
}

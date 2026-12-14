#pragma once

// 应用框架域依赖入口。hgl::app 代码显式限定 scene:: / graph:: / vk::。
// 仍保留 hgl -> app 的历史再导出，待外部调用点全部改为 app:: 后删除。

#include<hgl/vk/VkFwd.h>
#include<hgl/graph/contracts/ViewportInfo.h>

namespace hgl::app
{
    using namespace ::hgl::math;
}

namespace hgl
{
    using namespace ::hgl::app;
}

#pragma once

// TEMPORARY A-phase namespace bridge (Phase A only, removed in Phase B).
// 把 hgl::vk 的类型以 using-directive 暴露回 hgl::graph / hgl::ecs 等，
// 让尚未迁移的代码继续以原写法访问。

#include<hgl/vk/VkFwd.h>

namespace hgl::scene { using namespace ::hgl::vk; }
namespace hgl::mtl { using namespace ::hgl::vk; }
namespace hgl::ecs { using namespace ::hgl::vk; }
namespace hgl::app { using namespace ::hgl::vk; }
namespace hgl::world { using namespace ::hgl::vk; }
namespace hgl::gui { using namespace ::hgl::vk; }
namespace hgl::graph { using namespace ::hgl::vk; }

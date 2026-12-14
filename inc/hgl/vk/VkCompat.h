#pragma once

// Vulkan 后端的对外接口聚合头。
//
// 分层原则：**后端不得向其它命名空间注入 using-directive**。
// 各域通过自己的 compat 头显式引入 vk 可见性：
//   scene -> inc/hgl/scene/SceneCompat.h
//   mtl   -> inc/hgl/mtl/MtlCompat.h
//   world -> inc/hgl/world/WorldCompat.h
//   app   -> inc/hgl/app/AppCompat.h
//
// 仍待迁移的域（ecs / gui）暂时在此保留注入，迁移完成后删除本文件。

#include<hgl/vk/VkFwd.h>

namespace hgl::ecs { using namespace ::hgl::vk; }
namespace hgl::gui { using namespace ::hgl::vk; }

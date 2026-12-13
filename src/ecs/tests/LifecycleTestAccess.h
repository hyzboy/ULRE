#pragma once

/**
 * LifecycleTestAccess —— 关闭仲裁动作的**测试专用**访问器。
 *
 * 为什么需要它：`Clear()` 是整表关闭动作，必须是宿主关闭仲裁的专属职责。
 * 它在生产头文件里已被收为 `private`（业务层不可见），测试又需要在同一进程内
 * 验证「清表 → 身份失效 → 载荷分流」的语义，因此用仓库既有的
 * `friend struct XxxTestAccess` 模式开一个**只在测试目标里定义**的入口。
 *
 * 约束：
 *   · 本头文件只允许 `src/ecs/tests/` 包含；
 *   · 每个结构体必须与头文件里的 friend 声明同名同命名空间；
 *   · 不新增任何公开生产 API —— 访问器就是测试侧的最后一层。
 */

#include <hgl/graph/asset/GeometryAssetRegistry.h>
#include <hgl/graph/asset/PrimitiveAssetRegistry.h>
#include <hgl/graph/asset/EnvironmentAssetRegistry.h>
#include <hgl/graph/asset/MaterialDataBlockRegistry.h>
#include <hgl/graph/asset/ModelAsset.h>

namespace hgl::graph
{
    struct GeometryAssetRegistryTestAccess
    {
        static void Clear(GeometryAssetRegistry &registry) { registry.Clear(); }
    };

    struct PrimitiveAssetRegistryTestAccess
    {
        static void Clear(PrimitiveAssetRegistry &registry) { registry.Clear(); }
    };

    struct EnvironmentAssetRegistryTestAccess
    {
        static bool Clear(EnvironmentAssetRegistry &registry) { return registry.Clear(); }
    };

    struct ModelAssetRegistryTestAccess
    {
        static void Clear(ModelAssetRegistry &registry) { registry.Clear(); }
    };
}//namespace hgl::graph

namespace hgl::graph::mtl
{
    struct MaterialDataBlockRegistryTestAccess
    {
        static bool Clear(MaterialDataBlockRegistry &registry) { return registry.Clear(); }
    };
}//namespace hgl::graph::mtl

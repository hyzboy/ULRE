// TestLifecycleCompileFence.cpp —— 业务层销毁权限的编译期栅栏
//
// 判据（全部为编译期断言，运行只需打印通过）：
//   1) 共享顶点池不可被业务层构造：`new VertexDataManager(...)` 必须编译失败；
//   2) 共享顶点池不可被业务层销毁：`delete` / `AutoDelete` / 值语义析构必须编译失败；
//   3) 借用入口必须仍然可用：`GeometryManager::CreateVertexDataManager()` 返回裸借用指针。
//
// 这三条把「示例不得自建/拆除顶点池」从词法扫描提升为编译期约束。

#include <hgl/graph/geo/VertexDataManager.h>
#include <hgl/graph/module/GeometryManager.h>
#include <hgl/type/Smart.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>
#include <utility>

namespace
{
    using hgl::graph::VertexDataManager;
    using hgl::graph::GeometryManager;
    using hgl::graph::GeometryVertexFormat;

    static_assert(
        !std::is_constructible_v<VertexDataManager, hgl::graph::VulkanDevice *, const GeometryVertexFormat &>,
        "共享顶点池必须由 GeometryManager::CreateVertexDataManager 创建");

    static_assert(
        !std::is_destructible_v<VertexDataManager>,
        "共享顶点池只能由 GeometryManager 销毁");

    // `AutoDelete<VertexDataManager>` 的构造本身不触发删除，因此不能在类型层面断言；
    // 它一旦被实例化析构（真实使用）就会因私有析构而编译失败，由负例门禁覆盖。

    static_assert(
        std::is_same_v<
            decltype(std::declval<GeometryManager &>().CreateVertexDataManager(std::declval<const GeometryVertexFormat &>())),
            VertexDataManager *>,
        "CreateVertexDataManager 必须返回借用指针");
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestLifecycleCompileFence"));

    GLogInfo(u8"[LifecycleFence] 编译期断言通过：VertexDataManager 不可构造/销毁，借用入口可用");

    return 0;
}

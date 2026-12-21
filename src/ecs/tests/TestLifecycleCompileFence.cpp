// TestLifecycleCompileFence.cpp —— 业务层销毁权限的编译期栅栏
//
// 判据（全部为编译期断言，运行只需打印通过）：
//   1) 共享顶点池不可被业务层构造：`new GeometryBufferPool(...)` 必须编译失败；
//   2) 共享顶点池不可被业务层销毁：`delete` / `AutoDelete` / 值语义析构必须编译失败；
//   3) 借用入口必须仍然可用：`GeometryManager::CreateGeometryBufferPool()` 返回裸借用指针。
//
// 这三条把「示例不得自建/拆除顶点池」从词法扫描提升为编译期约束。

#include <hgl/scene/geo/GeometryBufferPool.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/IndexBuffer.h>
#include <hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include <hgl/render/vulkan/buffer/IndirectCommandBuffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/StagedBuffer.h>
#include <hgl/render/vulkan/buffer/ReBarBuffer.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKOffscreenRenderTarget.h>
#include <hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include <hgl/scene/font/FontSource.h>
#include <hgl/scene/font/TileFont.h>
#include <hgl/scene/font/MonoBitmapFontSource.h>
#include <hgl/type/Smart.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>
#include <utility>
using namespace hgl::render;
using namespace hgl::render::vulkan;



namespace
{
    using hgl::scene::GeometryBufferPool;
    using hgl::scene::GeometryManager;
    using hgl::scene::GeometryVertexFormat;

    static_assert(
        !std::is_constructible_v<GeometryBufferPool, hgl::render::vulkan::Device *, const GeometryVertexFormat &>,
        "共享顶点池必须由 GeometryManager::CreateGeometryBufferPool 创建");

    static_assert(
        !std::is_destructible_v<GeometryBufferPool>,
        "共享顶点池只能由 GeometryManager 销毁");

    // `AutoDelete<GeometryBufferPool>` 的构造本身不触发删除，因此不能在类型层面断言；
    // 它一旦被实例化析构（真实使用）就会因私有析构而编译失败，由负例门禁覆盖。

    static_assert(
        std::is_same_v<
            decltype(std::declval<GeometryManager &>().CreateGeometryBufferPool(std::declval<const GeometryVertexFormat &>())),
            GeometryBufferPool *>,
        "CreateGeometryBufferPool 必须返回借用指针");

    // ── B-1：受管缓冲的物理销毁权只在 BufferManager 句柄入口 ─────────────
    static_assert(!std::is_destructible_v<hgl::render::vulkan::BufferOwner>,
                  "BufferOwner 只能经 BufferManager 句柄退休销毁");
    static_assert(!std::is_destructible_v<hgl::render::vulkan::Buffer>,
                  "Buffer 只能经 BufferManager 句柄退休销毁");
    static_assert(!std::is_destructible_v<hgl::render::vulkan::IndexBuffer>,
                  "IndexBuffer 只能经 ReleaseIBO / ReleaseByHandle 销毁");
    static_assert(!std::is_destructible_v<hgl::render::vulkan::VertexAttribBuffer>,
                  "VertexAttribBuffer 只能经 ReleaseVertexAttribBuffer / ReleaseByHandle 销毁");
    static_assert(!std::is_destructible_v<hgl::render::vulkan::GPUBuffer>,
                  "GPUBuffer 视图只能由缓冲所有权一侧销毁");
    static_assert(!std::is_destructible_v<hgl::render::vulkan::StagedBuffer>,
                  "StagedBuffer 只能由引擎内部访问器销毁");
    static_assert(!std::is_destructible_v<hgl::render::vulkan::ReBarBuffer>,
                  "ReBarBuffer 只能由引擎内部访问器销毁");

    // ── RT-3：渲染目标的物理销毁权只在管理器 ─────────────────────────────
    static_assert(!std::is_destructible_v<hgl::render::vulkan::IRenderTarget>,
                  "IRenderTarget 只能由 RenderTargetManager / SwapchainModule 销毁");
    static_assert(!std::is_destructible_v<hgl::render::vulkan::OffscreenRenderTarget>,
                  "离屏目标只能由 RenderTargetManager 销毁");
    static_assert(!std::is_destructible_v<hgl::render::vulkan::SwapchainRenderTarget>,
                  "交换链目标只能由 SwapchainModule 销毁");

    // ── FT-1：字体聚合体 / 图集壳体 / 点阵数据源的销毁权只在注册表 ──────────
    static_assert(!std::is_destructible_v<hgl::scene::FontSource>,
                  "字体聚合体只能经 FontSourceRegistry 释放");
    static_assert(!std::is_destructible_v<hgl::scene::TileFont>,
                  "图集壳体只能由 FontSourceRegistry 托管销毁");
    static_assert(!std::is_destructible_v<hgl::scene::MonoBitmapFontSource>,
                  "点阵数据源只能经 AdoptMonoBitmapFont / DestroyUnadoptedDataSource 处理");
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestLifecycleCompileFence"));

    GLogInfo(u8"[LifecycleFence] 编译期断言通过：GeometryBufferPool 不可构造/销毁；"
             u8"Buffer 家族与 RenderTarget 家族均不可被业务层销毁");

    return 0;
}

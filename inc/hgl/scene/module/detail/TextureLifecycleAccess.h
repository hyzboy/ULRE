#pragma once

#include<hgl/scene/SceneIncludes.h>

/**
 * TextureLifecycleAccess —— 纹理物理销毁入口的**引擎内部**适配层。
 *
 * `TextureManager` 的三个物理销毁执行器（`DiscardUnpublishedTexture` /
 * `DestroyOwnedTexture` / `DestroyOwnedTextureOnShutdown`）已收为 `private`：
 * 业务层释放一张纹理只有三条正当路径（句柄退休 / 份额归还 / 关闭期整表仲裁）。
 *
 * 有两个引擎内部调用点**无法**成为 friend：上传完成回调位于匿名命名空间里
 * （没有可声明的名字），模板化的纹理加载器也不适合逐个 friend。它们经本结构体
 * 进入，语义与直接调用完全一致：
 *   · 上传车道回滚「从未发布的上传目标」；
 *   · 关闭期模块自行收尾（调用方必须已证明设备静默，T-3 断言在实现里）。
 *
 * `example/**` 与 `src/Tools` 运行期宿主**禁止**包含本头 —— 由
 * `scripts/ci/scan-example-lifecycle.ps1` 的 `texture_internal_header_include` 规则强制。
 */

#include <hgl/scene/module/TextureManager.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    struct TextureLifecycleAccess
    {
        /// 丢弃一张**从未发布**的上传目标纹理（异步上传回滚专用）。
        static bool DiscardUnpublished(TextureManager &manager, ::hgl::render::vulkan::Texture *tex)
        {
            return manager.DiscardUnpublishedTexture(tex);
        }

        /// 物理删除一个由本管理器创建的纹理（`TextureOwner` 契约同语义）。
        static bool DestroyOwned(TextureManager &manager, ::hgl::render::vulkan::Texture *tex)
        {
            return manager.DestroyOwnedTexture(tex);
        }

        /// 关闭期销毁（调用方必须已证明设备静默；违反即拒绝并记账）。
        static bool DestroyOwnedOnShutdown(TextureManager &manager, ::hgl::render::vulkan::Texture *tex)
        {
            return manager.DestroyOwnedTextureOnShutdown(tex);
        }
    };
}//namespace hgl::scene

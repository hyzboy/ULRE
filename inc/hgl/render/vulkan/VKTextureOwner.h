#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    class Texture;
    class ImageView;

    /**
     * 纹理的**所有者契约**（下层需要、上层实现）。
     *
     * 为什么需要它：`Texture` 的析构与 bindless 视图创建里有一部分行为属于**上层管理**
     * （通知 bindless 经理纹理已销毁、从所有者表里注销），另有一部分只依赖设备
     * （`VkDevice`、销毁 image/view）。把这些行为放在 Vulkan 层会迫使 Vulkan 反向
     * include 上层的 `TextureManager` / `GraphicsContext`。
     *
     * 本接口只暴露下层真正需要的那几件事，由 `TextureManager` 实现 ⇒
     * `VKTexture.cpp` 不再认识任何上层类型。
     */
    class TextureOwner
    {
    public:
        virtual ~TextureOwner() = default;

        /// 下层创建伴生 image view 时需要（与 `GraphModule::GetVkDevice()` 同值）。
        /// 刻意**不叫** `GetVkDevice` —— 实现方（`TextureManager`）已从模块基类继承同名
        /// 成员，同名会让 `this->GetVkDevice()` 产生重载歧义。
        virtual VkDevice GetOwnerVkDevice() const = 0;

        /**
         * 纹理**即将**析构（在 image/view 被销毁之前调用）。
         * 实现方在此完成两件上层动作：通知 bindless 经理该 unique_id 已失效、
         * 把该纹理从自己的登记表（纹理集 / ID 映射 / 文件名映射）里注销。
         */
        virtual void OnTextureDestroying(Texture *texture) = 0;

        /**
         * 登记一张图像视图的托管身份（c21-images）。
         *
         * 一块图像分配可以有多张视图（附件视图、采样视图、bindless 伴生视图），
         * 共享同一个 `VkImage` 但各自持有独立 GPU 资源，必须能各自退休。
         *
         * 默认实现返回无效句柄且不登记：离线工具/单元自建的 `TextureOwner` 保持原行为。
         */
        virtual ImageViewHandle RegisterImageView(ImageView *) { return ImageViewHandle(); }

        /**
         * @brief 请求所有者销毁一张**它自己创建**的纹理（引擎侧执行器）。
         *
         * 交换链的 color/depth 包装纹理就是典型场景：它们由 `TextureManager`
         * 创建并登记了身份（纹理集 / bindless 槽 / 视图身份），只能由所有者按
         * 退休规则销毁。在别的结构析构里直接 `delete` 会跳过身份释放，留下
         * 「纹理已消失、槽位仍存活」的悬空身份。
         *
         * @return true = 已受理（物理删除可能推迟到帧边界）；false = 不归本所有者，
         *         调用方按原行为直接析构（离线工具的自建所有者保持原语义）。
         */
        virtual bool DestroyOwnedTexture(Texture *) { return false; }

        /**
         * 释放一张图像视图：身份立即失效，无借用则当场销毁载荷。
         *
         * @return true = 已受理（含「借用中推迟销毁」）；false = 未登记/不归本所有者，
         *         调用方应直接 `delete`（保持接线前行为）。
         */
        virtual bool ReleaseImageView(ImageView *) { return false; }
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>

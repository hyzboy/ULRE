#pragma once

#include<hgl/ecs/core/entity/ComponentRow.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/type/String.h>
#include<cstdint>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class TextureAsset;
}


namespace hgl::ecs
{
    /**
     * Sprite2DComponent -- 2D 精灵（图片载体）声明组件
     *
     * 用法：实体挂 Transform2DComponent（层级树节点）+ Sprite2DComponent（本组件），
     * Sprite2DSyncSystem 每帧把该节点桥接为场景管线里的 UnlitTexture 单位矩形：
     *   · 几何：共享单位矩形 [0,1]²（ZeroOneToNDC 映射进 NDC）；
     *   · 位置/尺寸：world_bounds（世界像素 AABB，原点左下角 +Y 向上）换算成
     *     NDC 的 TRS（在 TickPostCamera 写入，先于 RenderCollect 读取世界矩阵）；
     *   · 纹理：配方 Sprite2D.UnlitTexture 提供默认图；本组件的 texture_uri /
     *     texture_handle 覆盖同名 base_color 槽（同一配方下的实例换图）。
     *
     * 限制（Route A 桥接形态）：精灵本体不随 2D 旋转而旋转（TRS 只携带
     * 平移+各向异性缩放）；父子旋转仅影响世界位置与 AABB。
     *
     * 纹理来源有三种（都留空 = 用配方默认图）：
     *   · texture_uri   —— 纹理 URI 路径（推荐：全 ECS 异步流式加载，由流送系统在后台读盘与上传）；
     *   · texture_handle —— 资产代际句柄（可为 MetaOnly，自动流送；`TextureManager` 发出）；
     *   · （已就绪的裸纹理请先经 `TextureManager::WrapTextureAsset()` 包装成句柄再下发）。
     *
     * 为什么不存裸指针：句柄表会在 `ReleaseAll()` 里成批销毁资产，而组件挂在实体上
     * 可能活得更久。句柄失效后解析返回 nullptr ⇒ 下发 fail-closed，不会读已释放内存。
     */
    class Sprite2DComponent : public ComponentRow
    {
    public:

        OSString                  texture_uri;               ///< 覆盖纹理 URI（推荐：全 ECS 异步流式加载），为空 = 不通过 URI 覆盖

        /**
         * 覆盖纹理的**代际句柄**（`TextureManager` 发出）。
         *
         * 为什么不是 `Texture*` / `TextureAsset*`：句柄表在 `ReleaseAll()` 里成批销毁
         * 资产，而组件挂在实体上可能活得更久。裸指针在这里没有失效感知，是纯粹的
         * 悬空风险；句柄失效后解析返回 nullptr，消费方 fail-closed（跳过下发），
         * 不会读到已释放内存。见 `doc/resource-handle-migration-plan.md` P2-1。
         */
        hgl::TextureHandle texture_handle;

        /// 纹理授权代：每次 Set* 递增；同步系统据此跳过重复下发
        uint32_t texture_generation = 0;

        /// 最近一次已下发到材质数据的代（仅 Sprite2DSyncSystem 写）
        uint32_t synced_generation = 0;

    public:

        Sprite2DComponent() = default;

        ~Sprite2DComponent() = default;

        const OSString &GetTextureURI() const { return texture_uri; }
        hgl::TextureHandle GetTextureHandle() const { return texture_handle; }
        bool HasTextureOverride() const { return !texture_uri.IsEmpty() || texture_handle.IsValid(); }

        /// 设置纹理 URI（推荐模式：全 ECS 异步流式加载）
        /// 传入文件路径或纹理 URI（如 OS_TEXT("res/image/PeachHouse.Tex2D")），
        /// 由 Sprite2DSyncSystem 自动向 TextureManager 申请资产句柄，
        /// 并由 TextureStreamingSystem 异步流式读盘并上传 GPU，就绪后自动呈现在画面上。
        void SetTextureURI(const OSString &uri)
        {
            if (texture_uri == uri) return;
            texture_uri = uri;
            texture_handle = hgl::TextureHandle();
            ++texture_generation;
        }

        /// 便捷重载：SetTexture(uri)
        void SetTexture(const OSString &uri)
        {
            SetTextureURI(uri);
        }

        /**
         * 用**资产句柄**覆盖 base_color（MetaOnly 句柄自动流送；材质侧无移除入口，
         * 清除/换图后已下发的覆盖在切图完成前保持）。
         *
         * 句柄由 `TextureManager::GetTextureHandle()` / `CreateTextureAsset()` 取得；
         * 已就绪的裸纹理请先用 `TextureManager::WrapTextureAsset()` 包装成句柄。
         */
        void SetTextureHandle(const hgl::TextureHandle handle)
        {
            if (texture_handle == handle && texture_uri.IsEmpty()) return;
            texture_uri.Clear();
            texture_handle = handle;
            ++texture_generation;
        }

        /// 清除覆盖意图：递增代数以停止后续下发；已写入材质的覆盖无法回退
        /// （MaterialData 暂无纹理移除入口，限制已记在类注释）
        void ClearTextureOverride()
        {
            if (!texture_handle.IsValid() && texture_uri.IsEmpty()) return;
            texture_uri.Clear();
            texture_handle = hgl::TextureHandle();
            ++texture_generation;
        }
    };//class Sprite2DComponent

    /// 登记类型号（CPU-only：无 GPU 行、不写 EntityGPU.row[]）。
    template<> struct ComponentTypeOf<Sprite2DComponent> { static constexpr ComponentType value = ComponentType::Sprite2D; };
}//namespace hgl::ecs
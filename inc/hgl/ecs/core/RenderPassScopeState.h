#pragma once

#include<glm/glm.hpp>
#include<cstdint>

namespace hgl::ecs
{
    /// Explicit pass route. Attachment count alone no longer identifies a pass:
    /// ordinary CSM is depth-only, while card layers have color owner attachments.
    enum class RenderPassRoute : uint8_t
    {
        Color = 0,
        ShadowMap = 1,
        CardShadowLayer1 = 2,
        CardShadowLayer2 = 3,
        GenericShadow = 4  ///< Foreign-target compatibility (historical IsShadowPass-only)
    };

    /**
     * 当前渲染 Pass 的作用域状态（世界私有）。
     *
     * 这三件事共享**同一条生命周期**：都由 `RenderTo` 在进入 pass 时设定、退出时
     * 经 state_guard 恢复 ⇒ 合成一个对象，避免多处各自 Reset 时漏掉一个。
     *
     * 阴影上下文语义：`BeginShadow()` 声明本 pass 是否产出阴影贴图并**无条件**清掉原点；
     * 原点只能经 `SetShadowOrigin()` 在已知参考相机后设置 ⇒ `HasShadowOrigin()` 为假时
     * `ShadowOrigin()` 无意义，消费方必须先用 `HasShadowOrigin()` 判定。
     */
    class RenderPassScopeState
    {
    private:
        uint32_t active_camera_slot = 0;
        int mobility_filter = -1;       ///< -1 = 全部，0 = 仅静态，1 = 仅动态

        RenderPassRoute route = RenderPassRoute::Color;
        bool is_shadow_pass = false;
        bool is_shadow_map_pass = false;
        bool has_shadow_origin = false;
        glm::vec3 shadow_origin{0.0f};
        static constexpr uint32_t kInvalidReferenceCameraSlot = UINT32_MAX;
        uint32_t reference_camera_slot = kInvalidReferenceCameraSlot;

    public:
        void SetCameraSlot(uint32_t slot) { active_camera_slot = slot; }
        uint32_t GetCameraSlot() const { return active_camera_slot; }

        void SetMobilityFilter(int filter) { mobility_filter = filter; }
        int GetMobilityFilter() const { return mobility_filter; }

        /// Enter a pass with an explicit route and clear any stale shadow origin.
        void BeginRoute(RenderPassRoute in_route)
        {
            route = in_route;
            is_shadow_pass = in_route != RenderPassRoute::Color;
            is_shadow_map_pass = in_route == RenderPassRoute::ShadowMap
                              || in_route == RenderPassRoute::CardShadowLayer1
                              || in_route == RenderPassRoute::CardShadowLayer2;
            has_shadow_origin = false;
            reference_camera_slot = kInvalidReferenceCameraSlot;
        }

        /// 进入 pass：兼容旧调用，转换为显式 route。
        void BeginShadow(bool shadow_pass, bool shadow_map_pass = false)
        {
            BeginRoute(!shadow_pass ? RenderPassRoute::Color
                                    : (shadow_map_pass ? RenderPassRoute::ShadowMap
                                                       : RenderPassRoute::GenericShadow));
        }

        /// 退出 pass：回到普通颜色 route、无原点
        void ClearShadow()
        {
            route = RenderPassRoute::Color;
            is_shadow_pass = false;
            is_shadow_map_pass = false;
            has_shadow_origin = false;
            reference_camera_slot = kInvalidReferenceCameraSlot;
        }

        RenderPassRoute GetRoute() const { return route; }
        bool IsOrdinaryShadowPass() const { return route == RenderPassRoute::ShadowMap; }
        bool IsCardShadowLayerPass() const
        {
            return route == RenderPassRoute::CardShadowLayer1
                || route == RenderPassRoute::CardShadowLayer2;
        }
        bool IsCardShadowLayer1Pass() const { return route == RenderPassRoute::CardShadowLayer1; }
        bool IsCardShadowLayer2Pass() const { return route == RenderPassRoute::CardShadowLayer2; }
        uint32_t GetCardShadowLayer() const
        {
            if (route == RenderPassRoute::CardShadowLayer1) return 1u;
            if (route == RenderPassRoute::CardShadowLayer2) return 2u;
            return 0u;
        }

        void SetShadowOrigin(const glm::vec3 &value)
        {
            shadow_origin = value;
            has_shadow_origin = true;
        }

        bool IsShadowPass() const { return is_shadow_pass; }
        /// True only for an explicit shadow-map pass. IsShadowPass() also covers
        /// foreign render targets for compatibility and cannot identify CSM alone.
        bool IsShadowMapPass() const { return is_shadow_map_pass; }
        bool HasShadowOrigin() const { return has_shadow_origin; }
        const glm::vec3 &ShadowOrigin() const { return shadow_origin; }

        void SetReferenceCameraSlot(const uint32_t slot)
        {
            reference_camera_slot = (slot != kInvalidReferenceCameraSlot)
                ? slot : kInvalidReferenceCameraSlot;
        }
        bool HasReferenceCameraSlot() const
        {
            return reference_camera_slot != kInvalidReferenceCameraSlot;
        }
        uint32_t GetReferenceCameraSlot() const { return reference_camera_slot; }
    };
}
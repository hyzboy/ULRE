#pragma once

#include<hgl/ecs/core/entity/EntityHandle.h>
#include<hgl/ecs/render/FamilyPresentationFacts.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/scene/impostor/ImpostorBillboard.h>
#include<hgl/scene/impostor/ImpostorViews.h>

#include<glm/glm.hpp>

#include<cmath>

namespace hgl::ecs
{
    class ECSContext;

    struct ImpostorLodConfig
    {
        /// 屏幕占比 <= enter 时从原模型切到 Impostor。
        float enter_screen_ratio = 0.10f;
        /// 屏幕占比 >= exit 时从 Impostor 切回原模型；必须 > enter 以形成迟滞。
        float exit_screen_ratio = 0.14f;
        /// 为 true 时在 [enter, exit] 过渡带内计算 crossfade_alpha（0..1）并允许双侧过渡。
        bool enable_dither_crossfade = false;

        bool IsValid() const
        {
            return std::isfinite(enter_screen_ratio)
                && std::isfinite(exit_screen_ratio)
                && enter_screen_ratio > 0.0f
                && exit_screen_ratio > enter_screen_ratio;
        }
    };

    enum class ImpostorLodState : uint8_t
    {
        Model = 0,
        Impostor = 1,
    };

    struct ImpostorLodDecision
    {
        ImpostorLodState state = ImpostorLodState::Model;
        bool use_impostor = false;
        bool model_color_visible = true;
        bool model_shadow_visible = true;
        float screen_ratio = 0.0f;
        float crossfade_alpha = 0.0f;
        bool in_hysteresis_band = false;
        bool outside_domain = false;
        scene::impostor::ImpostorStatusReason fallback_reason =
            scene::impostor::ImpostorStatusReason::None;
        scene::impostor::ImpostorBillboardQuad quad;
    };

    /// Device-neutral Impostor facts derived from the existing LOD decision.
    /// Loading/unready decisions stay non-drawable and keep the model fallback.
    inline presentation::FamilyPresentationFacts MakeImpostorPresentationFacts(
        const EntityID entity_id,
        const ImpostorLodDecision &decision,
        const bool enabled) noexcept
    {
        presentation::FamilyPresentationFacts out{};
        out.family = presentation::PresentationFamily::Impostor;
        out.stable_id = (static_cast<uint64_t>(entity_id.index) << 32u)
                      | static_cast<uint64_t>(entity_id.generation);
        out.pass_slot = RenderPassSlot::Main;
        out.pass_route = RenderPassRoute::Color;
        out.sort_depth = out.stable_id;
        out.item_count = decision.quad.draw_billboard ? 1u : 0u;
        out.visible = enabled && decision.state == ImpostorLodState::Impostor;
        out.drawable = out.visible && decision.use_impostor
                    && decision.quad.draw_billboard
                    && decision.fallback_reason
                        == scene::impostor::ImpostorStatusReason::None;
        return out;
    }

    /// 模型局部 AABB 经 model_to_world 投影后的屏幕占比：
    /// max(像素宽/视口宽, 像素高/视口高)。任一包围盒角落在相机后方或参数无效返回 false。
    bool ComputeImpostorScreenRatio(const scene::impostor::ImpostorBounds &bounds,
                                    const glm::mat4 &model_to_world,
                                    const glm::mat4 &view_projection,
                                    uint32_t viewport_width,
                                    uint32_t viewport_height,
                                    float &out_ratio);

    /// 独立于 ModelTemplateManager 模板槽的 Impostor LOD 边界适配器。
    ///
    /// 关联 `ImpostorBillboardBatch` 中的一个实例与一个承载原模型的实体：
    ///   · 按屏幕占比 + enter/exit 双阈值迟滞在原模型颜色与 Billboard 间切换；
    ///   · 未就绪、变换不支持、范围外默认回退或配置无效时恢复原模型颜色；
    ///   · 隐藏原模型主颜色时只设置主 pass 抑制，不修改实体可见性真值或阴影属性；
    ///     阴影继续由原模型本体或既有 `ShadowProxy` 指定表示投射，Billboard 自身不投影。
    ///
    /// 生命周期：控制器必须在 `world` 与 `batch` 销毁前析构或调用 `Reset()`。
    class ImpostorLodController final
    {
    public:
        ImpostorLodController(ECSContext *world,
                              ImpostorBillboardBatch *batch,
                              uint32_t instance_index,
                              EntityID model_entity,
                              const ImpostorLodConfig &config = ImpostorLodConfig());
        ~ImpostorLodController();

        ImpostorLodController(const ImpostorLodController &) = delete;
        ImpostorLodController &operator=(const ImpostorLodController &) = delete;

        bool IsValid() const;
        bool SetConfig(const ImpostorLodConfig &config);
        const ImpostorLodConfig &GetConfig() const { return config_; }

        /// 使用当前观察相机更新 Billboard 选层与 LOD 切换，并应用模型/Billboard 可见性。
        /// 返回本次决策是否有效生成（`false` 表示配置或绑定无效，仍会回退原模型）。
        bool Update(const scene::impostor::ImpostorBillboardCamera &camera,
                    const glm::mat4 &view_projection,
                    uint32_t viewport_width,
                    uint32_t viewport_height);

        /// 恢复原模型主颜色可见并隐藏该 Billboard 实例，回到 Model 状态。
        void Reset();

        const ImpostorLodDecision &GetDecision() const { return decision_; }

    private:
        bool ApplyState(bool use_impostor, float screen_ratio, bool in_band,
                        bool outside_domain,
                        scene::impostor::ImpostorStatusReason reason);
        bool UpdateShadowFlag();

        ECSContext *world_ = nullptr;
        ImpostorBillboardBatch *batch_ = nullptr;
        uint32_t instance_index_ = UINT32_MAX;
        EntityID model_entity_{};
        ImpostorLodConfig config_;
        ImpostorLodState state_ = ImpostorLodState::Model;
        ImpostorLodDecision decision_;
        bool valid_ = false;
        bool instance_enabled_ = false;
    };

    /// 面向数据的批量 Impostor LOD 调度器：集中管理大量实例的屏幕占比判定、
    /// 迟滞切换与过渡带 Crossfade 权重。
    class ImpostorLodSystem final
    {
    public:
        struct Entry
        {
            ImpostorBillboardBatch *batch = nullptr;
            uint32_t instance_index = UINT32_MAX;
            EntityID model_entity{};
            ImpostorLodConfig config;
            ImpostorLodState state = ImpostorLodState::Model;
            ImpostorLodDecision decision;
            bool instance_enabled = false;
        };

        explicit ImpostorLodSystem(ECSContext *world);
        ~ImpostorLodSystem();

        ImpostorLodSystem(const ImpostorLodSystem &) = delete;
        ImpostorLodSystem &operator=(const ImpostorLodSystem &) = delete;

        uint32_t AddBinding(ImpostorBillboardBatch *batch,
                            uint32_t instance_index,
                            EntityID model_entity,
                            const ImpostorLodConfig &config = ImpostorLodConfig());
        /// 在批重建/槽迁移后更新绑定的目标批与实例，保留当前 LOD 迟滞状态。
        bool RetargetBinding(uint32_t binding_index,
                             ImpostorBillboardBatch *batch,
                             uint32_t instance_index,
                             EntityID model_entity,
                             const ImpostorLodConfig &config = ImpostorLodConfig());
        bool RemoveBinding(uint32_t binding_index);
        void Clear();
        uint32_t GetBindingCount() const { return static_cast<uint32_t>(entries_.GetCount()); }
        const ImpostorLodDecision *GetDecision(uint32_t binding_index) const;
        bool GetPresentationFacts(uint32_t binding_index,
                                  presentation::FamilyPresentationFacts &out) const;

        /// 批量更新所有有效绑定的 LOD 决策；返回成功更新的条目数。
        uint32_t UpdateAll(const scene::impostor::ImpostorBillboardCamera &camera,
                           const glm::mat4 &view_projection,
                           uint32_t viewport_width,
                           uint32_t viewport_height);

    private:
        ECSContext *world_ = nullptr;
        ValueArray<Entry> entries_;
    };
}// namespace hgl::ecs

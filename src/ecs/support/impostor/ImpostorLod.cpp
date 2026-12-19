#include<hgl/ecs/support/impostor/ImpostorLod.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/ShadowProxy.h>

#include<cmath>

namespace hgl::ecs
{
    using namespace hgl::scene::impostor;

    namespace
    {
        bool IsFiniteMatrix(const glm::mat4 &m) noexcept
        {
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    if (!std::isfinite(m[c][r]))
                        return false;
            return true;
        }
    }

    bool ComputeImpostorScreenRatio(const ImpostorBounds &bounds,
                                    const glm::mat4 &model_to_world,
                                    const glm::mat4 &view_projection,
                                    const uint32_t viewport_width,
                                    const uint32_t viewport_height,
                                    float &out_ratio)
    {
        out_ratio = 0.0f;
        if (viewport_width == 0u || viewport_height == 0u
         || !IsFiniteMatrix(model_to_world) || !IsFiniteMatrix(view_projection))
            return false;

        const glm::vec3 size = bounds.max - bounds.min;
        if (!std::isfinite(bounds.min.x) || !std::isfinite(bounds.min.y) || !std::isfinite(bounds.min.z)
         || !std::isfinite(size.x) || !std::isfinite(size.y) || !std::isfinite(size.z)
         || size.x < 0.0f || size.y < 0.0f || size.z < 0.0f)
            return false;

        float min_x = 0.0f, max_x = 0.0f, min_y = 0.0f, max_y = 0.0f;
        for (int corner = 0; corner < 8; ++corner)
        {
            const glm::vec3 local(
                (corner & 1) ? bounds.max.x : bounds.min.x,
                (corner & 2) ? bounds.max.y : bounds.min.y,
                (corner & 4) ? bounds.max.z : bounds.min.z);
            const glm::vec4 clip = view_projection * (model_to_world * glm::vec4(local, 1.0f));
            if (!(clip.w > 1.0e-6f) || !std::isfinite(clip.x) || !std::isfinite(clip.y))
                return false;
            const float x = clip.x / clip.w;
            const float y = clip.y / clip.w;
            if (!std::isfinite(x) || !std::isfinite(y))
                return false;
            if (corner == 0)
            {
                min_x = max_x = x;
                min_y = max_y = y;
            }
            else
            {
                if (x < min_x) min_x = x;
                if (x > max_x) max_x = x;
                if (y < min_y) min_y = y;
                if (y > max_y) max_y = y;
            }
        }

        const float pixel_width = (max_x - min_x) * 0.5f * static_cast<float>(viewport_width);
        const float pixel_height = (max_y - min_y) * 0.5f * static_cast<float>(viewport_height);
        const float width_fraction = pixel_width / static_cast<float>(viewport_width);
        const float height_fraction = pixel_height / static_cast<float>(viewport_height);
        const float fraction = width_fraction >= height_fraction ? width_fraction : height_fraction;
        if (!std::isfinite(fraction) || fraction < 0.0f)
            return false;
        out_ratio = fraction;
        return true;
    }

    ImpostorLodController::ImpostorLodController(ECSContext *world,
                                                 ImpostorBillboardBatch *batch,
                                                 const uint32_t instance_index,
                                                 const EntityID model_entity,
                                                 const ImpostorLodConfig &config)
        : world_(world)
        , batch_(batch)
        , instance_index_(instance_index)
        , model_entity_(model_entity)
        , config_(config)
    {
        valid_ = world_ && batch_ && batch_->IsValid()
              && instance_index_ < batch_->GetInstanceCount()
              && model_entity_.IsValid() && world_->GetEntity(model_entity_) != nullptr
              && config_.IsValid();
        if (!valid_)
        {
            decision_.state = ImpostorLodState::Model;
            decision_.use_impostor = false;
            decision_.model_color_visible = true;
            decision_.fallback_reason = ImpostorStatusReason::InvalidSpec;
            UpdateShadowFlag();
            return;
        }

        // 初始保持原模型颜色；禁用 Billboard 实例直到占比满足进入阈值。
        if (batch_->IsInstanceEnabled(instance_index_))
            batch_->SetInstanceEnabled(instance_index_, false);
        instance_enabled_ = false;
        world_->Spatial().SetEntityMainPassSuppressed(model_entity_, false);
        decision_.state = ImpostorLodState::Model;
        decision_.use_impostor = false;
        decision_.model_color_visible = true;
        decision_.fallback_reason = ImpostorStatusReason::None;
        UpdateShadowFlag();
    }

    ImpostorLodController::~ImpostorLodController()
    {
        Reset();
    }

    bool ImpostorLodController::IsValid() const
    {
        return valid_;
    }

    bool ImpostorLodController::SetConfig(const ImpostorLodConfig &config)
    {
        if (!config.IsValid())
            return false;
        config_ = config;
        if (valid_)
            valid_ = true;
        return true;
    }

    bool ImpostorLodController::UpdateShadowFlag()
    {
        Entity *entity = (world_ && model_entity_.IsValid()) ? world_->GetEntity(model_entity_) : nullptr;
        if (!entity)
        {
            decision_.model_shadow_visible = false;
            return false;
        }
        if (const ShadowProxy *proxy = GetShadowProxy(entity))
            decision_.model_shadow_visible =
                proxy->ResolveShadowProjection().projection
                    != scene::render::CardShadowProjection::Disabled;
        else
            decision_.model_shadow_visible = true;
        return true;
    }

    bool ImpostorLodController::ApplyState(const bool use_impostor,
                                           const float screen_ratio,
                                           const bool in_band,
                                           const bool outside_domain,
                                           const ImpostorStatusReason reason)
    {
        if (!valid_)
            return false;
        bool apply_impostor = use_impostor;
        state_ = apply_impostor ? ImpostorLodState::Impostor : ImpostorLodState::Model;
        if (instance_enabled_ != apply_impostor)
        {
            if (!batch_->SetInstanceEnabled(instance_index_, apply_impostor))
            {
                // 实例行更新失败时保持原模型可见，避免两边同时消失。
                apply_impostor = false;
                state_ = ImpostorLodState::Model;
            }
            instance_enabled_ = apply_impostor;
        }
        world_->Spatial().SetEntityMainPassSuppressed(model_entity_, apply_impostor);

        decision_.state = state_;
        decision_.use_impostor = apply_impostor;
        decision_.model_color_visible = !apply_impostor;
        decision_.screen_ratio = screen_ratio;
        decision_.in_hysteresis_band = in_band;
        decision_.outside_domain = outside_domain;
        decision_.fallback_reason = reason;
        UpdateShadowFlag();
        return true;
    }

    bool ImpostorLodController::Update(const ImpostorBillboardCamera &camera,
                                       const glm::mat4 &view_projection,
                                       const uint32_t viewport_width,
                                       const uint32_t viewport_height)
    {
        if (!valid_)
        {
            decision_.state = ImpostorLodState::Model;
            decision_.use_impostor = false;
            decision_.model_color_visible = true;
            decision_.fallback_reason = ImpostorStatusReason::InvalidSpec;
            UpdateShadowFlag();
            return false;
        }
        if (!world_->GetEntity(model_entity_))
        {
            return ApplyState(false, 0.0f, false, false, ImpostorStatusReason::ResourceNotReady);
        }

        // 先更新当前绑定视图的实例行（保留当前是否启用的状态），以便读取有效选层/范围状态。
        const uint32_t bound_view = batch_->GetBoundView();
        const bool update_ok = batch_->UpdateView(bound_view, camera);
        const ImpostorBillboardBatch::InstanceState *state =
            update_ok ? batch_->GetViewInstanceState(bound_view, instance_index_) : nullptr;
        if (!state)
        {
            return ApplyState(false, 0.0f, false, false,
                              batch_->GetLastReason() != ImpostorStatusReason::None
                                  ? batch_->GetLastReason()
                                  : ImpostorStatusReason::ResourceNotReady);
        }

        SharedPtr<ImpostorSnapshot> snapshot = batch_->GetSnapshot();
        if (!snapshot || !snapshot->IsValid())
            return ApplyState(false, 0.0f, false, false, ImpostorStatusReason::ResourceNotReady);

        const ImpostorBillboardQuad quad = state->quad;
        const bool outside_domain = !quad.selection.in_domain;
        const bool geometry_ready = quad.draw_billboard && state->reason == ImpostorStatusReason::None;

        float ratio = 0.0f;
        const bool ratio_valid = ComputeImpostorScreenRatio(
            snapshot->bounds, state->model_to_world, view_projection,
            viewport_width, viewport_height, ratio);
        if (!ratio_valid)
        {
            decision_.quad = quad;
            return ApplyState(false, 0.0f, false, outside_domain,
                              ImpostorStatusReason::InvalidSpec);
        }
        if (!geometry_ready)
        {
            decision_.quad = quad;
            const ImpostorStatusReason reason = state->reason != ImpostorStatusReason::None
                ? state->reason
                : ImpostorStatusReason::ResourceNotReady;
            return ApplyState(false, ratio, false, outside_domain, reason);
        }

        const bool in_band = ratio > config_.enter_screen_ratio && ratio < config_.exit_screen_ratio;
        bool use_impostor = false;
        if (state_ == ImpostorLodState::Impostor)
            use_impostor = ratio < config_.exit_screen_ratio; // 带内保持，跨过 exit 才回模型
        else
            use_impostor = ratio <= config_.enter_screen_ratio; // 带内保持模型，<= enter 才进入

        decision_.quad = quad;
        return ApplyState(use_impostor, ratio, in_band, outside_domain,
                          use_impostor ? ImpostorStatusReason::None : state->reason);
    }

    void ImpostorLodController::Reset()
    {
        if (batch_ && instance_index_ != UINT32_MAX && instance_index_ < batch_->GetInstanceCount())
        {
            if (batch_->IsInstanceEnabled(instance_index_))
                batch_->SetInstanceEnabled(instance_index_, false);
        }
        instance_enabled_ = false;
        state_ = ImpostorLodState::Model;
        if (world_ && model_entity_.IsValid() && world_->GetEntity(model_entity_))
            world_->Spatial().SetEntityMainPassSuppressed(model_entity_, false);
        decision_.state = ImpostorLodState::Model;
        decision_.use_impostor = false;
        decision_.model_color_visible = true;
    }
}// namespace hgl::ecs

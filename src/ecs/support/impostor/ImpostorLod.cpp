#include<hgl/ecs/support/impostor/ImpostorLod.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/ShadowProxy.h>
#include<hgl/ecs/components/GPUModelRefComponent.h>
#include<hgl/ecs/support/render/WorldRenderData.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/ssbo/InstanceCustomData.h>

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

        // Model-side complementary dither weight: custom_color.a = model coverage.
        // A row is only acquired for actual fractional weights; returning to 1
        // restores full opacity if a row already exists.
        bool SetModelCrossfadeAlpha(ECSContext *world, const EntityID entity, const float alpha)
        {
            if (!world || !entity.IsValid())
                return false;
            Entity *owner = world->GetEntity(entity);
            GPUModelRefComponent *model_ref = owner ? owner->GetComponent<GPUModelRefComponent>() : nullptr;
            auto set_active = [&](const bool active)
            {
                if (model_ref)
                    model_ref->crossfade_dither_active = active;
            };
            const float clamped = glm::clamp(alpha, 0.0f, 1.0f);
            const bool fractional = clamped < 0.9999f;
            WorldRenderData &render_data = world->RenderData();
            uint32_t row = render_data.EntityCustomDataRow(entity);
            if (row == 0u)
            {
                if (!fractional)
                {
                    set_active(false);
                    return true;
                }
                row = render_data.AcquireEntityCustomDataRow(entity);
                if (row == 0u)
                {
                    set_active(false);
                    return false;
                }
            }
            scene::GraphicsContext *gc = render_data.GetGraphicsContext();
            scene::GlobalSSBOBufferRegistry *registry =
                gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
            if (!registry || !registry->IsCustomDataRowUsable(row))
            {
                set_active(false);
                return false;
            }
            const scene::ssbo::InstanceCustomData data(
                math::Vector4f(1.0f, 1.0f, 1.0f, clamped));
            const bool ok = registry->WriteRowRange(
                scene::GlobalSSBOType::InstanceCustomDataPool, row, &data, 1u);
            set_active(ok && fractional);
            return ok;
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
        (void)batch_->SetInstanceCrossfadeAlpha(instance_index_, 1.0f);
        (void)SetModelCrossfadeAlpha(world_, model_entity_, 1.0f);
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
        ImpostorStatusReason failure_reason = reason;

        bool crossfade = false;
        float crossfade_alpha = 0.0f;
        if (config_.enable_dither_crossfade && in_band
         && config_.exit_screen_ratio > config_.enter_screen_ratio)
        {
            const float t = glm::clamp((config_.exit_screen_ratio - screen_ratio)
                          / (config_.exit_screen_ratio - config_.enter_screen_ratio), 0.0f, 1.0f);
            if (SetModelCrossfadeAlpha(world_, model_entity_, 1.0f - t)
             && batch_->SetInstanceCrossfadeAlpha(instance_index_, t))
            {
                crossfade = true;
                crossfade_alpha = t;
            }
            else if (failure_reason == ImpostorStatusReason::None)
                failure_reason = ImpostorStatusReason::ResourceNotReady;
        }
        if (!crossfade)
        {
            (void)SetModelCrossfadeAlpha(world_, model_entity_, 1.0f);
            if (!batch_->SetInstanceCrossfadeAlpha(instance_index_, 1.0f))
            {
                if (failure_reason == ImpostorStatusReason::None)
                    failure_reason = ImpostorStatusReason::ResourceNotReady;
            }
        }

        bool want_billboard = apply_impostor || crossfade;
        if (instance_enabled_ != want_billboard)
        {
            if (!batch_->SetInstanceEnabled(instance_index_, want_billboard))
            {
                // 启用行失败时回滚实例开关，不能让失败的 Billboard 残留为启用而原模型又被恢复；
                // 统一回到原模型显示，失败原因对外可见。
                if (want_billboard)
                    batch_->SetInstanceEnabled(instance_index_, false);
                instance_enabled_ = batch_->IsInstanceEnabled(instance_index_);
                if (want_billboard)
                {
                    apply_impostor = false;
                    crossfade = false;
                    crossfade_alpha = 0.0f;
                    (void)SetModelCrossfadeAlpha(world_, model_entity_, 1.0f);
                    (void)batch_->SetInstanceCrossfadeAlpha(instance_index_, 1.0f);
                }
                if (failure_reason == ImpostorStatusReason::None)
                    failure_reason = ImpostorStatusReason::ResourceNotReady;
            }
            else
                instance_enabled_ = want_billboard;
        }
        if (!apply_impostor && !crossfade && batch_->IsInstanceEnabled(instance_index_))
        {
            // Disabling failed to update the row; keep tracking the real enabled state so
            // the next update retries instead of silently leaving a stale Billboard.
            instance_enabled_ = true;
            if (failure_reason == ImpostorStatusReason::None)
                failure_reason = ImpostorStatusReason::ResourceNotReady;
        }
        state_ = apply_impostor ? ImpostorLodState::Impostor : ImpostorLodState::Model;
        const bool suppress_model = apply_impostor && !crossfade;
        world_->Spatial().SetEntityMainPassSuppressed(model_entity_, suppress_model);

        decision_.state = state_;
        decision_.use_impostor = apply_impostor;
        decision_.model_color_visible = !suppress_model;
        decision_.screen_ratio = screen_ratio;
        decision_.crossfade_alpha = crossfade ? crossfade_alpha : (apply_impostor ? 1.0f : 0.0f);
        decision_.in_hysteresis_band = in_band;
        decision_.outside_domain = outside_domain;
        decision_.fallback_reason = failure_reason;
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
            (void)batch_->SetInstanceCrossfadeAlpha(instance_index_, 1.0f);
        }
        instance_enabled_ = false;
        state_ = ImpostorLodState::Model;
        if (world_ && model_entity_.IsValid() && world_->GetEntity(model_entity_))
        {
            (void)SetModelCrossfadeAlpha(world_, model_entity_, 1.0f);
            world_->Spatial().SetEntityMainPassSuppressed(model_entity_, false);
        }
        decision_.state = ImpostorLodState::Model;
        decision_.use_impostor = false;
        decision_.model_color_visible = true;
    }

    ImpostorLodSystem::ImpostorLodSystem(ECSContext *world)
        : world_(world)
    {
    }

    ImpostorLodSystem::~ImpostorLodSystem()
    {
        Clear();
    }

    uint32_t ImpostorLodSystem::AddBinding(ImpostorBillboardBatch *batch,
                                           const uint32_t instance_index,
                                           const EntityID model_entity,
                                           const ImpostorLodConfig &config)
    {
        if (!world_ || !batch || !batch->IsValid() || instance_index >= batch->GetInstanceCount()
         || !model_entity.IsValid() || !world_->GetEntity(model_entity) || !config.IsValid())
            return UINT32_MAX;
        Entry entry;
        entry.batch = batch;
        entry.instance_index = instance_index;
        entry.model_entity = model_entity;
        entry.config = config;
        entry.state = ImpostorLodState::Model;
        entry.instance_enabled = false;
        if (batch->IsInstanceEnabled(instance_index))
            batch->SetInstanceEnabled(instance_index, false);
        world_->Spatial().SetEntityMainPassSuppressed(model_entity, false);
        entries_.Add(entry);
        return static_cast<uint32_t>(entries_.GetCount() - 1);
    }

    bool ImpostorLodSystem::RetargetBinding(const uint32_t binding_index,
                                            ImpostorBillboardBatch *batch,
                                            const uint32_t instance_index,
                                            const EntityID model_entity,
                                            const ImpostorLodConfig &config)
    {
        if (binding_index >= static_cast<uint32_t>(entries_.GetCount())
         || !world_ || !batch || !batch->IsValid()
         || instance_index >= batch->GetInstanceCount()
         || !model_entity.IsValid() || !world_->GetEntity(model_entity)
         || !config.IsValid())
            return false;
        Entry &e = entries_[static_cast<int>(binding_index)];
        const bool target_changed = e.batch != batch || e.instance_index != instance_index;
        const bool model_changed = e.model_entity != model_entity;
        if (model_changed && e.model_entity.IsValid() && world_->GetEntity(e.model_entity))
        {
            (void)SetModelCrossfadeAlpha(world_, e.model_entity, 1.0f);
            world_->Spatial().SetEntityMainPassSuppressed(e.model_entity, false);
        }
        e.batch = batch;
        e.instance_index = instance_index;
        e.model_entity = model_entity;
        e.config = config;
        if (target_changed)
        {
            if (batch->IsInstanceEnabled(instance_index))
                batch->SetInstanceEnabled(instance_index, false);
            (void)batch->SetInstanceCrossfadeAlpha(instance_index, 1.0f);
            e.instance_enabled = false;
        }
        return true;
    }

    bool ImpostorLodSystem::RemoveBinding(const uint32_t binding_index)
    {
        if (binding_index >= static_cast<uint32_t>(entries_.GetCount()))
            return false;
        Entry &e = entries_[static_cast<int>(binding_index)];
        if (e.batch && e.batch->IsValid() && e.instance_index < e.batch->GetInstanceCount())
        {
            e.batch->SetInstanceEnabled(e.instance_index, false);
            (void)e.batch->SetInstanceCrossfadeAlpha(e.instance_index, 1.0f);
        }
        if (world_ && e.model_entity.IsValid() && world_->GetEntity(e.model_entity))
        {
            (void)SetModelCrossfadeAlpha(world_, e.model_entity, 1.0f);
            world_->Spatial().SetEntityMainPassSuppressed(e.model_entity, false);
        }
        entries_.Delete(static_cast<int>(binding_index), 1);
        return true;
    }

    void ImpostorLodSystem::Clear()
    {
        for (int i = 0; i < entries_.GetCount(); ++i)
        {
            Entry &e = entries_[i];
            if (e.batch && e.batch->IsValid() && e.instance_index < e.batch->GetInstanceCount())
            {
                e.batch->SetInstanceEnabled(e.instance_index, false);
                (void)e.batch->SetInstanceCrossfadeAlpha(e.instance_index, 1.0f);
            }
            if (world_ && e.model_entity.IsValid() && world_->GetEntity(e.model_entity))
            {
                (void)SetModelCrossfadeAlpha(world_, e.model_entity, 1.0f);
                world_->Spatial().SetEntityMainPassSuppressed(e.model_entity, false);
            }
        }
        entries_.Clear();
    }

    bool ImpostorLodSystem::GetPresentationFacts(
        const uint32_t binding_index,
        presentation::FamilyPresentationFacts &out) const
    {
        if(binding_index >= static_cast<uint32_t>(entries_.GetCount()))
            return false;

        const Entry &entry = entries_[binding_index];
        out = MakeImpostorPresentationFacts(entry.model_entity, entry.decision,
                                            entry.instance_enabled);
        return true;
    }

    const ImpostorLodDecision *ImpostorLodSystem::GetDecision(const uint32_t binding_index) const
    {
        if (binding_index >= static_cast<uint32_t>(entries_.GetCount()))
            return nullptr;
        return &entries_[static_cast<int>(binding_index)].decision;
    }

    uint32_t ImpostorLodSystem::UpdateAll(const ImpostorBillboardCamera &camera,
                                          const glm::mat4 &view_projection,
                                          const uint32_t viewport_width,
                                          const uint32_t viewport_height)
    {
        if (!world_ || viewport_width == 0u || viewport_height == 0u)
            return 0u;
        // 同一 batch 只更新一次相机，避免 N 个实例重复更新 N 次全表。
        ValueArray<ImpostorBillboardBatch *> updated_batches;
        ValueArray<ImpostorBillboardBatch *> failed_batches;
        uint32_t updated_count = 0u;
        for (int i = 0; i < entries_.GetCount(); ++i)
        {
            Entry &e = entries_[i];
            if (!e.batch || !e.batch->IsValid() || !e.model_entity.IsValid() || !world_->GetEntity(e.model_entity))
                continue;
            bool batch_seen = false;
            for (int bi = 0; bi < updated_batches.GetCount(); ++bi)
                if (updated_batches[bi] == e.batch) { batch_seen = true; break; }
            const uint32_t bound_view = e.batch->GetBoundView();
            bool view_ok = true;
            if (!batch_seen)
            {
                view_ok = e.batch->UpdateView(bound_view, camera);
                updated_batches.Add(e.batch);
                if (!view_ok)
                    failed_batches.Add(e.batch);
            }
            else
            {
                for (int fi = 0; fi < failed_batches.GetCount(); ++fi)
                    if (failed_batches[fi] == e.batch)
                    { view_ok = false; break; }
            }
            if (!view_ok)
            {
                if (e.instance_enabled)
                {
                    e.batch->SetInstanceEnabled(e.instance_index, false);
                    e.instance_enabled = false;
                }
                (void)e.batch->SetInstanceCrossfadeAlpha(e.instance_index, 1.0f);
                (void)SetModelCrossfadeAlpha(world_, e.model_entity, 1.0f);
                world_->Spatial().SetEntityMainPassSuppressed(e.model_entity, false);
                e.state = ImpostorLodState::Model;
                e.decision.state = e.state;
                e.decision.use_impostor = false;
                e.decision.model_color_visible = true;
                e.decision.fallback_reason = e.batch->GetLastReason() != scene::impostor::ImpostorStatusReason::None
                    ? e.batch->GetLastReason() : scene::impostor::ImpostorStatusReason::ResourceNotReady;
                e.decision.crossfade_alpha = 0.0f;
                ++updated_count;
                continue;
            }
            const ImpostorBillboardBatch::InstanceState *st =
                e.batch->GetViewInstanceState(bound_view, e.instance_index);
            SharedPtr<ImpostorSnapshot> snap = e.batch->GetSnapshot();
            if (!st || !snap || !snap->IsValid())
            {
                if (e.instance_enabled)
                {
                    e.batch->SetInstanceEnabled(e.instance_index, false);
                    e.instance_enabled = false;
                }
                (void)e.batch->SetInstanceCrossfadeAlpha(e.instance_index, 1.0f);
                (void)SetModelCrossfadeAlpha(world_, e.model_entity, 1.0f);
                world_->Spatial().SetEntityMainPassSuppressed(e.model_entity, false);
                e.state = ImpostorLodState::Model;
                e.decision.state = e.state;
                e.decision.use_impostor = false;
                e.decision.model_color_visible = true;
                e.decision.fallback_reason = ImpostorStatusReason::ResourceNotReady;
                e.decision.crossfade_alpha = 0.0f;
                ++updated_count;
                continue;
            }

            float ratio = 0.0f;
            const bool ratio_ok = ComputeImpostorScreenRatio(
                snap->bounds, st->model_to_world, view_projection,
                viewport_width, viewport_height, ratio);
            const bool geom_ok = st->quad.draw_billboard && st->reason == ImpostorStatusReason::None;
            bool use_impostor = false;
            bool in_band = false;
            bool crossfade_active = false;
            float crossfade_alpha = 0.0f;
            bool crossfade_failed = false;
            if (ratio_ok && geom_ok)
            {
                in_band = ratio > e.config.enter_screen_ratio && ratio < e.config.exit_screen_ratio;
                if (e.state == ImpostorLodState::Impostor)
                    use_impostor = ratio < e.config.exit_screen_ratio;
                else
                    use_impostor = ratio <= e.config.enter_screen_ratio;
                if (e.config.enable_dither_crossfade && in_band)
                {
                    const float t = glm::clamp((e.config.exit_screen_ratio - ratio)
                        / (e.config.exit_screen_ratio - e.config.enter_screen_ratio), 0.0f, 1.0f);
                    if (SetModelCrossfadeAlpha(world_, e.model_entity, 1.0f - t)
                     && e.batch->SetInstanceCrossfadeAlpha(e.instance_index, t))
                    {
                        crossfade_active = true;
                        crossfade_alpha = t;
                    }
                    else
                        crossfade_failed = true;
                }
            }
            if (!crossfade_active)
            {
                (void)SetModelCrossfadeAlpha(world_, e.model_entity, 1.0f);
                if (!e.batch->SetInstanceCrossfadeAlpha(e.instance_index, 1.0f))
                    crossfade_failed = true;
            }
            bool enable_failed = crossfade_failed;
            bool want_billboard = use_impostor || crossfade_active;
            if (e.instance_enabled != want_billboard)
            {
                if (!e.batch->SetInstanceEnabled(e.instance_index, want_billboard))
                {
                    enable_failed = true;
                    // 实例行更新失败时不得同时抑制原模型，否则整棵树会暂时消失。
                    if (want_billboard)
                        e.batch->SetInstanceEnabled(e.instance_index, false);
                    e.instance_enabled = false;
                    if (want_billboard)
                    {
                        use_impostor = false;
                        crossfade_active = false;
                        crossfade_alpha = 0.0f;
                        (void)SetModelCrossfadeAlpha(world_, e.model_entity, 1.0f);
                        (void)e.batch->SetInstanceCrossfadeAlpha(e.instance_index, 1.0f);
                    }
                    want_billboard = false;
                }
                else
                    e.instance_enabled = want_billboard;
            }
            e.state = use_impostor ? ImpostorLodState::Impostor : ImpostorLodState::Model;
            const bool suppress_model = use_impostor && !crossfade_active;
            world_->Spatial().SetEntityMainPassSuppressed(e.model_entity, suppress_model);

            e.decision.state = e.state;
            e.decision.use_impostor = use_impostor;
            e.decision.model_color_visible = !suppress_model;
            e.decision.screen_ratio = ratio_ok ? ratio : 0.0f;
            e.decision.in_hysteresis_band = in_band;
            e.decision.outside_domain = !st->quad.selection.in_domain;
            e.decision.fallback_reason = enable_failed
                ? ImpostorStatusReason::ResourceNotReady
                : ((ratio_ok && geom_ok) ? ImpostorStatusReason::None
                   : (st->reason != ImpostorStatusReason::None ? st->reason : ImpostorStatusReason::InvalidSpec));
            e.decision.quad = st->quad;
            e.decision.crossfade_alpha = crossfade_active ? crossfade_alpha
                : (use_impostor ? 1.0f : 0.0f);
            ++updated_count;
        }
        return updated_count;
    }
}// namespace hgl::ecs

/**
 * C2-02：每 pass 对象提取与可见性事实的无设备夹具。
 *
 * 只链接 ULRE.ECS.Render，验证：
 *   · Geometry 活跃集按原行序 + 纯模板载体按存活扫描顺序组织；
 *   · null owner、代际不匹配、空场景、有 Geometry 的实体不重复进入载体扫描；
 *   · 主帧抑制只影响非阴影 pass；阴影 caster/距离裁剪/变换无效保持旧语义；
 *   · mobility 过滤、缺 owner、待就绪资源（保留待就绪标记+NotRenderable 原因）、
 *     模板准备失败/无模板的原因；
 *   · 无相机早退与结果身份顺序一致。
 */

#include <hgl/ecs/support/pipeline/PassCandidateExtractor.h>
#include <hgl/log/Log.h>

#if defined(VK_HEADER_VERSION) || defined(VULKAN_H_)
#error "PassCandidateExtractor fixture must remain device/Vulkan-neutral"
#endif

namespace
{
    using namespace hgl;
    using namespace hgl::ecs;
    using namespace hgl::ecs::pass_prepare;

    bool Check(const bool condition, const char *message)
    {
        if (condition)
            return true;

        GLogError(u8"[TestPassCandidateExtraction] %s", message);
        return false;
    }

    PassPrepareStamp BaseStamp()
    {
        PassPrepareStamp stamp{};
        stamp.pass_slot = RenderPassSlot::Main;
        stamp.pass_route = RenderPassRoute::Color;
        stamp.mobility_filter = -1;
        stamp.camera_identity = 0x2001u;
        stamp.topology_revision = 9u;
        stamp.material_auth_generation = 4u;
        stamp.materialization_epoch = 2u;
        stamp.render_target_binding_revision = 1u;
        stamp.ambient_provider_hash = 0x55u;
        stamp.ambient_provider_valid = true;
        stamp.valid = true;
        return stamp;
    }

    PassEntityFactSnapshot BaseSnapshot()
    {
        PassEntityFactSnapshot snapshot{};
        snapshot.entity_index = 1u;
        snapshot.entity_generation = 7u;
        snapshot.component_mask = ComponentTypeBit(ComponentType::Geometry);
        snapshot.has_owner = true;
        snapshot.spatial_visible = true;
        snapshot.renderable = true;
        snapshot.has_material_source = true;
        snapshot.cast_shadow = true;
        snapshot.receive_shadow = true;
        return snapshot;
    }
}//namespace

int main()
{
    // ── 1. 候选组织：顺序、代际、空场景、缺 owner、纯模板载体 ─────────
    {
        PassCandidateExtractionInputs inputs{};

        PassCandidateGeometryRow null_owner{};
        null_owner.owner_present = false;
        inputs.geometry_rows.Add(null_owner);

        PassCandidateGeometryRow live_geo{};
        live_geo.owner = EntityID(10u, 5u);
        live_geo.owner_present = true;
        live_geo.resolved_generation = 5u;
        inputs.geometry_rows.Add(live_geo);

        PassCandidateGeometryRow stale_geo = live_geo;
        stale_geo.owner = EntityID(11u, 4u);
        stale_geo.resolved_generation = 5u;
        inputs.geometry_rows.Add(stale_geo);

        PassCandidateGeometryRow live_geo2{};
        live_geo2.owner = EntityID(12u, 7u);
        live_geo2.owner_present = true;
        live_geo2.resolved_generation = 7u;
        inputs.geometry_rows.Add(live_geo2);

        PassCandidateAliveEntity stale_alive{};
        stale_alive.id = EntityID(20u, 3u);
        stale_alive.resolved_generation = 0u;
        inputs.alive_entities.Add(stale_alive);

        PassCandidateAliveEntity alive_with_geometry{};
        alive_with_geometry.id = EntityID(21u, 4u);
        alive_with_geometry.resolved_generation = 4u;
        alive_with_geometry.has_geometry_component = true;
        alive_with_geometry.has_gpu_model_ref = true;
        inputs.alive_entities.Add(alive_with_geometry);

        PassCandidateAliveEntity alive_plain{};
        alive_plain.id = EntityID(22u, 5u);
        alive_plain.resolved_generation = 5u;
        inputs.alive_entities.Add(alive_plain);

        PassCandidateAliveEntity alive_model_ref{};
        alive_model_ref.id = EntityID(23u, 6u);
        alive_model_ref.resolved_generation = 6u;
        alive_model_ref.has_gpu_model_ref = true;
        inputs.alive_entities.Add(alive_model_ref);

        PassCandidateAliveEntity alive_batch{};
        alive_batch.id = EntityID(24u, 2u);
        alive_batch.resolved_generation = 2u;
        alive_batch.has_gpu_instanced_batch = true;
        inputs.alive_entities.Add(alive_batch);

        PassCandidateAliveEntity alive_both{};
        alive_both.id = EntityID(25u, 1u);
        alive_both.resolved_generation = 1u;
        alive_both.has_gpu_model_ref = true;
        alive_both.has_gpu_instanced_batch = true;
        inputs.alive_entities.Add(alive_both);

        PassCandidateExtractionResult result{};
        ExtractPassCandidates(inputs, result);

        if (!Check(result.candidates.GetCount() == 5
                && result.candidates[0].entity_id == EntityID(10u, 5u)
                && result.candidates[0].source == PassCandidateSource::GeometryActiveSet
                && result.candidates[1].entity_id == EntityID(12u, 7u)
                && result.candidates[1].source == PassCandidateSource::GeometryActiveSet
                && result.candidates[2].entity_id == EntityID(23u, 6u)
                && result.candidates[2].source == PassCandidateSource::TemplateCarrierScan
                && result.candidates[3].entity_id == EntityID(24u, 2u)
                && result.candidates[3].source == PassCandidateSource::TemplateCarrierScan
                && result.candidates[4].entity_id == EntityID(25u, 1u)
                && result.candidates[4].source == PassCandidateSource::TemplateCarrierScan
                && result.skipped_null_geometry_owner == 1u
                && result.skipped_stale_geometry_owner == 1u
                && result.skipped_stale_alive_entity == 1u
                && result.skipped_alive_entity_with_geometry == 1u
                && result.skipped_alive_entity_without_carrier == 1u,
                   "candidate extraction must preserve geometry/carrier order, skip null/stale/generic entities, and never duplicate geometry owners as carriers"))
            return 1;

        // 空场景必须成功产出空候选（且再次调用清掉旧结果）。
        PassCandidateExtractionInputs empty_inputs{};
        ExtractPassCandidates(empty_inputs, result);
        if (!Check(result.candidates.GetCount() == 0
                && result.skipped_null_geometry_owner == 0u
                && result.skipped_stale_geometry_owner == 0u
                && result.skipped_stale_alive_entity == 0u
                && result.skipped_alive_entity_with_geometry == 0u
                && result.skipped_alive_entity_without_carrier == 0u,
                   "empty scene must produce an empty candidate set and clear prior results"))
            return 2;

        PassCandidateExtractionInputs only_invalid{};
        PassCandidateGeometryRow missing_owner{};
        only_invalid.geometry_rows.Add(missing_owner);
        PassCandidateAliveEntity missing_generation{};
        missing_generation.id = EntityID(30u, 9u);
        missing_generation.resolved_generation = 0u;
        missing_generation.has_gpu_model_ref = true;
        only_invalid.alive_entities.Add(missing_generation);
        ExtractPassCandidates(only_invalid, result);
        if (!Check(result.candidates.GetCount() == 0
                && result.skipped_null_geometry_owner == 1u
                && result.skipped_stale_alive_entity == 1u,
                   "null owner and missing/stale generation must never become candidates"))
            return 3;
    }

    // ── 2. 可见性 / pass 相机（阴影原点）/ 距离 / mobility / 未就绪 ─────
    {
        const PassVisibilityContext main_ctx{};
        PassEntityFactSnapshot snapshot = BaseSnapshot();
        PassStrategyEvaluation eval = EvaluatePassStrategy(main_ctx, snapshot);

        if (!Check(eval.decision == PassPrepareDecision::Collect
                && eval.skip_reason == PassPrepareSkipReason::None
                && eval.prepare_input.facts.entity_visible
                && HasRenderNeed(eval.needs, RenderNeed::CollectForCurrentPass)
                && HasRenderNeed(eval.needs, RenderNeed::ShadowCaster)
                && HasRenderNeed(eval.needs, RenderNeed::ShadowReceiver)
                && eval.in_shadow_range,
                   "visible main-pass geometry must collect with shadow capability needs"))
            return 10;

        // 主帧抑制：主 pass 不可见，阴影 pass 仍可见。
        snapshot.main_pass_suppressed = true;
        eval = EvaluatePassStrategy(main_ctx, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Skip
                && eval.skip_reason == PassPrepareSkipReason::Invisible
                && !eval.prepare_input.facts.entity_visible
                && !HasRenderNeed(eval.needs, RenderNeed::CollectForCurrentPass),
                   "main-pass suppression must hide entity only in the main pass"))
            return 11;

        PassVisibilityContext shadow_ctx{};
        shadow_ctx.shadow_pass = true;
        eval = EvaluatePassStrategy(shadow_ctx, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Collect
                && eval.prepare_input.facts.entity_visible
                && eval.prepare_input.facts.shadow_pass,
                   "main-pass suppression must not hide entity in shadow pass"))
            return 12;

        // 阴影 caster 能力。
        snapshot = BaseSnapshot();
        snapshot.cast_shadow = false;
        eval = EvaluatePassStrategy(shadow_ctx, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Skip
                && eval.skip_reason == PassPrepareSkipReason::StrategyFiltered
                && !HasRenderNeed(eval.needs, RenderNeed::CollectForCurrentPass)
                && !HasRenderNeed(eval.needs, RenderNeed::ShadowCaster)
                && HasRenderNeed(eval.needs, RenderNeed::ShadowReceiver),
                   "non-casting entity must be rejected in shadow pass with StrategyFiltered"))
            return 13;

        // 阴影范围：距离边界使用 pass 相机阴影原点。
        shadow_ctx.has_shadow_origin = true;
        shadow_ctx.shadow_origin = glm::vec3(0.0f);
        snapshot = BaseSnapshot();
        snapshot.shadow_max_distance = 10.0f;
        snapshot.has_world_position = true;
        snapshot.world_position = glm::vec3(6.0f, 0.0f, 0.0f);
        eval = EvaluatePassStrategy(shadow_ctx, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Collect
                && eval.in_shadow_range
                && HasRenderNeed(eval.needs, RenderNeed::CollectForCurrentPass),
                   "shadow caster inside pass-origin range must collect"))
            return 14;

        snapshot.world_position = glm::vec3(11.0f, 0.0f, 0.0f);
        eval = EvaluatePassStrategy(shadow_ctx, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Skip
                && eval.skip_reason == PassPrepareSkipReason::StrategyFiltered
                && !eval.in_shadow_range
                && !HasRenderNeed(eval.needs, RenderNeed::CollectForCurrentPass)
                && HasRenderNeed(eval.needs, RenderNeed::ShadowCaster),
                   "shadow caster outside pass-origin range must skip with StrategyFiltered"))
            return 15;

        snapshot.shadow_max_distance = 0.0f;
        eval = EvaluatePassStrategy(shadow_ctx, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Collect && eval.in_shadow_range,
                   "zero shadow max distance must mean unlimited range"))
            return 16;

        shadow_ctx.has_shadow_origin = false;
        snapshot.shadow_max_distance = 10.0f;
        eval = EvaluatePassStrategy(shadow_ctx, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Collect && eval.in_shadow_range,
                   "missing pass shadow origin must keep shadow range unlimited"))
            return 17;

        shadow_ctx.has_shadow_origin = true;
        snapshot.transform_valid = false;
        eval = EvaluatePassStrategy(shadow_ctx, snapshot);
        if (!Check(eval.in_shadow_range
                && eval.decision == PassPrepareDecision::Skip
                && eval.skip_reason == PassPrepareSkipReason::NoTransform,
                   "invalid transform must keep range conservative then skip with NoTransform"))
            return 18;

        // mobility 过滤是 pass 级过滤器，不改变策略需求位。
        snapshot = BaseSnapshot();
        snapshot.mobility = 1;
        PassVisibilityContext main_static_ctx{};
        main_static_ctx.mobility_filter = 0;
        eval = EvaluatePassStrategy(main_static_ctx, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Skip
                && eval.skip_reason == PassPrepareSkipReason::MobilityFiltered
                && HasRenderNeed(eval.needs, RenderNeed::CollectForCurrentPass),
                   "mobility mismatch must skip with MobilityFiltered without altering strategy needs"))
            return 19;

        main_static_ctx.mobility_filter = 1;
        eval = EvaluatePassStrategy(main_static_ctx, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Collect,
                   "matching mobility must collect"))
            return 20;

        main_static_ctx.mobility_filter = -1;
        eval = EvaluatePassStrategy(main_static_ctx, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Collect,
                   "unfiltered pass must ignore mobility"))
            return 21;

        // 缺 owner。
        snapshot = BaseSnapshot();
        snapshot.has_owner = false;
        eval = EvaluatePassStrategy(PassVisibilityContext{}, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Skip
                && eval.skip_reason == PassPrepareSkipReason::NoOwner
                && !eval.prepare_input.facts.has_owner,
                   "missing owner must skip with NoOwner"))
            return 22;

        // 未就绪：候选身份保留，跳过原因为 NotRenderable，并携带待就绪标记。
        snapshot = BaseSnapshot();
        snapshot.renderable = false;
        snapshot.pending_geometry_resource = true;
        eval = EvaluatePassStrategy(PassVisibilityContext{}, snapshot);
        PassPrepareItem pending_geo_item =
            BuildPassPrepareItem(eval.prepare_input, eval.needs, eval.decision, eval.skip_reason);
        if (!Check(eval.decision == PassPrepareDecision::Skip
                && eval.skip_reason == PassPrepareSkipReason::NotRenderable
                && eval.prepare_input.pending_geometry_resource
                && !eval.prepare_input.pending_material_resource
                && pending_geo_item.pending_geometry_resource
                && !pending_geo_item.pending_material_resource,
                   "pending geometry must keep identity with NotRenderable and pending_geometry flag"))
            return 23;

        snapshot.pending_geometry_resource = false;
        snapshot.pending_material_resource = true;
        eval = EvaluatePassStrategy(PassVisibilityContext{}, snapshot);
        PassPrepareItem pending_mat_item =
            BuildPassPrepareItem(eval.prepare_input, eval.needs, eval.decision, eval.skip_reason);
        if (!Check(eval.decision == PassPrepareDecision::Skip
                && eval.skip_reason == PassPrepareSkipReason::NotRenderable
                && !eval.prepare_input.pending_geometry_resource
                && eval.prepare_input.pending_material_resource
                && pending_mat_item.pending_material_resource,
                   "pending material must keep identity with NotRenderable and pending_material flag"))
            return 24;

        // 纯模板载体的 renderable/has_material_source 由载体标记补足。
        snapshot = BaseSnapshot();
        snapshot.component_mask = ComponentTypeBit(ComponentType::GPUModelRef);
        snapshot.template_carrier = true;
        snapshot.renderable = false;
        snapshot.has_material_source = false;
        eval = EvaluatePassStrategy(PassVisibilityContext{}, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Collect
                && eval.prepare_input.facts.renderable
                && eval.prepare_input.facts.has_material_source
                && !HasRenderNeed(eval.needs, RenderNeed::FallbackMaterial),
                   "pure template carrier must remain collectable and never use fallback material"))
            return 25;

        // 缺失材质来源不剔除，只走 FallbackMaterial。
        snapshot = BaseSnapshot();
        snapshot.has_material_source = false;
        eval = EvaluatePassStrategy(PassVisibilityContext{}, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Collect
                && HasRenderNeed(eval.needs, RenderNeed::FallbackMaterial),
                   "missing material source must collect as FallbackMaterial"))
            return 26;

        snapshot = BaseSnapshot();
        snapshot.template_preparation_failed = true;
        eval = EvaluatePassStrategy(PassVisibilityContext{}, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Skip
                && eval.skip_reason == PassPrepareSkipReason::TemplatePreparationFailed,
                   "failed template preparation must skip with TemplatePreparationFailed"))
            return 27;

        snapshot = BaseSnapshot();
        snapshot.model_template_available = false;
        eval = EvaluatePassStrategy(PassVisibilityContext{}, snapshot);
        if (!Check(eval.decision == PassPrepareDecision::Skip
                && eval.skip_reason == PassPrepareSkipReason::NoModelTemplate,
                   "missing model template must skip with NoModelTemplate"))
            return 28;
    }

    // ── 3. 候选身份顺序 → 决策顺序 + pass 相机早退 ────────────────────
    {
        PassPrepareInputs no_camera{};
        no_camera.stamp = BaseStamp();
        no_camera.has_camera = false;
        PassPrepareResult result{};
        if (!Check(!BeginPassPrepareResult(result, no_camera)
                && result.invalidation == PassPrepareInvalidation::NoCamera,
                   "pass without active camera must fail closed before candidate decisions"))
            return 40;

        no_camera.has_camera = true;
        if (!Check(BeginPassPrepareResult(result, no_camera) && result.valid,
                   "pass with active camera must begin candidate result"))
            return 41;

        // 候选按 Geometry 行序在前，纯模板载体扫描在后；决策逐项带原因。
        const struct Case
        {
            uint32_t index;
            uint32_t generation;
            PassEntityFactSnapshot snapshot;
        } cases[] =
        {
            { 100u, 3u, BaseSnapshot() },
            { 101u, 4u, BaseSnapshot() },
            { 102u, 5u, BaseSnapshot() },
            { 103u, 6u, BaseSnapshot() },
            { 104u, 7u, BaseSnapshot() },
        };

        PassEntityFactSnapshot suppressed = BaseSnapshot();
        suppressed.main_pass_suppressed = true;
        PassEntityFactSnapshot pending = BaseSnapshot();
        pending.renderable = false;
        pending.pending_material_resource = true;
        PassEntityFactSnapshot no_owner = BaseSnapshot();
        no_owner.has_owner = false;
        PassEntityFactSnapshot shadow_rejected = BaseSnapshot();
        shadow_rejected.cast_shadow = false;

        const PassEntityFactSnapshot *snapshots[5] =
        {
            &cases[0].snapshot,
            &suppressed,
            &pending,
            &no_owner,
            &shadow_rejected,
        };

        for (int i = 0; i < 5; ++i)
        {
            PassEntityFactSnapshot snapshot = *snapshots[i];
            snapshot.entity_index = cases[i].index;
            snapshot.entity_generation = cases[i].generation;

            PassVisibilityContext ctx{};
            if (i == 4)
                ctx.shadow_pass = true;
            const PassStrategyEvaluation eval = EvaluatePassStrategy(ctx, snapshot);
            AppendPassPrepareDecision(result,
                BuildPassPrepareItem(eval.prepare_input, eval.needs,
                                     eval.decision, eval.skip_reason));
        }

        if (!Check(result.decisions.GetCount() == 5
                && result.decisions[0].entity_index == 100u
                && result.decisions[0].decision == PassPrepareDecision::Collect
                && result.decisions[1].entity_index == 101u
                && result.decisions[1].skip_reason == PassPrepareSkipReason::Invisible
                && result.decisions[2].entity_index == 102u
                && result.decisions[2].skip_reason == PassPrepareSkipReason::NotRenderable
                && result.decisions[2].pending_material_resource
                && result.decisions[3].entity_index == 103u
                && result.decisions[3].skip_reason == PassPrepareSkipReason::NoOwner
                && result.decisions[4].entity_index == 104u
                && result.decisions[4].skip_reason == PassPrepareSkipReason::StrategyFiltered
                && result.collected_count == 1u
                && result.fallback_material_count == 0u,
                   "decision list must preserve candidate identity order and exact skip reason/pending flags"))
            return 42;
    }

    GLogInfo(u8"=== All PassCandidateExtraction fixture checks passed (ECS.Render-only) ===");
    return 0;
}

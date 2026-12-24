/**
 * C2-01：每 pass 收集准备结果契约 + 无设备夹具。
 *
 * 本目标只链接 ULRE.ECS.Render（不链接 ULRE::Engine / ECS.Render.Vulkan）：
 * 任何设备或 Vulkan 依赖进入准备契约都会在此编译或链接失败。
 *
 * 覆盖：
 *   · RenderStrategyTable 的输入事实 → 需求位/决定/跳过原因；
 *   · 结果按值持有、无相机/无效 key 清空、顺序与计数；
 *   · 失效键逐字段对照，任何代数变化都必须拒绝复用；
 *   · ModelBatchOutputPlanner 与 ModelGroupRoutingTables 的按 pass 隔离。
 */

#include <hgl/ecs/support/pipeline/PassPrepareContract.h>
#include <hgl/log/Log.h>

#if defined(VK_HEADER_VERSION) || defined(VULKAN_H_)
#error "PassPrepareContract fixture must remain device/Vulkan-neutral"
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

        GLogError(u8"[TestPassPrepareContract] %s", message);
        return false;
    }

    PassPrepareStamp BaseStamp()
    {
        PassPrepareStamp stamp{};
        stamp.pass_slot = RenderPassSlot::Main;
        stamp.pass_route = RenderPassRoute::Color;
        stamp.mobility_filter = -1;
        stamp.camera_identity = 0x1001u;
        stamp.topology_revision = 7u;
        stamp.material_auth_generation = 11u;
        stamp.materialization_epoch = 3u;
        stamp.render_target_binding_revision = 5u;
        stamp.ambient_provider_hash = 0xABCu;
        stamp.ambient_provider_valid = true;
        stamp.valid = true;
        return stamp;
    }

    uint32_t EntityBaseAt(const ModelGroupRoutingTables &table,
                          const uint32_t pass,
                          const uint32_t entity)
    {
        return table.BucketBaseData()[
            static_cast<size_t>(pass) * scene::kModelExpansionBucketBaseRowsPerPass + entity];
    }

    uint32_t GroupBaseAt(const ModelGroupRoutingTables &table,
                         const uint32_t pass,
                         const uint32_t offset,
                         const uint32_t group)
    {
        return table.GroupRouteData()[
            static_cast<size_t>(pass) * scene::kModelExpansionGroupBucketSlotsPerPass
            + offset + group].x;
    }
}//namespace

int main()
{
    const uint32_t geometry_bit = ComponentTypeBit(ComponentType::Geometry);
    const uint32_t model_ref_bit = ComponentTypeBit(ComponentType::GPUModelRef);
    const uint32_t batch_bit = ComponentTypeBit(ComponentType::GPUInstancedModelBatch);

    // ── 1. 策略表输入 → 决定/跳过原因 ────────────────────────────────
    {
        PassPrepareEntityInput entity{};
        entity.entity_index = 17u;
        entity.entity_generation = 3u;
        entity.component_mask = geometry_bit;

        uint32_t needs = 0u;
        PassPrepareSkipReason reason = PassPrepareSkipReason::None;
        const PassPrepareDecision main_collect =
            EvaluatePassPrepareDecision(entity, needs, reason);
        const uint32_t main_needs = needs;
        if (!Check(main_collect == PassPrepareDecision::Collect
                && reason == PassPrepareSkipReason::None
                && HasRenderNeed(main_needs, RenderNeed::CollectForCurrentPass)
                && HasRenderNeed(main_needs, RenderNeed::ShadowCaster)
                && HasRenderNeed(main_needs, RenderNeed::ShadowReceiver)
                && !HasRenderNeed(main_needs, RenderNeed::FallbackMaterial),
                   "visible renderable geometry with material must be collected in main pass"))
            return 1;

        entity.facts.has_material_source = false;
        const PassPrepareDecision fallback_collect =
            EvaluatePassPrepareDecision(entity, needs, reason);
        if (!Check(fallback_collect == PassPrepareDecision::Collect
                && HasRenderNeed(needs, RenderNeed::CollectForCurrentPass)
                && HasRenderNeed(needs, RenderNeed::FallbackMaterial),
                   "missing material source must collect with FallbackMaterial, never skip"))
            return 2;

        entity = {};
        entity.component_mask = geometry_bit;
        entity.facts.entity_visible = false;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Skip
                && reason == PassPrepareSkipReason::Invisible
                && !HasRenderNeed(needs, RenderNeed::CollectForCurrentPass),
                   "invisible renderable entity must skip with Invisible attribution"))
            return 3;

        entity = {};
        entity.component_mask = geometry_bit;
        entity.facts.renderable = false;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Skip
                && reason == PassPrepareSkipReason::NotRenderable,
                   "non-renderable entity must skip with NotRenderable attribution"))
            return 4;

        entity = {};
        entity.component_mask = geometry_bit;
        entity.facts.has_owner = false;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Skip
                && reason == PassPrepareSkipReason::NoOwner,
                   "ownerless renderable entity must skip with NoOwner attribution"))
            return 5;

        // 阴影 pass：cast_shadow / in_shadow_range 是 Collect 的条件需求。
        entity = {};
        entity.component_mask = geometry_bit;
        entity.facts.shadow_pass = true;
        entity.facts.cast_shadow = false;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Skip
                && reason == PassPrepareSkipReason::StrategyFiltered
                && !HasRenderNeed(needs, RenderNeed::CollectForCurrentPass)
                && !HasRenderNeed(needs, RenderNeed::ShadowCaster)
                && HasRenderNeed(needs, RenderNeed::ShadowReceiver),
                   "shadow pass must reject non-casters with StrategyFiltered"))
            return 6;

        entity.facts.cast_shadow = true;
        entity.facts.in_shadow_range = false;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Skip
                && reason == PassPrepareSkipReason::StrategyFiltered
                && !HasRenderNeed(needs, RenderNeed::CollectForCurrentPass)
                && HasRenderNeed(needs, RenderNeed::ShadowCaster),
                   "shadow pass must reject out-of-range casters with StrategyFiltered"))
            return 7;

        entity.facts.in_shadow_range = true;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Collect
                && HasRenderNeed(needs, RenderNeed::CollectForCurrentPass),
                   "in-range shadow caster must be collected in shadow pass"))
            return 8;

        // 纯模板载体与 GPU 批次载体：无 Geometry 仍可进当前 pass。
        entity = {};
        entity.component_mask = model_ref_bit;
        entity.template_carrier = true;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Collect
                && HasRenderNeed(needs, RenderNeed::CollectForCurrentPass),
                   "pure model-template carrier must be collected without Geometry"))
            return 9;

        entity = {};
        entity.component_mask = batch_bit;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Collect
                && HasRenderNeed(needs, RenderNeed::CollectForCurrentPass),
                   "instanced model batch carrier must be collected without Geometry"))
            return 10;

        // transform / mobility / 模板准备后的跳过仍沿用原归因。
        entity = {};
        entity.component_mask = geometry_bit;
        entity.transform_valid = false;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Skip
                && reason == PassPrepareSkipReason::NoTransform,
                   "missing transform handle must skip with NoTransform"))
            return 11;

        entity = {};
        entity.component_mask = geometry_bit;
        entity.mobility_matches = false;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Skip
                && reason == PassPrepareSkipReason::MobilityFiltered,
                   "mobility mismatch must skip with MobilityFiltered"))
            return 12;

        entity = {};
        entity.component_mask = geometry_bit;
        entity.template_preparation_failed = true;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Skip
                && reason == PassPrepareSkipReason::TemplatePreparationFailed,
                   "failed template preparation must skip with TemplatePreparationFailed"))
            return 13;

        entity = {};
        entity.component_mask = geometry_bit;
        entity.model_template_available = false;
        if (!Check(EvaluatePassPrepareDecision(entity, needs, reason)
                       == PassPrepareDecision::Skip
                && reason == PassPrepareSkipReason::NoModelTemplate,
                   "missing model template must skip with NoModelTemplate"))
            return 14;
    }

    // ── 2. 结果按值持有、顺序/计数、早退与失效 ────────────────────────
    {
        PassPrepareInputs inputs{};
        inputs.stamp = BaseStamp();
        inputs.has_camera = true;

        PassPrepareResult result{};
        if (!Check(BeginPassPrepareResult(result, inputs) && result.valid
                && result.invalidation == PassPrepareInvalidation::None,
                   "valid camera/pass stamp must begin a prepared result"))
            return 20;

        PassPrepareEntityInput normal{};
        normal.entity_index = 1u;
        normal.entity_generation = 10u;
        normal.component_mask = geometry_bit;
        normal.material_id = 5u;
        normal.texture_id = 6u;

        PassPrepareEntityInput fallback = normal;
        fallback.entity_index = 2u;
        fallback.entity_generation = 20u;
        fallback.facts.has_material_source = false;

        PassPrepareEntityInput invisible = normal;
        invisible.entity_index = 3u;
        invisible.entity_generation = 30u;
        invisible.facts.entity_visible = false;

        uint32_t needs = 0u;
        PassPrepareSkipReason reason = PassPrepareSkipReason::None;
        PassPrepareDecision decision = EvaluatePassPrepareDecision(normal, needs, reason);
        AppendPassPrepareDecision(result, BuildPassPrepareItem(normal, needs, decision, reason));

        decision = EvaluatePassPrepareDecision(fallback, needs, reason);
        AppendPassPrepareDecision(result, BuildPassPrepareItem(fallback, needs, decision, reason));

        decision = EvaluatePassPrepareDecision(invisible, needs, reason);
        AppendPassPrepareDecision(result, BuildPassPrepareItem(invisible, needs, decision, reason));

        if (!Check(result.decisions.GetCount() == 3
                && result.decisions[0].entity_index == 1u
                && result.decisions[1].entity_index == 2u
                && result.decisions[2].entity_index == 3u
                && result.decisions[2].skip_reason == PassPrepareSkipReason::Invisible
                && result.collected_count == 2u
                && result.fallback_material_count == 1u,
                   "result must preserve candidate order and split collected/fallback/skip counts"))
            return 21;

        // 结果出作用域仍持有值：复制后使原结果失效，副本内容必须完整。
        PassPrepareResult copy = result;
        result.Invalidate(PassPrepareInvalidation::CacheRejected);
        if (!Check(!result.valid
                && result.decisions.GetCount() == 0
                && result.collected_count == 0u
                && result.fallback_material_count == 0u
                && !result.batch_result.IsConsumable()
                && copy.valid
                && copy.decisions.GetCount() == 3
                && copy.decisions[0].entity_generation == 10u
                && copy.decisions[0].material_id == 5u
                && copy.decisions[1].skip_reason == PassPrepareSkipReason::None
                && HasRenderNeed(copy.decisions[1].needs, RenderNeed::FallbackMaterial),
                   "prepare result must be value-owned and invalidation must clear without partial output"))
            return 22;

        // 无相机早退必须清掉旧结果且给出 NoCamera 失效原因。
        inputs.has_camera = false;
        if (!Check(!BeginPassPrepareResult(result, inputs)
                && !result.valid
                && result.decisions.GetCount() == 0
                && result.invalidation == PassPrepareInvalidation::NoCamera,
                   "missing camera must fail closed and clear prior result"))
            return 23;

        PassPrepareInvalidation reuse_reason = PassPrepareInvalidation::None;
        if (!Check(!IsPassPrepareResultReusable(result, inputs.stamp, &reuse_reason)
                && reuse_reason == PassPrepareInvalidation::NoCamera
                && IsPassPrepareResultReusable(copy, inputs.stamp, &reuse_reason)
                && reuse_reason == PassPrepareInvalidation::None,
                   "missing-camera result must stay unusable while the prior valid copy remains reusable"))
            return 24;

        inputs.stamp.valid = false;
        inputs.has_camera = true;
        if (!Check(!BeginPassPrepareResult(result, inputs)
                && result.invalidation == PassPrepareInvalidation::InvalidStamp,
                   "invalid prepare stamp must fail closed with InvalidStamp"))
            return 25;
    }

    // ── 3. 失效键逐字段对照 ──────────────────────────────────────────
    {
        const PassPrepareStamp base = BaseStamp();
        PassPrepareStamp prepared{};
        PassPrepareInputs inputs{};
        inputs.stamp = base;
        inputs.has_camera = true;

        PassPrepareResult result{};
        BeginPassPrepareResult(result, inputs);
        prepared = base;

        PassPrepareInvalidation reason = PassPrepareInvalidation::None;
        if (!Check(IsPassPrepareResultReusable(result, base, &reason)
                && reason == PassPrepareInvalidation::None,
                   "identical valid stamp must be reusable"))
            return 30;

        const auto expect_change = [&](const PassPrepareInvalidation expected,
                                       const PassPrepareStamp &changed) -> bool
        {
            const PassPrepareInvalidation diff =
                ComparePassPrepareStamps(changed, prepared);
            PassPrepareInvalidation failure_reason = PassPrepareInvalidation::None;
            const bool reusable = IsPassPrepareResultReusable(result, changed, &failure_reason);
            return diff == expected
                && !reusable
                && failure_reason == expected;
        };

        PassPrepareStamp changed = base;
        changed.pass_slot = RenderPassSlot::Shadow;
        if (!Check(expect_change(PassPrepareInvalidation::PassSlot, changed),
                   "pass slot change must invalidate"))
            return 31;

        changed = base;
        changed.pass_route = RenderPassRoute::ShadowMap;
        if (!Check(expect_change(PassPrepareInvalidation::PassRoute, changed),
                   "pass route change must invalidate"))
            return 32;

        changed = base;
        changed.mobility_filter = 1;
        if (!Check(expect_change(PassPrepareInvalidation::MobilityFilter, changed),
                   "mobility filter change must invalidate"))
            return 33;

        changed = base;
        changed.camera_identity = base.camera_identity + 1u;
        if (!Check(expect_change(PassPrepareInvalidation::Camera, changed),
                   "camera identity change must invalidate"))
            return 34;

        changed = base;
        changed.topology_revision = base.topology_revision + 1u;
        if (!Check(expect_change(PassPrepareInvalidation::Topology, changed),
                   "topology revision change must invalidate"))
            return 35;

        changed = base;
        changed.material_auth_generation = base.material_auth_generation + 1u;
        if (!Check(expect_change(PassPrepareInvalidation::MaterialAuthored, changed),
                   "material authored generation change must invalidate"))
            return 36;

        changed = base;
        changed.materialization_epoch = base.materialization_epoch + 1u;
        if (!Check(expect_change(PassPrepareInvalidation::MaterializationEpoch, changed),
                   "materialization epoch change must invalidate"))
            return 37;

        changed = base;
        changed.render_target_binding_revision =
            base.render_target_binding_revision + 1u;
        if (!Check(expect_change(PassPrepareInvalidation::RenderTargetBinding, changed),
                   "render target binding revision change must invalidate"))
            return 38;

        changed = base;
        changed.ambient_provider_hash = base.ambient_provider_hash + 1u;
        if (!Check(expect_change(PassPrepareInvalidation::AmbientProvider, changed),
                   "ambient provider hash change must invalidate"))
            return 39;

        changed = base;
        changed.ambient_provider_valid = false;
        if (!Check(expect_change(PassPrepareInvalidation::AmbientProvider, changed),
                   "ambient provider validity change must invalidate"))
            return 40;

        changed = base;
        changed.valid = false;
        if (!Check(expect_change(PassPrepareInvalidation::InvalidStamp, changed),
                   "invalid current stamp must fail closed"))
            return 41;

        changed = base;
        changed.camera_identity = base.camera_identity + 1u;
        changed.topology_revision = base.topology_revision + 1u;
        const PassPrepareInvalidation expected_combined =
            static_cast<PassPrepareInvalidation>(
                static_cast<uint32_t>(PassPrepareInvalidation::Camera)
                | static_cast<uint32_t>(PassPrepareInvalidation::Topology));
        if (!Check(expect_change(expected_combined, changed),
                   "multiple changes must report the combined invalidation mask"))
            return 42;

        result.Invalidate(PassPrepareInvalidation::CacheRejected);
        if (!Check(!IsPassPrepareResultReusable(result, base, &reason)
                && reason == PassPrepareInvalidation::CacheRejected,
                   "cache rejection must keep result unusable with explicit reason"))
            return 43;
    }

    // ── 4. 复用 ModelBatchOutputPlanner：每 pass 独立预算/结果状态 ───
    {
        ModelBatchOutputEnvelope envelope{};
        ModelBatchOutputUsage main_usage{};
        ModelBatchOutputUsage shadow_usage{};

        const ModelBatchOutputReservation main_batch =
            PlanModelBatchOutput(2u, 3u, envelope, main_usage);
        const ModelBatchOutputReservation shadow_batch =
            PlanModelBatchOutput(5u, 1u, envelope, shadow_usage);

        if (!Check(main_batch.result == ModelBatchReserveResult::Ok
                && main_batch.model_row_count == 6u
                && main_batch.proxy_row_count == 2u
                && main_batch.segment_count == 1u
                && main_usage.instance_rows == 6u
                && main_usage.decision_rows == 2u
                && shadow_batch.result == ModelBatchReserveResult::Ok
                && shadow_batch.model_row_count == 5u
                && shadow_batch.proxy_row_count == 5u
                && shadow_batch.decision_offset == 0u
                && shadow_batch.command_offset == 0u
                && shadow_usage.instance_rows == 5u
                && shadow_usage.decision_rows == 5u,
                   "batch planner must keep main and shadow budgets independent"))
            return 50;

        const uint64_t shadow_rows_before = shadow_usage.instance_rows;
        const ModelBatchOutputReservation rejected = PlanModelBatchOutput(
            scene::kModelExpansionBatchMatrixCapacity + 1u, 1u, envelope, shadow_usage);
        if (!Check(rejected.result == ModelBatchReserveResult::CapacityExceeded
                && !rejected.model_drawable
                && !rejected.proxy_drawable
                && shadow_usage.instance_rows == shadow_rows_before
                && main_usage.instance_rows == 6u,
                   "rejected batch must not mutate usage or the other pass"))
            return 51;

        ModelBatchResultState main_state{};
        ModelBatchResultState shadow_state{};
        main_state.Publish(1u, 2u);
        shadow_state.Publish(2u, 0u);
        if (!Check(main_state.IsConsumable()
                && !main_state.IsVerifiableEmpty()
                && shadow_state.IsVerifiableEmpty()
                && !shadow_state.IsConsumable()
                && shadow_state.generation == 2u,
                   "per-pass batch result state must distinguish non-empty and verifiable empty"))
            return 52;

        shadow_state.Invalidate();
        if (!Check(!shadow_state.IsConsumable()
                && !shadow_state.IsVerifiableEmpty()
                && main_state.IsConsumable()
                && main_state.request_count == 2u,
                   "invalidating one pass result must not affect the other pass"))
            return 53;
    }

    // ── 5. 复用 ModelGroupRoutingTables：pass 分区隔离 ───────────────
    {
        static_assert(ModelGroupRoutingTables::kPasses == RenderPassSlot::Count,
                      "routing passes must equal physical pass slots");
        ModelGroupRoutingTables routes{};
        if (!Check(routes.Create(), "routing tables must create"))
            return 60;

        routes.SetEntityGroupOffset(RenderPassSlot::Main, 7u, 10u);
        routes.SetEntityGroupOffset(RenderPassSlot::Shadow, 7u, 20u);

        uint32_t main_offset = scene::kModelExpansionInvalidBucketBase;
        uint32_t shadow_offset = scene::kModelExpansionInvalidBucketBase;
        if (!Check(routes.AllocateGroupSlots(RenderPassSlot::Main, 2u, main_offset)
                && routes.AllocateGroupSlots(RenderPassSlot::Shadow, 2u, shadow_offset)
                && main_offset == 0u && shadow_offset == 0u,
                   "both passes must allocate route slots independently"))
            return 61;

        routes.SetGroupRoute(RenderPassSlot::Main, main_offset, 1u, 70u, 11u, 21u, true);
        routes.SetGroupRoute(RenderPassSlot::Shadow, shadow_offset, 1u, 80u, 12u, 22u, true);

        if (!Check(GroupBaseAt(routes, RenderPassSlot::Main, main_offset, 1u) == 70u
                && GroupBaseAt(routes, RenderPassSlot::Shadow, shadow_offset, 1u) == 80u
                && EntityBaseAt(routes, RenderPassSlot::Main, 7u)
                    == 10u
                && EntityBaseAt(routes, RenderPassSlot::Shadow, 7u)
                    == scene::kModelExpansionGroupBucketSlotsPerPass + 20u,
                   "route table must isolate main/shadow entity bases and group routes"))
            return 62;

        routes.ResetPassEntityBases(RenderPassSlot::Main);
        routes.ResetPassGroupRoutes(RenderPassSlot::Main);
        if (!Check(EntityBaseAt(routes, RenderPassSlot::Main, 7u)
                       == scene::kModelExpansionInvalidBucketBase
                && EntityBaseAt(routes, RenderPassSlot::Shadow, 7u)
                    == scene::kModelExpansionGroupBucketSlotsPerPass + 20u
                && GroupBaseAt(routes, RenderPassSlot::Main, main_offset, 1u)
                    == scene::kModelExpansionInvalidBucketBase
                && GroupBaseAt(routes, RenderPassSlot::Shadow, shadow_offset, 1u) == 80u,
                   "resetting main pass must not clear shadow pass routes"))
            return 63;

        routes.Release();
        if (!Check(routes.BucketBaseData() == nullptr
                && routes.GroupRouteData() == nullptr,
                   "releasing route tables must invalidate both views"))
            return 64;
    }

    GLogInfo(u8"=== All PassPrepareContract fixture checks passed (ECS.Render-only) ===");
    return 0;
}

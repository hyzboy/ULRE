/**
 * C2-cache：主帧收集缓存资格与重放计划的设备无关夹具。
 *
 * 只链接 ULRE.ECS.Render，验证：
 *   · 资格判定的每个条件（相机/开关/主帧/ambient/RT 绑定修订/稳态/GPU 剔除/
 *     快照就绪/拓扑修订/物化代际/记录可用/空结果/成员完整/运行表可用）与判定顺序；
 *   · 逐记录重放校验（身份、实体代际、主帧抑制、变换、材质行、模板引用/绑定/组号、
 *     事实行、当前管线）与首个失败下标；
 *   · 重放计划失败时不得写入任何缓存项（无半成品）；
 *   · 无相机早退的契约原因优先于缓存启用条件。
 */

#include <hgl/ecs/support/pipeline/PassCacheContract.h>
#include <hgl/log/Log.h>

#if defined(VK_HEADER_VERSION) || defined(VULKAN_H_)
#error "PassCacheContract fixture must remain device/Vulkan-neutral"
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

        GLogError(u8"[TestPassCacheContract] %s", message);
        return false;
    }

    PassCacheEligibilityInputs BaseEligibility()
    {
        PassCacheEligibilityInputs in{};
        in.has_active_camera = true;
        in.cache_enabled = true;
        in.main_topology_pass = true;
        in.ambient_provider_changed = false;
        in.render_target_binding_changed = false;
        in.last_main_collect_steady = true;
        in.gpu_cull_engaged = true;
        in.snapshot_ready = true;
        in.snapshot_topology_revision = 7u;
        in.current_topology_revision = 7u;
        in.materialization_epoch = 3u;
        in.prepared_materialization_epoch = 3u;
        in.records_available = true;
        in.record_count = 3u;
        in.collected_item_count = 3u;
        in.runtime_table_available = true;
        return in;
    }

    PassCacheRecordFacts GoodRecord()
    {
        PassCacheRecordFacts facts{};
        facts.identity_valid = true;
        facts.entity_alive = true;
        facts.main_pass_suppressed = false;
        facts.transform_valid = true;
        facts.material_row_alive = true;
        facts.model_ref_present = true;
        facts.template_id_valid = true;
        facts.binding_present = true;
        facts.group_in_range = true;
        facts.fact_row_alive = true;
        facts.pipeline_available = true;
        return facts;
    }
}//namespace

int main()
{
    // ── 1. 资格判定逐条件与顺序 ──────────────────────────────────────
    {
        const PassCacheEligibilityInputs base = BaseEligibility();
        if (!Check(EvaluatePassCacheEligibility(base)
                       == PassCacheRejectReason::Eligible,
                   "fully satisfied eligibility inputs must be eligible"))
            return 1;

        const auto expect = [&](const PassCacheRejectReason expected, auto mutate) -> bool
        {
            PassCacheEligibilityInputs in = base;
            mutate(in);
            return EvaluatePassCacheEligibility(in) == expected;
        };

        if (!Check(expect(PassCacheRejectReason::NoActiveCamera,
                          [](PassCacheEligibilityInputs &in) { in.has_active_camera = false; })
                && expect(PassCacheRejectReason::CacheDisabled,
                          [](PassCacheEligibilityInputs &in) { in.cache_enabled = false; })
                && expect(PassCacheRejectReason::NotMainTopologyPass,
                          [](PassCacheEligibilityInputs &in) { in.main_topology_pass = false; })
                && expect(PassCacheRejectReason::AmbientProviderChanged,
                          [](PassCacheEligibilityInputs &in) { in.ambient_provider_changed = true; })
                && expect(PassCacheRejectReason::RenderTargetBindingChanged,
                          [](PassCacheEligibilityInputs &in) { in.render_target_binding_changed = true; })
                && expect(PassCacheRejectReason::NotSteady,
                          [](PassCacheEligibilityInputs &in) { in.last_main_collect_steady = false; })
                && expect(PassCacheRejectReason::GpuCullNotEngaged,
                          [](PassCacheEligibilityInputs &in) { in.gpu_cull_engaged = false; })
                && expect(PassCacheRejectReason::SnapshotNotReady,
                          [](PassCacheEligibilityInputs &in) { in.snapshot_ready = false; })
                && expect(PassCacheRejectReason::TopologyChanged,
                          [](PassCacheEligibilityInputs &in) { in.current_topology_revision = 8u; })
                && expect(PassCacheRejectReason::MaterializationEpochChanged,
                          [](PassCacheEligibilityInputs &in) { in.prepared_materialization_epoch = 2u; })
                && expect(PassCacheRejectReason::RecordsUnavailable,
                          [](PassCacheEligibilityInputs &in) { in.records_available = false; })
                && expect(PassCacheRejectReason::EmptyResult,
                          [](PassCacheEligibilityInputs &in)
                          {
                              in.record_count = 0u;
                              in.collected_item_count = 0u;
                          })
                && expect(PassCacheRejectReason::IncompleteMembership,
                          [](PassCacheEligibilityInputs &in) { in.collected_item_count = 2u; })
                && expect(PassCacheRejectReason::RuntimeTableUnavailable,
                          [](PassCacheEligibilityInputs &in) { in.runtime_table_available = false; }),
                   "every cache eligibility gate must reject with its exact reason"))
            return 2;

        // 多条件同时失败时返回判定顺序中的第一个原因。
        if (!Check(expect(PassCacheRejectReason::NoActiveCamera,
                          [](PassCacheEligibilityInputs &in)
                          {
                              in.has_active_camera = false;
                              in.cache_enabled = false;
                          })
                && expect(PassCacheRejectReason::CacheDisabled,
                          [](PassCacheEligibilityInputs &in)
                          {
                              in.cache_enabled = false;
                              in.ambient_provider_changed = true;
                          })
                && expect(PassCacheRejectReason::TopologyChanged,
                          [](PassCacheEligibilityInputs &in)
                          {
                              in.current_topology_revision = 9u;
                              in.prepared_materialization_epoch = 2u;
                              in.record_count = 0u;
                          })
                && expect(PassCacheRejectReason::EmptyResult,
                          [](PassCacheEligibilityInputs &in)
                          {
                              in.record_count = 0u;
                              in.collected_item_count = 0u;
                              in.runtime_table_available = false;
                          }),
                   "eligibility must report the first failing gate in fixed order"))
            return 3;
    }

    // ── 2. 逐记录重放校验与失败下标 ─────────────────────────────────
    {
        const PassCacheRecordFacts good = GoodRecord();
        if (!Check(EvaluatePassCacheRecord(good)
                       == PassCacheRecordRejectReason::None,
                   "fully valid snapshot record must pass replay validation"))
            return 10;

        const auto expect = [&](const PassCacheRecordRejectReason expected,
                                auto mutate) -> bool
        {
            PassCacheRecordFacts facts = good;
            mutate(facts);
            return EvaluatePassCacheRecord(facts) == expected;
        };

        if (!Check(expect(PassCacheRecordRejectReason::InvalidIdentity,
                          [](PassCacheRecordFacts &f) { f.identity_valid = false; })
                && expect(PassCacheRecordRejectReason::EntityMissingOrStale,
                          [](PassCacheRecordFacts &f) { f.entity_alive = false; })
                && expect(PassCacheRecordRejectReason::MainPassSuppressed,
                          [](PassCacheRecordFacts &f) { f.main_pass_suppressed = true; })
                && expect(PassCacheRecordRejectReason::TransformMissing,
                          [](PassCacheRecordFacts &f) { f.transform_valid = false; })
                && expect(PassCacheRecordRejectReason::MaterialRowMissing,
                          [](PassCacheRecordFacts &f) { f.material_row_alive = false; })
                && expect(PassCacheRecordRejectReason::ModelRefInvalid,
                          [](PassCacheRecordFacts &f) { f.model_ref_present = false; })
                && expect(PassCacheRecordRejectReason::ModelRefInvalid,
                          [](PassCacheRecordFacts &f) { f.template_id_valid = false; })
                && expect(PassCacheRecordRejectReason::TemplateBindingMissing,
                          [](PassCacheRecordFacts &f) { f.binding_present = false; })
                && expect(PassCacheRecordRejectReason::ShadingGroupOutOfRange,
                          [](PassCacheRecordFacts &f) { f.group_in_range = false; })
                && expect(PassCacheRecordRejectReason::FactRowMissing,
                          [](PassCacheRecordFacts &f) { f.fact_row_alive = false; })
                && expect(PassCacheRecordRejectReason::PipelineMissing,
                          [](PassCacheRecordFacts &f) { f.pipeline_available = false; }),
                   "every record replay check must reject with its exact reason"))
            return 11;

        if (!Check(expect(PassCacheRecordRejectReason::InvalidIdentity,
                          [](PassCacheRecordFacts &f)
                          {
                              f.identity_valid = false;
                              f.entity_alive = false;
                              f.transform_valid = false;
                          })
                && expect(PassCacheRecordRejectReason::EntityMissingOrStale,
                          [](PassCacheRecordFacts &f)
                          {
                              f.entity_alive = false;
                              f.transform_valid = false;
                          })
                && expect(PassCacheRecordRejectReason::MainPassSuppressed,
                          [](PassCacheRecordFacts &f)
                          {
                              f.main_pass_suppressed = true;
                              f.transform_valid = false;
                          })
                && expect(PassCacheRecordRejectReason::ModelRefInvalid,
                          [](PassCacheRecordFacts &f)
                          {
                              f.model_ref_present = false;
                              f.binding_present = false;
                          }),
                   "record validation must report the first failing check in fixed order"))
            return 12;
    }

    // ── 3. 重放计划：资格/记录预检失败均不写缓存项 ──────────────────
    {
        const PassCacheEligibilityInputs base = BaseEligibility();
        ValueArray<PassCacheRecordFacts> records;
        records.Add(GoodRecord());
        records.Add(GoodRecord());
        records.Add(GoodRecord());

        PassCacheReplayPlan plan = BuildPassCacheReplayPlan(base, records);
        if (!Check(plan.valid
                && plan.eligibility_reject == PassCacheRejectReason::Eligible
                && plan.record_reject == PassCacheRecordRejectReason::None
                && plan.record_count == 3u
                && plan.rejected_record_index == 0xFFFFFFFFu,
                   "all-valid eligible replay plan must be accepted"))
            return 20;

        // 模拟执行计划：只有 plan.valid 才允许写入项表；失败不得留下半成品。
        ValueArray<uint32_t> committed;
        committed.Add(100u);
        committed.Add(101u);
        uint32_t renderable_count = 2u;
        const auto try_execute = [&](const PassCacheReplayPlan &candidate) -> bool
        {
            if (!candidate.valid)
                return false;

            for (uint32_t i = 0u; i < candidate.record_count; ++i)
            {
                committed.Add(i);
                ++renderable_count;
            }
            return true;
        };

        PassCacheRecordFacts bad_pipeline = GoodRecord();
        bad_pipeline.pipeline_available = false;
        ValueArray<PassCacheRecordFacts> bad_records;
        bad_records.Add(GoodRecord());
        bad_records.Add(GoodRecord());
        bad_records.Add(bad_pipeline);
        bad_records.Add(GoodRecord());

        PassCacheEligibilityInputs four_records = base;
        four_records.record_count = 4u;
        four_records.collected_item_count = 4u;
        PassCacheReplayPlan bad_plan =
            BuildPassCacheReplayPlan(four_records, bad_records);
        if (!Check(!bad_plan.valid
                && bad_plan.eligibility_reject == PassCacheRejectReason::Eligible
                && bad_plan.record_reject == PassCacheRecordRejectReason::PipelineMissing
                && bad_plan.rejected_record_index == 2u
                && !try_execute(bad_plan)
                && committed.GetCount() == 2
                && committed[0] == 100u && committed[1] == 101u
                && renderable_count == 2u,
                   "failed replay plan must reject at the failing record without writing partial cache items"))
            return 21;

        // 资格失败时，计划直接返回资格原因，且不逐记录校验。
        PassCacheEligibilityInputs empty = base;
        empty.record_count = 0u;
        empty.collected_item_count = 0u;
        ValueArray<PassCacheRecordFacts> no_records;
        const PassCacheReplayPlan empty_plan =
            BuildPassCacheReplayPlan(empty, no_records);
        if (!Check(!empty_plan.valid
                && empty_plan.eligibility_reject == PassCacheRejectReason::EmptyResult
                && empty_plan.record_reject == PassCacheRecordRejectReason::None
                && !try_execute(empty_plan)
                && committed.GetCount() == 2
                   , "empty snapshot result must fail closed with EmptyResult and no cache writes"))
            return 22;

        PassCacheEligibilityInputs mismatch_count = base;
        mismatch_count.record_count = 4u;
        mismatch_count.collected_item_count = 4u;
        const PassCacheReplayPlan mismatch_plan =
            BuildPassCacheReplayPlan(mismatch_count, records);
        if (!Check(!mismatch_plan.valid
                && mismatch_plan.eligibility_reject
                    == PassCacheRejectReason::IncompleteMembership
                && mismatch_plan.record_reject == PassCacheRecordRejectReason::None,
                   "plan record count must match eligibility count; mismatch is fail-closed"))
            return 23;

        PassCacheEligibilityInputs unavailable_runtime = base;
        unavailable_runtime.runtime_table_available = false;
        const PassCacheReplayPlan runtime_plan =
            BuildPassCacheReplayPlan(unavailable_runtime, records);
        if (!Check(!runtime_plan.valid
                && runtime_plan.eligibility_reject
                    == PassCacheRejectReason::RuntimeTableUnavailable,
                   "missing runtime table must reject the plan before replay"))
            return 24;

        // 有效计划在同样缓存水位上执行：写入数量与记录数一致。
        if (!Check(try_execute(plan)
                && committed.GetCount() == 5
                && renderable_count == 5u,
                   "accepted replay plan must commit exactly one item per planned record"))
            return 25;
    }

    GLogInfo(u8"=== All PassCacheContract fixture checks passed (ECS.Render-only) ===");
    return 0;
}

#pragma once

#include <hgl/type/ValueArray.h>

#include <cstdint>

namespace hgl::ecs
{
    /**
     * PassCacheContract —— 主帧收集缓存资格与重放计划的设备无关契约（C2-cache）。
     *
     * 设备无关层只消费标量/记录事实：
     *   · 资格：开关、主帧 pass、活动相机、前向 ambient、RT 绑定修订、上帧稳态、
     *     GPU 剔除接管、快照就绪、拓扑修订、物化代际、记录可用性/数量/完整覆盖、
     *     材质运行表是否可用；
     *   · 重放计划：逐记录校验实体代际/主帧抑制/变换/材质行/模板绑定/组号/事实行/
     *     当前管线。计划失败时**不得写入任何项**；调用方仍须按原水位回滚（生产适配
     *     层保留 `RenderFrameCache` 的项表/可渲染计数回滚）。
     *
     * 退役泵与无相机早退次序仍由 `RenderCollectSystem::Update` 保持：先驱动模板、
     * 纹理配置、SSBO 行池退役泵，再取活动相机；无相机直接返回，不进入本契约。
     * 本契约不持有/解引用设备对象、借用指针或命令缓冲。
     */
    namespace pass_prepare
    {
        enum class PassCacheRejectReason : uint8_t
        {
            Eligible = 0,
            NoActiveCamera,
            CacheDisabled,
            NotMainTopologyPass,
            AmbientProviderChanged,
            RenderTargetBindingChanged,
            NotSteady,
            GpuCullNotEngaged,
            SnapshotNotReady,
            TopologyChanged,
            MaterializationEpochChanged,
            RecordsUnavailable,
            EmptyResult,
            IncompleteMembership,
            RuntimeTableUnavailable,
        };

        enum class PassCacheRecordRejectReason : uint8_t
        {
            None = 0,
            InvalidIdentity,
            EntityMissingOrStale,
            MainPassSuppressed,
            TransformMissing,
            MaterialRowMissing,
            ModelRefInvalid,
            TemplateBindingMissing,
            ShadingGroupOutOfRange,
            FactRowMissing,
            PipelineMissing,
        };

        struct PassCacheEligibilityInputs
        {
            bool has_active_camera = false;
            bool cache_enabled = false;
            bool main_topology_pass = false;
            bool ambient_provider_changed = false;
            bool render_target_binding_changed = false;
            bool last_main_collect_steady = false;
            bool gpu_cull_engaged = false;
            bool snapshot_ready = false;
            uint64_t snapshot_topology_revision = 0u;
            uint64_t current_topology_revision = 0u;
            uint64_t materialization_epoch = 0u;
            uint64_t prepared_materialization_epoch = 0u;
            bool records_available = false;
            uint32_t record_count = 0u;
            uint32_t collected_item_count = 0u;
            bool runtime_table_available = false;
        };

        struct PassCacheRecordFacts
        {
            bool identity_valid = false;       ///< entity_index != 无效 && member_kind != 0
            bool entity_alive = false;         ///< 原时点 GetEntity 解析到同一代际
            bool main_pass_suppressed = false; ///< 主帧 pass 被抑制
            bool transform_valid = false;
            bool material_row_alive = false;
            bool model_ref_present = false;
            bool template_id_valid = false;
            bool binding_present = false;
            bool group_in_range = false;
            bool fact_row_alive = false;
            bool pipeline_available = false;
        };

        struct PassCacheReplayPlan
        {
            PassCacheRejectReason eligibility_reject =
                PassCacheRejectReason::CacheDisabled;
            PassCacheRecordRejectReason record_reject =
                PassCacheRecordRejectReason::None;
            uint32_t rejected_record_index = 0xFFFFFFFFu;
            uint32_t record_count = 0u;
            bool valid = false;

            void Clear()
            {
                eligibility_reject = PassCacheRejectReason::CacheDisabled;
                record_reject = PassCacheRecordRejectReason::None;
                rejected_record_index = 0xFFFFFFFFu;
                record_count = 0u;
                valid = false;
            }
        };

        inline PassCacheRejectReason EvaluatePassCacheEligibility(
            const PassCacheEligibilityInputs &inputs) noexcept
        {
            if (!inputs.has_active_camera)
                return PassCacheRejectReason::NoActiveCamera;
            if (!inputs.cache_enabled)
                return PassCacheRejectReason::CacheDisabled;
            if (!inputs.main_topology_pass)
                return PassCacheRejectReason::NotMainTopologyPass;
            if (inputs.ambient_provider_changed)
                return PassCacheRejectReason::AmbientProviderChanged;
            if (inputs.render_target_binding_changed)
                return PassCacheRejectReason::RenderTargetBindingChanged;
            if (!inputs.last_main_collect_steady)
                return PassCacheRejectReason::NotSteady;
            if (!inputs.gpu_cull_engaged)
                return PassCacheRejectReason::GpuCullNotEngaged;
            if (!inputs.snapshot_ready)
                return PassCacheRejectReason::SnapshotNotReady;
            if (inputs.snapshot_topology_revision
                != inputs.current_topology_revision)
                return PassCacheRejectReason::TopologyChanged;
            if (inputs.materialization_epoch
                != inputs.prepared_materialization_epoch)
                return PassCacheRejectReason::MaterializationEpochChanged;
            if (!inputs.records_available)
                return PassCacheRejectReason::RecordsUnavailable;
            if (inputs.record_count == 0u)
                return PassCacheRejectReason::EmptyResult;
            if (inputs.collected_item_count != inputs.record_count)
                return PassCacheRejectReason::IncompleteMembership;
            if (!inputs.runtime_table_available)
                return PassCacheRejectReason::RuntimeTableUnavailable;
            return PassCacheRejectReason::Eligible;
        }

        inline PassCacheRecordRejectReason EvaluatePassCacheRecord(
            const PassCacheRecordFacts &facts) noexcept
        {
            if (!facts.identity_valid)
                return PassCacheRecordRejectReason::InvalidIdentity;
            if (!facts.entity_alive)
                return PassCacheRecordRejectReason::EntityMissingOrStale;
            if (facts.main_pass_suppressed)
                return PassCacheRecordRejectReason::MainPassSuppressed;
            if (!facts.transform_valid)
                return PassCacheRecordRejectReason::TransformMissing;
            if (!facts.material_row_alive)
                return PassCacheRecordRejectReason::MaterialRowMissing;
            if (!facts.model_ref_present || !facts.template_id_valid)
                return PassCacheRecordRejectReason::ModelRefInvalid;
            if (!facts.binding_present)
                return PassCacheRecordRejectReason::TemplateBindingMissing;
            if (!facts.group_in_range)
                return PassCacheRecordRejectReason::ShadingGroupOutOfRange;
            if (!facts.fact_row_alive)
                return PassCacheRecordRejectReason::FactRowMissing;
            if (!facts.pipeline_available)
                return PassCacheRecordRejectReason::PipelineMissing;
            return PassCacheRecordRejectReason::None;
        }

        inline PassCacheReplayPlan BuildPassCacheReplayPlan(
            const PassCacheEligibilityInputs &eligibility,
            const ValueArray<PassCacheRecordFacts> &records)
        {
            PassCacheReplayPlan plan{};
            plan.eligibility_reject = EvaluatePassCacheEligibility(eligibility);
            if (plan.eligibility_reject != PassCacheRejectReason::Eligible)
                return plan;

            if (records.GetCount() != static_cast<int>(eligibility.record_count))
            {
                plan.eligibility_reject = PassCacheRejectReason::IncompleteMembership;
                return plan;
            }

            const int record_count = records.GetCount();
            for (int i = 0; i < record_count; ++i)
            {
                const PassCacheRecordRejectReason reason =
                    EvaluatePassCacheRecord(records[i]);
                if (reason != PassCacheRecordRejectReason::None)
                {
                    plan.record_reject = reason;
                    plan.rejected_record_index = static_cast<uint32_t>(i);
                    return plan;
                }
            }

            plan.record_count = eligibility.record_count;
            plan.valid = true;
            return plan;
        }
    }//namespace pass_prepare
}//namespace hgl::ecs

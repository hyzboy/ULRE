#pragma once

#include <hgl/ecs/core/entity/EntityHandle.h>
#include <hgl/ecs/support/pipeline/PassPrepareContract.h>
#include <hgl/type/ValueArray.h>

#include <glm/glm.hpp>

#include <cstdint>

namespace hgl::ecs
{
    /**
     * PassCandidateExtractor —— 每 pass 对象提取与可见性事实的设备无关核心（C2-02）。
     *
     * 设备/资产适配层只在原时点读取事实：
     *   · Geometry 活跃行（行序 + owner 是否存在 + 当前实体代际）；
     *   · 存活实体扫描（实体 ID 与当前代际、是否挂 Geometry / GPUModelRef /
     *     GPUInstancedModelBatch）；
     *   · 实体能力与资产事实：Spatial 可见性、主帧抑制、CanRender、HasAnyMaterialSource、
     *     阴影 caster/receiver、阴影最大距离、世界位置、移动性、材质/纹理行号与待就绪标记。
     *
     * 本层负责：
     *   · 按原顺序组织「Geometry 活跃集 + 纯模板载体（无 Geometry 的 GPUModelRef /
     *     GPUInstancedModelBatch）」候选；null owner、代际不匹配的候选不进入集合；
     *   · 合成 pass 可见性（非阴影 pass 应用主帧抑制）、阴影距离裁剪、策略事实与
     *     最终决定/跳过原因，并保留待就绪标记。
     *
     * 本层不读取设备对象、不做 GPU 剔除/同步/上传/命令录制。
     */
    namespace pass_prepare
    {
        enum class PassCandidateSource : uint8_t
        {
            GeometryActiveSet = 0,
            TemplateCarrierScan = 1,
        };

        struct PassCandidateGeometryRow
        {
            EntityID owner{};
            bool owner_present = false;
            /// 原时点 `GetEntity(owner)` 仍解析到同一代际时的当前 generation；0 = 缺失/陈旧。
            uint32_t resolved_generation = 0u;
        };

        struct PassCandidateAliveEntity
        {
            EntityID id{};
            /// 原时点实体仍存活时的当前 generation；0 = 缺失/陈旧。
            uint32_t resolved_generation = 0u;
            bool has_geometry_component = false;
            bool has_gpu_model_ref = false;
            bool has_gpu_instanced_batch = false;
        };

        struct PassCandidateExtractionInputs
        {
            ValueArray<PassCandidateGeometryRow> geometry_rows;
            ValueArray<PassCandidateAliveEntity> alive_entities;
        };

        struct PassCandidateIdentity
        {
            EntityID entity_id{};
            PassCandidateSource source = PassCandidateSource::GeometryActiveSet;
        };

        struct PassCandidateExtractionResult
        {
            ValueArray<PassCandidateIdentity> candidates;
            uint32_t skipped_null_geometry_owner = 0u;
            uint32_t skipped_stale_geometry_owner = 0u;
            uint32_t skipped_stale_alive_entity = 0u;
            uint32_t skipped_alive_entity_with_geometry = 0u;
            uint32_t skipped_alive_entity_without_carrier = 0u;

            void Clear()
            {
                candidates.Clear();
                skipped_null_geometry_owner = 0u;
                skipped_stale_geometry_owner = 0u;
                skipped_stale_alive_entity = 0u;
                skipped_alive_entity_with_geometry = 0u;
                skipped_alive_entity_without_carrier = 0u;
            }
        };

        inline bool IsCurrentEntityIdentity(
            const EntityID id,
            const uint32_t resolved_generation) noexcept
        {
            return resolved_generation != 0u
                && id.generation == resolved_generation;
        }

        inline void ExtractPassCandidates(
            const PassCandidateExtractionInputs &inputs,
            PassCandidateExtractionResult &out)
        {
            out.Clear();

            const int geometry_count = inputs.geometry_rows.GetCount();
            for (int i = 0; i < geometry_count; ++i)
            {
                const PassCandidateGeometryRow &row = inputs.geometry_rows[i];
                if (!row.owner_present)
                {
                    ++out.skipped_null_geometry_owner;
                    continue;
                }
                if (!IsCurrentEntityIdentity(row.owner, row.resolved_generation))
                {
                    ++out.skipped_stale_geometry_owner;
                    continue;
                }

                PassCandidateIdentity candidate{};
                candidate.entity_id = row.owner;
                candidate.source = PassCandidateSource::GeometryActiveSet;
                out.candidates.Add(candidate);
            }

            const int alive_count = inputs.alive_entities.GetCount();
            for (int i = 0; i < alive_count; ++i)
            {
                const PassCandidateAliveEntity &row = inputs.alive_entities[i];
                if (!IsCurrentEntityIdentity(row.id, row.resolved_generation))
                {
                    ++out.skipped_stale_alive_entity;
                    continue;
                }
                if (row.has_geometry_component)
                {
                    ++out.skipped_alive_entity_with_geometry;
                    continue;
                }
                if (!row.has_gpu_model_ref && !row.has_gpu_instanced_batch)
                {
                    ++out.skipped_alive_entity_without_carrier;
                    continue;
                }

                PassCandidateIdentity candidate{};
                candidate.entity_id = row.id;
                candidate.source = PassCandidateSource::TemplateCarrierScan;
                out.candidates.Add(candidate);
            }
        }

        struct PassVisibilityContext
        {
            bool shadow_pass = false;
            bool has_shadow_origin = false;
            glm::vec3 shadow_origin{0.0f};
            int32_t mobility_filter = -1;
        };

        struct PassEntityFactSnapshot
        {
            uint32_t entity_index = 0u;
            uint32_t entity_generation = 0u;
            uint32_t component_mask = 0u;
            bool has_owner = false;
            bool template_carrier = false;
            bool spatial_visible = false;
            bool main_pass_suppressed = false;
            bool renderable = false;          ///< CanRender：几何/必需材质就绪
            bool has_material_source = false; ///< HasAnyMaterialSource
            bool cast_shadow = true;
            bool receive_shadow = true;
            bool transform_valid = true;
            bool has_world_position = false;
            glm::vec3 world_position{0.0f};
            float shadow_max_distance = 0.0f;
            int32_t mobility = -1;
            bool template_preparation_failed = false;
            bool model_template_available = true;
            bool pending_geometry_resource = false;
            bool pending_material_resource = false;
            uint32_t material_id = 0u;
            uint32_t texture_id = 0u;
            MaterialSelectionFacts material_selection{};
        };

        struct PassStrategyEvaluation
        {
            PassPrepareEntityInput prepare_input{};
            uint32_t needs = 0u;
            PassPrepareDecision decision = PassPrepareDecision::Skip;
            PassPrepareSkipReason skip_reason = PassPrepareSkipReason::None;
            bool in_shadow_range = true;
        };

        inline PassStrategyEvaluation EvaluatePassStrategy(
            const PassVisibilityContext &context,
            const PassEntityFactSnapshot &snapshot)
        {
            PassStrategyEvaluation out{};

            if (context.shadow_pass
             && snapshot.has_owner
             && snapshot.shadow_max_distance > 0.0f
             && context.has_shadow_origin
             && snapshot.transform_valid
             && snapshot.has_world_position)
            {
                const glm::vec3 diff =
                    snapshot.world_position - context.shadow_origin;
                out.in_shadow_range =
                    glm::dot(diff, diff)
                    <= snapshot.shadow_max_distance * snapshot.shadow_max_distance;
            }

            StrategyFacts facts{};
            facts.entity_visible =
                snapshot.spatial_visible
                && (context.shadow_pass || !snapshot.main_pass_suppressed);
            facts.has_owner = snapshot.has_owner;
            facts.renderable = snapshot.template_carrier || snapshot.renderable;
            facts.has_material_source =
                snapshot.template_carrier || snapshot.has_material_source;
            facts.cast_shadow = snapshot.cast_shadow;
            facts.receive_shadow = snapshot.receive_shadow;
            facts.shadow_pass = context.shadow_pass;
            facts.in_shadow_range = out.in_shadow_range;

            PassPrepareEntityInput input{};
            input.entity_index = snapshot.entity_index;
            input.entity_generation = snapshot.entity_generation;
            input.component_mask = snapshot.component_mask;
            input.facts = facts;
            input.template_carrier = snapshot.template_carrier;
            input.transform_valid = snapshot.transform_valid;
            input.mobility_matches =
                context.mobility_filter < 0
                || snapshot.mobility == context.mobility_filter;
            input.template_preparation_failed = snapshot.template_preparation_failed;
            input.model_template_available = snapshot.model_template_available;
            input.pending_geometry_resource = snapshot.pending_geometry_resource;
            input.pending_material_resource = snapshot.pending_material_resource;
            input.material_id = snapshot.material_id;
            input.texture_id = snapshot.texture_id;
            input.material_selection = snapshot.material_selection;

            out.prepare_input = input;
            out.decision = EvaluatePassPrepareDecision(
                input, out.needs, out.skip_reason);
            return out;
        }
    }//namespace pass_prepare
}//namespace hgl::ecs

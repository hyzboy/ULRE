/**
 * C2-02：每 pass 对象提取与可见性事实的无设备夹具。
 *
 * 只链接 ULRE.ECS.Render，验证：
 *   · Geometry 活跃集按原行序 + 纯模板载体按存活扫描顺序组织；
 *   · null owner、代际不匹配、空场景、有 Geometry 的实体不重复进入载体扫描；
 *   · 主帧抑制只影响非阴影 pass；阴影 caster/距离裁剪/变换无效保持旧语义；
 *   · mobility 过滤、缺 owner、待就绪资源（保留待就绪标记+NotRenderable 原因）、
 *     模板准备失败/无模板的原因；
 *   · 无相机早退与结果身份顺序一致；
 *   · 普通图元/模板组的材质选择事实与请求投影（值所有权、用途/覆盖输入、
 *     材质/顶点/拓扑/pass/修订/就绪与缺失失败）；
 *   · 材质回退决策与前向/深度/阴影/模板组程序变体选择、请求与原因；
 *   · CPU 稳定排序的同键次序、混合普通/模板保序与 PrimitiveType 键传播；
 *   · 批次范围/对齐容量、模板组键、路由键与计划分组边界。
 */

#include <hgl/ecs/support/pipeline/PassCandidateExtractor.h>
#include <hgl/ecs/support/pipeline/MaterialSelectionPolicy.h>
#include <hgl/ecs/support/pipeline/BatchOrdering.h>
#include <hgl/ecs/support/pipeline/BatchPlanning.h>
#include <hgl/mtl/MaterialResolver.h>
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

    // ── 6. C2-select-facts：普通图元/模板的材质选择事实投影 ─────────
    {
        auto make_vertex_input = [](bool with_normal, bool with_uv)
        {
            ::hgl::mtl::MaterialVertexInputFacts out{};
            out.has_format = true;
            uint32_t count = 0u;
            ::hgl::mtl::MaterialVertexAttributeFact position{};
            position.semantic = ::hgl::render::VertexSemantic::Position;
            position.format = ::hgl::mtl::MaterialVertexFormat::R32G32B32_SFLOAT;
            position.vec_size = 3u;
            position.stride = 32u;
            out.attributes[count++] = position;
            if (with_normal)
            {
                ::hgl::mtl::MaterialVertexAttributeFact normal{};
                normal.semantic = ::hgl::render::VertexSemantic::Normal;
                normal.format = ::hgl::mtl::MaterialVertexFormat::R32G32B32_SFLOAT;
                normal.vec_size = 3u;
                normal.stride = 32u;
                out.attributes[count++] = normal;
            }
            if (with_uv)
            {
                ::hgl::mtl::MaterialVertexAttributeFact uv{};
                uv.semantic = ::hgl::render::VertexSemantic::TexCoord;
                uv.format = ::hgl::mtl::MaterialVertexFormat::R32G32_SFLOAT;
                uv.vec_size = 2u;
                uv.stride = 32u;
                out.attributes[count++] = uv;
            }
            out.attribute_count = count;
            return out;
        };

        const ::hgl::mtl::MaterialVertexInputFacts primitive_vertex =
            make_vertex_input(true, true);

        MaterialSelectionFactInputs primitive_input{};
        primitive_input.entity_id = EntityID(301u, 12u);
        primitive_input.subject = MaterialSelectionSubject::Primitive;
        primitive_input.material_source_present = true;
        primitive_input.material_id = 41u;
        primitive_input.texture_id = 42u;
        primitive_input.runtime_row_id = 7u;
        primitive_input.runtime_row_present = true;
        primitive_input.material_authored_generation = 11u;
        primitive_input.recipe_hash = 0x1111u;
        primitive_input.effective_recipe_hash = 0x2222u;
        primitive_input.fallback_error_kind =
            ::hgl::mtl::MaterialErrorKind::MissingTextureResource;
        primitive_input.primitive_type = ::hgl::render::PrimitiveType::Triangles;
        primitive_input.vertex_input = primitive_vertex;
        primitive_input.use_meshlet_task_pipeline = true;
        primitive_input.complement_dither = true;
        primitive_input.pass_route = RenderPassRoute::Color;
        primitive_input.program_purpose =
            ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
        primitive_input.runtime_row_purpose =
            ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
        primitive_input.coverage.normalized = true;
        primitive_input.coverage.alpha_test = true;
        primitive_input.coverage.dither = true;
        primitive_input.coverage.alpha_cutoff = 0.35f;
        primitive_input.materialization_epoch = 9u;
        primitive_input.ambient_provider_hash = 0x55AAu;
        primitive_input.ambient_provider_valid = true;
        primitive_input.material_resource_pending = true;
        primitive_input.program_ready = true;

        const MaterialSelectionFacts primitive_facts =
            ProjectMaterialSelectionFacts(primitive_input);
        const MaterialSelectionRequestFacts primitive_request =
            ProjectMaterialSelectionRequestFacts(primitive_facts);

        primitive_input.material_id = 999u;
        primitive_input.vertex_input = {};

        if (!Check(primitive_facts.entity_id == EntityID(301u, 12u)
                && primitive_facts.subject == MaterialSelectionSubject::Primitive
                && !primitive_facts.template_carrier
                && primitive_facts.material_source_present
                && primitive_facts.material_id == 41u
                && primitive_facts.texture_id == 42u
                && primitive_facts.runtime_row_id == 7u
                && primitive_facts.runtime_row_present
                && primitive_facts.material_authored_generation == 11u
                && primitive_facts.recipe_hash == 0x1111u
                && primitive_facts.effective_recipe_hash == 0x2222u
                && primitive_facts.effective_recipe_ready
                && primitive_facts.fallback_error_kind
                    == ::hgl::mtl::MaterialErrorKind::MissingTextureResource
                && primitive_facts.has_vertex_format
                && primitive_facts.has_vertex_normal
                && primitive_facts.has_texcoord
                && primitive_facts.vertex_input_hash
                    == primitive_vertex.GetVertexInputHash()
                && primitive_facts.use_meshlet_task_pipeline
                && primitive_facts.complement_dither
                && !primitive_facts.shadow_pass
                && primitive_facts.pass_index == RenderPassSlot::Main
                && primitive_facts.program_purpose
                    == ::hgl::mtl::ShaderProgramPurpose::ForwardColor
                && primitive_facts.coverage.normalized
                && primitive_facts.coverage.alpha_test
                && primitive_facts.coverage.dither
                && primitive_facts.coverage.alpha_cutoff == 0.35f
                && primitive_facts.materialization_epoch == 9u
                && primitive_facts.ambient_provider_hash == 0x55AAu
                && primitive_facts.ambient_provider_valid
                && !primitive_facts.geometry_resource_pending
                && primitive_facts.material_resource_pending
                && primitive_facts.program_ready
                && primitive_facts.failure
                    == MaterialSelectionFailure::None,
                   "primitive material selection facts must preserve value-owned material/vertex/pass/purpose/coverage/revision/readiness fields"))
            return 60;

        if (!Check(primitive_request.entity_id == primitive_facts.entity_id
                && primitive_request.subject == MaterialSelectionSubject::Primitive
                && primitive_request.material_id == 41u
                && primitive_request.texture_id == 42u
                && primitive_request.runtime_row_id == 7u
                && primitive_request.material_authored_generation == 11u
                && primitive_request.recipe_hash == 0x1111u
                && primitive_request.effective_recipe_hash == 0x2222u
                && primitive_request.fallback_error_kind
                    == ::hgl::mtl::MaterialErrorKind::MissingTextureResource
                && primitive_request.primitive_type
                    == ::hgl::render::PrimitiveType::Triangles
                && primitive_request.vertex_input.has_format
                && primitive_request.vertex_input.HasSemantic(
                    ::hgl::render::VertexSemantic::Normal)
                && primitive_request.vertex_input.HasSemantic(
                    ::hgl::render::VertexSemantic::TexCoord)
                && primitive_request.use_meshlet_task_pipeline
                && primitive_request.complement_dither
                && !primitive_request.shadow_pass
                && primitive_request.pass_index == RenderPassSlot::Main
                && primitive_request.program_purpose
                    == ::hgl::mtl::ShaderProgramPurpose::ForwardColor
                && primitive_request.runtime_row_purpose
                    == ::hgl::mtl::ShaderProgramPurpose::ForwardColor
                && primitive_request.coverage.alpha_test
                && primitive_request.coverage.dither
                && primitive_request.coverage.alpha_cutoff == 0.35f
                && primitive_request.materialization_epoch == 9u
                && primitive_request.ambient_provider_hash == 0x55AAu
                && primitive_request.ambient_provider_valid
                && primitive_request.material_resource_pending
                && primitive_request.program_ready,
                   "material selection request must keep the same purpose/coverage/vertex and revision identity without borrowing storage"))
            return 61;

        const ::hgl::mtl::MaterialVertexInputFacts shadow_vertex =
            make_vertex_input(false, true);

        MaterialSelectionFactInputs template_input{};
        template_input.entity_id = EntityID(302u, 4u);
        template_input.subject = MaterialSelectionSubject::TemplateGroup;
        template_input.template_carrier = true;
        template_input.template_id = 55u;
        template_input.group_index = 2u;
        template_input.runtime_row_id = 0xFFFFFFFFu;
        template_input.recipe_hash = 0x3333u;
        template_input.primitive_type = ::hgl::render::PrimitiveType::Lines;
        template_input.vertex_input = shadow_vertex;
        template_input.pass_route = RenderPassRoute::ShadowMap;
        template_input.shadow_pass = true;
        template_input.program_purpose =
            ::hgl::mtl::ShaderProgramPurpose::ShadowDepth;
        template_input.runtime_row_purpose =
            ::hgl::mtl::ShaderProgramPurpose::ForwardColor;
        template_input.coverage.normalized = true;
        template_input.coverage.dither = true;
        template_input.coverage.alpha_cutoff = 0.5f;
        template_input.materialization_epoch = 13u;
        template_input.ambient_provider_hash = 0x77u;
        template_input.ambient_provider_valid = true;
        template_input.geometry_resource_pending = true;
        template_input.material_resource_pending = true;
        template_input.failure =
            MaterialSelectionFailure::MissingMaterialRuntimeRow;

        const MaterialSelectionFacts template_facts =
            ProjectMaterialSelectionFacts(template_input);
        const MaterialSelectionRequestFacts template_request =
            ProjectMaterialSelectionRequestFacts(template_facts);

        if (!Check(template_facts.template_carrier
                && template_facts.template_id == 55u
                && template_facts.group_index == 2u
                && template_facts.subject == MaterialSelectionSubject::TemplateGroup
                && template_facts.shadow_pass
                && template_facts.pass_index == RenderPassSlot::Shadow
                && template_facts.pass_route == RenderPassRoute::ShadowMap
                && template_facts.program_purpose
                    == ::hgl::mtl::ShaderProgramPurpose::ShadowDepth
                && template_facts.runtime_row_purpose
                    == ::hgl::mtl::ShaderProgramPurpose::ForwardColor
                && template_facts.primitive_type
                    == ::hgl::render::PrimitiveType::Lines
                && template_facts.has_vertex_format
                && !template_facts.has_vertex_normal
                && template_facts.has_texcoord
                && !template_facts.runtime_row_present
                && template_facts.recipe_hash == 0x3333u
                && template_facts.effective_recipe_hash == 0u
                && !template_facts.effective_recipe_ready
                && template_facts.coverage.alpha_test == false
                && template_facts.coverage.dither
                && template_facts.geometry_resource_pending
                && template_facts.material_resource_pending
                && template_facts.failure
                    == MaterialSelectionFailure::MissingMaterialRuntimeRow
                && template_request.shadow_pass
                && template_request.pass_index == RenderPassSlot::Shadow
                && template_request.program_purpose
                    == ::hgl::mtl::ShaderProgramPurpose::ShadowDepth
                && template_request.failure
                    == MaterialSelectionFailure::MissingMaterialRuntimeRow,
                   "template group facts must preserve group identity, shadow purpose, vertex availability and missing/failure facts"))
            return 62;

        ::hgl::mtl::MaterialRecipe normalized_recipe{};
        normalized_recipe.render_state_overrides.has_alpha_test = true;
        normalized_recipe.render_state_overrides.alpha_test = true;
        normalized_recipe.render_state_overrides.has_alpha_cutoff = true;
        normalized_recipe.render_state_overrides.alpha_cutoff = 0.3f;
        normalized_recipe.render_state_overrides.has_dither = true;
        normalized_recipe.render_state_overrides.dither = true;
        normalized_recipe.render_state_overrides.has_pipeline_config = true;
        const MaterialSelectionCoverageInputFacts normalized_coverage =
            ProjectMaterialCoverageInputFacts(normalized_recipe);
        if (!Check(normalized_coverage.normalized
                && normalized_coverage.has_alpha_test
                && normalized_coverage.has_dither
                && normalized_coverage.has_alpha_cutoff
                && normalized_coverage.alpha_test
                && normalized_coverage.dither
                && normalized_coverage.alpha_cutoff == 0.3f,
                   "normalized recipe must project raw alpha/dither coverage inputs"))
            return 63;

        ::hgl::mtl::MaterialRecipe raw_recipe{};
        raw_recipe.render_state_overrides.has_alpha_test = true;
        raw_recipe.render_state_overrides.alpha_test = true;
        const MaterialSelectionCoverageInputFacts raw_coverage =
            ProjectMaterialCoverageInputFacts(raw_recipe);
        if (!Check(!raw_coverage.normalized
                && raw_coverage.has_alpha_test
                && raw_coverage.alpha_test
                && !raw_coverage.has_dither
                && !raw_coverage.dither
                && !raw_coverage.has_alpha_cutoff
                && raw_coverage.alpha_cutoff == 0.5f,
                   "unnormalized recipe must keep declared raw coverage flags without inventing build-layer derivation"))
            return 64;

        ValueArray<MaterialSelectionFacts> candidates;
        candidates.Add(primitive_facts);
        candidates.Add(template_facts);

        ValueArray<MaterialSelectionRequestFacts> requests;
        for (int i = 0; i < candidates.GetCount(); ++i)
            requests.Add(ProjectMaterialSelectionRequestFacts(candidates[i]));

        PassPrepareResult result{};
        PassEntityFactSnapshot snapshot = BaseSnapshot();
        snapshot.entity_index = 301u;
        snapshot.entity_generation = 12u;
        snapshot.material_selection = primitive_facts;
        const PassStrategyEvaluation eval =
            EvaluatePassStrategy(PassVisibilityContext{}, snapshot);
        AppendPassPrepareDecision(result,
            BuildPassPrepareItem(eval.prepare_input, eval.needs,
                                 eval.decision, eval.skip_reason));

        const MaterialSelectionRequestFacts request_copy = requests[1];
        if (!Check(candidates.GetCount() == 2
                && requests.GetCount() == 2
                && requests[0].entity_id == EntityID(301u, 12u)
                && requests[1].entity_id == EntityID(302u, 4u)
                && requests[0].subject == MaterialSelectionSubject::Primitive
                && requests[1].subject == MaterialSelectionSubject::TemplateGroup
                && requests[1].primitive_type
                    == ::hgl::render::PrimitiveType::Lines
                && result.decisions.GetCount() == 1
                && result.decisions[0].material_selection.entity_id
                    == EntityID(301u, 12u)
                && result.decisions[0].material_selection.has_vertex_normal
                && result.decisions[0].material_selection.coverage.alpha_test
                && result.decisions[0].material_selection.recipe_hash == 0x1111u
                && request_copy.entity_id == EntityID(302u, 4u)
                && request_copy.template_id == 55u
                && request_copy.group_index == 2u
                && request_copy.pass_index == RenderPassSlot::Shadow,
                   "candidate list and prepare item propagation must preserve order and value-owned material facts"))
            return 65;
    }

    // ── 7. C2-select：材质、程序变体与回退选择策略 ───────────────────
    {
        using ::hgl::mtl::MaterialErrorKind;
        using ::hgl::mtl::ShaderProgramPurpose;

        MaterialFallbackPolicyInputs fallback{};
        MaterialFallbackDecision decision =
            SelectMaterialFallbackDecision(fallback);
        if (!Check(decision.action == MaterialFallbackAction::RejectRecipe
                && decision.reason == MaterialFallbackReason::RecipeBuildRejected,
                   "failed recipe build without fallback requirement must be rejected"))
            return 70;

        fallback.recipe_build_succeeded = true;
        decision = SelectMaterialFallbackDecision(fallback);
        if (!Check(decision.action == MaterialFallbackAction::KeepRecipe
                && decision.fallback_error_kind == MaterialErrorKind::None
                && decision.reason == MaterialFallbackReason::None
                && !decision.attach_marker
                && !decision.count_fallback_build,
                   "healthy recipe must keep its primary material"))
            return 71;

        fallback.recipe_fallback_error_kind =
            MaterialErrorKind::UnknownMaterialDomain;
        decision = SelectMaterialFallbackDecision(fallback);
        if (!Check(decision.action == MaterialFallbackAction::UseRecipeFallback
                && decision.fallback_error_kind
                    == MaterialErrorKind::UnknownMaterialDomain
                && decision.reason == MaterialFallbackReason::RecipeDeclared
                && decision.attach_marker
                && decision.count_fallback_build,
                   "recipe-declared fallback must be selected without reclassifying it"))
            return 72;

        fallback = {};
        fallback.recipe_build_succeeded = true;
        fallback.terminal_required_texture_failure = true;
        fallback.geometry_error_kind = MaterialErrorKind::MissingVertexNormal;
        decision = SelectMaterialFallbackDecision(fallback);
        if (!Check(decision.action == MaterialFallbackAction::BuildFallbackRecipe
                && decision.fallback_error_kind
                    == MaterialErrorKind::MissingTextureResource
                && decision.reason
                    == MaterialFallbackReason::RequiredTextureTerminalFailure
                && decision.attach_marker
                && decision.count_fallback_build,
                   "terminal texture failure must take priority over geometry mismatch and select texture fallback"))
            return 73;

        fallback.terminal_required_texture_failure = false;
        fallback.geometry_error_kind = MaterialErrorKind::MissingTextureUV;
        decision = SelectMaterialFallbackDecision(fallback);
        if (!Check(decision.action == MaterialFallbackAction::BuildFallbackRecipe
                && decision.fallback_error_kind
                    == MaterialErrorKind::MissingTextureUV
                && decision.reason == MaterialFallbackReason::GeometryMismatch,
                   "geometry mismatch must select the classified geometry error fallback"))
            return 74;

        fallback = {};
        fallback.fallback_material_required = true;
        fallback.has_material_source = false;
        decision = SelectMaterialFallbackDecision(fallback);
        if (!Check(decision.action == MaterialFallbackAction::BuildFallbackRecipe
                && decision.fallback_error_kind
                    == MaterialErrorKind::MissingMaterialSource
                && decision.reason == MaterialFallbackReason::MissingMaterialSource
                && decision.attach_marker,
                   "missing material source must select the error fallback instead of dropping the primitive"))
            return 75;

        fallback.has_material_source = true;
        decision = SelectMaterialFallbackDecision(fallback);
        if (!Check(decision.action == MaterialFallbackAction::RejectRecipe
                && decision.reason == MaterialFallbackReason::RecipeBuildRejected,
                   "failed recipe build with a material source must keep the hard failure"))
            return 76;

        auto make_facts = [](const bool has_source,
                             const MaterialErrorKind fallback_kind,
                             const bool template_group,
                             const bool complement_dither)
        {
            MaterialSelectionFactInputs input{};
            input.entity_id = EntityID(401u, 2u);
            input.subject = template_group
                ? MaterialSelectionSubject::TemplateGroup
                : MaterialSelectionSubject::Primitive;
            input.template_carrier = template_group;
            input.template_id = template_group ? 71u : 0u;
            input.group_index = template_group ? 1u : kInvalidMaterialSelectionGroup;
            input.material_source_present = has_source;
            input.material_id = 17u;
            input.texture_id = 18u;
            input.runtime_row_id = 9u;
            input.runtime_row_present = true;
            input.material_authored_generation = 5u;
            input.recipe_hash = 0x1234u;
            input.effective_recipe_hash = 0x1234u;
            input.fallback_error_kind = fallback_kind;
            input.primitive_type = ::hgl::render::PrimitiveType::Triangles;
            input.use_meshlet_task_pipeline = false;
            input.complement_dither = complement_dither;
            input.program_purpose = ShaderProgramPurpose::ForwardColor;
            input.runtime_row_purpose = ShaderProgramPurpose::ForwardColor;
            input.materialization_epoch = 4u;
            input.ambient_provider_hash = 0xABCDu;
            input.ambient_provider_valid = true;
            return ProjectMaterialSelectionFacts(input);
        };

        MaterialProgramSelectionInputs selection_inputs{};
        selection_inputs.facts = make_facts(true, MaterialErrorKind::None,
                                            false, false);
        selection_inputs.shadow_pass = false;
        selection_inputs.forward_purpose = ShaderProgramPurpose::ForwardColor;
        MaterialProgramSelectionDecision selected =
            SelectMaterialProgramSelection(selection_inputs);
        if (!Check(selected.selectable
                && !selected.use_shadow_variant
                && selected.use_forward_variant
                && !selected.use_fallback_material
                && !selected.requires_fallback_material
                && selected.program_purpose
                    == ShaderProgramPurpose::ForwardColor
                && selected.runtime_row_purpose
                    == ShaderProgramPurpose::ForwardColor
                && selected.reason == MaterialSelectionReason::ForwardColor
                && selected.request.program_purpose
                    == ShaderProgramPurpose::ForwardColor
                && selected.request.pass_index == RenderPassSlot::Main
                && selected.request.recipe_hash == 0x1234u
                && selected.request.material_authored_generation == 5u
                && selected.request.ambient_provider_hash == 0xABCDu,
                   "default forward material must select the forward variant and request without changing keys"))
            return 77;

        selection_inputs.forward_purpose = ShaderProgramPurpose::DepthOnly;
        selected = SelectMaterialProgramSelection(selection_inputs);
        if (!Check(selected.selectable
                && selected.program_purpose == ShaderProgramPurpose::DepthOnly
                && selected.runtime_row_purpose
                    == ShaderProgramPurpose::DepthOnly
                && selected.use_forward_variant
                && selected.reason == MaterialSelectionReason::DepthPurpose,
                   "depth-only purpose must be preserved in selection and request"))
            return 78;

        selection_inputs.forward_purpose = ShaderProgramPurpose::ShadowDepth;
        selection_inputs.shadow_pass = true;
        selected = SelectMaterialProgramSelection(selection_inputs);
        if (!Check(selected.selectable
                && selected.program_purpose == ShaderProgramPurpose::ShadowDepth
                && selected.runtime_row_purpose
                    == ShaderProgramPurpose::ShadowDepth
                && selected.use_shadow_variant
                && !selected.use_forward_variant
                && selected.reason == MaterialSelectionReason::ShadowPass
                && selected.request.shadow_pass
                && selected.request.pass_index == RenderPassSlot::Shadow,
                   "shadow pass must select ShadowDepth while retaining forward row purpose"))
            return 79;

        selection_inputs.template_group = true;
        selection_inputs.shadow_pass = false;
        selection_inputs.forward_purpose = ShaderProgramPurpose::ForwardColor;
        selection_inputs.facts = make_facts(true, MaterialErrorKind::None,
                                            true, false);
        selected = SelectMaterialProgramSelection(selection_inputs);
        if (!Check(selected.selectable
                && selected.reason == MaterialSelectionReason::TemplateGroupForward
                && selected.request.subject
                    == MaterialSelectionSubject::TemplateGroup
                && selected.request.template_id == 71u
                && selected.request.group_index == 1u
                && selected.request.program_purpose
                    == ShaderProgramPurpose::ForwardColor,
                   "template group forward selection must preserve group identity and forward variant"))
            return 80;

        selection_inputs.template_group = false;
        selection_inputs.complement_dither = true;
        selected = SelectMaterialProgramSelection(selection_inputs);
        if (!Check(selected.selectable
                && selected.request.complement_dither
                && selected.reason == MaterialSelectionReason::ComplementDither,
                   "complement dither must stay observable in the selection reason and request"))
            return 81;

        selection_inputs = {};
        selection_inputs.facts = make_facts(false,
            MaterialErrorKind::MissingMaterialSource, false, false);
        selection_inputs.forward_purpose = ShaderProgramPurpose::ForwardColor;
        selected = SelectMaterialProgramSelection(selection_inputs);
        if (!Check(selected.selectable
                && selected.use_fallback_material
                && selected.requires_fallback_material
                && selected.fallback_error_kind
                    == MaterialErrorKind::MissingMaterialSource
                && selected.reason == MaterialSelectionReason::MissingMaterialSource
                && selected.request.fallback_error_kind
                    == MaterialErrorKind::MissingMaterialSource,
                   "missing material source must select the fallback material and never prune the primitive"))
            return 82;

        selection_inputs.facts = make_facts(true,
            MaterialErrorKind::MissingTextureResource, false, false);
        selected = SelectMaterialProgramSelection(selection_inputs);
        if (!Check(selected.selectable
                && selected.use_fallback_material
                && selected.fallback_error_kind
                    == MaterialErrorKind::MissingTextureResource
                && selected.reason
                    == MaterialSelectionReason::RequiredTextureTerminalFailure
                && selected.request.material_authored_generation == 5u
                && selected.request.recipe_hash == 0x1234u,
                   "texture failure must select fallback while keeping authored revision/request identity"))
            return 83;

        selection_inputs.facts.failure = MaterialSelectionFailure::RecipeBuildFailed;
        selected = SelectMaterialProgramSelection(selection_inputs);
        if (!Check(!selected.selectable
                && selected.reason == MaterialSelectionReason::RecipeRejected,
                   "explicit recipe build failure must not be reported as selectable"))
            return 84;

        selection_inputs.facts.failure =
            MaterialSelectionFailure::ProgramResolutionFailed;
        selected = SelectMaterialProgramSelection(selection_inputs);
        if (!Check(!selected.selectable
                && selected.reason == MaterialSelectionReason::ProgramRejected,
                   "explicit program resolution failure must not be reported as selectable"))
            return 85;
    }

    // ── 8. C2-03-sort：CPU 稳定排序与 PrimitiveType 传播 ─────────────
    {
        struct OrderItem
        {
            uint32_t key = 0u;
            uint32_t ordinal = 0u;
            bool template_carrier = false;
            ::hgl::render::PrimitiveType primitive_type =
                ::hgl::render::PrimitiveType::Triangles;
        };

        ValueArray<OrderItem> items;
        items.Add(OrderItem{2u, 0u, false,
                            ::hgl::render::PrimitiveType::Triangles});
        items.Add(OrderItem{1u, 1u, true,
                            ::hgl::render::PrimitiveType::Lines});
        items.Add(OrderItem{1u, 2u, false,
                            ::hgl::render::PrimitiveType::Triangles});
        items.Add(OrderItem{0u, 3u, true,
                            ::hgl::render::PrimitiveType::Triangles});
        items.Add(OrderItem{2u, 4u, false,
                            ::hgl::render::PrimitiveType::Lines});
        items.Add(OrderItem{1u, 5u, true,
                            ::hgl::render::PrimitiveType::Triangles});

        StableSortValueArray(items,
            [](const OrderItem &lhs, const OrderItem &rhs)
            {
                return lhs.key < rhs.key;
            });

        if (!Check(items.GetCount() == 6
                && items[0].ordinal == 3u && items[0].key == 0u
                && items[1].ordinal == 1u && items[1].key == 1u
                && items[2].ordinal == 2u && items[2].key == 1u
                && items[3].ordinal == 5u && items[3].key == 1u
                && items[4].ordinal == 0u && items[4].key == 2u
                && items[5].ordinal == 4u && items[5].key == 2u
                && items[0].template_carrier
                && items[1].template_carrier
                && items[1].primitive_type == ::hgl::render::PrimitiveType::Lines
                && !items[2].template_carrier
                && items[2].primitive_type
                    == ::hgl::render::PrimitiveType::Triangles
                && items[3].template_carrier
                && items[3].primitive_type
                    == ::hgl::render::PrimitiveType::Triangles
                && !items[4].template_carrier
                && items[4].primitive_type
                    == ::hgl::render::PrimitiveType::Triangles
                && !items[5].template_carrier
                && items[5].primitive_type == ::hgl::render::PrimitiveType::Lines,
                   "stable batch sort must preserve primary key order and equal-key relative order across mixed primitive/template entries"))
            return 90;

        ValueArray<OrderItem> empty;
        StableSortValueArray(empty,
            [](const OrderItem &lhs, const OrderItem &rhs)
            {
                return lhs.key < rhs.key;
            });
        ValueArray<OrderItem> single;
        single.Add(OrderItem{9u, 7u, true,
                             ::hgl::render::PrimitiveType::Lines});
        StableSortValueArray(single,
            [](const OrderItem &lhs, const OrderItem &rhs)
            {
                return lhs.key < rhs.key;
            });
        if (!Check(empty.GetCount() == 0
                && single.GetCount() == 1
                && single[0].ordinal == 7u
                && single[0].primitive_type
                    == ::hgl::render::PrimitiveType::Lines,
                   "stable sort must keep empty and single-entry batches intact"))
            return 91;

        ::hgl::mtl::MaterialVertexInputFacts vertex_input{};
        vertex_input.has_format = true;
        vertex_input.attribute_count = 1u;
        vertex_input.attributes[0].semantic =
            ::hgl::render::VertexSemantic::Position;
        vertex_input.attributes[0].format =
            ::hgl::mtl::MaterialVertexFormat::R32G32B32_SFLOAT;
        vertex_input.attributes[0].vec_size = 3u;
        vertex_input.attributes[0].stride = 12u;

        const uint64 triangles_forward =
            ::hgl::mtl::HashMaterialProgramBuildContext(
                ::hgl::render::PrimitiveType::Triangles,
                vertex_input, nullptr,
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor,
                "ambient_test", false);
        const uint64 lines_forward =
            ::hgl::mtl::HashMaterialProgramBuildContext(
                ::hgl::render::PrimitiveType::Lines,
                vertex_input, nullptr,
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor,
                "ambient_test", false);
        const uint64 triangles_forward_repeat =
            ::hgl::mtl::HashMaterialProgramBuildContext(
                ::hgl::render::PrimitiveType::Triangles,
                vertex_input, nullptr,
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor,
                "ambient_test", false);
        const uint64 triangles_meshlet =
            ::hgl::mtl::HashMaterialProgramBuildContext(
                ::hgl::render::PrimitiveType::Triangles,
                vertex_input, nullptr,
                ::hgl::mtl::ShaderProgramPurpose::ForwardColor,
                "ambient_test", true);
        if (!Check(triangles_forward == triangles_forward_repeat
                && triangles_forward != lines_forward
                && triangles_forward != triangles_meshlet,
                   "PrimitiveType and meshlet mode must remain part of program build-context identity without changing equal-input keys"))
            return 92;
    }

    // ── 9. C2-03：批次范围、分组键、计划分组与容量规划 ───────────────
    {
        using namespace hgl::ecs::pass_prepare;

        if (!Check(CanBeginBatchRange(1023u, 1024u)
                && !CanBeginBatchRange(1024u, 1024u),
                   "batch range start must stop at the configured batch capacity"))
            return 100;

        const uint32_t capacities[3] = {1u, 3u, 5u};
        const BatchRangePlan aligned = PlanBatchRange(
            2u, 3u, capacities, 3, 8u, 0u, 24u, 1024u, 4u);
        if (!Check(aligned.accepted
                && aligned.reject_reason == BatchRangeRejectReason::None
                && aligned.bucket_first == 2u
                && aligned.bucket_count == 3u
                && aligned.inst_base == 8u
                && aligned.inst_rows == 16u
                && aligned.next_batch_index == 5u,
                   "batch range planner must preserve bucket range and sum 4-row-aligned slice capacities"))
            return 101;

        const uint32_t two_buckets[2] = {2u, 2u};
        const BatchRangePlan exact_batch =
            PlanBatchRange(1022u, 2u, two_buckets, 2, 0u, 0u, 64u, 1024u, 4u);
        const BatchRangePlan over_batch =
            PlanBatchRange(1023u, 2u, two_buckets, 2, 0u, 0u, 64u, 1024u, 4u);
        const BatchRangePlan start_full =
            PlanBatchRange(1024u, 0u, nullptr, 0, 0u, 0u, 64u, 1024u, 4u);
        if (!Check(exact_batch.accepted
                && exact_batch.next_batch_index == 1024u
                && !over_batch.accepted
                && over_batch.reject_reason
                    == BatchRangeRejectReason::BucketCapacityExceeded
                && !over_batch.accepted
                && !start_full.accepted
                && start_full.reject_reason
                    == BatchRangeRejectReason::BatchCapacityExceeded,
                   "batch capacity boundaries must accept exact fill and reject overflow without truncation"))
            return 102;

        const uint32_t bad_single[1] = {UINT32_MAX - 2u};
        const BatchRangePlan overflow_single = PlanBatchRange(
            0u, 1u, bad_single, 1, 0u, 0u, 64u, 1024u, 4u);
        const uint32_t bad_sum[2] = {0x80000000u, 0x80000000u};
        const BatchRangePlan overflow_sum = PlanBatchRange(
            0u, 2u, bad_sum, 2, 0u, 0u, 4096u, 1024u, 4u);
        if (!Check(!overflow_single.accepted
                && overflow_single.reject_reason
                    == BatchRangeRejectReason::SliceCapacityOverflow
                && !overflow_sum.accepted
                && overflow_sum.reject_reason
                    == BatchRangeRejectReason::SliceCapacityOverflow,
                   "slice alignment and cumulative slice rows must reject overflow"))
            return 103;

        const uint32_t one_bucket[1] = {1u};
        const BatchRangePlan arena_full = PlanBatchRange(
            4u, 1u, one_bucket, 1, 24u, 0u, 24u, 1024u, 4u);
        const BatchRangePlan arena_ok = PlanBatchRange(
            4u, 1u, one_bucket, 1, 20u, 0u, 24u, 1024u, 4u);
        const BatchRangePlan bad_lookup = PlanBatchRange(
            4u, 2u, one_bucket, 1, 0u, 0u, 24u, 1024u, 4u);
        if (!Check(!arena_full.accepted
                && arena_full.reject_reason
                    == BatchRangeRejectReason::ArenaCapacityExceeded
                && arena_full.next_batch_index == 4u
                && arena_full.inst_rows == 0u
                && arena_ok.accepted
                && arena_ok.inst_rows == 4u
                && arena_ok.next_batch_index == 5u
                && !bad_lookup.accepted
                && bad_lookup.reject_reason
                    == BatchRangeRejectReason::BucketCapacityExceeded,
                   "arena capacity rejection must not consume rows/batches and malformed bucket input must fail closed"))
            return 104;

        const BatchTemplateGroupKey k_a{10u, 1u, 100u};
        const BatchTemplateGroupKey k_a_same{10u, 1u, 100u};
        const BatchTemplateGroupKey k_group{10u, 2u, 100u};
        const BatchTemplateGroupKey k_offset{10u, 1u, 200u};
        const BatchTemplateGroupKey k_template{11u, 1u, 100u};
        const BatchTemplateGroupKey k_lines{
            10u, 1u, 100u, ::hgl::render::PrimitiveType::Lines};
        if (!Check(k_a == k_a_same
                && !(k_a == k_group)
                && !(k_a == k_offset)
                && !(k_a == k_template)
                && !(k_a == k_lines)
                && MakeTemplateGroupRouteKey(10u, false, 1u)
                    == MakeTemplateGroupRouteKey(10u, false, 2u)
                && MakeTemplateGroupRouteKey(10u, true, 1u)
                    != MakeTemplateGroupRouteKey(10u, true, 2u)
                && MakeTemplateGroupRouteKey(10u, true, 1u)
                    != MakeTemplateGroupRouteKey(10u, false, 1u)
                && MakeTemplateGroupRouteKey(10u, true, 1u)
                    != MakeTemplateGroupRouteKey(11u, true, 1u),
                   "template group key and route key must separate template/group/offset/pass material ownership"))
            return 105;

        struct GroupEntry
        {
            BatchTemplateGroupKey key{};
            uint32_t ordinal = 0u;
        };
        ValueArray<GroupEntry> groups;
        groups.Add(GroupEntry{k_a, 0u});
        groups.Add(GroupEntry{k_group, 1u});
        groups.Add(GroupEntry{k_offset, 2u});
        auto get_group_key = [](const GroupEntry &entry)
        {
            return entry.key;
        };
        if (!Check(FindBatchGroupIndex(groups, k_a, get_group_key) == 0u
                && FindBatchGroupIndex(groups, k_group, get_group_key) == 1u
                && FindBatchGroupIndex(groups, k_offset, get_group_key) == 2u
                && FindBatchGroupIndex(groups, k_template, get_group_key)
                    == UINT32_MAX
                && FindBatchGroupIndex(groups, k_lines, get_group_key)
                    == UINT32_MAX,
                   "batch group lookup must merge only exact template/group/offset keys and preserve first-occurrence order"))
            return 106;

        struct PlanEntry
        {
            uint32_t key = 0u;
            bool template_carrier = false;
            uint32_t item_count = 0u;
        };
        ValueArray<PlanEntry> plans;
        auto get_plan_key = [](const PlanEntry &entry) { return entry.key; };
        auto equal_plan_key = [](const uint32_t lhs, const uint32_t rhs)
        {
            return lhs == rhs;
        };
        const PlanEntry normal_a{101u, false, 0u};
        const PlanEntry template_b{202u, true, 0u};
        const PlanEntry same_key_template{101u, true, 0u};
        const PlanEntry pass_other{303u, false, 0u};
        const uint32_t i0 = FindOrAppendBatchPlan(
            plans, normal_a, get_plan_key, equal_plan_key);
        const uint32_t i1 = FindOrAppendBatchPlan(
            plans, template_b, get_plan_key, equal_plan_key);
        const uint32_t i2 = FindOrAppendBatchPlan(
            plans, same_key_template, get_plan_key, equal_plan_key);
        const uint32_t i3 = FindOrAppendBatchPlan(
            plans, pass_other, get_plan_key, equal_plan_key);
        if (!Check(i0 == 0u && i1 == 1u && i2 == 0u && i3 == 2u
                && plans.GetCount() == 3
                && plans[0].key == 101u && !plans[0].template_carrier
                && plans[1].key == 202u && plans[1].template_carrier
                && plans[2].key == 303u,
                   "batch plan grouping must merge equal keys across mixed carriers and keep distinct material/pass keys separate"))
            return 107;
    }

    GLogInfo(u8"=== All PassCandidateExtraction fixture checks passed (ECS.Render-only) ===");
    return 0;
}

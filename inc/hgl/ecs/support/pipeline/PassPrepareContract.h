#pragma once

#include <hgl/ecs/core/RenderPassScopeState.h>
#include <hgl/ecs/support/pipeline/MaterialSelectionFacts.h>
#include <hgl/ecs/support/cull/ModelBatchOutputPlanner.h>
#include <hgl/ecs/support/cull/ModelGroupRoutingTables.h>
#include <hgl/ecs/support/pipeline/RenderPassSlot.h>
#include <hgl/ecs/support/pipeline/RenderStrategyTable.h>
#include <hgl/type/ValueArray.h>

#include <cstdint>

namespace hgl::ecs
{
    /**
     * PassPrepareContract —— 每 pass 收集准备结果的无设备契约（C2）。
     *
     * 本文件只定义值语义：输入事实、有序决策、批次预算和失效键。它复用
     * `RenderStrategyTable`、`ModelBatchOutputPlanner` 与 `ModelGroupRoutingTables`，
     * 不包含文档渲染、Vulkan、Scene.Vulkan 或设备类型。
     *
     * 现有 `RenderCollectSystem::Update` 链固定的边界如下（后续 C2 拆分按此对照）：
     *
     * 输入：
     *   · pass 上下文：`RenderPassSlot` / `RenderPassRoute`、生效相机、mobility 过滤；
     *   · 失效代数：主帧拓扑修订、材质授权代、物化代际、RT 附件绑定修订、ambient
     *     provider 身份；
     *   · 实体事实：组件集合位掩码 + `StrategyFacts`、transform 有效性、mobility 匹配、
     *     模板准备/模板可用状态、几何/材质待就绪标记、材质/纹理行号。收集判定只由
     *     `EvaluateRenderNeed` 给出；无材质来源不是剔除条件，而是
     *     `RenderNeed::FallbackMaterial`。
     *
     * 输出：
     *   · 按原遍历顺序记录每个候选的 `PassPrepareItem`（决定、需求位、跳过原因、
     *     材质/纹理行号）；结果按值持有，可带出 pass；
     *   · 每 pass 独立的 `ModelBatchOutputUsage` 与 `ModelBatchResultState`；
     *   · 收集计数与批次段范围（经 `PlanModelBatchOutput` 规划）以及来自
     *     `ModelGroupRoutingTables` 的 pass 分区路由。
     *
     * 副作用（不属于准备结果，仍由原执行/适配层承担且时点不变）：
     *   · `Update` 开头先驱动模板、纹理配置与 SSBO 行池的退役泵，再检查活动相机；
     *     无相机时只做这些泵后早退，不生成结果；
     *   · 观察相机/交换链捕获、记录缓存资格、重置本 pass 回退配方计数；
     *   · ambient provider 改变、RT 绑定修订改变或出现材质工作时推进物化代际；
     *   · 完整路径准备模板/材质行、解析程序与管线、发布 4-ID 与可见性等权威事实、
     *     写入帧缓存/追踪/计数与主帧稳态；快路径重放事实，失败时回滚本次项表水位；
     *   · 运行时行/槽、纹理配置、程序/管线、GPU 资源及跟踪用途均由后端就地管理。
     *
     * 借用期：
     *   · 实体、Geometry 资产、材质配方、程序/管线、RenderPass 等对象的借用仅在单次
     *     pass 准备/执行作用域内有效；结果不保存裸指针、引用、设备地址或命令缓冲；
     *   · `PrimitiveAsset` 等借用视图必须在 pass 内归还，结果出 pass 只能保留
     *     index/generation、行号和值事实。
     */
    namespace pass_prepare
    {
        static_assert(ModelGroupRoutingTables::kPasses == RenderPassSlot::Count,
                      "pass prepare routing and RenderPassSlot must share the same pass count");

        enum class PassPrepareDecision : uint8_t
        {
            Skip = 0,
            Collect = 1,
        };

        /// 与当前收集循环的跳过归因口径一致（不新增语义判定）。
        enum class PassPrepareSkipReason : uint8_t
        {
            None = 0,
            NotRenderable,
            Invisible,
            NoOwner,
            StrategyFiltered,
            NoTransform,
            MobilityFiltered,
            TemplatePreparationFailed,
            NoModelTemplate,
        };

        enum class PassPrepareInvalidation : uint32_t
        {
            None = 0u,
            InvalidStamp = 1u << 0,
            PassSlot = 1u << 1,
            PassRoute = 1u << 2,
            Camera = 1u << 3,
            MobilityFilter = 1u << 4,
            Topology = 1u << 5,
            MaterialAuthored = 1u << 6,
            MaterializationEpoch = 1u << 7,
            RenderTargetBinding = 1u << 8,
            AmbientProvider = 1u << 9,
            NoCamera = 1u << 10,
            CacheRejected = 1u << 11,
        };

        inline constexpr bool HasPassPrepareInvalidation(
            const PassPrepareInvalidation mask,
            const PassPrepareInvalidation bit) noexcept
        {
            return (static_cast<uint32_t>(mask) & static_cast<uint32_t>(bit)) != 0u;
        }

        struct PassPrepareStamp
        {
            uint32_t pass_slot = RenderPassSlot::Main;
            RenderPassRoute pass_route = RenderPassRoute::Color;
            int32_t mobility_filter = -1;
            uint64_t camera_identity = 0u;
            uint64_t topology_revision = 0u;
            uint64_t material_auth_generation = 0u;
            uint64_t materialization_epoch = 0u;
            uint64_t render_target_binding_revision = 0u;
            uint64_t ambient_provider_hash = 0u;
            bool ambient_provider_valid = false;
            bool valid = false;
        };

        struct PassPrepareInputs
        {
            PassPrepareStamp stamp{};
            bool has_camera = false;
        };

        struct PassPrepareEntityInput
        {
            uint32_t entity_index = 0u;
            uint32_t entity_generation = 0u;
            uint32_t component_mask = 0u;
            StrategyFacts facts{};
            bool template_carrier = false;
            bool transform_valid = true;
            bool mobility_matches = true;
            bool template_preparation_failed = false;
            bool model_template_available = true;
            bool pending_geometry_resource = false;
            bool pending_material_resource = false;
            uint32_t material_id = 0u;
            uint32_t texture_id = 0u;
            MaterialSelectionFacts material_selection{};
        };

        struct PassPrepareItem
        {
            uint32_t entity_index = 0u;
            uint32_t entity_generation = 0u;
            uint32_t needs = 0u;
            StrategyFacts facts{};
            PassPrepareDecision decision = PassPrepareDecision::Skip;
            PassPrepareSkipReason skip_reason = PassPrepareSkipReason::None;
            uint32_t material_id = 0u;
            uint32_t texture_id = 0u;
            bool template_carrier = false;
            bool pending_geometry_resource = false;
            bool pending_material_resource = false;
            MaterialSelectionFacts material_selection{};
        };

        struct PassPrepareResult
        {
            PassPrepareStamp stamp{};
            PassPrepareInvalidation invalidation = PassPrepareInvalidation::None;
            bool valid = false;
            bool cache_hit = false;
            ModelBatchOutputUsage batch_usage{};
            ModelBatchResultState batch_result{};
            ValueArray<PassPrepareItem> decisions;
            uint32_t collected_count = 0u;
            uint32_t fallback_material_count = 0u;

            void Clear()
            {
                stamp = {};
                invalidation = PassPrepareInvalidation::None;
                valid = false;
                cache_hit = false;
                batch_usage = {};
                batch_result.Invalidate();
                decisions.Clear();
                collected_count = 0u;
                fallback_material_count = 0u;
            }

            void Invalidate(const PassPrepareInvalidation reason)
            {
                Clear();
                invalidation = reason == PassPrepareInvalidation::None
                    ? PassPrepareInvalidation::InvalidStamp : reason;
            }

            void Publish(const PassPrepareStamp &new_stamp, const bool from_cache)
            {
                Clear();
                stamp = new_stamp;
                valid = new_stamp.valid;
                cache_hit = valid && from_cache;
            }
        };

        inline PassPrepareInvalidation ComparePassPrepareStamps(
            const PassPrepareStamp &current,
            const PassPrepareStamp &prepared) noexcept
        {
            if (!current.valid || !prepared.valid)
                return PassPrepareInvalidation::InvalidStamp;

            uint32_t changed = 0u;
            if (current.pass_slot != prepared.pass_slot)
                changed |= static_cast<uint32_t>(PassPrepareInvalidation::PassSlot);
            if (current.pass_route != prepared.pass_route)
                changed |= static_cast<uint32_t>(PassPrepareInvalidation::PassRoute);
            if (current.mobility_filter != prepared.mobility_filter)
                changed |= static_cast<uint32_t>(PassPrepareInvalidation::MobilityFilter);
            if (current.camera_identity != prepared.camera_identity)
                changed |= static_cast<uint32_t>(PassPrepareInvalidation::Camera);
            if (current.topology_revision != prepared.topology_revision)
                changed |= static_cast<uint32_t>(PassPrepareInvalidation::Topology);
            if (current.material_auth_generation != prepared.material_auth_generation)
                changed |= static_cast<uint32_t>(PassPrepareInvalidation::MaterialAuthored);
            if (current.materialization_epoch != prepared.materialization_epoch)
                changed |= static_cast<uint32_t>(PassPrepareInvalidation::MaterializationEpoch);
            if (current.render_target_binding_revision
                != prepared.render_target_binding_revision)
                changed |= static_cast<uint32_t>(PassPrepareInvalidation::RenderTargetBinding);
            if (current.ambient_provider_valid != prepared.ambient_provider_valid
                || current.ambient_provider_hash != prepared.ambient_provider_hash)
                changed |= static_cast<uint32_t>(PassPrepareInvalidation::AmbientProvider);

            return static_cast<PassPrepareInvalidation>(changed);
        }

        inline bool BeginPassPrepareResult(
            PassPrepareResult &result,
            const PassPrepareInputs &inputs)
        {
            result.Clear();
            if (!inputs.stamp.valid)
            {
                result.Invalidate(PassPrepareInvalidation::InvalidStamp);
                return false;
            }
            if (!inputs.has_camera)
            {
                result.Invalidate(PassPrepareInvalidation::NoCamera);
                return false;
            }
            result.stamp = inputs.stamp;
            result.valid = true;
            return true;
        }

        inline bool IsPassPrepareResultReusable(
            const PassPrepareResult &result,
            const PassPrepareStamp &current,
            PassPrepareInvalidation *out_reason = nullptr) noexcept
        {
            if (!result.valid)
            {
                if (out_reason)
                    *out_reason = result.invalidation == PassPrepareInvalidation::None
                        ? PassPrepareInvalidation::InvalidStamp : result.invalidation;
                return false;
            }

            const PassPrepareInvalidation changed =
                ComparePassPrepareStamps(current, result.stamp);
            if (out_reason)
                *out_reason = changed;
            return changed == PassPrepareInvalidation::None;
        }

        inline uint32_t EvaluatePassPrepareNeeds(
            const PassPrepareEntityInput &input) noexcept
        {
            return EvaluateRenderNeed(
                ConvertEcsComponentMaskToPlanningMask(input.component_mask),
                input.facts.ToMask());
        }

        inline PassPrepareDecision EvaluatePassPrepareDecision(
            const PassPrepareEntityInput &input,
            uint32_t &out_needs,
            PassPrepareSkipReason &out_skip_reason) noexcept
        {
            out_needs = EvaluatePassPrepareNeeds(input);
            out_skip_reason = PassPrepareSkipReason::None;

            if (!HasRenderNeed(out_needs, RenderNeed::CollectForCurrentPass))
            {
                if (!input.facts.renderable)
                    out_skip_reason = PassPrepareSkipReason::NotRenderable;
                else if (!input.facts.entity_visible)
                    out_skip_reason = PassPrepareSkipReason::Invisible;
                else if (!input.facts.has_owner)
                    out_skip_reason = PassPrepareSkipReason::NoOwner;
                else
                    out_skip_reason = PassPrepareSkipReason::StrategyFiltered;
                return PassPrepareDecision::Skip;
            }

            if (!input.transform_valid)
            {
                out_skip_reason = PassPrepareSkipReason::NoTransform;
                return PassPrepareDecision::Skip;
            }
            if (!input.mobility_matches)
            {
                out_skip_reason = PassPrepareSkipReason::MobilityFiltered;
                return PassPrepareDecision::Skip;
            }
            if (input.template_preparation_failed)
            {
                out_skip_reason = PassPrepareSkipReason::TemplatePreparationFailed;
                return PassPrepareDecision::Skip;
            }
            if (!input.model_template_available)
            {
                out_skip_reason = PassPrepareSkipReason::NoModelTemplate;
                return PassPrepareDecision::Skip;
            }

            return PassPrepareDecision::Collect;
        }

        inline PassPrepareItem BuildPassPrepareItem(
            const PassPrepareEntityInput &input,
            const uint32_t needs,
            const PassPrepareDecision decision,
            const PassPrepareSkipReason skip_reason)
        {
            PassPrepareItem item{};
            item.entity_index = input.entity_index;
            item.entity_generation = input.entity_generation;
            item.needs = needs;
            item.facts = input.facts;
            item.decision = decision;
            item.skip_reason = skip_reason;
            item.material_id = input.material_id;
            item.texture_id = input.texture_id;
            item.template_carrier = input.template_carrier;
            item.pending_geometry_resource = input.pending_geometry_resource;
            item.pending_material_resource = input.pending_material_resource;
            item.material_selection = input.material_selection;
            return item;
        }

        inline void AppendPassPrepareDecision(
            PassPrepareResult &result,
            const PassPrepareItem &item)
        {
            result.decisions.Add(item);
            if (item.decision != PassPrepareDecision::Collect
                || item.skip_reason != PassPrepareSkipReason::None)
                return;

            ++result.collected_count;
            if (HasRenderNeed(item.needs, RenderNeed::FallbackMaterial))
                ++result.fallback_material_count;
        }
    }//namespace pass_prepare
}//namespace hgl::ecs

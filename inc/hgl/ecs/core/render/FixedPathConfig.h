#pragma once

#include <cstdint>

#include <hgl/ecs/core/render/ScenePipelineMode.h>
#include <hgl/type/ValueArray.h>

namespace hgl::ecs
{
    /**
     * 固定渲染路径配置（FixedPathConfig）
     *
     * 设计约束（见 doc/fixed-render-path-sync-mrt-plan.md §3.1 与
     * doc/resource-sync-mrt-edge-ledger.md）：
     * - **路径选择只有一个真源**：`ScenePipelineMode`。本结构只承载「该固定路径内部的
     *   可选步骤开关」，不再复制一个竞争的路径枚举。
     * - **配置是帧边界的**：setter 写入 pending 值；`BeginManagedRenderFrame` 校验并冻结成
     *   `FixedPathSnapshot`，本帧的录制/提交/证据只读快照。帧中改动对当前帧结构上无效。
     * - **校验以目标事实为准**：附件数量/深度是否存在来自真实 target（`FixedPathTargetFacts`），
     *   不得由配置声明反推，也不得因附件数量推断能力。
     * - **顺序合同与 GPU 执行同源**：`PlanFixedPathSteps` 是纯 CPU 函数，运行时与单元测试共用，
     *   避免「测试覆盖的顺序与实机走的顺序不是同一条代码」。
     */

    /// 单个固定路径可请求的颜色附件上限（与离屏目标 `VkFormat colors[8]` 一致）。
    constexpr uint32_t kFixedPathMaxColorAttachments = 8u;

    /// 可选步骤开关。默认值必须逐位等价于「未配置」时的现有默认路径行为。
    struct FixedPathOptions
    {
        /// 生产者 MRT 请求的颜色附件数量（TestMRT 路径使用；1 = 退化为单附件）。
        uint32_t color_attachment_count = 2u;

        /// 是否启用可选的 sample/transform 中间步骤。
        /// false 时消费者必须显式改用生产者输出（禁止隐式引用上一帧残留）。
        bool enable_optional_sample = true;

        /// 是否要求生产者带深度附件。
        bool require_depth_attachment = true;

        bool operator == (const FixedPathOptions &rhs) const
        {
            return color_attachment_count == rhs.color_attachment_count
                && enable_optional_sample == rhs.enable_optional_sample
                && require_depth_attachment == rhs.require_depth_attachment;
        }

        bool operator != (const FixedPathOptions &rhs) const { return !(*this == rhs); }
    };

    /// 目标事实：从当前渲染目标真实读出，供组合校验使用。
    struct FixedPathTargetFacts
    {
        bool     available   = false;   ///< 目标存在且附件表可用
        uint32_t color_count = 0u;      ///< 目标实际颜色附件数
        bool     has_depth   = false;   ///< 目标实际是否有深度附件
        bool     is_swapchain= false;   ///< 交换链目标不受本固定路径接管
    };

    /// 校验/规划结果（稳定枚举，供日志、测试断言与 SyncTrace 复用）。
    enum class FixedPathValidation : uint8_t
    {
        Ok = 0,
        SnapshotNotFrozen,          ///< 未走帧边界冻结点，禁止执行固定路径
        ModeHasNoFixedPath,         ///< 该模式没有对应的固定路径实现（含预留值）
        TargetUnavailable,          ///< 无法取得目标事实
        SwapchainTargetUnsupported, ///< 固定测试路径只接受离屏目标
        ColorCountExceedsCapacity,  ///< 请求附件数为 0 或超过上限
        ColorCountBelowRequest,     ///< 目标颜色附件数少于请求（生产者输出不足）
        DepthAttachmentMissing,     ///< 要求深度但目标无深度附件
        ProducerMissing,            ///< 固定序列缺少生产者步骤
        ConsumerMissing,            ///< 固定序列缺少消费者步骤
        StepOrderInvalid            ///< 步骤角色/顺序不合法（如消费者早于生产者）
    };

    inline const char *FixedPathValidationName(FixedPathValidation status)
    {
        switch(status)
        {
            case FixedPathValidation::Ok:                        return "ok";
            case FixedPathValidation::SnapshotNotFrozen:         return "snapshot_not_frozen";
            case FixedPathValidation::ModeHasNoFixedPath:        return "mode_has_no_fixed_path";
            case FixedPathValidation::TargetUnavailable:         return "target_unavailable";
            case FixedPathValidation::SwapchainTargetUnsupported:return "swapchain_target_unsupported";
            case FixedPathValidation::ColorCountExceedsCapacity: return "color_count_exceeds_capacity";
            case FixedPathValidation::ColorCountBelowRequest:    return "color_count_below_request";
            case FixedPathValidation::DepthAttachmentMissing:    return "depth_attachment_missing";
            case FixedPathValidation::ProducerMissing:           return "producer_missing";
            case FixedPathValidation::ConsumerMissing:           return "consumer_missing";
            case FixedPathValidation::StepOrderInvalid:          return "step_order_invalid";
        }
        return "unknown";
    }

    /// 本帧冻结使用的快照。只在 `BeginManagedRenderFrame` 写入，帧内只读。
    struct FixedPathSnapshot
    {
        ScenePipelineMode   mode    = ScenePipelineMode::StandardLitCSM;
        FixedPathOptions    options;
        FixedPathTargetFacts facts;   ///< 冻结时读到的目标事实（诊断/证据用，不参与帧内决策）
        uint64_t            frame_serial = 0u;
        uint32_t            frame_index  = 0u;   ///< 冻结时的帧槽索引（与 SyncTrace 帧号对齐）
        bool                frozen  = false;   ///< 本帧是否已有有效快照
        FixedPathValidation status  = FixedPathValidation::Ok;

        bool operator == (const FixedPathSnapshot &rhs) const
        {
            return mode == rhs.mode && options == rhs.options &&
                   frame_serial == rhs.frame_serial && frozen == rhs.frozen &&
                   status == rhs.status;
        }
    };

    /// 模式是否为「已实现的固定路径」（其余为 Custom 手动驱动或预留值）。
    inline bool IsFixedPathSceneMode(ScenePipelineMode mode)
    {
        return mode == ScenePipelineMode::StandardLitCSM ||
               mode == ScenePipelineMode::TestMRT;
    }

    /**
     * 组合校验：模式 × 可选步骤 × 目标事实 × 生产者可用性。
     *
     * 纯 CPU 函数（无设备依赖），因此单元测试可直接覆盖全部失败分支。
     * 返回 `Ok` 才允许冻结进快照；否则调用方必须拒绝本次冻结并保持上一帧语义。
     */
    inline FixedPathValidation ValidateFixedPathCombination(ScenePipelineMode mode,
                                                            const FixedPathOptions &options,
                                                            const FixedPathTargetFacts &facts,
                                                            bool producer_available)
    {
        if(mode != ScenePipelineMode::TestMRT)
        {
            // StandardLitCSM 沿用既有默认路径，无额外组合约束；
            // Custom 与预留模式没有固定路径可校验。
            return mode == ScenePipelineMode::StandardLitCSM
                       ? FixedPathValidation::Ok
                       : FixedPathValidation::ModeHasNoFixedPath;
        }

        if(!facts.available)
            return FixedPathValidation::TargetUnavailable;

        if(facts.is_swapchain)
            return FixedPathValidation::SwapchainTargetUnsupported;

        if(options.color_attachment_count == 0u ||
           options.color_attachment_count > kFixedPathMaxColorAttachments)
            return FixedPathValidation::ColorCountExceedsCapacity;

        if(facts.color_count < options.color_attachment_count)
            return FixedPathValidation::ColorCountBelowRequest;

        if(options.require_depth_attachment && !facts.has_depth)
            return FixedPathValidation::DepthAttachmentMissing;

        // 生产者缺失时，无论可选步骤开闭都必须拒绝：
        // 否则消费者会隐式引用上一帧残留附件（plan §3.1 禁止项）。
        if(!producer_available)
            return FixedPathValidation::ProducerMissing;

        return FixedPathValidation::Ok;
    }

    /// 固定序列中一步的角色。
    enum class FixedPathStepRole : uint8_t
    {
        Producer,          ///< 写 MRT 附件；必须恰好一个且最先执行
        OptionalTransform, ///< 受 `enable_optional_sample` 控制的中间步骤
        Consumer           ///< 读取上游附件的输出步骤
    };

    /// 固定序列步骤描述（不引用引擎私有类型，单元测试可直接构造）。
    struct FixedPathStepDesc
    {
        const char       *name = nullptr;
        FixedPathStepRole role = FixedPathStepRole::Producer;
    };

    /**
     * 依据冻结快照选出本帧实际执行的步骤下标（`executed` 顺序即执行顺序）。
     *
     * 规则：
     * 1. 快照必须已冻结且模式为 TestMRT，否则 `SnapshotNotFrozen` / `ModeHasNoFixedPath`。
     * 2. 恰好一个 Producer、至少一个 Consumer，且 Producer 先于首个 Consumer。
     * 3. OptionalTransform 必须夹在 Producer 与首个 Consumer 之间；
     *    `enable_optional_sample=false` 时跳过它，Consumer 仍直接消费 Producer 产物
     *    （即**重建** producer→consumer 边，而不是引用被跳过步骤的产物）。
     * 4. 每步必须有名字，供 SyncTrace / 日志 / 断言使用。
     */
    inline FixedPathValidation PlanFixedPathSteps(const FixedPathSnapshot &snapshot,
                                                  const FixedPathStepDesc *steps,
                                                  uint32_t step_count,
                                                  ValueArray<uint32_t> &executed)
    {
        executed.Clear();

        if(!snapshot.frozen)
            return FixedPathValidation::SnapshotNotFrozen;

        if(snapshot.mode != ScenePipelineMode::TestMRT)
            return FixedPathValidation::ModeHasNoFixedPath;

        if(!steps || step_count == 0u)
            return FixedPathValidation::ProducerMissing;

        int32_t producer = -1;
        int32_t first_consumer = -1;

        for(uint32_t i = 0u; i < step_count; ++i)
        {
            if(!steps[i].name)
                return FixedPathValidation::StepOrderInvalid;

            switch(steps[i].role)
            {
                case FixedPathStepRole::Producer:
                    if(producer >= 0)
                        return FixedPathValidation::StepOrderInvalid;   // 多生产者
                    producer = static_cast<int32_t>(i);
                    break;

                case FixedPathStepRole::Consumer:
                    if(first_consumer < 0)
                        first_consumer = static_cast<int32_t>(i);
                    break;

                case FixedPathStepRole::OptionalTransform:
                default:
                    break;
            }
        }

        if(producer < 0)
            return FixedPathValidation::ProducerMissing;

        if(first_consumer < 0)
            return FixedPathValidation::ConsumerMissing;

        if(producer > first_consumer)
            return FixedPathValidation::StepOrderInvalid;

        for(uint32_t i = 0u; i < step_count; ++i)
        {
            if(steps[i].role == FixedPathStepRole::OptionalTransform)
            {
                // 中间步骤若不在生产者与消费者之间，其产物无人消费。
                if(i > static_cast<uint32_t>(first_consumer))
                {
                    executed.Clear();   // 失败即空：调用方不得拿到半成品序列
                    return FixedPathValidation::StepOrderInvalid;
                }

                if(!snapshot.options.enable_optional_sample)
                    continue;   // 显式关闭：跳过，消费者直接接生产者输出
            }

            executed.Add(i);
        }

        return FixedPathValidation::Ok;
    }
}//namespace hgl::ecs

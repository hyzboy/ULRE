#include <hgl/ecs/core/render/FixedPathConfig.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    /**
     * 帧边界契约的可 CPU 覆盖部分（批次 B4）
     *
     * 运行时侧的「帧内改配置不生效」由 `WorldRenderRunner` 的冻结快照实现；
     * 本测试用同一份纯函数（`ValidateFixedPathCombination` / `PlanFixedPathSteps`）
     * 验证同一语义：规划只看快照，pending 值改动不会改变本帧选出的步骤集合。
     * 因此「单元测试覆盖的顺序」与「GPU 实际执行的顺序」是同一份代码。
     */
    FixedPathTargetFacts MakeFacts(const uint32_t color_count,const bool has_depth,
                                   const bool is_swapchain)
    {
        FixedPathTargetFacts facts;
        facts.available = true;
        facts.color_count = color_count;
        facts.has_depth = has_depth;
        facts.is_swapchain = is_swapchain;
        return facts;
    }

    FixedPathSnapshot MakeFrozenSnapshot(const ScenePipelineMode mode,
                                         const FixedPathOptions &options,
                                         const FixedPathValidation status = FixedPathValidation::Ok)
    {
        FixedPathSnapshot snapshot;
        snapshot.mode = mode;
        snapshot.options = options;
        snapshot.facts = MakeFacts(options.color_attachment_count,true,false);
        snapshot.frame_serial = 1u;
        snapshot.frozen = true;
        snapshot.status = status;
        return snapshot;
    }

    FixedPathStepDesc MakeStep(const char *name,const FixedPathStepRole role)
    {
        FixedPathStepDesc desc;
        desc.name = name;
        desc.role = role;
        return desc;
    }

    /// 冻结的三步标准序列：producer → transform → consumer。
    const FixedPathStepDesc kStandardSteps[] = {
        MakeStep("MRTProducer",FixedPathStepRole::Producer),
        MakeStep("MRTTransform",FixedPathStepRole::OptionalTransform),
        MakeStep("MRTConsumer",FixedPathStepRole::Consumer),
    };

    bool OrderEquals(const ValueArray<uint32_t> &order,const uint32_t *expected,
                     const uint32_t expected_count)
    {
        if(static_cast<uint32_t>(order.GetCount())!=expected_count)
            return false;

        for(uint32_t i=0u;i<expected_count;++i)
            if(order[i]!=expected[i])
                return false;

        return true;
    }
}

int main(int argc,char **argv)
{
    (void)argc;
    (void)argv;

    hgl::logger::InitLogger(OS_TEXT("TestFixedPathConfig"));

    GLogInfo(u8"=== Testing 固定路径配置合同（批次 B4）===");

    const FixedPathOptions defaults;

    // ─────────────────────────────────────────────────────────────
    // Test 1: 合法组合通过；非法组合给出**稳定且互不相同**的原因
    // ─────────────────────────────────────────────────────────────
    {
        const FixedPathTargetFacts ok_target = MakeFacts(2u,true,false);
        if(ValidateFixedPathCombination(ScenePipelineMode::TestMRT,defaults,ok_target,true)
            != FixedPathValidation::Ok)
        {
            GLogError(u8"Test 1 Failed: 2 附件 + 深度的离屏目标应判定为合法固定路径");
            return 10;
        }

        struct Case
        {
            const char *label;
            FixedPathOptions options;
            FixedPathTargetFacts facts;
            bool producer_available;
            FixedPathValidation expected;
        };

        FixedPathOptions too_many = defaults;
        too_many.color_attachment_count = kFixedPathMaxColorAttachments + 1u;

        FixedPathOptions zero_colors = defaults;
        zero_colors.color_attachment_count = 0u;

        FixedPathOptions need_depth = defaults;
        need_depth.require_depth_attachment = true;

        const Case cases[] = {
            { "swapchain",defaults,MakeFacts(2u,true,true),true,
              FixedPathValidation::SwapchainTargetUnsupported },
            { "target_unavailable",defaults,FixedPathTargetFacts(),true,
              FixedPathValidation::TargetUnavailable },
            { "below_request",defaults,MakeFacts(1u,true,false),true,
              FixedPathValidation::ColorCountBelowRequest },
            { "over_capacity",too_many,MakeFacts(kFixedPathMaxColorAttachments,true,false),true,
              FixedPathValidation::ColorCountExceedsCapacity },
            { "zero_colors",zero_colors,MakeFacts(2u,true,false),true,
              FixedPathValidation::ColorCountExceedsCapacity },
            { "depth_missing",need_depth,MakeFacts(2u,false,false),true,
              FixedPathValidation::DepthAttachmentMissing },
            { "producer_missing",defaults,ok_target,false,
              FixedPathValidation::ProducerMissing },
        };

        for(const Case &item:cases)
        {
            const FixedPathValidation status = ValidateFixedPathCombination(
                ScenePipelineMode::TestMRT,item.options,item.facts,item.producer_available);

            if(status!=item.expected)
            {
                GLogError(u8"Test 1 Failed: 用例 %s 期望 %s，实得 %s",
                          item.label,FixedPathValidationName(item.expected),
                          FixedPathValidationName(status));
                return 11;
            }
        }

        // 原因名必须稳定（写进日志/证据/断言，改名即破坏兼容）。
        if(AnsiString(FixedPathValidationName(FixedPathValidation::SwapchainTargetUnsupported))
            != "swapchain_target_unsupported")
        {
            GLogError(u8"Test 1 Failed: 校验原因名不再稳定");
            return 12;
        }
    }

    // ─────────────────────────────────────────────────────────────
    // Test 2: 非固定路径模式不被接管（Custom / 预留值），StandardLitCSM 保持既有语义
    // ─────────────────────────────────────────────────────────────
    {
        const FixedPathTargetFacts ok_target = MakeFacts(2u,true,false);

        const ScenePipelineMode rejected[] = {
            ScenePipelineMode::Custom,
            ScenePipelineMode::TopDownRTS,
            ScenePipelineMode::AerialLowAltitude,
            ScenePipelineMode::AerialHighAltitude,
            ScenePipelineMode::Space3D,
            ScenePipelineMode::SideScroll2D,
        };

        for(const ScenePipelineMode mode:rejected)
        {
            if(ValidateFixedPathCombination(mode,defaults,ok_target,true)
                != FixedPathValidation::ModeHasNoFixedPath)
            {
                GLogError(u8"Test 2 Failed: 模式 %d 不应有固定路径实现",
                          static_cast<int>(mode));
                return 20;
            }

            if(IsFixedPathSceneMode(mode))
            {
                GLogError(u8"Test 2 Failed: 模式 %d 被误判为已实现的固定路径",
                          static_cast<int>(mode));
                return 21;
            }
        }

        if(ValidateFixedPathCombination(ScenePipelineMode::StandardLitCSM,defaults,
                                        FixedPathTargetFacts(),false)
            != FixedPathValidation::Ok)
        {
            GLogError(u8"Test 2 Failed: StandardLitCSM 不应被新的组合校验拦下");
            return 22;
        }

        if(!IsFixedPathSceneMode(ScenePipelineMode::TestMRT)
            || !IsFixedPathSceneMode(ScenePipelineMode::StandardLitCSM))
        {
            GLogError(u8"Test 2 Failed: TestMRT / StandardLitCSM 应登记为已实现固定路径");
            return 23;
        }
    }

    // ─────────────────────────────────────────────────────────────
    // Test 3: 未冻结的快照一律拒绝执行（没有帧边界 = 零 GPU 命令）
    // ─────────────────────────────────────────────────────────────
    {
        FixedPathSnapshot unfrozen;
        unfrozen.mode = ScenePipelineMode::TestMRT;
        unfrozen.options = defaults;
        unfrozen.frozen = false;

        ValueArray<uint32_t> order;
        const FixedPathValidation status = PlanFixedPathSteps(
            unfrozen,kStandardSteps,static_cast<uint32_t>(sizeof(kStandardSteps)/sizeof(kStandardSteps[0])),order);

        if(status!=FixedPathValidation::SnapshotNotFrozen||order.GetCount()!=0)
        {
            GLogError(u8"Test 3 Failed: 未冻结快照应返回 snapshot_not_frozen 且步骤为空（status=%s n=%d）",
                      FixedPathValidationName(status),order.GetCount());
            return 30;
        }

        const FixedPathSnapshot other_mode = MakeFrozenSnapshot(ScenePipelineMode::StandardLitCSM,defaults);
        if(PlanFixedPathSteps(other_mode,kStandardSteps,3u,order)
            != FixedPathValidation::ModeHasNoFixedPath||order.GetCount()!=0)
        {
            GLogError(u8"Test 3 Failed: 非 TestMRT 快照不应规划出固定序列");
            return 31;
        }
    }

    // ─────────────────────────────────────────────────────────────
    // Test 4: 开关 true ⇒ 三步全开，且顺序为 producer → transform → consumer
    // ─────────────────────────────────────────────────────────────
    {
        const uint32_t expected[] = { 0u,1u,2u };
        ValueArray<uint32_t> order;

        if(PlanFixedPathSteps(MakeFrozenSnapshot(ScenePipelineMode::TestMRT,defaults),
                              kStandardSteps,3u,order)!=FixedPathValidation::Ok
            || !OrderEquals(order,expected,3u))
        {
            GLogError(u8"Test 4 Failed: 启用可选步骤时应得到 0,1,2（得到 n=%d）",order.GetCount());
            return 40;
        }
    }

    // ─────────────────────────────────────────────────────────────
    // Test 5: 开关 false ⇒ 跳过中间步骤，消费者**重建**对生产者输出的依赖（不是留下悬空边）
    // ─────────────────────────────────────────────────────────────
    {
        FixedPathOptions off = defaults;
        off.enable_optional_sample = false;

        const uint32_t expected[] = { 0u,2u };
        ValueArray<uint32_t> order;

        const FixedPathValidation status = PlanFixedPathSteps(
            MakeFrozenSnapshot(ScenePipelineMode::TestMRT,off),kStandardSteps,3u,order);

        if(status!=FixedPathValidation::Ok||!OrderEquals(order,expected,2u))
        {
            GLogError(u8"Test 5 Failed: 关闭可选步骤应得到 0,2（status=%s n=%d）",
                      FixedPathValidationName(status),order.GetCount());
            return 50;
        }

        // 帧内改 pending 不影响本帧：快照没变 ⇒ 计划不变（帧边界合同）。
        FixedPathOptions pending_change = off;
        pending_change.enable_optional_sample = true;
        const FixedPathSnapshot frozen = MakeFrozenSnapshot(ScenePipelineMode::TestMRT,off);

        ValueArray<uint32_t> again;
        if(PlanFixedPathSteps(frozen,kStandardSteps,3u,again)!=FixedPathValidation::Ok
            || !OrderEquals(again,expected,2u))
        {
            GLogError(u8"Test 5 Failed: 快照冻结后 pending 改动本帧生效了（n=%d）",again.GetCount());
            return 51;
        }

        // 下一帧换快照（true）才恢复三步。
        const uint32_t full[] = { 0u,1u,2u };
        ValueArray<uint32_t> next_frame;
        if(PlanFixedPathSteps(MakeFrozenSnapshot(ScenePipelineMode::TestMRT,pending_change),
                              kStandardSteps,3u,next_frame)!=FixedPathValidation::Ok
            || !OrderEquals(next_frame,full,3u))
        {
            GLogError(u8"Test 5 Failed: 下一帧快照未恢复完整三步序列（n=%d）",next_frame.GetCount());
            return 52;
        }
    }

    // ─────────────────────────────────────────────────────────────
    // Test 6: 非法顺序/缺失角色被拒（生产者优先、至少一个消费者）
    // ─────────────────────────────────────────────────────────────
    {
        struct Case
        {
            const char *label;
            FixedPathStepDesc steps[4];
            uint32_t count;
            FixedPathValidation expected;
        };

        const Case cases[] = {
            { "consumer_before_producer", {
                MakeStep("C",FixedPathStepRole::Consumer),
                MakeStep("P",FixedPathStepRole::Producer),
                MakeStep(nullptr,FixedPathStepRole::Producer),
                MakeStep(nullptr,FixedPathStepRole::Producer) }, 2u,
              FixedPathValidation::StepOrderInvalid },
            { "no_producer", {
                MakeStep("C1",FixedPathStepRole::Consumer),
                MakeStep("T",FixedPathStepRole::OptionalTransform),
                MakeStep(nullptr,FixedPathStepRole::Producer),
                MakeStep(nullptr,FixedPathStepRole::Producer) }, 2u,
              FixedPathValidation::ProducerMissing },
            { "no_consumer", {
                MakeStep("P",FixedPathStepRole::Producer),
                MakeStep("T",FixedPathStepRole::OptionalTransform),
                MakeStep(nullptr,FixedPathStepRole::Producer),
                MakeStep(nullptr,FixedPathStepRole::Producer) }, 2u,
              FixedPathValidation::ConsumerMissing },
            { "two_producers", {
                MakeStep("P1",FixedPathStepRole::Producer),
                MakeStep("P2",FixedPathStepRole::Producer),
                MakeStep("C",FixedPathStepRole::Consumer),
                MakeStep(nullptr,FixedPathStepRole::Producer) }, 3u,
              FixedPathValidation::StepOrderInvalid },
            { "unnamed_step", {
                MakeStep("P",FixedPathStepRole::Producer),
                MakeStep(nullptr,FixedPathStepRole::Consumer),
                MakeStep(nullptr,FixedPathStepRole::Producer),
                MakeStep(nullptr,FixedPathStepRole::Producer) }, 2u,
              FixedPathValidation::StepOrderInvalid },
            { "transform_after_consumer", {
                MakeStep("P",FixedPathStepRole::Producer),
                MakeStep("C",FixedPathStepRole::Consumer),
                MakeStep("T",FixedPathStepRole::OptionalTransform),
                MakeStep(nullptr,FixedPathStepRole::Producer) }, 3u,
              FixedPathValidation::StepOrderInvalid },
        };

        const FixedPathSnapshot snapshot = MakeFrozenSnapshot(ScenePipelineMode::TestMRT,defaults);

        for(const Case &item:cases)
        {
            ValueArray<uint32_t> order;
            const FixedPathValidation status = PlanFixedPathSteps(
                snapshot,item.steps,item.count,order);

            if(status!=item.expected||order.GetCount()!=0)
            {
                GLogError(u8"Test 6 Failed: 用例 %s 期望 %s，实得 %s（n=%d）",
                          item.label,FixedPathValidationName(item.expected),
                          FixedPathValidationName(status),order.GetCount());
                return 60;
            }
        }
    }

    // ─────────────────────────────────────────────────────────────
    // Test 7: 调用方无法靠注册顺序绕过合同 —— 消费者先注册即被拒（不是被悄悄重排）
    //
    // 引擎拥有顺序：非法注册只能失败并留下零 GPU 命令，绝不能「顺手重排」而改变
    // 调用方步骤的实际语义（重排会改变产物归属，正是本批次要杜绝的隐式依赖）。
    // ─────────────────────────────────────────────────────────────
    {
        const FixedPathStepDesc reversed[] = {
            MakeStep("MRTConsumer",FixedPathStepRole::Consumer),
            MakeStep("MRTTransform",FixedPathStepRole::OptionalTransform),
            MakeStep("MRTProducer",FixedPathStepRole::Producer),
        };
        const uint32_t expected[] = { 0u,1u,2u };

        ValueArray<uint32_t> order;
        const FixedPathValidation status = PlanFixedPathSteps(
            MakeFrozenSnapshot(ScenePipelineMode::TestMRT,defaults),reversed,3u,order);

        if(status!=FixedPathValidation::StepOrderInvalid||order.GetCount()!=0)
        {
            GLogError(u8"Test 7 Failed: 反序注册应被拒（status=%s n=%d）",
                      FixedPathValidationName(status),order.GetCount());
            return 70;
        }

        // 合法注册（producer 先）必须原样保持注册顺序，不做任何隐式重排。
        if(PlanFixedPathSteps(MakeFrozenSnapshot(ScenePipelineMode::TestMRT,defaults),
                              kStandardSteps,3u,order)!=FixedPathValidation::Ok
            || !OrderEquals(order,expected,3u))
        {
            GLogError(u8"Test 7 Failed: 合法注册序列被改写了（n=%d）",order.GetCount());
            return 71;
        }

        if(order[0]==order[2]||order[1]==order[2])
        {
            GLogError(u8"Test 7 Failed: 规划结果出现重复步骤下标");
            return 72;
        }
    }

    // ─────────────────────────────────────────────────────────────
    // Test 8: 每个校验原因都有唯一、稳定的名字（日志/证据/断言依赖它）
    // ─────────────────────────────────────────────────────────────
    {
        const FixedPathValidation all[] = {
            FixedPathValidation::Ok,
            FixedPathValidation::SnapshotNotFrozen,
            FixedPathValidation::ModeHasNoFixedPath,
            FixedPathValidation::TargetUnavailable,
            FixedPathValidation::SwapchainTargetUnsupported,
            FixedPathValidation::ColorCountExceedsCapacity,
            FixedPathValidation::ColorCountBelowRequest,
            FixedPathValidation::DepthAttachmentMissing,
            FixedPathValidation::ProducerMissing,
            FixedPathValidation::ConsumerMissing,
            FixedPathValidation::StepOrderInvalid,
        };

        const uint32_t count = static_cast<uint32_t>(sizeof(all)/sizeof(all[0]));

        for(uint32_t i=0u;i<count;++i)
        {
            const char *name = FixedPathValidationName(all[i]);
            if(!name||AnsiString(name).IsEmpty())
            {
                GLogError(u8"Test 8 Failed: 校验原因 %d 没有名字",static_cast<int>(all[i]));
                return 80;
            }

            for(uint32_t j=i+1u;j<count;++j)
            {
                if(AnsiString(name)==AnsiString(FixedPathValidationName(all[j])))
                {
                    GLogError(u8"Test 8 Failed: 原因 %d/%d 同名（%s）",
                              static_cast<int>(all[i]),static_cast<int>(all[j]),name);
                    return 81;
                }
            }
        }

        if(AnsiString(FixedPathValidationName(static_cast<FixedPathValidation>(200)))
            != "unknown")
        {
            GLogError(u8"Test 8 Failed: 越界原因值未落到 unknown");
            return 82;
        }
    }

    GLogInfo(u8"=== TestFixedPathConfig 全部通过 ===");
    return 0;
}

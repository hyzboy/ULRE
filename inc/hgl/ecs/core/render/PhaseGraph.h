#pragma once
#include <hgl/ecs/render/SystemPhases.h>

#include <hgl/ecs/core/system/System.h>
#include <hgl/ecs/core/system/SystemGroup.h>
#include <hgl/util/hash/FNV1a.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <functional>
#include <set>
#include <string>

namespace hgl
{
    namespace ecs
    {
        class ECSCoreContext;

        struct PhaseSlice
        {
            /// Starting ExecutionPhase for this slice
            ExecutionPhase startPhase = static_cast<ExecutionPhase>(0);

            /// Ending ExecutionPhase for this slice (inclusive)
            ExecutionPhase endPhase = static_cast<ExecutionPhase>(0);

            PhaseSlice() = default;
            PhaseSlice(ExecutionPhase start, ExecutionPhase end)
                : startPhase(start),
                  endPhase(end) {}
        };

        /**
         * PhaseGraph defines an ordered sequence of ExecutionPhase slices.
         * 每个 PhaseSlice 覆盖一段 ExecutionPhase 区间。
         *
         * PhaseSlice 不是 Vulkan/动态渲染的物理 Pass：目标切换、附件和资源依赖
         * 由 ECSContext::RenderTo / RenderPassOptions / FramePassScheduler 管理。
         */
        struct PhaseGraph
        {
            /// Ordered sequence of execution phase slices
            ValueArray<PhaseSlice> slices;

            PhaseGraph() = default;
            ~PhaseGraph() = default;

            /// Add a phase slice to the graph
            void Add(const PhaseSlice& slice)
            {
                slices.Add(slice);
            }
        };

        /**
         * Ensure system groups are registered for the currently registered systems in context.
         * Idempotent: registers only groups that are missing (no Clear, no full rescan).
         * Group records feed pass construction in CreateAdaptivePhaseGraph;
         * the installer path (DefaultSystems) registers
         * systems/pipelines, this fills in the group metadata once.
         */
        void EnsureSystemGroupsRegistered(ECSCoreContext* context);

        /**
         * Scene statistics for adaptive graph generation
         */
        struct SceneStats
        {
            std::set<std::string> active_render_groups;

            bool HasGroup(const std::string& group_name) const
            {
                return active_render_groups.find(group_name) != active_render_groups.end();
            }

            // Returns a hash for caching decisions using HGL FNV1a
            uint64_t GetHash() const
            {
                hgl::hash::FNV1aHasher64 h;
                for (const auto& group_name : active_render_groups)
                {
                    h.AppendBytes(group_name.data(), group_name.size());
                }
                return h;
            }
        };

        /**
         * Gather scene component statistics. Call this to understand what's in the world.
         */
        SceneStats GatherSceneStats(ECSCoreContext* context);

        /**
         * Create PhaseGraph adapted to scene content using pre-gathered stats.
         * Callers that already hold a SceneStats (e.g. the per-frame adaptive path)
         * pass it here to avoid a second full entity scan.
         */
        PhaseGraph CreateAdaptivePhaseGraph(ECSCoreContext* context, const SceneStats& stats);

    } // namespace ecs
} // namespace hgl

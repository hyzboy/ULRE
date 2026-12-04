#pragma once

/**
 * ResourceUnloadAdmission —— 依赖登记、解除与卸载准入的串行化边界
 * （rh2-dependency-admission）。
 *
 * 卸载准入不能只在「请求那一刻」看一次依赖：准备与提交之间可能又插入了新的
 * 依赖者，那会让一次已经受理的卸载把仍被需要的资源拿走。因此本类型提供
 * 两段式准入：
 *
 *   Prepare  记录此刻的依赖者数量，不改变任何状态；
 *   Commit   重新校验该计数；发生变化 ⇒ `Revalidated`（拒绝），资源身份与
 *            拥有关系保持不变。
 *
 * 另外两条边界：
 *   · `TryClose` 在仍有依赖边时拒绝 —— 不允许用「整体清图」绕过逐个资源的
 *     卸载准入；
 *   · `BuildUnloadOrder` 给出「依赖者先、被依赖者后」的明确关闭顺序。
 */

#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/type/ValueArray.h>
#include <hgl/CoreType.h>

namespace hgl
{
    /// 卸载准入结论。
    enum class UnloadAdmission : uint8
    {
        Allowed = 0,
        BlockedByDependents,   ///< 仍有依赖者：资源必须保持有效、身份不变
        Revalidated,           ///< 准备与提交之间依赖集合发生变化：拒绝并保留原状
        InvalidTarget,         ///< 目标句柄结构无效
    };

    class ResourceUnloadAdmission
    {
    private:

        ResourceDependencyGraph *graph = nullptr;

    public:

        ResourceUnloadAdmission() = default;

        explicit ResourceUnloadAdmission(ResourceDependencyGraph &dependency_graph)
            : graph(&dependency_graph) {}

        void Bind(ResourceDependencyGraph &dependency_graph) noexcept
        {
            graph = &dependency_graph;
        }

        /**
         * 第一阶段：观察。返回此刻的依赖者数量；不修改任何状态。
         */
        uint32 Prepare(const ResourceRef target, UnloadAdmission &out_result) const noexcept
        {
            if (!graph || !target.IsValid())
            {
                out_result = UnloadAdmission::InvalidTarget;
                return 0;
            }

            const uint32 dependents = graph->DependentCount(target);

            out_result = dependents == 0 ? UnloadAdmission::Allowed
                                         : UnloadAdmission::BlockedByDependents;

            return dependents;
        }

        /**
         * 第二阶段：重新校验并给出最终准入。
         *
         * @param prepared_dependents `Prepare` 返回的依赖者数量
         */
        UnloadAdmission Commit(const ResourceRef target,
                               const uint32 prepared_dependents) const noexcept
        {
            if (!graph || !target.IsValid())
                return UnloadAdmission::InvalidTarget;

            const uint32 current = graph->DependentCount(target);

            if (current != prepared_dependents)
                return UnloadAdmission::Revalidated;

            return current == 0 ? UnloadAdmission::Allowed
                                : UnloadAdmission::BlockedByDependents;
        }

        /// 解除一条依赖后是否可重试：只剩 0 个依赖者才允许卸载。
        bool CanRetryAfterRelease(const ResourceRef target) const noexcept
        {
            return graph && target.IsValid() && graph->DependentCount(target) == 0;
        }

        /**
         * 关闭准入：仍有依赖边时拒绝。
         *
         * 不允许「先清图再关闭」：那会把依赖者的保证悄悄抹掉。
         */
        bool TryClose() noexcept
        {
            if (!graph)
                return true;

            if (graph->GetStats().edge_count != 0)
                return false;

            graph->Close();
            return true;
        }

        /**
         * 生成明确的卸载/关闭顺序：依赖者在前，被依赖者在后。
         *
         * 只包含仍有入边或出边的资源（孤立资源由调用方自行处理）。返回条目数。
         */
        int BuildUnloadOrder(ValueArray<ResourceRef> &out) const noexcept
        {
            out.Clear();

            if (!graph)
                return 0;

            // 收集全部端点。
            ValueArray<ResourceRef> nodes;
            const auto &edges = graph->GetEdges();

            for (int i = 0; i < edges.GetCount(); ++i)
            {
                PushUnique(nodes, edges[i].dependent);
                PushUnique(nodes, edges[i].dependency);
            }

            // 反复挑出「不再被任何剩余边依赖」的资源放到末尾。
            ValueArray<ResourceRef> remaining = nodes;

            while (remaining.GetCount() > 0)
            {
                int pick = -1;

                for (int i = 0; i < remaining.GetCount(); ++i)
                {
                    bool has_dependent_left = false;

                    for (int e = 0; e < edges.GetCount(); ++e)
                    {
                        if (edges[e].dependency != remaining[i])
                            continue;

                        if (!Contains(remaining, edges[e].dependent))
                            continue;

                        has_dependent_left = true;
                        break;
                    }

                    if (!has_dependent_left)
                    {
                        pick = i;
                        break;
                    }
                }

                if (pick < 0)
                    return 0;   // 成环（不应发生：Add 已拒绝环）

                out.Add(remaining[pick]);
                remaining.Delete(pick);
            }

            return static_cast<int>(out.GetCount());
        }

    private:

        static bool Contains(const ValueArray<ResourceRef> &list,
                             const ResourceRef ref) noexcept
        {
            for (int i = 0; i < list.GetCount(); ++i)
                if (list[i] == ref)
                    return true;

            return false;
        }

        static void PushUnique(ValueArray<ResourceRef> &list,
                               const ResourceRef ref) noexcept
        {
            if (!Contains(list, ref))
                list.Add(ref);
        }
    };
}//namespace hgl

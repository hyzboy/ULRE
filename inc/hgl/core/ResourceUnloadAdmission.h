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
 * 只比数量会漏掉**等量替换**：一条依赖被解除、另一条同时补上，数量不变但依赖
 * 事实已经换人。因此身份级准入请用 `PrepareSet` / `CommitSet` —— 它们比对的是
 * 依赖集合的条数**与指纹**（`ResourceDependencyGraph::DependencySet`）。
 * `Prepare` / `Commit` 保留为只比条数的粗粒度便捷入口，新代码不应据它做卸载决定。
 *
 * 另外两条边界：
 *   · `TryClose` 在仍有依赖边**或在世租约**时拒绝 —— 不允许用「整体清图」绕过
 *     逐个资源的卸载准入（`Clear()` 只摘边，租约对象还在）；
 *   · `BuildUnloadOrder` 在图的串行化边界内给出「依赖者先、被依赖者后」的明确
 *     关闭顺序，且该顺序必须真的可执行（逐个 `TryClose` 都能通过）。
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

        /**
         * 图的寿命信标。裸指针无法回答「图是否已经析构」，而准入对象常常比
         * 一次调用活得更久（管理器的成员），所以每次解引用前必须证明图仍在世。
         *
         * 解引用一律经 `ResourceDependencyGraphCallScope`：它在作用域内阻止图
         * 析构，并在图已析构时给出空指针。并发销毁与在途调用因此不会交错，
         * 也不再要求调用方先停止所有使用者才能销毁图（`Boundary` 的串行化语义
         * 不变）。
         */
        SharedPtr<ResourceDependencyGraphCookie> lifetime;

        /// 瞬时查询（原子读，不加门）：只用于「是否绑定」这类不需要解引用的判断。
        bool GraphProvenAlive() const noexcept
        {
            return graph && lifetime &&
                   lifetime->graph.load(std::memory_order_acquire) == graph;
        }

    public:

        ResourceUnloadAdmission() = default;

        explicit ResourceUnloadAdmission(ResourceDependencyGraph &dependency_graph)
        {
            Bind(dependency_graph);
        }

        /**
         * 绑定依赖图并取得寿命信标。
         *
         * @return false = 信标分配失败（或复用了别的图）：此时本对象保持未绑定，
         *         全部入口 fail-closed，不会解引用未经验证的地址。
         */
        bool Bind(ResourceDependencyGraph &dependency_graph) noexcept
        {
            if (graph && graph != &dependency_graph)
                return false;

            SharedPtr<ResourceDependencyGraphCookie> shared = dependency_graph.ShareLifetime();
            if (!shared)
                return false;

            graph    = &dependency_graph;
            lifetime = shared;
            return true;
        }

        /**
         * 是否**已取得**可证明的图寿命（绑定成功且图尚未析构）。
         *
         * 调用方用它区分「从未绑定（接入前行为）」与「绑定失败/图已亡」：
         * 后者必须 fail-closed，不能当成没有依赖者。
         */
        bool IsBound() const noexcept { return GraphProvenAlive(); }

        /**
         * 第一阶段（观察，粗粒度）：返回此刻的依赖者数量；不修改任何状态。
         *
         * 只看条数，无法识别等量替换。做真正的卸载决定请用 `PrepareSet`。
         */
        uint32 Prepare(const ResourceRef target, UnloadAdmission &out_result) const noexcept
        {
            ResourceDependencyGraphCallScope scope(lifetime);
            ResourceDependencyGraph *live_graph = scope.Get();

            if (!live_graph || !target.IsValid())
            {
                out_result = UnloadAdmission::InvalidTarget;
                return 0;
            }

            const ResourceDependencyGraph::DependencySet snapshot = live_graph->SnapshotDependents(target);
            if (!snapshot.valid)
            {
                out_result = UnloadAdmission::InvalidTarget;
                return 0;
            }
            const uint32 dependents = snapshot.count;

            out_result = dependents == 0 ? UnloadAdmission::Allowed
                                         : UnloadAdmission::BlockedByDependents;

            return dependents;
        }

        /**
         * 第二阶段（粗粒度）：重新校验条数并给出最终准入。
         *
         * @param prepared_dependents `Prepare` 返回的依赖者数量
         */
        UnloadAdmission Commit(const ResourceRef target,
                               const uint32 prepared_dependents) const noexcept
        {
            ResourceDependencyGraphCallScope scope(lifetime);
            ResourceDependencyGraph *live_graph = scope.Get();

            if (!live_graph || !target.IsValid())
                return UnloadAdmission::InvalidTarget;

            const ResourceDependencyGraph::DependencySet snapshot = live_graph->SnapshotDependents(target);
            if (!snapshot.valid)
                return UnloadAdmission::InvalidTarget;
            const uint32 current = snapshot.count;

            if (current != prepared_dependents)
                return UnloadAdmission::Revalidated;

            return current == 0 ? UnloadAdmission::Allowed
                                : UnloadAdmission::BlockedByDependents;
        }

        /**
         * 第一阶段（身份级）：取依赖集合快照，不修改任何状态。
         *
         * 快照在一次持锁内取得，条数与指纹来自同一瞬间，不会出现「数量对得上、
         * 身份已经换人」的半新半旧读数。
         */
        ResourceDependencyGraph::DependencySet PrepareSet(const ResourceRef target,
                                                          UnloadAdmission &out_result) const noexcept
        {
            ResourceDependencyGraphCallScope scope(lifetime);
            ResourceDependencyGraph *live_graph = scope.Get();

            if (!live_graph)
            {
                out_result = UnloadAdmission::InvalidTarget;
                return ResourceDependencyGraph::DependencySet();
            }

            const ResourceDependencyGraph::DependencySet snapshot =
                live_graph->SnapshotDependents(target);

            if (!snapshot.valid)
            {
                out_result = UnloadAdmission::InvalidTarget;
                return snapshot;
            }

            out_result = snapshot.count == 0 ? UnloadAdmission::Allowed
                                             : UnloadAdmission::BlockedByDependents;
            return snapshot;
        }

        /**
         * 第二阶段（身份级）：条数**或**指纹任一变化即 `Revalidated`，原状保留。
         *
         * 等量替换（解除一条、补上另一条）因此也会被拒绝。
         */
        UnloadAdmission CommitSet(const ResourceRef target,
                                  const ResourceDependencyGraph::DependencySet &prepared) const noexcept
        {
            ResourceDependencyGraphCallScope scope(lifetime);
            ResourceDependencyGraph *live_graph = scope.Get();

            if (!live_graph || !prepared.valid)
                return UnloadAdmission::InvalidTarget;

            const ResourceDependencyGraph::DependencySet current =
                live_graph->SnapshotDependents(target);

            if (!current.valid)
                return UnloadAdmission::InvalidTarget;

            if (current.count != prepared.count || current.fingerprint != prepared.fingerprint)
                return UnloadAdmission::Revalidated;

            return current.count == 0 ? UnloadAdmission::Allowed
                                      : UnloadAdmission::BlockedByDependents;
        }

        /// 解除一条依赖后是否可重试：只剩 0 个依赖者才允许卸载。
        bool CanRetryAfterRelease(const ResourceRef target) const noexcept
        {
            ResourceDependencyGraphCallScope scope(lifetime);
            ResourceDependencyGraph *live_graph = scope.Get();

            if (!live_graph || !target.IsValid())
                return false;

            const ResourceDependencyGraph::DependencySet snapshot = live_graph->SnapshotDependents(target);
            return snapshot.valid && snapshot.count == 0;
        }

        /**
         * 关闭准入：仍有依赖边**或在世租约对象**时拒绝，且图一字不动。
         *
         * 不允许「先清图再关闭」：`Clear()` 只摘边，租约对象还在，判据看的是
         * 租约对象数而不是边数，所以清空之后照样拒绝。整段判断在图的同一把
         * 串行化边界内完成。
         */
        bool TryClose() noexcept
        {
            // 未绑定或图已析构：不能解引用，也不能假装「可以关闭」。
            ResourceDependencyGraphCallScope scope(lifetime);
            ResourceDependencyGraph *live_graph = scope.Get();

            if (!live_graph)
                return false;

            return live_graph->TryCloseAdmitted();
        }

        /**
         * 生成明确的卸载/关闭顺序：依赖者在前，被依赖者在后。
         *
         * 只包含仍有入边或出边的资源（孤立资源由调用方自行处理）。返回条目数。
         *
         * 整段排序在图的串行化边界内完成：顺序一旦给出就不会被并发登记打乱，
         * 调用方按序逐个关闭时每一步都应当真的能过准入。
         */
        int BuildUnloadOrder(ValueArray<ResourceRef> &out) const noexcept
        {
            out.Clear();

            // 门的锁序在 `Boundary` 之前：析构不会在排序中途发生。
            ResourceDependencyGraphCallScope scope(lifetime);
            ResourceDependencyGraph *live_graph = scope.Get();

            if (!live_graph)
                return 0;

            const ResourceDependencyGraph::Boundary boundary(live_graph);

            // 收集全部端点。
            ValueArray<ResourceRef> nodes;
            const auto &edges = live_graph->GetEdges();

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

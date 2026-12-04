#pragma once

/**
 * ResourceDependencyGraph —— 资源之间的**持久依赖边**（R2-2）。
 *
 * 与 CPU 短借用的分工（两者不可混用）：
 *
 *   短借用：不阻止逻辑失效，只阻止物理回收，直到作用域结束。
 *   持久依赖：**阻止受理卸载**。只要还有依赖者，被依赖资源的卸载请求必须返回
 *            `BlockedByDependents`，资源保持有效、身份不变；解除最后一条依赖后
 *            才允许重试。
 *
 * 典型边：模板 → 几何、材质 → 纹理、材质 → 配方、批 → 管线。
 *
 * 为什么必须能反向查询：卸载被拒时调用方需要知道**是谁**在依赖它，否则只能看到
 * 一个"卸载失败"，无法推进。`ListDependents` 就是这条可操作性。
 *
 * 关于「跨域」：不同资源类型天然属于不同域（模板域 vs 几何域），因此跨域边是
 * **正常且必需**的，不能一概拒绝。本类拒绝的是：
 *   - 依赖端**域已关闭/不存在**（登记给一个已消亡的 owner 毫无意义）；
 *   - 自环；
 *   - 任何成环（A→B→…→A），环会让"解除依赖后重试"永远无法到达；
 *   - 表已关闭（设备重建后旧边一律作废，必须重建）。
 *
 * 线程契约：装配期使用（主线程）。内部以线性数组存储 —— 边数是几十到几百，
 * 不在每帧热路径；换成哈希表只会增加一份需要同步的复杂度。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceAuthority.h>
#include <hgl/type/ValueArray.h>

namespace hgl
{
    /// 类型无关的资源引用（用于依赖图的键）。128 位原样保存。
    struct ResourceRef
    {
        uint64 low  = 0;
        uint64 high = 0;

        ResourceRef() = default;

        ResourceRef(const uint64 low_word, const uint64 high_word)
            : low(low_word), high(high_word) {}

        template<typename Tag>
        static ResourceRef Of(const ResourceHandle<Tag> &handle)
        {
            return ResourceRef(handle.LowWord(), handle.HighWord());
        }

        bool IsValid() const noexcept { return high != 0; }

        bool operator==(const ResourceRef &rhs) const noexcept
        {
            return low == rhs.low && high == rhs.high;
        }

        bool operator!=(const ResourceRef &rhs) const noexcept
        {
            return !(*this == rhs);
        }

        /// 调用方必须自己保证类型正确（依赖图不保存 Tag）。
        template<typename Tag>
        ResourceHandle<Tag> As() const
        {
            return ResourceHandle<Tag>::FromRaw(low, high);
        }
    };

    class ResourceDependencyGraph
    {
    public:

        struct Edge
        {
            ResourceRef dependent;      ///< 依赖方（如模板）
            ResourceRef dependency;     ///< 被依赖方（如几何）
            const char *reason = nullptr;   ///< 诊断用；只存静态字面量
        };

        struct Stats
        {
            uint32 edge_count        = 0;
            uint64 total_added       = 0;
            uint64 total_removed     = 0;
            uint64 rejected_self     = 0;
            uint64 rejected_cycle    = 0;
            uint64 rejected_dead     = 0;   ///< 端点域不存在/已关闭、或具体槽位已失效
            uint64 rejected_policy   = 0;   ///< 跨设备/跨 world 且策略不允许
            uint64 rejected_allocation = 0; ///< 边表扩容失败：失败不产生半条边
            uint64 rejected_closed   = 0;   ///< 图本身已关闭
            uint64 rejected_invalid  = 0;   ///< 句柄结构无效
        };

    private:

        ValueArray<Edge> edges;
        Stats            stats;
        bool             closed = false;

    public:

        ResourceDependencyGraph() = default;

        ResourceDependencyGraph(const ResourceDependencyGraph &) = delete;
        ResourceDependencyGraph &operator=(const ResourceDependencyGraph &) = delete;

    public:

        /**
         * 登记一条「dependent 依赖 dependency」的边。
         *
         * 重复登记同一对端点视为**幂等成功**（不重复计数）——装配期可能被同一份
         * 内容触发多次，这里不应该逼调用方去重。
         *
         * @return false 时 `GetStats()` 的 `rejected_*` 指出原因
         */
        bool Add(const ResourceRef dependent,
                 const ResourceRef dependency,
                 const char *reason = nullptr) noexcept
        {
            if (closed)
            {
                ++stats.rejected_closed;
                return false;
            }

            if (!dependent.IsValid() || !dependency.IsValid())
            {
                ++stats.rejected_invalid;
                return false;
            }

            if (dependent == dependency)
            {
                ++stats.rejected_self;
                return false;
            }

            if (!DependentExists(dependent) || !DependentExists(dependency))
            {
                ++stats.rejected_dead;
                return false;
            }

            ResourceDomainInfo dependent_domain;
            ResourceDomainInfo dependency_domain;

            if (!GetResourceDomainRegistry().Query(dependent.high, dependent_domain)
                || !GetResourceDomainRegistry().Query(dependency.high, dependency_domain))
            {
                ++stats.rejected_dead;
                return false;
            }

            if (!PolicyCompatible(dependent_domain, dependency_domain))
            {
                ++stats.rejected_policy;
                return false;
            }

            // 幂等：同一 (dependent, dependency, reason) 只记一次。
            if (FindEdge(dependent, dependency, reason))
                return true;

            // 成环检查：dependency 是否（间接）依赖 dependent。
            if (Reaches(dependency, dependent))
            {
                ++stats.rejected_cycle;
                return false;
            }

            Edge edge;
            edge.dependent  = dependent;
            edge.dependency = dependency;
            edge.reason     = reason;

            // 先预留：扩容失败时不得留下「部分添加」的边或计数。
            if (!ReserveEdgeCapacity())
            {
                ++stats.rejected_allocation;
                return false;
            }

            edges.Add(edge);

            ++stats.total_added;
            stats.edge_count = static_cast<uint32>(edges.GetCount());

            return true;
        }

        /// 移除一条边（不存在返回 false）。
        bool Remove(const ResourceRef dependent, const ResourceRef dependency) noexcept
        {
            const int index = FindEdgeIndex(dependent, dependency);
            if (index < 0)
                return false;

            edges.Delete(index);

            ++stats.total_removed;
            stats.edge_count = static_cast<uint32>(edges.GetCount());

            return true;
        }

        /**
         * 按字段移除：同一对端点可以带多个 reason（例如同一模板对几何的
         * 「装配」与「碰撞」两条独立依赖），必须能各自归还，不能一刀切。
         */
        bool Remove(const ResourceRef dependent, const ResourceRef dependency,
                    const char *reason) noexcept
        {
            const int index = FindEdgeIndex(dependent, dependency, reason);
            if (index < 0)
                return false;

            edges.Delete(index);

            ++stats.total_removed;
            stats.edge_count = static_cast<uint32>(edges.GetCount());

            return true;
        }

        /// 该资源是否仍有依赖者（卸载闸门的判据）。
        bool HasDependents(const ResourceRef dependency) const noexcept
        {
            return DependentCount(dependency) != 0;
        }

        uint32 DependentCount(const ResourceRef dependency) const noexcept
        {
            uint32 count = 0;

            for (int i = 0; i < edges.GetCount(); ++i)
                if (edges[i].dependency == dependency)
                    ++count;

            return count;
        }

        /// 列出依赖者（卸载被拒时可报告"是谁"）。按登记顺序。
        int ListDependents(const ResourceRef dependency,
                           ValueArray<ResourceRef> &out) const noexcept
        {
            int added = 0;

            for (int i = 0; i < edges.GetCount(); ++i)
            {
                if (edges[i].dependency != dependency)
                    continue;

                out.Add(edges[i].dependent);
                ++added;
            }

            return added;
        }

        /// 该资源作为依赖方所持有的出边数（诊断：它依赖了别人多少）。
        uint32 DependencyCount(const ResourceRef dependent) const noexcept
        {
            uint32 count = 0;

            for (int i = 0; i < edges.GetCount(); ++i)
                if (edges[i].dependent == dependent)
                    ++count;

            return count;
        }

        /**
         * 资源被销毁时调用：移除它**作为依赖方**的全部出边。
         *
         * 只需要这一侧 —— 作为被依赖方仍有入边，说明卸载本该被拒（那是缺陷，
         * 不应该被这里的自动清理掩盖）。
         */
        int RemoveAllAsDependent(const ResourceRef dependent) noexcept
        {
            int removed = 0;

            for (int i = edges.GetCount() - 1; i >= 0; --i)
            {
                if (edges[i].dependent != dependent)
                    continue;

                edges.Delete(i);
                ++removed;
            }

            if (removed > 0)
            {
                stats.total_removed += static_cast<uint64>(removed);
                stats.edge_count = static_cast<uint32>(edges.GetCount());
            }

            return removed;
        }

        /// 强制移除某资源的全部入边（只允许在已证明无人使用时的关闭路径调用）。
        int RemoveAllAsDependency(const ResourceRef dependency) noexcept
        {
            int removed = 0;

            for (int i = edges.GetCount() - 1; i >= 0; --i)
            {
                if (edges[i].dependency != dependency)
                    continue;

                edges.Delete(i);
                ++removed;
            }

            if (removed > 0)
            {
                stats.total_removed += static_cast<uint64>(removed);
                stats.edge_count = static_cast<uint32>(edges.GetCount());
            }

            return removed;
        }

        /// 设备重建 / 上下文关闭：丢弃全部边并拒绝后续登记。
        void Close() noexcept
        {
            edges.Clear();
            stats.edge_count = 0;
            closed = true;
        }

        bool IsClosed() const noexcept { return closed; }

        /// 仅清空边，不关闭（重新装配场景）。
        void Clear() noexcept
        {
            edges.Clear();
            stats.edge_count = 0;
        }

        const ValueArray<Edge> &GetEdges() const noexcept { return edges; }

        Stats GetStats() const noexcept
        {
            Stats snapshot = stats;
            snapshot.edge_count = static_cast<uint32>(edges.GetCount());
            return snapshot;
        }

    private:

        int FindEdgeIndex(const ResourceRef dependent,
                          const ResourceRef dependency) const noexcept
        {
            for (int i = 0; i < edges.GetCount(); ++i)
                if (edges[i].dependent == dependent && edges[i].dependency == dependency)
                    return i;

            return -1;
        }

        /// 字段级查找：reason 必须完全相同（包含 nullptr 与同一字面量）。
        int FindEdgeIndex(const ResourceRef dependent,
                          const ResourceRef dependency,
                          const char *reason) const noexcept
        {
            for (int i = 0; i < edges.GetCount(); ++i)
                if (edges[i].dependent == dependent
                    && edges[i].dependency == dependency
                    && SameReason(edges[i].reason, reason))
                    return i;

            return -1;
        }

        static bool SameReason(const char *a, const char *b) noexcept
        {
            if (a == b)
                return true;

            if (!a || !b)
                return false;

            while (*a && *b)
            {
                if (*a != *b)
                    return false;

                ++a;
                ++b;
            }

            return *a == *b;
        }

        const Edge *FindEdge(const ResourceRef dependent,
                             const ResourceRef dependency) const noexcept
        {
            const int index = FindEdgeIndex(dependent, dependency);
            return index < 0 ? nullptr : &edges[index];
        }

        const Edge *FindEdge(const ResourceRef dependent,
                             const ResourceRef dependency,
                             const char *reason) const noexcept
        {
            const int index = FindEdgeIndex(dependent, dependency, reason);
            return index < 0 ? nullptr : &edges[index];
        }

        /// 端点必须**身份级**存活：域 Alive 不够，具体槽位/代际也必须还在。
        /// 只查域的旧实现会接受任意伪造/陈旧句柄，等于给一个不存在的对象登记依赖。
        static bool DependentExists(const ResourceRef ref) noexcept
        {
            if (!GetResourceDomainRegistry().IsAlive(ref.high))
                return false;

            const SharedPtr<ResourceAuthority> authority =
                GetResourceAuthorityDirectory().Find(ref.high);

            if (!authority)
                return false;

            return authority->PeekRaw(ref.low, ref.high) != nullptr;
        }

        /**
         * 跨设备/跨 world 的策略兼容性。
         *
         * 跨 kind/domain 是**合法**的（模板域依赖几何域是常态）；拒绝的是
         * 设备或世界语义不一致的边 —— 那样的依赖永远不可能在同一时刻被满足。
         */
        static bool PolicyCompatible(const ResourceDomainInfo &a,
                                     const ResourceDomainInfo &b) noexcept
        {
            if (a.policy == ResourceDomainPolicy::Invalid
                || b.policy == ResourceDomainPolicy::Invalid)
                return false;

            const bool a_device = a.policy != ResourceDomainPolicy::CpuOnly;
            const bool b_device = b.policy != ResourceDomainPolicy::CpuOnly;

            if (a_device && b_device)
            {
                if (a.device_generation != b.device_generation)
                    return false;

                if (a.context_id != b.context_id)
                    return false;
            }

            // 世界绑定域之间的边必须同世界；设备级共享域（world_id == 0）可跨世界。
            if (a.policy == ResourceDomainPolicy::WorldBound
                && b.policy == ResourceDomainPolicy::WorldBound
                && a.world_id != b.world_id)
                return false;

            return true;
        }

        /// 先预留一条边容量；失败返回 false，调用方不得改动任何状态。
        bool ReserveEdgeCapacity() noexcept
        {
            try
            {
                edges.Reserve(edges.GetCount() + 1);
                return true;
            }
            catch (...)
            {
                return false;
            }
        }

        /**
         * `from` 是否（沿出边，间接）可到达 `target`。
         *
         * 边数很小，使用显式栈 + 线性查重；不引入递归深度风险。
         */
        bool Reaches(const ResourceRef from, const ResourceRef target) const noexcept
        {
            if (from == target)
                return true;

            ValueArray<ResourceRef> pending;
            ValueArray<ResourceRef> visited;

            pending.Add(from);

            while (!pending.IsEmpty())
            {
                const int last = pending.GetCount() - 1;
                const ResourceRef current = pending[last];
                pending.Delete(last);

                if (current == target)
                    return true;

                bool seen = false;
                for (int i = 0; i < visited.GetCount(); ++i)
                    if (visited[i] == current)
                    {
                        seen = true;
                        break;
                    }

                if (seen)
                    continue;

                visited.Add(current);

                for (int i = 0; i < edges.GetCount(); ++i)
                    if (edges[i].dependent == current)
                        pending.Add(edges[i].dependency);
            }

            return false;
        }
    };
}//namespace hgl

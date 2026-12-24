#pragma once

#include <hgl/ecs/core/entity/EntityHandle.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/ssbo/InstanceCustomData.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/type/UnorderedMap.h>
#include <cmath>
#include <utility>

namespace hgl::ecs
{
    /**
     * InstanceCustomDataRowTable —— 实体 → `InstanceCustomDataPool` 行的**世界私有所有权表**
     * （rh7-custom-retire）。
     *
     * 为什么需要它：`GPUModelRefComponent::custom_data_index`（以及批处理组件里的同名字段）
     * 是**裸行号**，不是句柄，属于 `PrimitiveTopologyLedger.h` 登记的「不可拦截写者」——
     * 谁都能逐帧写它，池却不知道该把行还给谁。rh5 只补了 RAII 租约
     * （`AcquireCustomDataRow`）与发布校验（`IsCustomDataRowUsable`），把「退休/在飞回收」
     * 整体留给本节点。若继续只有裸行号，实体死亡时那一行必然二选一：
     *   · 没人归还 ⇒ 永久泄漏（池容量 16384，长跑必满）；
     *   · 随手 `Release()` ⇒ 无凭据即回收 ⇒ 在飞帧读到别人的自定义数据。
     * 本表用「**表项持租约**」消掉这两条：所有权有唯一归属，归还只发生在实体死亡处。
     *
     * 为什么存租约而不是行号：`GlobalSSBORowRangeLease` 是 move-only（拷贝已删除），
     * `hgl::ValueArray` 因 `is_trivially_copyable` 约束装不了它；`hgl::UnorderedMap`
     * 提供 `Add(K&&, V&&)`（底层 ankerl::unordered_dense，实体死亡乱序删除）恰好支持。
     * 存裸行号则需要给租约加 `Detach()` 之类的「放弃所有权」入口 = 按设计泄漏，不予引入。
     *
     * 与注册表的关系：本表**不缓存** `GlobalSSBOBufferRegistry*`。注册表由调用方逐次传入
     * （世界侧 `WorldRenderData::GetGraphicsContext()->GetGlobalSSBOBufferRegistry()`），
     * 传 nullptr ⇒ 所有归还退化为租约自身的 `Release()` 语义，表只丢条目，不伪造成功。
     *
     * ⚠ 现状（如实说明）：生产侧没有任何 `AcquireCustomDataRow()` 或本表的调用者，因此
     * `custom_data_index` 全部停在 0 哨兵（剔除写出用的 `ModelExpansionArena::custom_data_addr`
     * 与绘制读用的 `addr_instance_custom_data` 两条地址链路本身是接通的）。本节点交付的是
     * **所有权与退休基础设施**；把组件裸字段迁成「经本表取得/释放的托管行」与特性开闸
     * 各自是独立工作量，不在此节点冒充已完成。
     */
    class InstanceCustomDataRowTable
    {
    public:
        /**
         * 每个实体最多持有两行：
         * - `shared_row`：正式受管共享基础色（RGB + alpha 乘子，其他消费者共享读取）；
         * - `private_row`：单实体 LOD 淡化期间的私有组合行（共享 RGB，alpha = 共享 alpha × 覆盖度）。
         * 两行都通过租约归本表所有，实体死亡/替换/LOD 结束时统一按提交凭据退休。
         */
        struct Entry
        {
            scene::GlobalSSBORowRangeLease shared_row;
            scene::GlobalSSBORowRangeLease private_row;
            math::Vector4f shared_color = math::Vector4f(1.0f, 1.0f, 1.0f, 1.0f);
            math::Vector4f private_color = math::Vector4f(1.0f, 1.0f, 1.0f, 1.0f);
            float private_coverage = 1.0f;

            /// 两行都按有界阈值退休；任一行未受理即返回 false（已受理的租约已清空）。
            bool RetireBounded(const uint64_t epoch)
            {
                bool any = false;
                bool all_accepted = true;

                if (shared_row.IsValid())
                {
                    any = true;
                    if (!shared_row.RetireBounded(epoch))
                        all_accepted = false;
                }
                if (private_row.IsValid())
                {
                    any = true;
                    if (!private_row.RetireBounded(epoch))
                        all_accepted = false;
                }
                return any && all_accepted;
            }

            /// 剩余租约按触碰记账再试一次；未记账者返回 false，由调用方退回 Release()。
            bool RetireByEvidence()
            {
                bool all_accepted = true;

                if (shared_row.IsValid() && !shared_row.RetireByEvidence())
                    all_accepted = false;
                if (private_row.IsValid() && !private_row.RetireByEvidence())
                    all_accepted = false;
                return all_accepted;
            }

            void Release()
            {
                if (shared_row.IsValid())
                    shared_row.Release();
                if (private_row.IsValid())
                    private_row.Release();
            }
        };

        struct SharedColorEntry
        {
            scene::GlobalSSBORowRangeLease lease;
            math::Vector4f color = math::Vector4f(1.0f, 1.0f, 1.0f, 1.0f);
        };

        /// 校验颜色有限性并夹紧 alpha；仅夹紧拷贝，不改调用方输入。
        static bool NormalizeCustomColor(const math::Vector4f &color, math::Vector4f &out)
        {
            if (!std::isfinite(color.x) || !std::isfinite(color.y)
             || !std::isfinite(color.z) || !std::isfinite(color.w))
                return false;

            out = color;
            out.w = color.w < 0.0f ? 0.0f : (color.w > 1.0f ? 1.0f : color.w);
            return true;
        }

        /**
         * 取得实体的共享自定义数据行号（幂等：已持有则直接回既有行，不重复占行）。
         *
         * @return 行号（恒 >= 1，池以 `reserve_rows=1` 把行 0 留给哨兵）；
         *         实体非法 / 无注册表 / 池满 ⇒ `scene::ssbo::kInstanceCustomDataNone`（= 0，
         *         发布点据此写缺省值，GPU 侧不读表）。
         */
        uint32_t Acquire(scene::GlobalSSBOBufferRegistry *registry, const EntityID &id)
        {
            if (!id.IsValid())
                return scene::ssbo::kInstanceCustomDataNone;

            if (Entry *held = rows.GetValuePointerByKey(id))
            {
                if (held->shared_row.IsValid())
                    return held->shared_row.GetFirstRow();
            }

            if (!registry)
                return scene::ssbo::kInstanceCustomDataNone;

            scene::GlobalSSBORowRangeLease lease = registry->AcquireCustomDataRow();

            if (!lease.IsValid())
                return scene::ssbo::kInstanceCustomDataNone;

            const uint32_t row = lease.GetFirstRow();

            if (Entry *held = rows.GetValuePointerByKey(id))
            {
                held->shared_row = std::move(lease);
                return row;
            }

            Entry entry;
            entry.shared_row = std::move(lease);

            // 键冲突在这里只可能来自表内不一致：上面已查过 GetValuePointer，正常路径进不来。
            // 真撞上也不能让行号失去所有者——租约已被 move 清空，必须直接用行号归还。
            if (!rows.Add(id, std::move(entry)))
            {
                registry->ReleaseRowRange(scene::GlobalSSBOType::InstanceCustomDataPool, row, 1u);
                MLogErrorF(ECSCore,"[InstanceCustomDataRowTable] 行入表失败（重复键），已按 pin 归还：row={}", row);
                return scene::ssbo::kInstanceCustomDataNone;
            }

            return row;
        }

        /**
         * 正式写入实体共享基础色（自动取得/复用共享行）。
         *
         * 私有淡化行存在时同步重算 `RGB = 共享 RGB, A = 共享 A × 覆盖度`；
         * 共享行本身只保存基础色，不被淡化流程改写。
         */
        bool SetSharedColor(scene::GlobalSSBOBufferRegistry *registry, const EntityID &id,
                            const math::Vector4f &color, const uint64_t submit_serial = 0ull)
        {
            if (!id.IsValid())
                return false;

            math::Vector4f normalized;
            if (!NormalizeCustomColor(color, normalized))
                return false;

            Entry *before = rows.GetValuePointerByKey(id);
            const bool had_shared = before && before->shared_row.IsValid();

            const uint32_t row = Acquire(registry, id);
            if (row == scene::ssbo::kInstanceCustomDataNone)
                return false;

            const scene::ssbo::InstanceCustomData data(normalized);
            if (!registry->WriteRowRange(scene::GlobalSSBOType::InstanceCustomDataPool, row, &data, 1u))
            {
                if (!had_shared)
                    ClearSharedRow(registry, id, submit_serial);
                return false;
            }

            Entry *entry = rows.GetValuePointerByKey(id);
            if (!entry)
                return false;

            entry->shared_color = normalized;

            if (entry->private_row.IsValid())
            {
                const math::Vector4f combined(normalized.x, normalized.y, normalized.z,
                                              normalized.w * entry->private_coverage);
                const scene::ssbo::InstanceCustomData private_data(combined);
                if (!registry->WriteRowRange(scene::GlobalSSBOType::InstanceCustomDataPool,
                                             entry->private_row.GetFirstRow(), &private_data, 1u))
                {
                    ClearPrivateRow(registry, id, submit_serial);
                    return false;
                }
                entry->private_color = combined;
            }
            return true;
        }

        /// 释放实体共享行；若私有淡化仍活跃，按缺省白色底重算而不是留下脏组合色。
        bool ClearSharedRow(scene::GlobalSSBOBufferRegistry *registry, const EntityID &id,
                            const uint64_t submit_serial = 0ull)
        {
            Entry *entry = rows.GetValuePointerByKey(id);
            if (!entry || !entry->shared_row.IsValid())
                return true;

            RetireLease(registry, entry->shared_row, submit_serial);

            entry->shared_color = math::Vector4f(1.0f, 1.0f, 1.0f, 1.0f);

            if (entry->private_row.IsValid())
            {
                const math::Vector4f combined(1.0f, 1.0f, 1.0f, entry->private_coverage);
                const scene::ssbo::InstanceCustomData data(combined);
                if (!registry || !registry->WriteRowRange(scene::GlobalSSBOType::InstanceCustomDataPool,
                                                          entry->private_row.GetFirstRow(), &data, 1u))
                {
                    ClearPrivateRow(registry, id, submit_serial);
                    return false;
                }
                entry->private_color = combined;
            }

            if (!entry->private_row.IsValid())
                rows.DeleteByKey(id);
            return true;
        }

        /**
         * 写入私有淡化组合行（覆盖度 < 1 时创建/复用；>= 1 时结束并退休）。
         * 不修改共享行内容；组合色保留基础色 RGB，仅合成 alpha。
         */
        bool SetPrivateCrossfade(scene::GlobalSSBOBufferRegistry *registry, const EntityID &id,
                                 const math::Vector4f &base_color, const float coverage,
                                 const uint64_t submit_serial = 0ull)
        {
            if (!id.IsValid())
                return false;

            if (!std::isfinite(coverage))
            {
                (void)ClearPrivateRow(registry, id, submit_serial);
                return false;
            }

            const float clamped = coverage < 0.0f ? 0.0f : (coverage > 1.0f ? 1.0f : coverage);
            if (clamped >= 0.9999f)
                return ClearPrivateRow(registry, id, submit_serial);

            if (!registry)
                return false;

            math::Vector4f normalized_base;
            if (!NormalizeCustomColor(base_color, normalized_base))
            {
                (void)ClearPrivateRow(registry, id, submit_serial);
                return false;
            }

            const math::Vector4f combined(normalized_base.x, normalized_base.y, normalized_base.z,
                                          normalized_base.w * clamped);

            Entry *entry = rows.GetValuePointerByKey(id);
            uint32_t row = 0u;

            if (entry && entry->private_row.IsValid())
                row = entry->private_row.GetFirstRow();
            else
            {
                scene::GlobalSSBORowRangeLease lease = registry->AcquireCustomDataRow();
                if (!lease.IsValid())
                    return false;

                row = lease.GetFirstRow();
                if (entry)
                    entry->private_row = std::move(lease);
                else
                {
                    Entry fresh;
                    fresh.private_row = std::move(lease);
                    if (!rows.Add(id, std::move(fresh)))
                    {
                        registry->ReleaseRowRange(scene::GlobalSSBOType::InstanceCustomDataPool, row, 1u);
                        return false;
                    }
                }
                entry = rows.GetValuePointerByKey(id);
                if (!entry)
                    return false;
            }

            const scene::ssbo::InstanceCustomData data(combined);
            if (!registry->WriteRowRange(scene::GlobalSSBOType::InstanceCustomDataPool, row, &data, 1u))
            {
                ClearPrivateRow(registry, id, submit_serial);
                return false;
            }

            entry->private_coverage = clamped;
            entry->private_color = combined;
            return true;
        }

        /// 结束私有淡化：退休私有行并恢复覆盖度 1；共享行保持不动。
        bool ClearPrivateRow(scene::GlobalSSBOBufferRegistry *registry, const EntityID &id,
                             const uint64_t submit_serial = 0ull)
        {
            Entry *entry = rows.GetValuePointerByKey(id);
            if (!entry)
                return true;

            if (entry->private_row.IsValid())
                RetireLease(registry, entry->private_row, submit_serial);

            entry->private_coverage = 1.0f;
            entry->private_color = math::Vector4f(1.0f, 1.0f, 1.0f, 1.0f);

            if (!entry->shared_row.IsValid())
                rows.DeleteByKey(id);
            return true;
        }

        // ── 世界级共享基础色行（多实体共享同一行，例如棋盘浅/深两色）──

        uint32_t AcquireSharedColor(scene::GlobalSSBOBufferRegistry *registry,
                                    const math::Vector4f &color,
                                    const uint64_t submit_serial = 0ull)
        {
            math::Vector4f normalized;
            if (!registry || !NormalizeCustomColor(color, normalized))
                return scene::ssbo::kInstanceCustomDataNone;

            scene::GlobalSSBORowRangeLease lease = registry->AcquireCustomDataRow();
            if (!lease.IsValid())
                return scene::ssbo::kInstanceCustomDataNone;

            const uint32_t row = lease.GetFirstRow();
            const scene::ssbo::InstanceCustomData data(normalized);
            if (!registry->WriteRowRange(scene::GlobalSSBOType::InstanceCustomDataPool, row, &data, 1u))
            {
                RetireLease(registry, lease, submit_serial);
                return scene::ssbo::kInstanceCustomDataNone;
            }

            SharedColorEntry entry;
            entry.color = normalized;
            entry.lease = std::move(lease);
            if (!shared_colors.Add(row, std::move(entry)))
            {
                registry->ReleaseRowRange(scene::GlobalSSBOType::InstanceCustomDataPool, row, 1u);
                return scene::ssbo::kInstanceCustomDataNone;
            }
            return row;
        }

        bool UpdateSharedColor(scene::GlobalSSBOBufferRegistry *registry, const uint32_t row,
                               const math::Vector4f &color)
        {
            math::Vector4f normalized;
            if (!registry || !NormalizeCustomColor(color, normalized))
                return false;

            SharedColorEntry *entry = shared_colors.GetValuePointerByKey(row);
            if (!entry || !entry->lease.IsValid())
                return false;

            const scene::ssbo::InstanceCustomData data(normalized);
            if (!registry->WriteRowRange(scene::GlobalSSBOType::InstanceCustomDataPool, row, &data, 1u))
                return false;

            entry->color = normalized;
            return true;
        }

        bool ReleaseSharedColor(scene::GlobalSSBOBufferRegistry *registry, const uint32_t row,
                                const uint64_t submit_serial = 0ull)
        {
            SharedColorEntry *entry = shared_colors.GetValuePointerByKey(row);
            if (!entry)
                return false;

            RetireLease(registry, entry->lease, submit_serial);
            shared_colors.DeleteByKey(row);
            return true;
        }

        bool GetSharedColor(const uint32_t row, math::Vector4f &out) const
        {
            const SharedColorEntry *entry = shared_colors.GetValuePointerByKey(row);
            if (!entry)
                return false;
            out = entry->color;
            return true;
        }

        int GetSharedColorCount() const { return shared_colors.GetCount(); }

        bool IsSharedColorOwned(const uint32_t row) const { return shared_colors.ContainsKey(row); }

        /// 实体当前有效行号（私有淡化活跃时优先私有行，否则共享行）；未持有 ⇒ 0。
        uint32_t RowOf(const EntityID &id) const
        {
            const Entry *entry = rows.GetValuePointerByKey(id);
            if (!entry)
                return scene::ssbo::kInstanceCustomDataNone;
            if (entry->private_row.IsValid())
                return entry->private_row.GetFirstRow();
            if (entry->shared_row.IsValid())
                return entry->shared_row.GetFirstRow();
            return scene::ssbo::kInstanceCustomDataNone;
        }

        uint32_t SharedRowOf(const EntityID &id) const
        {
            const Entry *entry = rows.GetValuePointerByKey(id);
            return (entry && entry->shared_row.IsValid())
                ? entry->shared_row.GetFirstRow()
                : scene::ssbo::kInstanceCustomDataNone;
        }

        uint32_t PrivateRowOf(const EntityID &id) const
        {
            const Entry *entry = rows.GetValuePointerByKey(id);
            return (entry && entry->private_row.IsValid())
                ? entry->private_row.GetFirstRow()
                : scene::ssbo::kInstanceCustomDataNone;
        }

        /// 发布用行号：必须经注册表证明该行仍活跃且未挂起回收，陈旧行号返回 0。
        uint32_t PublishedRowOf(scene::GlobalSSBOBufferRegistry *registry, const EntityID &id) const
        {
            const uint32_t row = RowOf(id);
            if (row == scene::ssbo::kInstanceCustomDataNone)
                return scene::ssbo::kInstanceCustomDataNone;
            if (!registry || !registry->IsCustomDataRowUsable(row))
                return scene::ssbo::kInstanceCustomDataNone;
            return row;
        }

        bool IsOwned(const EntityID &id) const { return rows.ContainsKey(id); }

        int GetOwnedCount() const { return rows.GetCount(); }

        /**
         * 实体死亡：交回所有权并按凭据退休。
         *
         * `submit_serial` 必须是主图形队列**成功提交**计数（世界侧
         * `WorldRenderData::GetGraphicsSubmitSerial()`）；0 ⇒ 阈值 `UINT64_MAX` ⇒ 走永久 pin，
         * 等关闭期已证明静默再回收。运行期绝不因实体死亡就立刻放行。
         *
         * @return 是否排上了**有限**阈值（serial 为 0 时即便受理也算 false：那是 pin，不是退休）。
         *         未持有该实体 / 池层校验拒绝 ⇒ false；无论真假，条目都会从表里摘除，
         *         拒绝时改用 `Release()` 归还，不留无主行。
         */
        bool Retire(scene::GlobalSSBOBufferRegistry *registry, const EntityID &id,
                    const uint64_t submit_serial)
        {
            Entry *entry = rows.GetValuePointerByKey(id);

            if (!entry)
                return false;

            bool accepted = false;

            auto *lease = &entry->shared_row;
            if (lease->IsValid())
            {
                bool ok = false;

                if (registry)
                    ok = lease->RetireBounded(scene::CustomDataRowRetireEpoch(submit_serial));

                // RetireBounded 只在**受理**时清空租约；被拒则行仍活跃，此时必须显式归还，
                // 否则条目一删就再没人碰这一行（永久占用，比长期 pin 更难查）。
                if (!ok)
                {
                    if (!lease->RetireByEvidence())
                        lease->Release();
                }
                accepted = accepted || ok;
            }

            lease = &entry->private_row;
            if (lease->IsValid())
            {
                bool ok = false;

                if (registry)
                    ok = lease->RetireBounded(scene::CustomDataRowRetireEpoch(submit_serial));

                if (!ok)
                {
                    if (!lease->RetireByEvidence())
                        lease->Release();
                }
                accepted = accepted || ok;
            }

            rows.DeleteByKey(id);
            return accepted && submit_serial > 0ull;
        }

        /**
         * 世界清理：逐条归还全部持有权（顺序无关，实体死亡本就是乱序）。
         *
         * 带提交凭据调用 ⇒ 逐条排有限阈值，由 `CollectRetiredSSBORowPools(已证明完成水位)`
         * 放行；传 0（无凭据，例如从未提交过）⇒ 全部按 `Release()` 的 pin 语义交回，
         * 由关闭期「已证明静默 + 退休闸门」收敛。两种路径都不会把行留在无主状态。
         *
         * @return 处理掉的条目数。
         */
        int ClearAll(scene::GlobalSSBOBufferRegistry *registry, const uint64_t submit_serial)
        {
            const int count = rows.GetCount() + shared_colors.GetCount();
            const uint64_t epoch = scene::CustomDataRowRetireEpoch(submit_serial);

            for (auto &entry : rows)
            {
                bool accepted = false;

                if (registry)
                    accepted = entry.second.RetireBounded(epoch);

                if (!accepted)
                {
                    if (!entry.second.RetireByEvidence())
                        entry.second.Release();
                }
            }

            for (auto &entry : shared_colors)
            {
                auto *lease = &entry.second.lease;
                if (!lease->IsValid())
                    continue;

                bool accepted = false;

                if (registry)
                    accepted = lease->RetireBounded(epoch);

                if (!accepted)
                {
                    if (!lease->RetireByEvidence())
                        lease->Release();
                }
            }

            rows.Clear();
            shared_colors.Clear();
            return count;
        }

    private:
        static void RetireLease(scene::GlobalSSBOBufferRegistry *registry,
                                scene::GlobalSSBORowRangeLease &lease,
                                const uint64_t submit_serial)
        {
            if (!lease.IsValid())
                return;

            bool accepted = false;
            if (registry)
                accepted = lease.RetireBounded(scene::CustomDataRowRetireEpoch(submit_serial));
            if (!accepted)
            {
                if (!lease.RetireByEvidence())
                    lease.Release();
            }
        }

        hgl::UnorderedMap<EntityID, Entry> rows;
        hgl::UnorderedMap<uint32_t, SharedColorEntry> shared_colors;
    };
}

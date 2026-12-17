#pragma once

#include <hgl/ecs/core/entity/EntityHandle.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/ssbo/InstanceCustomData.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/type/UnorderedMap.h>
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
         * 取得实体的自定义数据行号（幂等：已持有则直接回既有行，不重复占行）。
         *
         * @return 行号（恒 >= 1，池以 `reserve_rows=1` 把行 0 留给哨兵）；
         *         实体非法 / 无注册表 / 池满 ⇒ `scene::ssbo::kInstanceCustomDataNone`（= 0，
         *         发布点据此写缺省值，GPU 侧不读表）。
         */
        uint32_t Acquire(scene::GlobalSSBOBufferRegistry *registry, const EntityID &id)
        {
            if (!id.IsValid())
                return scene::ssbo::kInstanceCustomDataNone;

            if (auto *held = rows.GetValuePointer(id))
                return held->GetFirstRow();

            if (!registry)
                return scene::ssbo::kInstanceCustomDataNone;

            scene::GlobalSSBORowRangeLease lease = registry->AcquireCustomDataRow();

            if (!lease.IsValid())
                return scene::ssbo::kInstanceCustomDataNone;

            const uint32_t row = lease.GetFirstRow();

            // 键冲突在这里只可能来自表内不一致：上面已查过 GetValuePointer，正常路径进不来。
            // 真撞上也不能让行号失去所有者——租约已被 move 清空，必须直接用行号归还。
            if (!rows.Add(id, std::move(lease)))
            {
                registry->ReleaseRowRange(scene::GlobalSSBOType::InstanceCustomDataPool, row, 1u);
                MLogError(ECSCore, "[InstanceCustomDataRowTable] 行入表失败（重复键），已按 pin 归还：row=%u", row);
                return scene::ssbo::kInstanceCustomDataNone;
            }

            return row;
        }

        /// 实体当前持有的行号；未持有 ⇒ `scene::ssbo::kInstanceCustomDataNone`（0）。
        /// 发布 `custom_data_index` 前应取这里（再经注册表校验），而不是回读组件裸字段。
        uint32_t RowOf(const EntityID &id) const
        {
            const auto *lease = rows.GetValuePointer(id);
            return lease ? lease->GetFirstRow() : scene::ssbo::kInstanceCustomDataNone;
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
            auto *lease = rows.GetValuePointer(id);

            if (!lease)
                return false;

            bool accepted = false;

            if (registry)
                accepted = lease->RetireBounded(scene::CustomDataRowRetireEpoch(submit_serial));

            // RetireBounded 只在**受理**时清空租约；被拒则行仍活跃，此时必须显式归还，
            // 否则条目一删就再没人碰这一行（永久占用，比长期 pin 更难查）。
            if (!accepted)
            {
                // 被拒后再按触碰记账试一次：未记账时整段退回 pin，与 Release() 等价，
                // 有记账时交证据水位排期（rh7-production-retire-wiring）。两者都清租约，
                // 所以归还能力不变；`accepted` 仍只反映有界退休，返回值语义不变。
                if (!lease->RetireByEvidence())
                    lease->Release();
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
            const int count = rows.GetCount();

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

            rows.Clear();
            return count;
        }

    private:
        hgl::UnorderedMap<EntityID, scene::GlobalSSBORowRangeLease> rows;
    };
}

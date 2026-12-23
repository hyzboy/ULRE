#include <hgl/render/vulkan/buffer/SharedRangeLeaseManager.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceRuntimeState.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>

namespace hgl::render::vulkan
{
    namespace
    {
        bool DeclarePoolCoverage(Device *device, const ResourceIdentity &identity)
        {
            if (!device || !IsUsableResourceIdentity(identity))
                return false;
            DeviceRuntimeState *attr = device->GetDevAttr();
            if (!attr)
                return false;
            ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
            ResourceUseIndex *index = access.Get();
            return index && index->DeclareFullCoverage(identity);
        }

        void ForgetPoolCoverage(Device *device, const ResourceIdentity &identity)
        {
            if (!device || !IsUsableResourceIdentity(identity))
                return;
            DeviceRuntimeState *attr = device->GetDevAttr();
            if (!attr)
                return;
            ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
            ResourceUseIndex *index = access.Get();
            if (index)
                index->Forget(identity);
        }
    }

    bool SharedRangeLeaseManager::Init(Device *device, SharedRangeProofRegistry *proof)
    {
        if (!proof || !proof->IsReady())
            return false;
        device_ = device;
        proof_ = proof;
        closing_ = false;
        finalized_ = false;
        return true;
    }

    bool SharedRangeLeaseManager::RegisterPool(ArenaRangePool *pool, const AnsiString &debug_name)
    {
        if (!proof_ || finalized_ || !pool || !pool->IsReady())
        {
            MLogErrorF(Vulkan,"[SharedRangeLease] RegisterPool rejected: manager/pool not ready (name={})",
                      debug_name.c_str());
            return false;
        }

        for (int i = 0; i < pools_.GetCount(); ++i)
        {
            if (pools_[i].pool == pool)
                return true;    // 幂等
        }

        Buffer *buffer = pool->GetBuffer();
        GPUBuffer *gpu = pool->GetGPUBuffer();
        if (!buffer || !gpu)
        {
            // host-backed 池没有物理身份，不能进提交证据台账（仅 CPU 分配器测试用途）。
            MLogErrorF(Vulkan,"[SharedRangeLease] RegisterPool rejected host-backed pool: name={}",
                      debug_name.c_str());
            return false;
        }

        PoolRecord record;
        record.pool = pool;
        record.physical_identity = buffer->GetResourceIdentity();
        record.vk_buffer = gpu->GetVkDeviceBuffer();
        record.gpu_base = pool->GetGPUBase();
        record.row_bytes = pool->GetRowBytes();
        if (record.vk_buffer == VK_NULL_HANDLE || !IsUsableResourceIdentity(record.physical_identity))
        {
            MLogErrorF(Vulkan,"[SharedRangeLease] RegisterPool rejected unusable buffer identity: name={}",
                      debug_name.c_str());
            return false;
        }

        record.coverage_declared = DeclarePoolCoverage(device_, record.physical_identity);
        if (!record.coverage_declared && device_)
        {
            MLogErrorF(Vulkan,"[SharedRangeLease] RegisterPool coverage declaration failed: name={}",
                      debug_name.c_str());
            return false;
        }

        pools_.Add(record);
        return true;
    }

    SharedRangeLeaseManager::LeaseRecord *SharedRangeLeaseManager::FindLease(const uint64_t generation)
    {
        if (generation == 0)
            return nullptr;
        for (int i = 0; i < leases_.GetCount(); ++i)
        {
            LeaseRecord &lease = leases_[i];
            if (lease.used && lease.generation == generation)
                return &lease;
        }
        return nullptr;
    }

    bool SharedRangeLeaseManager::RollbackLease(LeaseRecord &lease, const bool clear_bytes)
    {
        PoolRecord &pool = pools_[lease.pool_index];
        if (!pool.pool)
            return false;

        SharedRangeHandle handle = proof_->HandleByGeneration(lease.generation);
        if (lease.published)
        {
            // 已暴露条目不能凭空删除：转退休台账，由证据收敛后 ReclaimConverged 归还。
            if (!proof_->RetireByGeneration(lease.generation))
                return false;
            lease.retiring = true;
            --stats_.published_leases;
            ++stats_.retiring_leases;
            ++stats_.retires;
            return true;
        }

        // 未暴露构建期：台账 Abort + 空间整段原子归还（顺序保证可复用时无残留条目）。
        if (handle.IsValid())
            proof_->Abort(handle);

        const bool released = clear_bytes
            ? pool.pool->ReleaseRangeProven(lease.first, lease.count)
            : pool.pool->ReleaseRange(lease.first, lease.count);
        if (!released)
        {
            MLogErrorF(Vulkan,"[SharedRangeLease] rollback release rejected: first={} count={} generation={}",
                      lease.first, lease.count, lease.generation);
            return false;
        }

        lease.used = false;
        lease.retiring = false;
        return true;
    }

    SharedRangeLease SharedRangeLeaseManager::Acquire(ArenaRangePool *pool,
                                                      const uint32_t count,
                                                      const AnsiString &debug_name)
    {
        SharedRangeLease out;
        if (!proof_ || closing_ || finalized_ || !pool || count == 0)
        {
            ++stats_.acquisition_failures;
            return out;
        }

        int pool_index = -1;
        for (int i = 0; i < pools_.GetCount(); ++i)
        {
            if (pools_[i].pool == pool)
            {
                pool_index = i;
                break;
            }
        }
        if (pool_index < 0)
        {
            MLogErrorF(Vulkan,"[SharedRangeLease] Acquire rejected unregistered pool: name={}", debug_name.c_str());
            ++stats_.acquisition_failures;
            return out;
        }

        const uint32_t first = pool->AcquireRange(count);
        if (first == ArenaRangePool::InvalidRowID)
        {
            ++stats_.exhausted_requests;
            ++stats_.acquisition_failures;
            // 耗尽诊断：总空闲够但连续不够 = 碎片；退休压力 = 等 ReclaimConverged 确证回收。
            MLogErrorF(Vulkan,"[SharedRangeLease] Acquire exhausted: name={} requested={} free_total={} max_contiguous={} retire_pressure={}",
                      debug_name.c_str(), count, pool->GetFreeRowCount(), pool->GetMaxContiguousFree(),
                      stats_.retiring_leases);
            return out;
        }

        PoolRecord &pool_record = pools_[pool_index];
        const VkDeviceSize offset = VkDeviceSize(first) * pool_record.row_bytes;
        const VkDeviceSize size = VkDeviceSize(count) * pool_record.row_bytes;
        uint64_t generation = 0;
        SharedRangeHandle handle = proof_->RegisterWithGeneration(pool_record.vk_buffer,
                                                                  pool_record.physical_identity,
                                                                  pool_record.gpu_base,
                                                                  offset, size, debug_name,
                                                                  generation);
        if (!handle.IsValid() || generation == 0)
        {
            // 未暴露：整段原子回滚（清零后归还）。
            pool->ReleaseRangeProven(first, count);
            ++stats_.acquisition_failures;
            return out;
        }

        LeaseRecord record;
        record.used = true;
        record.pool_index = static_cast<uint32_t>(pool_index);
        record.first = first;
        record.count = count;
        record.generation = generation;
        leases_.Add(record);

        ++stats_.acquisitions;
        ++stats_.building_leases;

        out.pool = pool;
        out.first = first;
        out.count = count;
        out.generation = generation;
        out.handle = handle;
        return out;
    }

    bool SharedRangeLeaseManager::Publish(SharedRangeLease &lease)
    {
        if (!lease.IsValid() || !proof_ || finalized_)
        {
            ++stats_.publish_failures;
            return false;
        }
        LeaseRecord *record = FindLease(lease.generation);
        if (!record || record->published || record->retiring)
        {
            ++stats_.publish_failures;
            return false;
        }

        PoolRecord &pool = pools_[record->pool_index];
        SharedRangeHandle handle = proof_->HandleByGeneration(record->generation);
        if (!handle.IsValid())
        {
            ++stats_.publish_failures;
            return false;
        }
        if (!pool.pool->CommitRange(record->first, record->count) || !proof_->Publish(handle))
        {
            ++stats_.publish_failures;
            // 发布失败按暴露状态回滚：未暴露整段归还；已发放身份转退休台账。
            RollbackLease(*record, true);
            if (!record->used)
                --stats_.building_leases;
            lease = SharedRangeLease();
            return false;
        }

        record->published = true;
        --stats_.building_leases;
        ++stats_.published_leases;
        ++stats_.publishes;
        return true;
    }

    bool SharedRangeLeaseManager::Abort(SharedRangeLease &lease)
    {
        if (!lease.IsValid() || !proof_)
            return false;
        LeaseRecord *record = FindLease(lease.generation);
        if (!record || record->published || record->retiring)
            return false;

        if (!RollbackLease(*record, true))
            return false;

        --stats_.building_leases;
        ++stats_.aborts;
        lease = SharedRangeLease();
        return true;
    }

    bool SharedRangeLeaseManager::Retire(SharedRangeLease &lease)
    {
        if (!lease.IsValid() || !proof_)
            return false;
        LeaseRecord *record = FindLease(lease.generation);
        if (!record || !record->published || record->retiring)
            return false;
        if (!proof_->RetireByGeneration(lease.generation))
            return false;

        record->retiring = true;
        --stats_.published_leases;
        ++stats_.retiring_leases;
        ++stats_.retires;
        lease = SharedRangeLease();
        return true;
    }

    uint32_t SharedRangeLeaseManager::ReclaimConverged()
    {
        stats_.pump_reclaimed_rows = 0;
        if (!proof_ || finalized_)
            return 0;

        for (int i = 0; i < leases_.GetCount();)
        {
            LeaseRecord &lease = leases_[i];
            if (!lease.used || lease.quarantined)
            {
                ++i;
                continue;
            }

            const SharedRangeState state = proof_->QueryState(lease.generation);
            if (state == SharedRangeState::Quarantined)
            {
                if (!lease.quarantined)
                {
                    if (lease.retiring)
                        --stats_.retiring_leases;
                    else if (lease.published)
                        --stats_.published_leases;
                    else
                        --stats_.building_leases;
                    lease.retiring = false;
                    lease.published = false;
                    lease.quarantined = true;
                    ++stats_.quarantined_leases;
                    stats_.quarantined_rows += lease.count;
                    MLogWarningF(Vulkan,"[SharedRangeLease] quarantined range never reused: first={} count={} generation={}",
                                lease.first, lease.count, lease.generation);
                }
                ++i;
                continue;
            }

            if (state != SharedRangeState::NotFound)
            {
                // 对账：持有者未调 Retire 即丢弃句柄时，台账条目已进入退休态。
                if (lease.published && !lease.retiring && state == SharedRangeState::Retiring)
                {
                    lease.retiring = true;
                    --stats_.published_leases;
                    ++stats_.retiring_leases;
                    MLogWarningF(Vulkan,"[SharedRangeLease] published lease dropped without Retire, tracking convergence: first={} count={} generation={}",
                                lease.first, lease.count, lease.generation);
                }
                ++i;    // Retiring：真实提交证据尚未收敛，继续等待（不忙等、不提前回收）
                continue;
            }

            if (lease.published && !lease.retiring)
            {
                // 已发布租约丢弃句柄后，台账 Collect 已确证收敛并移除条目。
                MLogWarningF(Vulkan,"[SharedRangeLease] published lease dropped without Retire, already converged: first={} count={} generation={}",
                            lease.first, lease.count, lease.generation);
            }
            else if (!lease.published && !lease.retiring)
            {
                // 构建期租约被直接丢弃：台账条目随句柄析构即时移除，行区间从未暴露。
                MLogWarningF(Vulkan,"[SharedRangeLease] building lease dropped without Abort, rolling back: first={} count={} generation={}",
                            lease.first, lease.count, lease.generation);
            }

            PoolRecord &pool = pools_[lease.pool_index];
            if (!pool.pool || !pool.pool->ReleaseRangeProven(lease.first, lease.count))
            {
                MLogErrorF(Vulkan,"[SharedRangeLease] reclaim release rejected: first={} count={} generation={}",
                          lease.first, lease.count, lease.generation);
                ++i;
                continue;
            }

            if (lease.retiring)
                --stats_.retiring_leases;
            else if (lease.published)
                --stats_.published_leases;
            else
                --stats_.building_leases;

            stats_.pump_reclaimed_rows += lease.count;
            stats_.recycled_rows += lease.count;
            ++stats_.recycled_leases;
            lease.used = false;
            leases_.Delete(i);
        }

        return static_cast<uint32_t>(stats_.pump_reclaimed_rows);
    }

    void SharedRangeLeaseManager::BeginClose()
    {
        closing_ = true;
    }

    uint32_t SharedRangeLeaseManager::GetOutstandingCount() const
    {
        uint32_t count = 0;
        for (int i = 0; i < leases_.GetCount(); ++i)
            if (leases_[i].used)
                ++count;
        return count;
    }

    void SharedRangeLeaseManager::Finalize(const bool device_lost)
    {
        if (finalized_ || !proof_)
            return;
        finalized_ = true;
        closing_ = true;

        for (int i = 0; i < leases_.GetCount(); ++i)
        {
            LeaseRecord &lease = leases_[i];
            if (!lease.used)
                continue;
            PoolRecord &pool = pools_[lease.pool_index];
            if (!pool.pool)
                continue;

            // 设备静默已证明（或设备丢失终局）：整段强制归还。
            // 设备丢失时不再触碰宿主映射（清零可能访问已失效内存）。
            const bool released = device_lost
                ? pool.pool->ReleaseRange(lease.first, lease.count)
                : pool.pool->ReleaseRangeProven(lease.first, lease.count);
            if (released)
            {
                stats_.forced_finalize_rows += lease.count;
                if (lease.quarantined)
                    --stats_.quarantined_leases;
                else if (lease.retiring)
                    --stats_.retiring_leases;
                else if (lease.published)
                    --stats_.published_leases;
                else
                    --stats_.building_leases;
            }
            else
            {
                MLogErrorF(Vulkan,"[SharedRangeLease] finalize release rejected: first={} count={} generation={}",
                          lease.first, lease.count, lease.generation);
            }
            lease.used = false;
        }
        leases_.Clear();

        // 物理覆盖登记归本管理器：终局后摘除（池缓冲本体的退休仍归池拥有者）。
        if (!device_lost)
        {
            for (int i = 0; i < pools_.GetCount(); ++i)
                if (pools_[i].coverage_declared)
                    ForgetPoolCoverage(device_, pools_[i].physical_identity);
        }
    }

    SharedRangeLeaseStats SharedRangeLeaseManager::GetStats() const
    {
        return stats_;
    }
}//namespace hgl::render::vulkan
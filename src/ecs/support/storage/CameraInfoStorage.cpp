#include <hgl/ecs/support/storage/CameraInfoStorage.h>

#include <hgl/render/vulkan/Device.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include <cstdio>
#include <cstring>



namespace hgl::ecs
{
    bool CameraInfoStorage::Create(::hgl::render::vulkan::Device *device, const std::string &world_name)
    {
        if (pool.GetBuffer())
            return true;   // 已建

        if (!device)
        {
            MLogErrorF(ECSStorage,"[CameraInfoStorage] Create rejected: device is null");
            return false;
        }

        char name_buf[160];
        std::snprintf(name_buf, sizeof(name_buf), "World:%s:CameraInfo", world_name.c_str());
        const AnsiString pool_name(name_buf);

        // 行号完全由调用方算术划分（camera_slot × frame_slot）⇒ reserve_rows = 0，
        // 建后**整块预激活**，CommitRow 的行校验恒成立（写入不会被静默拒绝）。
        // 相机行只走 BDA，不经 recipe ssbo_id ⇒ 传 0。
        if (!pool.Create(device, pool_name, sizeof(::hgl::graph::CameraInfo), kRowCount, 0u, 0u))
        {
            MLogErrorF(ECSStorage,"[CameraInfoStorage] pool creation failed: {} (row_bytes={} rows={})",
                      pool_name.c_str(),
                      static_cast<uint32_t>(sizeof(::hgl::graph::CameraInfo)),
                      kRowCount);
            return false;
        }

        if (!pool.ActivateAllRows())
        {
            MLogErrorF(ECSStorage,"[CameraInfoStorage] ActivateAllRows failed (rows={})", kRowCount);
            Reset();
            return false;
        }

        return true;
    }

    void CameraInfoStorage::Reset()
    {
        pool.Reset();

        // 槽账目随行池一起清空：世界的相机全部失去槽（下次三级解析重新认领）。
        for (uint32_t i = 0; i < kSlotCapacity; ++i)
            slot_owners[i].reset();
    }

    uint32_t CameraInfoStorage::AcquireCameraSlot(const std::shared_ptr<CameraComponent> &owner)
    {
        if (!owner)
        {
            MLogErrorF(ECSStorage,"[CameraInfoStorage] AcquireCameraSlot 拒绝空宿主：槽的宿主必须由 shared_ptr 持有（槽占用期 = 宿主生命期）");
            return INVALID_SLOT;
        }

        // 0 号槽恒留给本世界默认相机（含强制 fallback 相机），不参与分配。
        // 「宿主已死（expired）」= 空闲槽 ⇒ 自然复用，无需任何归还挂钩。
        for (uint32_t slot = kDefaultCameraSlot + 1u; slot < kSlotCapacity; ++slot)
        {
            if (slot_owners[slot].expired())
            {
                slot_owners[slot] = owner;
                return slot;
            }
        }

        MLogErrorF(ECSStorage,"[CameraInfoStorage] 相机槽耗尽：上限 {} 槽（{} 行 / {} 帧槽）——容量不扩容，请检查是否有相机未归还",
                  kSlotCapacity, kRowCount, kFrameSlotCount);
        return INVALID_SLOT;
    }

    bool CameraInfoStorage::BindCameraSlot(const uint32_t slot, const std::shared_ptr<CameraComponent> &owner)
    {
        if (!IsValidSlot(slot) || !owner)
        {
            MLogErrorF(ECSStorage, "[CameraInfoStorage] BindCameraSlot 拒绝：slot={} owner={:p}（0..{} 有效，宿主不得为空）",
                       slot, static_cast<const void *>(owner.get()), kSlotCapacity - 1u);
            return false;
        }

        // 0 号槽唯一：指派即顶替原宿主（默认相机换人 = 一行赋值，不需要任何显式释放）。
        slot_owners[slot] = owner;
        return true;
    }

    bool CameraInfoStorage::ReleaseCameraSlot(const uint32_t slot)
    {
        if (slot == kDefaultCameraSlot || slot >= kSlotCapacity)
        {
            MLogErrorF(ECSStorage,"[CameraInfoStorage] ReleaseCameraSlot 拒绝无效槽：{}（1..{} 有效；0 号槽=默认相机）",
                      slot, kSlotCapacity - 1u);
            return false;
        }

        if (slot_owners[slot].expired())
            return false;   // 宿主已死 / 从未分配：槽早已空出，重复归还不改变账目

        slot_owners[slot].reset();
        return true;
    }

    bool CameraInfoStorage::ReleaseCameraSlot(const CameraComponent *camera)
    {
        if (!camera)
            return false;

        const uint32_t slot = FindSlot(camera);
        if (slot == INVALID_SLOT)
            return false;

        return ReleaseCameraSlot(slot);
    }

    CameraComponent *CameraInfoStorage::GetSlotOwner(const uint32_t slot) const
    {
        if (!IsValidSlot(slot))
            return nullptr;

        return slot_owners[slot].lock().get();
    }

    uint32_t CameraInfoStorage::FindSlot(const CameraComponent *camera) const
    {
        if (!camera)
            return INVALID_SLOT;

        for (uint32_t slot = 0; slot < kSlotCapacity; ++slot)
        {
            if (slot_owners[slot].lock().get() == camera)
                return slot;
        }

        return INVALID_SLOT;
    }

    bool CameraInfoStorage::IsSlotUsed(const uint32_t slot) const
    {
        return IsValidSlot(slot) && !slot_owners[slot].expired();
    }

    bool CameraInfoStorage::WriteCameraRow(const uint32_t camera_slot,
                                           const uint32_t frame_slot,
                                           const ::hgl::graph::CameraInfo &info)
    {
        (void)frame_slot;
        if (camera_slot >= kSlotCapacity)
        {
            MLogErrorF(ECSStorage,"[CameraInfoStorage] WriteCameraRow 越界：camera_slot={}（上限 {}）",
                      camera_slot, kSlotCapacity);
            return false;
        }

        const uint32_t row = CameraRow(camera_slot);

        void *dst = pool.RowCPU(row);
        if (!dst || pool.GetRowBytes() < sizeof(::hgl::graph::CameraInfo))
        {
            MLogErrorF(ECSStorage,"[CameraInfoStorage] WriteCameraRow 取不到行内存：row={}", row);
            return false;
        }

        std::memcpy(dst, &info, sizeof(::hgl::graph::CameraInfo));
        return pool.CommitRow(row);
    }

    const ::hgl::graph::CameraInfo *CameraInfoStorage::GetCameraRow(const uint32_t camera_slot,
                                                             const uint32_t frame_slot) const
    {
        (void)frame_slot;
        if (camera_slot >= kSlotCapacity)
            return nullptr;

        const uint32_t row = CameraRow(camera_slot);

        return static_cast<const ::hgl::graph::CameraInfo *>(pool.RowCPU(row));
    }
}//namespace hgl::ecs

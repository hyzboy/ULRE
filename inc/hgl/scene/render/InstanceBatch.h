#pragma once

#include<hgl/CoreType.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/scene/render/CardShadowProxyContract.h>
#include<hgl/common/RenderOptions.h>
#include<hgl/type/ValueArray.h>
#include<cstdint>

namespace hgl::scene
{
    class BufferManager;

    /// 通用 GPU 批量实例批次。
    ///
    /// CPU 侧持有紧凑 InstanceTransformRow staging（唯一真源）；GPU 侧为每个帧槽
    /// 持有一份独立 storage buffer（Frame-in-flight Ring）。同一帧槽只在其数据版本
    /// 落后时上传，静态批次在全部帧槽各自首传一次后不再重传。
    /// 批次不保存 CPU 生成的 4x4 世界矩阵；变换由 shader 的批次策略求值。
    /// Read-only instance draw source consumed by renderers. CPU-staged batches
    /// populate the direct fields; GPU-only producers may later provide an
    /// indirect buffer/address without exposing staging rows.
    struct InstanceDrawSourceView
    {
        BufferHandle buffer{};
        uint64_t device_address = 0u;
        uint32_t instance_count = 0u;
        BufferHandle indirect_buffer{};
        uint64_t indirect_address = 0u;
        uint64_t indirect_offset = 0u;
        uint32_t indirect_command_count = 0u;
        uint32_t indirect_rows_per_segment = 0u;
        uint32_t row_capacity = 0u;
        uint64_t source_generation = 0u;
        uint32_t draw_version = 0u;
        uint64_t topology_generation = 0u;
        uint64_t frame_serial = 0u;

        bool IsDirectValid() const
        {
            return buffer.IsValid() && device_address != 0u && instance_count != 0u;
        }
        bool HasIndirect() const
        {
            return indirect_buffer.IsValid() && indirect_address != 0u;
        }
        bool IsIndirectValid() const
        {
            return HasIndirect() && buffer.IsValid() && device_address != 0u
                && indirect_offset <= indirect_address
                && indirect_command_count > 0u
                && indirect_rows_per_segment > 0u
                && row_capacity > 0u
                && source_generation != 0u;
        }
    };

    class InstanceBatch
    {
    public:

        static constexpr uint32_t InvalidInstanceIndex = UINT32_MAX;
        // Synchronous single-slot model: BufferManager retirement is not proven
        // to permit overwriting a slot while a previous submission is in flight.
        // Keep 1 until multi-in-flight submission synchronization is implemented;
        // static batches are pinned to slot 0 conceptually, dynamic batches rotate.
        static constexpr uint32_t kGPURingSlotCount = 1u;

    private:

        struct GPUSlot
        {
            BufferHandle buffer{};
            uint32_t uploaded_count = 0u;
            uint64_t uploaded_revision = 0u;
            bool uploaded = false;
        };

        ssbo::InstanceTransformBatchConfig config{};
        uint32_t capacity = 0u;
        ValueArray<ssbo::InstanceTransformRow> rows;
        GPUSlot gpu_slots[kGPURingSlotCount]{};
        uint64_t data_revision = 0u;
        uint64_t generation = 1u;
        render::ShadowOwnerId shadow_owner_id = render::CardShadowOwnerIdAllocator::Allocate();
        /// Parallel to rows: each logical instance receives a unique monotonic
        /// owner on AddInstance and keeps it across SetInstance updates.
        ValueArray<render::ShadowOwnerId> instance_shadow_owner_ids;

        static bool IsValidFrameSlot(const uint32_t frame_slot) noexcept
        {
            return frame_slot < kGPURingSlotCount;
        }

    public:

        InstanceBatch() = default;
        InstanceBatch(const InstanceBatch &) = delete;
        InstanceBatch &operator=(const InstanceBatch &) = delete;
        ~InstanceBatch() = default;

        /// 配置批次模式与容量。非法组合/参考范围/容量返回 false，旧配置保持不变。
        bool Configure(const ssbo::InstanceTransformBatchConfig &in_config,
                       const uint32_t in_capacity)
        {
            if (in_capacity == 0u)
                return false;

            if (ssbo::ValidateInstanceTransformBatch(in_config)
                != ssbo::InstanceTransformModeStatus::Ok)
                return false;

            // 已持有任一帧槽 GPU 缓冲时不能无释放地换配置/容量。
            if (HasGPUResource())
                return false;

            config = in_config;
            capacity = in_capacity;
            rows.Clear();
            rows.Reserve(static_cast<int>(capacity));
            instance_shadow_owner_ids.Clear();
            instance_shadow_owner_ids.Reserve(static_cast<int>(capacity));
            for (GPUSlot &slot : gpu_slots)
                slot = GPUSlot{};
            ++generation;
            ++data_revision;
            return true;
        }

        /// Destructively reset a batch for slot reuse. Callers must release GPU
        /// resources and derived consumer state before calling.
        void Reset()
        {
            config = {};
            capacity = 0u;
            rows.Clear();
            instance_shadow_owner_ids.Clear();
            for (GPUSlot &slot : gpu_slots)
                slot = GPUSlot{};
            shadow_owner_id = render::CardShadowOwnerIdAllocator::Allocate();
            ++generation;
            ++data_revision;
        }

        const ssbo::InstanceTransformBatchConfig &GetConfig() const { return config; }
        /// Stable across Clear/Configure and never reused by another batch.
        render::ShadowOwnerId GetShadowOwnerId() const noexcept { return shadow_owner_id; }
        /// Stable per-instance owner for owner-aware exclusion; out-of-range
        /// indices return the invalid owner id. Survives SetInstance, but a
        /// new logical instance (including one reusing a cleared row) gets a
        /// new identity and never aliases the retired owner.
        render::ShadowOwnerId GetInstanceShadowOwner(const uint32_t index) const noexcept
        {
            return (index < static_cast<uint32_t>(instance_shadow_owner_ids.GetCount()))
                ? instance_shadow_owner_ids.GetData()[index]
                : render::kInvalidShadowOwnerId;
        }
        uint32_t GetCapacity() const { return capacity; }
        uint32_t GetInstanceCount() const { return static_cast<uint32_t>(rows.GetCount()); }
        const ssbo::InstanceTransformRow *GetRows() const { return rows.GetData(); }

        bool IsEmpty() const { return rows.IsEmpty(); }

        /// 新增一个实例；超出容量或固定像素模式下 pixel_size 非正时拒绝。
        uint32_t AddInstance(const ssbo::InstanceTransformRow &row)
        {
            if (capacity == 0u || GetInstanceCount() >= capacity)
                return InvalidInstanceIndex;

            // bit31=Impostor多视角混合；0..10/11..21=副视角层号；22..30=渐变权重。
            if (row.flags != 0u && config.size == ssbo::InstanceSizeMode::FixedPixelSize)
                return InvalidInstanceIndex;

            if (config.size == ssbo::InstanceSizeMode::FixedPixelSize
             && !ssbo::IsValidInstancePixelSize(row))
                return InvalidInstanceIndex;

            const render::ShadowOwnerId instance_owner = render::CardShadowInstanceOwnerAllocator::Allocate();
            if (instance_owner == render::kInvalidShadowOwnerId)
                return InvalidInstanceIndex;

            const int index = rows.Add(row);
            if (index < 0)
                return InvalidInstanceIndex;

            instance_shadow_owner_ids.Add(instance_owner);
            ++data_revision;
            return static_cast<uint32_t>(index);
        }

        /// 修改已存在实例。索引越界或数据非法时不修改、不置脏。
        bool SetInstance(const uint32_t index, const ssbo::InstanceTransformRow &row)
        {
            if (index >= GetInstanceCount())
                return false;

            // flags: bit31 blend, bits0..10 layer1, bits11..21 layer2,
            // bits22..30 crossfade alpha quantization (0 = 1.0).
            if (row.flags != 0u && config.size == ssbo::InstanceSizeMode::FixedPixelSize)
                return false;

            if (config.size == ssbo::InstanceSizeMode::FixedPixelSize
             && !ssbo::IsValidInstancePixelSize(row))
                return false;

            rows.GetData()[index] = row;
            ++data_revision;
            return true;
        }

        const ssbo::InstanceTransformRow *GetInstance(const uint32_t index) const
        {
            return (index < GetInstanceCount()) ? &rows.GetData()[index] : nullptr;
        }

        /// 清空实例（保留容量与 GPU 缓冲；下次上传会写入新数据）。
        void Clear()
        {
            if (rows.IsEmpty())
                return;

            rows.Clear();
            instance_shadow_owner_ids.Clear();
            ++generation;
            ++data_revision;
        }

        /// 返回首个 texture_layer >= layer_count 的实例索引；全部有效返回 InvalidInstanceIndex。
        uint32_t FindInvalidTextureLayer(const uint32_t layer_count) const
        {
            const uint32_t count = GetInstanceCount();
            for (uint32_t i = 0u; i < count; ++i)
            {
                if (rows.GetData()[i].texture_layer >= layer_count)
                    return i;
            }
            return InvalidInstanceIndex;
        }

        uint64_t GetDataRevision() const { return data_revision; }
        uint64_t GetGeneration() const { return generation; }
        uint64_t GetUploadedRevision(const uint32_t frame_slot = 0u) const
        {
            return IsValidFrameSlot(frame_slot) ? gpu_slots[frame_slot].uploaded_revision : 0u;
        }
        uint32_t GetUploadedCount(const uint32_t frame_slot = 0u) const
        {
            return IsValidFrameSlot(frame_slot) ? gpu_slots[frame_slot].uploaded_count : 0u;
        }
        bool NeedsGPUUpload(const uint32_t frame_slot = 0u) const
        {
            if (!IsValidFrameSlot(frame_slot))
                return false;
            const GPUSlot &slot = gpu_slots[frame_slot];
            return !slot.uploaded
                || slot.uploaded_revision != data_revision
                || slot.uploaded_count != GetInstanceCount();
        }
        bool HasGPUResource() const
        {
            for (const GPUSlot &slot : gpu_slots)
                if (slot.buffer.IsValid())
                    return true;
            return false;
        }
        BufferHandle GetGPUBufferHandle(const uint32_t frame_slot = 0u) const
        {
            return IsValidFrameSlot(frame_slot) ? gpu_slots[frame_slot].buffer : BufferHandle{};
        }

        /// 按需创建/更新指定帧槽的 GPU storage buffer（SHADER_DEVICE_ADDRESS + STORAGE）。
        /// frame_slot 由调用方按当前帧槽选择；同一帧槽已是最新数据版本时不做 GPU 写。
        bool UploadToGPU(BufferManager *manager, const char *debug_name = nullptr,
                         const uint32_t frame_slot = 0u);

        /// 释放全部帧槽 GPU 缓冲（CPU staging 保留，之后可再次上传）。
        bool ReleaseGPU(BufferManager *manager, const char *reason = nullptr);

        /// 取得指定帧槽可供 shader BDA 使用的 16B 对齐地址；未上传/空批/失效返回 false。
        bool GetGPUAddress(BufferManager *manager, uint64_t &out_address,
                           const uint32_t frame_slot = 0u) const;

        /// Produce the read-only draw source view for the given frame slot.
        bool GetDrawSource(BufferManager *manager, uint32_t frame_slot,
                           InstanceDrawSourceView &out) const;
    };
}//namespace hgl::scene

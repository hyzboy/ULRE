#include <hgl/ecs/support/transform/TransformReadBinding.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/math/Matrix.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/log/Log.h>
#include <limits>

namespace hgl::ecs
{
    namespace
    {
        constexpr uint32_t kIndexRangeAlign = 16u;
        constexpr uint32_t kIndexEntryBytes = sizeof(uint32_t);

        struct CurrentMatrixView
        {
            TransformAssignmentBuffer *tab = nullptr;
            TransformDataStorage *storage = nullptr;
            ::hgl::render::vulkan::Buffer *buffer = nullptr;
            ::hgl::render::vulkan::GPUBuffer *gpu = nullptr;
            ::hgl::render::vulkan::ResourceIdentity identity{};
            uint64_t address = 0;
            uint64_t bytes = 0;
            uint32_t epoch = 0;
        };

        bool ResolveCurrentMatrixView(ECSContext &world,
                                      CurrentMatrixView &out,
                                      AnsiString &reason)
        {
            out = CurrentMatrixView{};
            auto system = world.GetSystem<TransformSystem>();
            if (!system)
            {
                reason = "transform-system-missing";
                return false;
            }

            TransformAssignmentBuffer *tab = system->GetTransformBuffer();
            if (!tab || !tab->GetTransformDataBuffer())
            {
                reason = "transform-buffer-unready";
                return false;
            }

            ::hgl::render::vulkan::Buffer *buffer = tab->GetTransformDataBuffer();
            ::hgl::render::vulkan::GPUBuffer *gpu = buffer->GetGPUBuffer();
            ::hgl::render::vulkan::Device *device = world.Environment().GetGPUDevice();
            if (!gpu || !device)
            {
                reason = "transform-buffer-gpu-unready";
                return false;
            }

            const ::hgl::render::vulkan::ResourceIdentity identity = buffer->GetResourceIdentity();
            if (!::hgl::render::vulkan::IsUsableResourceIdentity(identity))
            {
                reason = "transform-buffer-identity-invalid";
                return false;
            }

            const uint64_t address = device->GetBufferDeviceAddressAligned16(gpu->GetVkDeviceBuffer());
            const uint64_t bytes = gpu->GetSize();
            if (address == 0 || (address % kIndexRangeAlign) != 0 || bytes < sizeof(::hgl::math::Matrix4f))
            {
                reason = "transform-buffer-address-or-size-invalid";
                return false;
            }

            out.tab = tab;
            out.storage = world.Spatial().Transforms();
            out.buffer = buffer;
            out.gpu = gpu;
            out.identity = identity;
            out.address = address;
            out.bytes = bytes;
            out.epoch = tab->GetFrameEpoch();
            return out.storage != nullptr;
        }

        bool ResolveRowForHandle(ECSContext &world,
                                 const CurrentMatrixView &view,
                                 TransformSystem &system,
                                 const TransformID handle,
                                 const uint32_t expected_generation,
                                 uint32_t &out_row,
                                 uint32_t *out_generation)
        {
            if (!view.storage || !IsValidTransformID(handle) || !view.storage->IsLiveRow(handle))
                return false;

            const uint32_t generation = view.storage->GetGeneration(handle);
            if (generation == 0u || (expected_generation != 0u && generation != expected_generation))
                return false;

            TransformAccessor accessor = world.Spatial().GetTransform(handle);
            if (!accessor.IsValid())
                return false;

            const bool movable = accessor.IsMovable();
            uint32_t slot = INVALID_TRANSFORM_SLOT;
            if (!system.TryGetTransformSlot(handle, movable, slot))
                return false;

            uint32_t row = 0u;
            if (movable)
            {
                if (!view.tab->TryGetDynamicRow(slot, row))
                    return false;
            }
            else
            {
                if (!view.tab->TryGetStaticRow(slot, row))
                    return false;
            }

            if ((static_cast<uint64_t>(row) + 1ull) * sizeof(::hgl::math::Matrix4f) > view.bytes)
                return false;

            out_row = row;
            if (out_generation)
                *out_generation = generation;
            return true;
        }
    }

    ::hgl::render::vulkan::ResourceIdentity TransformReadBinding::GetIndexIdentity() const
    {
        return index_range_.GetResourceIdentity();
    }

    ::hgl::render::vulkan::ResourceIdentity TransformReadBinding::GetIndexPhysicalIdentity() const
    {
        return index_range_.GetPhysicalIdentity();
    }

    bool TransformReadBinding::TryGetIndexRow(const uint32_t absolute_index, uint32_t &out_row) const
    {
        if (!valid_ || absolute_index >= static_cast<uint32_t>(rows_.GetCount()))
            return false;
        out_row = rows_[absolute_index];
        return true;
    }

    bool TransformReadBinding::BindForRecord(ECSContext &world,
                                             ::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                             uint64_t &out_matrix_addr,
                                             uint64_t &out_index_addr) const
    {
        out_matrix_addr = 0;
        out_index_addr = 0;

        if (!valid_ || !cmd || !index_range_.IsValid() || index_range_.IsRetiring())
            return false;

        CurrentMatrixView current;
        AnsiString reason;
        if (!ResolveCurrentMatrixView(world, current, reason))
            return false;

        if (!::hgl::render::vulkan::SameResourceIdentity(current.identity, matrix_identity_)
            || current.epoch != frame_epoch_
            || current.address != matrix_address_
            || current.bytes < matrix_bytes_)
            return false;

        if (!identity_)
        {
            auto system = world.GetSystem<TransformSystem>();
            if (!system || handles_.GetCount() <= 0
                || handles_.GetCount() != handle_generations_.GetCount()
                || rows_.GetCount() != static_cast<int>(index_table_count_))
                return false;

            for (int i = 0; i < handles_.GetCount(); ++i)
            {
                uint32_t row = 0u;
                if (!ResolveRowForHandle(world, current, *system, handles_[i], handle_generations_[i],
                                         row, nullptr))
                    return false;
                if (row != rows_[static_cast<int>(first_instance_) + i])
                    return false;
            }
        }
        else
        {
            if (first_instance_ != 0u || instance_count_ == 0u
                || index_table_count_ != instance_count_
                || rows_.GetCount() != static_cast<int>(instance_count_))
                return false;
            for (int i = 0; i < rows_.GetCount(); ++i)
                if (rows_[i] != kIdentityL2WSlot)
                    return false;
        }

        uint64_t index_addr = 0;
        if (!index_range_.BindBda(cmd,
                                  ::hgl::render::vulkan::ResourceUsage::Read,
                                  0,
                                  index_range_bytes_,
                                  index_addr)
            || index_addr == 0
            || (index_addr % kIndexRangeAlign) != 0)
            return false;

        ::hgl::render::vulkan::ResourceLease matrix_lease;
        const ::hgl::render::vulkan::FrameDiag matrix_diag =
            cmd->RecordResourceUse(matrix_identity_,
                                   ::hgl::render::vulkan::ResourceUsage::Read,
                                   matrix_lease);
        if (!matrix_diag.Ok())
            return false;

        if ((matrix_address_ % kIndexRangeAlign) != 0)
            return false;

        out_matrix_addr = matrix_address_;
        out_index_addr = index_addr;
        return true;
    }

    bool ResolveTransformReadBinding(ECSContext &world,
                                     ::hgl::render::vulkan::BufferRangePool &index_pool,
                                     const TransformID *handles,
                                     const uint32_t handle_count,
                                     const uint32_t first_instance,
                                     const bool allow_identity_default,
                                     TransformReadBinding &out,
                                     AnsiString &out_reason)
    {
        out = TransformReadBinding{};
        out_reason.Clear();

        if (!index_pool.IsReady())
        {
            out_reason = "index-range-pool-unready";
            return false;
        }
        if ((index_pool.GetAlignment() % kIndexRangeAlign) != 0)
        {
            out_reason = "index-range-pool-alignment-invalid";
            return false;
        }

        CurrentMatrixView current;
        if (!ResolveCurrentMatrixView(world, current, out_reason))
            return false;

        auto system = world.GetSystem<TransformSystem>();
        if (!system)
        {
            out_reason = "transform-system-missing";
            return false;
        }

        const bool use_identity = (handles == nullptr || handle_count == 0u);
        uint32_t instance_count = 0u;
        uint32_t table_count = 0u;
        if (use_identity)
        {
            if (!allow_identity_default)
            {
                out_reason = "transform-handle-missing";
                return false;
            }
            if (first_instance != 0u)
            {
                out_reason = "identity-first-instance-not-zero";
                return false;
            }
            instance_count = 1u;
            table_count = 1u;
        }
        else
        {
            if (!handles)
            {
                out_reason = "transform-handles-null";
                return false;
            }
            if (first_instance > (std::numeric_limits<uint32_t>::max)() - handle_count)
            {
                out_reason = "index-table-range-overflow";
                return false;
            }
            instance_count = handle_count;
            table_count = first_instance + handle_count;
        }

        const uint64_t index_bytes = static_cast<uint64_t>(table_count) * kIndexEntryBytes;
        if (table_count == 0u || index_bytes > (std::numeric_limits<uint32_t>::max)())
        {
            out_reason = "index-table-size-invalid";
            return false;
        }

        ValueArray<uint32_t> rows;
        rows.Resize(static_cast<int>(table_count));
        for (uint32_t i = 0u; i < table_count; ++i)
            rows[static_cast<int>(i)] = kIdentityL2WSlot;

        ValueArray<TransformID> resolved_handles;
        ValueArray<uint32_t> resolved_generations;
        if (!use_identity)
        {
            resolved_handles.Reserve(static_cast<int>(handle_count));
            resolved_generations.Reserve(static_cast<int>(handle_count));
            for (uint32_t i = 0u; i < handle_count; ++i)
            {
                uint32_t row = 0u;
                uint32_t generation = 0u;
                if (!ResolveRowForHandle(world, current, *system, handles[i], 0u, row, &generation))
                {
                    out_reason = "transform-handle-not-ready-or-invalid";
                    return false;
                }
                rows[static_cast<int>(first_instance + i)] = row;
                resolved_handles.Add(handles[i]);
                resolved_generations.Add(generation);
            }
        }

        ::hgl::render::vulkan::BufferRangeWriteLease lease =
            index_pool.Acquire(static_cast<VkDeviceSize>(index_bytes), "TransformReadIndexRange");
        if (!lease.IsValid())
        {
            out_reason = "index-range-allocation-failed";
            return false;
        }
        if (!lease.Write(0, rows.GetData(), index_bytes))
        {
            lease.Abort();
            out_reason = "index-range-write-failed";
            return false;
        }

        ::hgl::render::vulkan::BufferRangeHandle committed;
        if (!lease.Commit(committed) || !committed.IsValid())
        {
            out_reason = "index-range-commit-failed";
            return false;
        }

        out.index_range_ = committed;
        out.handles_ = resolved_handles;
        out.handle_generations_ = resolved_generations;
        out.rows_ = rows;
        out.matrix_identity_ = current.identity;
        out.matrix_address_ = current.address;
        out.matrix_bytes_ = current.bytes;
        out.frame_epoch_ = current.epoch;
        out.first_instance_ = first_instance;
        out.instance_count_ = instance_count;
        out.index_table_count_ = table_count;
        out.index_range_bytes_ = static_cast<uint32_t>(index_bytes);
        out.identity_ = use_identity;
        out.valid_ = true;
        return true;
    }

    bool ResolveIdentityTransformReadBinding(ECSContext &world,
                                             ::hgl::render::vulkan::BufferRangePool &index_pool,
                                             const uint32_t instance_count,
                                             TransformReadBinding &out,
                                             AnsiString &out_reason)
    {
        out = TransformReadBinding{};
        out_reason = nullptr;
        if (instance_count == 0u)
        {
            out_reason = "identity-instance-count-zero";
            return false;
        }
        if (!index_pool.IsReady() || (index_pool.GetAlignment() % kIndexRangeAlign) != 0u)
        {
            out_reason = "index-range-pool-alignment-invalid";
            return false;
        }
        CurrentMatrixView current;
        if (!ResolveCurrentMatrixView(world, current, out_reason))
            return false;

        const uint64_t index_bytes = static_cast<uint64_t>(instance_count) * kIndexEntryBytes;
        if (index_bytes > (std::numeric_limits<uint32_t>::max)())
        {
            out_reason = "index-table-size-invalid";
            return false;
        }
        ValueArray<uint32_t> rows;
        rows.Resize(static_cast<int>(instance_count));
        if (rows.GetCount() != static_cast<int>(instance_count))
        {
            out_reason = "index-table-allocation-failed";
            return false;
        }
        for (uint32_t i = 0u; i < instance_count; ++i)
            rows[static_cast<int>(i)] = kIdentityL2WSlot;

        ::hgl::render::vulkan::BufferRangeWriteLease lease =
            index_pool.Acquire(static_cast<VkDeviceSize>(index_bytes), "TransformReadIdentityRange");
        if (!lease.IsValid())
        {
            out_reason = "index-range-allocation-failed";
            return false;
        }
        if (!lease.Write(0, rows.GetData(), index_bytes))
        {
            lease.Abort();
            out_reason = "index-range-write-failed";
            return false;
        }
        ::hgl::render::vulkan::BufferRangeHandle committed;
        if (!lease.Commit(committed) || !committed.IsValid())
        {
            out_reason = "index-range-commit-failed";
            return false;
        }
        out.index_range_ = committed;
        out.rows_ = rows;
        out.matrix_identity_ = current.identity;
        out.matrix_address_ = current.address;
        out.matrix_bytes_ = current.bytes;
        out.frame_epoch_ = current.epoch;
        out.first_instance_ = 0u;
        out.instance_count_ = instance_count;
        out.index_table_count_ = instance_count;
        out.index_range_bytes_ = static_cast<uint32_t>(index_bytes);
        out.identity_ = true;
        out.valid_ = true;
        return true;
    }
}

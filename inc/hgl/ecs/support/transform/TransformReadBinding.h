#pragma once

#include <hgl/ecs/support/transform/TransformID.h>
#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/render/vulkan/buffer/BufferRangePool.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::ecs
{
    class ECSContext;

    /// Immutable uint index range plus the current world's borrowed L2W matrix view.
    ///
    /// The index range is owned by a BufferRangePool (each range has a logical
    /// identity and a physical block dependency).  The matrix buffer is only
    /// borrowed: binding registers a Read use on it and never closes world
    /// matrix admission or retires the world's TransformAssignmentBuffer.
    class TransformReadBinding
    {
    public:
        bool IsValid() const { return valid_; }
        bool IsIdentity() const { return identity_; }
        uint32_t GetFirstInstance() const { return first_instance_; }
        uint32_t GetInstanceCount() const { return instance_count_; }
        uint32_t GetIndexTableCount() const { return index_table_count_; }
        uint32_t GetIndexRangeBytes() const { return index_range_bytes_; }
        uint32_t GetFrameEpoch() const { return frame_epoch_; }
        ::hgl::render::vulkan::ResourceIdentity GetIndexIdentity() const;
        ::hgl::render::vulkan::ResourceIdentity GetIndexPhysicalIdentity() const;
        ::hgl::render::vulkan::ResourceIdentity GetMatrixIdentity() const { return matrix_identity_; }
        uint64_t GetMatrixAddress() const { return matrix_address_; }

        /// Row stored at an absolute index in [0, index_table_count).
        bool TryGetIndexRow(uint32_t absolute_index, uint32_t &out_row) const;

        /// Register the index range (logical + physical dependency) and the borrowed
        /// matrix buffer Read use on this command, after revalidating the world's
        /// current matrix buffer generation, frame epoch and every bound transform row.
        /// Returns false with outputs zeroed on any stale/invalid/refused condition;
        /// callers must refuse the draw rather than reuse a previous frame slot.
        bool BindForRecord(ECSContext &world,
                           ::hgl::render::vulkan::RenderCmdBuffer *cmd,
                           uint64_t &out_matrix_addr,
                           uint64_t &out_index_addr) const;

    private:
        friend bool ResolveTransformReadBinding(ECSContext &world,
                                                ::hgl::render::vulkan::BufferRangePool &index_pool,
                                                const TransformID *handles,
                                                uint32_t handle_count,
                                                uint32_t first_instance,
                                                bool allow_identity_default,
                                                TransformReadBinding &out,
                                                AnsiString &out_reason);
        friend bool ResolveIdentityTransformReadBinding(ECSContext &world,
                                                        ::hgl::render::vulkan::BufferRangePool &index_pool,
                                                        uint32_t instance_count,
                                                        TransformReadBinding &out,
                                                        AnsiString &out_reason);

        ::hgl::render::vulkan::BufferRangeHandle index_range_;
        ValueArray<TransformID> handles_;
        ValueArray<uint32_t> handle_generations_;
        ValueArray<uint32_t> rows_;
        ::hgl::render::vulkan::ResourceIdentity matrix_identity_{};
        uint64_t matrix_address_ = 0;
        uint64_t matrix_bytes_ = 0;
        uint32_t frame_epoch_ = 0;
        uint32_t first_instance_ = 0;
        uint32_t instance_count_ = 0;
        uint32_t index_table_count_ = 0;
        uint32_t index_range_bytes_ = 0;
        bool identity_ = false;
        bool valid_ = false;
    };

    /// Resolve a fresh immutable index range for the current world frame.
    ///
    /// handles==nullptr (or handle_count==0) is accepted only when
    /// allow_identity_default is true; it produces the single identity row 0 at
    /// first_instance==0 (dynamic mesh 0+1).  Every non-identity handle must be a
    /// live transform known to the world's TransformSystem; missing readiness is
    /// rejected rather than silently mapped to identity.  first_instance entries
    /// before the supplied handles are filled with row 0 so the GPU table covers
    /// [0, first_instance + handle_count), matching gl_InstanceIndex.
    bool ResolveTransformReadBinding(ECSContext &world,
                                     ::hgl::render::vulkan::BufferRangePool &index_pool,
                                     const TransformID *handles,
                                     uint32_t handle_count,
                                     uint32_t first_instance,
                                     bool allow_identity_default,
                                     TransformReadBinding &out,
                                     AnsiString &out_reason);

    bool ResolveIdentityTransformReadBinding(ECSContext &world,
                                             ::hgl::render::vulkan::BufferRangePool &index_pool,
                                             uint32_t instance_count,
                                             TransformReadBinding &out,
                                             AnsiString &out_reason);
}

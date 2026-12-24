#pragma once

#include <hgl/ecs/support/spline/SplineRenderCandidate.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include <hgl/render/vulkan/buffer/BufferRangePool.h>
#include <hgl/math/Vector.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/String.h>

namespace hgl::ecs
{
    class ECSContext;
    class TransformReadBinding;

    constexpr uint32_t kSplineBatchDrawPassColor = 0u;
    constexpr uint32_t kSplineBatchDrawPassShadow = 1u;
    constexpr uint32_t kSplineBatchDrawPassCount = 2u;
    constexpr uint32_t kSplineBatchDrawFrameSlotCount = 2u;
    constexpr uint32_t kSplineBatchDrawIndicesPerGroup = 192u;

    /// Explicitly supplied strong lease pair for one unique resident curve.
    /// The handles keep both pool ranges' admission open while the draw is prepared.
    struct SplineBatchDrawLeasePair
    {
        hgl::render::vulkan::SharedRangeLease curve_lease;
        hgl::render::vulkan::SharedRangeLease section_lease;
    };

    /// Actual source-geometry and per-pass program metadata used to validate a batch.
    struct SplineBatchDrawPassProgram
    {
        uint32_t program_key = 0u;
        uint32_t mesh_workgroup_size[3] = { 0u, 0u, 0u };
        uint32_t task_workgroup_size[3] = { 0u, 0u, 0u };
        bool has_task_shader = false;
    };

    struct SplineBatchDrawSourceContract
    {
        uint32_t geometry_id = 0u;
        uint32_t geometry_generation = 0u;
        const hgl::render::vulkan::BufferOwner *vertex_buffer = nullptr;
        const hgl::render::vulkan::BufferOwner *index_buffer = nullptr;
        uint32_t vertex_count = 0u;
        uint32_t vertex_stride = 0u;
        uint32_t index_first = 0u;
        uint32_t index_count = 0u;
        uint32_t topology = 0u;
        uint32_t vertex_layout = 0u;
        uint32_t material_key = 0u;
        float range_start = 0.0f;
        float range_end = 1.0f;
        hgl::curve::SplineForwardAxis forward_axis = hgl::curve::SplineForwardAxis::Y;
        hgl::math::Vector3f bounds_min{};
        hgl::math::Vector3f bounds_max{};
        SplineBatchDrawPassProgram passes[kSplineBatchDrawPassCount];
    };

    struct SplineBatchDrawPassBinding
    {
        uint32_t pass_index = 0u;
        uint32_t frame_slot = 0u;
        uint32_t geometry_id = 0u;
        uint32_t geometry_generation = 0u;
        uint32_t topology = 0u;
        uint32_t vertex_layout = 0u;
        uint32_t material_key = 0u;
        SplineBatchDrawPassProgram program;
        uint32_t first_instance = 0u;
        const TransformReadBinding *transform_binding = nullptr;
        hgl::render::vulkan::Buffer *mesh_draw_params = nullptr;
        hgl::render::vulkan::Buffer *material_instance_rows = nullptr;
        hgl::render::vulkan::Buffer *material_data = nullptr;
        hgl::render::vulkan::Buffer *material_texture_rows = nullptr;
        uint32_t material_row_base = 0u;
        uint32_t material_row_count = 0u;
        uint64_t texture_reference_base_addr = 0u;
        hgl::render::vulkan::ResourceIdentity program_identity{};
    };

    /// Fully validated executable reference handed to the draw sink only after every
    /// required resource use has been registered on the command buffer.
    struct SplineBatchDrawExecutable
    {
        hgl::render::vulkan::RenderCmdBuffer *cmd = nullptr;
        uint32_t pass_index = 0u;
        uint32_t frame_slot = 0u;
        uint32_t first_instance = 0u;
        uint32_t instance_count = 0u;
        uint32_t group_count_x = 0u;
        uint32_t group_count_y = 0u;
        uint32_t group_count_z = 1u;
        uint32_t geometry_id = 0u;
        uint32_t geometry_generation = 0u;
        uint32_t topology = 0u;
        uint32_t vertex_layout = 0u;
        uint32_t material_key = 0u;
        uint32_t program_key = 0u;
        hgl::render::vulkan::ResourceIdentity program_identity{};
        uint64_t l2w_address = 0u;
        uint64_t l2w_index_address = 0u;
        uint64_t batch_table_address = 0u;
        uint64_t batch_instance_table_address = 0u;
        uint64_t curve_pool_base_address = 0u;
        uint64_t section_pool_base_address = 0u;
        uint64_t material_instance_rows_address = 0u;
        VkDeviceSize material_instance_rows_offset = 0u;
        uint64_t material_data_address = 0u;
        uint64_t texture_reference_base_address = 0u;
        hgl::render::vulkan::Buffer *mesh_draw_params = nullptr;
        hgl::render::vulkan::Buffer *material_instance_rows = nullptr;
        hgl::render::vulkan::Buffer *material_data = nullptr;
        hgl::render::vulkan::Buffer *material_texture_rows = nullptr;
        hgl::render::vulkan::Buffer *command_buffer = nullptr;
        hgl::render::vulkan::Buffer *task_buffer = nullptr;
        hgl::render::vulkan::Buffer *draw_count_buffer = nullptr;
        uint32_t draw_count = 1u;
    };

    /// Receives an already validated and use-registered indirect draw. Production
    /// joins this with actual pipeline/root binding and DrawMeshTasksIndirectCount;
    /// isolated tests use it as the executable-draw sink.
    class SplineBatchDrawSink
    {
    public:
        virtual ~SplineBatchDrawSink() = default;
        virtual bool EmitIndirectDraw(const SplineBatchDrawExecutable &executable) = 0;
    };

    /// Managed batch table + indirect command assembly for the new Spline ABI.
    /// Internal capability only: not registered in any production render list.
    class SplineRenderBatchDraw final
    {
    public:
        SplineRenderBatchDraw() = default;
        ~SplineRenderBatchDraw();

        SplineRenderBatchDraw(const SplineRenderBatchDraw &) = delete;
        SplineRenderBatchDraw &operator=(const SplineRenderBatchDraw &) = delete;

        bool Prepare(hgl::render::vulkan::Device *device,
                     const SplineRenderCandidate &candidate,
                     const hgl::ManagedArray<SplineBatchDrawLeasePair> &lease_pairs,
                     const SplineBatchDrawSourceContract &source,
                     const char **out_reason = nullptr);

        bool RecordPass(ECSContext &world,
                        hgl::render::vulkan::RenderCmdBuffer *cmd,
                        const SplineBatchDrawPassBinding &pass,
                        SplineBatchDrawSink &sink,
                        SplineBatchDrawExecutable *out_executable = nullptr,
                        const char **out_reason = nullptr);

        /// Caller must provide quiescent proof (or device loss) for proof_all.
        bool Shutdown(bool proof_all);
        /// True once every use of this batch's owned resources has converged.
        bool CanRelease() const;

        bool IsPrepared() const { return prepared_; }
        uint32_t GetInstanceCount() const { return instance_count_; }
        uint32_t GetUniqueCurveCount() const { return static_cast<uint32_t>(leases_.GetCount()); }
        uint32_t GetGroupCountX() const { return group_count_x_; }
        uint32_t GetGroupCountY() const { return group_count_y_; }
        uint32_t GetGroupCountZ() const { return group_count_z_; }
        uint32_t GetBatchTableByteSize() const { return batch_table_bytes_; }

    private:
        struct SlotBuffers
        {
            hgl::render::vulkan::Buffer *command_buffer = nullptr;
            hgl::render::vulkan::Buffer *task_buffer = nullptr;
        };

        bool ValidateSource(const SplineRenderCandidate &candidate,
                            const hgl::ManagedArray<SplineBatchDrawLeasePair> &lease_pairs,
                            const SplineBatchDrawSourceContract &source,
                            const char **out_reason) const;
        bool ValidateDispatchLimits(const SplineBatchDrawSourceContract &source,
                                    const uint32_t group_x,
                                    const uint32_t group_y,
                                    const uint32_t group_z,
                                    const char **out_reason) const;
        bool EnsureSlotBuffers(uint32_t slot, const char **out_reason);
        bool AllocateBatchTable(const SplineRenderCandidate &candidate, const char **out_reason);
        bool RecordReadUse(hgl::render::vulkan::RenderCmdBuffer *cmd,
                           const hgl::render::vulkan::ResourceIdentity &identity,
                           const char *what,
                           const char **out_reason) const;
        bool ReleaseResources(bool proof_all);

        hgl::render::vulkan::Device *device_ = nullptr;
        hgl::render::vulkan::BufferRangePool batch_table_pool_;
        hgl::render::vulkan::BufferRangeHandle batch_table_;
        uint32_t batch_table_bytes_ = 0u;
        hgl::render::vulkan::Buffer *draw_count_buffer_ = nullptr;
        SlotBuffers slots_[kSplineBatchDrawPassCount * kSplineBatchDrawFrameSlotCount];
        hgl::ManagedArray<SplineBatchDrawLeasePair> leases_;
        SplineBatchDrawSourceContract source_{};
        uint64_t curve_pool_base_ = 0u;
        uint64_t section_pool_base_ = 0u;
        uint32_t instance_count_ = 0u;
        uint32_t group_count_x_ = 0u;
        uint32_t group_count_y_ = 0u;
        uint32_t group_count_z_ = 1u;
        bool prepared_ = false;
    };
}

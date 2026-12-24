#pragma once

#include <hgl/core/ResourceHandle.h>
#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::scene
{
    class GraphicsContext;

    inline constexpr uint32_t kManagedModelMatrixLayoutRowMajor4x4 = 1u;

    /// Internal publication handle. Fields are private so callers cannot mint a
    /// trusted source from loosely related values; only the registry issues it.
    class ManagedDeviceMatrixPublication
    {
        friend class ManagedDeviceMatrixSourceRegistry;
        uint64_t registry_instance_ = 0u;
        uint32_t slot_ = UINT32_MAX;
        uint32_t generation_ = 0u;

    public:
        ManagedDeviceMatrixPublication() = default;
        bool IsIssued() const
        {
            return registry_instance_ != 0u && slot_ != UINT32_MAX && generation_ != 0u;
        }
    };

    /// Input to the management-side publisher. The producer token must be a real
    /// successful submission from this device and is bound to the immutable source.
    struct ManagedDeviceMatrixSourceRequest
    {
        BufferHandle buffer{};
        uint64_t byte_offset = 0u;
        uint32_t instance_count = 0u;
        uint32_t layout_version = kManagedModelMatrixLayoutRowMajor4x4;
        uint64_t topology_generation = 0u;
        hgl::render::vulkan::GpuSubmissionToken producer_completion{};
    };

    struct ResolvedManagedDeviceMatrixSource
    {
        bool valid = false;
        BufferHandle buffer{};
        hgl::render::vulkan::ResourceIdentity buffer_identity{};
        uint64_t byte_offset = 0u;
        uint64_t device_address = 0u;
        uint32_t instance_count = 0u;
        uint32_t layout_version = 0u;
        uint64_t topology_generation = 0u;
        hgl::render::vulkan::GpuSubmissionToken producer_completion{};
    };

    /// Device-context service that issues and resolves opaque GPU matrix source
    /// identities. It validates the live buffer, range, layout, identity and
    /// device submission provenance on every resolve. CPU-authored arrays never
    /// enter this registry.
    class ManagedDeviceMatrixSourceRegistry final
    {
    public:
        bool Init(GraphicsContext *graphics);
        bool IsReady() const { return graphics_ != nullptr; }
        void Reset();

        bool Publish(const ManagedDeviceMatrixSourceRequest &request,
                     ManagedDeviceMatrixPublication &out,
                     const char **out_reason = nullptr);
        bool Resolve(const ManagedDeviceMatrixPublication &publication,
                     ResolvedManagedDeviceMatrixSource &out,
                     const char **out_reason = nullptr) const;
        bool Retire(const ManagedDeviceMatrixPublication &publication);

    private:
        struct Record
        {
            bool used = false;
            bool published = false;
            uint32_t generation = 0u;
            BufferHandle buffer{};
            hgl::render::vulkan::ResourceIdentity identity{};
            uint64_t byte_offset = 0u;
            uint64_t buffer_size = 0u;
            uint32_t instance_count = 0u;
            uint32_t layout_version = 0u;
            uint64_t topology_generation = 0u;
            hgl::render::vulkan::GpuSubmissionToken producer_completion{};
        };

        GraphicsContext *graphics_ = nullptr;
        uint64_t instance_id_ = 0u;
        hgl::ValueArray<Record> records_;
    };
}

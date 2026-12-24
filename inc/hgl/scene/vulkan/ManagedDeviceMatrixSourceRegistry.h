#pragma once

#include <hgl/core/ResourceHandle.h>
#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/VkFwd.h>
#include <hgl/type/Smart.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::scene
{
    class GraphicsContext;

    inline constexpr uint32_t kManagedModelMatrixLayoutRowMajor4x4 = 1u;
    inline constexpr uint32_t kManagedModelMatrixPassColor = 0u;
    inline constexpr uint32_t kManagedModelMatrixPassShadow = 1u;
    inline constexpr uint32_t kManagedModelMatrixPassCount = 2u;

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
        /// The producer command buffer must carry a registered Write use of
        /// `buffer` bound to producer_completion. A structural token or an
        /// unrelated command is not sufficient write evidence.
        hgl::render::vulkan::CommandBuffer *producer_command = nullptr;
        /// Optional timeline signal included in the producer submission. When
        /// present its committed value must equal producer_signal_value; cross
        /// queue consumers must wait this value before reading the buffer.
        hgl::render::vulkan::Semaphore *producer_signal = nullptr;
        uint64_t producer_signal_value = 0u;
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
        uint64_t producer_queue_instance = 0u;
        hgl::render::vulkan::Semaphore *producer_semaphore = nullptr;
        uint64_t producer_semaphore_value = 0u;
        bool same_queue = false;
        bool requires_cross_queue_wait = false;
    };

    /// Per-pass read claim. It keeps a publication alive until the consumer's
    /// real submission token proves completion; Retire refuses while any claim
    /// is open or in flight.
    struct ManagedDeviceMatrixReadClaim
    {
        uint64_t registry_instance = 0u;
        uint32_t slot = UINT32_MAX;
        uint32_t generation = 0u;
        uint32_t pass_index = UINT32_MAX;
        uint32_t claim_generation = 0u;

        bool IsIssued() const
        {
            return registry_instance != 0u && slot != UINT32_MAX && generation != 0u
                && pass_index < kManagedModelMatrixPassCount && claim_generation != 0u;
        }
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
        /// Resolves a publication for a specific render pass and opens read
        /// evidence. Consumer queue identity decides whether a cross-queue wait
        /// semaphore is required. CompleteRead attaches the real consumer
        /// submission token; CancelRead is only legal for deterministic
        /// not-submitted work.
        bool AcquireRead(const ManagedDeviceMatrixPublication &publication,
                         uint32_t pass_index,
                         hgl::render::vulkan::Queue *consumer_queue,
                         ResolvedManagedDeviceMatrixSource &out,
                         ManagedDeviceMatrixReadClaim &out_claim,
                         const char **out_reason = nullptr);
        bool CompleteRead(const ManagedDeviceMatrixReadClaim &claim,
                          const hgl::render::vulkan::GpuSubmissionToken &consumer_completion,
                          const char **out_reason = nullptr);
        bool CancelRead(const ManagedDeviceMatrixReadClaim &claim,
                        const char **out_reason = nullptr);
        bool Retire(const ManagedDeviceMatrixPublication &publication);
        /// Managed CPU -> GPU matrix upload. The copy is recorded on a real
        /// command buffer with a Write use on the target buffer, submitted with
        /// a committed timeline signal, and only published after a real token
        /// is bound. Returns after bounded completion proof; the target buffer
        /// handle remains caller-owned.
        bool UploadCpuMatrices(const BufferHandle &buffer,
                               uint64_t byte_offset,
                               const void *data,
                               uint32_t instance_count,
                               uint64_t topology_generation,
                               ManagedDeviceMatrixPublication &out,
                               const char **out_reason = nullptr);

    private:
        struct ReadSlot
        {
            bool active = false;
            bool completion_attached = false;
            uint32_t claim_generation = 0u;
            uint64_t consumer_queue_instance = 0u;
            hgl::render::vulkan::GpuSubmissionToken consumer_completion{};
        };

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
            hgl::render::vulkan::Semaphore *producer_signal = nullptr;
            uint64_t producer_signal_value = 0u;
            ReadSlot reads[kManagedModelMatrixPassCount];
        };

        GraphicsContext *graphics_ = nullptr;
        uint64_t instance_id_ = 0u;
        hgl::ValueArray<Record> records_;
        hgl::render::vulkan::Queue *upload_queue_ = nullptr;
        hgl::render::vulkan::Semaphore *upload_signal_ = nullptr;
        hgl::AutoDelete<hgl::render::vulkan::Queue> upload_queue_owner_;
        hgl::AutoDelete<hgl::render::vulkan::Semaphore> upload_signal_owner_;
    };
}

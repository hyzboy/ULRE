#pragma once

#include <hgl/mtl/contract/WaveRibbonContract.h>
#include <hgl/render/vulkan/buffer/BufferRangePool.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

namespace hgl::ecs
{
    /// Managed per-object dynamic parameter blocks (sc-dparam).
    ///
    /// Each object owns one immutable 32-byte WaveRibbonParameterBlock range per
    /// version. A phase/parameter change allocates and commits a fresh range; the
    /// previous range is closed for new admission and recycled only after all
    /// recorded/submitted command uses converge. Registration of a command use is
    /// done explicitly through BindForRecord before any executable reference.
    class DynamicParameterBlockStore final
    {
    public:
        DynamicParameterBlockStore() = default;
        ~DynamicParameterBlockStore();

        DynamicParameterBlockStore(const DynamicParameterBlockStore &) = delete;
        DynamicParameterBlockStore &operator=(const DynamicParameterBlockStore &) = delete;

        bool Init(::hgl::render::vulkan::Device *device,
                  const ::hgl::render::vulkan::BufferRangePoolConfig &config,
                  const AnsiString &name = "DynamicParameterBlockPool");
        bool IsReady() const { return pool_.IsReady(); }

        /// Create/update one object's immutable parameter block. Identical bytes
        /// do not create a new version. Failure preserves the previous version.
        bool SetBlock(uint64_t object_id,
                      const mtl::contract::WaveRibbonParameterBlock &block,
                      const char **out_reason = nullptr);

        /// Update phase while preserving the standard material row prefix.
        /// A paused object keeps its value and version unchanged.
        bool SetPhase(uint64_t object_id, float phase, const char **out_reason = nullptr);

        /// Pause/resume only affects subsequent phase advance requests; the
        /// stored parameter value and version stay unchanged.
        bool SetPaused(uint64_t object_id, bool paused);
        bool IsPaused(uint64_t object_id) const;

        bool GetBlock(uint64_t object_id, mtl::contract::WaveRibbonParameterBlock &out) const;
        uint64_t GetVersion(uint64_t object_id) const;

        /// Current published strong handle (keeps the range alive while held).
        ::hgl::render::vulkan::BufferRangeHandle GetCurrentHandle(uint64_t object_id) const;

        /// Record a read use of the current immutable block and return its GPU BDA.
        bool BindForRecord(uint64_t object_id,
                           ::hgl::render::vulkan::RenderCmdBuffer *cmd,
                           uint64_t &out_device_address) const;

        bool RemoveObject(uint64_t object_id);
        void Collect();
        bool Shutdown(bool proof_all = false);
        ::hgl::render::vulkan::BufferRangePoolStats GetPoolStats() const { return pool_.GetStats(); }

    private:
        struct ObjectState
        {
            uint64_t object_id = 0u;
            uint64_t version = 0u;
            bool paused = false;
            mtl::contract::WaveRibbonParameterBlock block{};
            ::hgl::render::vulkan::BufferRangeHandle handle;
        };

        ObjectState *Find(uint64_t object_id) const;

        ::hgl::render::vulkan::BufferRangePool pool_;
        hgl::ValueArray<ObjectState *> objects_;
    };
}

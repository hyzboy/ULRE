#pragma once

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <hgl/type/String.h>

namespace hgl::scene
{
    class GlobalSSBOBufferRegistry;
}

namespace hgl::app
{
    class WorkObject;
}

namespace hgl::mtl
{
    class MaterialDataBlockRegistry;

    /// 受管材质数据行绑定的结论。`Ok` 以外都表示没有可用的行绑定。
    enum class MaterialDataRowBindingStatus : uint8
    {
        Unbound = 0,
        Ok,
        InvalidUri,
        RegistryUnavailable,
        PoolUnavailable,
        LoadFailed,
        BlockFailed,
        ShareRejected,
        UploadFailed,
        RowOutOfRange,
    };

    const char *GetMaterialDataRowBindingStatusName(MaterialDataRowBindingStatus status) noexcept;

    /**
     * 一份受管的材质数据行绑定。
     *
     * 与裸 `GlobalSSBOBinding` 的区别：这里同时持有数据块的代际身份与消费者份额，
     * 行校验、整块幂等上传与失败原因都在取得绑定时完成。份额随对象析构归还，
     * 因此持有者不必手工调用 `GetOrLoadURIHandle` / `AcquireShare` / `Upload` /
     * `Resolve`，也不会因为漏还而挡住数据块退休。
     *
     * 不可拷贝；移动会把归还义务完整转交给目标。`Reset()` 释放绑定（幂等）。
     */
    class MaterialDataRowBinding
    {
    public:

        static constexpr uint32 InvalidRowIndex = 0xFFFFFFFFu;

    private:

        MaterialDataHandle block_handle;
        ResourceHolderShare<MaterialDataTag> block_share;
        scene::GlobalSSBOBinding binding{};
        uint32 row_index = InvalidRowIndex;
        uint32 row_count = 0;
        MaterialDataRowBindingStatus status = MaterialDataRowBindingStatus::Unbound;
        AnsiString failure_reason;

        void Fail(MaterialDataRowBindingStatus in_status, const char *reason);
        void MoveFrom(MaterialDataRowBinding &other);

        friend class MaterialDataBlockRegistry;
        friend class ::hgl::app::WorkObject;
        friend struct MaterialDataRowBindingTestAccess;

    public:

        MaterialDataRowBinding() = default;
        ~MaterialDataRowBinding() { Reset(); }

        MaterialDataRowBinding(const MaterialDataRowBinding &) = delete;
        MaterialDataRowBinding &operator=(const MaterialDataRowBinding &) = delete;

        MaterialDataRowBinding(MaterialDataRowBinding &&other) noexcept { MoveFrom(other); }
        MaterialDataRowBinding &operator=(MaterialDataRowBinding &&other) noexcept
        {
            if (this != &other)
            {
                Reset();
                MoveFrom(other);
            }
            return *this;
        }

        /// 行绑定是否可用（身份、份额与具体行绑定三者同时成立）。
        bool IsValid() const noexcept
        {
            return status == MaterialDataRowBindingStatus::Ok
                && block_handle.IsValid()
                && block_share.IsValid()
                && binding.IsValid();
        }

        explicit operator bool() const noexcept { return IsValid(); }

        /// 具体行的全局 SSBO 绑定（只在 `IsValid()` 为真时有效）。
        const scene::GlobalSSBOBinding &GetBinding() const noexcept { return binding; }

        /// 数据块代际身份（跨帧持有请用本句柄，不要外存裸指针）。
        const MaterialDataHandle &GetBlockHandle() const noexcept { return block_handle; }

        uint32 GetRowIndex() const noexcept { return row_index; }
        uint32 GetRowCount() const noexcept { return row_count; }

        MaterialDataRowBindingStatus GetStatus() const noexcept { return status; }
        const AnsiString &GetFailureReason() const noexcept { return failure_reason; }
        bool HasFailure() const noexcept
        {
            return status != MaterialDataRowBindingStatus::Unbound
                && status != MaterialDataRowBindingStatus::Ok;
        }

        /// 释放消费者份额并清空绑定（幂等；析构自动调用）。
        void Reset() noexcept
        {
            if (block_share.IsValid())
                block_share.Release();

            block_share = ResourceHolderShare<MaterialDataTag>();
            block_handle = MaterialDataHandle();
            binding = {};
            row_index = InvalidRowIndex;
            row_count = 0;
            status = MaterialDataRowBindingStatus::Unbound;
            failure_reason.Clear();
        }
    };
}//namespace hgl::mtl

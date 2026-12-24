#pragma once

#include <hgl/CoreType.h>
#include <hgl/type/String.h>
#include <hgl/type/Smart.h>
#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/render/vulkan/VKFrameSubmission.h>
#include <hgl/render/vulkan/VkContractAliases.h>
#include <hgl/render/vulkan/VK.h>

namespace hgl::render::vulkan
{
    class Device;
    class RenderCmdBuffer;
    class BufferRangePool;
    struct BufferRangePoolCore;
    struct BufferRangeControl;

    struct BufferRangePoolConfig
    {
        /// 首块显存大小。0 表示使用 16 MiB 默认值。
        VkDeviceSize initial_block_bytes = 16ull * 1024ull * 1024ull;
        /// Pool 所有 Block 的总字节上限；0 表示不设硬上限（仍按 initial 增长）。
        VkDeviceSize max_total_bytes = 0;
        /// 同时存在的活跃/退休 Range 上限；0 表示默认 4096。
        uint32_t max_ranges = 4096;
        /// 申请一个 Block 时额外使用的最小对齐（设备对齐与 nonCoherentAtomSize 会自动取最大值）。
        VkDeviceSize alignment = 16;
    };

    struct BufferRangePoolStats
    {
        uint32_t block_count = 0;
        uint32_t active_ranges = 0;
        uint32_t building_ranges = 0;
        uint32_t retiring_ranges = 0;
        uint32_t blocked_retire_ranges = 0;
        uint64_t total_bytes = 0;
        uint64_t allocated_bytes = 0;
        uint64_t free_bytes = 0;
        uint64_t allocations = 0;
        uint64_t published_ranges = 0;
        uint64_t retired_ranges = 0;
        uint64_t recycled_ranges = 0;
        uint64_t block_creations = 0;
        uint64_t allocation_failures = 0;
        uint64_t retire_blocked_checks = 0;
    };

    /**
     * 一个已发布、可跨帧持有的 Range 强句柄。
     *
     * 句柄存活期间对应 Range 不会被 Pool 复用。调用 Retire() 或释放全部句柄副本后，
     * Range 关闭新用途准入；只有 ResourceUseIndex 证明用途已收敛（或池关闭期已证明
     * 设备静默/丢失）后才回到空闲表。
     */
    class BufferRangeHandle
    {
        friend class BufferRangePool;
        friend class BufferRangeWriteLease;
        friend struct BufferRangePoolCore;

        hgl::SharedPtr<BufferRangeControl> control_;

    public:
        BufferRangeHandle() = default;

        bool IsValid() const;
        bool IsRetiring() const;
        VkDeviceSize GetOffset() const;
        VkDeviceSize GetSize() const;
        ResourceIdentity GetResourceIdentity() const;
        ResourceIdentity GetPhysicalIdentity() const;

        /// 显式关闭该 Range 的新用途准入（所有副本立即不能再绑定）。
        bool Retire() const;

        /// 登记用途并返回指定切片的 BDA 地址。失败（已退休/越界/登记失败）返回 false。
        bool BindBda(RenderCmdBuffer *cmd,
                     ResourceUsage usage,
                     VkDeviceSize slice_offset,
                     VkDeviceSize slice_size,
                     uint64_t &out_device_address) const;

        /// 登记用途并返回指定切片的描述符信息。
        bool BindDescriptor(RenderCmdBuffer *cmd,
                            ResourceUsage usage,
                            VkDeviceSize slice_offset,
                            VkDeviceSize slice_size,
                            VkDescriptorBufferInfo &out_buffer_info) const;
    };

    /**
     * 构建阶段独占写租约。
     *
     * 发布前可写底层字节；Commit 成功生成不可变 BufferRangeHandle，Abort 或析构未提交
     * 的租约直接归还空闲区间，不产生对外可见身份。
     */
    class BufferRangeWriteLease
    {
        friend class BufferRangePool;
        friend struct BufferRangePoolCore;

        hgl::SharedPtr<BufferRangeControl> control_;
        bool committed_ = false;

    public:
        BufferRangeWriteLease() = default;
        ~BufferRangeWriteLease();

        bool IsValid() const;
        VkDeviceSize GetSize() const;
        uint8_t *GetData() const;

        /// 在 Range 内偏移写字节（写入期间 Range 必须尚未提交）。
        bool Write(VkDeviceSize offset, const void *data, VkDeviceSize size);
        bool Zero(VkDeviceSize offset, VkDeviceSize size);

        /// 提交为不可变 Range。失败时保留干净状态供上层 Abort/析构回滚。
        bool Commit(BufferRangeHandle &out_handle);

        /// 显式回滚未提交租约（幂等）。
        void Abort();
    };

    /**
     * 持久映射、可分块扩容的 Storage Buffer Range 池。
     *
     * 本设施独立于 ECS/Text：拥有大 VkBuffer Block，Block 内按 Range 分配；每个 Range
     * 有独立 ResourceIdentity 用于用途证明。Block 是显存分配与同步依赖单位，Range 是
     * 生命周期回收单位。
     *
     * 使用契约：
     *  - 构建期通过 Acquire 得到独占 WriteLease，写完后 Commit 得到不可变 Handle；
     *    未提交的 Lease 析构/Abort 会自动归还区间，不产生对外可见身份。
     *  - 实际 GPU 使用必须通过 Handle 的 BindBda/BindDescriptor（或未来同等绑定入口）
     *    登记用途：绑定会同时登记逻辑 Range 身份与物理 Block 身份，并返回切片地址/
     *    描述符信息。不得把底层 Buffer 指针或自行计算的地址交给未经登记的消费者。
     *  - 退休只认 ResourceUseIndex：Handle 调用 Retire() 或释放全部强副本后关闭新准入；
     *    只有不再被命令用途引用、覆盖完整且无漏账时 Collect() 才复用区间。关闭准入失败、
     *    用途未知或仍被记录未提交命令引用时保持保守等待，绝不以帧数或 WaitIdle 代替。
     *  - 业务层持有的旧代际 Handle 可安全保留到 CPU 快照切换完成；其强引用本身也阻止
     *    区间被提前复用。Handle 必须在 Pool 析构前全部释放。
     *  - Shutdown(true) 仅用于关闭期已证明设备静默或设备丢失；否则 Shutdown(false)/Collect
     *    按用途证据保守保留 Block，不静默销毁仍可能被 GPU 访问的显存。
     */
    class BufferRangePool
    {
        hgl::SharedPtr<BufferRangePoolCore> core_;

    public:
        BufferRangePool() = default;
        ~BufferRangePool();

        BufferRangePool(const BufferRangePool &) = delete;
        BufferRangePool &operator=(const BufferRangePool &) = delete;

        bool Init(Device *device, const BufferRangePoolConfig &config, const AnsiString &name);
        bool IsReady() const;
        VkDeviceSize GetAlignment() const;
        VkDeviceSize GetCapacity() const;
        Device *GetDevice() const;

        BufferRangeWriteLease Acquire(VkDeviceSize bytes, const AnsiString &debug_name);

        /// 回收所有已关闭、无 CPU 强句柄且用途证据收敛的 Range。
        void Collect();
        void BeginClose();
        bool IsDrained() const;

        /// 关闭并销毁 Block。proof_all=true 用于已证明设备静默/设备丢失的关闭期；
        /// 否则仍按用途证据保留未收敛资源（返回 false）。
        bool Shutdown(bool proof_all);

        /// 关闭成功后释放内部核心，使同一包装对象可在新设备/新世界中重新 Init。
        /// 仍有未收敛用途时保留核心，不把证据未知当作完成。
        void Release();

        BufferRangePoolStats GetStats() const;
    };
}//namespace hgl::render::vulkan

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
    class SharedRangeProofRegistry;
    struct SharedRangeProofCore;
    struct SharedRangeControl;

    struct SharedRangeProofConfig
    {
        /// 同时存在的活跃/退休/隔离 Range 上限；0 表示默认 4096。
        uint32_t max_ranges = 4096;
        /// 绑定切片的最小对齐（设备 minStorageBufferOffsetAlignment 与
        /// nonCoherentAtomSize 会自动取最大值；仅约束 Bind 切片，不约束注册偏移）。
        VkDeviceSize alignment = 16;
    };

    struct SharedRangeProofStats
    {
        uint32_t active_ranges = 0;
        uint32_t building_ranges = 0;
        uint32_t retiring_ranges = 0;
        uint32_t blocked_retire_ranges = 0;
        /// 隔离（Unknown / 覆盖丢失）Range：正常 Collect 永不回收，仅终局关闭释放。
        uint32_t quarantined_ranges = 0;
        uint64_t registrations = 0;
        uint64_t published_ranges = 0;
        uint64_t retired_ranges = 0;
        uint64_t recycled_ranges = 0;
        uint64_t quarantined_total = 0;
        uint64_t registration_failures = 0;
        uint64_t publish_failures = 0;
        uint64_t bind_failures = 0;
        uint64_t retire_blocked_checks = 0;
        uint64_t residual_reports = 0;
    };

    /// 代际状态（sc-lease）：范围事务台账只存单调 generation、不持强句柄 ——
    /// 持句柄会挡回收（external_alive），事务方靠 QueryState 观察生命周期。
    enum class SharedRangeState : uint8_t
    {
        NotFound,       ///< 无此 generation：尚未注册，或已确证回收/构建撤回
        Building,       ///< 已注册未发布（可 Abort 撤回）
        Published,      ///< 已发布（可绑定；RetireByGeneration 关闸）
        Retiring,       ///< 已关闭准入，等待真实用途证据收敛
        Quarantined,    ///< 证据 Unknown/覆盖丢失 ⇒ 永不复用，仅终局释放
    };

    /**
     * 共享子区间强句柄：存活期间条目不会被回收；释放全部副本即关闭新用途准入。
     * 逻辑身份只覆盖本连续行区间；物理 Buffer 身份的退休仍归拥有者。
     */
    class SharedRangeHandle
    {
        friend class SharedRangeProofRegistry;
        friend struct SharedRangeProofCore;

        hgl::SharedPtr<SharedRangeControl> control_;

    public:
        SharedRangeHandle() = default;

        bool IsValid() const;
        bool IsRetiring() const;
        bool IsQuarantined() const;
        VkDeviceSize GetOffset() const;
        VkDeviceSize GetSize() const;
        ResourceIdentity GetResourceIdentity() const;
        ResourceIdentity GetPhysicalIdentity() const;

        /// 显式关闭该区间的新用途准入（所有副本立即不能再绑定）。
        bool Retire() const;

        /// 登记用途并返回指定切片的 BDA 地址。失败（已退休/隔离/越界/登记失败）返回 false。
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
     * 设备级共享子区间提交证明设施（sc-proof）。
     *
     * 与 BufferRangePool 的区别：**不拥有任何 VkBuffer、不做区间分配**。物理 Buffer
     * 由外部拥有者（如双 Spline 池）创建、注册身份并声明完整覆盖；本设施只为其中
     * 每个连续行区间发放独立的逻辑身份（SharedRangeTag 域），并在录制时同时登记
     * 逻辑 + 物理用途，退休只认 ResourceUseIndex 证据：
     *  - Register → 构建期控制块（未发布，不可绑定）；Publish 发放逻辑身份并声明
     *    完整覆盖后才可 Bind；Abort / 控制块析构直接整条移除，不产生对外身份。
     *  - Bind 先在锁内校验并快照身份，再在锁外双登记（逻辑先、物理后）；任一
     *    登记失败即拒绝绑定（首条已登记的用途随命令 reset/discard 保守收敛）。
     *  - Retire / 释放全部句柄 → 关闭新准入；Collect 仅在「已闭入且用途 Empty/
     *    Complete、覆盖完整、无覆盖丢失」时回收条目。Unknown / 覆盖丢失 → 隔离：
     *    拒绝复用、计数上报，正常 Collect 永不回收；仅证明静默/设备丢失的终局
     *    Shutdown(true) 才释放。物理 Buffer 的销毁始终归拥有者，本设施只回收
     *    CPU 侧条目与逻辑身份。
     *  - 世界销毁只归还世界侧强句柄；条目在设备级台账中由 Collect 独立泵动，
     *    不依赖任何世界/相机/绘制调用。
     */
    class SharedRangeProofRegistry
    {
        hgl::SharedPtr<SharedRangeProofCore> core_;

    public:
        SharedRangeProofRegistry() = default;
        ~SharedRangeProofRegistry();

        SharedRangeProofRegistry(const SharedRangeProofRegistry &) = delete;
        SharedRangeProofRegistry &operator=(const SharedRangeProofRegistry &) = delete;

        bool Init(Device *device, const SharedRangeProofConfig &config, const AnsiString &name);
        bool IsReady() const;
        VkDeviceSize GetAlignment() const;
        Device *GetDevice() const;

        /**
         * 登记一个外部拥有 Buffer 的连续行区间（构建期）。
         * physical_identity 必须已由拥有者注册并 DeclareFullCoverage；
         * base_gpu_address 是该 Buffer 的设备地址（0 表示仅描述符用途）。
         * 返回的句柄处于构建期：Publish 成功前不可绑定。
         */
        SharedRangeHandle Register(VkBuffer buffer,
                                   const ResourceIdentity &physical_identity,
                                   uint64_t base_gpu_address,
                                   VkDeviceSize offset,
                                   VkDeviceSize size,
                                   const AnsiString &debug_name);

        /// 发布逻辑身份（发放 SharedRangeTag 句柄 + 声明完整覆盖）。失败保持未发布。
        bool Publish(const SharedRangeHandle &handle);
        /// 回滚未发布条目（幂等；已发布条目返回 false，走 Retire）。
        bool Abort(const SharedRangeHandle &handle);

        /**
         * 登记并回读该条目的单调代际号（sc-lease）。失败返回无效句柄且 generation=0。
         * generation 永不复用 ⇒ 不存在 ABA：Retiring 后 QueryState==NotFound
         * 即「用途证据已确证收敛、条目已回收」，事务台账据此归还连续空间。
         * 句柄由事务方在 Building/Published 期持有（丢句柄=关闸/撤回）；
         * Retire 后事务方必须丢弃句柄副本，只留代际号观察收敛。
         */
        SharedRangeHandle RegisterWithGeneration(VkBuffer buffer,
                                                 const ResourceIdentity &physical_identity,
                                                 uint64_t base_gpu_address,
                                                 VkDeviceSize offset,
                                                 VkDeviceSize size,
                                                 const AnsiString &debug_name,
                                                 uint64_t &out_generation);

        /// 查询代际状态；NotFound = 已确证回收/构建撤回/从未存在。
        SharedRangeState QueryState(uint64_t generation) const;
        /// 按代际关闭已发布条目的新准入（受理即 true；证据收敛由 Collect 泵动）。
        bool RetireByGeneration(uint64_t generation);

        /// 按代际重建句柄引用（事务台账只存代际，操作时临时重建；槽位复用安全：
        /// 代际单调不复用，条目已回收/替换时返回无效句柄）。
        SharedRangeHandle HandleByGeneration(uint64_t generation) const;

        /// 回收所有已关闭准入、无强句柄且用途证据收敛的条目；隔离条目计数上报。
        void Collect();
        void BeginClose();
        bool IsDrained() const;

        /// 终局关闭。proof_all=true 仅用于已证明设备静默/设备丢失；否则未收敛/
        /// 隔离条目保留并返回 false（条目为 CPU-only，析构时 leak-and-report）。
        bool Shutdown(bool proof_all);

        SharedRangeProofStats GetStats() const;
    };
}//namespace hgl::render::vulkan
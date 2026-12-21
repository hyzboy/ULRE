#pragma once

#include<hgl/common/RenderOptions.h>
#include<hgl/render/vulkan/Instance.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/VKDeviceClose.h>   // R2-B：CloseVkObjects() 用 DeviceCloseReport
#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/sync/Atomic.h>
#include<hgl/sync/Mutex.h>
#include<hgl/sync/CondVar.h>
#include<hgl/time/Time.h>

#ifdef _DEBUG
#include<hgl/render/vulkan/VKDebugUtils.h>
#include<hgl/render/vulkan/VkContractAliases.h>
#endif//_DEBUG

namespace hgl::render::vulkan{
class SubmissionTracker;
class ResourceUseIndex;
struct DeviceRuntimeState
{
    Instance *                    instance        =nullptr;
    const PhysicalDevice *             physical_device =nullptr;

    VkPhysicalDeviceDriverPropertiesKHR driver_properties;

    Surface *                     surface         =nullptr;

    uint32_t                            graphics_family_index = 0;
    uint32_t                            transfer_family_index = 0;

    VkQueue                             graphics_queue  =VK_NULL_HANDLE;
    VkQueue                             present_queue   =VK_NULL_HANDLE;
    VkQueue                             transfer_queue  =VK_NULL_HANDLE;

    VkSurfaceFormatKHR                  surface_format;

    bool                                uint8_index_type    =false;
    bool                                uint32_index_type   =false;
    bool                                wide_lines          =false;
    bool                                fill_mode_non_solid =false;
    bool                                use_descriptor_buffer =false;

    VkDevice                            device          =VK_NULL_HANDLE;
    /// 设备实例代际：进程内单调唯一，用于拒绝跨设备生命周期的陈旧提交凭据。
    uint64_t                            device_generation = 0;
    /// 提交追踪器（方案 A §4.1）：本设备所有 Queue wrapper 的提交记录、
    /// fence 环所有权与物理队列同步域的唯一权威。与 device 同生命周期，
    /// 创建于设备成功创建之后，销毁于 vkDestroyDevice 之前（wrapper 必须先注销）。
    SubmissionTracker *                 submission_tracker = nullptr;
    /// C03：按资源本体身份聚合在飞用途的索引（非证据权威，只是可查询的索引）。
    /// 与设备同生命周期；命令单元在 Begin 时绑定它，退休侧据此证明「没有别的
    /// 命令单元/队列仍在用这份buffer」。
    ///
    /// **不得**直接取用：索引寿命由 `AcquireUseIndex()` 的访问租约与
    /// `ShutdownUseIndex()` 的关闭排空共同保证。裸指针私有，避免调用方
    /// 绕过准入持有跨调用指针。
    ///
    /// 门与索引放在独立控制块（`ResourceUseIndexControl`）里：本对象析构
    /// 不再能销毁仍被 acquire 窗口/访问租约使用的锁与索引。
private:
    ResourceUseIndexControl *           use_index_control  = nullptr;

    /**
     * 对象寿命引用计数（owner + 每个 `DeviceRuntimeLease` 令牌各一份）。
     *
     * 为什么不能只给「门 + 索引」加引用：调用方在 `AcquireUseIndex()` 里先读
     * `use_index_control` 这个**位于本对象内部**的指针。若本对象先被 delete，
     * 读到的是已释放内存 —— 控制块活得再久也救不了这一次读取。因此调用方必须
     * 在本对象**仍然存活**的创建边界取得令牌，令牌把整个属性对象保活。
     */
    mutable hgl::atom_uint32            lifetime_refs{1};

    /// 提交追踪器的销毁互斥：`WithTracker` 与 `CloseVkObjects` 之外的任意
    /// 跨线程访问共用。销毁追踪器必须持有它。
    mutable hgl::Mutex                  context_lock;

    /// 提交准入窗口：`Queue::SubmitDetailed` 从准入到 `CommitSubmission`
    /// 全程持有。关闭线程先封门，再等待这些窗口退出——仅检查一个布尔位后
    /// 直接 `vkQueueSubmit` 会留下「已检查、尚未提交」的竞态。
    mutable hgl::Mutex                  submit_admission_gate;
    mutable hgl::CondVar                submit_admission_cond;
    mutable uint32                      submit_admitters = 0;
    mutable bool                        submit_admission_closed = false;

    /// 由 `Device` 构造时置位：只有它拥有的属性才允许由引用计数删除。
    bool                                heap_owned = false;

public:
    /// 设备级提交纪元：每次成功多队列提交自增（由 tracker 驱动）。
    mutable hgl::atom_uint64            submit_epoch {0};
    /// 最近一次成功静默对应的提交纪元；两者相等才表示静默证明仍然有效。
    mutable hgl::atom_uint64            quiesce_epoch {0};
    /// 设备级新提交准入位：关闭后必须拒绝新的提交窗口。
    /// `submit_admission_*` 提供封门与在飞窗口排空协议。
    bool BeginSubmitAdmission() const noexcept;
    void EndSubmitAdmission() const noexcept;
    /// 只封门，不等待；等待由 `WaitSubmitAdmitters` 在可重试阶段完成。
    void CloseSubmitAdmission() const noexcept;
    /// 等待所有已获准的提交窗口退出（`timeout_sec<=0` 只做一次非阻塞检查）。
    bool WaitSubmitAdmitters(double timeout_sec) const noexcept;
    bool IsSubmitAdmissionClosed() const noexcept;
    bool IsSubmitAdmissionDrained() const noexcept;

public:
    /// `Device` 专用：声明本属性由设备堆分配并拥有主人引用。
    void MarkHeapOwned() noexcept { heap_owned = true; }

    /// 取得一份寿命引用（必须在本对象已被证明存活时调用，通常是创建边界）。
    void RetainLifetime() const noexcept { lifetime_refs.fetch_add(1); }

    /**
     * 归还一份寿命引用；归零时若本对象由设备拥有且 Vk 上下文已拆除，则析构。
     *
     * 未拆除时**不**析构：`~DeviceRuntimeState` 会进入兜底 Vk 拆除，不能在任意线程
     * （可能是最后一个份额的析构线程）执行 Vk 调用。此时如实记录「整组保留」。
     */
    void ReleaseLifetime() const noexcept;

public:
    /// R2-B：Vk 设备级对象是否已由 `CloseVkObjects()` 拆除。
    /// 析构只在它为 false 时走兜底路径（§5：析构不作安全机制，只作审计兜底）。
    bool                                vk_closed         =false;
    VkCommandPool                       cmd_pool        =VK_NULL_HANDLE;
    VkCommandPool                       transfer_cmd_pool =VK_NULL_HANDLE;

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    VkDescriptorPool                    desc_pool       =VK_NULL_HANDLE;
#endif

    VkPipelineCache                     pipeline_cache  =VK_NULL_HANDLE;

    // 扩展函数指针（设备创建后经 vkGetDeviceProcAddr 加载一次，避免每次调用查询）
    PFN_vkCmdDrawMeshTasksEXT           cmd_draw_mesh_tasks =nullptr;
    PFN_vkCmdDrawMeshTasksIndirectEXT   cmd_draw_mesh_tasks_indirect =nullptr;
    PFN_vkCmdDrawMeshTasksIndirectCountEXT cmd_draw_mesh_tasks_indirect_count =nullptr;

    // EDS 1/2/3 动态状态（Vulkan 1.3/1.4 核心，但 EXT 函数符号非 loader 静态导出——
    // 统一 vkGetDeviceProcAddr 加载一次，与 mesh shader 函数同模式）
    PFN_vkCmdSetCullModeEXT             cmd_set_cull_mode =nullptr;
    PFN_vkCmdSetDepthTestEnableEXT      cmd_set_depth_test_enable =nullptr;
    PFN_vkCmdSetDepthWriteEnableEXT     cmd_set_depth_write_enable =nullptr;
    PFN_vkCmdSetDepthCompareOpEXT       cmd_set_depth_compare_op =nullptr;
    PFN_vkCmdSetColorBlendEnableEXT     cmd_set_color_blend_enable =nullptr;
    PFN_vkCmdSetColorBlendEquationEXT   cmd_set_color_blend_equation =nullptr;
    PFN_vkCmdSetColorWriteMaskEXT       cmd_set_color_write_mask =nullptr;
    PFN_vkCmdSetPolygonModeEXT          cmd_set_polygon_mode =nullptr;

    // Push Descriptor（Vulkan 1.4 核心 / VK_KHR_push_descriptor）

    // Synchronization2（Vulkan 1.3 核心 / VK_KHR_synchronization2）
    PFN_vkCmdPipelineBarrier2           cmd_pipeline_barrier2 =nullptr;
    PFN_vkQueueSubmit2                  queue_submit2 =nullptr;

    // Descriptor Buffer（VK_EXT_descriptor_buffer）
    PFN_vkGetDescriptorSetLayoutSizeEXT          get_descriptor_set_layout_size =nullptr;
    PFN_vkGetDescriptorSetLayoutBindingOffsetEXT get_descriptor_set_layout_binding_offset =nullptr;
    PFN_vkGetDescriptorEXT                       get_descriptor =nullptr;
    PFN_vkCmdBindDescriptorBuffersEXT            cmd_bind_descriptor_buffers =nullptr;
    PFN_vkCmdSetDescriptorBufferOffsetsEXT       cmd_set_descriptor_buffer_offsets =nullptr;

#ifdef _DEBUG
    DebugUtils *                        debug_utils     =nullptr;
#endif//_DEBUG

public:

    DeviceRuntimeState(Instance *inst,const PhysicalDevice *pd,Surface *s);
    ~DeviceRuntimeState();

    /**
     * R2-B：把原本埋在析构里的 Vk 设备级拆除，改为可被关闭仲裁器调用的显式阶段。
     *
     * @param force_tracker 仅供析构兜底使用：tracker 未通过可重试关闭闸（§4.6 修订）
     *                      时仍强行进入终态。`Device::Close()` 必须传 false，
     *                      这样 Blocked/Error 路径下 Vk 句柄一个都不销毁（§3.3-3）。
     * @param use_index_timeout_sec 用途索引排空的总预算（秒）；非正数只做一次
     *                      非阻塞检查。仅在 `force_tracker=false` 时允许返回 false。
     * @note 幂等：已拆除时直接返回 true。
     * @note 前置约束：所有 Queue wrapper 必须先注销，故本阶段在仲裁里位于
     *       DestroyDependents 之后（tracker 销毁晚于 wrapper、早于 vkDestroyDevice）。
     *       索引的准入关闭与排空**不**在这里做唯一决策：仲裁在 DestroyDependents
     *       之前有独立的 DrainUseIndex 阶段，本方法只做幂等复核。
     * @note 用途索引未排空 ⇒ 返回 false 且不销毁任何对象（索引、tracker、Vk 设备
     *       都保留）。兜底路径无法等待，此时**整组保留**（不 delete 索引，也不
     *       继续拆 tracker/VkDevice），并以 `vk_closed=false` 如实报告未拆除。
     */
                bool                CloseVkObjects      (DeviceCloseReport &io,bool force_tracker=false,
                                                         double use_index_timeout_sec=5.0);

    /**
     * 取得用途索引的访问租约。
     *
     * 在设备级门内完成「读指针 + 进入索引准入」：关闭开始后返回空租约，
     * 调用方必须按保守结论处理，不得自行保存裸指针。
     */
                ResourceUseIndexAccess AcquireUseIndex () const noexcept;

                /**
                 * 取得用途索引的**寿命引脚**（不计入关闭等待）。内部持有者
                 * （命令单元的使用集合）用它保证析构时索引仍可安全注销。
                 */
                ResourceUseIndexPin PinUseIndex (bool require_open=true) const noexcept;

                /**
                 * 管理侧证据访问（退休专用）：外部准入关闭后仍可用，用于身份
                 * 闭入、查询与 `Forget`。仍计入索引在飞访问，最终销毁前必须归还。
                 */
                ResourceUseIndexAccess AcquireUseIndexForRetirement () const noexcept;

                /**
                 * 在设备上下文锁内访问提交追踪器。
                 *
                 * 追踪器在关闭阶段被销毁；调用方若可能在其它线程访问它，必须
                 * 走本入口，与销毁互斥。追踪器不存在（已销毁或未创建）时返回
                 * false 且不调用回调。
                 */
    template<typename Fn>
                bool                WithTracker         (Fn &&fn) const noexcept
                {
                    hgl::MutexLock guard(&context_lock);

                    if(!submission_tracker)
                        return false;

                    fn(submission_tracker);
                    return true;
                }

    /// 关闭索引访问准入并等待既有租约/在飞查询归零。返回 false = 不得销毁索引。
                bool                ShutdownUseIndex    (double timeout_sec) noexcept;

    /**
     * 退休期结束：关闭管理侧证据访问并排空在飞访问。
     *
     * 必须在销毁 BufferManager/依赖树之前成功。返回 false = 仍有访问者，
     * 不得销毁那些对象。
     */
                bool                CloseUseIndexRetirement(double timeout_sec) noexcept;

                bool                IsUseIndexRetirementOpen() const noexcept;

                /// 管理侧证据访问**已封门且已排空**（封门本身不等于排空）。
                bool                IsUseIndexRetirementSealed() const noexcept;

    /**
     * 测试专用同步点：`AcquireUseIndex` 在「指针已读、acquiring 已登记、
     * 租约尚未构造」处暂停一次。
     *
     * 该窗口是设备级访问门唯一的保护对象：若只在租约构造之后等待，关闭仍可能
     * 在指针已交付、租约尚未建立时销毁索引。生产不得设置。
     */
                void                SetUseIndexAcquireBarrierForTesting(void (*fn)(void *),void *user) noexcept;

                uint32              UseIndexInFlightQueries() const noexcept;
                uint32              UseIndexAccessCount() const noexcept;
                bool                HasUseIndex         () const noexcept;

                /**
                 * 索引是否已可安全销毁：没有 acquire 窗口、访问租约或在飞查询。
                 *
                 * 供宿主在析构兜底时判定「能否删除本属性对象」。为 false 时
                 * 仍可能有调用者持有门/索引的控制块引用，销毁设备属性本身会把
                 * 它自己变成悬垂 `this` —— 只能整组保留并如实报告。
                 */
                bool                IsUseIndexQuiescent () const noexcept;

                bool                IsVkClosed          ()const {return vk_closed;}

    int GetMemoryType(uint32_t typeBits,MemoryPropertyFlags properties) const;

public:

    template<typename T>
    T GetDeviceProc(const char *name)
    {
        return instance->GetDeviceProc<T>(device,name);
    }
};//class DeviceRuntimeState

    /**
     * 设备属性的稳定寿命令牌。
     *
     * 持有者在**创建边界**（设备已存活、确实能开始使用这份上下文时）取得它，
     * 之后所有对本属性内部状态（含用途索引门指针）的访问都不再依赖裸指针的
     * 偶然有效。设备关闭会先封住索引准入，因此晚到的 `AcquireUseIndex()` 仍是
     * 空租约 —— 保活不等于重新开放准入。
     */
    class DeviceRuntimeLease
    {
        const DeviceRuntimeState *attr = nullptr;

    public:

        DeviceRuntimeLease() = default;

        explicit DeviceRuntimeLease(const DeviceRuntimeState *a) noexcept
            : attr(a)
        {
            if (attr)
                attr->RetainLifetime();
        }

        DeviceRuntimeLease(const DeviceRuntimeLease &) = delete;
        DeviceRuntimeLease &operator=(const DeviceRuntimeLease &) = delete;

        DeviceRuntimeLease(DeviceRuntimeLease &&other) noexcept
            : attr(other.attr)
        {
            other.attr = nullptr;
        }

        DeviceRuntimeLease &operator=(DeviceRuntimeLease &&other) noexcept
        {
            if (this == &other)
                return *this;

            Reset();
            attr       = other.attr;
            other.attr = nullptr;
            return *this;
        }

        ~DeviceRuntimeLease() { Reset(); }

        void Reset() noexcept
        {
            if (!attr)
                return;

            const DeviceRuntimeState *const releasing = attr;
            attr = nullptr;
            releasing->ReleaseLifetime();
        }

        const DeviceRuntimeState *Get() const noexcept { return attr; }
        const DeviceRuntimeState *operator->() const noexcept { return attr; }
        explicit operator bool() const noexcept { return attr != nullptr; }
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>

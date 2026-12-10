#pragma once

#include<hgl/common/RenderOptions.h>
#include<hgl/vk/VKInstance.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/vk/VKDeviceClose.h>   // R2-B：CloseVkObjects() 用 DeviceCloseReport
#include<hgl/vk/ResourceUseIndex.h>

#ifdef _DEBUG
#include<hgl/vk/VKDebugUtils.h>
#endif//_DEBUG

namespace hgl::graph{
class SubmissionTracker;
class ResourceUseIndex;
struct VulkanDevAttr
{
    VulkanInstance *                    instance        =nullptr;
    const VulkanPhyDevice *             physical_device =nullptr;

    VkPhysicalDeviceDriverPropertiesKHR driver_properties;

    VulkanSurface *                     surface         =nullptr;

    uint32_t                            graphics_family_index = 0;
    uint32_t                            transfer_family_index = 0;

    VkQueue                             graphics_queue  =VK_NULL_HANDLE;
    VkQueue                             present_queue   =VK_NULL_HANDLE;
    VkQueue                             transfer_queue  =VK_NULL_HANDLE;

    VkSurfaceFormatKHR                  surface_format;

    bool                                uint8_index_type    =false;
    bool                                uint32_index_type   =false;
    bool                                wide_lines          =false;
    bool                                use_descriptor_buffer =false;

    VkDevice                            device          =VK_NULL_HANDLE;
    /// 设备实例代际：进程内单调唯一，用于拒绝跨设备生命周期的陈旧提交凭据。
    uint64_t                            device_generation = 0;
    /// 提交追踪器（方案 A §4.1）：本设备所有 DeviceQueue wrapper 的提交记录、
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
private:
    ResourceUseIndex *                  use_index          = nullptr;

    /// 设备级访问门：把「读指针 + 进入索引准入」与「关闭后置 closing」串起来。
    /// 索引自身的访问计数只保护已进入的调用者，无法保护「已读指针、尚未进入」。
    mutable hgl::Mutex   use_index_gate;
    mutable hgl::CondVar use_index_acquire_cond;
    mutable uint32       use_index_acquiring = 0;   ///< 已读指针、正在进入准入的调用者
    mutable bool         use_index_closing   = false;

    /// 测试同步点：停在「已登记 acquiring、已释放设备门、访问租约尚未构造」处。
    /// 生产恒为 nullptr。
    mutable void (*use_index_acquire_barrier)(void *) = nullptr;
    mutable void *use_index_acquire_barrier_user      = nullptr;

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

    VulkanDevAttr(VulkanInstance *inst,const VulkanPhyDevice *pd,VulkanSurface *s);
    ~VulkanDevAttr();

    /**
     * R2-B：把原本埋在析构里的 Vk 设备级拆除，改为可被关闭仲裁器调用的显式阶段。
     *
     * @param force_tracker 仅供析构兜底使用：tracker 未通过可重试关闭闸（§4.6 修订）
     *                      时仍强行进入终态。`VulkanDevice::Close()` 必须传 false，
     *                      这样 Blocked/Error 路径下 Vk 句柄一个都不销毁（§3.3-3）。
     * @param use_index_timeout_sec 用途索引排空的总预算（秒）；非正数只做一次
     *                      非阻塞检查。仅在 `force_tracker=false` 时允许返回 false。
     * @note 幂等：已拆除时直接返回 true。
     * @note 前置约束：所有 DeviceQueue wrapper 必须先注销，故本阶段在仲裁里位于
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

    /// 关闭索引访问准入并等待既有租约/在飞查询归零。返回 false = 不得销毁索引。
                bool                ShutdownUseIndex    (double timeout_sec) noexcept;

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
                bool                IsVkClosed          ()const {return vk_closed;}

    int GetMemoryType(uint32_t typeBits,VkMemoryPropertyFlags properties) const;

public:

    template<typename T>
    T GetDeviceProc(const char *name)
    {
        return instance->GetDeviceProc<T>(device,name);
    }
};//class VulkanDevAttr
}//namespace hgl::graph


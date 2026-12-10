#pragma once

#include<hgl/common/RenderOptions.h>
#include<hgl/vk/VKInstance.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/vk/VKDeviceClose.h>   // R2-B：CloseVkObjects() 用 DeviceCloseReport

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
    ResourceUseIndex *                  use_index          = nullptr;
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
     * @note 幂等：已拆除时直接返回 true。
     * @note 前置约束：所有 DeviceQueue wrapper 必须先注销，故本阶段在仲裁里位于
     *       DestroyDependents 之后（tracker 销毁晚于 wrapper、早于 vkDestroyDevice）。
     */
                bool                CloseVkObjects      (DeviceCloseReport &io,bool force_tracker=false);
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


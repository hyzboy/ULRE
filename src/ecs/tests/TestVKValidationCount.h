#pragma once

/**
 * 测试专用的 Vulkan 验证层错误计数器。
 *
 * 真机 GPU 测试此前只在注释里约定「日志出现 Validation Error 即不通过」，
 * 没有任何代码强制 —— 带 VUID 的假绿因此可能出现。本计数器注入
 * `CreateInstance(app_name, VKDebugOut*, cili)` 的第二参，把验证层错误
 * 变成可断言的数值：测试收尾断言 `TotalErrors() == 0`。
 *
 * 所有权：`Instance` 接管并随实例销毁（`SAFE_CLEAR(debug_out)`）。
 * 注意 `CreateInstance` 在 `vkCreateInstance` 失败时**不接管**入参，
 * 调用方须自行释放。
 *
 * 同一错误可能同时经 debug report 与 debug utils 两条回调到达，两个计数
 * 分开记录；断言口径是两者都为 0。Release 构建未启用调试扩展时回调不会
 * 注册，计数恒 0（断言空泛通过，真机证据以 Debug 跑为准）。
 */

#include <hgl/render/vulkan/VKDebugOut.h>

#include <cstdint>

namespace vk_validation_test
{
    class ValidationCountOut : public hgl::render::vulkan::VKDebugOut
    {
    public:
        uint32_t utils_errors  = 0;
        uint32_t report_errors = 0;

        VkBool32 OnDebugUtilsMessage(VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
                                     VkDebugUtilsMessageTypeFlagsEXT messageType,
                                     const VkDebugUtilsMessengerCallbackDataEXT *pCallbackData) override
        {
            if (messageSeverity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
                ++utils_errors;
            return VKDebugOut::OnDebugUtilsMessage(messageSeverity, messageType, pCallbackData);
        }

        VkBool32 OnDebugReport(VkDebugReportFlagsEXT msgFlags,
                               VkDebugReportObjectTypeEXT objType,
                               uint64_t srcObject,
                               size_t location,
                               int32_t msgCode,
                               const char *pLayerPrefix,
                               const char *pMsg) override
        {
            if (msgFlags & VK_DEBUG_REPORT_ERROR_BIT_EXT)
                ++report_errors;
            return VKDebugOut::OnDebugReport(msgFlags, objType, srcObject, location, msgCode,
                                             pLayerPrefix, pMsg);
        }

        uint32_t TotalErrors() const { return utils_errors + report_errors; }
    };
}//namespace vk_validation_test
#pragma once

#include <cstdint>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /**
    * 不可变提交凭据（contract §0.1b C4-A）。
    *
    * 只在 `Queue::Submit()` 的 `vkQueueSubmit2` 成功瞬间生成；提交失败、参数非法、
    * device lost 都不产生有效 token。调用方必须原样保存本值，禁止在提交返回后重新调用
    * `GetQueue()` / `GetSubmitCount()` / `GetLastSubmittedFenceIndex()` 组装。
    *
    * 任何字段不匹配都表示「不能证明这次提交完成」，不得据此猜测完成。
    */
    struct GpuSubmissionToken
    {
        uint64_t queue_instance = 0;      ///< Queue wrapper 的进程唯一身份
        uint64_t device_generation = 0;   ///< 设备实例代际（同一 VkDevice 生命周期内不变）
        uint64_t submit_serial = 0;       ///< 成功提交序号（从 1 开始）
        uint32_t fence_index = 0;         ///< 本次提交占用的 fence 环槽
        uint32_t submitted = 0;           ///< 1 = 有效；0 = 未提交/无效

        bool IsValid() const
        {
            return submitted != 0
                && queue_instance != 0
                && device_generation != 0
                && submit_serial != 0;
        }

        void Reset()
        {
            queue_instance = 0;
            device_generation = 0;
            submit_serial = 0;
            fence_index = 0;
            submitted = 0;
        }
    };

    static_assert(sizeof(GpuSubmissionToken) == 32);
    static_assert(alignof(GpuSubmissionToken) == 8);
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>

#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/render/vulkan/DeferredRetirementQueue.h>
#include<hgl/type/ValueArray.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene::detail
{
    enum class ComputeRetirementCloseDrainResult : uint8
    {
        Drained = 0,
        DeviceNotQuiesced,
        ForeignDeviceGeneration,
        Pumping,
    };

    /**
     * Move queued compute retirements to the close path only after device-wide
     * quiescence is proven and every record belongs to the current device.
     * On rejection, the queue remains untouched.
     */
    inline ComputeRetirementCloseDrainResult DrainComputeRetirementQueueAtClose(
        ::hgl::render::vulkan::DeferredRetirementQueue &queue,
        const bool device_quiesced,
        const uint64 device_generation,
        ValueArray<::hgl::render::vulkan::DeferredRetirementQueue::Record> &out)
    {
        if (!device_quiesced)
            return ComputeRetirementCloseDrainResult::DeviceNotQuiesced;

        for (const auto &record : queue.GetRecords())
            if (record.token.device_generation != device_generation)
                return ComputeRetirementCloseDrainResult::ForeignDeviceGeneration;

        if (!queue.Drain(out))
            return ComputeRetirementCloseDrainResult::Pumping;

        return ComputeRetirementCloseDrainResult::Drained;
    }
}

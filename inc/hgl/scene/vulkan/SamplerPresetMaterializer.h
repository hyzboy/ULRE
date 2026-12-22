#pragma once

#include <hgl/mtl/SamplerPreset.h>
#include <vulkan/vulkan.h>

namespace hgl::scene::vulkan
{
    /// Convert a validated device-independent preset into Vulkan create parameters.
    bool BuildSamplerPresetCreateInfo(const ::hgl::mtl::SamplerPresetValue &preset,
                                      VkSamplerCreateInfo &out) noexcept;
}

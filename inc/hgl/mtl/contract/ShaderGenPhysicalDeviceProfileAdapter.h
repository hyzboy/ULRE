#pragma once

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl {}

#include <hgl/mtl/contract/ShaderGenContract.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::mtl::contract
{
    const char *ResolveCapabilityTier(const ::hgl::render::vulkan::PhysicalDevice &pd);
    const char *ResolveDeviceTypeName(uint32_t physical_device_type);

    PhysicalDeviceProfileLite BuildPhysicalDeviceProfileFromVulkanPhyDevice(const ::hgl::render::vulkan::PhysicalDevice &pd);
}

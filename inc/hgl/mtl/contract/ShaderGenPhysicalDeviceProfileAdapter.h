#pragma once

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl {}

#include <hgl/mtl/contract/ShaderGenContract.h>
#include <hgl/vk/VkFwd.h>

namespace hgl::mtl::contract
{
    const char *ResolveCapabilityTier(const ::hgl::vk::PhysicalDevice &pd);
    const char *ResolveDeviceTypeName(uint32_t physical_device_type);

    PhysicalDeviceProfileLite BuildPhysicalDeviceProfileFromVulkanPhyDevice(const ::hgl::vk::PhysicalDevice &pd);
}

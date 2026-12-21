#pragma once

#include<hgl/render/vulkan/VK.h>

// VK_AMDX_dense_geometry_format（DGF）能力定义。
// 官方 Vulkan beta 头可能未启用 VK_ENABLE_BETA_EXTENSIONS，这里提供等价的最小定义；
// 仅用于能力探测与未来硬件加速路径，光栅化主路径始终使用 GLSL 软解。
#ifndef VK_AMDX_dense_geometry_format
#define VK_AMDX_dense_geometry_format 1
#define VK_AMDX_DENSE_GEOMETRY_FORMAT_SPEC_VERSION 1
#define VK_AMDX_DENSE_GEOMETRY_FORMAT_EXTENSION_NAME "VK_AMDX_dense_geometry_format"
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DENSE_GEOMETRY_FORMAT_FEATURES_AMDX ((VkStructureType)1000478000)
#ifndef VK_BUFFER_USAGE_2_COMPRESSED_DATA_DGF1_BIT_AMDX
#define VK_BUFFER_USAGE_2_COMPRESSED_DATA_DGF1_BIT_AMDX ((VkBufferUsageFlagBits2KHR)0x200000000ULL)
#endif

typedef struct VkPhysicalDeviceDenseGeometryFormatFeaturesAMDX
{
    VkStructureType sType;
    void           *pNext;
    VkBool32        denseGeometryFormat;
} VkPhysicalDeviceDenseGeometryFormatFeaturesAMDX;
#endif

namespace hgl::render::vulkan{

/// 纯数据能力快照：便于在不创建真实设备时做逻辑单测/日志。
struct DenseGeometryFormatCapability
{
    bool extension = false;     ///< 设备扩展 VK_AMDX_dense_geometry_format 存在
    bool feature   = false;     ///< VkPhysicalDeviceDenseGeometryFormatFeaturesAMDX::denseGeometryFormat

    constexpr bool Usable()const{return extension && feature;}
};

}//namespace hgl::render::vulkan

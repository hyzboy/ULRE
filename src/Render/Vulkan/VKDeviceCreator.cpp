#include<hgl/common/RenderOptions.h>   // 编译期开关台帐（§2：HGL_VK_DESCRIPTOR_POOL_FALLBACK）
#include<hgl/platform/Vulkan.h>
#include<hgl/platform/Window.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/Instance.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/VKFramebuffer.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/DeviceCreator.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/Surface.h>
#include<hgl/render/vulkan/VKBindlessTextureManager.h>
#if ULRE_ENABLE_PROFILING
#include<hgl/render/vulkan/VKQueryProfiler.h>
#endif
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/render/vulkan/DebugBridgeHook.h>
#endif
#include<hgl/mtl/ShaderCompilerProfileAPI.h>

#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VkContractAliases.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::render::vulkan{
VkPipelineCache CreatePipelineCache(VkDevice device,const VkPhysicalDeviceProperties &);

#ifdef _DEBUG
DebugUtils *CreateDebugUtils(VkDevice);

void LogSurfaceFormat(const VkSurfaceFormatKHR &sf)
{
    const Format *    vf=GetVulkanFormat(sf.format);
    const ColorSpace *cs=GetVulkanColorSpace(sf.colorSpace);

    MLogDebugF(Vulkan,"{:<10}, {}", vf->name, cs->name);
}

void LogSurfaceFormat(const VkSurfaceFormatList &surface_formats_list)
{
    MLogDebugF(Vulkan,"Current physics device support {} surface format", surface_formats_list.GetCount());

    for(auto &sf:surface_formats_list)
        LogSurfaceFormat(sf);
}
#endif//_DEBUG

namespace
{
    void SetDeviceExtension(CharPointerList *ext_list,
                            const PhysicalDevice *physical_device,
                            const HardwareRequirement &require,
                            const bool enable_descriptor_buffer)
    {
        ext_list->Add(VK_KHR_SWAPCHAIN_EXTENSION_NAME);

        constexpr const char *require_ext_list[]=
        {
        #ifdef _DEBUG
            VK_EXT_DEBUG_MARKER_EXTENSION_NAME,
        #endif//_DEBUG

            // Vulkan 1.3/1.4 核心扩展：不再探测，直接启用
            // （extended_dynamic_state 1/2 = 1.3 核心，3 = 1.4 核心；
            //   dynamic_rendering = 1.3 核心；SPIRV_1_4/8bit/16bit/scalar_block_layout = 1.4/1.2 核心）
            VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME,
            VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME,
            VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,
            VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME,
            VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME,
            VK_KHR_SPIRV_1_4_EXTENSION_NAME,

            // SSBO 8/16 位数据（Luminance/Color 压缩格式直读——uint8/uint16 数组）
            // 特性在 VkPhysicalDeviceVulkan12Features 中启用（Vulkan 1.2 提升）
            VK_KHR_8BIT_STORAGE_EXTENSION_NAME,
            VK_KHR_16BIT_STORAGE_EXTENSION_NAME,
            VK_EXT_SCALAR_BLOCK_LAYOUT_EXTENSION_NAME,

            // Mesh Shader（EXT 扩展，1.4 仍非核心——但目标设备 AMD 6700 XT 已实测支持；
            // 特性在 VkPhysicalDeviceMeshShaderFeaturesEXT 中启用）
            VK_EXT_MESH_SHADER_EXTENSION_NAME,
        };

        // 1.4 硬性：以上均为核心扩展，无条件启用（vulkan1.4.md 第 2 项）
        for(const char *ext_name:require_ext_list)
            ext_list->Add(ext_name);

        if(require.lineRasterization>=HardwareRequirement::SupportLevel::Want)
            ext_list->Add(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME);

        if(require.texture_compression.PVRTC>=HardwareRequirement::SupportLevel::Want)                   //前面检测过了，所以这里不用再次检测是否支持
            ext_list->Add(VK_IMG_FORMAT_PVRTC_EXTENSION_NAME);

        if(enable_descriptor_buffer)
            ext_list->Add(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME);

        // indexTypeUint8 走 VkPhysicalDeviceVulkan14Features（1.4 核心），无需 EXT_INDEX_TYPE_UINT8 扩展
    }

    void SetDeviceFeatures(VkPhysicalDeviceFeatures *features,const VkPhysicalDeviceFeatures &pdf,const HardwareRequirement &require)
    {
        #define FEATURE_COPY(name)  features->name=pdf.name;
        #define REQUIRE_FEATURE_COPY(name) if(require.name>=HardwareRequirement::SupportLevel::Want)features->name=pdf.name;
        #define REQUIRE_TEXTURE_FEATURE_COPY(name) if(require.texture_compression.name>=HardwareRequirement::SupportLevel::Want)features->textureCompression##name=pdf.textureCompression##name;

        FEATURE_COPY(multiDrawIndirect);
        FEATURE_COPY(samplerAnisotropy);
#if ULRE_ENABLE_PROFILING
        FEATURE_COPY(pipelineStatisticsQuery);
#endif

        REQUIRE_FEATURE_COPY(geometryShader);

        REQUIRE_FEATURE_COPY(imageCubeArray);

        REQUIRE_FEATURE_COPY(fullDrawIndexUint32);
        REQUIRE_FEATURE_COPY(sampleRateShading);

        REQUIRE_FEATURE_COPY(fillModeNonSolid);

        REQUIRE_FEATURE_COPY(wideLines)
        REQUIRE_FEATURE_COPY(largePoints)

        REQUIRE_FEATURE_COPY(shaderInt64)

        REQUIRE_TEXTURE_FEATURE_COPY(BC);
        REQUIRE_TEXTURE_FEATURE_COPY(ETC2);
        REQUIRE_TEXTURE_FEATURE_COPY(ASTC_LDR);

        #undef REQUIRE_TEXTURE_FEATURE_COPY
        #undef REQUIRE_FEATURE_COPY
        #undef FEATURE_COPY
    }

    void GetDeviceQueue(DeviceRuntimeState *attr)
    {
        vkGetDeviceQueue(attr->device,attr->graphics_family_index,0,&attr->graphics_queue);

        attr->present_queue=attr->graphics_queue;

        if(attr->transfer_family_index != attr->graphics_family_index)
        {
            vkGetDeviceQueue(attr->device,attr->transfer_family_index,0,&attr->transfer_queue);
        }
        else
        {
            attr->transfer_queue = attr->graphics_queue;
        }
    }

    VkCommandPool CreateCommandPool(VkDevice device,uint32_t graphics_family)
    {
        VkCommandPoolCreateInfo cmd_pool_info={};

        cmd_pool_info.sType             =VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cmd_pool_info.pNext             =nullptr;
        cmd_pool_info.queueFamilyIndex  =graphics_family;
        cmd_pool_info.flags             =VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;

        VkCommandPool cmd_pool;

        if(vkCreateCommandPool(device,&cmd_pool_info,nullptr,&cmd_pool)==VK_SUCCESS)
        {
            Device *owner = Device::FromDevice(device);
            if (owner)
                owner->TrackObject(VK_OBJECT_TYPE_COMMAND_POOL, (uint64_t)(uintptr_t)cmd_pool, "CommandPool");
            return cmd_pool;
        }

        return(VK_NULL_HANDLE);
    }

    ImageView *Create2DImageView(VkDevice device,VkFormat format,const VkExtent2D &ext,const uint32_t miplevel,VkImage img=VK_NULL_HANDLE)
    {
        VkExtent3D extent;

        copy(extent,ext);

        return CreateImageView(device,VK_IMAGE_VIEW_TYPE_2D,format,extent,miplevel,VK_IMAGE_ASPECT_COLOR_BIT,img);
    }

    ImageView *CreateDepthImageView(VkDevice device,VkFormat format,const VkExtent2D &ext,const uint32_t miplevel,VkImage img=VK_NULL_HANDLE)
    {
        VkExtent3D extent;

        copy(extent,ext,1);
        return CreateImageView(device,VK_IMAGE_VIEW_TYPE_2D,format,extent,miplevel,VK_IMAGE_ASPECT_DEPTH_BIT,img);
    }

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    VkDescriptorPool CreateDescriptorPool(VkDevice device,uint32_t sets_count)
    {
        VkDescriptorPoolSize pool_size[]=
        {
            {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, sets_count},
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,          sets_count},
            {VK_DESCRIPTOR_TYPE_SAMPLER,                sets_count},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,         sets_count},
            {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, sets_count},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,         sets_count},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, sets_count},
            {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,       sets_count}
        };

        VkDescriptorPoolCreateInfo dp_create_info;
        dp_create_info.sType        =VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dp_create_info.pNext        =nullptr;
        dp_create_info.flags        =VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        dp_create_info.maxSets      =sets_count;
        dp_create_info.poolSizeCount=sizeof(pool_size)/sizeof(VkDescriptorPoolSize);
        dp_create_info.pPoolSizes   =pool_size;

        VkDescriptorPool desc_pool;

        VkResult res = vkCreateDescriptorPool(device,&dp_create_info,nullptr,&desc_pool);
        if(res != VK_SUCCESS)
        {
            MLogErrorF(Vulkan,"vkCreateDescriptorPool 失败，VkResult = {}", int(res));
            return(VK_NULL_HANDLE);
        }

        return desc_pool;
    }
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK

    void LogDeviceCreateInfo(const VkDeviceCreateInfo *create_info, const VkResult result)
    {
        MLogErrorF(Vulkan,"vkCreateDevice 失败，VkResult = {}", int(result));
        MLogErrorF(Vulkan,"  queueCreateInfoCount = {}", create_info->queueCreateInfoCount);
        for(uint32_t i = 0; i < create_info->queueCreateInfoCount; ++i)
        {
            const auto &q = create_info->pQueueCreateInfos[i];
            MLogErrorF(Vulkan,"    Queue[{}]: family = {}, count = {}", i, q.queueFamilyIndex, q.queueCount);
        }
        MLogErrorF(Vulkan,"  enabledExtensionCount = {}", create_info->enabledExtensionCount);
        for(uint32_t i = 0; i < create_info->enabledExtensionCount; ++i)
        {
            MLogErrorF(Vulkan,"    Extension[{}]: {}", i, create_info->ppEnabledExtensionNames[i]);
        }

        struct GenericVkHeader
        {
            VkStructureType sType;
            const void *pNext;
        };

        MLogErrorF(Vulkan,"  pNext 链节点:");
        const void *curr = create_info->pNext;
        uint32_t node_index = 0;
        while(curr)
        {
            const auto *hdr = static_cast<const GenericVkHeader *>(curr);
            switch(hdr->sType)
            {
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES:
            {
                const auto *f = static_cast<const VkPhysicalDeviceShaderDrawParametersFeatures *>(curr);
                MLogErrorF(Vulkan,"    [{}] ShaderDrawParametersFeatures (sType={}): shaderDrawParameters={}",
                          node_index, int(hdr->sType), int(f->shaderDrawParameters));
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES:
            {
                const auto *f = static_cast<const VkPhysicalDeviceVulkan12Features *>(curr);
                MLogErrorF(Vulkan,"    [{}] Vulkan12Features (sType={}): scalarBlockLayout={}, 8BitAccess={}, bufferDeviceAddress={}, drawIndirectCount={}",
                          node_index, int(hdr->sType), int(f->scalarBlockLayout), int(f->storageBuffer8BitAccess), int(f->bufferDeviceAddress), int(f->drawIndirectCount));
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES:
            {
                const auto *f = static_cast<const VkPhysicalDevice16BitStorageFeatures *>(curr);
                MLogErrorF(Vulkan,"    [{}] 16BitStorageFeatures (sType={}): storageBuffer16BitAccess={}, uniformAndStorageBuffer16BitAccess={}",
                          node_index, int(hdr->sType), int(f->storageBuffer16BitAccess), int(f->uniformAndStorageBuffer16BitAccess));
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
            {
                const auto *f = static_cast<const VkPhysicalDeviceVulkan13Features *>(curr);
                MLogErrorF(Vulkan,"    [{}] Vulkan13Features (sType={}): dynamicRendering={}, maintenance4={}, synchronization2={}",
                          node_index, int(hdr->sType), int(f->dynamicRendering), int(f->maintenance4), int(f->synchronization2));
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES:
            {
                const auto *f = static_cast<const VkPhysicalDeviceVulkan14Features *>(curr);
                MLogErrorF(Vulkan,"    [{}] Vulkan14Features (sType={}): indexTypeUint8={}",
                          node_index, int(hdr->sType), int(f->indexTypeUint8));
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT:
            {
                const auto *f = static_cast<const VkPhysicalDeviceMeshShaderFeaturesEXT *>(curr);
                MLogErrorF(Vulkan,"    [{}] MeshShaderFeaturesEXT (sType={}): taskShader={}, meshShader={}, queries={}",
                          node_index, int(hdr->sType), int(f->taskShader), int(f->meshShader), int(f->meshShaderQueries));
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT:
            {
                const auto *f = static_cast<const VkPhysicalDeviceExtendedDynamicStateFeaturesEXT *>(curr);
                MLogErrorF(Vulkan,"    [{}] ExtendedDynamicStateFeaturesEXT (sType={}): extendedDynamicState={}",
                          node_index, int(hdr->sType), int(f->extendedDynamicState));
                break;
            }
            case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT:
            {
                const auto *f = static_cast<const VkPhysicalDeviceExtendedDynamicState3FeaturesEXT *>(curr);
                MLogErrorF(Vulkan,"    [{}] ExtendedDynamicState3FeaturesEXT (sType={}): colorBlend={}, equation={}, writeMask={}, polygonMode={}",
                          node_index, int(hdr->sType), int(f->extendedDynamicState3ColorBlendEnable), int(f->extendedDynamicState3ColorBlendEquation),
                          int(f->extendedDynamicState3ColorWriteMask), int(f->extendedDynamicState3PolygonMode));
                break;
            }
            default:
                MLogErrorF(Vulkan,"    [{}] 未知 sType = {}, ptr = {:p}", node_index, int(hdr->sType), curr);
                break;
            }
            curr = hdr->pNext;
            ++node_index;
        }
    }
}//namespace

#ifndef VK_DRIVER_ID_BEGIN_RANGE
#define VK_DRIVER_ID_BEGIN_RANGE VK_DRIVER_ID_AMD_PROPRIETARY
#endif//VK_DRIVER_ID_BEGIN_RANGE

#ifndef VK_DRIVER_ID_END_RANGE
#define VK_DRIVER_ID_END_RANGE VK_DRIVER_ID_MESA_LLVMPIPE
#endif//VK_DRIVER_ID_END_RANGE

#ifndef VK_DRIVER_ID_RANGE_SIZE
constexpr size_t VK_DRIVER_ID_RANGE_SIZE=VK_DRIVER_ID_END_RANGE-VK_DRIVER_ID_BEGIN_RANGE+1;
#endif//VK_DRIVER_ID_RANGE_SIZE

#ifdef _DEBUG
void OutputPhysicalDeviceCaps(const PhysicalDevice *);
#endif//_DEBUG

bool DeviceCreator::IsDescriptorBufferSupported() const
{
    if(!physical_device || !physical_device->SupportDescriptorBuffer())
        return false;

    if(require.descriptorBuffer == HardwareRequirement::SupportLevel::DontCare)
        return false;

    // RenderDoc 截获环境下（加载了 renderdoc.dll 或设置了环境变量）自动禁用 Descriptor Buffer，回退到标准的 DescriptorPool 模式保证截帧正常
#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    constexpr const char *kForceDescriptorPoolEnv      = "HGL_FORCE_DESCRIPTOR_POOL";
    constexpr const char *kDisableDescriptorBufferEnv  = "HGL_DISABLE_DESCRIPTOR_BUFFER";
    constexpr const char *kRenderDocCaptureEnv         = "ENABLE_VULKAN_RENDERDOC_CAPTURE";
#if HGL_OS == HGL_OS_Windows
    if(::GetModuleHandleA("renderdoc.dll") != nullptr)
    {
        MLogInfoF(Vulkan,"[VKDeviceCreater] 检测到 RenderDoc 正在截帧 (renderdoc.dll 已加载)，自动禁用 Descriptor Buffer 并回退到 DescriptorPool");
        return false;
    }

    char env_buf[32];
    if(::GetEnvironmentVariableA(kForceDescriptorPoolEnv, env_buf, sizeof(env_buf)) > 0
    || ::GetEnvironmentVariableA(kDisableDescriptorBufferEnv, env_buf, sizeof(env_buf)) > 0
    || ::GetEnvironmentVariableA(kRenderDocCaptureEnv, env_buf, sizeof(env_buf)) > 0)
    {
        MLogInfoF(Vulkan,"[VKDeviceCreater] 环境变量强制禁用 Descriptor Buffer，回退到 DescriptorPool");
        return false;
    }
#else
    if(getenv(kForceDescriptorPoolEnv) || getenv(kDisableDescriptorBufferEnv) || getenv(kRenderDocCaptureEnv))
    {
        MLogInfoF(Vulkan,"[VKDeviceCreater] 环境变量强制禁用 Descriptor Buffer，回退到 DescriptorPool");
        return false;
    }
#endif
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK

    return true;
}

VkDevice DeviceCreator::CreateDevice(const uint32_t graphics_family)
{
    const uint32_t transfer_family = physical_device->GetTransferFamilyIndex(graphics_family);

    float queue_priorities[1]={0.0f};

    VkDeviceQueueCreateInfo queue_infos[2]{};
    uint32_t queue_create_count = 1;

    queue_infos[0].sType            =VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue_infos[0].pNext            =nullptr;
    queue_infos[0].queueFamilyIndex =graphics_family;
    queue_infos[0].queueCount       =1;
    queue_infos[0].pQueuePriorities =queue_priorities;
    queue_infos[0].flags            =0;

    if(transfer_family != graphics_family)
    {
        queue_infos[1].sType            =VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queue_infos[1].pNext            =nullptr;
        queue_infos[1].queueFamilyIndex =transfer_family;
        queue_infos[1].queueCount       =1;
        queue_infos[1].pQueuePriorities =queue_priorities;
        queue_infos[1].flags            =0;
        queue_create_count = 2;
    }

    VkDeviceCreateInfo create_info;

    create_info.sType                   =VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    create_info.pNext                   =nullptr;
    create_info.flags                   =0;
    create_info.queueCreateInfoCount    =queue_create_count;
    create_info.pQueueCreateInfos       =queue_infos;
    create_info.enabledExtensionCount   =ext_list.GetCount();
    create_info.ppEnabledExtensionNames =ext_list.GetData();
    create_info.enabledLayerCount       =0;
    create_info.ppEnabledLayerNames     =nullptr;
    create_info.pEnabledFeatures        =&features;

    // 所有 pNext 特性结构体必须在函数作用域声明，确保调用 CreateDevice 时生命周期依然有效，
    // 避免局部代码块退出后因 Release 栈槽复用优化导致链表节点悬垂破坏
    VkPhysicalDeviceShaderDrawParametersFeatures        shader_draw_params_features{};
    VkPhysicalDeviceVulkan12Features                    vk12_features{};
    VkPhysicalDevice16BitStorageFeatures                storage16_features{};
    VkPhysicalDeviceVulkan13Features                    vulkan13_features{};
    VkPhysicalDeviceVulkan14Features                    vulkan14_features{};
    VkPhysicalDeviceMeshShaderFeaturesEXT               mesh_features{};
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT     eds1{};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT    eds3{};
    VkPhysicalDeviceDescriptorBufferFeaturesEXT         desc_buffer_features{};

    // Vulkan 1.1: shaderDrawParameters —— SSBO 顶点输入 gl_BaseVertexARB 读取必需
    // （ShaderDrawParameters capability 由该特性启用；设备 v1.4 必支持）
    shader_draw_params_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES;
    shader_draw_params_features.shaderDrawParameters = VK_TRUE;
    create_info.pNext = &shader_draw_params_features;

    // Vulkan 1.2 统一特性结构：descriptor indexing 与 scalarBlockLayout 均已
    // 提升并入 VkPhysicalDeviceVulkan12Features，因此必须在此单一结构中设置，
    // 不得再单独链入 VkPhysicalDeviceDescriptorIndexingFeatures
    // （否则违反 VUID-VkDeviceCreateInfo-pNext-02830）。
    // 该结构始终入链，确保即使设备不支持 scalarBlockLayout，
    // 描述符索引特性依然生效。
    {
        const VkPhysicalDeviceVulkan12Features &dev12 = physical_device->GetFeatures12();

        vk12_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        vk12_features.pNext = const_cast<void*>(static_cast<const void*>(create_info.pNext));

        // descriptor indexing（原 VkPhysicalDeviceDescriptorIndexingFeatures）
        vk12_features.shaderSampledImageArrayNonUniformIndexing   = dev12.shaderSampledImageArrayNonUniformIndexing;
        vk12_features.descriptorBindingPartiallyBound             = dev12.descriptorBindingPartiallyBound;
        vk12_features.runtimeDescriptorArray                      = dev12.runtimeDescriptorArray;
        vk12_features.descriptorBindingUniformBufferUpdateAfterBind = dev12.descriptorBindingUniformBufferUpdateAfterBind;
        vk12_features.descriptorBindingSampledImageUpdateAfterBind= dev12.descriptorBindingSampledImageUpdateAfterBind;
        vk12_features.descriptorBindingStorageBufferUpdateAfterBind = dev12.descriptorBindingStorageBufferUpdateAfterBind;
        vk12_features.descriptorBindingUpdateUnusedWhilePending   = dev12.descriptorBindingUpdateUnusedWhilePending;

        // timeline semaphore：A1/A7 的跨车道排序原语（主帧一条车道 + 每个离屏 RT 一条）。
        // 强制要求，无回退路径（零兼容）；硬件不支持即 fail-fast。
        if(!dev12.timelineSemaphore)
        {
            MLogErrorF(Vulkan,"[VKDeviceCreater] 硬件不支持 timelineSemaphore，创建设备失败！");
            return nullptr;
        }

        vk12_features.timelineSemaphore                      = VK_TRUE;

        // GL_EXT_scalar_block_layout：ColorPalette UBO 使用 layout(scalar)
        // 使 uint[256] 紧凑打包（4 字节步长），与 C++ 端 1024 字节结构对齐。
        vk12_features.scalarBlockLayout = dev12.scalarBlockLayout;

        // VK_KHR_8bit_storage：SSBO 顶点输入支持 uint8 数据（Vulkan12Features 字段）
        vk12_features.storageBuffer8BitAccess                 = dev12.storageBuffer8BitAccess;

        // shaderInt8：存储层（8BitAccess）≠ 着色器算术层。EntityGPU 行的 GLSL 镜像
        // `uint8_t type[] / _pad[]`（entity_gpu.glsl，经 int8 显式算术扩展）在 SPIR-V
        // 里声明 Int8 capability——本 feature 不开 ⇒ vkCreateShaderModule 报
        // VUID-VkShaderModuleCreateInfo-pCode-08740（RenderDoc/校验层实测踩到）。
        vk12_features.shaderInt8                              = dev12.shaderInt8;
        vk12_features.uniformAndStorageBuffer8BitAccess       = dev12.uniformAndStorageBuffer8BitAccess;

        // buffer device address：材质数据 Arena 的 shader 侧寻址依赖
        // （GL_EXT_buffer_reference 生成 PhysicalStorageBuffer 指针）
        vk12_features.bufferDeviceAddress                     = dev12.bufferDeviceAddress;

        // drawIndirectCount：支持根据 GPU 计数缓冲发起间接绘制（vkCmdDrawMeshTasksIndirectCountEXT）
        vk12_features.drawIndirectCount                       = dev12.drawIndirectCount;

#if ULRE_ENABLE_PROFILING
        // hostQueryReset：GpuQueryProfiler 回收帧后复位查询复用槽位。
        vk12_features.hostQueryReset                          = dev12.hostQueryReset;
#endif

        create_info.pNext = &vk12_features;

        // VK_KHR_16bit_storage（独立结构——Vulkan12Features 不含 16bit storage 字段）
        storage16_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
        storage16_features.pNext = const_cast<void*>(static_cast<const void*>(create_info.pNext));
        storage16_features.storageBuffer16BitAccess           = physical_device->GetFeatures16().storageBuffer16BitAccess;
        storage16_features.uniformAndStorageBuffer16BitAccess = physical_device->GetFeatures16().uniformAndStorageBuffer16BitAccess;
        create_info.pNext = &storage16_features;
    }

    // Vulkan 1.3 统一特性结构：
    // - dynamicRendering：vkCmdBeginRendering/EndRendering 必须启用（VUID-vkCmdBeginRendering-dynamicRendering-06446）
    // - maintenance4：mesh shader 的 SPIR-V OpExecutionMode LocalSizeId 要求启用
    //   （glslang 16 生成 SPIR-V 1.6 时使用 LocalSizeId 而非 LocalSize；VUID-RuntimeSpirv-LocalSizeId-06434）
    // - synchronization2：强制硬件要求，vkCmdPipelineBarrier2 / vkQueueSubmit2 核心路径
    {
        const VkPhysicalDeviceVulkan13Features &dev13 = physical_device->GetFeatures13();

        if(!dev13.synchronization2)
        {
            MLogErrorF(Vulkan,"[VKDeviceCreater] 硬件不支持 synchronization2，创建设备失败！");
            return nullptr;
        }

        vulkan13_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        vulkan13_features.pNext = const_cast<void*>(static_cast<const void*>(create_info.pNext));
        vulkan13_features.dynamicRendering = dev13.dynamicRendering;
        vulkan13_features.maintenance4     = dev13.maintenance4;
        vulkan13_features.synchronization2 = VK_TRUE;

        // DemoteToHelperInvocation：GLSL discard 经 glslang 编译为 demote
        // （SPIR-V OpCapability DemoteToHelperInvocation）——alpha test 镂空
        // 材质（ShadowCasterMasked 等）依赖其抑制深度/颜色写入。feature 未
        // 启用时 demote 行为未定义（VVL 会告警，部分驱动忽略 discard）。
        // 硬件不支持时保持关闭（由上层材质按需回退 opaque 路径）。
        vulkan13_features.shaderDemoteToHelperInvocation =
            dev13.shaderDemoteToHelperInvocation ? VK_TRUE : VK_FALSE;

        create_info.pNext = &vulkan13_features;
    }


    {
        const VkPhysicalDeviceVulkan14Features &dev14 = physical_device->GetFeatures14();

        // Vulkan 1.4 核心：indexTypeUint8 经 VkPhysicalDeviceVulkan14Features 启用
        //（pushDescriptor 已随 Scene 集的 push descriptor 路径删除，不再请求）
        vulkan14_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES;
        vulkan14_features.pNext = const_cast<void*>(static_cast<const void*>(create_info.pNext));

        if(physical_device->SupportU8Index()
         &&require.fullDrawIndexUint8>=HardwareRequirement::SupportLevel::Want)
        {
            vulkan14_features.indexTypeUint8 = dev14.indexTypeUint8;
        }

        create_info.pNext=&vulkan14_features;
    }

    // VK_EXT_mesh_shader：设备特性启用（meshShader/taskShader）——mesh shader 为必用路径，无条件启用
    {
        const VkPhysicalDeviceMeshShaderFeaturesEXT &dev_mesh = physical_device->GetMeshShaderFeatures();

        mesh_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT;
        mesh_features.pNext = const_cast<void*>(static_cast<const void*>(create_info.pNext));
        mesh_features.taskShader    = dev_mesh.taskShader;
        mesh_features.meshShader    = dev_mesh.meshShader;
        mesh_features.meshShaderQueries = dev_mesh.meshShaderQueries;

        create_info.pNext=&mesh_features;
    }

    // EDS 1/3 特性：pipeline 只保留 shader 部分——材质渲染状态全部动态（vkCmdSet* 应用），
    // 必用路径无条件启用。EDS1 管 CULL_MODE/DEPTH_*（VkPhysicalDeviceExtendedDynamicStateFeaturesEXT）；
    // COLOR_BLEND_*/POLYGON_MODE 均属 EDS3
    //（VkPhysicalDeviceExtendedDynamicState3FeaturesEXT——SDK 1.4 头里 EDS2 结构无这些成员）
    {
        eds1.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT;
        eds1.pNext = const_cast<void*>(static_cast<const void*>(create_info.pNext));
        eds1.extendedDynamicState = VK_TRUE;   // CULL_MODE / DEPTH_TEST / DEPTH_WRITE / DEPTH_COMPARE_OP
        create_info.pNext = &eds1;

        eds3.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT;
        eds3.pNext = const_cast<void*>(static_cast<const void*>(create_info.pNext));
        eds3.extendedDynamicState3ColorBlendEnable    = VK_TRUE;   // COLOR_BLEND_ENABLE
        eds3.extendedDynamicState3ColorBlendEquation  = VK_TRUE;   // COLOR_BLEND_EQUATION
        eds3.extendedDynamicState3ColorWriteMask      = VK_TRUE;   // COLOR_WRITE_MASK
        eds3.extendedDynamicState3PolygonMode         = VK_TRUE;   // POLYGON_MODE
        create_info.pNext = &eds3;
    }

    if(IsDescriptorBufferSupported())
    {
        desc_buffer_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT;
        desc_buffer_features.pNext = const_cast<void*>(static_cast<const void*>(create_info.pNext));
        desc_buffer_features.descriptorBuffer = VK_TRUE;
        // descriptorBufferPushDescriptors 不再请求：push descriptor 路径已随 Scene 集删除。
        create_info.pNext = &desc_buffer_features;
    }

    VkDevice device = VK_NULL_HANDLE;
    const VkResult result = physical_device->CreateDevice(&create_info,&device);

    if(result == VK_SUCCESS)
        return device;

    LogDeviceCreateInfo(&create_info, result);

    return nullptr;
}

void DeviceCreator::ChooseSurfaceFormat()
{
    const VkSurfaceFormatList &surface_formats_list=surface->GetFormats();

    if(surface_formats_list.IsEmpty())
        return;

#ifdef _DEBUG
    LogSurfaceFormat(surface_formats_list);
#endif//_DEBUG

    bool sel=false;
    {
        int fmt_index=-1;
        int cs_index=-1;
        int fmt;
        int cs;

        for(auto sf:surface_formats_list)
        {
            fmt=perfer_color_formats->Find(sf.format);
            cs=perfer_color_spaces->Find(sf.colorSpace);

            if((fmt==fmt_index&&cs>cs_index)||fmt>fmt_index)
            {
                surface_format=sf;

                fmt_index=fmt;
                cs_index=cs;
                sel=true;
            }
        }
    }

    if(!sel)
    {
        surface_format.format=PF_RGBA8s;
        surface_format.colorSpace=VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    }

#ifdef _DEBUG
    LogSurfaceFormat(surface_format);
#endif//_DEBUG
}

Device *DeviceCreator::CreateRenderDevice()
{
    DeviceRuntimeState *device_attr=new DeviceRuntimeState(instance,physical_device,surface);

    AutoDelete<DeviceRuntimeState> auto_delete(device_attr);

    const uint32_t graphics_family=device_attr->surface->GetGraphicsFamilyIndex();

    if(graphics_family==ERROR_FAMILY_INDEX)
        return(nullptr);

    const uint32_t transfer_family=physical_device->GetTransferFamilyIndex(graphics_family);
    device_attr->graphics_family_index = graphics_family;
    device_attr->transfer_family_index = transfer_family;

    // 管线物化路径：仅单 pipeline（GPL 已整体删除——激活实测在混合材质上存在
    // 渲染正确性问题且无法用 RenderDoc 调试，详见 2026-08-29 提交记录）。
    // 现状：pipeline 只保留 shader 部分，全部渲染状态走 EDS 1/2/3 动态设置
    //（vkCmdSet* 渲染侧应用材质配置）；远期可迁 VK_EXT_shader_object。
    const bool use_desc_buffer = IsDescriptorBufferSupported();

    SetDeviceExtension(&ext_list,physical_device,require,use_desc_buffer);
    SetDeviceFeatures(&features,physical_device->GetFeatures10(),require);

    device_attr->device=CreateDevice(graphics_family);

    if(!device_attr->device)
        return(nullptr);

    ChooseSurfaceFormat();

    if(physical_device->SupportU8Index()
     &&require.fullDrawIndexUint8>=HardwareRequirement::SupportLevel::Want)
    {
        device_attr->uint8_index_type=true;
    }

    if(physical_device->SupportU32Index()
     &&require.fullDrawIndexUint32>=HardwareRequirement::SupportLevel::Want)
    {
        device_attr->uint32_index_type=true;
    }

    if(physical_device->SupportWideLines()
        || require.wideLines >= HardwareRequirement::SupportLevel::Want)
    {
        device_attr->wide_lines = true;
    }

    device_attr->fill_mode_non_solid =
        features.fillModeNonSolid != VK_FALSE;

    // VK_EXT_mesh_shader：加载扩展函数指针（仅一次——mesh shader 为必用路径）
    {
        auto func_ptr=device_attr->GetDeviceProc<PFN_vkCmdDrawMeshTasksEXT>("vkCmdDrawMeshTasksEXT");
        if(func_ptr)
            device_attr->cmd_draw_mesh_tasks=*func_ptr;

        // indirect 变体（multi-draw 合批用；不支持 MDI 时逐条退化由 RenderCmdBuffer 处理）
        auto func_ptr_indirect=device_attr->GetDeviceProc<PFN_vkCmdDrawMeshTasksIndirectEXT>("vkCmdDrawMeshTasksIndirectEXT");
        if(func_ptr_indirect)
            device_attr->cmd_draw_mesh_tasks_indirect=*func_ptr_indirect;

        // indirect count 变体（GPU-driven 动态计数绘制，vkCmdDrawMeshTasksIndirectCountEXT）
        auto func_ptr_indirect_count=device_attr->GetDeviceProc<PFN_vkCmdDrawMeshTasksIndirectCountEXT>("vkCmdDrawMeshTasksIndirectCountEXT");
        if(func_ptr_indirect_count)
            device_attr->cmd_draw_mesh_tasks_indirect_count=*func_ptr_indirect_count;
    }

    // EDS 1/2/3 动态状态函数指针（pipeline 只保留 shader 部分——渲染状态全部 vkCmdSet* 应用）
    {
        if(auto fp=device_attr->GetDeviceProc<PFN_vkCmdSetCullModeEXT>("vkCmdSetCullModeEXT"))
            device_attr->cmd_set_cull_mode=*fp;

        if(auto fp=device_attr->GetDeviceProc<PFN_vkCmdSetDepthTestEnableEXT>("vkCmdSetDepthTestEnableEXT"))
            device_attr->cmd_set_depth_test_enable=*fp;

        if(auto fp=device_attr->GetDeviceProc<PFN_vkCmdSetDepthWriteEnableEXT>("vkCmdSetDepthWriteEnableEXT"))
            device_attr->cmd_set_depth_write_enable=*fp;

        if(auto fp=device_attr->GetDeviceProc<PFN_vkCmdSetDepthCompareOpEXT>("vkCmdSetDepthCompareOpEXT"))
            device_attr->cmd_set_depth_compare_op=*fp;

        if(auto fp=device_attr->GetDeviceProc<PFN_vkCmdSetColorBlendEnableEXT>("vkCmdSetColorBlendEnableEXT"))
            device_attr->cmd_set_color_blend_enable=*fp;

        if(auto fp=device_attr->GetDeviceProc<PFN_vkCmdSetColorBlendEquationEXT>("vkCmdSetColorBlendEquationEXT"))
            device_attr->cmd_set_color_blend_equation=*fp;

        if(auto fp=device_attr->GetDeviceProc<PFN_vkCmdSetColorWriteMaskEXT>("vkCmdSetColorWriteMaskEXT"))
            device_attr->cmd_set_color_write_mask=*fp;

        if(auto fp=device_attr->GetDeviceProc<PFN_vkCmdSetPolygonModeEXT>("vkCmdSetPolygonModeEXT"))
            device_attr->cmd_set_polygon_mode=*fp;

    }

    // Synchronization2 函数指针（Vulkan 1.3 core / VK_KHR_synchronization2）
    {
        auto fp_barrier = device_attr->GetDeviceProc<PFN_vkCmdPipelineBarrier2>("vkCmdPipelineBarrier2");
        if(!fp_barrier)
            fp_barrier = device_attr->GetDeviceProc<PFN_vkCmdPipelineBarrier2>("vkCmdPipelineBarrier2KHR");
        if(fp_barrier)
            device_attr->cmd_pipeline_barrier2 = *fp_barrier;

        auto fp_submit = device_attr->GetDeviceProc<PFN_vkQueueSubmit2>("vkQueueSubmit2");
        if(!fp_submit)
            fp_submit = device_attr->GetDeviceProc<PFN_vkQueueSubmit2>("vkQueueSubmit2KHR");
        if(fp_submit)
            device_attr->queue_submit2 = *fp_submit;

        if(!device_attr->cmd_pipeline_barrier2 || !device_attr->queue_submit2)
        {
            MLogErrorF(Vulkan,"[VKDeviceCreater] 无法获取 vkCmdPipelineBarrier2 或 vkQueueSubmit2 函数指针！");
            return nullptr;
        }
    }

    // Descriptor Buffer 函数指针（VK_EXT_descriptor_buffer）
    if(use_desc_buffer)
    {
        device_attr->use_descriptor_buffer = true;

        if(auto fp = device_attr->GetDeviceProc<PFN_vkGetDescriptorSetLayoutSizeEXT>("vkGetDescriptorSetLayoutSizeEXT"))
            device_attr->get_descriptor_set_layout_size = *fp;

        if(auto fp = device_attr->GetDeviceProc<PFN_vkGetDescriptorSetLayoutBindingOffsetEXT>("vkGetDescriptorSetLayoutBindingOffsetEXT"))
            device_attr->get_descriptor_set_layout_binding_offset = *fp;

        if(auto fp = device_attr->GetDeviceProc<PFN_vkGetDescriptorEXT>("vkGetDescriptorEXT"))
            device_attr->get_descriptor = *fp;

        if(auto fp = device_attr->GetDeviceProc<PFN_vkCmdBindDescriptorBuffersEXT>("vkCmdBindDescriptorBuffersEXT"))
            device_attr->cmd_bind_descriptor_buffers = *fp;

        if(auto fp = device_attr->GetDeviceProc<PFN_vkCmdSetDescriptorBufferOffsetsEXT>("vkCmdSetDescriptorBufferOffsetsEXT"))
            device_attr->cmd_set_descriptor_buffer_offsets = *fp;
    }
    else
    {
        device_attr->use_descriptor_buffer = false;
    }

    device_attr->surface_format=surface_format;

    GetDeviceQueue(device_attr);

    device_attr->cmd_pool=CreateCommandPool(device_attr->device,graphics_family);

    if(!device_attr->cmd_pool)
        return(nullptr);

    if(transfer_family != graphics_family)
    {
        device_attr->transfer_cmd_pool=CreateCommandPool(device_attr->device,transfer_family);
        if(!device_attr->transfer_cmd_pool)
            return(nullptr);
    }
    else
    {
        device_attr->transfer_cmd_pool=device_attr->cmd_pool;
    }

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    device_attr->desc_pool=CreateDescriptorPool(device_attr->device,require.descriptor_pool);

    if(!device_attr->desc_pool)
        return(nullptr);
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK

    device_attr->pipeline_cache=CreatePipelineCache(device_attr->device,physical_device->GetProperties());

    if(!device_attr->pipeline_cache)
        return(nullptr);

    auto_delete.Discard();  //discard autodelete

    #ifdef _DEBUG
        device_attr->debug_utils=CreateDebugUtils(device_attr->device);

        if(device_attr->debug_utils)
        {
            device_attr->debug_utils->SetPhysicalDevice(physical_device->GetVulkanDevice(),"Physical Device:"+AnsiString(physical_device->GetDeviceName()));
            device_attr->debug_utils->SetDevice(device_attr->device,"Device:"+AnsiString(physical_device->GetDeviceName()));
            device_attr->debug_utils->SetSurfaceKHR(surface->GetSurface(),"Surface");
            device_attr->debug_utils->SetCommandPool(device_attr->cmd_pool,"Main Command Pool");
            if(device_attr->transfer_cmd_pool && device_attr->transfer_cmd_pool != device_attr->cmd_pool)
                device_attr->debug_utils->SetCommandPool(device_attr->transfer_cmd_pool,"Transfer Command Pool");
#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
            if(device_attr->desc_pool)
                device_attr->debug_utils->SetDescriptorPool(device_attr->desc_pool,"Main Descriptor Pool");
#endif//HGL_VK_DESCRIPTOR_POOL_FALLBACK
            device_attr->debug_utils->SetPipelineCache(device_attr->pipeline_cache,"Main Pipeline Cache");
        }
    #endif//_DEBUG

    Device *device = new Device(device_attr);

    /* 命令池在 :788/:795 创建，那时包装器尚未构造、g_device_map 未登记，
     * CreateCommandPool 里的 FromDevice 返回 nullptr，追踪被静默跳过。
     * 结果是关闭时 UntrackObject 报「未登记/疑似重复销毁」的假阳性。
     * 这里在包装器就绪后补登记，使创建与销毁的记账对称。 */
    if(device_attr->cmd_pool)
        device->TrackObject(VK_OBJECT_TYPE_COMMAND_POOL,(uint64_t)(uintptr_t)device_attr->cmd_pool,"Main Command Pool");

    if(device_attr->transfer_cmd_pool && device_attr->transfer_cmd_pool!=device_attr->cmd_pool)
        device->TrackObject(VK_OBJECT_TYPE_COMMAND_POOL,(uint64_t)(uintptr_t)device_attr->transfer_cmd_pool,"Transfer Command Pool");

#if ULRE_ENABLE_PROFILING
    GpuQueryProfiler::Create(device);
#endif

#if ULRE_ENABLE_DEBUG_BRIDGE
    StartDebugBridge();
#endif

    return device;
}

DeviceCreator::DeviceCreator(   Instance *vi,
                                            Window *win,
                                            const HardwareRequirement *req,
                                            const PreferFormats *spf_color,
                                            const PreferColorSpaces *spf_color_space,
                                            const PreferFormats *spf_depth)
{
    instance=vi;
    window=win;

    physical_device=nullptr;

    perfer_color_formats=spf_color;
    perfer_color_spaces =spf_color_space;
    perfer_depth_formats=spf_depth;

    if(req)
        mem_copy(require,*req);
}

bool DeviceCreator::ChoosePhysicalDevice()
{
    physical_device=nullptr;

    if(!physical_device)physical_device=instance->GetDevice(VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);      //先找独显
    if(!physical_device)physical_device=instance->GetDevice(VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);    //再找集显
    if(!physical_device)physical_device=instance->GetDevice(VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU);       //最后找虚拟显卡

    return physical_device;
}

bool DeviceCreator::RequirementCheck()
{
    const VkPhysicalDeviceLimits &limits=physical_device->GetLimits();

#define VHR_MINCHECK(name) if(require.name>0&&require.name>limits.name)return(false);

    VHR_MINCHECK(maxImageDimension1D     )
    VHR_MINCHECK(maxImageDimension2D     )
    VHR_MINCHECK(maxImageDimension3D     )
    VHR_MINCHECK(maxImageDimensionCube   )
    VHR_MINCHECK(maxImageArrayLayers     )

    VHR_MINCHECK(maxVertexInputAttributes)
    VHR_MINCHECK(maxColorAttachments     )

    VHR_MINCHECK(maxPushConstantsSize    )
    VHR_MINCHECK(maxUniformBufferRange   )
    VHR_MINCHECK(maxStorageBufferRange   )

    VHR_MINCHECK(maxDrawIndirectCount    )

#undef VHR_MINCHECK

    const VkPhysicalDeviceFeatures &features10=physical_device->GetFeatures10();
    const VkPhysicalDeviceVulkan13Features &features13=physical_device->GetFeatures13();

#define VHRC(name,check) if(require.name>=HardwareRequirement::SupportLevel::Must&&(!check))return(false);

    #define VHRC_F10(name) VHRC(name,features10.name)
    #define VHRC_PDE(name,pdename) VHRC(name,physical_device->CheckExtensionSupport(VK_##pdename##_EXTENSION_NAME))
    #define VHRC_TC10(name) VHRC(texture_compression.name,features10.textureCompression##name)
    #define VHRC_TC13(name) VHRC(texture_compression.name,features13.textureCompression##name)

    VHRC_F10(geometryShader);
    VHRC_F10(tessellationShader);

    VHRC_F10(multiDrawIndirect);

    VHRC_F10(sampleRateShading);

    VHRC_F10(fillModeNonSolid);

    VHRC_F10(wideLines);

#ifndef __APPLE__
    VHRC_PDE(lineRasterization,    EXT_LINE_RASTERIZATION);
#endif//__APPLE__

    VHRC_F10(largePoints);

    VHRC_F10(imageCubeArray);

    // Vulkan 1.4 硬性：indexTypeUint8 为核心特性（VkPhysicalDeviceVulkan14Features）
    VHRC(fullDrawIndexUint8, physical_device->GetFeatures14().indexTypeUint8);
    VHRC_F10(fullDrawIndexUint32);

    VHRC_TC10(BC);
    VHRC_TC10(ETC2);
    VHRC_TC10(ASTC_LDR);
    VHRC_TC13(ASTC_HDR);
    VHRC_PDE(texture_compression.PVRTC,     IMG_FORMAT_PVRTC);

    // Vulkan 1.3/1.4 硬性：dynamicRendering / extended_dynamic_state 1/2/3 均为核心，
    // 无需再按扩展探测（vulkan1.4.md 第 2 项）

#undef VHRC_PDE
#undef VHRC_F10
#undef VHRC

    // ── bindless 纹理架构硬需求（descriptor indexing）────────────────────
    // 现代 Vulkan 1.2+ 设备均支持；不支持即无法运行，直接报错退出。
    {
        const VkPhysicalDeviceVulkan12Features &features12 = physical_device->GetFeatures12();

        // 注意：不存在 shaderSamplerArrayNonUniformIndexing 特性，
        // 采样器数组非均匀访问由 ShaderNonUniform capability 覆盖
        // （随 shaderSampledImageArrayNonUniformIndexing 一并启用）。
        if(!features12.descriptorIndexing
        || !features12.shaderSampledImageArrayNonUniformIndexing
        || !features12.descriptorBindingPartiallyBound
        || !features12.descriptorBindingSampledImageUpdateAfterBind
        || !features12.runtimeDescriptorArray)
        {
            MLogErrorF(Vulkan,"[DeviceCreator] 物理设备不支持 descriptor indexing（bindless 硬需求）: descriptorIndexing={} shaderSampledImageArrayNonUniformIndexing={} descriptorBindingPartiallyBound={} descriptorBindingSampledImageUpdateAfterBind={} runtimeDescriptorArray={}",
                features12.descriptorIndexing,
                features12.shaderSampledImageArrayNonUniformIndexing,
                features12.descriptorBindingPartiallyBound,
                features12.descriptorBindingSampledImageUpdateAfterBind,
                features12.runtimeDescriptorArray);
            return(false);
        }

        // ── 材质数据 Arena+BDA 硬需求（buffer device address + shaderInt64）──
        // GL_EXT_buffer_reference 生成的 PhysicalStorageBuffer 指针依赖两者；
        // 与 descriptor indexing 同级：不支持即无法运行，直接报错退出。
        if(!features12.bufferDeviceAddress
        || !features10.shaderInt64)
        {
            MLogErrorF(Vulkan,"[DeviceCreator] 物理设备不支持 bufferDeviceAddress/shaderInt64（材质数据 Arena 硬需求）: bufferDeviceAddress={} shaderInt64={}",
                features12.bufferDeviceAddress,
                features10.shaderInt64);
            return(false);
        }

        // bindless 集使用 UPDATE_AFTER_BIND 池，普通与 update-after-bind 两类上限均须满足
        // binding=0(texture2DArray) 与 binding=2(textureCube) 各占 kMax 个，总计 2 * kMax
        constexpr uint32_t kRequiredSampledImages = BindlessTextureManager::kMax * 2;
        const VkPhysicalDeviceVulkan12Properties &props12 = physical_device->GetProperties12();

        if(limits.maxDescriptorSetSampledImages        < kRequiredSampledImages
        || props12.maxDescriptorSetUpdateAfterBindSampledImages < kRequiredSampledImages
        || limits.maxDescriptorSetSamplers             < BindlessTextureManager::kMaxSampler
        || props12.maxDescriptorSetUpdateAfterBindSamplers      < BindlessTextureManager::kMaxSampler)
        {
            MLogErrorF(Vulkan,"[DeviceCreator] 物理设备描述符集上限不足（bindless 硬需求）: 需要 SampledImage={} / Sampler={}，实际 {}/{} {}/{}",
                kRequiredSampledImages,
                BindlessTextureManager::kMaxSampler,
                limits.maxDescriptorSetSampledImages,          props12.maxDescriptorSetUpdateAfterBindSampledImages,
                limits.maxDescriptorSetSamplers,               props12.maxDescriptorSetUpdateAfterBindSamplers);
            return(false);
        }
    }

    return(true);
}

Device *DeviceCreator::Create()
{
    if(!instance||!window)
        return(nullptr);

    if(!ChoosePhysicalDevice())
        return(nullptr);

    #ifdef _DEBUG
        OutputPhysicalDeviceCaps(physical_device);
    #endif//_DEBUG

    // 把设备极限推给 GLSL 编译器做校验门槛。发行形态（ULRE_ENABLE_SHADER_PROGRAM_BUILD=0）没有
    // 编译器可推，整段消失；设备极限本身仍留在 PhysicalDeviceProfile 里给能力门槛用。
#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
    ::hgl::mtl::SetShaderCompilerPhysicalDeviceProfile(physical_device->GetPhysicalDeviceProfile());
#endif

    if(!RequirementCheck())
        return(nullptr);

    VkSurfaceKHR vk_surface=CreateVulkanSurface(instance->GetVulkanInstance(),window);

    if(!vk_surface)
        return(nullptr);

    surface=new Surface(physical_device,vk_surface);

    extent.width    =window->GetWidth();
    extent.height   =window->GetHeight();

    Device *device=CreateRenderDevice();

    if(!device)
    {
        surface=nullptr;
        return(nullptr);
    }

    return device;
}
}//namespace hgl::render::vulkan

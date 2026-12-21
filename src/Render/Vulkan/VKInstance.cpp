#include<hgl/render/vulkan/Instance.h>
#include<hgl/render/vulkan/VKSurfaceExtensionName.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/VKDebugOut.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{
Device *CreateRenderDevice(VkInstance,const PhysicalDevice *,Window *);

void CheckInstanceLayer(CharPointerList &layer_list,CreateInstanceLayerInfo *layer_info);

Instance *CreateInstance(const U8String &app_name,VKDebugOut *out,CreateInstanceLayerInfo *layer_info)
{
    ApplicationInfo app_info;
    InstanceCreateInfo inst_info(&app_info);
    CharPointerList ext_list;
    CharPointerList layer_list;

    app_info.pApplicationName   = (char *)(app_name.c_str());
    app_info.applicationVersion = 1;
    app_info.pEngineName        = "CMGameEngine/ULRE";
    app_info.engineVersion      = 1;
    app_info.apiVersion         = VK_API_VERSION_1_4;

    ext_list.Add(VK_KHR_SURFACE_EXTENSION_NAME);
    ext_list.Add(HGL_VK_SURFACE_EXTENSION_NAME);            //此宏在VKSurfaceExtensionName.h中定义

    constexpr const char *require_ext_list[]=
    {
#ifdef _DEBUG
        VK_EXT_DEBUG_REPORT_EXTENSION_NAME,
        VK_EXT_DEBUG_UTILS_EXTENSION_NAME,
#endif//_DEBUG
        VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME,
        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
        VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME,
    };

    for(const char *ext_name:require_ext_list)
        if(CheckInstanceExtensionSupport(ext_name))
            ext_list.Add(ext_name);

#ifndef _DEBUG
    if(out && layer_info && layer_info->khronos.debug_callbacks)
    {
        const char *debug_exts[] = {
            VK_EXT_DEBUG_REPORT_EXTENSION_NAME,
            VK_EXT_DEBUG_UTILS_EXTENSION_NAME
        };
        for(const char *ext_name:debug_exts)
            if(CheckInstanceExtensionSupport(ext_name))
                ext_list.Add(ext_name);
    }
#endif

    if(layer_info)
    {
        CheckInstanceLayer(layer_list,layer_info);
    }

    inst_info.enabledExtensionCount     = ext_list.GetCount();
    inst_info.ppEnabledExtensionNames   = ext_list.GetData();
    inst_info.enabledLayerCount         = layer_list.GetCount();
    inst_info.ppEnabledLayerNames       = layer_list.GetData();

    VkInstance inst;

    VkResult inst_result = vkCreateInstance(&inst_info, nullptr, &inst);
    if (inst_result != VK_SUCCESS)
    {
        MLogErrorF(Vulkan,"vkCreateInstance failed, result={} ext_count={} layer_count={}",
                   static_cast<int>(inst_result),
                   inst_info.enabledExtensionCount,
                   inst_info.enabledLayerCount);
        return nullptr;
    }

#ifdef _DEBUG
    if(!out)
        out=new VKDebugOut;
#endif//_DEBUG

    if(out)
        out->Init(inst);

    return(new Instance(inst,out));
}

Instance::Instance(VkInstance i,VKDebugOut *out)
{
    inst=i;

    debug_out=out;

    uint32_t gpu_count = 1;

    if(vkEnumeratePhysicalDevices(inst, &gpu_count, nullptr)==VK_SUCCESS)
    {
        VkPhysicalDevice *pd_list=new VkPhysicalDevice[gpu_count];
        vkEnumeratePhysicalDevices(inst, &gpu_count,pd_list);

        for(uint32_t i=0;i<gpu_count;i++)
            physical_devices.Add(new PhysicalDevice(inst,pd_list[i]));

        delete[] pd_list;
    }

    GetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)vkGetInstanceProcAddr(inst, "vkGetDeviceProcAddr");
}

Instance::~Instance()
{
    SAFE_CLEAR(debug_out);

    physical_devices.Clear();
    vkDestroyInstance(inst,nullptr);
}

const PhysicalDevice *Instance::GetDevice(VkPhysicalDeviceType type)const
{
    for(PhysicalDevice *pd:physical_devices)
        if(pd->GetDeviceType()==type)
            return(pd);

    return(nullptr);
}
}//namespace hgl::render::vulkan

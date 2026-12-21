#ifndef HGL_GRAPH_VULKAN_INSTANCE_INCLUDE
#define HGL_GRAPH_VULKAN_INSTANCE_INCLUDE

#include<hgl/type/String.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/platform/Window.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/VKDebugOut.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{
    #define VK_BOOL1BIT(name)   bool name:1;
    struct CreateInstanceLayerInfo
    {
        struct
        {
            VK_BOOL1BIT(api_dump)
            VK_BOOL1BIT(device_simulation)
            VK_BOOL1BIT(monitor)
            VK_BOOL1BIT(screenshot)
            VK_BOOL1BIT(standard_validation)
            VK_BOOL1BIT(vktrace)
        }lunarg;

        struct
        {
            VK_BOOL1BIT(synchronization2)
            VK_BOOL1BIT(validation)
            VK_BOOL1BIT(profiles)
            VK_BOOL1BIT(debug_callbacks) ///< Release also request debug report/utils extensions for an explicit VKDebugOut
        }khronos;

        struct
        {
            VK_BOOL1BIT(switchable_graphics)
        }amd;

        struct
        {
            VK_BOOL1BIT(optimus)
        }nv;

        struct
        {
            VK_BOOL1BIT(steam_overlay)
            VK_BOOL1BIT(steam_fossilize)
        }valve;

        struct
        {
            VK_BOOL1BIT(Capture)
        }RenderDoc;

        struct
        {
            VK_BOOL1BIT(helper);
        }bandicam;
    };
    #undef VK_BOOL1BIT

    class Instance
    {
        VkInstance inst;

        VKDebugOut *debug_out;

        ManagedArray<PhysicalDevice> physical_devices;

    private:

        PFN_vkGetDeviceProcAddr GetDeviceProcAddr;

    private:

        friend Instance *CreateInstance(const U8String &app_name,VKDebugOut *out=nullptr,CreateInstanceLayerInfo *cili=nullptr);

        Instance(VkInstance,VKDebugOut *);

    public:

        virtual ~Instance();

                operator VkInstance (){return inst;}

        const   VkInstance                   GetVulkanInstance  ()const{return inst;}
        const   ManagedArray<PhysicalDevice> &GetDeviceList      ()const{return physical_devices;}
        const   PhysicalDevice *            GetDevice          (VkPhysicalDeviceType)const;

        template<typename T>
        T *GetInstanceProc(const char *name)
        {
            return reinterpret_cast<T>(vkGetInstanceProcAddr(inst,name));
        }

        template<typename T>
        T GetDeviceProc(VkDevice dev,const char *name)
        {
            if(!GetDeviceProcAddr)return(nullptr);

            return reinterpret_cast<T>(GetDeviceProcAddr(dev,name));
        }
    };//class Instance

            void                            InitVulkanInstanceProperties();
    const   bool                            CheckInstanceLayerSupport(const AnsiString &);
    const   bool                            CheckInstanceExtensionSupport(const AnsiString &);

    Instance *CreateInstance(const U8String &,VKDebugOut *,CreateInstanceLayerInfo *);                            ///<创建一个Vulkan实例
}//namespace hgl::render::vulkan
#endif//HGL_GRAPH_VULKAN_INSTANCE_INCLUDE

#include<hgl/scene/module/GraphModule.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/render/vulkan/Device.h>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::scene{

        ::hgl::render::vulkan::Device *      GraphModule::GetDevice          ()      {return graphics_context?graphics_context->GetDevice():nullptr;}
        VkDevice            GraphModule::GetVkDevice        ()const {return graphics_context?graphics_context->GetVkDevice():VK_NULL_HANDLE;}
const   ::hgl::render::vulkan::PhysicalDevice *   GraphModule::GetPhyDevice       ()const {return graphics_context?graphics_context->GetPhyDevice():nullptr;}
const   ::hgl::mtl::contract::PhysicalDeviceProfileLite *GraphModule::GetPhysicalDeviceProfile()const
{
        return graphics_context?graphics_context->GetPhysicalDeviceProfile():nullptr;
}
        ::hgl::render::vulkan::DeviceRuntimeState *     GraphModule::GetDevAttr         ()const {return graphics_context?graphics_context->GetDevAttr():nullptr;}
        ::hgl::render::vulkan::Surface *     GraphModule::GetSurface         ()const
        {
            auto *attr = graphics_context?graphics_context->GetDevAttr():nullptr;
            return attr?attr->surface:nullptr;
        }

                VkPipelineCache     GraphModule::GetPipelineCache   ()const
                {
                        auto *attr=graphics_context?graphics_context->GetDevAttr():nullptr;
                        return attr?attr->pipeline_cache:VK_NULL_HANDLE;
                }

}//namespace hgl::scene

#include<hgl/scene/module/GraphModule.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/vk/Device.h>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::scene{

        vk::Device *      GraphModule::GetDevice          ()      {return graphics_context?graphics_context->GetDevice():nullptr;}
        VkDevice            GraphModule::GetVkDevice        ()const {return graphics_context?graphics_context->GetVkDevice():VK_NULL_HANDLE;}
const   vk::PhysicalDevice *   GraphModule::GetPhyDevice       ()const {return graphics_context?graphics_context->GetPhyDevice():nullptr;}
const   ::hgl::mtl::contract::PhysicalDeviceProfileLite *GraphModule::GetPhysicalDeviceProfile()const
{
        return graphics_context?graphics_context->GetPhysicalDeviceProfile():nullptr;
}
        vk::DeviceRuntimeState *     GraphModule::GetDevAttr         ()const {return graphics_context?graphics_context->GetDevAttr():nullptr;}
        vk::Surface *     GraphModule::GetSurface         ()const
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

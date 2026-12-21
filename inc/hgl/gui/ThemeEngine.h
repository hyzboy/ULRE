#ifndef HGL_GUI_THEME_ENGINE_INCLUDE
#define HGL_GUI_THEME_ENGINE_INCLUDE

#include<hgl/type/RectScope.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/gui/ThemeForm.h>
#include <hgl/render/vulkan/VkFwd.h>
namespace hgl
{
    namespace gui
    {
        namespace vulkan
        {

        }//namespace vulkan

        constexpr VkFormat DefaultRenderTargetFormat=UPF_ABGR8;                ///<缺省窗体绘图表面格式

        class ThemeEngine
        {
        protected:

            ::hgl::render::vulkan::Device *device;

            ObjectMap<Form *,ThemeForm> form_list;

            ::hgl::render::vulkan::OffscreenRenderTarget *CreateRT(const uint32_t,const uint32_t,const VkFormat);

        protected:

            virtual ThemeForm *CreateForm(Form *,::hgl::render::vulkan::OffscreenRenderTarget *,::hgl::render::vulkan::RenderCmdBuffer *)=0;

            virtual bool Render(ThemeForm *);

        public:

            ThemeEngine(::hgl::render::vulkan::Device *dev){device=dev;}
            virtual ~ThemeEngine()=default;

            virtual bool Init()=0;
            virtual void Clear()=0;

            virtual bool Registry(Form *,const VkFormat format=DefaultRenderTargetFormat);
            virtual void Unregistry(Form *);
            virtual bool Resize(Form *,const uint32_t,const uint32_t,const VkFormat format=DefaultRenderTargetFormat);
            virtual bool Render(Form *);
        };//class ThemeEngine

//        ThemeEngine *CreateThemeEngine();
        ThemeEngine *GetDefaultThemeEngine();                                   ///<获取缺省主题引擎
    }//namespace gui
}//namespace hgl
#endif//HGL_GUI_THEME_ENGINE_INCLUDE

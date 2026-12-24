#ifndef HGL_GUI_THEME_FORM_INCLUDE
#define HGL_GUI_THEME_FORM_INCLUDE

#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/gui/Form.h>

namespace hgl
{
    namespace gui
    {
        using namespace hgl::scene;

        class ThemeForm
        {
        protected:

            Form *form;

            ::hgl::vulkan::OffscreenRenderTarget *render_target;
            ::hgl::vulkan::RenderCmdBuffer *cmd_buf;

        public:

            ThemeForm(Form *,::hgl::vulkan::OffscreenRenderTarget *,::hgl::vulkan::RenderCmdBuffer *);
            virtual ~ThemeForm();

                    ::hgl::vulkan::OffscreenRenderTarget *  GetRenderTarget(){return render_target;}
                    bool            SetRenderTarget(::hgl::vulkan::OffscreenRenderTarget *);

                    void            Resize(uint w,uint h);

                    bool            BeginRender();
            virtual bool            Render()=0;
                    bool            EndRender();
        };//class ThemeForm
    }//namespace gui
}//namespace hgl
#endif//HGL_GUI_THEME_FORM_INCLUDE

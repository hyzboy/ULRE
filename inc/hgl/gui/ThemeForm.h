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

            ::hgl::render::vulkan::OffscreenRenderTarget *render_target;
            ::hgl::render::vulkan::RenderCmdBuffer *cmd_buf;

        public:

            ThemeForm(Form *,::hgl::render::vulkan::OffscreenRenderTarget *,::hgl::render::vulkan::RenderCmdBuffer *);
            virtual ~ThemeForm();

                    ::hgl::render::vulkan::OffscreenRenderTarget *  GetRenderTarget(){return render_target;}
                    bool            SetRenderTarget(::hgl::render::vulkan::OffscreenRenderTarget *);

                    void            Resize(uint w,uint h);

                    bool            BeginRender();
            virtual bool            Render()=0;
                    bool            EndRender();
        };//class ThemeForm
    }//namespace gui
}//namespace hgl
#endif//HGL_GUI_THEME_FORM_INCLUDE

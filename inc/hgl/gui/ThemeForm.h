#ifndef HGL_GUI_THEME_FORM_INCLUDE
#define HGL_GUI_THEME_FORM_INCLUDE

#include<hgl/vk/VKRenderTarget.h>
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

            vk::RenderTarget *render_target;
            vk::RenderCmdBuffer *cmd_buf;

        public:

            ThemeForm(Form *,vk::RenderTarget *,vk::RenderCmdBuffer *);
            virtual ~ThemeForm();

                    vk::RenderTarget *  GetRenderTarget(){return render_target;}
                    bool            SetRenderTarget(vk::RenderTarget *);

                    void            Resize(uint w,uint h);

                    bool            BeginRender();
            virtual bool            Render()=0;
                    bool            EndRender();
        };//class ThemeForm
    }//namespace gui
}//namespace hgl
#endif//HGL_GUI_THEME_FORM_INCLUDE

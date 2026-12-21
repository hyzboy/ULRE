#pragma once

#include<hgl/gui/ThemeEngine.h>
#include<hgl/scene/pipeline/VKPipeline.h>
#include<hgl/type/UnorderedMap.h>
#include"DefaultThemeForm.h"

namespace hgl
{
    namespace gui
    {
        using namespace hgl::scene;

        class Form;     ///<窗体

        /**
         * 缺省GUI主题引擎
         */
        class DefaultThemeEngine:public ThemeEngine
        {
            struct
            {
                Material *material;
                ::hgl::render::vulkan::Pipeline *pieline;
            }panel;

        public:

            using ThemeEngine::ThemeEngine;
            virtual ~DefaultThemeEngine() override;

            bool Init() override;
            void Clear() override;

            ThemeForm *CreateForm(Form *,::hgl::render::vulkan::OffscreenRenderTarget *,::hgl::render::vulkan::RenderCmdBuffer *) override;

        public:

            void DrawPanel(::hgl::render::vulkan::RenderCmdBuffer *,const RectScope2f &);
        };//class DefaultThemeEngine:public ThemeEngine
    }//namespace gui
}//namespace hgl

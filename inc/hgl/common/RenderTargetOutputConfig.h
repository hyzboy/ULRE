#pragma once

#include<hgl/CoreType.h>

namespace hgl
{
    namespace render
    {
        struct RenderTargetOutputConfig
        {
            uint color;                 ///<要输出几个颜色缓冲区
            bool depth;                 ///<是否输出到深度缓冲区
            bool stencil;               ///<是否输出到模板缓冲区
        };
    }//namespace render
}//namespace hgl

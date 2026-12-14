#pragma once

#include<hgl/scene/font/FontSource.h>
#include<vector>
#include<windows.h>

namespace hgl::scene
{
    class WinBitmapFont:public FontBitmapDataSource
    {
        HDC hdc;
        HFONT hfont;

        GLYPHMETRICS gm;
        MAT2 mat;

        uint ggo;

        std::vector<uint8> buffer;

    public:

        WinBitmapFont(const Font &);
        ~WinBitmapFont();

        bool MakeCharBitmap(FontBitmap *,u32char) override;                 ///<产生字体数据
    };//class WinBitmapFont
}//namespace hgl::scene

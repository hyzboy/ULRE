#pragma once

#include <hgl/scene/font/FontSource.h>

#include <hgl/type/Smart.h>

#include <ft2build.h>
#include FT_FREETYPE_H

namespace hgl::scene
{
    /**
     * FreeType-based font bitmap implementation for cross-platform support.
     * Faces are loaded from an owned memory buffer so Unicode file paths do not
     * depend on the C runtime's active code page.
     */
    class FreeTypeBitmapFont : public FontBitmapDataSource
    {
        FT_Library ft_library = nullptr;
        FT_Face ft_face = nullptr;
        AutoDeleteArray<uint8> face_bytes;

        bool OpenFaceFile(const OSString &path, FT_Long face_index);
        bool ResolveAndOpen(const Font &f);
        void CloseFace();

    public:

        FreeTypeBitmapFont(const Font &f);
        ~FreeTypeBitmapFont();

        bool IsReady() const { return ft_face != nullptr; }
        bool MakeCharBitmap(FontBitmap *bmp, u32char ch) override;  ///< 产生字体数据
    }; // class FreeTypeBitmapFont
} // namespace hgl::scene

#include "FontDataSourceFreeType.h"

#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_SFNT_NAMES_H

#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <hgl/sync/Mutex.h>
#include <hgl/type/MemoryAlloc.h>
#include <hgl/type/MemoryUtil.h>
#include <hgl/type/Str.Comp.h>
#include <hgl/utf.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace hgl::scene
{
    namespace
    {
        bool EqualsAsciiIgnoreCase(const OSString &a, const OSString &b)
        {
            if (a.Length() != b.Length())
                return false;

            for (int i = 0; i < a.Length(); ++i)
            {
                os_char ca = a[i];
                os_char cb = b[i];
                if (ca >= 'A' && ca <= 'Z')
                    ca = static_cast<os_char>(ca - 'A' + 'a');
                if (cb >= 'A' && cb <= 'Z')
                    cb = static_cast<os_char>(cb - 'A' + 'a');
                if (ca != cb)
                    return false;
            }
            return true;
        }

        bool LooksLikeFontPath(const OSString &name)
        {
            for (int i = 0; i < name.Length(); ++i)
            {
                const os_char c = name[i];
                if (c == '/' || c == '\\' || c == ':')
                    return true;
            }
            return name.EndsWithIgnoreCase(OS_TEXT(".ttf"))
                || name.EndsWithIgnoreCase(OS_TEXT(".ttc"))
                || name.EndsWithIgnoreCase(OS_TEXT(".otf"));
        }

        bool IsFontFile(const OSString &path)
        {
            return path.EndsWithIgnoreCase(OS_TEXT(".ttf"))
                || path.EndsWithIgnoreCase(OS_TEXT(".ttc"))
                || path.EndsWithIgnoreCase(OS_TEXT(".otf"));
        }

        bool ReadFileBytes(const OSString &path, AutoDeleteArray<uint8> &bytes)
        {
            io::OpenFileInputStream opener(path);
            if (!opener)
                return false;

            const int64 size = opener->GetSize();
            if (size <= 0 || size > 0x7FFFFFFF)
                return false;

            if (!bytes.alloc(static_cast<size_t>(size)))
                return false;

            if (opener->Read(bytes.data(), size) != size)
            {
                bytes.Discard();
                return false;
            }
            return true;
        }

        bool SfntNameMatches(const FT_SfntName &entry, const OSString &requested)
        {
            // OpenType name IDs 1 and 16: family and typographic family.
            if (entry.name_id != 1 && entry.name_id != 16)
                return false;
            if (entry.platform_id != 0
                && !(entry.platform_id == 3 && (entry.encoding_id == 1 || entry.encoding_id == 10)))
                return false;

            const int len = static_cast<int>(entry.string_len / 2);
            if ((entry.string_len & 1u) != 0 || len != requested.Length())
                return false;

            for (int i = 0; i < len; ++i)
            {
                const FT_Byte hi = entry.string[i * 2];
                const FT_Byte lo = entry.string[i * 2 + 1];
                os_char candidate = static_cast<os_char>((hi << 8) | lo);
                os_char required = requested[i];
                if (candidate >= 'A' && candidate <= 'Z')
                    candidate = static_cast<os_char>(candidate - 'A' + 'a');
                if (required >= 'A' && required <= 'Z')
                    required = static_cast<os_char>(required - 'A' + 'a');
                if (candidate != required)
                    return false;
            }
            return true;
        }

        bool FaceHasFamily(const FT_Face face, const OSString &requested)
        {
            if (!face)
                return false;

            if (face->family_name)
            {
                const OSString family = ToOSString(face->family_name);
                if (EqualsAsciiIgnoreCase(family, requested))
                    return true;
            }

            const FT_UInt name_count = FT_Get_Sfnt_Name_Count(face);
            for (FT_UInt i = 0; i < name_count; ++i)
            {
                FT_SfntName entry{};
                if (FT_Get_Sfnt_Name(face, i, &entry) == 0
                    && SfntNameMatches(entry, requested))
                    return true;
            }
            return false;
        }

        int FaceStyleScore(const FT_Face face, const Font &font)
        {
            int score = 0;
            if (((face->style_flags & FT_STYLE_FLAG_BOLD) != 0) == font.bold)
                ++score;
            if (((face->style_flags & FT_STYLE_FLAG_ITALIC) != 0) == font.italic)
                ++score;
            return score;
        }

#ifdef _WIN32
        OSString GetWindowsFontsDirectory()
        {
            wchar_t windows_dir[MAX_PATH];
            const UINT len = GetWindowsDirectoryW(windows_dir, MAX_PATH);
            if (len == 0 || len >= MAX_PATH)
                return OSString();

            OSString fonts_dir(windows_dir);
            fonts_dir += OS_TEXT("\\Fonts");
            return fonts_dir;
        }

        struct WindowsFaceResolutionCache
        {
            hgl::Mutex lock;
            OSString requested;
            bool bold = false;
            bool italic = false;
            OSString path;
            FT_Long face_index = 0;
            bool valid = false;
        };

        WindowsFaceResolutionCache &GetFaceResolutionCache()
        {
            static WindowsFaceResolutionCache cache;
            return cache;
        }

        bool InspectFontFile(FT_Library library,
                             const OSString &path,
                             const OSString &requested,
                             const Font &font,
                             OSString &out_path,
                             FT_Long &out_face_index,
                             int &best_score)
        {
            AutoDeleteArray<uint8> bytes;
            if (!ReadFileBytes(path, bytes))
                return false;

            FT_Face first_face = nullptr;
            if (FT_New_Memory_Face(library, bytes.data(), static_cast<FT_Long>(bytes.length()), 0, &first_face) != 0)
                return false;

            const FT_Long face_count = first_face->num_faces;
            FT_Done_Face(first_face);

            for (FT_Long face_index = 0; face_index < face_count; ++face_index)
            {
                FT_Face face = nullptr;
                if (FT_New_Memory_Face(library, bytes.data(), static_cast<FT_Long>(bytes.length()), face_index, &face) != 0)
                    continue;

                if (FaceHasFamily(face, requested))
                {
                    const int score = FaceStyleScore(face, font);
                    if (score > best_score)
                    {
                        best_score = score;
                        out_path = path;
                        out_face_index = face_index;
                    }
                    FT_Done_Face(face);
                    if (best_score == 2)
                        return true;
                    continue;
                }
                FT_Done_Face(face);
            }
            return best_score == 2;
        }

        bool ResolveWindowsFamily(FT_Library library,
                                  const OSString &requested,
                                  const Font &font,
                                  OSString &out_path,
                                  FT_Long &out_face_index)
        {
            const OSString fonts_dir = GetWindowsFontsDirectory();
            if (fonts_dir.IsEmpty())
                return false;

            ValueArray<filesystem::FileInfo> files;
            if (filesystem::GetFileInfoList(files, fonts_dir, false, true, false) <= 0)
                return false;

            int best_score = -1;
            for (int i = 0; i < files.GetCount(); ++i)
            {
                if (!files[i].is_file)
                    continue;

                const OSString path(files[i].fullname);
                if (!IsFontFile(path))
                    continue;

                if (InspectFontFile(library, path, requested, font,
                                    out_path, out_face_index, best_score))
                    return true;
            }
            return !out_path.IsEmpty();
        }
#else
        bool ResolveGenericFamily(FT_Library library,
                                  const OSString &requested,
                                  OSString &out_path,
                                  FT_Long &out_face_index)
        {
            if (!requested.IsEmpty() && filesystem::FileExist(requested))
            {
                out_path = requested;
                out_face_index = 0;
                return true;
            }

            const char *fallbacks[] =
            {
                "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
                "/usr/share/fonts/TTF/DejaVuSans.ttf",
                "/System/Library/Fonts/Arial.ttf",
                "/usr/share/fonts/truetype/noto/NotoSans-Regular.ttf"
            };
            for (const char *path : fallbacks)
            {
                const OSString candidate(ToOSString(path));
                if (filesystem::FileExist(candidate))
                {
                    out_path = candidate;
                    out_face_index = 0;
                    return true;
                }
            }
            return false;
        }
#endif
    }

    void FreeTypeBitmapFont::CloseFace()
    {
        if (ft_face)
        {
            FT_Done_Face(ft_face);
            ft_face = nullptr;
        }
        face_bytes.Discard();
    }

    bool FreeTypeBitmapFont::OpenFaceFile(const OSString &path, const FT_Long face_index)
    {
        CloseFace();
        if (!ft_library || path.IsEmpty() || !ReadFileBytes(path, face_bytes))
            return false;

        FT_Face face = nullptr;
        if (FT_New_Memory_Face(ft_library, face_bytes.data(),
                               static_cast<FT_Long>(face_bytes.length()),
                               face_index, &face) != 0)
        {
            face_bytes.Discard();
            return false;
        }
        ft_face = face;
        return true;
    }

    bool FreeTypeBitmapFont::ResolveAndOpen(const Font &f)
    {
        const OSString requested(f.name);
        if (requested.IsEmpty())
            return false;

        if (filesystem::FileExist(requested))
            return OpenFaceFile(requested, 0);

#ifdef _WIN32
        WindowsFaceResolutionCache &cache = GetFaceResolutionCache();
        OSString cached_path;
        FT_Long cached_index = 0;
        bool has_cached = false;
        {
            hgl::MutexLock lock(&cache.lock);
            has_cached = cache.valid
                && cache.bold == f.bold
                && cache.italic == f.italic
                && cache.requested == requested;
            if (has_cached)
            {
                cached_path = cache.path;
                cached_index = cache.face_index;
            }
        }
        if (has_cached && OpenFaceFile(cached_path, cached_index))
            return true;

        if (LooksLikeFontPath(requested))
            return false;

        OSString path;
        FT_Long face_index = 0;
        if (!ResolveWindowsFamily(ft_library, requested, f, path, face_index))
            return false;

        {
            hgl::MutexLock lock(&cache.lock);
            cache.requested = requested;
            cache.bold = f.bold;
            cache.italic = f.italic;
            cache.path = path;
            cache.face_index = face_index;
            cache.valid = true;
        }
        return OpenFaceFile(path, face_index);
#else
        OSString path;
        FT_Long face_index = 0;
        if (!ResolveGenericFamily(ft_library, requested, path, face_index))
            return false;
        return OpenFaceFile(path, face_index);
#endif
    }

    FreeTypeBitmapFont::FreeTypeBitmapFont(const Font &f) : FontBitmapDataSource(f)
    {
        if (FT_Init_FreeType(&ft_library) != 0)
        {
            ft_library = nullptr;
            MLogErrorF(SceneFont, "[FreeTypeFont] Failed to initialize FreeType: size={}", f.height);
            return;
        }

        if (!ResolveAndOpen(f))
        {
            MLogErrorF(SceneFont, "[FreeTypeFont] Font face unavailable: name={} size={}",
                       ToU8String(OSString(f.name)).c_str(), f.height);
            CloseFace();
            FT_Done_FreeType(ft_library);
            ft_library = nullptr;
            return;
        }

        if (FT_Set_Pixel_Sizes(ft_face, f.width, f.height) != 0)
        {
            MLogErrorF(SceneFont, "[FreeTypeFont] Invalid pixel size: name={} width={} height={}",
                       ToU8String(OSString(f.name)).c_str(), f.width, f.height);
            CloseFace();
            FT_Done_FreeType(ft_library);
            ft_library = nullptr;
            return;
        }

        if (FT_Select_Charmap(ft_face, FT_ENCODING_UNICODE) != 0)
        {
            MLogErrorF(SceneFont, "[FreeTypeFont] Font has no Unicode charmap: name={}",
                       ToU8String(OSString(f.name)).c_str());
            CloseFace();
            FT_Done_FreeType(ft_library);
            ft_library = nullptr;
        }
    }

    FreeTypeBitmapFont::~FreeTypeBitmapFont()
    {
        CloseFace();
        if (ft_library)
        {
            FT_Done_FreeType(ft_library);
            ft_library = nullptr;
        }
    }

    bool FreeTypeBitmapFont::MakeCharBitmap(FontBitmap *bmp, u32char ch)
    {
        if (!ft_face || !ft_library || !bmp)
            return false;

        const FT_UInt glyph_index = FT_Get_Char_Index(ft_face, ch);
        if (glyph_index == 0)
            return false;

        if (FT_Load_Glyph(ft_face, glyph_index, FT_LOAD_DEFAULT) != 0)
            return false;

        if (FT_Render_Glyph(ft_face->glyph,
                            fnt.anti ? FT_RENDER_MODE_NORMAL : FT_RENDER_MODE_MONO) != 0)
            return false;

        const FT_GlyphSlot slot = ft_face->glyph;
        const FT_Bitmap &bitmap = slot->bitmap;

        bmp->metrics_info.w = (static_cast<int>(bitmap.width) + 3) & ~3;
        bmp->metrics_info.h = (static_cast<int>(bitmap.rows) + 3) & ~3;
        bmp->metrics_info.x = slot->bitmap_left;
        bmp->metrics_info.y = slot->bitmap_top;
        bmp->metrics_info.adv_x = slot->advance.x >> 6;
        bmp->metrics_info.adv_y = slot->advance.y >> 6;

        const int data_size = bmp->metrics_info.w * bmp->metrics_info.h;
        if (data_size <= 0)
        {
            bmp->data = nullptr;
            return true;
        }

        bmp->data = zero_new<uint8>(static_cast<size_t>(data_size));
        if (!bmp->data)
            return false;

        if (!bitmap.buffer || bitmap.width == 0 || bitmap.rows == 0)
            return true;

        if (bitmap.pixel_mode == FT_PIXEL_MODE_GRAY)
        {
            for (unsigned int y = 0; y < bitmap.rows && y < static_cast<unsigned int>(bmp->metrics_info.h); ++y)
            {
                const uint8 *src_row = bitmap.buffer + y * bitmap.pitch;
                uint8 *dst_row = bmp->data + y * bmp->metrics_info.w;
                for (unsigned int x = 0; x < bitmap.width && x < static_cast<unsigned int>(bmp->metrics_info.w); ++x)
                    dst_row[x] = src_row[x];
            }
        }
        else if (bitmap.pixel_mode == FT_PIXEL_MODE_MONO)
        {
            for (unsigned int y = 0; y < bitmap.rows && y < static_cast<unsigned int>(bmp->metrics_info.h); ++y)
            {
                const uint8 *src_row = bitmap.buffer + y * bitmap.pitch;
                uint8 *dst_row = bmp->data + y * bmp->metrics_info.w;
                for (unsigned int x = 0; x < bitmap.width && x < static_cast<unsigned int>(bmp->metrics_info.w); ++x)
                {
                    const int src_byte_idx = static_cast<int>(x >> 3);
                    const int src_bit_idx = 7 - static_cast<int>(x & 7);
                    const uint8 bit = (src_row[src_byte_idx] >> src_bit_idx) & 1;
                    dst_row[x] = bit ? 255 : 0;
                }
            }
        }

        return true;
    }

    FontDataSource *CreateFontSource(const Font &f)
    {
        AutoDelete<FreeTypeBitmapFont> font(new FreeTypeBitmapFont(f));
        if (!font->IsReady())
            return nullptr;
        return font.Finish();
    }
} // namespace hgl::scene

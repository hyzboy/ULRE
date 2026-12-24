// Windows FreeType backend: installed family/localized names, Unicode paths, and real glyph output.
#include <hgl/scene/font/FontSource.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestFontSourceFreeType 失败: %s", what);
        }
        return ok;
    }

    bool HasInk(const FontBitmap *bmp)
    {
        if (!bmp || !bmp->data || bmp->metrics_info.w <= 0 || bmp->metrics_info.h <= 0)
            return false;

        const int count = bmp->metrics_info.w * bmp->metrics_info.h;
        for (int i = 0; i < count; ++i)
            if (bmp->data[i] != 0)
                return true;
        return false;
    }

    bool SameBitmap(const FontBitmap *a, const FontBitmap *b)
    {
        if (!a || !b || !a->data || !b->data)
            return false;

        const CharMetricsInfo &ma = a->metrics_info;
        const CharMetricsInfo &mb = b->metrics_info;
        if (ma.w != mb.w || ma.h != mb.h || ma.x != mb.x || ma.y != mb.y
            || ma.adv_x != mb.adv_x || ma.adv_y != mb.adv_y)
            return false;

        for (int i = 0; i < ma.w * ma.h; ++i)
            if (a->data[i] != b->data[i])
                return false;
        return true;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestFontSourceFreeType"));

    const OSString regular_path(OS_TEXT("res\\font\\SourceHanSansSC\\SourceHanSansSC-Regular.otf"));
    const OSString bold_path(OS_TEXT("res\\font\\SourceHanSansSC\\SourceHanSansSC-Bold.otf"));
    Check(filesystem::FileExist(regular_path) && filesystem::FileExist(bold_path),
          "仓库必须提供 Source Han Sans 测试字体");

    // 1. Explicit Source Han Sans path with antialiased ASCII/CJK glyphs.
    {
        CloseFontSourceCache();
        FontSourceLease font = CreateFontSource(regular_path.c_str(), 32);
        if (!Check(static_cast<bool>(font), "必须能从仓库字体路径创建字体源"))
            return 1;

        Check(font->GetCharHeight() == 32, "字符高度沿用 Font.height");

        FontBitmap *latin = font->GetCharBitmap(U'A');
        Check(latin != nullptr && HasInk(latin), "ASCII A 必须生成非空位图");
        if (latin)
        {
            const CharMetricsInfo &metrics = latin->metrics_info;
            Check(metrics.w > 0 && metrics.h > 0 && (metrics.w % 4) == 0 && (metrics.h % 4) == 0,
                  "位图宽高保持四字节对齐");
            Check(metrics.adv_x > 0, "ASCII advance 必须为正");
            Check(metrics.x == 0 || metrics.x < 32, "字形水平偏移必须有效");
            Check(metrics.y > 0 && metrics.y <= 64, "字形基线偏移必须有效");
        }

        FontBitmap *cjk = font->GetCharBitmap(0x6D4B);
        Check(cjk != nullptr && HasInk(cjk), "CJK 测 必须生成非空位图");
        Check(font->GetCharBitmap(0x10FFFF) == nullptr, "字体不含的码点不得伪造字形");
        Check(font->GetCharBitmap(U' ') == nullptr, "空白字符仍交由排版层处理");

        FontSourceLease bold = CreateFontSource(bold_path.c_str(), 32);
        if (bold)
        {
            FontBitmap *bold_cjk = bold->GetCharBitmap(0x6D4B);
            Check(bold_cjk != nullptr && HasInk(bold_cjk), "粗体 CJK 必须生成非空位图");
            Check(!SameBitmap(cjk, bold_cjk), "Regular 与 Bold 字体文件的字形必须不同");
        }
        else
        {
            Check(false, "Source Han Sans Bold 必须可加载");
        }
    }

    // 2. Monochrome mode retains only 0/255 pixels.
    {
        CloseFontSourceCache();
        const Font mono_font(regular_path.c_str(), 0, 28, false, false, false);
        const FontHandle mono_handle = AcquireFontSourceHandle(mono_font);
        if (Check(mono_handle.IsValid(), "单色字体必须取得身份"))
        {
            FontSourceBorrow mono = BorrowFontSource(mono_handle);
            FontBitmap *glyph = mono.IsValid() ? mono->GetCharBitmap(U'M') : nullptr;
            if (Check(HasInk(glyph), "单色模式必须生成字形"))
            {
                bool binary = true;
                const int count = glyph->metrics_info.w * glyph->metrics_info.h;
                for (int i = 0; i < count; ++i)
                    if (glyph->data[i] != 0 && glyph->data[i] != 255)
                    {
                        binary = false;
                        break;
                    }
                Check(binary, "单色位图只能包含 0 或 255");
            }
        }
        Check(CloseFontSourceCache() == FontSourceSlotMap::CloseResult::Closed, "单色借用结束后缓存必须关闭");
    }

    // 3. Missing family/path must fail at creation and not poison the cache.
    {
        CloseFontSourceCache();
        FontSourceLease missing_family = CreateFontSource(OS_TEXT("ULRE_NoSuchFontFamily_7E4A"), 20);
        Check(!static_cast<bool>(missing_family), "不存在的族名必须创建失败");
        FontSourceLease missing_path = CreateFontSource(OS_TEXT("C:\\ULRE\\missing_font_7E4A.ttf"), 20);
        Check(!static_cast<bool>(missing_path), "不存在的字体路径必须创建失败");

        FontSourceLease valid = CreateFontSource(regular_path.c_str(), 24);
        Check(static_cast<bool>(valid), "失败尝试后有效字体仍必须可创建");
        if (valid)
            Check(HasInk(valid->GetCharBitmap(U'A')), "有效字体必须继续生成字形");
    }

#ifdef _WIN32
    // 4. Unicode path loading, using an owned copy of the repository font.
    {
        wchar_t temp_dir[MAX_PATH];
        const DWORD temp_len = GetTempPathW(MAX_PATH, temp_dir);
        OSString temp_path(temp_dir);
        temp_path += OS_TEXT("ULRE_FreeType_测试.otf");
        const bool copied = temp_len > 0
            && CopyFileW(regular_path.c_str(), temp_path.c_str(), FALSE) != 0;
        if (Check(copied, "必须能准备 Unicode 路径测试字体"))
        {
            CloseFontSourceCache();
            FontSourceLease font = CreateFontSource(temp_path.c_str(), 24);
            Check(static_cast<bool>(font), "必须能从 Unicode 路径加载字体");
            if (font)
                Check(HasInk(font->GetCharBitmap(0x6D4B)), "Unicode 路径字体必须生成有效 CJK 字形");
            DeleteFileW(temp_path.c_str());
        }
    }

    // 5. Installed localized family name resolves through real SFNT family names.
    {
        CloseFontSourceCache();
        FontSourceLease font = CreateFontSource(OS_TEXT("微软雅黑"), 26);
        if (Check(static_cast<bool>(font), "必须按本地化族名创建字体源"))
            Check(HasInk(font->GetCharBitmap(0x6D4B)), "本地化族名字体必须生成有效 CJK 字形");
    }

    // 6. Style selection produces distinct faces for normal/bold/italic requests.
    {
        CloseFontSourceCache();
        const Font normal_font(OS_TEXT("Arial"), 0, 28, false, false, true);
        const Font bold_font(OS_TEXT("Arial"), 0, 28, true, false, true);
        const Font italic_font(OS_TEXT("Arial"), 0, 28, false, true, true);

        const FontHandle normal_handle = AcquireFontSourceHandle(normal_font);
        const FontHandle bold_handle = AcquireFontSourceHandle(bold_font);
        const FontHandle italic_handle = AcquireFontSourceHandle(italic_font);
        Check(normal_handle.IsValid() && bold_handle.IsValid() && italic_handle.IsValid(),
              "普通/粗体/斜体都必须取得字体身份");

        if (normal_handle.IsValid() && bold_handle.IsValid() && italic_handle.IsValid())
        {
            FontSourceBorrow normal = BorrowFontSource(normal_handle);
            FontSourceBorrow bold = BorrowFontSource(bold_handle);
            FontSourceBorrow italic = BorrowFontSource(italic_handle);
            if (Check(normal.IsValid() && bold.IsValid() && italic.IsValid(), "样式字体借用必须有效"))
            {
                FontBitmap *nb = normal->GetCharBitmap(U'A');
                FontBitmap *bb = bold->GetCharBitmap(U'A');
                FontBitmap *ib = italic->GetCharBitmap(U'A');
                Check(HasInk(nb) && HasInk(bb) && HasInk(ib), "三种样式都必须生成字形");
                Check(!SameBitmap(nb, bb), "粗体必须选用不同 face 而不是普通字重");
                Check(!SameBitmap(nb, ib), "斜体必须选用不同 face 而不是正体");
            }
        }
        Check(CloseFontSourceCache() == FontSourceSlotMap::CloseResult::Closed, "样式借用结束后缓存必须关闭");
    }
#endif

    if (g_failed != 0)
    {
        GLogError(u8"TestFontSourceFreeType 失败 %d 项 / %d 项", g_failed, g_checks);
        return 1;
    }

    GLogInfo(u8"TestFontSourceFreeType 全部通过：%d 项断言", g_checks);
    return 0;
}

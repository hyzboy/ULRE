// TestImageViewLifecycle.cpp —— c21-images：图像视图的身份、借用与图像本体销毁前置
//
// 背景（分层边界，必须守住）：
//   · 「图像本体身份」= `TextureObjectTag`（纹理壳体随重建换代）；
//   · 「纹理资产身份」= `TextureAssetTag`（材质引用哪份资产）；
//   · 「视图身份」= `ImageViewTag`（本节点新增）。
// 一块 `VkImage` 可以有多张视图：附件视图、bindless 采样视图（`sampled_usage`）、
// 以及 bindless 伴生视图（2D=单层 `2D_ARRAY`，Cube=6 层 `CUBE_ARRAY`）。它们共享
// 同一个 `VkImage`，但各自持有一份独立的 `VkImageView` ⇒ 必须能**各自**退休；
// 而图像本体只能在「该纹理的视图借用清零」之后销毁。
//
// 本节点**不**做采样用途逐次登记（那是 c23/c24 的边界），只收口：
//   IV-1 视图有独立身份标签与句柄类型（同类不同域，不与本体/资产互相冒充）
//   IV-2 视图身份表与借用原语复用统一设施（GenerationalSlotMap / ResourceBorrow）
//   IV-3 所有者契约新增登记/释放钩子，且默认实现保持离线工具原有行为
//   IV-4 纹理析构经所有者释放视图；未登记时回退直接删除（接线前行为不变）
//   IV-5 主视图在纹理构造时登记、伴生视图在创建后登记，身份回填到 TextureData
//   IV-6 管理器按视图借用裁决图像本体销毁（帧边界重试 + 关闭期 fail-closed 上报）
//
// 诚实边界：`ImageView` 需要真实 `VkDevice` 才能构造，因此「多视图各自退休」的行为
// 由统一的槽表/借用设施保证（其行为已由 `TestResourceHandleCore` /
// `TestResourceBorrow` / `TestSlotMapCapacity` 覆盖），本用例钉的是**接线与顺序**。

#include <hgl/type/String.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

namespace
{
    using namespace hgl;

    int g_failed    = 0;
    int g_passed    = 0;
    int g_phase     = 0;
    int g_first_fail = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            if (g_failed == 0)
                g_first_fail = g_phase;

            ++g_failed;
            GLogError(u8"TestImageViewLifecycle 失败（阶段 %d）: %s", g_phase, what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if (!fis || fis->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    int CountOccurrences(const AnsiString &src, const char *needle)
    {
        const int   len = static_cast<int>(strlen(needle));
        const char *p   = src.c_str();
        int         n   = 0;

        while (p && (p = strstr(p, needle)) != nullptr)
        {
            ++n;
            p += len;
        }

        return n;
    }

    /// IV-1：标签与句柄（同类不同域，不与本体/资产互相冒充）
    void TestIdentityTag(const AnsiString &handle_hdr)
    {
        Check(strstr(handle_hdr.c_str(), "struct ImageViewTag {};") != nullptr,
              "IV-1 必须有独立的视图身份标签");
        Check(strstr(handle_hdr.c_str(),
                     "struct ResourceKindOf<ImageViewTag>       { static constexpr ResourceKind value = ResourceKind::Texture; };") != nullptr,
              "IV-1 视图映射到纹理类别（同族），但靠独立域区分");
        Check(strstr(handle_hdr.c_str(), "using ImageViewHandle       = ResourceHandle<ImageViewTag>;") != nullptr,
              "IV-1 必须发出强类型视图句柄");

        // 三种句柄互不冒充：类型不同 ⇒ 编译期就挡下。
        Check(!SegmentContains(handle_hdr, "using ImageViewHandle", "\n",
                               "ResourceHandle<TextureObjectTag>"),
              "IV-1 视图句柄不得与本体句柄同型");
    }

    /// IV-2：复用统一身份/借用设施
    void TestReusesSharedPrimitives(const AnsiString &view_hdr)
    {
        Check(strstr(view_hdr.c_str(), "#include<hgl/core/GenerationalSlotMap.h>") != nullptr,
              "IV-2 视图身份必须复用代际槽表");
        Check(strstr(view_hdr.c_str(), "#include<hgl/core/ResourceBorrow.h>") != nullptr,
              "IV-2 视图借用必须复用统一借用原语");
        Check(strstr(view_hdr.c_str(), "using ImageViewSlotMap = GenerationalSlotMap<ImageViewTag,ImageView>;") != nullptr,
              "IV-2 视图身份表只声明一处");
        Check(strstr(view_hdr.c_str(), "using ImageViewBorrow  = ResourceBorrow<ImageViewTag,ImageView>;") != nullptr,
              "IV-2 视图借用只声明一处");
    }

    /// IV-3/IV-4/IV-5：所有者契约与纹理侧接线
    void TestOwnerContractAndTextureWiring(const AnsiString &owner_hdr, const AnsiString &tex_cpp,
                                           const AnsiString &tex_hdr, const AnsiString &data_hdr)
    {
        Check(strstr(owner_hdr.c_str(), "virtual ImageViewHandle RegisterImageView(ImageView *)") != nullptr,
              "IV-3 所有者契约必须有视图登记钩子");
        Check(SegmentContains(owner_hdr, "virtual ImageViewHandle RegisterImageView(ImageView *)", "}",
                              "return ImageViewHandle();"),
              "IV-3 默认登记返回无效句柄（离线工具/单元自建行为不变）");

        Check(strstr(owner_hdr.c_str(), "virtual bool ReleaseImageView(ImageView *)") != nullptr,
              "IV-3 所有者契约必须有视图释放钩子");
        Check(SegmentContains(owner_hdr, "virtual bool ReleaseImageView(ImageView *)", "}",
                              "return false;"),
              "IV-3 默认释放返回 false ⇒ 调用方直接删除（接线前行为不变）");

        // IV-4：析构必须经所有者、且未受理时回退直接删除。
        Check(CountOccurrences(tex_cpp, "owner->ReleaseImageView(") == 2,
              "IV-4 两张视图都必须经所有者释放（主视图 + 伴生视图）");
        Check(CountOccurrences(tex_cpp, "!owner || !owner->ReleaseImageView(") == 2,
              "IV-4 无所有者/未登记必须回退直接删除");

        // IV-5：主视图在构造时登记，伴生视图创建后登记，身份回填 TextureData。
        Check(SegmentContains(tex_hdr, "Texture(TextureOwner *tm,const TextureID &id,TextureData *td)", "\n    }",
                              "data->main_view_handle = owner->RegisterImageView(data->image_view);"),
              "IV-5 主视图必须在纹理构造时登记（唯一入口）");
        Check(CountOccurrences(tex_cpp, "data->array_view_handle = owner->RegisterImageView(") == 2,
              "IV-5 两张伴生视图（2D / Cube）创建后都必须登记身份");
        Check(strstr(data_hdr.c_str(), "ImageViewHandle     main_view_handle;") != nullptr
              && strstr(data_hdr.c_str(), "ImageViewHandle     array_view_handle;") != nullptr,
              "IV-5 身份必须回填到 TextureData（供借用裁决按纹理定位）");
    }

    /// IV-6：管理器裁决图像本体销毁
    void TestManagerAdjudicatesImageDestruction(const AnsiString &tex_hdr, const AnsiString &tex_cpp)
    {
        Check(strstr(tex_hdr.c_str(), "ImageViewSlotMap image_view_slots;") != nullptr,
              "IV-6 管理器必须拥有视图身份表");
        Check(SegmentContains(tex_cpp, "ImageViewHandle TextureManager::RegisterImageView", "\n}",
                              "domains.Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture))"),
              "IV-6 视图身份必须分配独立域（不与本体/资产串联）");
        Check(SegmentContains(tex_cpp, "ImageViewHandle TextureManager::RegisterImageView", "\n}",
                              "image_view_slots.Acquire(view)"),
              "IV-6 登记必须走统一槽表，不得另建旁表");

        Check(SegmentContains(tex_cpp, "bool TextureManager::ReleaseImageView", "\n}",
                              "ReleaseResult::DeferredUses"),
              "IV-6 借用中释放必须推迟（不得提前销毁视图）");
        Check(!SegmentContains(tex_cpp, "case ImageViewSlotMap::ReleaseResult::DeferredUses",
                               "\n        default:",
                               "delete payload;"),
              "IV-6 推迟分支不得销毁仍被借用的视图");

        Check(SegmentContains(tex_cpp, "uint32 TextureManager::BorrowedViewCountOf", "\n}",
                              "GetMainViewHandle()"),
              "IV-6 借用裁决必须按该纹理的视图身份精确计数（不用全局借用数近似）");
        Check(SegmentContains(tex_cpp, "uint32 TextureManager::BorrowedViewCountOf", "\n}",
                              "GetArrayViewHandle()"),
              "IV-6 伴生视图的借用也必须计入");
        Check(strstr(tex_hdr.c_str(), "void DrainDeferredImageViews();") != nullptr,
              "IV-6 必须提供推迟视图的收割入口");

        // 帧边界：借用在手 ⇒ 留在待删表重试，绝不销毁图像本体。
        Check(SegmentContains(tex_cpp, "BorrowedViewCountOf(pending.texture)!=0", "pending.texture);",
                              "remain.Add(pending);"),
              "IV-6 帧边界回收必须按视图借用延期图像本体");
        // 关闭期：借用未清 ⇒ 保留并上报，不得静默当作干净。
        Check(SegmentContains(tex_cpp, "ValueArray<::hgl::render::vulkan::Texture *> view_blocked;", "pending_texture_deletes_.Clear();",
                              "BorrowedViewCountOf(tex)"),
              "IV-6 关闭期必须按视图借用 fail-closed");
        Check(SegmentContains(tex_cpp, "if(!view_blocked.IsEmpty())", "DrainDeferredImageViews();",
                              "view_blocked.GetCount()"),
              "IV-6 关闭期必须如实上报被视图借用拦下的图像数");
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestImageViewLifecycle"));

    AnsiString handle_hdr;
    AnsiString view_hdr;
    AnsiString owner_hdr;
    AnsiString tex_hdr;
    AnsiString tex_cpp;
    AnsiString data_hdr;
    AnsiString manager_hdr;
    AnsiString manager_cpp;

    if (!ReadSource(OS_TEXT("inc/hgl/core/ResourceHandle.h"), handle_hdr) ||
        !ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKImageView.h"), view_hdr) ||
        !ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKTextureOwner.h"), owner_hdr) ||
        !ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKTexture.h"), tex_hdr) ||
        !ReadSource(OS_TEXT("src/Render/Vulkan/VKTexture.cpp"), tex_cpp) ||
        !ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKTextureCreateInfo.h"), data_hdr) ||
        !ReadSource(OS_TEXT("inc/hgl/scene/module/TextureManager.h"), manager_hdr) ||
        !ReadSource(OS_TEXT("src/Scene/module/TextureManager.cpp"), manager_cpp))
    {
        GLogError(u8"TestImageViewLifecycle: 读取相关源文件失败");
        return 9;
    }

    g_phase = 1; TestIdentityTag(handle_hdr);
    g_phase = 2; TestReusesSharedPrimitives(view_hdr);
    g_phase = 3; TestOwnerContractAndTextureWiring(owner_hdr, tex_cpp, tex_hdr, data_hdr);
    g_phase = 4; TestManagerAdjudicatesImageDestruction(manager_hdr, manager_cpp);

    if (g_failed == 0)
    {
        GLogInfo(u8"TestImageViewLifecycle 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestImageViewLifecycle 失败 %d 项（通过 %d 项），首个失败阶段 %d",
              g_failed, g_passed, g_first_fail);
    return g_first_fail;
}

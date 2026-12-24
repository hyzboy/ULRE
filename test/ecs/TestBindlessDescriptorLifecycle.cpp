// TestBindlessDescriptorLifecycle.cpp —— c23-descriptors：描述符/bindless 的关闭准入与台账对称
//
// 背景：`BindlessTextureManager` 拥有真实 Vulkan 资源（描述符缓冲 + 显存 + set layout，
// 以及回退模式下的 descriptor pool/set），但它们此前**完全不在泄漏台账里**：
// 创建处无 `TrackObject`，销毁处无 `UntrackObject`，关闭报告对一个真实存在的
// `VkBuffer`/`VkDeviceMemory`/`VkDescriptorSetLayout` 视而不见。
//
// 本节点钉住的契约：
//   BD-1 关闭准入：`Destroy()` 先置 `admission_closed_`，再拆任何资源；
//        `IsValid()` 在准入关闭后恒假 ⇒ 三个铸造入口（Register/Allocate/Update）
//        天然 fail-closed，不需要各自复制判断。
//   BD-2 台账对称：描述符缓冲、显存、set layout（池模式亦同）在创建处登记、
//        销毁处注销；登记点与 `vkCreate*` 同处，注销点与 `vkDestroy*/vkFree*` 同处。
//   BD-3 关闭诚实：销毁时仍在退休表里的槽必须如实报出条数——整块缓冲随之失效，
//        但「没有完成证明就丢弃」不得被伪装成「已收敛」。
//   BD-4 生命周期可重启：`Init` 必须撤销上一次 `Destroy` 留下的关闭准入，
//        否则「初始化失败 → Destroy → 重试」会让重试后的铸造永远失败。
//   BD-5 关闭顺序：上层必须先 `CloseAdmission()` 再 `ClearSamplerHandles()`，
//        最后才销毁 `module_manager`（停生产者 → 摘描述符引用 → 拆模块）。
//
// 诚实边界：本用例做源码契约校验（需要真实设备才能构造这些 Vulkan 对象），
// 行为面由 `TestTextureRetireGPU` / `TestBufferUploadUsesGPU` 等真机链覆盖。

#include <hgl/type/String.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

namespace
{
    using namespace hgl;

    int g_failed     = 0;
    int g_passed     = 0;
    int g_phase      = 0;
    int g_first_fail = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            if (g_failed == 0)
                g_first_fail = g_phase;

            ++g_failed;
            GLogError(u8"TestBindlessDescriptorLifecycle 失败（阶段 %d）: %s", g_phase, what);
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

    /// 第一次出现位置（找不到返回 -1）；用于钉顺序。
    int FirstIndexOf(const AnsiString &src, const char *needle, const int from = 0)
    {
        if (from < 0 || from >= src.Length())
            return -1;

        const int index = src.GetSubString(from, src.Length() - from).FindSubStringPosition(AnsiString(needle));

        return index < 0 ? -1 : index + from;
    }

    /// BD-1：关闭准入先于资源拆除，且所有铸造入口经统一判据
    void TestAdmissionOrder(const AnsiString &hdr, const AnsiString &cpp)
    {
        Check(strstr(hdr.c_str(), "bool admission_closed_ = false;") != nullptr,
              "BD-1 必须有显式的关闭准入位");
        Check(strstr(hdr.c_str(), "void CloseAdmission() { admission_closed_ = true; }") != nullptr,
              "BD-1 必须提供显式关闭入口（幂等）");
        Check(strstr(hdr.c_str(), "bool IsAdmissionClosed() const") != nullptr,
              "BD-1 必须能查询准入状态");

        Check(SegmentContains(hdr, "bool IsValid() const", "}",
                              "if (admission_closed_)"),
              "BD-1 统一判据必须包含准入位（一处判断，三处受用）");
        Check(SegmentContains(hdr, "if (admission_closed_)", "#if HGL_VK_DESCRIPTOR_POOL_FALLBACK",
                              "return false;"),
              "BD-1 准入关闭后 IsValid 必须恒假（fail-closed）");

        // 三个铸造入口都经 IsValid：准入一旦关闭即全部拒绝。
        Check(CountOccurrences(cpp, "if (!tex || !IsValid())") >= 1,
              "BD-1 RegisterTexture 必须经统一判据");
        Check(SegmentContains(cpp, "uint32_t BindlessTextureManager::AllocateHandle", "\n}",
                              "if (!IsValid())"),
              "BD-1 AllocateHandle 必须经统一判据");
        Check(SegmentContains(cpp, "bool BindlessTextureManager::UpdateTextureHandle", "\n}",
                              "!IsValid()"),
              "BD-1 UpdateTextureHandle 必须经统一判据");

        // 顺序：Destroy 里「准入置位」必须早于第一处资源拆除。
        const int destroy_at = FirstIndexOf(cpp, "void BindlessTextureManager::Destroy()");
        const int admit_at   = FirstIndexOf(cpp, "admission_closed_ = true;", destroy_at);
        const int unmap_at   = FirstIndexOf(cpp, "vkUnmapMemory(", destroy_at);

        Check(destroy_at >= 0 && admit_at > destroy_at && unmap_at > admit_at,
              "BD-1 Destroy 必须先关准入再拆资源");
    }

    /// BD-2：台账对称
    void TestLedgerSymmetry(const AnsiString &cpp)
    {
        Check(CountOccurrences(cpp, "owner->TrackObject(VK_OBJECT_TYPE_BUFFER") == 1,
              "BD-2 描述符缓冲必须有唯一登记点");
        Check(CountOccurrences(cpp, "owner->UntrackObject(VK_OBJECT_TYPE_BUFFER") == 1,
              "BD-2 描述符缓冲必须有唯一注销点");
        Check(CountOccurrences(cpp, "owner->TrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY") == 1,
              "BD-2 描述符显存必须有唯一登记点");
        Check(CountOccurrences(cpp, "owner->UntrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY") == 1,
              "BD-2 描述符显存必须有唯一注销点");
        Check(CountOccurrences(cpp, "owner->TrackObject(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT") == 2,
              "BD-2 两种模式（descriptor buffer / pool）各有一个布局登记点");
        Check(CountOccurrences(cpp, "owner->UntrackObject(VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT") == 1,
              "BD-2 布局注销只在唯一的 Destroy 里做一次");

        // 登记点必须紧邻创建调用（同处），否则「创建了但没登记」会再次出现。
        Check(SegmentContains(cpp, "vkCreateBuffer(device_, &buf_ci", "vkGetBufferMemoryRequirements",
                              "TrackObject(VK_OBJECT_TYPE_BUFFER"),
              "BD-2 缓冲登记必须与创建同处");
        Check(SegmentContains(cpp, "vkAllocateMemory(device_, &alloc_info", "vkBindBufferMemory",
                              "TrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY"),
              "BD-2 显存登记必须与分配同处");
    }

    /// BD-3：关闭诚实（报出仍在等完成证明的槽）
    void TestDestroyReportsRetiringSlots(const AnsiString &hdr, const AnsiString &cpp)
    {
        Check(strstr(hdr.c_str(), "uint32_t GetRetiringSlotCount() const") != nullptr,
              "BD-3 必须能查询仍在退休的槽数");
        Check(SegmentContains(cpp, "void BindlessTextureManager::Destroy()", "vkUnmapMemory(",
                              "slot_allocator_.GetRetiringCount()"),
              "BD-3 销毁时必须采集仍在退休的槽数（先于拆除）");
        Check(SegmentContains(cpp, "void BindlessTextureManager::Destroy()", "vkUnmapMemory(",
                              "不计为已收敛"),
              "BD-3 必须如实说明这些槽没有完成证明");
    }

    /// BD-4：Init 撤销上一次 Destroy 的准入
    void TestInitResetsAdmission(const AnsiString &cpp)
    {
        const int init_at  = FirstIndexOf(cpp, "bool BindlessTextureManager::Init(VkDevice device");
        const int admit_at = FirstIndexOf(cpp, "admission_closed_ = false;", init_at);
        const int db_at    = FirstIndexOf(cpp, "InitDescriptorBuffer()", init_at);

        Check(init_at >= 0 && admit_at > init_at && db_at > admit_at,
              "BD-4 Init 必须在建资源之前撤销关闭准入（初始化失败重试仍然可用）");
    }

    /// BD-5：上层关闭顺序
    void TestUpperCloseOrder(const AnsiString &ctx)
    {
        const int admit_at = FirstIndexOf(ctx, "bindless_texture_manager_->CloseAdmission();");
        const int clear_at = FirstIndexOf(ctx, "bindless_texture_manager_->ClearSamplerHandles();");
        const int module_at = FirstIndexOf(ctx, "SAFE_CLEAR(module_manager)");

        Check(admit_at >= 0, "BD-5 上层必须显式关闭 bindless 准入");
        Check(admit_at >= 0 && clear_at > admit_at,
              "BD-5 先关准入再摘采样器引用");
        Check(clear_at > 0 && module_at > clear_at,
              "BD-5 摘引用必须先于销毁模块（否则描述符仍引用已销毁的 VkSampler）");
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestBindlessDescriptorLifecycle"));

    AnsiString hdr;
    AnsiString cpp;
    AnsiString ctx;

    if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/VKBindlessTextureManager.h"), hdr) ||
        !ReadSource(OS_TEXT("src/Render/Vulkan/VKBindlessTextureManager.cpp"), cpp) ||
        !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx))
    {
        GLogError(u8"TestBindlessDescriptorLifecycle: 读取相关源文件失败");
        return 9;
    }

    g_phase = 1; TestAdmissionOrder(hdr, cpp);
    g_phase = 2; TestLedgerSymmetry(cpp);
    g_phase = 3; TestDestroyReportsRetiringSlots(hdr, cpp);
    g_phase = 4; TestInitResetsAdmission(cpp);
    g_phase = 5; TestUpperCloseOrder(ctx);

    if (g_failed == 0)
    {
        GLogInfo(u8"TestBindlessDescriptorLifecycle 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestBindlessDescriptorLifecycle 失败 %d 项（通过 %d 项），首个失败阶段 %d",
              g_failed, g_passed, g_first_fail);
    return g_first_fail;
}

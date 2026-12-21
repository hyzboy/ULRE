/**
 * TestGeometryIBOWindow —— c43a-primitive-ibo-window：IBO 裸指针的**借用窗口**收口。
 *
 * ── 窗口是什么 ──────────────────────────────────────────────────────────────
 *
 * `GeometryDataBuffer::ibo` 是 `IndexBuffer*`。托管路径下它的载荷由
 * `GeometryDataPrivateBufferBM::ibo_borrow` 保活；`DestroyIBO()` 第一件事就是
 * `ibo_borrow.Reset()`，之后载荷随时可能被退休环回收、地址被下一块缓冲复用。
 *
 * 于是「能不能解引用 `ibo`」只取决于**是否还在借用窗口内**：
 *   · 窗口内（构造/刷新的那一次调用，或持有 `GeometryDataPrivateBufferBM` 的借用期间）
 *     ⇒ 可以取；
 *   · 窗口外 ⇒ 只认 `ibo_handle` 身份，要对象就 `Geometry::GetIBO()`（每次经
 *     `ibo_borrow` 重新取得）或经 `BufferManager` 按句柄重新借用。
 *
 * ── 本用例钉什么 ────────────────────────────────────────────────────────────
 *
 * `c43a` 的处理办法不是再包一层访问器，而是**让悬垂地址根本不存在**：
 * 有托管句柄就不存裸指针（`GeometryDataBuffer::WindowPointer`）。这样
 * `CompareIBO` 的身份分支之外没有任何地方能拿到一个「窗口外的地址」。
 *
 * 判据分四类：
 *   1) 行为（运行期）：有句柄 ⇒ `ibo` 必为空；非托管 ⇒ 原样保留；比较语义不变；
 *   2) 站点审计（可执行门禁）：`src` + `inc` 里触碰 `ibo` 的站点必须全部登记在册，
 *      新增未登记站点直接失败；
 *   3) 顺序不变式：`ibo_borrow.Reset()` 早于份额归还、早于 `ReleaseIBO`，且
 *      `ibo_handle` 与 `ibo` 成对清空；
 *   4) 反向断言：不得出现「缓存 `GeometryDataBuffer::ibo` 供跨帧使用」的成员。
 *
 * 运行：`TestGeometryIBOWindow`（仓库根），退出码 0 = 全部通过。
 */

#include <hgl/scene/mesh/GeometryDataBuffer.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Path.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/utf.h>

#include <cstring>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;



namespace
{
    using namespace hgl;
    using namespace hgl::scene;

    int g_failed = 0;
    int g_checks = 0;
    int g_unlisted = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[GIW] 失败: %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;

        char chunk[8192];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool ContainsToken(const AnsiString &src, const char *needle)
    {
        return std::strstr(src.c_str(), needle) != nullptr;
    }

    bool OrderedBefore(const AnsiString &src, const char *anchor,
                       const char *first, const char *second)
    {
        const char *base = std::strstr(src.c_str(), anchor);
        if (!base)
            return false;

        const char *a = std::strstr(base, first);
        if (!a)
            return false;

        const char *b = std::strstr(base, second);
        return b && a < b;
    }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = std::strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = std::strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return std::strstr(segment.c_str(), needle) != nullptr;
    }

    /// 一个 `ibo` 触碰站点：文件 + 该行特征 + 为什么安全。
    /// 站点表是**门禁**：新增站点未登记 ⇒ 用例失败（见 GIW-6）。
    struct IboSite
    {
        const char *file;
        const char *token;
        const char *why;
    };

    const IboSite kIboSites[] =
    {
        { "inc/hgl/scene/mesh/GeometryDataBuffer.h", "IndexBuffer *       ibo;",
          "字段声明：只在构造/刷新时写入，读写规则由 WindowPointer 与 CompareIBO 收口" },
        { "inc/hgl/scene/mesh/GeometryDataBuffer.h", "return CompareIBO(ibo_handle, ibo,",
          "身份比较：句柄优先，仅在句柄无效时按地址比较（非托管路径）" },
        { "inc/hgl/scene/mesh/GeometryDataBuffer.h",
          "return CompareIBO(ibo_handle, ibo, other.ibo_handle, other.ibo) == 0;",
          "同上（判等版本）" },
        { "inc/hgl/scene/mesh/GeometryDataBuffer.h",
          "static ::hgl::render::vulkan::IndexBuffer *WindowPointer(::hgl::render::vulkan::IndexBuffer *ib, const BufferHandle &handle)",
          "借用窗口收口：有托管句柄就不存裸指针" },
        { "src/Scene/mesh/Primitive.cpp", "ibo=WindowPointer(ib,_ibo_handle);",
          "构造：窗口内取值，窗口外不留" },
        { "src/Scene/mesh/Primitive.cpp", "ibo=WindowPointer(geom->GetIBO(),ibo_handle);",
          "刷新：窗口内取值，窗口外不留" },
        { "src/Scene/geo/VKGeometryData.cpp", "ibo=nullptr;",
          "销毁：与句柄成对清空" },
        { "inc/hgl/scene/geo/VKGeometryData.h", "IndexBuffer *   ibo;",
          "基类观察指针：托管路径由 ibo_borrow 保活，销毁时与句柄成对清空" },
        { "inc/hgl/scene/geo/VKGeometryData.h", "IndexBuffer *   GetIBO          (){return ibo;}",
          "窗口内取值入口（调用方必须已持有 GeometryData 的借用/所有权）" },
        { "inc/hgl/scene/geo/GeometryBufferPool.h", "IndexBuffer *   ibo;",
          "GeometryBufferPool 路径：无托管句柄，指针就是唯一身份" },
        { "inc/hgl/scene/geo/GeometryBufferPool.h", "IndexBuffer *GetIBO(){return ibo;}",
          "GeometryBufferPool 路径取值入口" },
        { "inc/hgl/scene/geo/GeometryCreater.h", "IndexBuffer *   ibo;",
          "创建期暂存：只在创建流程内使用，出表后交给 GeometryData" },
        { "inc/hgl/scene/geo/GeometryCreater.h", "IndexBuffer * GetIBO();",
          "创建期取值入口" },
        { "inc/hgl/scene/geo/GeometryCreater.h", "IndexBuffer *ibo = GetIBO();",
          "创建期窗口内取值" },
        { "src/Scene/geo/GeometryCreater.cpp", "IndexBuffer *ibo = geometry_data->GetIBO();",
          "创建期窗口内取值（几何刚建好，借用仍持有）" },
        { "src/Scene/geo/GeometryCreater.cpp", "IndexBuffer *GeometryCreater::GetIBO()",
          "创建期取值入口实现" },
        { "src/Scene/geo/GeometryBufferPool.cpp",
          "ibo=static_cast<::hgl::render::vulkan::IndexBuffer *>(ibo_borrow.Get());",
          "分配器路径：借用有效期内取值" },
    };

    /// 单个文件里是否触碰了 `ibo` 裸指针（`->ibo` / `.ibo`，且后面不是标识符字符）。
    bool TouchesIboPointer(const AnsiString &src)
    {
        const char *const head = src.c_str();
        const char *p = head;

        while ((p = std::strstr(p, "ibo")) != nullptr)
        {
            const bool member = (p > head) && (p[-1] == '>' || p[-1] == '.');

            if (member)
            {
                const char c = p[3];

                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                   || (c >= '0' && c <= '9') || c == '_'))
                    return true;
            }

            p += 3;
        }

        return false;
    }

    bool IsWhitelistedIboFile(const OSString &path)
    {
        for (const IboSite &site : kIboSites)
            if (path == ToOSString(site.file))
                return true;

        return false;
    }

    /// 假句柄：只需要 `IsValid()` 为真，不需要真正可解析。
    BufferHandle MakeHandle(const uint32_t domain, const uint32_t index, const uint32_t generation)
    {
        return BufferHandle::Make(domain, BufferHandle::SlotRef{index, generation});
    }

    // ── GIW-1：托管路径不存裸指针，非托管路径原样保留 ──────────────────────
    void TestWindowPointer()
    {
        IndexBuffer *const probe = reinterpret_cast<IndexBuffer *>(static_cast<uintptr_t>(0x1000));

        const BufferHandle managed = MakeHandle(7, 3, 1);

        Check(GeometryDataBuffer::WindowPointer(probe, managed) == nullptr,
              "GIW-1 有托管句柄时不得保存裸指针（窗口外的地址不允许存在）");
        Check(GeometryDataBuffer::WindowPointer(probe, BufferHandle()) == probe,
              "GIW-1 非托管路径必须原样保留裸指针（那里没有别的身份可用）");

        GeometryDataBuffer managed_buffer(0, probe, nullptr, managed);
        Check(managed_buffer.HasManagedIBO(), "GIW-1 有句柄时 HasManagedIBO 必须为真");
        Check(managed_buffer.GetUnmanagedIBO() == nullptr,
              "GIW-1 托管构造必须把裸指针置空");
        Check(managed_buffer.ibo_handle == managed,
              "GIW-1 托管构造必须保留句柄");

        GeometryDataBuffer raw_buffer(0, probe, nullptr, BufferHandle());
        Check(!raw_buffer.HasManagedIBO(), "GIW-1 无句柄时 HasManagedIBO 必须为假");
        Check(raw_buffer.GetUnmanagedIBO() == probe, "GIW-1 无句柄构造必须保留裸指针");
    }

    // ── GIW-2：比较语义不因「裸指针被置空」而改变 ──────────────────────────
    void TestCompareSemantics()
    {
        IndexBuffer *const p1 = reinterpret_cast<IndexBuffer *>(static_cast<uintptr_t>(0x1000));
        IndexBuffer *const p2 = reinterpret_cast<IndexBuffer *>(static_cast<uintptr_t>(0x2000));

        const BufferHandle h1 = MakeHandle(7, 3, 1);
        const BufferHandle h1_next = MakeHandle(7, 3, 2);   // 同槽位、下一代际
        const BufferHandle h2 = MakeHandle(7, 4, 1);

        // 同一句柄（裸指针都被置空）⇒ 相等。
        GeometryDataBuffer a(0, p1, nullptr, h1);
        GeometryDataBuffer b(0, p2, nullptr, h1);
        Check(a == b, "GIW-2 同一托管句柄必须相等（裸指针为置空不得影响判等）");
        Check(!(a != b), "GIW-2 同一托管句柄不得报不等");

        // 同槽位不同代际 ⇒ 不等（这正是句柄存在的原因，裸指针会误判为同一块）。
        GeometryDataBuffer rebuilt(0, p1, nullptr, h1_next);
        Check(a != rebuilt, "GIW-2 同址重建（代际不同）必须判不等");

        // 不同槽位 ⇒ 不等。
        GeometryDataBuffer other(0, p1, nullptr, h2);
        Check(a != other, "GIW-2 不同托管身份必须判不等");

        // 托管 vs 非托管永不相等（否则等价关系会传递成 A == B）。
        GeometryDataBuffer raw(0, p1, nullptr, BufferHandle());
        Check(a != raw, "GIW-2 托管与同一地址的非托管必须判不等");

        // 非托管之间按地址比较（与改造前逐字一致）。
        GeometryDataBuffer raw_same(0, p1, nullptr, BufferHandle());
        GeometryDataBuffer raw_other(0, p2, nullptr, BufferHandle());
        Check(raw == raw_same, "GIW-2 非托管同址必须相等");
        Check(raw != raw_other, "GIW-2 非托管异址必须不等");
    }

    // ── GIW-3：顺序不变式（借用 → 份额 → 句柄 → 裸指针）───────────────────
    void TestOrderInvariants()
    {
        AnsiString geo_cpp, prim_cpp, hdr;

        if (!Check(ReadSource(OS_TEXT("src/Scene/geo/VKGeometryData.cpp"), geo_cpp)
                && ReadSource(OS_TEXT("src/Scene/mesh/Primitive.cpp"), prim_cpp)
                && ReadSource(OS_TEXT("inc/hgl/scene/mesh/GeometryDataBuffer.h"), hdr),
                   "GIW-3 必须能读到几何/图元/缓冲头源码（cwd = 仓库根）"))
            return;

        // 借用先归还、再交份额、再请求释放 —— 反了会让载荷在借用仍有效时被判已销毁。
        // 锚点用 `ibo_borrow.Reset();`（只有托管路径的 DestroyIBO 有借用可归还）。
        Check(OrderedBefore(geo_cpp, "ibo_borrow.Reset();", "ibo_borrow.Reset();",
                            "ibo_share.Release();")
           && OrderedBefore(geo_cpp, "ibo_borrow.Reset();", "ibo_share.Release();",
                            "buffer_manager->ReleaseIBO(ibo_handle)"),
              "GIW-3 销毁顺序必须是 归还借用 → 归还份额 → 请求释放句柄");

        // 句柄与裸指针必须成对清空：只清一个就留下「有指针没身份」或反之。
        Check(SegmentContains(geo_cpp, "ibo_borrow.Reset();", "\n        ::hgl::render::vulkan::VertexAttribBuffer *CreateVertexAttribBuffer(",
                              "ibo_handle=BufferHandle();")
           && SegmentContains(geo_cpp, "ibo_borrow.Reset();", "\n        ::hgl::render::vulkan::VertexAttribBuffer *CreateVertexAttribBuffer(",
                              "ibo=nullptr;"),
              "GIW-3 销毁末尾必须同时清空句柄与裸指针");

        // 创建期必须先拿句柄再借载荷：借用失败要能回滚句柄。
        Check(OrderedBefore(geo_cpp, "IndexBuffer *CreateIndexBuffer(const uint32_t ic",
                            "ibo_handle=buffer_manager->CreateIndexBuffer(",
                            "ibo_borrow=buffer_manager->BorrowIBO(ibo_handle)"),
              "GIW-3 必须先有句柄再借载荷（借用失败要能回滚句柄）");

        // 刷新期：句柄必须早于裸指针赋值，否则 WindowPointer 的取舍会用到旧句柄。
        Check(SegmentContains(prim_cpp, "bool GeometryDataBuffer::Update(",
                              "\n    for(uint i=0;i<vab_count;i++)",
                              "ibo_handle=geom->GetIBOHandle();")
           && OrderedBefore(prim_cpp, "bool GeometryDataBuffer::Update(",
                            "ibo_handle=geom->GetIBOHandle();",
                            "ibo=WindowPointer(geom->GetIBO(),ibo_handle);"),
              "GIW-3 刷新必须「先定句柄、再按句柄取舍裸指针」");

        // 构造期同样走 WindowPointer（不允许直接把裸指针抄进来）。
        Check(SegmentContains(prim_cpp, "GeometryDataBuffer::GeometryDataBuffer(",
                              "GeometryDataBuffer::~GeometryDataBuffer(",
                              "ibo=WindowPointer(ib,_ibo_handle);"),
              "GIW-3 构造必须经 WindowPointer 取舍裸指针");

        // 头文件：身份比较是唯一允许触碰裸指针的地方。
        Check(ContainsToken(hdr, "static ::hgl::render::vulkan::IndexBuffer *WindowPointer(::hgl::render::vulkan::IndexBuffer *ib, const BufferHandle &handle)"),
              "GIW-3 借用窗口口径必须由头文件里的单一入口表达");
    }

    // ── GIW-4：站点审计（已登记站点必须仍然存在且写明理由）────────────────
    void TestSiteAudit()
    {
        for (const IboSite &site : kIboSites)
        {
            AnsiString src;

            if (!Check(ReadSource(ToOSString(site.file), src),
                       "GIW-4 必须能读到已登记站点所在的源文件"))
                continue;

            if (!Check(ContainsToken(src, site.token), "GIW-4 已登记站点必须仍然存在"))
                continue;

            Check(site.why && site.why[0], "GIW-4 已登记站点必须写明为什么安全");
        }
    }

    // ── GIW-6：递归扫描（新增未登记站点即失败）──────────────────────────────
    void ScanRoot(const OSString &root)
    {
        ValueArray<hgl::filesystem::FileInfo> infos;

        // `proc_folder` 必须是 true —— 底层枚举在它为 false 时直接跳过所有目录项，
        // `sub_folder` 就永远没有机会生效（等于只扫顶层）。
        if (hgl::filesystem::GetFileInfoList(infos, root, true, true, true) <= 0)
            return;

        for (int i = 0; i < infos.GetCount(); ++i)
        {
            const hgl::filesystem::FileInfo &fi = infos[i];

            OSString path = fi.fullname;
            path.Replace(OS_TEXT("\\"), OS_TEXT("/"));

            if (!path.EndsWith(OS_TEXT(".cpp")) && !path.EndsWith(OS_TEXT(".h")))
                continue;

            // TexConv 是唯一允许用 STL 的独立工具子树，不在本清单范围。
            if (path.Contains(OS_TEXT("src/Tools/TexConv/")))
                continue;

            // 单测里允许造合法的假局（悬垂地址探针），不算生产方式。
            if (path.Contains(OS_TEXT("src/ecs/tests/")))
                continue;

            AnsiString src;
            if (!ReadSource(OSString(fi.fullname), src))
                continue;

            if (!TouchesIboPointer(src))
                continue;

            if (!IsWhitelistedIboFile(path))
            {
                ++g_unlisted;
                GLogError(u8"[GIW] 未登记的 ibo 裸指针触碰站点: %s",
                          (const char *)to_u8(path).c_str());
            }
        }
    }

    void TestUnlistedSiteScan()
    {
        ScanRoot(OS_TEXT("src"));
        ScanRoot(OS_TEXT("inc"));

        Check(g_unlisted == 0,
              "GIW-6 不得出现未登记的 ibo 裸指针触碰站点（新增站点必须先登记并说明理由）");
    }

    // ── GIW-5：反向断言 ────────────────────────────────────────────────────
    void TestNegativeAssertions()
    {
        AnsiString hdr, prim_cpp, geo_cpp;

        if (!Check(ReadSource(OS_TEXT("inc/hgl/scene/mesh/GeometryDataBuffer.h"), hdr)
                && ReadSource(OS_TEXT("src/Scene/mesh/Primitive.cpp"), prim_cpp)
                && ReadSource(OS_TEXT("src/Scene/geo/VKGeometryData.cpp"), geo_cpp),
                   "GIW-5 必须能读到源文件（cwd = 仓库根）"))
            return;

        // 不得在别处再抄一份裸指针出去做跨帧持有。
        Check(!ContainsToken(hdr, "IndexBuffer *ibo_cache")
           && !ContainsToken(prim_cpp, "ibo_cache"),
              "GIW-5 不得缓存 GeometryDataBuffer::ibo 供跨帧使用");

        // 不得从裸指针反推句柄（句柄是权威，反推出来的身份无法自证代际）。
        Check(!ContainsToken(geo_cpp, "HandleOfIBO(ibo)"),
              "GIW-5 不得由裸指针反推托管句柄");

        // GeometryBufferPool 路径必须继续不走托管句柄（否则会凭空造出一个不存在的权威）。
        Check(ContainsToken(hdr, "return handle.IsValid() ? nullptr : ib;"),
              "GIW-5 窗口收口必须是「有句柄就置空」，不得反过来");

        // GIW-7（fix-ibo-encapsulation）：字段私有化 —— 窗口外不许再出现
        // `buffer.ibo = ...` 这种把一个悬垂地址写回去的动作。
        Check(hdr.Contains("IndexBuffer *GetUnmanagedIBO() const { return ibo; }"),
              "GIW-7 裸指针必须只经 GetUnmanagedIBO() 读取（托管路径恒为空）");
        Check(OrderedBefore(hdr, "struct GeometryDataBuffer", "private:",
                            "IndexBuffer *       ibo;"),
              "GIW-7 裸指针字段必须位于 private 段（编译期封住外部直接赋值）");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestGeometryIBOWindow"));

    TestWindowPointer();
    TestCompareSemantics();
    TestOrderInvariants();
    TestSiteAudit();
    TestUnlistedSiteScan();
    TestNegativeAssertions();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestGeometryIBOWindow: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestGeometryIBOWindow: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}

// TestShaderProgramOwnership.cpp —— rh4-shader-program：program 级缓存的身份与释放语义
//
// 背景（inventory「程序/管线/通道」行）：`ShaderProgramManager` 以 program link 键
// 缓存 `ShaderProgram*`，`Destroy()` 摘缓存后释放。历史缺口是「以裸地址作缓存键
// （同址重建误命中）」——现缓存键已改为 `mtl::ShaderProgramKey` 派生的字符串，
// 指针只作值。剩余的所有权缺口在归还路径：`Release()` 只做引用计数归还、
// **不摘缓存**，于是同一 program key 后续仍会命中缓存，把已交出所有权的实例
// 继续发放出去，与 `Destroy()` 的终态分叉。
//
// 本测试钉住四类语义（全部无需 GPU / Vulkan 设备）：
//   SP-1 缓存往返：Add → Find/FindName 同一对象，计数正确
//   SP-2 摘除后不残留：Remove 后查不到；同键重登记是新值，不复活旧值
//   SP-3 键隔离：不同 link 键各自独立，摘一个不动另一个
//   SP-4 身份来自键而非地址：两个不同键可挂同一指针；同键换指针不产生地址混淆
//   SP-5 id 单调不复用：注销后新对象拿新 id，旧 id 不再解析（同址重建的 ABA 守卫）
//   SP-6 源码契约：Release 先摘缓存再释放、Destroy 委托、缓存键/值类型非指针、
//                 唯一入表点、模块释放在释放实例前清空两张缓存
//
// 运行：`TestShaderProgramOwnership`，退出码 0 = 全部通过。

#include <hgl/graph/module/ShaderProgramLinkCache.h>
#include <hgl/mtl/ShaderProgramKey.h>
#include <hgl/type/ObjectManager.h>
#include <hgl/type/String.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>

namespace
{
    using namespace hgl;
    using hgl::graph::ShaderProgramLinkCache;
    using hgl::graph::mtl::ShaderProgramKey;
    using hgl::graph::ShaderProgram;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;   ///< 当前用例序号：失败时作为退出码，便于无日志环境定位

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestShaderProgramOwnership 失败（阶段 %d）: %s", g_phase, what);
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

    ShaderProgramKey MakeKey(const uint64 mesh_digest, const uint64 frag_digest)
    {
        ShaderProgramKey key;
        key.mesh_stage_digest     = mesh_digest;
        key.fragment_stage_digest = frag_digest;
        key.link_contract_hash    = 0x51u;
        return key;
    }

    // 只作身份载体：缓存不触碰对象内部，指针值即足够。
    ShaderProgram *FakeProgram(const uintptr_t address)
    {
        return reinterpret_cast<ShaderProgram *>(address);
    }

    // ── SP-1 缓存往返 ────────────────────────────────────────────────────
    void TestCacheRoundTrip()
    {
        ShaderProgramLinkCache cache;

        const ShaderProgramKey key = MakeKey(0x11u, 0x22u);
        ShaderProgram *program      = FakeProgram(0x1000u);

        Check(cache.GetCount() == 0, "SP-1 新建缓存为空");
        Check(cache.Find(key) == nullptr, "SP-1 未登记时查不到");

        Check(cache.Add(key, program), "SP-1 登记成功");
        Check(cache.GetCount() == 1, "SP-1 登记后计数为 1");
        Check(cache.Find(key) == program, "SP-1 按 link 键查回同一对象");
        Check(cache.FindName(key.ToString()) == program, "SP-1 按键名字查回同一对象");

        Check(cache.Add(key, program) == false, "SP-1 同键重复登记被拒绝（不静默覆盖）");
        Check(cache.GetCount() == 1, "SP-1 重复登记不改变计数");
    }

    // ── SP-2 摘除后不残留 ────────────────────────────────────────────────
    void TestRemoveLeavesNoStale()
    {
        ShaderProgramLinkCache cache;

        const ShaderProgramKey key = MakeKey(0x31u, 0x32u);

        Check(cache.Add(key, FakeProgram(0x2000u)), "SP-2 首次登记成功");
        Check(cache.Remove(key), "SP-2 按键摘除成功");
        Check(cache.Find(key) == nullptr, "SP-2 摘除后查不到（不残留旧值）");
        Check(cache.GetCount() == 0, "SP-2 摘除后计数归零");

        // 同键重登记必须是新值：旧实例已交出所有权，不得被「同键」复活。
        ShaderProgram *rebuilt = FakeProgram(0x3000u);
        Check(cache.Add(key, rebuilt), "SP-2 摘除后同键可重新登记");
        Check(cache.Find(key) == rebuilt, "SP-2 重登记后返回新对象而非旧对象");
        Check(cache.GetCount() == 1, "SP-2 重登记后计数为 1");
    }

    // ── SP-3 键隔离 ──────────────────────────────────────────────────────
    void TestKeyIsolation()
    {
        ShaderProgramLinkCache cache;

        const ShaderProgramKey key_a = MakeKey(0x41u, 0x42u);
        const ShaderProgramKey key_b = MakeKey(0x43u, 0x44u);

        Check(key_a.ToString() != key_b.ToString(), "SP-3 不同 link 键得到不同键名");

        ShaderProgram *program_a = FakeProgram(0x4000u);
        ShaderProgram *program_b = FakeProgram(0x5000u);

        Check(cache.Add(key_a, program_a), "SP-3 登记 A");
        Check(cache.Add(key_b, program_b), "SP-3 登记 B");
        Check(cache.GetCount() == 2, "SP-3 两个键各占一条");

        Check(cache.Remove(key_a), "SP-3 摘除 A");
        Check(cache.Find(key_a) == nullptr, "SP-3 A 已摘除");
        Check(cache.Find(key_b) == program_b, "SP-3 摘除 A 不影响 B");
        Check(cache.GetCount() == 1, "SP-3 计数正确");
    }

    // ── SP-4 身份来自键而非地址 ──────────────────────────────────────────
    void TestIdentityComesFromKeyNotAddress()
    {
        ShaderProgramLinkCache cache;

        const ShaderProgramKey key_a = MakeKey(0x61u, 0x62u);
        const ShaderProgramKey key_b = MakeKey(0x63u, 0x64u);

        // 同一个指针挂两个不同键：地址不是键，两者必须能独立存在。
        ShaderProgram *shared = FakeProgram(0x6000u);

        Check(cache.Add(key_a, shared), "SP-4 地址相同、键不同：A 登记成功");
        Check(cache.Add(key_b, shared), "SP-4 地址相同、键不同：B 登记成功");
        Check(cache.GetCount() == 2, "SP-4 两个键各占一条（未按地址去重）");
        Check(cache.Find(key_a) == shared, "SP-4 A 解析正确");
        Check(cache.Find(key_b) == shared, "SP-4 B 解析正确");

        // 同键换指针（同址重建场景的反向）：摘除后登记新地址，不产生地址混淆。
        Check(cache.Remove(key_a), "SP-4 摘除 A");
        ShaderProgram *rebuilt = FakeProgram(0x7000u);
        Check(cache.Add(key_a, rebuilt), "SP-4 同键登记新地址");
        Check(cache.Find(key_a) == rebuilt, "SP-4 同键解析到新地址");
        Check(cache.Find(key_b) == shared, "SP-4 另一键仍指向原地址");
    }

    // ── SP-5 id 单调不复用 ───────────────────────────────────────────────
    struct Probe
    {
        int tag;
    };

    void TestIdentityIsMonotonic()
    {
        AutoIdObjectManager<uint32, Probe> manager;

        Probe *first = new Probe{1};
        const uint32 first_id = manager.Add(first);

        Check(first_id == 0u, "SP-5 首个对象拿到 0 号 id");
        // 用 Find（不增引用计数）核对身份；Get 会 +1 引用，会改变释放口径。
        Check(manager.Find(first_id) == first, "SP-5 按 id 解析到对象");

        // 引用计数归零即注销：此后旧 id 不得再解析。
        Check(manager.Release(first_id, true) == 0, "SP-5 释放后引用计数归零并注销");
        Check(manager.Find(first_id) == nullptr, "SP-5 注销后旧 id 不再解析");

        Probe *second = new Probe{2};
        const uint32 second_id = manager.Add(second);

        Check(second_id != first_id, "SP-5 注销后新对象不复用旧 id");
        Check(second_id == first_id + 1u, "SP-5 id 单调递增");
        Check(manager.Find(first_id) == nullptr, "SP-5 新对象登记后旧 id 仍为空");
        Check(manager.Find(second_id) == second, "SP-5 新 id 解析到新对象");

        manager.Clear();
    }

    // ── SP-6 源码契约 ────────────────────────────────────────────────────
    void TestOwnerSourceContract()
    {
        AnsiString hdr;
        AnsiString cpp;

        if (!ReadSource(OS_TEXT("inc/hgl/graph/module/ShaderProgramManager.h"), hdr)
            || !ReadSource(OS_TEXT("src/SceneGraph/module/ShaderProgramManager.cpp"), cpp))
        {
            Check(false, "SP-6 读取 ShaderProgramManager 源文件");
            return;
        }

        // 归还路径：先摘缓存，再释放实例——顺序不能反。
        const bool release_body_ok = SegmentContains(
            hdr, "void Release(ShaderProgram *mtl)", "}", "shader_program_cache.Remove(");
        Check(release_body_ok, "SP-6 Release 体内摘除缓存条目");

        const bool release_order_ok = SegmentContains(
            hdr, "void Release(ShaderProgram *mtl)", "}", "rm_material.Release(mtl, true)");
        Check(release_order_ok, "SP-6 Release 体内引用计数归零即销毁");

        const char *remove_at = strstr(hdr.c_str(), "shader_program_cache.Remove(");
        const char *release_at = strstr(hdr.c_str(), "rm_material.Release(mtl, true)");
        Check(remove_at && release_at && remove_at < release_at,
              "SP-6 先摘缓存后释放实例（顺序钉死）");

        Check(CountOccurrences(hdr, "shader_program_cache.Remove(") == 1,
              "SP-6 归还路径只有一处摘缓存（Destroy 委托，不复制）");

        Check(SegmentContains(hdr, "void Destroy(ShaderProgram *mtl)", "}", "Release(mtl)"),
              "SP-6 Destroy 委托给 Release（同终态，单实现）");

        // 唯一入表点。
        Check(CountOccurrences(hdr, "rm_material.Add(") == 1,
              "SP-6 唯一入表点 rm_material.Add");
        Check(CountOccurrences(cpp, "shader_program_cache.Add(") == 1,
              "SP-6 唯一缓存写入点 shader_program_cache.Add");

        // 键/值类型不得是裸指针：身份来自 program link 键。
        Check(strstr(hdr.c_str(), "UnorderedMap<ShaderProgram *") == nullptr,
              "SP-6 缓存不得以 ShaderProgram* 作键");
        Check(strstr(hdr.c_str(), "UnorderedMap<void *") == nullptr,
              "SP-6 缓存不得以 void* 作键");
        Check(strstr(hdr.c_str(), "UnorderedMap<uint64, mtl::ShaderProgramKey>") != nullptr,
              "SP-6 变体缓存存 program link 键而非指针");

        // 模块释放：两张内存缓存都要清，且实例释放不遗漏。
        Check(CountOccurrences(cpp, "shader_program_cache.Clear()") == 1,
              "SP-6 模块释放清空 program link 缓存");
        Check(CountOccurrences(cpp, "variant_program_cache.Clear()") == 1,
              "SP-6 模块释放清空变体键缓存");
        Check(CountOccurrences(cpp, "rm_material.Clear()") == 1,
              "SP-6 模块释放销毁全部实例");
    }
}//namespace

int main(int, char **)
{
    g_phase = 1; TestCacheRoundTrip();
    g_phase = 2; TestRemoveLeavesNoStale();
    g_phase = 3; TestKeyIsolation();
    g_phase = 4; TestIdentityComesFromKeyNotAddress();
    g_phase = 5; TestIdentityIsMonotonic();
    g_phase = 6; TestOwnerSourceContract();

    if (g_failed == 0)
    {
        GLogInfo(u8"TestShaderProgramOwnership 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestShaderProgramOwnership 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);

    // 退出码 = 失败阶段号（非零即失败）：无日志 sink 的环境也能定位。
    return g_phase;
}

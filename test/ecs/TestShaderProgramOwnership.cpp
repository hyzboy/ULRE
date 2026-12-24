// TestShaderProgramOwnership.cpp —— rh4-shader-program：program 级缓存的身份与释放语义
//
// 背景（inventory「程序/管线/通道」行）：`ShaderProgramManager` 以 program link 键
// 缓存 `ShaderProgram*`。`rh4-shader-program` 先修掉了「以裸地址作缓存键」与
// 「归还只减计数不摘缓存」。本步（preflight S1）补的是**共享持有**：
// 缓存命中必须取一次引用，归还只由最后一个持有者摘缓存并销毁——否则任一消费者
// `Destroy` 都会删掉他人仍在使用的实例。
//
// 本测试钉住五类语义（全部无需 GPU / Vulkan 设备）：
//   SP-1 缓存往返：Add → Find/FindName 同一对象，计数正确
//   SP-2 摘除后不残留：Remove 后查不到；同键重登记是新值，不复活旧值
//   SP-3 键隔离：不同 link 键各自独立，摘一个不动另一个
//   SP-4 身份来自键而非地址：两个不同键可挂同一指针；同键换指针不产生地址混淆
//   SP-5 id 单调不复用：注销后新对象拿新 id，旧 id 不再解析（同址重建的 ABA 守卫）
//   SP-6 源码契约：命中经 AcquireCachedShaderProgram 取借用、Release 先归还借用后摘缓存、
//                 归零才 park/销毁、无裸指针 Destroy 别名、唯一入表点、模块释放顺序、带凭据退役入口
//   SP-7 共享引用：命中取引用 ⇒ 计数 2；归还一次不销毁；归零才销毁并注销
//   SP-8 GPU 在飞保活退役：无凭据必须拒绝；受理后身份立即失效；完成证明到位恰好销毁
//                 一次；泵只回收已入队载荷，绝不吞借用推迟的载荷
//
// 运行：`TestShaderProgramOwnership`，退出码 0 = 全部通过。

#include <hgl/scene/module/ShaderProgramLinkCache.h>
#include <hgl/mtl/ShaderProgramKey.h>
#include <hgl/type/ObjectManager.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
using namespace hgl::vulkan;



namespace
{
    using namespace hgl;
    using namespace hgl::scene;   // 退役环 / 提交凭据 / 预言机均在 hgl::render（与 compute 先例一致）
    using hgl::scene::ShaderProgramLinkCache;
    using hgl::mtl::ShaderProgramKey;
    using hgl::vulkan::ShaderProgram;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;   ///< 当前用例序号：失败时作为退出码，便于无日志环境定位

    AnsiString g_fail_log;   ///< 失败明细：无日志 sink 时落盘，便于定位

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestShaderProgramOwnership 失败（阶段 %d）: %s", g_phase, what);

            g_fail_log += AnsiString("[phase ");
            g_fail_log += AnsiString::numberOf(g_phase);
            g_fail_log += "] ";
            g_fail_log += what;
            g_fail_log += "\n";
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    void DumpFailures()
    {
        if (g_fail_log.IsEmpty())
            return;

        AutoDelete<hgl::io::FileOutputStream> fos(
            hgl::io::CreateFileOutputStream(OS_TEXT("TestShaderProgramOwnership.failures.txt")));

        if (fos)
            fos->Write(g_fail_log.c_str(), static_cast<int64>(g_fail_log.Length()));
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
        const uint32 first_id = manager.AddObjectWithAutoID(first);

        Check(first_id == 0u, "SP-5 首个对象拿到 0 号 id");
        // 用 FindObjectPointerByKey（不增引用计数）核对身份；AcquireObjectPointerByKey 会 +1 引用，会改变释放口径。
        Check(manager.FindObjectPointerByKey(first_id) == first, "SP-5 按 id 解析到对象");

        // 引用计数归零即注销：此后旧 id 不得再解析。
        Check(manager.ReleaseReferenceByKey(first_id, true) == 0, "SP-5 释放后引用计数归零并注销");
        Check(manager.FindObjectPointerByKey(first_id) == nullptr, "SP-5 注销后旧 id 不再解析");

        Probe *second = new Probe{2};
        const uint32 second_id = manager.AddObjectWithAutoID(second);

        Check(second_id != first_id, "SP-5 注销后新对象不复用旧 id");
        Check(second_id == first_id + 1u, "SP-5 id 单调递增");
        Check(manager.FindObjectPointerByKey(first_id) == nullptr, "SP-5 新对象登记后旧 id 仍为空");
        Check(manager.FindObjectPointerByKey(second_id) == second, "SP-5 新 id 解析到新对象");

        manager.DeleteAllObjects();
    }

    // ── SP-6 源码契约 ────────────────────────────────────────────────────
    void TestOwnerSourceContract()
    {
        AnsiString hdr;
        AnsiString cpp;

        if (!ReadSource(OS_TEXT("inc/hgl/scene/module/ShaderProgramManager.h"), hdr)
            || !ReadSource(OS_TEXT("src/Scene/module/ShaderProgramManager.cpp"), cpp))
        {
            Check(false, "SP-6 读取 ShaderProgramManager 源文件");
            return;
        }

        // 归还路径：先减引用计数，归零后才摘缓存——顺序不能反，也不能先摘。
        const bool release_body_ok = SegmentContains(
            hdr, "void Release(::hgl::vulkan::ShaderProgram *mtl)", "}", "shader_program_slots.ReturnBorrow(handle)");
        Check(release_body_ok, "SP-6 Release 体内归还一次借用");

        const bool release_remove_ok = SegmentContains(
            hdr, "void Release(::hgl::vulkan::ShaderProgram *mtl)", "}", "shader_program_cache.Remove(program_key)");
        Check(release_remove_ok, "SP-6 Release 体内归零后摘除缓存条目");

        const char *release_at = strstr(hdr.c_str(), "shader_program_slots.ReturnBorrow(handle)");
        const char *remove_at  = strstr(hdr.c_str(), "shader_program_cache.Remove(program_key)");
        Check(release_at && remove_at && release_at < remove_at,
              "SP-6 先归还借用后摘缓存（顺序钉死）");

        Check(SegmentContains(hdr, "void Release(::hgl::vulkan::ShaderProgram *mtl)", "}",
                              "0 != shader_program_slots.BorrowCountOf(handle)"),
              "SP-6 仅当剩余借用为 0 才摘缓存");

        // 未登记指针直接返回，避免误删他人实例。
        Check(SegmentContains(hdr, "void Release(::hgl::vulkan::ShaderProgram *mtl)", "}",
                              "shader_program_slots.FindHandle(mtl)"),
              "SP-6 Release 按指针取身份（不在表内即返回）");

        Check(CountOccurrences(hdr, "shader_program_cache.Remove(") == 2,
              "SP-6 摘缓存只有两处：脏条目清理与归零销毁（Destroy 委托，不复制）");

        // SP-1：裸指针销毁别名已删除 —— 指针入口只剩「归还一次引用」，销毁终态由
        // Release 单实现决定（park 或释放），消费者没有再绕开身份的第二条路。
        Check(!SegmentContains(hdr, "void Destroy(::hgl::vulkan::ShaderProgram *mtl)", "}", "Release(mtl)"),
              "SP-6 裸指针 Destroy 别名已删除（销毁终态只有 Release 一处实现）");

        Check(SegmentContains(hdr, "void Release(::hgl::vulkan::ShaderProgram *mtl)", "}",
                              "TryParkReleasedProgram(handle)"),
              "SP-6 借用归零后先尝试 park（设备未证明静默时不当场 delete）");

        // 缓存命中必须取引用：两条查表路径都要经 AcquireCachedShaderProgram。
        Check(SegmentContains(hdr, "::hgl::vulkan::ShaderProgram *AcquireCachedShaderProgram", "}",
                              "shader_program_slots.TryBorrow(handle, borrowed) != BorrowStatus::Ok"),
              "SP-6 命中时必须真正取到一次借用才算数");
        Check(CountOccurrences(cpp, "AcquireCachedShaderProgram(") == 3,
              "SP-6 三处 program 查表（键/变体解析/变体回填）都取引用");
        Check(CountOccurrences(cpp, "shader_program_cache.Find(") == 0,
              "SP-6 cpp 不再绕过取引用直接查缓存");

        // 唯一入表点。
        Check(CountOccurrences(hdr, "shader_program_slots.Acquire(") == 0,
              "SP-6 头文件不直接发身份：入表只在 RegisterShaderProgram 一处");
        Check(CountOccurrences(cpp, "shader_program_slots.Acquire(") == 1,
              "SP-6 唯一入表点 shader_program_slots.Acquire");
        Check(CountOccurrences(cpp, "shader_program_cache.Add(") == 1,
              "SP-6 唯一缓存写入点 shader_program_cache.Add");

        // 键/值类型不得是裸指针：身份来自 program link 键。
        Check(strstr(hdr.c_str(), "UnorderedMap<ShaderProgram *") == nullptr,
              "SP-6 缓存不得以 ShaderProgram* 作键");
        Check(strstr(hdr.c_str(), "UnorderedMap<void *") == nullptr,
              "SP-6 缓存不得以 void* 作键");
        Check(strstr(hdr.c_str(), "UnorderedMap<uint64, ::hgl::mtl::ShaderProgramKey>") != nullptr,
              "SP-6 变体缓存存 program link 键而非指针");

        // 模块释放：两张内存缓存都要清，且实例释放不遗漏。
        Check(CountOccurrences(cpp, "shader_program_cache.Clear()") == 1,
              "SP-6 模块释放清空 program link 缓存");
        Check(CountOccurrences(cpp, "variant_program_cache.Clear()") == 1,
              "SP-6 模块释放清空变体键缓存");
        Check(CountOccurrences(cpp, "rm_material") == 0,
              "SP-6 cpp 不再使用旧引用计数注册表");
        Check(CountOccurrences(cpp, "shader_program_retire_ring_.DiscardAll()") == 1,
              "SP-6 模块释放先丢弃环内待完成退役的载荷");
        Check(SegmentContains(cpp, "void ShaderProgramManager::Release()", "shader_program_cache.Clear()",
                              "TryCloseAndTakeAlive"),
              "SP-6 模块释放关闭身份并取回仍在表内的实例");
        Check(SegmentContains(cpp, "void ShaderProgramManager::Release()", "shader_program_cache.Clear()",
                              "DrainDeferredShaderPrograms()"),
              "SP-6 模块释放收割借用推迟的载荷（不遗漏销毁）");

        // 身份表本体：所有权在管理器，身份带代际。
        Check(strstr(hdr.c_str(), "using ShaderProgramSlotMap = GenerationalSlotMap<ShaderProgramTag, ::hgl::vulkan::ShaderProgram>;") != nullptr,
              "SP-6 身份表用 GenerationalSlotMap");
        Check(strstr(hdr.c_str(), "::hgl::vulkan::ResourceRetirementRing<ShaderProgramTag, ::hgl::vulkan::ShaderProgram> shader_program_retire_ring_;") != nullptr,
              "SP-6 管理器持有 program 退役环");

        // 退役入口契约：身份 + GPU 提交凭据，泵只回收自己入队的载荷。
        Check(strstr(hdr.c_str(), "bool RetireShaderProgram(::hgl::vulkan::ShaderProgram *mtl,") != nullptr,
              "SP-6 暴露带提交凭据的退役入口");
        Check(strstr(hdr.c_str(), "int PumpShaderProgramRetirement(const ::hgl::vulkan::SubmissionCompletionOracle *oracle);") != nullptr,
              "SP-6 暴露退役泵入口");
        Check(strstr(hdr.c_str(), "void DrainDeferredShaderPrograms();") != nullptr,
              "SP-6 暴露借用推迟载荷的收割入口");

        Check(SegmentContains(cpp, "ShaderProgramHandle ShaderProgramManager::RegisterShaderProgram(", "\n}",
                              "shader_program_slots.TryBorrow(handle, borrowed)"),
              "SP-6 登记即发放首次借用（与一次 Release 成对）");
        Check(SegmentContains(cpp, "bool ShaderProgramManager::RetireShaderProgram(", "\n}",
                              "shader_program_slots.BorrowCountOf(handle)"),
              "SP-6 退役前先看剩余借用");
        Check(SegmentContains(cpp, "bool ShaderProgramManager::RetireShaderProgram(", "\n}",
                              "shader_program_retire_ring_.RetireDetailed(handle, token, reason)"),
              "SP-6 退役经环受理");
        Check(SegmentContains(cpp, "bool ShaderProgramManager::RetireShaderProgram(", "\n}",
                              "RetireResult::RetiredPendingUses"),
              "SP-6 他人仍在借用时退役也须受理（只归还引用）");
        Check(SegmentContains(cpp, "int ShaderProgramManager::PumpShaderProgramRetirement(", "\n}",
                              "shader_program_retire_ring_.PumpEnqueued("),
              "SP-6 泵用 PumpEnqueued 隔离");
        Check(!SegmentContains(cpp, "int ShaderProgramManager::PumpShaderProgramRetirement(", "\n}",
                               ".Pump("),
              "SP-6 泵不得走会吞借用载荷的 Pump");
    }
    // ── SP-7 共享引用：命中取引用，归零才销毁 ────────────────────────────
    void TestSharedReferenceLifetime()
    {
        AutoIdObjectManager<uint32, Probe> manager;

        Probe *program = new Probe{7};
        const uint32 id = manager.AddObjectWithAutoID(program);

        Check(manager.GetRefCountByKey(id) == 1, "SP-7 入表后引用计数为 1（manager 持有）");

        // 缓存命中 = 再取一次引用（与 AcquireCachedShaderProgram 同一条路径）。
        uint32 hit_id = 0xFFFFFFFFu;
        uint   hit_count = 0;

        Check(manager.TryGetKeyAndRefCountByValuePointer(program, &hit_id, &hit_count, true),
              "SP-7 命中时可按指针定位并发起取引用");
        Check(hit_id == id, "SP-7 命中定位到同一 id");
        Check(hit_count == 1, "SP-7 取引用前的计数被如实报告");
        Check(manager.GetRefCountByKey(id) == 2, "SP-7 命中后引用计数为 2");

        // 第一个归还者：计数降到 1，实例不得销毁。
        Check(manager.ReleaseReferenceByKey(id, true) == 1, "SP-7 归还一次后剩余引用为 1");
        Check(manager.FindObjectPointerByKey(id) == program, "SP-7 仍有他人持有时实例不得销毁");

        // 最后一个归还者：归零即销毁并注销。
        Check(manager.ReleaseReferenceByKey(id, true) == 0, "SP-7 最后一个归还者使计数归零");
        Check(manager.FindObjectPointerByKey(id) == nullptr, "SP-7 归零后旧 id 不再解析");
        Check(manager.TryGetKeyAndRefCountByValuePointer(program, nullptr, nullptr, false) == false,
              "SP-7 归零后未登记指针不再可定位");
    }


    // ── SP-8 GPU 在飞保活退役（真实退役环 + 预言机，无设备台架）───────
    struct FakeRetireProgram
    {
        int *destroy_counter;
        explicit FakeRetireProgram(int *c) : destroy_counter(c) {}
        ~FakeRetireProgram() { if (destroy_counter) ++(*destroy_counter); }
    };
    using FakeProgramMap    = GenerationalSlotMap<ShaderProgramTag, FakeRetireProgram>;
    using FakeProgramRing   = ResourceRetirementRing<ShaderProgramTag, FakeRetireProgram>;
    using FakeProgramBorrow = ResourceBorrow<ShaderProgramTag, FakeRetireProgram>;

    struct ProgramRetireStubOracle : public SubmissionCompletionOracle
    {
        SubmissionCompletion verdict = SubmissionCompletion::Unknown;
        SubmissionCompletion Query(const GpuSubmissionToken &) const override { return verdict; }
    };

    GpuSubmissionToken MakeProgramRetireToken(const uint64 serial)
    {
        GpuSubmissionToken t;
        t.queue_instance    = 0x5252u;
        t.device_generation = 7u;
        t.submit_serial     = serial;
        t.fence_index       = 1u;
        t.submitted         = 1u;
        return t;
    }

    void TestProgramRetirementBehavior()
    {
        // 8a. 无凭据拒绝 → 有凭据受理入队 → Pending/Unknown 保留 → Complete 恰好一次。
        {
            FakeProgramMap map;
            map.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::ShaderProgram)));
            DeferredRetirementQueue queue;
            FakeProgramRing ring(map, queue, false);

            int destroyed = 0;
            FakeRetireProgram *payload = new FakeRetireProgram(&destroyed);
            const ShaderProgramHandle h = map.Acquire(payload);
            Check(h.IsValid(), "SP-8 载荷登记成功");

            GpuSubmissionToken invalid;   // 全零 ⇒ IsValid()==false
            Check(ring.RetireDetailed(h, invalid, "no-token") == FakeProgramRing::RetireResult::RejectedNoToken,
                  "SP-8 无有效凭据必须拒绝退役");
            Check(map.IsAlive(h) && destroyed == 0, "SP-8 拒绝后一字未改");
            Check(ring.PendingRetirementCount() == 0u, "SP-8 拒绝不得留下记录");

            Check(ring.RetireDetailed(h, MakeProgramRetireToken(1), "gpu") == FakeProgramRing::RetireResult::Retired,
                  "SP-8 有凭据且无借用必须受理");
            Check(!map.IsAlive(h), "SP-8 受理后身份立即失效");
            FakeRetireProgram *again = nullptr;
            Check(map.TryBorrow(h, again) != BorrowStatus::Ok && again == nullptr,
                  "SP-8 退役后旧句柄不可再借用（身份立即失效）");
            Check(ring.PendingRetirementCount() == 1u && destroyed == 0, "SP-8 受理入队但不销毁");

            ProgramRetireStubOracle oracle;
            oracle.verdict = SubmissionCompletion::Unknown;
            Check(ring.PumpEnqueued(&oracle) == 0 && destroyed == 0, "SP-8 Unknown 保留（fail-closed）");
            oracle.verdict = SubmissionCompletion::Pending;
            Check(ring.PumpEnqueued(&oracle) == 0 && destroyed == 0, "SP-8 Pending 保留");
            Check(ring.PumpEnqueued(nullptr) == 0 && destroyed == 0, "SP-8 无预言机保留");
            Check(ring.PendingRetirementCount() == 1u, "SP-8 保留期间记录不丢");

            oracle.verdict = SubmissionCompletion::Complete;
            Check(ring.PumpEnqueued(&oracle) == 1 && destroyed == 1, "SP-8 证明完成恰好销毁一次");
            Check(ring.PendingRetirementCount() == 0u, "SP-8 释放后记录清空");
            Check(ring.PumpEnqueued(&oracle) == 0 && destroyed == 1, "SP-8 再泵不得二次销毁");
        }

        // 8b. 收割隔离：泵只销毁已入队的 GPU 载荷，绝不吞借用推迟的载荷。
        {
            FakeProgramMap map;
            map.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::ShaderProgram)));
            DeferredRetirementQueue queue;
            FakeProgramRing ring(map, queue, false);

            int destroyed = 0;

            // A：GPU 在飞，经环入队。
            FakeRetireProgram *a = new FakeRetireProgram(&destroyed);
            const ShaderProgramHandle ha = map.Acquire(a);
            Check(ring.RetireDetailed(ha, MakeProgramRetireToken(2), "gpu") == FakeProgramRing::RetireResult::Retired,
                  "SP-8 A 入队成功");

            // B：借用中释放 ⇒ DeferredUses ⇒ 进槽表 pending_released（归 DrainDeferredShaderPrograms）。
            FakeRetireProgram *b = new FakeRetireProgram(&destroyed);
            const ShaderProgramHandle hb = map.Acquire(b);
            {
                FakeProgramBorrow borrow(map, hb);
                Check(bool(borrow), "SP-8 B 借用成立");
                FakeRetireProgram *handed = nullptr;
                Check(map.ReleaseSlot(hb, handed) == FakeProgramMap::ReleaseResult::DeferredUses,
                      "SP-8 借用中释放必须推迟");
            }
            Check(map.PendingReleaseCount() == 1u, "SP-8 B 在槽表推迟存储里");

            ProgramRetireStubOracle oracle;
            oracle.verdict = SubmissionCompletion::Complete;
            Check(ring.PumpEnqueued(&oracle) == 1 && destroyed == 1, "SP-8 只释放已入队的 A");
            Check(map.PendingReleaseCount() == 1u, "SP-8 B 未被环吞掉（仍在槽表）");
            Check(ring.WaitingBorrowCount() == 0u, "SP-8 环等待表恒空");
            Check(ring.GetStats().orphan_kept == 0u, "SP-8 不得产生孤儿计数");

            // 对照：独立收割（DrainDeferredShaderPrograms 式）仍能取到 B 并销毁。
            ValueArray<FakeRetireProgram *> pending;
            map.TakePendingReleased(pending);
            Check(pending.GetCount() == 1 && pending[0] == b, "SP-8 B 仍可被独立收割");
            delete b;
            Check(destroyed == 2, "SP-8 B 由独立收割销毁");
        }
    }
    // ── SP-9 compute 管线整体关闭的证据与身份收口（c30-shader）─────────────
    // 逐管线证据门（`ReleaseComputePipeline`）只管单条退休；模块 `Release()`
    // 会整体关闭槽表并删掉全部管线，必须另外：① 如实报出仍有未证实用途的条数
    // （关闭时设备已静默，物理销毁安全，但「绕过门」这件事不能静默当干净）；
    // ② 在槽表关闭**之前**收集身份，关闭后逐个遗忘 —— 关闭后 `FindHandle`
    // 返回无效句柄，遗忘会静默失效，索引里留下永远不会被没收的登记。
    void TestComputeCloseEvidenceContract()
    {
        AnsiString cpp;

        if (!ReadSource(OS_TEXT("src/Scene/module/ShaderProgramManager.cpp"), cpp))
        {
            Check(false, "SP-9 ShaderProgramManager.cpp 必须可读");
            return;
        }

        Check(CountOccurrences(cpp, "compute_pipeline_slots.VisitAliveHandles(") == 1,
              "SP-9 必须用槽表遍历收集 compute 管线身份（不得另建旁表）");

        const char *collect_at = strstr(cpp.c_str(), "compute_pipeline_slots.VisitAliveHandles(");
        const char *close_at   = strstr(cpp.c_str(), "compute_pipeline_slots.TryCloseAndTakeAlive(alive");
        const char *forget_at  = strstr(cpp.c_str(), "ForgetComputePipelineUses(use_handles[i]);");

        Check(collect_at != nullptr && close_at != nullptr && collect_at < close_at,
              "SP-9 身份收集必须排在槽表关闭之前");
        Check(close_at != nullptr && forget_at != nullptr && forget_at > close_at,
              "SP-9 身份遗忘必须排在槽表关闭之后（句柄按值携带，关闭后唯一可用）");
        Check(CountOccurrences(cpp, "ForgetComputePipelineUses(use_handles[i]);") == 1,
              "SP-9 身份遗忘必须只做一次");

        Check(CountOccurrences(cpp, "关闭时仍有 %u 条 compute 管线带着") == 1,
              "SP-9 关闭时必须如实报出仍未证实的 compute 管线条数");
        Check(CountOccurrences(cpp, "HasUnprovenComputePipelineUses(handle)") == 2,
              "SP-9 整体关闭判据必须复用逐管线证据门（单条释放 + 整体关闭各一处）");

        // GPU 在飞退役同样让身份失效：不遗忘则退役环上的载荷永久占着索引键。
        Check(SegmentContains(cpp, "bool ShaderProgramManager::RetireComputePipeline",
                              "int ShaderProgramManager::PumpComputePipelineRetirement",
                              "ForgetComputePipelineUses(handle);"),
              "SP-9 compute 在飞退役必须同步遗忘该身份");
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
    g_phase = 7; TestSharedReferenceLifetime();
    g_phase = 8; TestProgramRetirementBehavior();
    g_phase = 9; TestComputeCloseEvidenceContract();

    if (g_failed == 0)
    {
        GLogInfo(u8"TestShaderProgramOwnership 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestShaderProgramOwnership 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);

    DumpFailures();

    // 退出码 = 失败阶段号（非零即失败）：无日志 sink 的环境也能定位。
    return g_phase;
}

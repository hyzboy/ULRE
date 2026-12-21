// rh7-open-geometry-gate（S3）：几何域凭据 scoped 退休开闸的契约与行为测试。
//
// S1 的口径是「几何域刻意不带 token，全局卸载门禁默认关且没有自动解除路径」。
// S3 把它演进成「开闸是 per-request 的，不是 per-registry 的」：
//   * 单资产卸载被门禁拒绝时，句柄 park 进凭据簿（拒绝 != 丢弃）；
//   * 帧边界由渲染层带**真实提交凭据**重放 RetireGeometryAssetByCredential；
//   * 凭据随 GeometryRetireRecord 走，⓪ 由 credential_proven 裁决，全局门禁标志不动。
//
// 本测试分两层：
//   GG-1/2  纯函数与记录字段（无设备可测）；
//   GG-3    凭据簿第 6 列行为；
//   GG-4/5  真实 SubmissionTracker + 可控探针构成的无设备台架，验证 scoped 准入、
//           阈值派生、四步归还收敛，以及完成证明的单调性；
//   GG-6    源码钉：把「凭据通道优先于 legacy 水位」「真身泵在薄转发之前」
//           「派发端不自造 token」「运行期不开全局门禁」钉在实现上。
//
// 无设备环境拿不到活的 GlobalSSBOBufferRegistry，所以 ⓪ 的凭据裁决只能由
// 纯函数（GG-2）+ 源码钉（GG-6）承载；GG-4 用空载荷证明「准入 + 四步收敛」，
// GG-5 用「持有行号但注册表缺失」让记录滞留在 ⓪，观测证明位的刷新与不回退。
//
// 所有源码匹配串一律纯 ASCII：中文注释会随 MSVC 代码页漂移。
// 必须从仓库根运行（ctest 已设 WORKING_DIRECTORY）。

#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include "LifecycleTestAccess.h"
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/assets/GeometryRetirement.h>
#include <hgl/scene/core/CredentialRetireBook.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>

#include <cstring>
using namespace hgl::render;
using namespace hgl::render::vulkan;



namespace
{
    using namespace hgl;
    using namespace hgl::scene;

    int g_failed = 0;
    int g_checks = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestGeometryGateCredential 失败: %s", what);
        }
        return ok;
    }

    // 过滤 '\r'：源码是 CRLF，needle 里不带 CR，否则跨行匹配必然落空。
    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream opener(path);
        if (!opener || opener->GetSize() <= 0)
            return false;

        char chunk[4096];
        char filtered[4096];
        int64 got;
        while ((got = opener->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
        {
            int f = 0;
            for (int64 i = 0; i < got; ++i)
            {
                if (chunk[i] != '\r')
                    filtered[f++] = chunk[i];
            }
            if (f > 0)
                out_text.Strcat(filtered, f);
        }
        return true;
    }

    bool ContainsToken(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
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

    // fail-closed：段落定位失败同样判不通过，绝不把「找不到」当成「不存在」。
    bool SegmentLacks(const AnsiString &src, const char *begin_needle,
                      const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;
        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;
        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) == nullptr;
    }

    bool OrderedBefore(const AnsiString &src, const char *first, const char *second)
    {
        const char *p1 = strstr(src.c_str(), first);
        if (!p1)
            return false;
        const char *p2 = strstr(src.c_str(), second);
        if (!p2)
            return false;
        return p1 < p2;
    }

    template<typename H>
    H MakeHandle(const uint32 index, const uint64 generation)
    {
        typename H::SlotRef slot;
        slot.index      = index;
        slot.generation = generation;
        return H::Make(0x1234ull, slot);
    }

    // ── 生命周期计数夹具 ────────────────────────────────────────────────
    class GateGeometry : public Geometry
    {
    public:

        static int live;

        explicit GateGeometry(const char *name)
            :Geometry(AnsiString(name),nullptr)
        {
            ++live;
        }

        ~GateGeometry() override { --live; }
    };

    int GateGeometry::live = 0;

    class GateAsset : public GeometryAsset
    {
    public:

        static int live;

        explicit GateAsset(GeometryAssetRegistry *reg)
            :GeometryAsset(reg,nullptr,nullptr)
        {
            ++live;
        }

        ~GateAsset() override { --live; }
    };

    int GateAsset::live = 0;

    // ── 无设备完成证明台架 ──────────────────────────────────────────────
    constexpr uint64_t kOracleGen = 7788;
    constexpr uint64_t kRingGeo   = 9101;

    VkQueue BenchQueue(const uint64_t id)
    {
        return (VkQueue)(size_t)id;
    }

    /// 可控完成探针：all_complete=false 且 complete_through=0 时不证明任何记录。
    class BenchProbe final : public ISubmissionProbe
    {
    public:

        bool     all_complete     = false;
        uint64_t complete_through = 0;

        SubmissionQueryResult Probe(const SubmissionRecord &record) override
        {
            return Judge(record);
        }

        SubmissionQueryResult Wait(const SubmissionRecord &record, const uint64_t) override
        {
            return Judge(record);
        }

    private:

        SubmissionQueryResult Judge(const SubmissionRecord &record) const
        {
            if (all_complete || record.token.submit_serial <= complete_through)
                return SubmissionQueryResult::Complete;

            return SubmissionQueryResult::Pending;
        }
    };

    /// 无设备查询源：四个访问器与 Queue 的同名方法一一对应。
    class BenchSource final : public ISubmissionQuerySource
    {
    public:

        SubmissionTracker *tracker    = nullptr;
        uint64_t           instance   = kRingGeo;
        uint64_t           generation = kOracleGen;
        bool               registered = true;

        uint64_t GetInstanceId() const override { return instance; }
        uint64_t GetDeviceGeneration() const override { return generation; }
        bool IsRingRegistered() const override { return registered; }
        SubmissionTracker *GetSubmissionTracker() const override { return tracker; }
    };

    // 凭据必须来自真实的 reserve/commit 两步：伪造 serial 会被 oracle 判 Unknown。
    bool BenchSubmit(SubmissionTracker &tracker, const uint64_t ring, GpuSubmissionToken *out)
    {
        uint64_t serial = 0;
        uint32_t slot   = 0;

        out->Reset();

        if (!tracker.ReserveSubmission(ring, &serial, &slot))
            return false;

        return tracker.CommitSubmission(ring, serial, slot, out);
    }

    GpuSubmissionToken MakeStructurallyValidToken()
    {
        GpuSubmissionToken token;
        token.queue_instance    = 7;
        token.device_generation = 9;
        token.submit_serial     = 12;
        token.fence_index       = 2;
        token.submitted         = 1;
        return token;
    }

    // ── GG-1：记录新字段 ────────────────────────────────────────────────
    void TestRecordCredentialFields()
    {
        GeometryRetireRecord record;

        Check(!record.credential.IsValid(), "GG-1a1 默认凭据无效（不带凭据的记录不得走凭据通道）");
        Check(!record.credential_proven, "GG-1a2 默认完成证明为假");
        Check(UINT64_MAX == record.ready_epoch, "GG-1a3 默认阈值 = 永久 pin");
        Check(!record.identity_deferred, "GG-1a4 默认身份不延迟移交");
        Check(0u == record.released_bits, "GG-1a5 默认无归还位");

        GeometryRetirePayload payload;
        GeometryRetireRecord five(nullptr, nullptr, nullptr, 0, payload);

        Check(!five.credential.IsValid(), "GG-1b1 五参构造仍不带凭据（既有调用点不变）");
        Check(!five.credential_proven, "GG-1b2 五参构造证明为假");
        Check(UINT64_MAX == five.ready_epoch, "GG-1b3 五参构造阈值仍为永久 pin");

        const GpuSubmissionToken token = MakeStructurallyValidToken();
        Check(token.IsValid(), "GG-1c1 手工凭据结构成立");

        record.credential = token;
        Check(12ull == record.credential.submit_serial, "GG-1c2 凭据可平凡拷贝进记录");
        Check(7ull == record.credential.queue_instance, "GG-1c3 队列身份随记录保留");

        record.credential.Reset();
        Check(!record.credential.IsValid(), "GG-1c4 Reset 后凭据失效");
    }

    // ── GG-2：⓪ 凭据裁决纯函数 ──────────────────────────────────────────
    void TestCredentialGateTruthTable()
    {
        const GpuSubmissionToken valid = MakeStructurallyValidToken();
        GpuSubmissionToken invalid;

        Check(GeometryRetireGate::Ready == GeometryRetireCredentialGate(valid, true),
              "GG-2a1 有效凭据 + 已证明 ⇒ 放行");
        Check(GeometryRetireGate::PoolRetireClosed == GeometryRetireCredentialGate(valid, false),
              "GG-2a2 有效凭据 + 未证明 ⇒ 挂住");
        Check(GeometryRetireGate::PoolRetireClosed == GeometryRetireCredentialGate(invalid, true),
              "GG-2a3 无效凭据即便声称已证明也挂住（fail-closed）");
        Check(GeometryRetireGate::PoolRetireClosed == GeometryRetireCredentialGate(invalid, false),
              "GG-2a4 无效凭据 + 未证明 ⇒ 挂住");

        Check(UINT64_MAX == GeometryRetireEpochFromSubmit(0), "GG-2b1 序号 0 ⇒ 永久 pin");
        Check(4ull == GeometryRetireEpochFromSubmit(1), "GG-2b2 序号 1 ⇒ 阈值 4（延迟 3）");
        Check(15ull == GeometryRetireEpochFromSubmit(12), "GG-2b3 序号 12 ⇒ 阈值 15");

        Check(!GeometryRetireEpochProven(UINT64_MAX, 1000), "GG-2c1 永久 pin 永不被水位证明");
        Check(GeometryRetireEpochProven(4, 4), "GG-2c2 水位达阈值 ⇒ 证明");
        Check(!GeometryRetireEpochProven(4, 3), "GG-2c3 水位未到阈值 ⇒ 不证明");
    }

    // ── GG-3：凭据簿第 6 列 ─────────────────────────────────────────────
    void TestBookGeometryColumn()
    {
        CredentialRetireBook book;

        Check(0 == book.PendingCount(), "GG-3a1 新簿为空");
        Check(0 == book.GeometryRequests().GetCount(), "GG-3a2 几何列为空");
        Check(!book.ParkGeometry(GeometryHandle()), "GG-3a3 无效句柄拒绝入簿");
        Check(0 == book.GeometryRequests().GetCount(), "GG-3a4 拒绝后仍为空");

        const GeometryHandle g1 = MakeHandle<GeometryHandle>(1, 1);
        const GeometryHandle g2 = MakeHandle<GeometryHandle>(2, 1);
        const GeometryHandle g3 = MakeHandle<GeometryHandle>(3, 1);

        Check(book.ParkGeometry(g1), "GG-3b1 首次 park 成功");
        Check(book.ParkGeometry(g1), "GG-3b2 重复 park 幂等返回成功");
        Check(1 == book.GeometryRequests().GetCount(), "GG-3b3 幂等不产生第二项");
        Check(book.ParkGeometry(g2), "GG-3b4 第二个句柄入簿");
        Check(book.ParkGeometry(g3), "GG-3b5 第三个句柄入簿");
        Check(3 == book.GeometryRequests().GetCount(), "GG-3b6 三项在列");
        Check(3 == book.PendingCount(), "GG-3b7 总数含几何列");
        Check(book.GeometryRequests()[0] == g1, "GG-3b8 保序 0");
        Check(book.GeometryRequests()[1] == g2, "GG-3b9 保序 1");
        Check(book.GeometryRequests()[2] == g3, "GG-3b10 保序 2");

        book.RemoveGeometryAt(1);
        Check(2 == book.GeometryRequests().GetCount(), "GG-3c1 摘除一项");
        Check(book.GeometryRequests()[0] == g1, "GG-3c2 摘除保序：前项不动");
        Check(book.GeometryRequests()[1] == g3, "GG-3c3 摘除保序：后项前移");

        // 派发端范式：倒序遍历摘账。正序会漏掉前移过来的项。
        for (int i = book.GeometryRequests().GetCount() - 1; i >= 0; --i)
            book.RemoveGeometryAt(i);
        Check(0 == book.GeometryRequests().GetCount(), "GG-3c4 倒序遍历清空");

        const BufferHandle b1 = MakeHandle<BufferHandle>(11, 1);
        Check(book.ParkIBO(b1), "GG-3d1 IBO 列入簿");
        Check(book.ParkGeometry(g1), "GG-3d2 几何列入簿");
        Check(1 == book.IBORequests().GetCount(), "GG-3d3 IBO 列独立");
        Check(1 == book.GeometryRequests().GetCount(), "GG-3d4 几何列独立");
        Check(2 == book.PendingCount(), "GG-3d5 总数为两列之和");
        book.RemoveGeometryAt(0);
        Check(1 == book.IBORequests().GetCount(), "GG-3d6 摘几何不动 IBO（按大类分列，不类型擦除）");

        CredentialRetireBook full;
        for (uint32 i = 0; i < 4096; ++i)
            full.ParkGeometry(MakeHandle<GeometryHandle>(i + 1, 1));
        Check(4096 == full.GeometryRequests().GetCount(), "GG-3e1 满列容量 4096");
        Check(!full.ParkGeometry(MakeHandle<GeometryHandle>(9000, 1)), "GG-3e2 满列拒绝新句柄");
        Check(4096 == full.GeometryRequests().GetCount(), "GG-3e3 满列拒绝不扩容");
        Check(full.ParkGeometry(MakeHandle<GeometryHandle>(1, 1)), "GG-3e4 满列仍对已有句柄幂等");

        full.Clear();
        Check(0 == full.PendingCount(), "GG-3f1 Clear 清空六列");
        Check(0 == full.GeometryRequests().GetCount(), "GG-3f2 Clear 后几何列为空");
    }

    // ── GG-4：scoped 准入 + 四步归还收敛 ────────────────────────────────
    void TestScopedAdmissionAndConvergence()
    {
        SubmissionTracker tracker(kOracleGen);
        BenchProbe        probe;
        BenchSource       source;

        tracker.SetProbe(&probe);
        source.tracker = &tracker;

        Check(tracker.RegisterRing(kRingGeo, BenchQueue(1), 8), "GG-4a1 注册几何队列环");

        GpuSubmissionToken credential;
        Check(BenchSubmit(tracker, kRingGeo, &credential), "GG-4a2 取得真实提交凭据");
        Check(credential.IsValid(), "GG-4a3 凭据结构成立");
        Check(1ull == credential.submit_serial, "GG-4a4 首次提交序号为 1");

        const DeviceQueueCompletionOracle oracle(&source);
        Check(SubmissionCompletion::Pending == oracle.Query(credential), "GG-4a5 未证明前判 Pending");

        GeometryAssetRegistry registry;
        CredentialRetireBook  book;

        registry.SetGPURetireOpen(true);
        registry.SetCredentialRetireBook(&book);

        Check(registry.IsGeometryUnloadGateClosed(), "GG-4b1 全局卸载门禁仍关（S3 不动标志）");
        Check(!registry.IsBoundedRetireEvidenceActive(), "GG-4b2 未绑定退役时钟 ⇒ legacy 水位通道不成立");
        Check(&book == registry.GetCredentialRetireBook(), "GG-4b3 句柄簿已挂（非拥有指针）");

        const int geo_live   = GateGeometry::live;
        const int asset_live = GateAsset::live;

        GateAsset    *asset = new GateAsset(&registry);
        GateGeometry *geo   = new GateGeometry("gg-scoped");

        Check(asset->CommitGeometry(geo), "GG-4b4 先提交负载");
        Check(geo->MarkGeometryActive(), "GG-4b5 发布过才可退休");
        Check(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(registry,asset), "GG-4b6 资产入表（所有权移交本表）");

        const GeometryHandle handle = registry.HandleOf(asset);
        Check(handle.IsValid(), "GG-4b7 取得可解析句柄");

        const int refused0 = registry.GetRefusedSingleUnloadCount();

        Check(!registry.BeginRetire(asset, "gg-no-credential"), "GG-4c1 无凭据的单资产卸载被拒");
        Check(refused0 + 1 == registry.GetRefusedSingleUnloadCount(), "GG-4c2 拒绝计数 +1");
        Check(1 == book.GeometryRequests().GetCount(), "GG-4c3 拒绝不等于丢弃：句柄已 park");
        Check(book.GeometryRequests()[0] == handle, "GG-4c4 park 的就是原句柄");
        Check(0 == registry.GetRetiringCount(), "GG-4c5 被拒时不产生退休记录");
        Check(registry.IsGeometryHandleAlive(handle), "GG-4c6 被拒后句柄仍可解析");

        GpuSubmissionToken invalid;
        Check(!registry.RetireGeometryAssetByCredential(handle, invalid, "gg-invalid"),
              "GG-4d1 非法凭据不受理");
        Check(!registry.RetireGeometryAssetByCredential(GeometryHandle(), credential, "gg-null-handle"),
              "GG-4d2 空句柄不受理");
        Check(refused0 + 1 == registry.GetRefusedSingleUnloadCount(),
              "GG-4d3 入口前置拒绝不计入门禁拒绝数（在 BeginRetire 之前返回）");
        Check(0 == registry.GetRetiringCount(), "GG-4d4 前置拒绝不产生记录");

        Check(registry.RetireGeometryAssetByCredential(handle, credential, "gg-credential"),
              "GG-4e1 凭据 scoped 准入成立");
        Check(registry.IsGeometryUnloadGateClosed(), "GG-4e2 准入没有升级成全局开闸");
        Check(refused0 + 1 == registry.GetRefusedSingleUnloadCount(), "GG-4e3 scoped 放行不再累加拒绝数");
        Check(1 == registry.GetRetiringCount(), "GG-4e4 产生一条退休记录");

        const GeometryRetireRecord &rec = registry.GetRetiringRecords()[0];
        Check(rec.credential.IsValid(), "GG-4e5 凭据随记录走");
        Check(1ull == rec.credential.submit_serial, "GG-4e6 记录内凭据序号正确");
        Check(4ull == rec.ready_epoch, "GG-4e7 阈值由凭据序号派生（1 + 3）");
        Check(UINT64_MAX != rec.ready_epoch, "GG-4e8 阈值有限：不是永久 pin");
        Check(!rec.credential_proven, "GG-4e9 受理时完成证明尚未成立");
        Check(rec.identity_deferred, "GG-4e10 借用在手 ⇒ 身份延迟移交");
        Check(!registry.IsGeometryHandleAlive(handle), "GG-4e11 身份已失效（载荷延迟交还）");

        probe.all_complete = true;
        tracker.ResolveSubmittedRecords();
        Check(SubmissionCompletion::Complete == oracle.Query(credential), "GG-4f1 探针证明完成");

        Check(1 == registry.PumpGeometryRetirement(64, &oracle), "GG-4f2 带 oracle 的泵一次收敛");
        Check(0 == registry.GetRetiringCount(), "GG-4f3 记录出表");
        Check(geo_live == GateGeometry::live, "GG-4f4 Geometry 已销毁");
        Check(asset_live == GateAsset::live, "GG-4f5 GeometryAsset 已销毁");
        Check(1 == book.GeometryRequests().GetCount(), "GG-4f6 摘账由派发端负责，入口不自摘");
    }

    // ── GG-5：完成证明单调刷新 ──────────────────────────────────────────
    void TestCredentialProofMonotonic()
    {
        SubmissionTracker tracker(kOracleGen);
        BenchProbe        probe;
        BenchSource       source;

        tracker.SetProbe(&probe);
        source.tracker = &tracker;

        Check(tracker.RegisterRing(kRingGeo, BenchQueue(2), 8), "GG-5a1 注册几何队列环");

        GpuSubmissionToken credential;
        Check(BenchSubmit(tracker, kRingGeo, &credential), "GG-5a2 取得真实提交凭据");

        const DeviceQueueCompletionOracle oracle(&source);

        GeometryAssetRegistry registry;
        registry.SetGPURetireOpen(true);

        const int geo_live   = GateGeometry::live;
        const int asset_live = GateAsset::live;

        GateAsset    *asset = new GateAsset(&registry);
        GateGeometry *geo   = new GateGeometry("gg-pinned");
        geo->SetGeometryID(9u);     //持有行号但没有注册表 ⇒ ⓪ 必然拦下

        Check(asset->CommitGeometry(geo), "GG-5b1 先提交负载");
        Check(geo->MarkGeometryActive(), "GG-5b2 发布过才可退休");
        Check(hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(registry,asset), "GG-5b3 资产入表");

        const GeometryHandle handle = registry.HandleOf(asset);
        Check(handle.IsValid(), "GG-5b4 句柄可解析");
        Check(registry.RetireGeometryAssetByCredential(handle, credential, "gg-pinned"),
              "GG-5b5 凭据准入成立");
        Check(1 == registry.GetRetiringCount(), "GG-5b6 记录在表");

        Check(0 == registry.PumpGeometryRetirement(), "GG-5c1 旧入口（无 oracle）不推进");
        Check(!registry.GetRetiringRecords()[0].credential_proven, "GG-5c2 无 oracle ⇒ 不刷新证明");
        Check(GeometryRetireGate::PoolMissing == registry.GetRetiringRecords()[0].LastGate(),
              "GG-5c3 停在 ⓪（注册表缺失）");

        Check(0 == registry.PumpGeometryRetirement(64, &oracle), "GG-5d1 Pending 不推进");
        Check(!registry.GetRetiringRecords()[0].credential_proven, "GG-5d2 Pending ⇒ 证明仍为假");

        probe.all_complete = true;
        tracker.ResolveSubmittedRecords();
        Check(0 == registry.PumpGeometryRetirement(64, &oracle),
              "GG-5e1 证明成立但 ⓪ 仍被注册表缺失拦下（证明 != 归还）");
        Check(registry.GetRetiringRecords()[0].credential_proven, "GG-5e2 Complete ⇒ 证明置位");

        source.registered = false;      //环注销 ⇒ oracle 只能回 Unknown
        Check(SubmissionCompletion::Unknown == oracle.Query(credential), "GG-5f1 环注销后判 Unknown");
        Check(0 == registry.PumpGeometryRetirement(64, &oracle), "GG-5f2 Unknown 不推进");
        Check(registry.GetRetiringRecords()[0].credential_proven,
              "GG-5f3 证明单调：Unknown 不回退已成立的证明");
        Check(1 == registry.GetRetiringCount(), "GG-5f4 记录始终滞留");

        Check(1 == registry.SealOutstandingRetirements("gg-seal"), "GG-5g1 封缄返回残留条数");
        Check(geo_live + 1 == GateGeometry::live, "GG-5g2 leak_and_report：Geometry 刻意保留");
        Check(asset_live + 1 == GateAsset::live, "GG-5g3 leak_and_report：Asset 刻意保留");
    }

    // ── GG-6：源码钉 ────────────────────────────────────────────────────
    void TestSourcePins(const AnsiString &retire_hdr, const AnsiString &retire_src,
                        const AnsiString &reg_hdr, const AnsiString &reg_src,
                        const AnsiString &book_hdr, const AnsiString &ctx_src,
                        const AnsiString &runner_src)
    {
        Check(ContainsToken(retire_hdr, "GpuSubmissionToken         credential;"),
              "GG-6a1 记录内嵌不可变提交凭据");
        Check(ContainsToken(retire_hdr, "bool                       credential_proven = false;"),
              "GG-6a2 记录内嵌完成证明位，默认假");
        Check(ContainsToken(retire_hdr, "inline GeometryRetireGate GeometryRetireCredentialGate("),
              "GG-6a3 ⓪ 凭据裁决抽成纯函数（无设备可测）");
        Check(SegmentContains(retire_hdr, "inline GeometryRetireGate GeometryRetireCredentialGate(",
                              "const char * GeometryRetireGateName",
                              "credential.IsValid() && credential_proven"),
              "GG-6a4 纯函数要求凭据有效与证明同时成立");

        Check(OrderedBefore(retire_src, "const bool silent", "if (record.credential.IsValid())"),
              "GG-6b1 关闭期成对静默仍先于凭据通道");
        Check(OrderedBefore(retire_src, "if (record.credential.IsValid())",
                            "if (GeometryRetireEpochProven("),
              "GG-6b2 凭据通道优先于 legacy 水位通道");
        Check(SegmentContains(retire_src, "if (record.credential.IsValid())",
                              "if (GeometryRetireEpochProven(",
                              "return GeometryRetireCredentialGate(record.credential, record.credential_proven);"),
              "GG-6b3 有凭据的记录由 credential_proven 裁决，不再看全局门禁标志");

        Check(ContainsToken(reg_hdr, "bool RetireGeometryAssetByCredential("),
              "GG-6c1 注册表提供凭据 scoped 退休入口");
        Check(ContainsToken(reg_hdr,
                            "int PumpGeometryRetirement(int max_records, const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);"),
              "GG-6c2 泵提供带 oracle 的重载（基类指针，与既有六个生产泵对齐）");
        Check(ContainsToken(reg_hdr, "int PumpGeometryRetirement(int max_records = INT_MAX);"),
              "GG-6c3 旧入口签名保持不变（关闭序列仍可用）");
        Check(ContainsToken(reg_hdr, "void SetCredentialRetireBook(CredentialRetireBook *book)"),
              "GG-6c4 注册表可挂非拥有句柄簿");
        Check(ContainsToken(reg_hdr, "hgl::atom_bool   geometry_unload_gate_open {false};"),
              "GG-6c5 全局卸载门禁仍默认关：凭据不得升级成全局开闸");

        Check(OrderedBefore(reg_src, "const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle)",
                            "return PumpGeometryRetirement(max_records,nullptr);"),
              "GG-6d1 两参真身在薄转发之前（既有源码钉按首个匹配定位泵体）");
        Check(SegmentContains(reg_src,
                              "if(oracle && record.credential.IsValid() && !record.credential_proven)",
                              "const bool progressed = GeometryRetireAdvance",
                              "SubmissionCompletion::Complete == oracle->Query(record.credential)"),
              "GG-6d2 只有 Complete 才置位，且在推进四步之前");
        Check(SegmentContains(reg_src, "bool GeometryAssetRegistry::RetireGeometryAssetByCredential",
                              "int GeometryAssetRegistry::SealOutstandingRetirements",
                              "pending_retire_credential.Reset();"),
              "GG-6d3 凭据只在本次受理期间可见，落进记录后立刻清空");
        Check(OrderedBefore(reg_src, "pending_retire_credential = credential;",
                            "const bool accepted = BeginRetire(borrow.Get(),reason);"),
              "GG-6d4 先安置凭据再走 BeginRetire");
        Check(SegmentContains(reg_src, "bool GeometryAssetRegistry::SingleAssetUnloadAllowed",
                              "++refuse_single_unload;",
                              "if(pending_retire_credential.IsValid())"),
              "GG-6d5 scoped 放行在拒绝计数之前（per-request，不是 per-registry）");
        Check(SegmentContains(reg_src, "if(!SingleAssetUnloadAllowed(reason))",
                              "unload_admission.CommitSet",
                              "credential_retire_book->ParkGeometry(park_handle);"),
              "GG-6d6 门禁拒绝时 park 句柄，拒绝不等于丢弃");
        Check(SegmentContains(reg_src, "if(pending_retire_credential.IsValid())",
                              "if(!payload.HasPoolResources())",
                              "record.ready_epoch = GeometryRetireEpochFromSubmit(pending_retire_credential.submit_serial);"),
              "GG-6d7 阈值由凭据序号派生，不是永久 pin");

        Check(ContainsToken(book_hdr, "bool ParkGeometry"), "GG-6e1 句柄簿第 6 列提供 park");
        Check(ContainsToken(book_hdr, "&GeometryRequests()"), "GG-6e2 句柄簿第 6 列提供只读访问");
        Check(ContainsToken(book_hdr, "void RemoveGeometryAt"), "GG-6e3 句柄簿第 6 列提供保序摘账");
        Check(!ContainsToken(book_hdr, "GpuSubmissionToken"),
              "GG-6e4 簿只存句柄不存 token（凭据由派发端在帧边界提供）");

        const char *B_BIND = "buffer_manager->SetBufferRetireRing(&buffer_retire_ring_);";
        const char *E_BIND = "resource_domain_manager = module_manager->GetOrCreate<SSBOBufferRegistry>();";
        const char *B_DISP = "uint32 GraphicsContext::DispatchCredentialRetires(";
        const char *E_DISP = "TextureManager *GraphicsContext::GetTextureManager()";

        Check(SegmentContains(ctx_src, B_BIND, E_BIND,
                              "geometry_asset_registry_.SetCredentialRetireBook(&credential_retire_book_);"),
              "GG-6f1 几何注册表在初始化期挂簿");
        Check(SegmentContains(ctx_src, B_DISP, E_DISP, "RetireGeometryAssetByCredential("),
              "GG-6f2 派发端改调凭据入口");
        Check(SegmentContains(ctx_src, B_DISP, E_DISP, "credential_retire_book_.RemoveGeometryAt(i);"),
              "GG-6f3 受理成功才摘账");
        Check(SegmentLacks(ctx_src, B_DISP, E_DISP, "OpenGeometryUnloadGate"),
              "GG-6f4 派发端不开全局门禁");

        const char *B_FRAME = "void WorldRenderRunner::PumpRetirementAfterSubmit()";
        const char *E_FRAME = "bool WorldRenderRunner::SubmitFrameToRenderTarget(";

        Check(SegmentContains(ctx_src, B_DISP, E_DISP, "credential_retire_book_.GeometryRequests()"),
              "GG-6f5 派发端消费的是请求簿几何列");
        Check(SegmentContains(runner_src, B_FRAME, E_FRAME,
                              "::hgl::render::vulkan::MultiQueueCompletionOracle geometry_oracle;"),
              "GG-6g1 帧边界栈上建 oracle（只存来源裸指针，必须短生命周期）");
        Check(SegmentContains(runner_src, B_FRAME, E_FRAME, "geometry_oracle.Add(queue);"),
              "GG-6g2 只登记 RT 的图形队列");
        Check(SegmentContains(runner_src, B_FRAME, E_FRAME,
                              "geometry_registry->PumpGeometryRetirement(kRecordBudgetPerFrame, &geometry_oracle);"),
              "GG-6g3 帧边界改调带 oracle 的泵");
        Check(OrderedBefore(runner_src, "::hgl::render::vulkan::MultiQueueCompletionOracle geometry_oracle;",
                            "geometry_registry->PumpGeometryRetirement(kRecordBudgetPerFrame, &geometry_oracle);"),
              "GG-6g4 先建 oracle 再泵");
        Check(!ContainsToken(runner_src, "geometry_registry->OpenGeometryUnloadGate()"),
              "GG-6g5 运行期没有任何自动解除全局门禁的路径");
    }
}///namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestGeometryGateCredential"));

    TestRecordCredentialFields();
    TestCredentialGateTruthTable();
    TestBookGeometryColumn();
    TestScopedAdmissionAndConvergence();
    TestCredentialProofMonotonic();

    AnsiString retire_hdr, retire_src, reg_hdr, reg_src, book_hdr, ctx_src, runner_src;

    if (!ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/GeometryRetirement.h"), retire_hdr)
        || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryRetirement.cpp"), retire_src)
        || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/GeometryAssetRegistry.h"), reg_hdr)
        || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryAssetRegistry.cpp"), reg_src)
        || !ReadSource(OS_TEXT("inc/hgl/scene/core/CredentialRetireBook.h"), book_hdr)
        || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_src)
        || !ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderRunner.cpp"), runner_src))
    {
        GLogError(u8"TestGeometryGateCredential: 源文件必须可读（从仓库根运行本测试）");
        return 1;
    }

    TestSourcePins(retire_hdr, retire_src, reg_hdr, reg_src, book_hdr, ctx_src, runner_src);

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestGeometryGateCredential: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestGeometryGateCredential: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
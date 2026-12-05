/**
 * TestGeometryAssetOwnership —— `GeometryAsset` 提交路径的**所有权契约**（批次 R4-pre-a）。
 *
 * ── 被钉死的行为 ────────────────────────────────────────────────────────────
 *
 * `CommitAsyncGeometry` 原先返回 `bool`，把两件互不相干的事揉成一个位：
 *   「句柄有没有接住这份几何」与「这份几何此刻该由谁销毁」。
 * 旧实现在**迟到提交 + 退休已开放**分支里自己 `delete geo` **又**返回 `false`，
 * 而两个调用点（`GeometryStreamingSystem` 的经典路径与 DMA 路径）按 `false ⇒ 我删`
 * 的约定再删一次 = **双重释放**；反过来，在**退休未开放**分支返回 `false` 却不删，
 * 调用点照删不误 = 在设备状态未证明可退休时销毁带 GPU 依赖的几何体（违反 pin 模式）。
 *
 * 现在返回值是三态 `GeometryCommit`，本测试用一个只计数、不碰 GPU 的 `Geometry`
 * 派生类把「谁删、删几次、记不记账」变成可断言的事实：
 *
 * | 场景 | 返回值 | 对象存活数 | 记账 |
 * |------|--------|-----------|------|
 * | 正常提交 | `Committed` | 句柄持有（+1） | 无 |
 * | 空指针 | `CallerDeletes` | 不变 | 走 `FailAsyncLoad` |
 * | 迟到 + 退休开 | `CallerDeletes` | 实现**不删**（仍 +1） | 准入拒绝 +1 |
 * | 迟到 + 退休关 | `RegistryRetains` | 保活（仍 +1） | 退休拒绝 +1 |
 * | 重复提交 + 退休开 | `Committed` | 后到那份被删**一次** | 无 |
 * | 重复提交 + 退休关 | `Committed` | 后到那份保活 | 退休拒绝 +1 |
 * | `~GeometryAsset` + 退休关 | —— | 保活 | 退休拒绝 +1 |
 *
 * 不需要真实 `VkDevice`：`Geometry` 的构造/析构路径对空 `GeometryData`、空池都是
 * 空操作，因此本测试可在无图形设备的 `src/ecs/tests` 环境直接跑。
 */

#include <hgl/graph/asset/GeometryAsset.h>
#include <hgl/graph/asset/GeometryAssetRegistry.h>
#include <hgl/graph/geo/VKGeometry.h>
#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

namespace
{
    using namespace hgl;
    using hgl::graph::Geometry;
    using hgl::graph::GeometryAsset;
    using hgl::graph::GeometryAssetRegistry;
    using hgl::graph::GeometryCommit;

    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if(!ok)
        {
            ++g_failed;
            GLogError(u8"TestGeometryAssetOwnership 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return(ok);
    }

    /// 只统计「活着几个」的 Geometry，用来证明删除责任落在谁头上。
    class CountedGeometry : public Geometry
    {
    public:

        static int live;

        explicit CountedGeometry(const char *name)
            :Geometry(AnsiString(name),nullptr)
        {
            ++live;
        }

        ~CountedGeometry() override { --live; }
    };

    int CountedGeometry::live = 0;

    /// 每个场景独立建注册器，计数器天然从 0 起算。
    void TestCommitSuccess()
    {
        GeometryAssetRegistry registry;
        GeometryAsset asset(&registry,nullptr,nullptr);

        CountedGeometry *geo = new CountedGeometry("success");
        const uint32_t admissions0 = registry.GetRefusedAdmissionCount();
        const uint32_t retirements0 = registry.GetRefusedRetirementCount();

        Check(asset.CommitAsyncGeometry(geo)==GeometryCommit::Committed,"正常提交应返回 Committed");
        Check(asset.IsReady(),"Committed 后句柄应 IsReady");
        Check(asset.GetGeometry()==static_cast<Geometry *>(geo),"句柄应持有提交的几何体");
        Check(!asset.IsAsyncRequested(),"提交成功后应清掉 async_requested");
        Check(CountedGeometry::live==1,"Committed ⇒ 唯一所有者是句柄，此刻没有对象被销毁");
        Check(registry.GetRefusedAdmissionCount()==admissions0,"正常路径不该记准入拒绝");
        Check(registry.GetRefusedRetirementCount()==retirements0,"正常路径不该记退休拒绝");

        // asset 析构（退休仍开放）带走 geo。
        Check(CountedGeometry::live==1,"场景结束前句柄仍持有几何体");
    }

    void TestCommitNullGeometry()
    {
        GeometryAssetRegistry registry;
        GeometryAsset asset(&registry,nullptr,nullptr);

        Check(asset.CommitAsyncGeometry(nullptr)==GeometryCommit::CallerDeletes,
              "空指针按 CallerDeletes 返回（delete nullptr 无副作用）");
        Check(!asset.IsReady(),"空指针提交后不应 Resident");
        Check(!asset.IsAsyncRequested(),"FailAsyncLoad 应清掉 async_requested");
        Check(CountedGeometry::live==0,"空指针路径不涉及任何对象");
    }

    void TestLateCommitRetireOpen()
    {
        GeometryAssetRegistry registry;
        registry.CloseAdmissions(true);   // 准入关、退休开 ⇒ 删除是安全的

        GeometryAsset asset(&registry,nullptr,nullptr);
        CountedGeometry *geo = new CountedGeometry("late-open");

        const uint32_t admissions0 = registry.GetRefusedAdmissionCount();
        const uint32_t retirements0 = registry.GetRefusedRetirementCount();

        Check(asset.CommitAsyncGeometry(geo)==GeometryCommit::CallerDeletes,
              "迟到提交（退休开）应返回 CallerDeletes");
        Check(!asset.IsReady(),"被拒的提交不得让已退休句柄复活");
        Check(!asset.IsAsyncRequested(),"被拒后应清掉 async 标记");
        Check(CountedGeometry::live==1,"实现内部一律不 delete —— 这正是旧双重释放的根因");
        Check(registry.GetRefusedAdmissionCount()==admissions0+1,"迟到提交应计一次准入拒绝");
        Check(registry.GetRefusedRetirementCount()==retirements0,"准入拒绝不该串进退休桶");

        delete geo;                       // 调用方按契约删，且只删一次
        Check(CountedGeometry::live==0,"CallerDeletes ⇒ 调用方删一次即归零");
    }

    void TestLateCommitRetireClosed()
    {
        GeometryAssetRegistry registry;
        registry.CloseAdmissions(false);  // 准入关、退休也关 ⇒ 谁都不能删

        GeometryAsset asset(&registry,nullptr,nullptr);
        CountedGeometry *geo = new CountedGeometry("late-closed");

        const uint32_t admissions0 = registry.GetRefusedAdmissionCount();
        const uint32_t retirements0 = registry.GetRefusedRetirementCount();

        Check(asset.CommitAsyncGeometry(geo)==GeometryCommit::RegistryRetains,
              "迟到提交（退休关）应返回 RegistryRetains");
        Check(!asset.IsReady(),"被拒的提交不得让句柄复活");
        Check(CountedGeometry::live==1,"对象按 O1=leak_and_report 保活");
        Check(registry.GetRefusedRetirementCount()==retirements0+1,"保活要计一次退休拒绝");
        Check(registry.GetRefusedAdmissionCount()==admissions0,"退休拒绝不该串进准入桶");

        // 模拟关闭流程后续拿到设备证据：此时才允许销毁，且只由持有者负责。
        registry.SetGPURetireOpen(true);
        delete geo;
        Check(CountedGeometry::live==0,"退休位打开后才可安全释放");
    }

    void TestDuplicateCommitRetireOpen()
    {
        GeometryAssetRegistry registry;   // 默认准入/退休都开

        GeometryAsset asset(&registry,nullptr,nullptr);
        CountedGeometry *first = new CountedGeometry("dup-first");
        CountedGeometry *second = new CountedGeometry("dup-second");

        Check(asset.CommitAsyncGeometry(first)==GeometryCommit::Committed,"首次提交应成功");
        Check(CountedGeometry::live==2,"两份都还活着（second 尚未处置）");

        const uint32_t retirements0 = registry.GetRefusedRetirementCount();

        Check(asset.CommitAsyncGeometry(second)==GeometryCommit::Committed,
              "重复提交仍返回 Committed（句柄本就 Resident）");
        Check(asset.GetGeometry()==static_cast<Geometry *>(first),"重复提交应保留先到那份");
        Check(CountedGeometry::live==1,"后到那份应被删除且只删一次");
        Check(registry.GetRefusedRetirementCount()==retirements0,"退休开放时直接删除，无需记账");
    }

    void TestDuplicateCommitRetireClosed()
    {
        GeometryAssetRegistry registry;
        GeometryAsset *asset = new GeometryAsset(&registry,nullptr,nullptr);

        CountedGeometry *first = new CountedGeometry("dup-keep");
        Check(asset->CommitAsyncGeometry(first)==GeometryCommit::Committed,"首次提交应成功");

        registry.SetGPURetireOpen(false);

        CountedGeometry *second = new CountedGeometry("dup-late");
        const uint32_t retirements0 = registry.GetRefusedRetirementCount();

        Check(asset->CommitAsyncGeometry(second)==GeometryCommit::Committed,
              "重复提交仍应返回 Committed（调用方撒手）");
        Check(CountedGeometry::live==2,"退休未开放 ⇒ 后到那份保活，谁都不许删");
        Check(registry.GetRefusedRetirementCount()==retirements0+1,"保活要计一次退休拒绝");
        Check(asset->GetGeometry()==static_cast<Geometry *>(first),"先到那份仍是句柄持有的那份");

        // 析构同样不得销毁（R4-pre-a 的闸门收口）。
        delete asset;
        Check(CountedGeometry::live==2,"退休未开放时 ~GeometryAsset 不得销毁几何体");
        Check(registry.GetRefusedRetirementCount()==retirements0+2,"~GeometryAsset 再记一次退休拒绝");

        registry.SetGPURetireOpen(true);
        delete first;
        delete second;
        Check(CountedGeometry::live==0,"退休位打开后测试自行清账，不掩盖真实泄漏");
    }

    void TestDestructorGate()
    {
        GeometryAssetRegistry registry;
        GeometryAsset *asset = new GeometryAsset(&registry,nullptr,nullptr);

        CountedGeometry *geo = new CountedGeometry("dtor-gate");
        Check(asset->CommitAsyncGeometry(geo)==GeometryCommit::Committed,"首次提交应成功");
        Check(CountedGeometry::live==1,"句柄持有几何体");

        registry.SetGPURetireOpen(false);
        const uint32_t retirements0 = registry.GetRefusedRetirementCount();

        delete asset;
        Check(CountedGeometry::live==1,"退休未开放 ⇒ 析构保活 + 记账，析构不是安全机制");
        Check(registry.GetRefusedRetirementCount()==retirements0+1,"~GeometryAsset 应计一次退休拒绝");

        registry.SetGPURetireOpen(true);
        delete geo;
        Check(CountedGeometry::live==0,"设备证据到位后由持有者释放");
    }

    // ── GO-1：几何身份表契约（rh4-geometry-owner）─────────────────────────────
    //
    // 真实 `GeometryAsset` 入表必须有 Vulkan 设备（`CreateUniqueFromSpec` / `GetOrLoad`
    // 都先判 `device`），而本步判定的是**身份纪律**，与 GPU 无关。因此分三层：
    //   · 身份机制在**生产同一个** `GenerationalSlotMap<GeometryAssetTag,GeometryAsset>`
    //     上验证，载荷是真实 `GeometryAsset`（空设备构造，析构不触碰任何 Vulkan API）；
    //   · 注册器公开 API 的 fail-closed 行为直接运行期验证；
    //   · 注册器接线（唯一入表点 / 失效顺序 / 清域）用源码契约钉死。

    using GeometrySlotMap = GenerationalSlotMap<GeometryAssetTag,GeometryAsset>;
    using GeometryTx      = ResourceRegistryTransaction<GeometryAssetTag,GeometryAsset>;
    using GeometryBorrow  = ResourceBorrow<GeometryAssetTag,GeometryAsset>;

    bool ReadSource(const OSString &path,AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if(!fis || fis->GetSize()<=0)
            return(false);

        char  chunk[4096];
        int64 got;

        while((got=fis->Read(chunk,static_cast<int64>(sizeof(chunk))))>0)
            out_text.Strcat(chunk,static_cast<int>(got));

        return(true);
    }

    bool SegmentContains(const AnsiString &src,const char *begin_needle,
                         const char *end_needle,const char *needle)
    {
        const char *begin=strstr(src.c_str(),begin_needle);
        if(!begin)
            return(false);

        const char *end=strstr(begin,end_needle);
        if(!end)
            return(false);

        const AnsiString segment(begin,static_cast<int>(end-begin));
        return(strstr(segment.c_str(),needle)!=nullptr);
    }

    int CountOccurrences(const AnsiString &src,const char *needle)
    {
        const int   len=static_cast<int>(strlen(needle));
        const char *p=src.c_str();
        int         n=0;

        while(p && (p=strstr(p,needle))!=nullptr)
        {
            ++n;
            p+=len;
        }

        return(n);
    }

    /// 与生产 `RegisterAsset` 同一套两阶段登记：失败不留半登记。
    GeometryHandle RegisterGeometry(GeometrySlotMap &map,GeometryAsset *asset)
    {
        GeometryTx tx;

        if(tx.PrepareUnnamed(map,asset)!=RegistryPrepareResult::Ok)
            return(GeometryHandle());

        return(tx.Commit());
    }

    void TestGeometryIdentityBorrow()
    {
        GeometryAssetRegistry registry;
        GeometrySlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        GeometryAsset a(&registry,nullptr,nullptr);
        GeometryAsset b(&registry,nullptr,nullptr);

        const GeometryHandle ha=RegisterGeometry(map,&a);
        const GeometryHandle hb=RegisterGeometry(map,&b);

        Check(ha.IsValid(),"GO-1 登记必须给出有效身份");
        Check(hb.IsValid(),"GO-1 第二条登记必须给出有效身份");
        Check(ha!=hb,"GO-1 两个资产的身份必须互不相同");
        Check(map.PeekForDiagnostics(ha)==&a,"GO-1 身份必须解析到登记的那个对象");
        Check(map.FindHandle(&a)==ha,"GO-1 反查必须给出同一身份");
        Check(map.GetStats().live_count==2,"GO-1 两条登记后存活数应为 2");

        {
            GeometryBorrow borrow=GeometryBorrow::Borrow(map,ha);
            Check(borrow.Get()==&a,"GO-1 借用必须拿到载荷");

            GeometryAsset *handed=nullptr;
            Check(map.ReleaseSlot(ha,handed)==GeometrySlotMap::ReleaseResult::DeferredUses,
                  "GO-1 有借用在手时物理交还必须推迟");
            Check(handed==nullptr,"GO-1 推迟时不得交出载荷");
            Check(!map.IsAlive(ha),"GO-1 推迟不等于仍可解析：身份必须立刻失效");
            Check(map.PeekForDiagnostics(ha)==nullptr,"GO-1 失效后新的解析必须失败");
            Check(borrow.Get()==&a,"GO-1 已借出的载荷在归还前仍然安全");
        }

        Check(map.IsAlive(hb),"GO-1 释放一条不得波及另一条");
        Check(map.FindHandle(&a).IsValid()==false,"GO-1 已失效资产不得再被反查出身份");

        // 全表失效必须先于销毁：这是 Clear() 的顺序契约在身份表侧的等价判定。
        map.InvalidateAll();
        Check(!map.IsAlive(hb),"GO-1 InvalidateAll 必须让剩余身份全部失效");
        Check(map.FindHandle(&b).IsValid()==false,"GO-1 全表失效后反查必须为空");
        Check(map.GetStats().live_count==0,"GO-1 全表失效后存活数应归零");
    }

    void TestGeometryIdentityGeneration()
    {
        GeometryAssetRegistry registry;
        GeometrySlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        GeometryAsset first(&registry,nullptr,nullptr);
        const GeometryHandle old_handle=RegisterGeometry(map,&first);
        Check(old_handle.IsValid(),"GO-1 前置：首条登记必须成功");

        GeometryAsset *handed=nullptr;
        Check(map.ReleaseSlot(old_handle,handed)==GeometrySlotMap::ReleaseResult::Released,
              "GO-1 无借用时必须立即交出载荷");
        Check(handed==&first,"GO-1 交出的必须是登记的那个对象");

        // 同址重建：槽位可以复用，但代际必须换 —— 否则旧句柄会静默命中新对象。
        GeometryAsset rebuilt(&registry,nullptr,nullptr);
        const GeometryHandle new_handle=RegisterGeometry(map,&rebuilt);

        Check(new_handle.IsValid(),"GO-1 重建登记必须成功");
        Check(new_handle.Index()==old_handle.Index(),"GO-1 释放后的槽位应被复用");
        Check(new_handle.Generation()!=old_handle.Generation(),"GO-1 槽位复用必须换代");
        Check(map.PeekForDiagnostics(old_handle)==nullptr,"GO-1 旧代际句柄不得命中重建对象");
        Check(map.PeekForDiagnostics(new_handle)==&rebuilt,"GO-1 新身份必须解析到重建对象");

        // 失败回滚：取消预留后不得留下任何身份或存活计数。
        const uint64 live_before=map.GetStats().live_count;
        GeometryAsset rolled_back(&registry,nullptr,nullptr);
        {
            GeometryTx tx;
            Check(tx.PrepareUnnamed(map,&rolled_back)==RegistryPrepareResult::Ok,
                  "GO-1 预留本身应成功");
            tx.Abort();
        }
        Check(map.GetStats().live_count==live_before,"GO-1 取消预留不得留下存活身份");
        Check(map.FindHandle(&rolled_back).IsValid()==false,"GO-1 取消预留不得留下可反查的身份");
    }

    void TestGeometryRegistryFailClosed()
    {
        GeometryAssetRegistry registry;

        Check(registry.HandleOf(nullptr).IsValid()==false,"GO-1 空资产反查必须给出无效句柄");
        Check(!registry.IsGeometryHandleAlive(GeometryHandle()),"GO-1 空句柄必须解析失败");
        Check(registry.BorrowGeometry(GeometryHandle()).Get()==nullptr,"GO-1 空句柄借用必须失败");
        Check(registry.GetHandleStats().live_count==0,"GO-1 未登记任何资产时存活数应为 0");

        GeometryAsset outsider(&registry,nullptr,nullptr);
        Check(registry.HandleOf(&outsider).IsValid()==false,
              "GO-1 未经 RegisterAsset 入表的对象不得有身份");

        // 清域走准入：空域无占用 ⇒ 放行；此后任何借用都确定失败。
        GeometryAssetRegistry::HandleSlotMap::CloseBlockers blockers;
        Check(registry.CloseHandles(nullptr,&blockers)==GeometryAssetRegistry::HandleSlotMap::CloseResult::Closed,
              "GO-1 空域清域必须准入通过");
        Check(!registry.IsGeometryHandleAlive(GeometryHandle()),"GO-1 清域后句柄仍须解析失败");
        Check(registry.CloseHandles()==GeometryAssetRegistry::HandleSlotMap::CloseResult::AlreadyClosed,
              "GO-1 清域必须幂等");

        // 两张表是两个独立注册域：一张清域不得影响另一张。
        GeometryAssetRegistry other;
        Check(other.GetHandleStats().live_count==0,"GO-1 新表起始存活数应为 0");
        Check(other.CloseHandles()==GeometryAssetRegistry::HandleSlotMap::CloseResult::Closed,
              "GO-1 另一张表必须能独立清域");
    }

    void TestGeometryOwnerSourceContract()
    {
        AnsiString hdr,cpp;

        if(!ReadSource(OS_TEXT("inc/hgl/graph/asset/GeometryAssetRegistry.h"),hdr)
           || !ReadSource(OS_TEXT("src/SceneGraph/asset/GeometryAssetRegistry.cpp"),cpp))
        {
            Check(false,"GO-1 源码契约：必须能读到注册器头文件与实现");
            return;
        }

        Check(CountOccurrences(hdr,"GenerationalSlotMap<GeometryAssetTag,GeometryAsset> slot_map")==1,
              "GO-1 注册器必须持有唯一一张几何身份表");
        Check(CountOccurrences(cpp,"assets.Add(asset)")==1,
              "GO-1 assets 入表只允许出现在唯一入表点里");
        Check(SegmentContains(cpp,"bool GeometryAssetRegistry::RegisterAsset",
                              "void GeometryAssetRegistry::InvalidateAssetIdentity",
                              "assets.Add(asset)"),
              "GO-1 那一次入表必须落在 RegisterAsset 内");
        Check(SegmentContains(cpp,"bool GeometryAssetRegistry::RegisterAsset",
                              "void GeometryAssetRegistry::InvalidateAssetIdentity",
                              "PrepareUnnamed(slot_map,asset)"),
              "GO-1 入表点必须走两阶段登记事务");
        Check(SegmentContains(cpp,"bool GeometryAssetRegistry::RegisterAsset",
                              "void GeometryAssetRegistry::InvalidateAssetIdentity",
                              "assets.Reserve(assets.GetCount()+1)"),
              "GO-1 提交前必须先备齐容器容量");

        // 两个创建入口都必须经唯一入表点，且失败时自行销毁（不留半登记）。
        Check(CountOccurrences(cpp,"if(!RegisterAsset(asset))")==2,
              "GO-1 两个创建入口都必须经 RegisterAsset");
        Check(SegmentContains(cpp,"GeometryAsset *GeometryAssetRegistry::CreateUniqueFromSpec",
                              "GeometryAsset *GeometryAssetRegistry::GetOrCreateFromSpec",
                              "if(!RegisterAsset(asset))"),
              "GO-1 CreateUniqueFromSpec 必须经唯一入表点");
        Check(SegmentContains(cpp,"GeometryAsset *GeometryAssetRegistry::GetOrLoad(",
                              "GeometryAsset *GeometryAssetRegistry::GetOrLoadURI",
                              "if(!RegisterAsset(asset))"),
              "GO-1 GetOrLoad 必须经唯一入表点");

        // 失效顺序：先身份、后容器/销毁。
        Check(SegmentContains(cpp,"void GeometryAssetRegistry::Clear()",
                              "}//namespace hgl::graph",
                              "slot_map.InvalidateAll();"),
              "GO-1 Clear 必须让全部身份失效");
        Check(SegmentContains(cpp,"slot_map.InvalidateAll();",
                              "assets.Clear();",
                              "delete asset"),
              "GO-1 Clear 的失效必须先于 delete");
        Check(SegmentContains(cpp,"bool GeometryAssetRegistry::BeginRetire",
                              "int GeometryAssetRegistry::PumpGeometryRetirement",
                              "InvalidateAssetIdentity(asset);"),
              "GO-1 退休入口必须让身份失效（卸载/替换同一状态真源）");
        Check(SegmentContains(cpp,"InvalidateAssetIdentity(asset);",
                              "PumpGeometryRetirement();",
                              "retiring.Add(record);"),
              "GO-1 身份失效必须先于资产离开 assets");

        // 域绑定与清域：两个构造入口共用一处绑定，析构关闭域。
        Check(CountOccurrences(cpp,"void GeometryAssetRegistry::InitHandleDomain()")==1,
              "GO-1 域绑定只允许一处实现");
        Check(CountOccurrences(cpp,"InitHandleDomain();")==1,
              "GO-1 设备构造入口必须绑定注册域");
        Check(CountOccurrences(hdr,"GeometryAssetRegistry(){InitHandleDomain();}")==1,
              "GO-1 默认构造入口必须绑定注册域");
        Check(SegmentContains(cpp,"void GeometryAssetRegistry::InitHandleDomain()",
                              "GeometryAssetRegistry::GeometryAssetRegistry(VulkanDevice",
                              "ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)"),
              "GO-1 域绑定必须按 Geometry 类型分配独立域");
        Check(SegmentContains(cpp,"GeometryAssetRegistry::~GeometryAssetRegistry()",
                              "bool GeometryAssetRegistry::RegisterAsset",
                              "slot_map.CloseDomain();"),
              "GO-1 析构必须关闭注册域");
        Check(CountOccurrences(hdr,"PeekForDiagnostics")==0,
              "GO-1 注册器不得新开无租约裸指针解析入口");
    }
}//namespace

int main(int,char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestGeometryAssetOwnership"));

    TestCommitSuccess();
    TestCommitNullGeometry();
    TestLateCommitRetireOpen();
    TestLateCommitRetireClosed();
    TestDuplicateCommitRetireOpen();
    TestDuplicateCommitRetireClosed();
    TestDestructorGate();
    TestGeometryIdentityBorrow();
    TestGeometryIdentityGeneration();
    TestGeometryRegistryFailClosed();
    TestGeometryOwnerSourceContract();

    if(g_failed==0)
    {
        GLogInfo(u8"=== TestGeometryAssetOwnership: %d 项全部通过 ===",g_passed);
        GLogInfo(u8"=== 残留对象 %d（应为 0）===",CountedGeometry::live);
    }
    else
    {
        GLogError(u8"=== TestGeometryAssetOwnership: %d 项通过，%d 项失败 ===",g_passed,g_failed);
    }

    return(g_failed==0 && CountedGeometry::live==0)?0:1;
}

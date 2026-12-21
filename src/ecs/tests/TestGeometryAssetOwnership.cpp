/**
 * TestGeometryAssetOwnership —— `GeometryAsset` 提交路径的**所有权契约**。
 *
 * ── 被钉死的行为 ────────────────────────────────────────────────────────────
 *
 * 提交入口是 `bool CommitGeometry(Geometry*)`：所有权在调用返回后**完全**归句柄
 * 或已由句柄处置，调用方永不 `delete`。本测试用一个只计数、不碰 GPU 的 `Geometry`
 * 派生类把「谁删、删几次、记不记账」变成可断言的事实：
 *
 * | 场景 | 返回值 | 对象存活数 | 记账 |
 * |------|--------|-----------|------|
 * | 正常提交 | true | 句柄持有（+1） | 无 |
 * | 空指针 | false | 不变 | 走 `FailAsyncLoad` |
 * | 迟到 + 退休开 | false | 实现**就地销毁**（归零） | 准入拒绝 +1 |
 * | 迟到 + 退休关 | false | 保活（仍 +1） | 退休拒绝 +1 |
 * | 重复提交 + 退休开 | true | 后到那份被删**一次** | 无 |
 * | 重复提交 + 退休关 | true | 后到那份保活 | 退休拒绝 +1 |
 * | `~GeometryAsset` + 退休关 | —— | 保活 | 退休拒绝 +1 |
 *
 * 不需要真实 `VkDevice`：`Geometry` 的构造/析构路径对空 `GeometryData`、空池都是
 * 空操作，因此本测试可在无图形设备的 `src/ecs/tests` 环境直接跑。
 */

#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include "LifecycleTestAccess.h"
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <type_traits>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;
    using hgl::scene::Geometry;
    using hgl::scene::GeometryAsset;
    using hgl::scene::GeometryAssetRegistry;
    using hgl::scene::GeometryAssetRegistryTestAccess;

    // ── 编译期权限负例（c-passkey）──────────────────────────────────────────
    // 构造/析构只对 GeometryFactory 开放：业务层既不能 new，也不能 delete。
    // 这两条断言若失败，说明权限又被放开（它们本身就是负例，不需要运行）。
    static_assert(!std::is_constructible_v<Geometry, const AnsiString &, hgl::scene::GeometryData *>,
                  "业务层不得直接构造 Geometry（必须走 GeometryFactory::Create）");
    static_assert(!std::is_destructible_v<Geometry>,
                  "业务层不得直接 delete Geometry（必须走 GeometryFactory::Destroy）");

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

        Check(asset.CommitGeometry(geo),"正常提交应返回 true");
        Check(asset.IsReady(),"提交成功后句柄应 IsReady");
        Check(asset.GetGeometry()==static_cast<Geometry *>(geo),"句柄应持有提交的几何体");
        Check(!asset.IsAsyncRequested(),"提交成功后应清掉 async_requested");
        Check(CountedGeometry::live==1,"成功提交 ⇒ 唯一所有者是句柄，此刻没有对象被销毁");
        Check(registry.GetRefusedAdmissionCount()==admissions0,"正常路径不该记准入拒绝");
        Check(registry.GetRefusedRetirementCount()==retirements0,"正常路径不该记退休拒绝");

        // asset 析构（退休仍开放）带走 geo。
        Check(CountedGeometry::live==1,"场景结束前句柄仍持有几何体");
    }

    void TestCommitNullGeometry()
    {
        GeometryAssetRegistry registry;
        GeometryAsset asset(&registry,nullptr,nullptr);

        Check(!asset.CommitGeometry(nullptr),
              "空指针应返回 false（不转移任何所有权）");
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

        Check(!asset.CommitGeometry(geo),
              "迟到提交（退休开）应返回 false 并由句柄就地销毁");
        Check(!asset.IsReady(),"被拒的提交不得让已退休句柄复活");
        Check(!asset.IsAsyncRequested(),"被拒后应清掉 async 标记");
        Check(CountedGeometry::live==0,"退休已开 ⇒ 后到载荷由句柄恰好销毁一次");
        Check(registry.GetRefusedAdmissionCount()==admissions0+1,"迟到提交应计一次准入拒绝");
        Check(registry.GetRefusedRetirementCount()==retirements0,"准入拒绝不该串进退休桶");
    }

    void TestLateCommitRetireClosed()
    {
        GeometryAssetRegistry registry;
        registry.CloseAdmissions(false);  // 准入关、退休也关 ⇒ 谁都不能删

        GeometryAsset asset(&registry,nullptr,nullptr);
        CountedGeometry *geo = new CountedGeometry("late-closed");

        const uint32_t admissions0 = registry.GetRefusedAdmissionCount();
        const uint32_t retirements0 = registry.GetRefusedRetirementCount();

        Check(!asset.CommitGeometry(geo),
              "迟到提交（退休关）应返回 false 并保活");
        Check(!asset.IsReady(),"被拒的提交不得让句柄复活");
        Check(CountedGeometry::live==1,"对象按 O1=leak_and_report 保活");
        Check(registry.GetRefusedRetirementCount()==retirements0+1,"保活要计一次退休拒绝");
        Check(registry.GetRefusedAdmissionCount()==admissions0,"退休拒绝不该串进准入桶");

        // 模拟关闭流程后续拿到设备证据：此时才允许销毁，且只由注册表（保活表所有者）负责。
        registry.SetGPURetireOpen(true);
        Check(registry.GetRetainedGeometryCount()==1,"拒绝退休的几何必须由注册表保活，不得丢指针");
        GeometryAssetRegistryTestAccess::PumpRetained(registry);
        Check(CountedGeometry::live==0,"退休位打开后才可安全释放");
        Check(registry.GetRetainedGeometryCount()==0,"推进后保活表必须清空");
    }

    void TestDuplicateCommitRetireOpen()
    {
        GeometryAssetRegistry registry;   // 默认准入/退休都开

        GeometryAsset asset(&registry,nullptr,nullptr);
        CountedGeometry *first = new CountedGeometry("dup-first");
        CountedGeometry *second = new CountedGeometry("dup-second");

        Check(asset.CommitGeometry(first),"首次提交应成功");
        Check(CountedGeometry::live==2,"两份都还活着（second 尚未处置）");

        const uint32_t retirements0 = registry.GetRefusedRetirementCount();

        Check(asset.CommitGeometry(second),
              "重复提交仍返回 true（句柄本就 Resident，调用方撒手）");
        Check(asset.GetGeometry()==static_cast<Geometry *>(first),"重复提交应保留先到那份");
        Check(CountedGeometry::live==1,"后到那份应被删除且只删一次");
        Check(registry.GetRefusedRetirementCount()==retirements0,"退休开放时直接删除，无需记账");
    }

    void TestDuplicateCommitRetireClosed()
    {
        GeometryAssetRegistry registry;
        GeometryAsset *asset = new GeometryAsset(&registry,nullptr,nullptr);

        CountedGeometry *first = new CountedGeometry("dup-keep");
        Check(asset->CommitGeometry(first),"首次提交应成功");

        registry.SetGPURetireOpen(false);

        CountedGeometry *second = new CountedGeometry("dup-late");
        const uint32_t retirements0 = registry.GetRefusedRetirementCount();

        Check(asset->CommitGeometry(second),
              "重复提交仍应返回 true（调用方撒手）");
        Check(CountedGeometry::live==2,"退休未开放 ⇒ 后到那份保活，谁都不许删");
        Check(registry.GetRefusedRetirementCount()==retirements0+1,"保活要计一次退休拒绝");
        Check(asset->GetGeometry()==static_cast<Geometry *>(first),"先到那份仍是句柄持有的那份");

        // 析构同样不得销毁（R4-pre-a 的闸门收口）。
        delete asset;
        Check(CountedGeometry::live==2,"退休未开放时 ~GeometryAsset 不得销毁几何体");
        Check(registry.GetRefusedRetirementCount()==retirements0+2,"~GeometryAsset 再记一次退休拒绝");

        registry.SetGPURetireOpen(true);
        GeometryAssetRegistryTestAccess::PumpRetained(registry);
        Check(CountedGeometry::live==0,"退休位打开后由注册表统一清账，不掩盖真实泄漏");
        Check(registry.GetRetainedGeometryCount()==0,"保活表必须清空");
    }

    void TestDestructorGate()
    {
        GeometryAssetRegistry registry;
        GeometryAsset *asset = new GeometryAsset(&registry,nullptr,nullptr);

        CountedGeometry *geo = new CountedGeometry("dtor-gate");
        Check(asset->CommitGeometry(geo),"首次提交应成功");
        Check(CountedGeometry::live==1,"句柄持有几何体");

        registry.SetGPURetireOpen(false);
        const uint32_t retirements0 = registry.GetRefusedRetirementCount();

        delete asset;
        Check(CountedGeometry::live==1,"退休未开放 ⇒ 析构保活 + 记账，析构不是安全机制");
        Check(registry.GetRefusedRetirementCount()==retirements0+1,"~GeometryAsset 应计一次退休拒绝");

        registry.SetGPURetireOpen(true);
        GeometryAssetRegistryTestAccess::PumpRetained(registry);
        Check(CountedGeometry::live==0,"设备证据到位后由注册表统一释放");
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

    // ── rh4-pc-2：借用持有期的物理销毁防护 ──────────────────────────────────
    //
    // 缺陷：`InvalidateAssetIdentity` 用 `Release()` 且丢弃返回值，把「身份已逻辑失效」
    // 当成「载荷已物理交还」。槽表在仍有借用时返回 `DeferredUses` —— 载荷被扣留到
    // 最后一次 `ReturnBorrow`，此刻 `Clear()` 的无条件 delete 与退休末段的销毁都是
    // 借用者手上的 use-after-free。
    //
    // 契约：身份立刻失效（新借用一律失败），但对象在借用归还前绝不销毁；
    //       归还后由泵接回载荷（`TakePendingReleased`）并**恰好销毁一次**。

    /// 在真实注册表里登记一个带 CountedGeometry 的堆资产（失败自行销毁，不留半登记）。
    GeometryAsset *RegisterCountedAsset(GeometryAssetRegistry &registry,const char *name)
    {
        GeometryAsset   *asset=new GeometryAsset(&registry,nullptr,nullptr);
        CountedGeometry *geo  =new CountedGeometry(name);

        if(!asset->CommitGeometry(geo))
        {
            delete asset;
            return(nullptr);
        }

        if(!hgl::scene::GeometryAssetRegistryTestAccess::RegisterOwned(registry,asset))
        {
            delete asset;
            return(nullptr);
        }

        return(asset);
    }

    /// 末段销毁的借用守卫：记录级判据，不依赖注册表。
    void TestBorrowHeldBlocksFinish()
    {
        using namespace hgl::scene;

        CountedGeometry *geo  =new CountedGeometry("borrow-finish");
        GeometryAsset   *asset=new GeometryAsset(nullptr,nullptr,nullptr);

        const int live0=CountedGeometry::live;

        GeometryRetireRecord record(asset,geo,nullptr,0,GeometryRetirePayload{});
        record.SetBit(RB_POOL_RELEASED_ALL);        //池资源已清 ⇒ 只剩销毁对象
        record.identity_deferred=true;

        Check(GeometryRetireProbeGate(record,0)==GeometryRetireGate::BorrowHeld,
              "PC-2 借用仍在手 ⇒ 闸门必须是 BorrowHeld（先于「无池资源就放行」的早退）");
        Check(!GeometryRetireFinish(record),"PC-2 借用持有期不得销毁对象");
        Check(!record.HasBit(RB_GEOMETRY_DELETED | RB_ASSET_DETACHED),"PC-2 被拦下不得置销毁位");
        Check(CountedGeometry::live==live0,"PC-2 被拦下时对象必须原样存活");
        Check(!hgl::scene::GeometryRetireIsPermanentlyPinned(record),
              "PC-2 BorrowHeld 是可恢复阻塞，不得冒充永久挂住");

        record.identity_deferred=false;             //等价于泵接回载荷后清位

        Check(GeometryRetireProbeGate(record,0)==GeometryRetireGate::Ready,
              "PC-2 借用归还后闸门必须放行");
        Check(GeometryRetireFinish(record),"PC-2 归还后允许销毁");
        Check(CountedGeometry::live==live0-1,"PC-2 恰好销毁一次");
        Check(GeometryRetireFinish(record),"PC-2 末步幂等");
        Check(CountedGeometry::live==live0-1,"PC-2 幂等重入不得二次销毁");
    }

    /// 真实注册表：借用中受理退休 ⇒ 停步等归还，归还后泵一次恰好销毁。
    void TestBorrowedRetireDefersDestruction()
    {
        using hgl::scene::GeometryRetireGate;

        GeometryAssetRegistry registry;
        registry.OpenGeometryUnloadGate();          //解除 R4-e pin 模式，否则单资产卸载被拒

        GeometryAsset *asset=RegisterCountedAsset(registry,"borrow-retire");

        if(!Check(asset!=nullptr,"PC-2 前置：资产必须成功入表"))
            return;

        const GeometryHandle handle=registry.HandleOf(asset);
        Check(handle.IsValid(),"PC-2 入表后必须拿到身份");

        const int live0=CountedGeometry::live;

        {
            GeometryBorrow borrow=registry.BorrowGeometry(handle);
            Check(borrow.Get()==asset,"PC-2 借用必须拿到载荷");

            Check(registry.BeginRetire(asset,"test-borrow-held"),
                  "PC-2 借用中受理退休仍应成功（逻辑失效与物理销毁是两件事）");
            Check(!registry.IsGeometryHandleAlive(handle),"PC-2 受理后身份必须立刻失效");
            Check(registry.BorrowGeometry(handle).Get()==nullptr,"PC-2 失效后新的借用必须失败");
            Check(registry.GetRetiringCount()==1,"PC-2 记录必须留在退休表里等归还");
            Check(CountedGeometry::live==live0,"PC-2 借用持有期绝不销毁 Geometry");
            Check(borrow.Get()==asset,"PC-2 已借出的载荷在归还前仍然安全");

            Check(registry.GetRetiringRecords()[0].LastGate()==GeometryRetireGate::BorrowHeld,
                  "PC-2 停步原因必须是 BorrowHeld");
            Check(registry.GetRetireBlockBorrow()>=1,"PC-2 借用停步必须单独记账");
            Check(registry.GetRetireBlockPool()==0,"PC-2 借用停步不得冒充永久挂住");

            registry.PumpGeometryRetirement();
            registry.PumpGeometryRetirement();

            Check(CountedGeometry::live==live0,"PC-2 重复泵仍不得销毁");
            Check(registry.GetRetiringCount()==1,"PC-2 借用未归还 ⇒ 记录不得出表");
        }

        Check(CountedGeometry::live==live0,"PC-2 归还本身不销毁对象（销毁只发生在泵里）");
        Check(registry.PumpGeometryRetirement()==1,"PC-2 接回载荷后本轮应出表一条");
        Check(CountedGeometry::live==live0-1,"PC-2 归还后恰好销毁一次");
        Check(registry.GetRetiringCount()==0,"PC-2 走完的记录必须出表");
        Check(registry.PumpGeometryRetirement()==0,"PC-2 再泵不得二次销毁");
        Check(CountedGeometry::live==live0-1,"PC-2 二次泵不得改变存活数");
    }

    /// 真实注册表：借用中 Clear ⇒ 只销毁无借用的那条，被扣留的转入退休表等归还。
    void TestBorrowedClearDefersDestruction()
    {
        GeometryAssetRegistry registry;

        GeometryAsset *borrowed=RegisterCountedAsset(registry,"clear-borrowed");
        GeometryAsset *free    =RegisterCountedAsset(registry,"clear-free");

        if(!Check(borrowed!=nullptr && free!=nullptr,"PC-2 前置：两条资产都必须成功入表"))
            return;

        const GeometryHandle handle=registry.HandleOf(borrowed);
        const int live0=CountedGeometry::live;

        {
            GeometryBorrow borrow=registry.BorrowGeometry(handle);
            Check(borrow.Get()==borrowed,"PC-2 借用必须拿到载荷");

            GeometryAssetRegistryTestAccess::Clear(registry);

            Check(CountedGeometry::live==live0-1,"PC-2 无借用的那条必须当场销毁");
            Check(borrow.Get()==borrowed,"PC-2 被借用扣留的载荷在 Clear 后仍安全");
            Check(registry.GetRetiringCount()==1,"PC-2 被扣留的资产必须转入退休表而不是被 delete");
            Check(registry.GetAssets().GetCount()==0,"PC-2 Clear 后 assets 必须清空");
            Check(!registry.IsGeometryHandleAlive(handle),"PC-2 Clear 必须让身份失效");
            Check(registry.GetRetireBlockBorrow()>=1,"PC-2 Clear 里的借用停步必须记账");
        }

        Check(registry.PumpGeometryRetirement()==1,"PC-2 归还后泵一次应出表一条");
        Check(CountedGeometry::live==live0-2,"PC-2 两条资产最终各销毁一次");
        Check(registry.GetRetiringCount()==0,"PC-2 退休表必须排空");
    }

    /// 真实注册表：载荷未交还前槽位不得复用；交还后复用必须换代，旧句柄确定解析失败。
    void TestBorrowedSlotGenerationGuard()
    {
        GeometryAssetRegistry registry;
        registry.OpenGeometryUnloadGate();

        GeometryAsset *first=RegisterCountedAsset(registry,"gen-first");

        if(!Check(first!=nullptr,"PC-2 前置：首条资产必须成功入表"))
            return;

        const GeometryHandle old_handle=registry.HandleOf(first);
        Check(old_handle.IsValid(),"PC-2 前置：首条身份必须有效");

        GeometryAsset *second=nullptr;
        GeometryAsset *third =nullptr;

        {
            GeometryBorrow borrow=registry.BorrowGeometry(old_handle);

            Check(registry.BeginRetire(first,"test-gen-held"),"PC-2 借用中受理退休应成功");

            second=RegisterCountedAsset(registry,"gen-second");

            if(!Check(second!=nullptr,"PC-2 借用未归还时仍应能登记新资产"))
                return;

            const GeometryHandle fresh=registry.HandleOf(second);

            Check(fresh.IsValid(),"PC-2 新资产必须拿到身份");
            Check(fresh.Index()!=old_handle.Index(),
                  "PC-2 载荷未交还前槽位不得复用（否则旧句柄会命中新对象）");
            Check(registry.BorrowGeometry(old_handle).Get()==nullptr,"PC-2 旧身份必须确定解析失败");
        }

        Check(registry.PumpGeometryRetirement()==1,"PC-2 归还后泵一次应出表一条");

        third=RegisterCountedAsset(registry,"gen-third");

        if(!Check(third!=nullptr,"PC-2 交还后应能登记第三条资产"))
            return;

        const GeometryHandle reused=registry.HandleOf(third);

        Check(reused.Index()==old_handle.Index(),"PC-2 交还后槽位应被复用");
        Check(reused.Generation()!=old_handle.Generation(),"PC-2 槽位复用必须换代");
        Check(registry.BorrowGeometry(old_handle).Get()==nullptr,"PC-2 旧代际句柄不得命中重建对象");
        Check(registry.BorrowGeometry(reused).Get()==third,"PC-2 新身份必须解析到重建对象");

        GeometryAssetRegistryTestAccess::Clear(registry);
    }

    /// 接线契约：三态结论必须被消费，接回必须排在泵的早退之前。
    void TestBorrowDeferralSourceContract()
    {
        AnsiString reg_cpp,retire_cpp,retire_hdr;

        if(!ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryAssetRegistry.cpp"),reg_cpp)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryRetirement.cpp"),retire_cpp)
           || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/GeometryRetirement.h"),retire_hdr))
        {
            Check(false,"PC-2 源码契约：必须能读到注册器与退休实现");
            return;
        }

        Check(CountOccurrences(reg_cpp,"slot_map.Release(")==0,
              "PC-2 不得再用丢弃三态结论的 Release() 包装");
        Check(SegmentContains(reg_cpp,"hgl::SlotReleaseResult GeometryAssetRegistry::InvalidateAssetIdentity",
                              "void GeometryAssetRegistry::RetainDeferredAsset",
                              "slot_map.ReleaseSlot(handle,handed_back)"),
              "PC-2 身份失效必须走 ReleaseSlot 并把三态结论交回调用方");
        Check(SegmentContains(reg_cpp,"bool GeometryAssetRegistry::BeginRetire",
                              "int GeometryAssetRegistry::PumpGeometryRetirement",
                              "hgl::SlotReleaseResult::Failed == identity"),
              "PC-2 Failed ⇒ 整体拒绝退休，绝不留半移交状态");
        Check(SegmentContains(reg_cpp,"bool GeometryAssetRegistry::BeginRetire",
                              "int GeometryAssetRegistry::PumpGeometryRetirement",
                              "record.identity_deferred = (hgl::SlotReleaseResult::DeferredUses == identity)"),
              "PC-2 DeferredUses 必须落到记录的 identity_deferred 上");
        Check(SegmentContains(reg_cpp,"int GeometryAssetRegistry::PumpGeometryRetirement",
                              "if(0 == retiring.GetCount())",
                              "ReclaimDeferredIdentities();"),
              "PC-2 接回载荷必须排在「退休表为空就早退」之前");
        Check(SegmentContains(reg_cpp,"void GeometryAssetRegistry::ReclaimDeferredIdentities()",
                              "GeometryAsset *GeometryAssetRegistry::FindByResourceId",
                              "slot_map.TakePendingReleased(handed_back);"),
              "PC-2 接回必须用 TakePendingReleased（不是 GPU 退休环的 PendingReleaseTaskCount）");
        Check(SegmentContains(reg_cpp,"void GeometryAssetRegistry::ReclaimDeferredIdentities()",
                              "GeometryAsset *GeometryAssetRegistry::FindByResourceId",
                              "record.identity_deferred=false;"),
              "PC-2 接回后必须清位，否则记录永远停在 BorrowHeld");
        Check(CountOccurrences(reg_cpp,"++retire_block_borrow;")==1,
              "PC-2 借用停步必须单独分桶记账");

        Check(SegmentContains(retire_cpp,"GeometryRetireGate GeometryRetireProbeGate",
                              "if (!record.HoldsPoolResources())",
                              "if (record.identity_deferred)"),
              "PC-2 BorrowHeld 判据必须先于「无池资源就放行」的早退");
        Check(SegmentContains(retire_cpp,"bool GeometryRetireFinish",
                              "bool GeometryRetireAdvance",
                              "if (record.identity_deferred)"),
              "PC-2 末段销毁必须再挡一次借用持有期");
        Check(CountOccurrences(retire_cpp,"return \"borrow_held\";")==1,
              "PC-2 新闸门必须有可诊断短名");
        Check(CountOccurrences(retire_hdr,"BorrowHeld       = 4,")==1,
              "PC-2 闸门枚举只允许新增一个 BorrowHeld");
        Check(CountOccurrences(retire_hdr,"bool                       identity_deferred = false;")==1,
              "PC-2 记录必须带默认 false 的 identity_deferred（ValueArray 按值填充路径需要）");
    }

    void TestGeometryOwnerSourceContract()
    {
        AnsiString hdr,cpp;

        if(!ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/GeometryAssetRegistry.h"),hdr)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryAssetRegistry.cpp"),cpp))
        {
            Check(false,"GO-1 源码契约：必须能读到注册器头文件与实现");
            return;
        }

        Check(CountOccurrences(hdr,"GenerationalSlotMap<GeometryAssetTag,GeometryAsset> slot_map")==1,
              "GO-1 注册器必须持有唯一一张几何身份表");
        Check(CountOccurrences(cpp,"assets.Add(asset)")==1,
              "GO-1 assets 入表只允许出现在唯一入表点里");
        Check(SegmentContains(cpp,"bool GeometryAssetRegistry::RegisterAsset",
                              "hgl::SlotReleaseResult GeometryAssetRegistry::InvalidateAssetIdentity",
                              "assets.Add(asset)"),
              "GO-1 那一次入表必须落在 RegisterAsset 内");
        Check(SegmentContains(cpp,"bool GeometryAssetRegistry::RegisterAsset",
                              "hgl::SlotReleaseResult GeometryAssetRegistry::InvalidateAssetIdentity",
                              "PrepareUnnamed(slot_map,asset)"),
              "GO-1 入表点必须走两阶段登记事务");
        Check(SegmentContains(cpp,"bool GeometryAssetRegistry::RegisterAsset",
                              "hgl::SlotReleaseResult GeometryAssetRegistry::InvalidateAssetIdentity",
                              "assets.Reserve(assets.GetCount()+1)"),
              "GO-1 提交前必须先备齐容器容量");

        // 三个创建入口都必须经唯一入表点，且失败时自行销毁（不留半登记）。
        Check(CountOccurrences(cpp,"if(!RegisterAsset(asset))")==4,
              "GO-1 四个创建入口（含两个运行期接管）都必须经 RegisterAsset");
        Check(SegmentContains(cpp,"Geometry *GeometryAssetRegistry::AdoptLoadedGeometry",
                              "hgl::SlotReleaseResult GeometryAssetRegistry::InvalidateAssetIdentity",
                              "if(!RegisterAsset(asset))"),
              "GO-1 AdoptLoadedGeometry 必须经唯一入表点");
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
                              "}//namespace hgl::scene",
                              "slot_map.InvalidateAll();"),
              "GO-1 Clear 必须让全部身份失效");
        Check(SegmentContains(cpp,"void GeometryAssetRegistry::Clear()",
                              "assets.Clear();",
                              "InvalidateAssetIdentity(asset);"),
              "GO-1 Clear 必须逐条失效身份：InvalidateAll 只给聚合结论，分不出哪条载荷被借用扣留");
        Check(SegmentContains(cpp,"void GeometryAssetRegistry::Clear()",
                              "assets.Clear();",
                              "delete asset"),
              "GO-1 Clear 的失效必须先于 delete");
        Check(SegmentContains(cpp,"void GeometryAssetRegistry::Clear()",
                              "}//namespace hgl::scene",
                              "RetainDeferredAsset(asset);"),
              "GO-1 载荷未交还的资产必须转入退休记录，绝不在借用持有期 delete");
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
                              "GeometryAssetRegistry::GeometryAssetRegistry(::hgl::render::vulkan::Device",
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
    TestBorrowHeldBlocksFinish();
    TestBorrowedRetireDefersDestruction();
    TestBorrowedClearDefersDestruction();
    TestBorrowedSlotGenerationGuard();
    TestBorrowDeferralSourceContract();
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

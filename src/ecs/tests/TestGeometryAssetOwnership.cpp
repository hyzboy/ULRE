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

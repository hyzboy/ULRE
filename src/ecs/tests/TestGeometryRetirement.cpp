/**
 * TestGeometryRetirement —— `Geometry` 生命周期状态机的**单向性**（批次 R4-a）。
 *
 * ── 被钉死的行为 ────────────────────────────────────────────────────────────
 *
 * 退休流程要按步骤归还一个几何体在 GlobalSSBO 里的资源（1 个 geometry_id +
 * Meshlet 4 段 + Cluster 6 段 + 一号双表 2 行）。「还完了没有」原先只能靠调用顺序
 * 的默契，一旦某步失败就没有可查询的事实：既不能重试（不知道还剩什么），也不能
 * 销毁对象（不知道 GPU 是否还在读）。R4 用一个显式状态机把这件事变成可断言的：
 *
 * ```text
 *   Unpublished ──RegisterMeshDrawParams 成功──▶ Active ──BeginRetire──▶ Closing
 *        ▲                                          │                      │
 *        └──────注册失败（含本次新增的回滚）────────┘        全部归还完毕 ──▶ Retired
 * ```
 *
 * 关键不变式（本测试逐条钉死）：
 *
 * | # | 不变式 | 破坏后果 |
 * |---|--------|---------|
 * | 1 | 新对象恒为 `Unpublished`，且 `owner_generation == 0` | 未注册的几何被当成可退休 |
 * | 2 | `Unpublished` 不能直接进 `Closing`/`Retired` | 从没拿过行号的对象被记成「已归还」，账目假绿 |
 * | 3 | `Active` 才可 `BeginRetire` | 半注册状态（ID 有了、基址行没写）进入退休流程 |
 * | 4 | `Closing`/`Retired` 期间拒绝重新 `Active` | 已受理退休的对象重新变成 GPU 可见引用 |
 * | 5 | `Closing → Retired`，且 `Retired` 幂等 | 泵的重试无法安全重入 |
 * | 6 | 状态转换不触碰池（空池对象可全程走通） | 状态机依赖它本要证明的前提 |
 *
 * 不需要真实 `VkDevice`：`Geometry` 的构造/析构对空 `GeometryData`、空池都是空操作
 * （`~Geometry()` 的整段归还由 `mesh_draw_params_pool` 非空守卫），
 * 因此本测试可在无图形设备的 `src/ecs/tests` 环境直接跑。
 */

#include <hgl/graph/geo/VKGeometry.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

namespace
{
    using namespace hgl;
    using hgl::graph::Geometry;
    using hgl::graph::GeometryState;
    using hgl::graph::GeometryStateName;

    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if(!ok)
        {
            ++g_failed;
            GLogError(u8"TestGeometryRetirement 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return(ok);
    }

    /// 空 GeometryData、空池：只用来驱动状态机，不产生任何 GPU 副作用。
    class BareGeometry : public Geometry
    {
    public:

        explicit BareGeometry(const char *name)
            :Geometry(AnsiString(name),nullptr)
        {}
    };

    // 1 + 6：初值，以及「没有池也能走完全程」。
    void TestInitialStateAndPoolIndependence()
    {
        BareGeometry geo("state-machine");

        Check(GeometryState::Unpublished == geo.GetGeometryState(),"新对象处于 Unpublished");
        Check(0 == geo.GetOwnerGeneration(),"未注册时注册表代为 0（0 = 从未注册）");
        Check(!geo.CanBeginRetire(),"未注册不可受理退休");
        Check(!geo.IsRetiring(),"未注册不属于退休流程");

        // 全程不调用任何池接口 ⇒ 空池对象必须能安全走完状态转换。
        Check(geo.MarkGeometryActive(),"空池对象可进入 Active");
        Check(geo.BeginGeometryClosing(),"空池对象可进入 Closing");
        Check(geo.MarkGeometryRetired(),"空池对象可进入 Retired");
    }

    // 2：`Unpublished → Retired` 不是合法路径（没拿过东西就宣告归还完毕）。
    void TestUnpublishedCannotSkipToRetirement()
    {
        BareGeometry geo("skip");

        Check(!geo.BeginGeometryClosing(),"Unpublished → Closing 被拒");
        Check(GeometryState::Unpublished == geo.GetGeometryState(),"被拒后状态不变");

        Check(!geo.MarkGeometryRetired(),"Unpublished → Retired 被拒");
        Check(GeometryState::Unpublished == geo.GetGeometryState(),"被拒后仍为 Unpublished");
        Check(!geo.IsRetiring(),"被拒不构成退休受理，不得留下退休痕迹");
    }

    // 3：Active 是唯一的受理入口，且成功路径要求显式 Mark。
    void TestActiveIsTheOnlyRetirementEntry()
    {
        BareGeometry geo("publish");

        Check(!geo.CanBeginRetire(),"发布前不可受理");
        Check(geo.MarkGeometryActive(),"发布点：进入 Active");
        Check(geo.CanBeginRetire(),"Active 才可受理退休");
        Check(!geo.IsRetiring(),"Active 尚未进入退休");
    }

    // 4：退休不可逆。受理后的对象不能被重新发布。
    void TestRetirementIsOneWay()
    {
        BareGeometry geo("one-way");

        Check(geo.MarkGeometryActive(),"先发布");
        Check(geo.BeginGeometryClosing(),"再受理退休");
        Check(geo.IsRetiring(),"Closing 属于退休流程");
        Check(!geo.CanBeginRetire(),"Closing 不再接受第二次受理");

        Check(!geo.MarkGeometryActive(),"Closing 期间拒绝重新发布");
        Check(GeometryState::Closing == geo.GetGeometryState(),"拒绝后仍是 Closing，未被悄悄改回 Active");
    }

    // 5：Retired 幂等（泵可安全重试），且 Retired 不能再回到 Closing。
    void TestRetiredIsIdempotent()
    {
        BareGeometry geo("idempotent");

        Check(geo.MarkGeometryActive(),"先发布");
        Check(geo.BeginGeometryClosing(),"受理");
        Check(geo.MarkGeometryRetired(),"归还完毕");
        Check(GeometryState::Retired == geo.GetGeometryState(),"状态为 Retired");
        Check(geo.IsRetiring(),"Retired 仍属退休流程");

        Check(geo.MarkGeometryRetired(),"重复 MarkGeometryRetired 幂等返回 true");
        Check(!geo.BeginGeometryClosing(),"Retired → Closing 被拒");
        Check(!geo.MarkGeometryActive(),"Retired → Active 被拒");
        Check(GeometryState::Retired == geo.GetGeometryState(),"幂等/拒绝都不改状态");
    }

    // Active 重注册（刷新内容）不算转换：返回 true 且状态保持 Active。
    void TestReActiveIsIdempotent()
    {
        BareGeometry geo("re-publish");

        Check(geo.MarkGeometryActive(),"首次发布");
        Check(geo.MarkGeometryActive(),"重注册刷新内容不被拒绝");
        Check(GeometryState::Active == geo.GetGeometryState(),"重注册后仍是 Active");
        Check(geo.CanBeginRetire(),"重注册后依然可受理退休（只受理一次）");
    }

    // 状态名可用作诊断输出（退休被拒/泄漏报告要打印状态），且不得为空。
    void TestStateNames()
    {
        const GeometryState all[] =
        {
            GeometryState::Unpublished,
            GeometryState::Active,
            GeometryState::Closing,
            GeometryState::Retired,
        };

        for(const GeometryState &state : all)
        {
            const char *name = GeometryStateName(state);
            Check(nullptr != name && '\0' != name[0],"状态名非空可用于日志");
        }

        // 越界值不得崩溃，且要有可辨识的输出（状态位被内存破坏时也要能打印）。
        Check(nullptr != GeometryStateName(static_cast<GeometryState>(255)),"越界状态名安全返回");
        Check(GeometryStateName(GeometryState::Active)
              != GeometryStateName(GeometryState::Closing),"不同状态名不同");
    }

    // 未注册的几何体：注册入口对空参数必须失败，且不得把状态推进到 Active。
    void TestNullRegistrationLeavesStateUnpublished()
    {
        BareGeometry geo("null-register");

        Check(!geo.RegisterMeshDrawParams(nullptr,nullptr),"空池/空设备注册失败");
        Check(GeometryState::Unpublished == geo.GetGeometryState(),"失败后仍是 Unpublished");
        Check(0 == geo.GetOwnerGeneration(),"失败路径不得留下注册表代");
    }
}//namespace

int main(int,char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestGeometryRetirement"));

    TestInitialStateAndPoolIndependence();
    TestUnpublishedCannotSkipToRetirement();
    TestActiveIsTheOnlyRetirementEntry();
    TestRetirementIsOneWay();
    TestRetiredIsIdempotent();
    TestReActiveIsIdempotent();
    TestStateNames();
    TestNullRegistrationLeavesStateUnpublished();

    if(g_failed==0)
    {
        GLogInfo(u8"=== TestGeometryRetirement: %d 项全部通过 ===",g_passed);
    }
    else
    {
        GLogError(u8"=== TestGeometryRetirement: %d 项通过，%d 项失败 ===",g_passed,g_failed);
    }

    return(g_failed==0)?0:1;
}

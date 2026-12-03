/**
 * TestGeometryRetirement —— `Geometry` 生命周期状态机的**单向性**（批次 R4-a）
 *                              + 退休记录的分步归还与所有权移交（批次 R4-b）。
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

#include <hgl/graph/asset/GeometryAsset.h>
#include <hgl/graph/asset/GeometryAssetRegistry.h>
#include <hgl/graph/asset/GeometryRetirement.h>
#include <hgl/graph/geo/VKGeometry.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

namespace
{
    using namespace hgl;
    using hgl::graph::Geometry;
    using hgl::graph::GeometryState;
    using hgl::graph::GeometryStateName;
    using hgl::graph::GeometryAsset;
    using hgl::graph::GeometryAssetRegistry;
    using hgl::graph::GeometryCommit;
    using hgl::graph::GeometryRetirePayload;
    using hgl::graph::GeometryRetireRecord;
    using hgl::graph::GeometryRetireStage;
    using hgl::graph::GeometryRetireBit;
    using hgl::graph::kGeometryRetireInvalidRow;
    using hgl::graph::GeometryRetireClearBaseRow;
    using hgl::graph::GeometryRetireReleaseRanges;
    using hgl::graph::GeometryRetireReleaseID;
    using hgl::graph::GeometryRetireFinish;
    using hgl::graph::GeometryRetireAdvance;
    using hgl::graph::GeometryRetireIsComplete;

    // 进度位（`GeometryRetireBit` 的枚举项，用 using 引入以便按名字断言）
    using hgl::graph::RB_NONE;
    using hgl::graph::RB_BASE_ROW_CLEARED;
    using hgl::graph::RB_CLUSTER_META;
    using hgl::graph::RB_CLUSTER_ALL;
    using hgl::graph::RB_CLUSTER_GROUP;
    using hgl::graph::RB_CLUSTER_MEMBER;
    using hgl::graph::RB_CLUSTER_LEAF;
    using hgl::graph::RB_MESHLET_ALL;
    using hgl::graph::RB_GEOMETRY_ID;
    using hgl::graph::RB_GEOMETRY_DELETED;
    using hgl::graph::RB_ASSET_DETACHED;
    using hgl::graph::RB_POOL_RELEASED_ALL;
    using hgl::graph::RB_ALL;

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

    /* ── R4-b：载荷移交 + 退休记录 + 分步归还 ────────────────────────────────────
     *
     * 无图形设备 ⇒ 拿不到真的 `GlobalSSBOBufferRegistry`（其构造需要 GraphicsContext，
     * 行池分配需要 VkBuffer；同 `TestGlobalSSBORowRange` 的分层说明）。因此这里分两层：
     *
     * · 可执行层：`DetachRetirePayload` 的快照/交空与一次性、退休记录在**无池**输入下的
     *   分步语义（哪些位该置、哪些步必须停、对象何时才允许销毁）、注册器受理后的所有权
     *   与幂等、`closing` 句柄对迟到提交的所有权结论；
     * · 顺序契约：①失败 ⇒ ②③④⑤⑥ 全部不推进；②③未走完 ⇒ ④⑤⑥ 不推进。
     *
     * 计数析构类用来证明「谁拥有对象」：记录受理后就是对象的唯一所有者，
     * 句柄与测试代码都不得再 delete（否则双重释放）。
     */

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

    class CountedAsset : public GeometryAsset
    {
    public:

        static int live;

        explicit CountedAsset(GeometryAssetRegistry *reg)
            :GeometryAsset(reg,nullptr,nullptr)
        {
            ++live;
        }

        ~CountedAsset() override { --live; }
    };

    int CountedAsset::live = 0;

    // 7：Active 的移交 = 快照 + 交空 + 转 Closing，且**只能做一次**。
    void TestDetachPayloadSnapshotIsOneShot()
    {
        BareGeometry geo("detach-active");

        geo.SetGeometryID(123u);
        Check(geo.MarkGeometryActive(),"先发布才有东西可移交");

        GeometryRetirePayload payload;

        payload.geometry_id = 999u;                   //预置脏值，验证函数先清零

        Check(geo.DetachRetirePayload(payload),"Active 移交返回「曾发布」");
        Check(123u == payload.geometry_id,"载荷带上原行号");
        Check(0u == geo.GetGeometryID(),"对象字段交空（防重复归还）");
        Check(nullptr == geo.GetMeshDrawParamsRegistry(),"池指针一并交空");
        Check(GeometryState::Closing == geo.GetGeometryState(),"移交即进入 Closing");
        Check(kGeometryRetireInvalidRow == payload.cluster_meta_offset,"空段统一成无效行哨兵");
        Check(kGeometryRetireInvalidRow == payload.meshlet_bounds_offset,"Meshlet 空段同样置哨兵");
        Check(0u == payload.cluster_count && 0u == payload.meshlet_count,"空段计数为 0");
        Check(payload.HasPoolResources(),"还持有行号 ⇒ 仍算持有池资源");

        // 一次性：第二次调用不得再快照（旧记录还在负责归还，重复快照=同段两次归还）。
        GeometryRetirePayload again;

        Check(!geo.DetachRetirePayload(again),"已移交不得重复快照");
        Check(0u == again.geometry_id,"重复调用的载荷是空的");
        Check(!again.HasPoolResources(),"重复调用的载荷不持有任何东西");
    }

    // 8：`Unpublished`（注册中途回滚，可能仍留有 range）也要快照交空，但不算「曾发布」。
    void TestDetachPayloadFromUnpublished()
    {
        BareGeometry geo("detach-unpublished");

        geo.SetGeometryID(77u);

        GeometryRetirePayload payload;

        Check(!geo.DetachRetirePayload(payload),"未发布 ⇒ 返回 false");
        Check(77u == payload.geometry_id,"仍然快照（否则回滚留下的段无人归还）");
        Check(0u == geo.GetGeometryID(),"仍然交空");
        Check(GeometryState::Unpublished == geo.GetGeometryState(),"未发布不该被伪报成 Closing");

        GeometryRetireRecord record(nullptr,nullptr,nullptr,0u,payload);

        // 没有池：① 必须失败并停步，绝不因为「对象不在表里」就跳过归还。
        Check(!GeometryRetireClearBaseRow(record),"无池且持有行号 ⇒ 基行步骤失败");
        Check(!record.HasBit(RB_BASE_ROW_CLEARED),"失败不置位");
        Check(GeometryRetireStage::Pending == record.StageOf(),"进度仍可查询");
    }

    // 9：记录的每一步独立置位、可重试，且严格保序（①→②③→④→⑤⑥）。
    void TestRecordStepsAreIdempotentAndOrdered()
    {
        // 9-a 空载荷：什么都不持有 ⇒ 一次推进到底。
        GeometryRetireRecord empty(nullptr,nullptr,nullptr,0u,GeometryRetirePayload{});

        Check(RB_NONE == empty.released_bits,"新建记录进度位为空");
        Check(GeometryRetireStage::Pending == empty.StageOf(),"什么都没做过 ⇒ Pending");
        Check(GeometryRetireAdvance(empty),"空载荷可推进");
        Check(GeometryRetireIsComplete(empty),"空载荷一次推进即完成");
        Check(GeometryRetireStage::Complete == empty.StageOf(),"阶段可查询");
        Check(GeometryRetireAdvance(empty),"完成后重复推进幂等");

        // 9-b 只有行号：① 需要池，池为空 ⇒ 整条记录停在 ①，后续一步都不许做。
        GeometryRetirePayload id_only;

        id_only.geometry_id = 9u;

        GeometryRetireRecord pinned(nullptr,nullptr,nullptr,0u,id_only);

        Check(!pinned.HasBit(RB_POOL_RELEASED_ALL),"持有行号 ⇒ 池资源未清");
        Check(!GeometryRetireAdvance(pinned),"①失败 ⇒ 本轮无推进");
        Check(RB_NONE == pinned.released_bits,"①失败不得留下任何进度位");
        Check(!GeometryRetireReleaseRanges(pinned),"①未成功 ⇒ 一段都不许还");
        Check(!GeometryRetireReleaseID(pinned),"①未成功 ⇒ 行号绝不能先还");
        Check(!GeometryRetireFinish(pinned),"池资源未清 ⇒ 对象不许销毁");
        Check(!GeometryRetireAdvance(pinned),"重试同样停步（可安全重入）");

        // 9-c 只有 Cluster 段（行号 0）：① 空转成功，② 因无池失败 ⇒ 停在 BaseCleared。
        GeometryRetirePayload ranges;

        ranges.cluster_meta_offset = 16u;
        ranges.cluster_meta_count  = 3u;
        ranges.cluster_count       = 3u;

        GeometryRetireRecord partial(nullptr,nullptr,nullptr,0u,ranges);

        Check(GeometryRetireAdvance(partial),"①空转即成功 ⇒ 本轮有推进");
        Check(partial.HasBit(RB_BASE_ROW_CLEARED),"基行步骤已置位");
        Check(partial.HasBit(RB_CLUSTER_GROUP | RB_CLUSTER_MEMBER | RB_CLUSTER_LEAF),"本就没有的段自动记完成");
        Check(!partial.HasBit(RB_CLUSTER_META),"真正持有的段归还失败 ⇒ 不置位");
        Check(!partial.HasBit(RB_GEOMETRY_ID),"段没还完 ⇒ 行号步骤不推进");
        Check(!partial.HasBit(RB_GEOMETRY_DELETED | RB_ASSET_DETACHED),"对象不许销毁");
        Check(GeometryRetireStage::BaseCleared == partial.StageOf(),"阶段停在 ① 之后");
        Check(!GeometryRetireReleaseRanges(partial),"未还成的段重试仍失败（不假装成功）");
        Check(partial.HasBit(RB_CLUSTER_GROUP | RB_CLUSTER_MEMBER | RB_CLUSTER_LEAF),"已置位的段重入后保持置位（幂等）");
        Check(!partial.HasBit(RB_CLUSTER_META),"失败段仍不置位");
        Check(!partial.HasBit(RB_CLUSTER_META),"重试不会把失败的段假报成完成");

        // 9-d 手工预置全部池位：只剩销毁对象（泵的最后一步）。
        CountedGeometry * geo = new CountedGeometry("finish-only");
        CountedAsset   * asset = new CountedAsset(nullptr);

        GeometryRetireRecord drain(asset,geo,nullptr,0u,GeometryRetirePayload{});

        drain.SetBit(RB_POOL_RELEASED_ALL);           //①②③④ 视为已完成，只测末两步

        const int geo_live   = CountedGeometry::live;
        const int asset_live = CountedAsset::live;

        Check(GeometryRetireFinish(drain),"池资源已清 ⇒ 允许销毁对象");
        Check(drain.HasBit(RB_GEOMETRY_DELETED | RB_ASSET_DETACHED),"末两步置位");
        Check(geo_live - 1 == CountedGeometry::live,"记录销毁了 Geometry");
        Check(asset_live - 1 == CountedAsset::live,"记录销毁了句柄");
        Check(nullptr == drain.geometry && nullptr == drain.asset,"指针置空，重复调用不会二次 delete");
        Check(GeometryRetireFinish(drain),"末步幂等");
    }

    // 10：闸门关闭时受理失败，句柄原样保留（O1 = leak_and_report，不做任何移交）。
    void TestBeginRetireRefusedKeepsOwnership()
    {
        GeometryAssetRegistry registry;

        registry.SetGPURetireOpen(false);

        const uint32_t retirements0 = registry.GetRefusedRetirementCount();
        const int      geo_live     = CountedGeometry::live;
        const int      asset_live   = CountedAsset::live;

        CountedAsset *asset = new CountedAsset(&registry);
        Geometry     *geo   = new CountedGeometry("refused");

        Check(GeometryCommit::Committed == asset->CommitAsyncGeometry(geo),"先提交负载");
        Check(!registry.BeginRetire(asset,"test-refused"),"闸门关闭 ⇒ 受理失败");
        Check(retirements0 + 1 == registry.GetRefusedRetirementCount(),"受理失败计一次退休拒绝");
        Check(!asset->IsClosing(),"被拒不进入退休流程");
        Check(geo == asset->GetGeometry(),"负载原样保留在句柄上");
        Check(asset->IsReady(),"仍按就绪可见");
        Check(0 == registry.GetRetiringCount(),"没有留下半成品记录");
        Check(geo_live + 1 == CountedGeometry::live && asset_live + 1 == CountedAsset::live,"被拒不销毁任何东西");

        // 开闸后再受理：记录接管两个对象，测试代码不得再 delete。
        registry.SetGPURetireOpen(true);

        Check(registry.BeginRetire(asset,"test-refused-then-open"),"开闸后受理成功");
        Check(geo_live == CountedGeometry::live,"几何体已由记录销毁（计数回到基线）");
        Check(asset_live == CountedAsset::live,"句柄已由记录销毁（计数回到基线）");
        Check(0 == registry.GetRetiringCount(),"无池资源 ⇒ 一次泵即出表");
        Check(!registry.GetAssets().Contains(asset),"受理后不再出现在 assets 表");
    }

    // 11：受理后所有权归记录；归还不动 ⇒ 记录挂住，句柄对上层不可见且不可复活。
    void TestBeginRetireHandsOverOwnership()
    {
        GeometryAssetRegistry registry;

        registry.SetGPURetireOpen(true);

        const uint32_t retirements0 = registry.GetRefusedRetirementCount();
        const int      geo_live     = CountedGeometry::live;
        const int      asset_live   = CountedAsset::live;

        CountedAsset *asset = new CountedAsset(&registry);
        Geometry     *geo   = new CountedGeometry("handed-over");

        geo->SetGeometryID(9u);                       //持有行号但无池 ⇒ 归还必然失败
        Check(GeometryCommit::Committed == asset->CommitAsyncGeometry(geo),"先提交负载");
        Check(geo->MarkGeometryActive(),"发布过 ⇒ 移交要走完整清单");

        Check(registry.BeginRetire(asset,"test-handover"),"受理成功");
        Check(retirements0 == registry.GetRefusedRetirementCount(),"正常受理不该记拒绝");
        Check(asset->IsClosing(),"已进入退休流程");
        Check(nullptr == asset->GetGeometry(),"几何体已移交，句柄不再持有");
        Check(!asset->IsReady(),"不再就绪 ⇒ 收集阶段不可能采到它");
        Check(0 == geo->GetGeometryID(),"移交把行号从对象里抹掉了");
        Check(1 == registry.GetRetiringCount(),"归还失败 ⇒ 记录留在表里等重试");

        const GeometryRetireRecord &record = registry.GetRetiringRecords()[0];

        Check(asset == record.asset && geo == record.geometry,"记录是这两个对象的唯一所有者");
        Check(9u == record.payload.geometry_id,"归还清单来自移交瞬间的快照");
        Check(RB_NONE == record.released_bits,"一步都没成功 ⇒ 进度位为空");
        Check(record.HoldsPoolResources(),"仍持有池资源 ⇒ 对象不能被销毁");

        Check(registry.BeginRetire(asset,"test-handover-twice"),"重复受理幂等返回成功");
        Check(1 == registry.GetRetiringCount(),"绝不留下第二条记录（否则同段两次归还）");
        Check(asset_live + 1 == CountedAsset::live && geo_live + 1 == CountedGeometry::live,
              "记录挂住 ⇒ 一个对象都没销毁");
        Check(!registry.GetAssets().Contains(asset),"退休中的句柄不在 assets 表");

        // 已移交的句柄：迟到提交绝不能把几何体写回来（否则同一对象被句柄与记录同时拥有）。
        Geometry *late = new CountedGeometry("late-commit");

        Check(GeometryCommit::CallerDeletes
              == asset->CommitAsyncGeometry(late),"开闸时后到的几何体交调用方删");
        Check(nullptr == asset->GetGeometry(),"绝不写回已移交的句柄");
        delete late;                                  //CallerDeletes ⇒ 由调用方销毁

        registry.SetGPURetireOpen(false);

        Geometry *kept    = new CountedGeometry("late-kept");
        const int kept0   = CountedGeometry::live;

        Check(GeometryCommit::RegistryRetains
              == asset->CommitAsyncGeometry(kept),"关闸时既不提交也不删除");
        Check(retirements0 + 1 == registry.GetRefusedRetirementCount(),"关闸保活计一次退休拒绝");
        Check(nullptr == asset->GetGeometry(),"保活同样不写回句柄");
        // RegistryRetains 的契约是调用方撒手 ⇒ 这一份按设计的 leak_and_report 口径留在进程里，
        // 与 R3-H 的重复提交保活用例同一口径（退休闸门未开时宁可泄漏也不 double-free）。
        Check(kept0 == CountedGeometry::live,"实现没有销毁它");

        registry.SetGPURetireOpen(true);

        Check(!registry.GetAssets().Contains(asset),"重开闸门后依旧不在 assets 表");
        Check(1 == registry.GetRetiringCount(),"记录仍挂住，不会被假完成");
    }

    // 12：句柄自己的 detach：取出几何体并标记退休流程，不销毁任何东西。
    void TestDetachForRetireLeavesHandleEmpty()
    {
        GeometryAssetRegistry registry;

        registry.SetGPURetireOpen(true);

        const int geo_live = CountedGeometry::live;

        CountedAsset *asset = new CountedAsset(&registry);
        Geometry     *geo   = new CountedGeometry("detach-handle");

        Check(GeometryCommit::Committed == asset->CommitAsyncGeometry(geo),"先挂上负载");
        Check(geo == asset->DetachGeometryForRetire(),"detach 返回原几何体");
        Check(nullptr == asset->GetGeometry(),"detach 后句柄为空");
        Check(asset->IsClosing(),"detach 即标记退休流程");
        Check(!asset->IsReady(),"空句柄不再就绪");
        Check(geo_live + 1 == CountedGeometry::live,"detach 不销毁任何东西");

        delete geo;                                   //未经记录接管 ⇒ 仍归调用方
        delete asset;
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
    TestDetachPayloadSnapshotIsOneShot();
    TestDetachPayloadFromUnpublished();
    TestRecordStepsAreIdempotentAndOrdered();
    TestBeginRetireRefusedKeepsOwnership();
    TestBeginRetireHandsOverOwnership();
    TestDetachForRetireLeavesHandleEmpty();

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

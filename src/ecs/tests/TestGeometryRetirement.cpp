/**
 * TestGeometryRetirement —— `Geometry` 生命周期状态机的**单向性**（批次 R4-a）
 *                              + 退休记录的分步归还与所有权移交（批次 R4-b）
 *                              + ⓪ 证据闸门与残留记账（批次 R4-c）
 *                              + 析构 fail-closed 处置（批次 R4-d）。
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
 * | 7 | 任何一次池写操作之前必须先过 ⓪ 证据闸门；拿不到证据 ⇒ 零归还、原样挂住、但仍记账 | 凭「假设已静默」直接 `FreeRange`，GPU 还在读就归还并复用行号 |
 * | 8 | 已无池动作的记录不受闸门影响；封缄只抹指针不删对象 | 闸门把收尾也拦死，记录永远出不了表；或封缄时越权删对象造成双重释放 |
 * | 9 | 池指针为空 ⇒ 析构处置恒为 `NothingToRelease`，即便带着行号（R4-d） | 析构对着不存在的注册表调用归还 |
 * | 10 | 残留判定按内容口径（`geometry_id` 与各计数），偏移不算残留（R4-d） | 与载荷口径分叉，出现「已归还」假绿或永久挂住 |
 * | 11 | 析构只在「已关准入 + 已开退休闸」的静默点立即归还，其余一律转 pin（R4-d） | 重演 F1：拿帧号/默契当 GPU 已静默，行号被复用后 GPU 仍在读 |
 *
 * 不需要真实 `VkDevice`：`Geometry` 的构造对空 `GeometryData`、空池都是空操作；析构在
 * 池指针为空时同样不产生任何池调用（第 9 条）。因此本测试可在无图形设备的
 * `src/ecs/tests` 环境直接跑；需要注册表在场的规则由源码契约钉住。
 */
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>

#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/assets/GeometryRetirement.h>
#include <hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include "LifecycleTestAccess.h"
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;



namespace
{
    using namespace hgl;
    using hgl::scene::GeometryAssetRegistryTestAccess;
    using hgl::scene::PrimitiveAssetRegistryTestAccess;
    using hgl::scene::Geometry;
    using hgl::scene::GeometryState;
    using hgl::scene::GeometryStateName;
    using hgl::scene::GeometryAsset;
    using hgl::scene::GeometryAssetRegistry;
    using hgl::scene::GeometryRetirePayload;
    using hgl::scene::GeometryRetireRecord;
    using hgl::scene::GeometryRetireStage;
    using hgl::scene::GeometryRetireBit;
    using hgl::scene::kGeometryRetireInvalidRow;
    using hgl::scene::GeometryRetireClearBaseRow;
    using hgl::scene::GeometryRetireReleaseRanges;
    using hgl::scene::GeometryRetireReleaseID;
    using hgl::scene::GeometryRetireFinish;
    using hgl::scene::GeometryRetireAdvance;
    using hgl::scene::GeometryRetireIsComplete;
    using hgl::scene::GeometryRetireGate;
    using hgl::scene::GeometryRetireProbeGate;
    using hgl::scene::GeometryRetireEpochProven;
    using hgl::scene::GeometryRetireEpochFromSubmit;
    using hgl::scene::kGeometryRetireEpochDelay;
    using hgl::scene::GeometryRetireGateName;
    using hgl::scene::GeometryRetireIsPermanentlyPinned;
    using hgl::scene::GeometryDtorDisposition;

    // 进度位（`GeometryRetireBit` 的枚举项，用 using 引入以便按名字断言）
    using hgl::scene::RB_NONE;
    using hgl::scene::RB_BASE_ROW_CLEARED;
    using hgl::scene::RB_CLUSTER_META;
    using hgl::scene::RB_CLUSTER_ALL;
    using hgl::scene::RB_CLUSTER_GROUP;
    using hgl::scene::RB_CLUSTER_MEMBER;
    using hgl::scene::RB_CLUSTER_LEAF;
    using hgl::scene::RB_MESHLET_ALL;
    using hgl::scene::RB_GEOMETRY_ID;
    using hgl::scene::RB_GEOMETRY_DELETED;
    using hgl::scene::RB_ASSET_DETACHED;
    using hgl::scene::RB_POOL_RELEASED_ALL;
    using hgl::scene::RB_ALL;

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

    /* ── C 层源码契约工具（与 TestGlobalSSBORowRange 同一口径）───────────────
     * 只有接上真注册表才能观察的判据与顺序，退化成「源码里必须这样写」的断言。
     */

    bool ReadSource(const OSString &path,AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if(!fis || fis->GetSize()<=0)
            return(false);

        char  chunk[4096];
        int64 got;

        while((got = fis->Read(chunk,static_cast<int64>(sizeof(chunk))))>0)
            out_text.Strcat(chunk,static_cast<int>(got));

        return(true);
    }

    bool ContainsToken(const AnsiString &src,const char *needle)
    {
        return strstr(src.c_str(),needle)!=nullptr;
    }

    /// 在 [begin_needle, end_needle) 这段源码里找 needle
    bool SegmentContains(const AnsiString &src,const char *begin_needle,
                         const char *end_needle,const char *needle)
    {
        const char *begin = strstr(src.c_str(),begin_needle);

        if(!begin)
            return(false);

        const char *end = strstr(begin,end_needle);

        if(!end)
            return(false);

        const AnsiString segment(begin,static_cast<int>(end - begin));

        return strstr(segment.c_str(),needle)!=nullptr;
    }

    /// src 中 first 必须出现在 second 之前（钉住调用顺序契约）
    bool OrderedBefore(const AnsiString &src,const char *first,const char *second)
    {
        const char *a = strstr(src.c_str(),first);

        if(!a)
            return(false);

        return strstr(a,second)!=nullptr;
    }

    constexpr size_t kNoSourcePos = static_cast<size_t>(-1);

    /// 在 [begin,end) 中查找代码 token，跳过注释和字符串/字符字面量。
    bool FindCodeToken(const char *text,const size_t begin,const size_t end,
                       const char *needle,size_t &out_pos)
    {
        const size_t needle_len = strlen(needle);
        if(needle_len == 0 || begin >= end)
            return(false);

        bool in_line_comment = false;
        bool in_block_comment = false;
        char quote = 0;

        for(size_t i = begin; i < end;)
        {
            const char c = text[i];

            if(in_line_comment)
            {
                if(c == '\n')
                    in_line_comment = false;
                ++i;
                continue;
            }
            if(in_block_comment)
            {
                if(c == '*' && i + 1 < end && text[i + 1] == '/')
                {
                    in_block_comment = false;
                    i += 2;
                }
                else
                    ++i;
                continue;
            }
            if(quote != 0)
            {
                if(c == '\\' && i + 1 < end)
                {
                    i += 2;
                    continue;
                }
                if(c == quote)
                    quote = 0;
                ++i;
                continue;
            }

            if(c == '/' && i + 1 < end && text[i + 1] == '/')
            {
                in_line_comment = true;
                i += 2;
                continue;
            }
            if(c == '/' && i + 1 < end && text[i + 1] == '*')
            {
                in_block_comment = true;
                i += 2;
                continue;
            }
            if(c == '"' || c == '\'')
            {
                quote = c;
                ++i;
                continue;
            }

            if(i + needle_len <= end && strncmp(text + i,needle,needle_len) == 0)
            {
                out_pos = i;
                return(true);
            }
            ++i;
        }

        return(false);
    }

    /// open_pos 必须指向 '{'；返回与之配对的 '}' 位置（忽略注释和字面量中的花括号）。
    bool FindCodeBraceBlock(const char *text,const size_t open_pos,const size_t end,size_t &out_close)
    {
        if(open_pos >= end || text[open_pos] != '{')
            return(false);

        int depth = 0;
        bool in_line_comment = false;
        bool in_block_comment = false;
        char quote = 0;

        for(size_t i = open_pos; i < end; ++i)
        {
            const char c = text[i];

            if(in_line_comment)
            {
                if(c == '\n')
                    in_line_comment = false;
                continue;
            }
            if(in_block_comment)
            {
                if(c == '*' && i + 1 < end && text[i + 1] == '/')
                {
                    in_block_comment = false;
                    ++i;
                }
                continue;
            }
            if(quote != 0)
            {
                if(c == '\\' && i + 1 < end)
                {
                    ++i;
                    continue;
                }
                if(c == quote)
                    quote = 0;
                continue;
            }

            if(c == '/' && i + 1 < end && text[i + 1] == '/')
            {
                in_line_comment = true;
                ++i;
                continue;
            }
            if(c == '/' && i + 1 < end && text[i + 1] == '*')
            {
                in_block_comment = true;
                ++i;
                continue;
            }
            if(c == '"' || c == '\'')
            {
                quote = c;
                continue;
            }

            if(c == '{')
                ++depth;
            else if(c == '}')
            {
                --depth;
                if(depth == 0)
                {
                    out_close = i;
                    return(true);
                }
            }
        }

        return(false);
    }

    bool ExtractDestructorBody(const AnsiString &src,const char *signature,
                               size_t &out_begin,size_t &out_end)
    {
        const char *text = src.c_str();
        const size_t len = static_cast<size_t>(src.Length());

        size_t sig_pos = 0;
        if(!FindCodeToken(text,0,len,signature,sig_pos))
            return(false);

        size_t open_pos = 0;
        if(!FindCodeToken(text,sig_pos + strlen(signature),len,"{",open_pos))
            return(false);

        size_t close_pos = 0;
        if(!FindCodeBraceBlock(text,open_pos,len,close_pos))
            return(false);

        out_begin = open_pos + 1;
        out_end = close_pos;
        return(true);
    }

    enum class FailClosedCheckResult
    {
        Ok,
        MissingCloseCall,
        MissingGuardCondition,
        MissingGuardBlock,
        MissingFatalLog,
        MissingAbort,
        WrongOrder,
    };

    /// 析构体必须先调用关闭入口；未到终态时在否定判断的块内 fatal 后 abort。
    FailClosedCheckResult ValidateFailClosedDestructor(const char *body,const size_t len,
                                                       const char *close_call,
                                                       const char *guard_condition)
    {
        size_t close_pos = 0;
        if(!FindCodeToken(body,0,len,close_call,close_pos))
            return(FailClosedCheckResult::MissingCloseCall);

        size_t guard_pos = 0;
        if(!FindCodeToken(body,close_pos + strlen(close_call),len,guard_condition,guard_pos))
            return(FailClosedCheckResult::MissingGuardCondition);

        size_t open_pos = 0;
        if(!FindCodeToken(body,guard_pos + strlen(guard_condition),len,"{",open_pos))
            return(FailClosedCheckResult::MissingGuardBlock);

        size_t close_brace = 0;
        if(!FindCodeBraceBlock(body,open_pos,len,close_brace))
            return(FailClosedCheckResult::MissingGuardBlock);

        static const char * const kFatalTokens[] =
        {
            "GLogFatal","GLogFatalF","MLogFatal","MLogFatalF",
            "FLogFatal","FLogFatalF","LogFatal","LogFatalF"
        };

        size_t fatal_pos = kNoSourcePos;
        for(const char *token : kFatalTokens)
        {
            size_t pos = 0;
            if(FindCodeToken(body,open_pos + 1,close_brace,token,pos) && pos < fatal_pos)
                fatal_pos = pos;
        }

        if(fatal_pos == kNoSourcePos)
            return(FailClosedCheckResult::MissingFatalLog);

        size_t abort_pos = 0;
        if(!FindCodeToken(body,open_pos + 1,close_brace,"abort()",abort_pos))
            return(FailClosedCheckResult::MissingAbort);

        if(abort_pos <= fatal_pos)
            return(FailClosedCheckResult::WrongOrder);

        return(FailClosedCheckResult::Ok);
    }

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

        // 9-c 只有 Cluster 段（行号 0）：真正持有的段无池可还 ⇒ 停在 ① 之后。
        //     R4-c 起，`Advance` 会先被 ⓪ 拦下（有段要还却没有注册表），所以这一支改为
        //     直接调用分步函数来钉「顺序 + 幂等」，闸门本身另有 13/14/15 号用例。
        GeometryRetirePayload ranges;

        ranges.cluster_meta_offset = 16u;
        ranges.cluster_meta_count  = 3u;
        ranges.cluster_count       = 3u;

        GeometryRetireRecord partial(nullptr,nullptr,nullptr,0u,ranges);

        GeometryRetireGate partial_gate = GeometryRetireGate::Ready;

        Check(GeometryRetireGate::PoolMissing == GeometryRetireProbeGate(partial),
              "有段待还却没有注册表 ⇒ ⓪ 先拦下");
        Check(!GeometryRetireAdvance(partial,&partial_gate),"泵不再无凭据地推进");
        Check(RB_NONE == partial.released_bits,"被闸门拦下 ⇒ 连空转的 ① 也不置位");

        Check(GeometryRetireClearBaseRow(partial),"①空转即成功（从未占用行号）");
        Check(partial.HasBit(RB_BASE_ROW_CLEARED),"基行步骤已置位");
        Check(!GeometryRetireReleaseRanges(partial),"无池 ⇒ 真正持有的段归还失败");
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

        Check(asset->CommitGeometry(geo),"先提交负载");
        Check(!registry.BeginRetire(asset,"test-refused"),"闸门关闭 ⇒ 受理失败");
        Check(retirements0 + 1 == registry.GetRefusedRetirementCount(),"受理失败计一次退休拒绝");
        Check(!asset->IsClosing(),"被拒不进入退休流程");
        Check(geo == asset->GetGeometry(),"负载原样保留在句柄上");
        Check(asset->IsReady(),"仍按就绪可见");
        Check(0 == registry.GetRetiringCount(),"没有留下半成品记录");
        Check(geo_live + 1 == CountedGeometry::live && asset_live + 1 == CountedAsset::live,"被拒不销毁任何东西");

        // 开闸后再受理：先撞 R4-e 的 pin 模式门禁（覆盖未满 ⇒ 明确拒绝），解除后才真正移交。
        registry.SetGPURetireOpen(true);

        const int unload_refusals0 = registry.GetRefusedSingleUnloadCount();

        Check(!registry.BeginRetire(asset,"test-pin-mode"),"退休位已开但覆盖未满 ⇒ pin 模式拒绝单资产卸载");
        Check(unload_refusals0 + 1 == registry.GetRefusedSingleUnloadCount(),"pin 拒绝单独计数");
        Check(retirements0 + 1 == registry.GetRefusedRetirementCount(),"pin 拒绝不冒充准入闸门的退休拒绝");
        Check(!asset->IsClosing(),"被拒不进入退休流程");
        Check(0 == registry.GetRetiringCount(),"pin 拒绝同样不留半成品记录");

        registry.OpenGeometryUnloadGate();

        Check(registry.BeginRetire(asset,"test-refused-then-open"),"开闸后受理成功");
        Check(geo_live == CountedGeometry::live,"几何体已由记录销毁（计数回到基线）");
        Check(asset_live == CountedAsset::live,"句柄已由记录销毁（计数回到基线）");
        Check(0 == registry.GetRetiringCount(),"无池资源 ⇒ 一次泵即出表");
        Check(!registry.GetAssets().Contains(asset),"受理后不再出现在 assets 表");
    }

    /**
     * S1：运行期没有被证明的有界证据 ⇒ 单资产卸载只能保持 pin。
     *
     * 钉住四件事：门禁默认关闭且不会因「拿到队列」自行打开；拒绝受理原样保留所有权；
     * 水印 0 追不平任何有限阈值（`BeginRetire` 造出的有限值都 ≥1）；显式开闸但没有时钟
     * 时证据依然不成立（二者不再耦合，这是 S3 接线的验收口径）。
     */
    void TestRuntimeEntriesStayPinned()
    {
        GeometryAssetRegistry registry;

        const int      unload0    = registry.GetRefusedSingleUnloadCount();
        const int      geo_live   = CountedGeometry::live;
        const int      asset_live = CountedAsset::live;

        Check(registry.IsGeometryUnloadGateClosed(),"默认门禁关闭（没有任何自动解除路径）");
        Check(!registry.IsBoundedRetireEvidenceActive(),"默认不成立：没有有界退休证据");
        Check(0ull == registry.GetProvenCompletedEpoch(),"无时钟 ⇒ 水印读作 0（不是「已完成」）");

        registry.SetGPURetireOpen(true);      //准入开闸，让 pin 模式成为唯一阻断点

        CountedAsset *asset = new CountedAsset(&registry);
        Geometry     *geo   = new CountedGeometry("stay-pinned");

        geo->SetGeometryID(31u);
        Check(asset->CommitGeometry(geo),"先提交负载");
        Check(geo->MarkGeometryActive(),"发布过才可退休");

        Check(!registry.BeginRetire(asset,"test-stay-pinned"),"pin 模式 ⇒ 拒绝单资产卸载");
        Check(unload0 + 1 == registry.GetRefusedSingleUnloadCount(),"pin 拒绝单独计数");
        Check(0 == registry.GetRetiringCount(),"拒绝 ⇒ 不留半成品记录");
        Check(geo == asset->GetGeometry(),"负载原样保留在句柄上");
        Check(!asset->IsClosing(),"被拒不进入退休流程");

        registry.OpenGeometryUnloadGate();

        Check(!registry.IsGeometryUnloadGateClosed(),"owner/测试显式开闸仍然可用（S3 接缝保留）");
        Check(!registry.IsBoundedRetireEvidenceActive(),"开闸≠有证据：时钟未绑定 ⇒ 仍不采信水印");
        Check(0ull == registry.GetProvenCompletedEpoch(),"开闸不会凭空造出水位线");

        for(uint64_t submit = 1ull; submit <= 8ull; ++submit)
        {
            Check(!GeometryRetireEpochProven(GeometryRetireEpochFromSubmit(submit),0ull),
                  "水印 0 ⇒ 任何有限阈值都不放行（0 是「什么都不授权」的哨兵）");
        }

        Check(UINT64_MAX == GeometryRetireEpochFromSubmit(0ull),"未知提交序号 ⇒ 退化为 pin");

        // 开闸后受理：记录持有行号却无池可还 ⇒ 泵一步都不许做（尤其不许清零基行内容）。
        Check(registry.BeginRetire(asset,"test-stay-pinned-opened"),"开闸后受理成功");
        Check(1 == registry.GetRetiringCount(),"带行号的记录留在表里");

        const GeometryRetireRecord &record = registry.GetRetiringRecords()[0];

        Check(record.HoldsPoolResources(),"仍持有池资源 ⇒ 对象不许销毁");
        Check(RB_NONE == record.released_bits,"无凭据 ⇒ 连基行步骤都没走");
        Check(31u == record.payload.geometry_id,"行号只是快照，未被消费");

        Check(0 == registry.PumpGeometryRetirement(),"泵在无凭据时不推进任何记录");
        Check(1 == registry.GetRetiringCount(),"记录继续挂到被证明静默的关闭点");
        Check(geo_live + 1 == CountedGeometry::live && asset_live + 1 == CountedAsset::live,
              "全程没有无证据销毁");

        GeometryAssetRegistryTestAccess::Clear(registry);

        // 无凭据的记录不会因关闭而凭空走完：封缄（抹掉注册表指针）后原样保留 = leak_and_report。
        Check(1 == registry.GetRetiringCount(),"记录封缄保留，不按旧行号归还");
        Check(nullptr == registry.GetRetiringRecords()[0].pool,"封缄抹掉池指针 ⇒ 再无人能写这段行");
        Check(geo_live + 1 == CountedGeometry::live && asset_live + 1 == CountedAsset::live,
              "封缄后对象随注册器保留，不被无证据销毁");
    }

    // 11：受理后所有权归记录；归还不动 ⇒ 记录挂住，句柄对上层不可见且不可复活。
    void TestBeginRetireHandsOverOwnership()
    {
        GeometryAssetRegistry registry;

        registry.SetGPURetireOpen(true);
        registry.OpenGeometryUnloadGate();     //R4-e：绕开 pin 模式，只测移交本身

        const uint32_t retirements0 = registry.GetRefusedRetirementCount();
        const int      geo_live     = CountedGeometry::live;
        const int      asset_live   = CountedAsset::live;

        CountedAsset *asset = new CountedAsset(&registry);
        Geometry     *geo   = new CountedGeometry("handed-over");

        geo->SetGeometryID(9u);                       //持有行号但无池 ⇒ 归还必然失败
        Check(asset->CommitGeometry(geo),"先提交负载");
        Check(geo->MarkGeometryActive(),"发布过 ⇒ 移交要走完整清单");

        Check(registry.BeginRetire(asset,"test-handover"),"受理成功");
        Check(retirements0 == registry.GetRefusedRetirementCount(),"正常受理不该记拒绝");
        Check(asset->IsClosing(),"已进入退休流程");
        Check(nullptr == asset->GetGeometry(),"几何体已移交，句柄不再持有");
        Check(!asset->IsReady(),"不再就绪 ⇒ 收集阶段不可能采到它");
        Check(0 == geo->GetGeometryID(),"移交把行号从对象里抹掉了");
        Check(1 == registry.GetRetiringCount(),"⓪ 证据不足 ⇒ 记录留在表里等重试");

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

        Check(!asset->CommitGeometry(late),"开闸时后到的几何体由句柄就地销毁");
        Check(nullptr == asset->GetGeometry(),"绝不写回已移交的句柄");

        registry.SetGPURetireOpen(false);

        Geometry *kept    = new CountedGeometry("late-kept");
        const int kept0   = CountedGeometry::live;

        Check(!asset->CommitGeometry(kept),"关闸时既不提交也不销毁（保活上报）");
        Check(retirements0 + 1 == registry.GetRefusedRetirementCount(),"关闸保活计一次退休拒绝");
        Check(nullptr == asset->GetGeometry(),"保活同样不写回句柄");
        // 退休闸门未开时宁可泄漏也不 double-free ⇒ 这一份按 O1 口径留在进程里。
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

        Check(asset->CommitGeometry(geo),"先挂上负载");
        Check(geo == asset->DetachGeometryForRetire(),"detach 返回原几何体");
        Check(nullptr == asset->GetGeometry(),"detach 后句柄为空");
        Check(asset->IsClosing(),"detach 即标记退休流程");
        Check(!asset->IsReady(),"空句柄不再就绪");
        Check(geo_live + 1 == CountedGeometry::live,"detach 不销毁任何东西");

        hgl::scene::GeometryFactoryInternal::Destroy(geo);                                   //未经记录接管 ⇒ 仍归调用方
        delete asset;
    }

    /* ── R4-c：⓪ 证据闸门 ───────────────────────────────────────────────────
     * 无设备环境拿不到真的 GlobalSSBOBufferRegistry（私有构造 + friend 只在 GraphModuleManager），
     * 所以能执行的部分钉在「pool 指针缺失」这一支（真机上注册表被释放/未就绪就是这一支），
     * 需要活注册表的两支（退休位未开 / 实例代不符）用源码契约钉住判据与调用顺序。
     */

    // 13：⓪ 证据不足 ⇒ 整条记录原样挂住，不置位、不写池、不删对象，但必须记账。
    void TestEvidenceGateBlocksPoolMissing()
    {
        const int geo_live   = CountedGeometry::live;
        const int asset_live = CountedAsset::live;

        CountedAsset *asset = new CountedAsset(nullptr);
        Geometry     *geo   = new CountedGeometry("gate-blocked");

        GeometryRetirePayload payload;

        payload.geometry_id         = 7u;
        payload.cluster_meta_offset = 11u;
        payload.cluster_meta_count  = 3u;

        GeometryRetireRecord record(asset,geo,nullptr,0ull,payload);

        Check(record.HoldsPoolResources(),"有行号待还 ⇒ 记录仍持有池资源");
        Check(GeometryRetireGate::PoolMissing == GeometryRetireProbeGate(record),"无注册表可问 ⇒ 无从证明静默");

        GeometryRetireGate gate = GeometryRetireGate::Ready;

        Check(!GeometryRetireAdvance(record,&gate),"⓪ 不过 ⇒ 本轮没有任何推进");
        Check(GeometryRetireGate::PoolMissing == gate,"结论回填给调用方分桶记账");
        Check(record.LastGate() == gate,"结论留在记录里（关闭报告按原因分类）");
        Check(1u == record.pump_attempts,"空转也计数，否则分不清「没泵」和「泵了但没还」");
        Check(RB_NONE == record.released_bits,"一个字节都没归还");
        Check(7u == record.payload.geometry_id && 11u == record.payload.cluster_meta_offset,
              "清单本身不被改写 ⇒ 证据到位后仍能照原样归还");
        Check(GeometryRetireIsPermanentlyPinned(record),"注册表缺失不可恢复 ⇒ 只能计入残留");
        Check(!GeometryRetireIsComplete(record),"没走完就不能出表");

        for(int i=0; i<3; ++i)
            Check(!GeometryRetireAdvance(record),"反复泵依旧挂住");

        Check(4u == record.pump_attempts && RB_NONE == record.released_bits,
              "重试既不产生进度也不重复归还");
        Check(asset_live + 1 == CountedAsset::live && geo_live + 1 == CountedGeometry::live,
              "挂住 ⇒ 两个对象一个都没销毁");

        Check(nullptr != GeometryRetireGateName(GeometryRetireGate::Ready),"四种结论都有短名");
        Check(nullptr != GeometryRetireGateName(GeometryRetireGate::PoolMissing),"缺失有短名");
        Check(nullptr != GeometryRetireGateName(GeometryRetireGate::PoolRetireClosed),"闸门未开有短名");
        Check(nullptr != GeometryRetireGateName(GeometryRetireGate::PoolStale),"换代有短名");
        Check(0 != strcmp(GeometryRetireGateName(GeometryRetireGate::PoolMissing),
                          GeometryRetireGateName(GeometryRetireGate::PoolRetireClosed)),
              "不同结论的名字必须不同（日志要能分辨原因）");
    }

    // 14：⓪ 只管「还有没有东西要还」。已还完的记录不能被闸门卡在表里。
    void TestEvidenceGateSkipsRecordsWithoutPoolResources()
    {
        const int geo_live   = CountedGeometry::live;
        const int asset_live = CountedAsset::live;

        CountedAsset *asset = new CountedAsset(nullptr);
        Geometry     *geo   = new CountedGeometry("gate-drained");

        GeometryRetireRecord record(asset,geo,nullptr,0ull,GeometryRetirePayload());

        record.SetBit(RB_POOL_RELEASED_ALL);

        Check(!record.HoldsPoolResources(),"①~④ 已走完");
        Check(GeometryRetireStage::PoolDone == record.StageOf(),"阶段应报「只剩对象」");
        Check(GeometryRetireGate::Ready == GeometryRetireProbeGate(record),
              "没有池动作要做 ⇒ 不需要静默证据（闸门不能把收尾也拦下来）");
        Check(!GeometryRetireIsPermanentlyPinned(record),"没被挂住");

        GeometryRetireGate gate = GeometryRetireGate::PoolMissing;

        Check(GeometryRetireAdvance(record,&gate),"⑤⑥ 照常执行");
        Check(GeometryRetireGate::Ready == gate,"闸门结论同步回填");
        Check(GeometryRetireIsComplete(record),"走完 ⇒ 下一轮出表");
        Check(asset_live == CountedAsset::live && geo_live == CountedGeometry::live,"对象按序销毁");
    }

    // 15：注册器侧记账 —— 挂住的原因、轮次、释放数分别可查；封缄后记录彻底哑掉。
    void TestRegistryPumpAccountingAndSeal()
    {
        GeometryAssetRegistry registry;

        registry.SetGPURetireOpen(true);
        registry.OpenGeometryUnloadGate();     //R4-e：本例只测泵与封缄，先绕开 pin 模式

        const int geo_live   = CountedGeometry::live;
        const int asset_live = CountedAsset::live;

        CountedAsset *asset = new CountedAsset(&registry);
        Geometry     *geo   = new CountedGeometry("pump-pinned");

        geo->SetGeometryID(9u);                       //持有行号但没有注册表 ⇒ ⓪ 必然拦下
        Check(asset->CommitGeometry(geo),"先提交负载");
        Check(geo->MarkGeometryActive(),"发布过才可退休");

        Check(registry.BeginRetire(asset,"test-pump"),"受理成功");

        const GeometryRetireRecord &record = registry.GetRetiringRecords()[0];

        Check(GeometryRetireGate::PoolMissing == record.LastGate(),
              "BeginRetire 内的泵也要走 ⓪（不能在受理时偷偷归还）");
        Check(RB_NONE == record.released_bits,"受理阶段没有归还任何东西");

        const uint32_t attempts0 = record.pump_attempts;
        const int rounds0    = registry.GetRetirePumpRounds();
        const int blocked0   = registry.GetRetireBlockPool();
        const int released0  = registry.GetRetirePumpReleased();
        const int retire_bl0 = registry.GetRetireBlockRetire();
        const int step0      = registry.GetRetireBlockStep();

        Check(0 == registry.PumpGeometryRetirement(),"挂住的记录不出表");
        Check(1 == registry.GetRetiringCount(),"仍是一条记录（没被复制也没被丢掉）");
        Check(rounds0 + 1 == registry.GetRetirePumpRounds(),"每调一次泵记一轮");
        Check(blocked0 + 1 == registry.GetRetireBlockPool(),"按「注册表缺失/换代」分桶记账");
        Check(released0 == registry.GetRetirePumpReleased(),"没有释放就不能报释放");
        Check(retire_bl0 == registry.GetRetireBlockRetire() && step0 == registry.GetRetireBlockStep(),
              "⓪ 拦下时不得记成「归还失败」");

        Check(0 == registry.PumpGeometryRetirement(),"第二轮同样挂住");
        Check(rounds0 + 2 == registry.GetRetirePumpRounds() && blocked0 + 2 == registry.GetRetireBlockPool(),
              "计数单调递增，且与轮次一致");
        Check(attempts0 + 2u == registry.GetRetiringRecords()[0].pump_attempts,
              "记录侧的尝试次数与注册器侧同步");
        Check(RB_NONE == registry.GetRetiringRecords()[0].released_bits,"两轮下来仍无进度");

        Check(1 == registry.SealOutstandingRetirements("test-seal"),"封缄返回残留条数");
        Check(nullptr == registry.GetRetiringRecords()[0].pool,
              "封缄抹掉注册表指针 ⇒ 之后任何路径都碰不到已销毁的注册表");
        Check(GeometryRetireGate::PoolMissing == registry.GetRetiringRecords()[0].LastGate(),
              "封缄后结论固定为永久挂住");
        Check(0 == registry.PumpGeometryRetirement(),"封缄后泵再也推不动（也不会崩溃）");
        Check(1 == registry.GetRetiringCount(),"记录留在表里随注册器消失 = leak_and_report");
        Check(asset_live + 1 == CountedAsset::live && geo_live + 1 == CountedGeometry::live,
              "封缄绝不销毁对象（销毁需要证据，而证据已被证明拿不到）");

        // 空表封缄必须是静默的：关闭路径每次都调，没残留就不能刷日志。
        GeometryAssetRegistry clean;

        clean.SetGPURetireOpen(true);
        Check(0 == clean.SealOutstandingRetirements("test-empty"),"空表 ⇒ 封缄返回 0");
        Check(0 == clean.PumpGeometryRetirement(),"空表 ⇒ 泵返回 0");
        Check(0 == clean.GetRetiringCount(),"干净注册器不该凭空冒记录");
    }

    /// R4-e：`OnUnloadPayload()` 是基类 protected 的负载卸载入口，测试侧提权后才能直接触发。
    /// 引用归零策略是 `KeepMetaUnloadPayload` ⇒ 归零与显式卸载走的是同一个函数，
    /// 因此本夹具同时钉住文档 :453 要求的两个入口。
    class PinAsset : public CountedAsset
    {
    public:

        explicit PinAsset(GeometryAssetRegistry *reg)
            :CountedAsset(reg)
        {
        }

        void UnloadPayload(){ OnUnloadPayload(); }
    };

    // 18：R4-e 首版 pin 模式 —— 覆盖未满时单资产卸载/替换必须「明确拒绝」而不是静默成功。
    void TestPinModeRefusesSingleAssetUnload()
    {
        GeometryAssetRegistry registry;

        registry.SetGPURetireOpen(true);

        Check(registry.IsGeometryUnloadGateClosed(),"默认处于 pin 模式（生产侧无人解除门禁）");
        Check(0 == registry.GetRefusedSingleUnloadCount(),"干净注册器没有拒绝记录");

        const int      geo_live     = CountedGeometry::live;
        const int      asset_live   = CountedAsset::live;
        const uint32_t retirements0 = registry.GetRefusedRetirementCount();

        PinAsset *asset = new PinAsset(&registry);
        Geometry *geo   = new CountedGeometry("pin-unload");

        geo->SetGeometryID(9u);                       //有行号无注册表 ⇒ 移交后必然挂住
        Check(asset->CommitGeometry(geo),"先提交负载");
        Check(geo->MarkGeometryActive(),"发布过才算真卸载");

        // 入口：显式卸载负载（引用归零同路）。
        asset->UnloadPayload();
        Check(1 == registry.GetRefusedSingleUnloadCount(),"pin 拒绝单独计数");
        Check(retirements0 == registry.GetRefusedRetirementCount(),"pin 拒绝不冒充准入闸门的退休拒绝");
        Check(geo == asset->GetGeometry(),"负载原样保留：拒绝不能半途拆掉几何体");
        Check(!asset->IsClosing(),"被拒不进入退休流程");
        Check(0 == registry.GetRetiringCount(),"被拒不留下半成品记录");
        Check(asset->IsReady(),"被拒后仍按就绪可见");
        Check(asset_live + 1 == CountedAsset::live && geo_live + 1 == CountedGeometry::live,
              "被拒不销毁任何东西");
        Check(9u == geo->GetGeometryID(),"拒绝不抹行号 ⇒ 行号仍归几何体所有，没有半途归还");

        // 文档 :432-433 的「失败与重试幂等」：重复请求只累加计数，绝不出现半移交。
        asset->UnloadPayload();
        asset->UnloadPayload();
        Check(3 == registry.GetRefusedSingleUnloadCount(),"逐次计数（一次性告警不等于一次性计数）");
        Check(0 == registry.GetRetiringCount() && !asset->IsClosing() && geo == asset->GetGeometry(),
              "重复拒绝仍无任何副作用");
        Check(retirements0 == registry.GetRefusedRetirementCount(),"pin 拒绝从不污染退休拒绝计数");

        // 解除门禁（只有全覆盖证明后才允许，R5 接上）⇒ 同一入口正常移交。
        registry.OpenGeometryUnloadGate();
        registry.OpenGeometryUnloadGate();            //幂等
        Check(!registry.IsGeometryUnloadGateClosed(),"解除后门禁打开");

        asset->UnloadPayload();
        Check(3 == registry.GetRefusedSingleUnloadCount(),"解除后不再计数");
        Check(nullptr == asset->GetGeometry(),"解除后移交，句柄不再持有几何体");
        Check(asset->IsClosing(),"已进入退休流程");
        Check(1 == registry.GetRetiringCount(),"无注册表 ⇒ 记录挂住等重试（与 pin 模式无关）");

        const int refused_now = registry.GetRefusedSingleUnloadCount();

        // 关闭路径不经 `BeginRetire`（直接 delete 句柄）⇒ pin 模式不会挡住排空。
        GeometryAssetRegistryTestAccess::Clear(registry);
        Check(refused_now == registry.GetRefusedSingleUnloadCount(),"关闭排空不产生 pin 拒绝");
        Check(asset_live + 1 == CountedAsset::live && geo_live + 1 == CountedGeometry::live,
              "关闭只封缄记录，绝不无证据销毁对象");

        AnsiString asset_src, registry_src, ctx_src;

        if(!ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryAsset.cpp"),asset_src)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryAssetRegistry.cpp"),registry_src)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"),ctx_src))
        {
            Check(false,"三个源文件必须可读（从仓库根运行本测试）");
            return;
        }

        Check(ContainsToken(asset_src,"SetRefZeroPolicy(RefZeroPolicy::KeepMetaUnloadPayload);"),
              "引用归零策略 = KeepMetaUnloadPayload ⇒ 归零入口与显式卸载同路（文档 :453）");
        Check(ContainsToken(asset_src,"if(!registry->BeginRetire(this,\"GeometryAsset::OnUnloadPayload\"))"),
              "OnUnloadPayload 必须经注册器移交 ⇒ 注册器是单资产退休的唯一咽喉");
        Check(SegmentContains(asset_src,"if(!registry->BeginRetire(this,","async_requested =false;",
                              "return;"),
              "受理失败原样保留负载（fail-closed），不能继续拆 payload");

        Check(OrderedBefore(registry_src,"if(!RetireAllowed(reason))","if(!SingleAssetUnloadAllowed(reason))"),
              "先过准入闸门再过 pin 模式（反了会让 pin 拒绝冒充退休拒绝计数）");
        Check(OrderedBefore(registry_src,"if(!SingleAssetUnloadAllowed(reason))",
                            "asset->DetachGeometryForRetire()"),
              "pin 检查必须排在任何移交动作之前 ⇒ 拒绝不可能留下半移交状态");

        // 裁决③（R5-d2 更新）：解除门禁的资格从「帧事务全覆盖证明」改为「退休时钟已绑定」。
        // GraphicsContext / GeometryAsset 拿不到队列，因此仍然不得解除。
        Check(!ContainsToken(ctx_src,"OpenGeometryUnloadGate"),
              "GraphicsContext 不得解除卸载门禁（它拿不到图形队列，没有资格声称证据）");
        Check(!ContainsToken(asset_src,"OpenGeometryUnloadGate"),
              "GeometryAsset 不得解除卸载门禁");

        // ── S1：帧末泵不再自动解除门禁，也不再做有界行回收 ──
        // 提交计数证明不了 GPU 静默（已录制未提交的命令不进计数；每个 Queue wrapper
        // 各自一套序号域），而回收会清零行内容并把行号放回可分配集 ⇒ 运行期一律保持 pin。
        AnsiString runner_src;

        if(!ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderRunner.cpp"),runner_src))
        {
            Check(false,"WorldRenderRunner.cpp 必须可读（从仓库根运行本测试）");
            return;
        }

        Check(!ContainsToken(runner_src,"geometry_registry->OpenGeometryUnloadGate()"),
              "帧末泵不得解除卸载门禁（拿到队列不等于证明静默）");
        Check(!ContainsToken(runner_src,"row_registry->CollectRetiredRowPools"),
              "帧末泵不得按提交水印回收行（有界证据未证明 ⇒ 行只在关闭静默点回收）");
        Check(ContainsToken(runner_src,"geometry_registry->SetRetireClockQueue(queue);"),
              "时钟绑定仍保留（S3 接线用；只赋值不解引用）");

        // R5-a：GPU 静默水位线与「关闭可证明」必须同源，否则退休凭据会自造一套更松的口径。
        AnsiString tracker_src, queue_src;

        if(!ReadSource(OS_TEXT("src/Render/Vulkan/VKSubmissionTracker.cpp"),tracker_src)
           || !ReadSource(OS_TEXT("src/Render/Vulkan/VKQueue.cpp"),queue_src))
        {
            Check(false,"提交层源文件必须可读（从仓库根运行本测试）");
            return;
        }

        const char *wm_begin="uint64_t SubmissionTracker::GetProvenCompletedSerial";
        const char *wm_end  ="uint32_t SubmissionTracker::GetFenceCount";

        Check(SegmentContains(tracker_src,wm_begin,wm_end,"MutexLock lock(&state_lock);"),
              "水位线只能在持状态锁时读账本（锁序：队列域锁 → tracker 状态锁）");
        Check(SegmentContains(tracker_src,wm_begin,wm_end,"IsProvableCompleteLocked(*ring,record)"),
              "「已证明」判定必须复用 IsProvableCompleteLocked，不得另起口径");
        Check(SegmentContains(tracker_src,wm_begin,wm_end,"if(closed)"),
              "closed 后必须 fail-closed 返回 0（BeginShutdown 可无证明终态化）");
        Check(SegmentContains(tracker_src,wm_begin,wm_end,"ring->device_lost"),
              "device_lost 环必须 fail-closed（终态出口负责，不在此谎称已静默）");
        Check(SegmentContains(tracker_src,wm_begin,wm_end,"SubmissionRecordState::Abandoned)"),
              "Abandoned 记录必须被跳过而非取值（其 serial 会被后续提交复用）");
        Check(OrderedBefore(tracker_src,"SubmissionRecordState::Abandoned)",
                            "if(!IsProvableCompleteLocked(*ring,record))"),
              "跳过 Abandoned 必须排在取值之前，否则同 serial 的真实在飞提交会被顶替");
        // 水位线与退休时钟必须同一序号域，否则凭据无法比对。
        Check(SegmentContains(queue_src,"uint64_t Queue::GetProvenCompletedSerial",
                              "uint32_t Queue::GetFenceCount",
                              "tracker->GetProvenCompletedSerial(instance_id)"),
              "Queue 必须按 instance_id 代理到同一环（与 GetSubmitCount 同序号域）");
        Check(SegmentContains(queue_src,"uint64_t Queue::GetProvenCompletedSerial",
                              "uint32_t Queue::GetFenceCount","ring_registered"),
              "未注册环的队列必须返回 0（与 GetGraphicsSubmitSerial 的 fail-closed 语义一致）");
        // 与 CanClose 的有意差异：租约只阻塞账本回收，若据此停滞水位线会退化成无限 pin。
        Check(!SegmentContains(tracker_src,wm_begin,wm_end,"lease_count"),
              "水位线不得因租约未释放而停滞（租约 ≠ GPU 未完成）");
    }

    // 16：源码契约（无设备环境的 C 层）—— 钉住 ⓪ 的判据与「先推平再收行」的顺序。
    /**
     * R5-c：运行期凭据的算术边界（纯函数，无注册表依赖）。
     *
     * 这条判据决定「有界退休能不能在运行期放行一条记录」，一旦写松就是 F1 原样复现
     * （用不可靠的时钟冒充 GPU 完成证据），所以边界必须逐个钉死。
     */
    void TestBoundedEpochProofBoundaries()
    {
        // 阈值必须有限：pin 的 UINT64_MAX 在任何水位线面前都不成立。
        Check(!GeometryRetireEpochProven(UINT64_MAX, 0ull),
              "无阈值（pin）⇒ 未追平：水印 0 不得放行");
        Check(!GeometryRetireEpochProven(UINT64_MAX, UINT64_MAX - 1ull),
              "无阈值（pin）⇒ 任何有限水印都不得放行（只有关闭静默点能收 pin 行）");
        Check(!GeometryRetireEpochProven(UINT64_MAX, UINT64_MAX),
              "无阈值（pin）⇒ 即使水印等于 UINT64_MAX 也不由本判据放行（pin 只能由成对静默放行）");

        // 追平关系：>= 才算完成，差一帧也不算。
        Check(!GeometryRetireEpochProven(5ull, 4ull), "水印差一帧 ⇒ 未追平");
        Check(GeometryRetireEpochProven(5ull, 5ull), "水印等于阈值 ⇒ 追平（ready_epoch 就是最早可回收）");
        Check(GeometryRetireEpochProven(5ull, 6ull), "水印超过阈值 ⇒ 追平");
        Check(!GeometryRetireEpochProven(5ull, 0ull), "没有水印（0）⇒ 未追平");

        // 阈值 0 = 「引用归零时队列还没有任何提交」，这是 BeginRetire 明确不肯登记的形态
        // （submit_serial > 0 才转有界）；这里只钉算术，不做语义背书。
        Check(GeometryRetireEpochProven(0ull, 0ull), "阈值 0 在算术上恒成立（登记侧负责不产生它）");

        Check(kGeometryRetireEpochDelay > 0ull && kGeometryRetireEpochDelay < 16ull,
              "宽限必须是小的正数：0 = 不覆盖在飞帧，过大 = 行长期滞留占容量");

        // R5-d：阈值的唯一算法（GeometryRetireEpochFromSubmit）。
        // 「0 ⇒ UINT64_MAX」是整条链路唯一能挡住「假凭据」的地方，必须逐个边界钉住。
        Check(UINT64_MAX == GeometryRetireEpochFromSubmit(0ull),
              "提交计数为 0 ⇒ 不得造出 0+delay 的假阈值，必须退回 pin");
        Check(kGeometryRetireEpochDelay == GeometryRetireEpochFromSubmit(0ull + 1ull) - 1ull,
              "首次提交后的阈值为 1+delay（不是 0+delay）");
        Check(10ull + kGeometryRetireEpochDelay == GeometryRetireEpochFromSubmit(10ull),
              "阈值 = 提交计数 + 宽限，单调随提交计数增长");
        Check(GeometryRetireEpochFromSubmit(100ull) > GeometryRetireEpochFromSubmit(99ull),
              "阈值必须严格单调（否则先卸载的反而更晚回收）");
        // 只有「追平」才放行：阈值本身仍是未来时刻，不能立即回收。
        Check(!GeometryRetireEpochProven(GeometryRetireEpochFromSubmit(10ull), 10ull),
              "刚登记（水印 == 提交计数）⇒ 未追平，绝不能立即回收");
        Check(GeometryRetireEpochProven(GeometryRetireEpochFromSubmit(10ull),
                                        10ull + kGeometryRetireEpochDelay),
              "宽限走完 ⇒ 追平放行");
    }

    /**
     * R5-c：没有提交时钟源时，注册器必须退回无界（UINT64_MAX），并让水印读到 0。
     *
     * 这两条是「未装配时钟 ⇒ 旧行为」的全部可观测面：`BeginRetire` 不带凭据、
     * 泵看不到水印 ⇒ 记录只能等关闭静默点。
     */
    void TestRetireClockDefaultsToUnbounded()
    {
        GeometryAssetRegistry registry;

        registry.SetGPURetireOpen(true);
        registry.OpenGeometryUnloadGate();

        Check(nullptr == registry.GetRetireClockQueue(), "默认没有时钟源");
        Check(0ull == registry.GetProvenCompletedEpoch(),
              "未绑定队列 ⇒ 水印报 0（不是「已全部完成」）");

        const int geo_live   = CountedGeometry::live;
        const int asset_live = CountedAsset::live;

        CountedAsset *asset = new CountedAsset(&registry);
        Geometry     *geo   = new CountedGeometry("clock-default");

        geo->SetGeometryID(9u);
        Check(asset->CommitGeometry(geo), "先提交负载");
        Check(geo->MarkGeometryActive(), "发布过才可退休");

        Check(registry.BeginRetire(asset, "test-clock-default"), "受理成功");
        Check(1 == registry.GetRetiringCount(), "留下一条记录");

        Check(UINT64_MAX == registry.GetRetiringRecords()[0].ready_epoch,
              "没有时钟 ⇒ 阈值必须是 UINT64_MAX（绝不能凭空造一个 0 或帧计数）");
        Check(!GeometryRetireEpochProven(registry.GetRetiringRecords()[0].ready_epoch,
                                        registry.GetProvenCompletedEpoch()),
              "自洽：无时钟的记录不可能被运行期凭据放行");

        // 记录必然挂住（无注册表可问），这里只关心它不会被「水印 0」误放行。
        Check(0 == registry.PumpGeometryRetirement(), "无凭据 ⇒ 不出表");
        Check(1 == registry.GetRetiringCount(), "记录留在表里等关闭静默点");

        GeometryAssetRegistryTestAccess::Clear(registry);

        Check(asset_live + 1 == CountedAsset::live && geo_live + 1 == CountedGeometry::live,
              "全程没有无证据销毁");

        AnsiString registry_src;
        AnsiString retirement_hdr_src;

        if(!ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryAssetRegistry.cpp"), registry_src)
           || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/GeometryRetirement.h"), retirement_hdr_src))
        {
            Check(false, "注册器/退休头文件必须可读（从仓库根运行本测试）");
            return;
        }

        Check(SegmentContains(registry_src, "if(retire_clock_queue)", "record.SetBit(RB_POOL_RELEASED_ALL)",
                              "GeometryRetireEpochFromSubmit(retire_clock_queue->GetSubmitCount())"),
              "有界阈值必须由「引用归零时的提交数」经唯一算法推出（GeometryRetireEpochFromSubmit）");
        Check(ContainsToken(retirement_hdr_src, "return (submit_serial > 0ull) ? (submit_serial + kGeometryRetireEpochDelay) : UINT64_MAX;"),
              "阈值算法必须把 0（未注册环/从未提交）退回 UINT64_MAX，不得造出 0+delay 的假凭据");
        Check(!ContainsToken(registry_src, "GetRenderSubmissionSerial"),
              "禁止用帧计数当凭据（R3-G：帧计数在录制尾推进，先于提交）");
        Check(SegmentContains(registry_src, "int GeometryAssetRegistry::PumpGeometryRetirement",
                              "for(int i=retiring.GetCount()",
                              "const uint64_t proven_completed_epoch = IsBoundedRetireEvidenceActive() ? GetProvenCompletedEpoch() : 0ull;"),
              "水印必须每轮取一次并在循环外取（同轮所有记录看到同一个视图）");
        // S1：采信水印的前提是「门禁已解除 && 时钟已绑定」，两者齐备才可采信；生产路径恒不采信。
        Check(SegmentContains(registry_src, "int GeometryAssetRegistry::PumpGeometryRetirement",
                              "for(int i=retiring.GetCount();",
                              "IsBoundedRetireEvidenceActive()"),
              "运行期水印必须被单一可测判据门住（S1 fail-closed：证据未成立时喂 0）");
        Check(!ContainsToken(registry_src, "const uint64_t proven_completed_epoch = GetProvenCompletedEpoch();"),
              "禁止回到「无条件读水印」的旧写法");
    }

    /**
     * R5-c3：模板与几何的退休顺序不变式。
     *
     * 事实链（都是源码锚点，不靠推理）：
     * 1. 模板部件行把 `geometry_id` 烘进 VRAM（`ModelPartRow.geometry_id`），
     *    持有者只有「模板登记」本身 —— `PrimitiveAsset` 里是裸 `Geometry*` / 非拥有句柄。
     * 2. 所以模板必须先注销成功，才能放手几何资产；反过来（先放几何）会让部件行
     *    在有界退休回收后指向别人的 MeshDrawParams = 别名破坏。
     * 3. 两边阈值同源同宽限（`GetSubmitCount` / `GetGraphicsSubmitSerial` + 3），
     *    而几何退休发生在模板注销**之后**，于是 `T_geo >= T_part`：
     *    部件行永远不晚于几何行被回收。
     */
    void TestTemplateOutlivesGeometryOrdering()
    {
        AnsiString instance_src, builder_src, manager_src, material_src;
        AnsiString reg_hdr, reg_src, ctx_src;

        if(!ReadSource(OS_TEXT("src/ecs/support/assembly/StaticMeshModelInstance.cpp"),instance_src)
           || !ReadSource(OS_TEXT("src/ecs/support/material/ModelTemplateBuilder.cpp"),builder_src)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/ModelTemplateManager.cpp"),manager_src)
           || !ReadSource(OS_TEXT("src/ecs/support/material/ModelTemplateMaterialTable.cpp"),material_src)
           || !ReadSource(OS_TEXT("inc/hgl/scene/module/GlobalSSBOBufferRegistry.h"),reg_hdr)
           || !ReadSource(OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"),reg_src)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"),ctx_src))
        {
            Check(false,"R5-c3 相关源文件必须可读（从仓库根运行本测试）");
            return;
        }

        // ① 模板先注销：`DestroyMultiMaterialModelTemplate` 必须早于 `owned_assets.Clear()`。
        Check(OrderedBefore(instance_src,"DestroyMultiMaterialModelTemplate(registry, world, model_template_id, model_template_handle)",
                            "owned_assets.Clear();"),
              "必须先注销模板再放手几何资产（反了就只剩部件行指着的行号）");

        // ② 注销失败 ⇒ 保活：失败分支不得落到 Clear；
        //    析构期没有下一次重试 ⇒ 必须把责任移交管理侧（c45b）。
        Check(SegmentContains(instance_src,"if (!DestroyMultiMaterialModelTemplate(registry, world, model_template_id, model_template_handle))",
                              "owned_assets.Clear();","return false;")
           && SegmentContains(instance_src,"if (!DestroyMultiMaterialModelTemplate(registry, world, model_template_id, model_template_handle))",
                              "owned_assets.Clear();","HandoffRetireOnOwnerLoss("),
              "模板注销失败必须保活几何资产（O1=leak_and_report）；析构期必须移交管理侧");

        // ③ 两边阈值同源：模板侧用 GetGraphicsSubmitSerial + 固定延迟，几何侧用提交计数 + 同量级延迟。
        Check(ContainsToken(material_src,"GetGraphicsSubmitSerial()"),
              "模板注销的阈值必须取图形提交序号（禁止帧计数）");
        Check(ContainsToken(material_src,"MaterialTextureConfigurationRetireEpoch("),
              "模板注销必须走统一阈值换算（带固定宽限且无凭据时 fail-closed）");
        Check(ContainsToken(manager_src,"ReleaseDeferred(first + p, ready_epoch, owner)"),
              "模板部件行必须走延迟回收（由调用方给阈值与 owner 域）");

        // ④ 模板池/部件行只能在自己的 owner 域里收：world 级 collector 不得跨域收走别处的行。
        //    rh7-template-retire 起回收水位线改成「已证明完成」凭据（不再只在静默态用
        //    UINT64_MAX 清场），故此处钉的是同源 owner + 凭据水位线两个 token。
        Check(SegmentContains(material_src,"auto *pool = registry->GetPool(scene::GlobalSSBOType::ModelTemplatePool)",
                              "single_primitive_cache",
                              "CollectRecyclable(completed, nullptr, render_data->GetWorldIdentity())"),
              "模板行回收必须限定在 world 身份域内");
        Check(ContainsToken(material_src,"render_data->GetProvenCompletedSerial()"),
              "有界退休泵只认已证明完成水位线（禁止帧计数/提交计数当凭据）");
        Check(ContainsToken(material_src,"if (completed != 0ull)"),
              "无凭据（水位线 0）时必须一行都不收，不得退化为立即回收");

        // ⑤ 部件行写入点必须能从几何句柄拿到行号（有界退休后行号会被复用，写入点不得缓存旧值）。
        Check(ContainsToken(builder_src,"row.geometry_id = info.geometry_id;"),
              "模板构建按几何当前行号写部件行");

        // ⑥ rh7-geometry-retire：R5-c3 从「调用顺序默契」升级为「依赖图事实」。
        //    图必须绑到 SSBO 注册表，且紧跟另两张表的绑定 —— 晚绑会让那段时间构建的
        //    模板漏登记出边，几何在模板在世时就能被退休掉（正是本节点要堵的洞）。
        Check(ContainsToken(ctx_src,"global_ssbo_registry->SetDependencyGraph(&resource_dependency_graph_);"),
              "SSBO 注册表必须接入同一张跨域依赖图");
        Check(OrderedBefore(ctx_src,"primitive_asset_registry_.SetDependencyGraph(&resource_dependency_graph_);",
                            "global_ssbo_registry->SetDependencyGraph(&resource_dependency_graph_);"),
              "注册表的图绑定必须紧跟另两张表（中间不得插入构建模板的代码）");

        // ⑦ 两条多材质入口都要在发布成功之后登记出边（发布前失败的回滚不经过身份收口）。
        Check(ContainsToken(builder_src,"BindModelTemplateGeometry(template_id, geometry_handle)"),
              "单图元入口必须登记 模板→几何 出边");
        Check(ContainsToken(builder_src,"BindModelTemplateGeometry(template_id, parts[p].geometry_handle)"),
              "多材质入口必须逐部件登记 模板→几何 出边");
        Check(OrderedBefore(builder_src,"if (!mat_table->RegisterBinding(binding))",
                            "BindModelTemplateGeometry(template_id, parts[p].geometry_handle)"),
              "出边登记必须排在绑定发布成功之后");

        // ⑧ 摘边只有两个时机，且都必须排在「身份/域还活着」的那一刻之前：
        //    a) 单点失效 `InvalidateModelTemplateIdentity` 内，先摘边后 Release ——
        //       否则依赖图按 dependent 身份已查不到边，几何被幽灵边永久 pin 住；
        //    b) 拆池/析构兜底，先摘净后 CloseDomain/InvalidateAll —— 关域之后身份不可核对。
        Check(OrderedBefore(reg_hdr,"RemoveModelTemplateGeometryEdges(handle);",
                            "model_template_slots.Release(handle)"),
              "模板身份失效必须先摘出边再归还槽位（同点成立）");
        Check(OrderedBefore(reg_src,"RemoveAllModelTemplateGeometryEdges();",
                            "model_template_slots.CloseDomain();"),
              "析构兜底必须在关域之前摘净出边");
        Check(ContainsToken(reg_src,"dependency_graph->RemoveAllAsDependent(ResourceRef::Of(handle), &stale_leases)"),
              "摘边必须按 dependent 身份整体摘（覆盖 ReleaseID 与延迟退休两条归还路径）");

        // ⑨ 原因字面量参与 `Register` 的幂等键：改掉它不会编译失败，只会让边的去重
        //    与按 reason 精确移除的用法失配，因此必须钉住。
        Check(ContainsToken(reg_src,"kModelTemplateGeometryReason[] = \"template.geometry\";"),
              "模板→几何出边的 reason 字面量必须稳定");
    }

    void TestRetirementGateSourceContract()
    {
        AnsiString retire_src, registry_src, ctx_src;

        if(!ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryRetirement.cpp"),retire_src)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryAssetRegistry.cpp"),registry_src)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"),ctx_src))
        {
            Check(false,"三个源文件必须可读（从仓库根运行本测试）");
            return;
        }

        Check(ContainsToken(retire_src,"if (!record.HoldsPoolResources())   return GeometryRetireGate::Ready;"),
              "⓪ 的第一条判据必须是「没有池资源就放行」，否则收尾会被自己的闸门锁死");
        Check(ContainsToken(retire_src,"if (!record.payload.HasPoolResources()) return GeometryRetireGate::Ready;"),
              "⓪ 还必须按「内容口径」放行空载荷：HoldsPoolResources() 只说进度，没说过行的记录不该被池判死");
        Check(OrderedBefore(retire_src,"if (!record.payload.HasPoolResources())",
                            "return GeometryRetireGate::PoolMissing;"),
              "内容口径的放行必须排在 PoolMissing 结论之前，否则空载荷又会掉回挂住分支");
        Check(OrderedBefore(retire_src,"return GeometryRetireGate::PoolMissing;",
                            "return GeometryRetireGate::PoolStale;"),
              "注册表缺失/换代要排在可恢复结论之前（越靠前越永久）");
        Check(ContainsToken(retire_src,"const bool silent = !record.pool->AreAdmissionsOpen() && record.pool->IsGPURetireOpen();"),
              "⓪ 的静默凭据必须成对（准入已关 + 退休已开）：单看退休位等于没证据 = F1 的老路");
        // R5-c 把 Ready 出口从一个变成两个（关闭静默 / 运行期水印），因此判据要分别钉：
        // ① 关闭静默凭据先命中；② 运行期凭据必须排在它之后；③ 两者都不成立 ⇒ 可恢复阻塞，
        //    且它是函数的最终出口（不存在第四条隐式放行路径）。
        Check(OrderedBefore(retire_src,"const bool silent","GeometryRetireEpochProven("),
              "运行期凭据必须排在关闭静默凭据之后（关闭期先命中，无需依赖水印）");
        Check(SegmentContains(retire_src,"GeometryRetireEpochProven(","}",
                              "return GeometryRetireGate::PoolRetireClosed;"),
              "两条证据都不成立 ⇒ 必须落到 PoolRetireClosed（可恢复阻塞），不得静默放行");
        Check(!ContainsToken(retire_src,"if (!record.pool->IsGPURetireOpen())"),
              "禁止退回「只看退休位」的单证据形式");
        Check(OrderedBefore(retire_src,"const GeometryRetireGate gate = GeometryRetireProbeGate(record, proven_completed_epoch);",
                            "if (!GeometryRetireClearBaseRow(record))"),
              "⓪ 必须发生在任何一次池写操作之前");
        Check(SegmentContains(retire_src,"if (GeometryRetireGate::Ready != gate)","const uint32_t before",
                              "return false;"),
              "⓪ 不过 ⇒ 直接返回，不得进入①~④");

        Check(OrderedBefore(registry_src,"const bool progressed = GeometryRetireAdvance(record,&gate,proven_completed_epoch);",
                            "if(GeometryRetireIsComplete(record))"),
              "泵要先推进再判断出表，并按闸门结论分桶记账");
        Check(ContainsToken(registry_src,"++retire_block_retire;"),"可恢复阻塞单独记账");
        Check(ContainsToken(registry_src,"++retire_block_pool;"),"永久挂住单独记账");
        Check(OrderedBefore(registry_src,"PumpGeometryRetirement();","SealOutstandingRetirements("),
              "Clear 必须先尽力排空，再封缄残留（反了会把还能归还的记录也封死）");

        // 关闭阶段的顺序：先开注册表退休位 → 推平几何记录 → 才回收 pin 住的行。
        Check(OrderedBefore(ctx_src,"global_ssbo_registry->SetGPURetireOpen(true);",
                            "geometry_asset_registry_.PumpGeometryRetirement();"),
              "注册表退休位必须在推记录之前开，否则 ⓪ 会把记录全拦住");
        Check(OrderedBefore(ctx_src,"geometry_asset_registry_.PumpGeometryRetirement();",
                            "global_ssbo_registry->CollectRetiredRowPools(UINT64_MAX)"),
              "几何退休记录必须在收行池之前推平（行号先还，池才收得干净）");
    }

    /// 只为构造析构真正要判定的现场（状态/行号/代），不做任何池调用。
    class DispositionGeometry : public Geometry
    {
    public:

        explicit DispositionGeometry(const char *name)
            :Geometry(AnsiString(name),nullptr)
        {}

        void SetState(GeometryState state)          { geometry_state = state; }
        void SetOwnerGeneration(uint64_t gen)       { owner_generation = gen; }

        void SetResidue(const uint32_t gid,const uint32_t meshlet,const uint32_t cluster,
                        const uint32_t group,const uint32_t member,const uint32_t leaf)
        {
            geometry_id        = gid;
            meshlet_count      = meshlet;
            cluster_count      = cluster;
            cluster_group_count  = group;
            cluster_member_count = member;
            cluster_leaf_count   = leaf;
        }

        void SetOffsetsOnly()
        {
            cluster_meta_offset      = 9u;
            cluster_leaf_id_offset   = 10u;
            meshlet_descriptor_offset= 11u;
            meshlet_vertex_offset    = 12u;
        }

        /// 只留 meshlet 的顶点/三角形计数（meshlet_count 保持 0）：正常装配下不可达，
        /// 专门用来验证判定不依赖「计数一定等于 meshlet_count」这条无断言的不变量。
        void SetMeshletExtentResidue(const uint32_t vertex,const uint32_t triangle)
        {
            geometry_id           = 0u;
            meshlet_count         = 0u;
            meshlet_vertex_count  = vertex;
            meshlet_triangle_count= triangle;
        }
    };

    /**
     * 17：析构处置（批次 R4-d）。
     *
     * `GlobalSSBOBufferRegistry` 的构造口是 private（friend `GraphModuleManager`）且行池要真
     * VkBuffer，所以无设备环境可执行的部分只有「池指针为空」这一族判据 + 内容口径的残留判定；
     * 「代不匹配」「运行时删除活动几何体 ⇒ 转 pin」由下面的源码契约钉住（与
     * `TestGlobalSSBORowRange` 的 B/C 分层同一手法）。
     */
    void TestDestructorDispositionWithoutPool()
    {
        {
            DispositionGeometry geo("dtor-new");

            Check(!geo.HasPoolResourceResidue(),"新建对象没有池残留");
            Check(GeometryDtorDisposition::NothingToRelease == geo.ResolveDestructorDisposition(),
                  "从未注册（池指针为空）⇒ 处置只能是 NothingToRelease");
        }

        // 池指针为空 ⇒ 任何状态、任何行号现场都不得进入归还/pin 分支（析构不得越界调用池）。
        const GeometryState states[] =
        {
            GeometryState::Unpublished,
            GeometryState::Active,
            GeometryState::Closing,
            GeometryState::Retired,
        };

        for(const GeometryState &state : states)
        {
            DispositionGeometry geo("dtor-no-pool");

            geo.SetResidue(7u,3u,2u,2u,2u,2u);
            geo.SetOwnerGeneration(1234ull);
            geo.SetState(state);

            Check(geo.HasPoolResourceResidue(),"行号非零 ⇒ 判定为有残留（与状态无关）");
            Check(GeometryDtorDisposition::NothingToRelease == geo.ResolveDestructorDisposition(),
                  "无池时四种状态一律 NothingToRelease，析构不得触碰任何池");
        }   // 此处析构必须安全（没有池，也没有崩溃）

        // 残留判定按**内容**口径：只有偏移、计数全 0 ⇒ 没拿过任何行，不算残留。
        {
            DispositionGeometry geo("dtor-offsets-only");

            geo.SetOffsetsOnly();
            Check(!geo.HasPoolResourceResidue(),"仅有偏移残留不算池资源（口径与载荷一致）");
        }

        // 任一来源的行号都要能被发现（漏一种就是「已归还」假绿）。
        struct Case { const uint32_t gid,ml,cl,gr,mb,lf; };
        const Case cases[] =
        {
            { 5u,0u,0u,0u,0u,0u },{ 0u,4u,0u,0u,0u,0u },{ 0u,0u,1u,0u,0u,0u },
            { 0u,0u,0u,1u,0u,0u },{ 0u,0u,0u,0u,1u,0u },{ 0u,0u,0u,0u,0u,1u },
        };

        for(const Case &c : cases)
        {
            DispositionGeometry geo("dtor-residue");

            geo.SetResidue(c.gid,c.ml,c.cl,c.gr,c.mb,c.lf);
            Check(geo.HasPoolResourceResidue(),"每类池资源（geometry_id/Meshlet/Cluster 四段）都能被检出");
        }

        // meshlet 的两段**长度**计数（顶点/三角形）也必须能单独触发判定。
        {
            DispositionGeometry geo("dtor-meshlet-extent");

            geo.SetMeshletExtentResidue(3u,0u);
            Check(geo.HasPoolResourceResidue(),"只有 meshlet 顶点计数 ⇒ 仍算持有池资源");

            geo.SetMeshletExtentResidue(0u,3u);
            Check(geo.HasPoolResourceResidue(),"只有 meshlet 三角形计数 ⇒ 仍算持有池资源");
        }

        // 载荷口径与 Geometry 口径必须一致：同为「任一计数非 0」。
        {
            GeometryRetirePayload payload{};

            Check(!payload.HasPoolResources(),"默认构造的载荷不持有任何池资源");

            payload.meshlet_descriptor_count = 2u;
            Check(payload.HasPoolResources(),"meshlet 描述符计数纳入判定");

            GeometryRetirePayload bounds{};
            bounds.meshlet_bounds_count = 2u;
            Check(bounds.HasPoolResources(),"meshlet 包围盒计数纳入判定");

            GeometryRetirePayload vertex{};
            vertex.meshlet_vertex_count = 2u;
            Check(vertex.HasPoolResources(),"meshlet 顶点计数纳入判定");

            GeometryRetirePayload triangle{};
            triangle.meshlet_triangle_count = 2u;
            Check(triangle.HasPoolResources(),"meshlet 三角形计数纳入判定");
        }
    }

    /**
     * 18：S2 —— 行号对外只有「已发布」一种口径（不变量 I1）。
     *
     * 这不是给某个调用点写的单测，而是把 I1 钉成**结构性**保证：
     * · 未发布（Unpublished）时对象内可以暂时持有注册期取得的行号（归还责任在它身上），
     *   但对外口 `GetPublishedGeometryID()` 必须是 0 ⇒ 缓存侧不可能缓存到未见过的行号；
     * · 走到 Active 后两者一致；
     * · 退休一经移交（`DetachRetirePayload` 交空）⇒ 对象两个口径都是 0，状态已是 Closing，
     *   消费者不可能拿着旧行号继续寻址。
     */
    void TestPublishedGeometryIDOnlyForActive()
    {
        {
            DispositionGeometry geo("published-unpublished");

            geo.SetResidue(42u,0u,0u,0u,0u,0u);

            Check(42u == geo.GetGeometryID(),"对象内仍持有注册期取得的行号（归还责任在它身上）");
            Check(0u == geo.GetPublishedGeometryID(),
                  "未发布 ⇒ 对外口径必须是 0（模板行/快照/命令表拿不到该行号）");

            Check(geo.MarkGeometryActive(),"Unpublished → Active 是唯一发布转换");

            Check(42u == geo.GetGeometryID() && 42u == geo.GetPublishedGeometryID(),
                  "发布后两个口径一致：这条行号才允许被缓存");
        }

        // 退休移交：行号在所有权分界点就被清 0，状态随之进入 Closing。
        {
            DispositionGeometry geo("published-retire");
            GeometryRetirePayload payload{};

            geo.SetResidue(42u,3u,0u,0u,0u,0u);
            Check(geo.MarkGeometryActive(),"先发布");

            Check(geo.DetachRetirePayload(payload),"Active 移交受理");

            Check(0u == geo.GetGeometryID() && 0u == geo.GetPublishedGeometryID(),
                  "移交后对象不再持有行号，两个口径都必须是 0（防用旧行号继续寻址）");
            Check(42u == payload.geometry_id,"行号随载荷交给退休记录，归还责任唯一");
        }

        // 从未注册的新对象：两个口径都是 0（0 = 无几何，不是「行 0」）。
        {
            DispositionGeometry geo("published-fresh");

            Check(0u == geo.GetGeometryID() && 0u == geo.GetPublishedGeometryID(),
                  "新对象未注册 ⇒ 两个口径都是 0");
        }
    }

    /**
     * 18 的 C 层：把所有**跨帧/进 GPU** 的行号读取口钉在 `GetPublishedGeometryID()` 上。
     *
     * 判据不是「函数存在」，而是「谁允许把行号带出对象」：任何一处回退成 `GetGeometryID()`
     * 都会让 I1 重新退化为惯例，所以这里逐个消费者做源码契约。
     */
    void TestPublishedGeometryIDConsumerContract()
    {
        AnsiString geo_src, geo_hdr, tpl_mgr, tpl_builder, line_src, sline_src,
                   prim_src, geom_data_src, geom_data_hdr, collect_internal;

        if(!ReadSource(OS_TEXT("src/Scene/geo/VKGeometry.cpp"),geo_src)
           || !ReadSource(OS_TEXT("inc/hgl/scene/geo/VKGeometry.h"),geo_hdr)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/ModelTemplateManager.cpp"),tpl_mgr)
           || !ReadSource(OS_TEXT("src/ecs/support/material/ModelTemplateBuilder.cpp"),tpl_builder)
           || !ReadSource(OS_TEXT("src/ecs/support/line/LineRenderPipeline.cpp"),line_src)
           || !ReadSource(OS_TEXT("src/ecs/support/line/SimpleLineRenderPipeline.cpp"),sline_src)
           || !ReadSource(OS_TEXT("src/Scene/mesh/Primitive.cpp"),prim_src)
           || !ReadSource(OS_TEXT("src/ecs/components/GeometryData.cpp"),geom_data_src)
           || !ReadSource(OS_TEXT("inc/hgl/ecs/components/GeometryData.h"),geom_data_hdr)
           || !ReadSource(OS_TEXT("src/ecs/systems/render/collect/RenderCollectInternal.cpp"),collect_internal))
        {
            Check(false,"相关源文件必须可读（从仓库根运行本测试）");
            return;
        }

        // ── 闸门本体：只对 Unpublished 归零（不能顺手把 Closing 也归零，那会掩盖交空事实） ──
        Check(SegmentContains(geo_hdr,"uint32_t            GetPublishedGeometryID() const",
                              "uint32_t            GetMeshletOffset() const",
                              "GeometryState::Unpublished == geometry_state ? 0u : geometry_id"),
              "发布闸门的判据只能是 Unpublished（Active 返回真行号；Closing 由交空自然为 0）");

        // ── 五个持久消费者必须走发布口径 ──
        Check(SegmentContains(tpl_mgr,"ModelPartRow row;","row.material_id = 0u;",
                              "GetPublishedGeometryID()"),
              "模板行（跨帧 + 进 GPU）必须走发布口径");
        Check(ContainsToken(tpl_builder,"const uint32_t geometry_id = geo->GetPublishedGeometryID();")
              && ContainsToken(tpl_builder,"const uint32_t geo_id = geo ? geo->GetPublishedGeometryID() : 0u;"),
              "模板构建的两处行号来源必须走发布口径");
        Check(SegmentContains(line_src,"ECS:Line:MeshDrawCommands","if (pool && geometry_id != 0)",
                              "GetPublishedGeometryID()"),
              "线管线间接命令（GPU 常驻 SSBO）必须走发布口径");
        Check(SegmentContains(sline_src,"ECS:SimpleLine:MeshDrawCommands","if (pool && geometry_id != 0)",
                              "GetPublishedGeometryID()"),
              "SimpleLine 间接命令同样必须走发布口径");
        Check(ContainsToken(prim_src,"geom_data_buffer->geometry_id = geom->GetPublishedGeometryID();")
              && ContainsToken(prim_src,"geometry_id = geom->GetPublishedGeometryID();"),
              "4-ID 表写入点（legacy Primitive）必须走发布口径");
        Check(SegmentContains(geom_data_src,"uint32_t GeometryData::GetGeometryID() const",
                              "float GeometryData::GetBoundingRadius() const",
                              "GetPublishedGeometryID()"),
              "组件门面（快照 draw_geometry_id 的唯一来源）必须走发布口径");

        // ── 反向匹配同样按发布口径（否则未发布瞬时行号会被判成「缓存里那个」） ──
        Check(ContainsToken(collect_internal,"geometry->GetPublishedGeometryID() == geometry_id"),
              "几何反查必须与缓存侧同口径");

        // ── I1 的失败侧：每条注册失败出口都必须「先抹号 + 还 range」 ──
        // 直接抹号的 4 条 + 走 Rollback 的 2 条（Cluster 基址行 / MarkGeometryActive）。
        const AnsiString &reg = geo_src;
        Check(ContainsToken(reg,"const bool acquired_geometry_id = geometry_id == 0;"),
              "必须先记住「本次是否新申请」，否则重注册失败会误还别人的行");
        Check(SegmentContains(reg,"if (!meshlet_data.IsValid())","const uint32_t descriptor_count",
                              "pool->ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, geometry_id);")
              && SegmentContains(reg,"if (!meshlet_data.IsValid())","const uint32_t descriptor_count",
                                 "geometry_id = 0;"),
              "畸形 meshlet 数据分支必须抹号");
        Check(SegmentContains(reg,"if (vertex_offset == uint32_t(-1)",
                              "// 阶段 C1：全量 cluster 表",
                              "geometry_id = 0;")
              && SegmentContains(reg,"if (vertex_offset == uint32_t(-1)",
                                 "// 阶段 C1：全量 cluster 表",
                                 "pool->ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, geometry_id);"),
              "Meshlet 段申请失败分支必须抹号");
        Check(OrderedBefore(reg,"void Geometry::RollbackMeshDrawParamsRegistration",
                            "ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, id_to_release)"),
              "Rollback 必须先抹 geometry_id 再归还（反了就留下悬空行号）");
        Check(SegmentContains(reg,"cluster_*_offset 已全部就位","return true;",
                              "RollbackMeshDrawParamsRegistration(pool)"),
              "Cluster 基址行发布失败必须整体回滚成 Unpublished");
        Check(SegmentContains(reg,"发布点：ID 与 8 段行号在位","return true;",
                              "RollbackMeshDrawParamsRegistration(pool)"),
              "MarkGeometryActive 失败必须整体回滚（不允许半发布状态）");
    }

    /**
     * S4：对象寿命与关闭顺序 —— 与"池行被 pin"**分开**证明。
     *
     * S2 审计的结论是：行号由 `ReleaseDeferred(UINT64_MAX)` 钉住（设备域），而
     * `PrimitiveAsset` 里是**非拥有裸 `Geometry*`**（对象域）。两者不是一回事，
     * 因此必须分别给证据：
     *
     * 1. 对象域的保活来自"注册表仍在表里 + 退休闸拒绝销毁"，不是来自行号 pin；
     * 2. 关闭时必须**先**清空 Primitive 绑定表（它持有指向几何注册表的裸指针），
     *    再清空几何注册表 —— 反了就是关闭期的悬垂读。
     */
    void TestObjectLifetimeCloseOrder()
    {
        // ── 行为侧：两个注册表的 Clear 都必须是"退休闸说了算"，不是析构说了算 ──
        {
            GeometryAssetRegistry registry;             // 默认退休位是开的

            registry.SetGPURetireOpen(false);

            const uint32_t refused0 = registry.GetRefusedRetirementCount();

            GeometryAssetRegistryTestAccess::Clear(registry);

            Check(refused0 + 1 == registry.GetRefusedRetirementCount(),
                  "几何注册表：退休闸关闭 ⇒ Clear 必须被拒并记账（析构不是安全机制）");
        }

        {
            using hgl::scene::PrimitiveAssetRegistry;

            PrimitiveAssetRegistry primitives;

            Check(primitives.IsGPURetireOpen(),
                  "Primitive 注册表的退休位默认打开（独立使用时行为不变）");

            primitives.SetGPURetireOpen(false);

            const uint32_t refused0 = primitives.GetRefusedRetirementCount();

            PrimitiveAssetRegistryTestAccess::Clear(primitives);

            Check(refused0 + 1 == primitives.GetRefusedRetirementCount(),
                  "Primitive 注册表：退休闸关闭 ⇒ Clear 必须被拒并记账");
            Check(0 == primitives.GetCount(),
                  "空表被拒也不产生条目（拒绝路径不制造半成品）");

            primitives.SetGPURetireOpen(true);
            PrimitiveAssetRegistryTestAccess::Clear(primitives);

            Check(0 == primitives.GetCount(),
                  "开闸后空表 Clear 正常走完（拒绝不是永久锁死）");
        }

        // ── 源码侧：关闭顺序 = Primitive 绑定表先于几何注册表 ──
        AnsiString ctx_src, prim_src, geo_reg_src;

        if(!ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"),ctx_src)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/PrimitiveAssetRegistry.cpp"),prim_src)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryAssetRegistry.cpp"),geo_reg_src))
        {
            Check(false,"关闭顺序相关源文件必须可读（从仓库根运行本测试）");
            return;
        }

        Check(OrderedBefore(ctx_src,"primitive_asset_registry_.Clear();",
                            "geometry_asset_registry_.Clear();"),
              "必须先清 Primitive 绑定表（它持有裸 Geometry*）再销毁几何句柄");
        Check(OrderedBefore(ctx_src,"primitive_asset_registry_.Clear();",
                            "primitive_asset_registry_.SetSources(nullptr, nullptr);"),
              "清空后必须解除来源绑定（不留可继续装配的入口）");

        // ── 源码侧：两个 Clear 的拒绝点都必须排在第一个 delete 之前 ──
        Check(OrderedBefore(geo_reg_src,"if(!RetireAllowed(\"GeometryAssetRegistry::Clear\"))",
                            "for(GeometryAsset *asset:assets)"),
              "几何注册表：闸门检查必须先于任何 delete");
        // c43b：Clear 改为三态结算（借用中的条目必须连同依赖边保活），
        // 因此判据从「循环体里直接 delete」改为「闸门检查先于结算动作」。
        Check(OrderedBefore(prim_src,"if(!RetireAllowed(\"PrimitiveAssetRegistry::Clear\"))",
                            "SettleEntry(entry, true)"),
              "Primitive 注册表：闸门检查必须先于任何结算/销毁动作");

        // ── 源码侧：Primitive 注册表的 Clear 不得反向驱动几何注册表（不得代为退休） ──
        const char *kPrimClear = "void PrimitiveAssetRegistry::Clear()";

        Check(!SegmentContains(prim_src,kPrimClear,"}//namespace hgl::scene",
                               "BeginRetire(")
              && !SegmentContains(prim_src,kPrimClear,"}//namespace hgl::scene",
                                  "GetGeometry("),
              "Primitive 注册表不持有几何所有权，Clear 里不得调用几何退休/取几何指针");
    }

    // 17 的 C 层：钉住析构 fail-closed 的判据、顺序与「pin 不归还、不写行」的硬约束。
    void TestDestructorFailClosedSourceContract()
    {
        AnsiString geo_src, geo_hdr, reg_hdr, data_src, ctx_src;

        if(!ReadSource(OS_TEXT("src/Scene/geo/VKGeometry.cpp"),geo_src)
           || !ReadSource(OS_TEXT("inc/hgl/scene/geo/VKGeometry.h"),geo_hdr)
           || !ReadSource(OS_TEXT("inc/hgl/scene/module/GlobalSSBOBufferRegistry.h"),reg_hdr)
           || !ReadSource(OS_TEXT("src/Scene/geo/VKGeometryData.cpp"),data_src)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"),ctx_src))
        {
            Check(false,"五个源文件必须可读（从仓库根运行本测试）");
            return;
        }

        // ── 处置入口唯一：析构只做分发，判据集中在 ResolveDestructorDisposition ──
        Check(ContainsToken(geo_src,"const GeometryDtorDisposition disposition = ResolveDestructorDisposition();"),
              "~Geometry() 必须先问处置，不允许在析构里就地拼判据");
        Check(ContainsToken(geo_hdr,"RefusedLivePinned")
              && ContainsToken(geo_hdr,"RefusedStaleGeneration")
              && ContainsToken(geo_hdr,"SkippedRetired"),
              "处置枚举必须包含「拒绝立即归还」「代不匹配」「已退休跳过」三种保守结论");

        // ── 判据顺序：无池 → 代校验 → 状态（代不对时状态也是上一代的） ──
        Check(OrderedBefore(geo_src,"if (nullptr == mesh_draw_params_pool)",
                            "if (0 != owner_generation"),
              "先看池指针，再校验代：空池时不得调用任何注册表接口");
        Check(OrderedBefore(geo_src,"if (0 != owner_generation",
                            "switch (geometry_state)"),
              "代校验必须先于状态判定，否则换代后的脏状态会被当成 Active 处理");

        // ── 静默凭据 = 「已关准入 + 已开退休闸」两位（单看退休位等于没证据 = F1 老路） ──
        Check(SegmentContains(geo_src,"switch (geometry_state)","void Geometry::ReleasePoolRowsNow()",
                              "!mesh_draw_params_pool->AreAdmissionsOpen()"),
              "Active/Closing 的立即归还必须要求准入已关（= 处在关闭流程里）");
        Check(SegmentContains(geo_src,"switch (geometry_state)","void Geometry::ReleasePoolRowsNow()",
                              "IsGPURetireOpen())"),
              "同时要求退休闸已开（= 设备级静默已证明），两位缺一律转 pin");
        Check(SegmentContains(geo_src,"switch (geometry_state)","void Geometry::ReleasePoolRowsNow()",
                              "RefusedLivePinned"),
              "拿不到两位凭据时的结论是转 pin，不是「按现状归还」");

        // ── Retired 绝不重复归还；代不匹配绝不碰池 ──
        Check(SegmentContains(geo_src,"case GeometryState::Retired:","case GeometryState::Active:",
                              "SkippedRetired"),
              "已退休的对象只能跳过归还（同一行号释放两次会命中别人的新行）");
        Check(SegmentContains(geo_src,"case GeometryDtorDisposition::RefusedStaleGeneration:",
                              "geometry_id = 0;","NoteRetireRefusal"),
              "代不匹配要进「拒绝退休」记账，关闭报告才看得见");
        Check(!SegmentContains(geo_src,"case GeometryDtorDisposition::RefusedStaleGeneration:",
                               "geometry_id = 0;","ReleaseID(")
              && !SegmentContains(geo_src,"case GeometryDtorDisposition::RefusedStaleGeneration:",
                                  "geometry_id = 0;","ReleaseRowRange("),
              "代不匹配时一个池调用都不能有（行号已换主人）");

        // ── pin 路径：只挂起、不还行、不写行 ──
        Check(SegmentContains(geo_src,"bool Geometry::PinPoolRowsUntilProven(const char *reason)",
                              "void Geometry::ReleaseClusterTables","ReleaseDeferred(id, UINT64_MAX, gate)"),
              "运行时删除的活动几何体只能按行 ReleaseDeferred(epoch=UINT64_MAX, owner=闸门)");
        Check(!SegmentContains(geo_src,"bool Geometry::PinPoolRowsUntilProven(const char *reason)",
                               "void Geometry::ReleaseClusterTables","ReleaseRowRange(")
              && !SegmentContains(geo_src,"bool Geometry::PinPoolRowsUntilProven(const char *reason)",
                                  "void Geometry::ReleaseClusterTables","ReleaseID("),
              "pin 路径不得出现任何立即归还调用，否则 F1 的洞原样保留");
        Check(!SegmentContains(geo_src,"bool Geometry::PinPoolRowsUntilProven(const char *reason)",
                               "void Geometry::ReleaseClusterTables","RefreshClusterGeometryBaseRow("),
              "pin 路径不能清/写基址行（写行本身也需要静默点），故绕开 ReleaseClusterTables");
        Check(SegmentContains(geo_src,"bool Geometry::PinPoolRowsUntilProven(const char *reason)",
                              "void Geometry::ReleaseClusterTables","nullptr == rows->GetRetireGate()"),
              "闸门指针为空必须按失败处理（owner 传空会被当成另一个回收域 ⇒ 永不回收）");
        Check(ContainsToken(geo_src,"if (!PinPoolRowsUntilProven(\"Geometry::~Geometry(live)\"))"),
              "转 pin 的结果要回报（pin 失败必须报错，不能静默）");
        Check(ContainsToken(reg_hdr,"void NoteRetireRefusal(const char *what) { retire_gate.NoteRetireRefusal(what); }"),
              "注册表要转发闸门记账，析构与池内 pin 共用同一口径");

        // ── 判据成立的前提：Clear() 发生在「关准入 + 开退休闸」之后（顺序倒了运行时就会 pin） ──
        Check(OrderedBefore(ctx_src,"global_ssbo_registry->CloseAdmissions(false);",
                            "geometry_asset_registry_.Clear();"),
              "关闭流程先关准入，再销毁几何体");
        Check(OrderedBefore(ctx_src,"global_ssbo_registry->SetGPURetireOpen(true);",
                            "geometry_asset_registry_.Clear();"),
              "开退休闸（静默已证明）也必须早于几何体销毁，否则关闭期归还判据不成立");

        // ── GeometryData 侧的最小守卫（rhp-buffer-owner 后：IBO 归句柄表，VertexAttribBuffer 仍属 R4-e） ──
        // IBO 的所有者已不是 GeometryData：析构必须经 DestroyIBO() 走「先归还借用、
        // 再请求释放、最后置空观察指针」，不得再就地 delete（那会越过所有者二次销毁）。
        Check(ContainsToken(data_src,"vab = nullptr;"),
              "~GeometryDataPrivateBufferBM() 归还 VertexAttribBuffer 后置空指针（不留二次释放的入口）");
        Check(SegmentContains(data_src,"class GeometryDataPrivateBufferBM","};//class GeometryDataPrivateBufferBM",
                              "ibo=nullptr;"),
              "BM 路径释放 IBO 后必须置空观察指针（不留二次释放的入口）");
        Check(!SegmentContains(data_src,"class GeometryDataPrivateBufferBM","};//class GeometryDataPrivateBufferBM",
                               "delete ibo"),
              "BM 路径不得就地 delete IBO：所有权在 BufferManager 的句柄表里");
        // rhp-buffer-retire：释放结果现在被消费（只有 Released 才置空观察指针），
        // 语句不再以 `);` 收尾，故钉到调用本身而不是整条语句。
        Check(OrderedBefore(data_src,"ibo_borrow.Reset();","buffer_manager->ReleaseIBO(ibo_handle)"),
              "必须先归还借用再请求释放，否则只能拿到 DeferredUses（观察指针会被当成已销毁）");
        Check(ContainsToken(data_src,"void DestroyIBO() override"),
              "释放入口必须是可被各所有权路径覆写的 DestroyIBO()，而不是基类里的无条件 delete");
    }

    // 修1.2 源码契约：闸门与 pin 位必须是指定初始化的原子量，且不得退回普通字段。
    // 并发场景（引用归零线程 vs 主线程关闸）在单测里造不出来，故钉声明形式 + 一次性
    // 告警的 exchange 写法；行为侧的「计数不丢」由 TestSubmissionTracker 场景 24 覆盖。
    void TestAdmissionGateAtomicitySourceContract()
    {
        AnsiString gate_hdr, reg_hdr, registry_src;

        if(!ReadSource(OS_TEXT("inc/hgl/core/AssetAdmissionGate.h"),gate_hdr)
           || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/GeometryAssetRegistry.h"),reg_hdr)
           || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryAssetRegistry.cpp"),registry_src))
        {
            Check(false,"闸门头文件/注册表头文件/注册表实现必须可读（从仓库根运行本测试）");
            return;
        }

        // ── 混入闸门：五个字段全部原子化，且必须显式初值 ──
        Check(ContainsToken(gate_hdr,"#include <hgl/sync/Atomic.h>"),
              "闸门必须自带原子设施（不得靠调用方的 include 顺序侥幸成立）");
        Check(ContainsToken(gate_hdr,"hgl::atom_bool    admissions_open_     {true};")
              && ContainsToken(gate_hdr,"hgl::atom_bool    gpu_retire_open_     {true};"),
              "两个闸位必须是 atom_bool 且默认开（默认关会让整棵资源树拒绝工作）");
        Check(ContainsToken(gate_hdr,"hgl::atom_uint32  refused_admissions_  {0};")
              && ContainsToken(gate_hdr,"hgl::atom_uint32  refused_retirements_ {0};"),
              "两个拒绝计数必须是 atom_uint32（非主线程递增，普通计数会丢）");

        // 退回到普通 bool/uint32_t 一定带 "= true/false/0;" 初值，成员区里没有它就没退路。
        Check(!SegmentContains(gate_hdr,"protected:","}//namespace hgl::render","= true;")
              && !SegmentContains(gate_hdr,"protected:","}//namespace hgl::render","= false;")
              && !SegmentContains(gate_hdr,"protected:","}//namespace hgl::render","= 0;"),
              "成员区不得出现普通初值写法（对齐方式会变，初值写法不会）");

        // ── 日志参数必须先取标量：把 hgl::atom 直接塞进 varargs 是 UB ──
        Check(ContainsToken(gate_hdr,"const uint32_t total = static_cast<uint32_t>(++refused_admissions_);"),
              "计数要先落成 uint32_t 再进格式化日志");
        Check(ContainsToken(gate_hdr,"if(refusal_logged_.exchange(true))"),
              "一次性告警要靠 exchange（读后写在并发下会两边都告警）");

        // ── R4-e pin 位：同样会被非主线程读到 ──
        Check(ContainsToken(reg_hdr,"hgl::atom_bool   geometry_unload_gate_open {false};")
              && ContainsToken(reg_hdr,"hgl::atom_uint32 refuse_single_unload      {0};")
              && ContainsToken(reg_hdr,"hgl::atom_bool   single_unload_warned      {false};"),
              "pin 模式的三位必须是原子量（默认拒绝 + 零计数 + 未告警）");
        Check(!ContainsToken(reg_hdr,"return !geometry_unload_gate_open;}")
              && !ContainsToken(reg_hdr,"return (int)refuse_single_unload;"),
              "读取必须显式 .load()，不能留隐式转换的旧写法");

        Check(ContainsToken(registry_src,"if(!single_unload_warned.exchange(true))"),
              "pin 拒绝的一次性告警同样走 exchange");
    }

    /**
     * 修1.3 / 2.6 源码契约：
     * 1.3 —— closed 只能在 state_lock 之内读（锁外预判会与关闭竞态到已销毁的互斥量）；
     * 2.6 —— AbandonSubmission 的回退扫描只改判「Reserved 且槽位一致」的记录。
     */
    void TestSubmissionTrackerCloseGuardSourceContract()
    {
        AnsiString trk_src;

        if(!ReadSource(OS_TEXT("src/Render/Vulkan/VKSubmissionTracker.cpp"),trk_src))
        {
            Check(false,"VKSubmissionTracker.cpp 必须可读（从仓库根运行本测试）");
            return;
        }

        // ── 修1.3：AcquireEvidence 里 closed 的读取必须落在加锁之后 ──
        // 加锁行在函数开头，只要 closed 不再出现在加锁前的那段条件里，判定必然在锁内。
        Check(OrderedBefore(trk_src,"bool SubmissionTracker::AcquireEvidence","MutexLock lock(&state_lock);")
              && SegmentContains(trk_src,"bool SubmissionTracker::AcquireEvidence",
                                 "if(token.device_generation","if(closed)"),
              "closed 必须在加锁后判定（锁外预判会竞态到已销毁的互斥量）");
        Check(!ContainsToken(trk_src,"out==nullptr || closed || not token.IsValid()"),
              "不得保留把 closed 放进加锁前条件的旧写法");

        // ── 2.6：回退扫描必须同时校验状态与槽位 ──
        Check(SegmentContains(trk_src,"void SubmissionTracker::AbandonSubmission",
                              "bool SubmissionTracker::AcquireEvidence",
                              "record.state==SubmissionRecordState::Reserved && record.token.fence_index==slot"),
              "回退扫描只能处置仍为 Reserved 且槽位一致的记录（在飞提交改判会让 CanClose 误放行）");
    }

    /**
     * 修2.7 源码契约（rh-p1c-failfast 改写）：注销站点唯一 —— 只在关闭流程的终态出口，
     * 由 registered 位驱动；析构不再兜底注销，改为**快速失败**。
     *
     * 旧写法是两个上下文各留一条「析构里按位兜底注销」，与 §4.4「依赖树显式销毁，
     * 不靠 C++ 析构兜底」相悖：兜底会把「没走完关闭流程就被销毁」这件事故静默抹平
     * （设备表里指针确实摘掉了，但资源退休与域关闭都没做），而它本身还要解引用
     * **非拥有**的 `device` 裸指针 —— 设备完全可能已经先于本对象销毁。
     * 现在的契约是：终态出口负责注销；析构发现没到终态就记 fatal 并 `abort()`，
     * 把违约变成响亮且不可忽略的证据。断言同时钉住「兜底不得复活」（负向断言）。
     */
    void TestCloseContributorSymmetrySourceContract()
    {
        AnsiString gc_src, gc_hdr, ecs_src, ecs_hdr;

        if(!ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"),gc_src)
           || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/GraphicsContext.h"),gc_hdr)
           || !ReadSource(OS_TEXT("src/ecs/render/vulkan/Context.cpp"),ecs_src)
           || !ReadSource(OS_TEXT("inc/hgl/ecs/render/vulkan/Context.h"),ecs_hdr))
        {
            Check(false,"GraphicsContext 与 ECSContext 的源/头必须可读（从仓库根运行本测试）");
            return;
        }

        // ── 有状态位可用（不是靠 device 指针是否为空来猜注册状态） ──
        Check(ContainsToken(gc_hdr,"bool close_contributor_registered_ = false;"),
              "GraphicsContext 必须有 close_contributor_registered_ 位");
        Check(ContainsToken(ecs_hdr,"bool close_contributor_registered_ = false;"),
              "ECSContext 必须有 close_contributor_registered_ 位");
        Check(ContainsToken(gc_hdr,"非拥有"),
              "头文件必须写明 device 的非拥有契约（决定析构能否安全解引用设备）");

        // ── 注册即置位 ──
        Check(SegmentContains(gc_src,"device->RegisterCloseContributor(this);",
                              "void GraphicsContext::StopAsyncProducers()",
                              "close_contributor_registered_ = true;"),
              "RegisterCloseContributor 之后必须置位，否则终态出口永远不会注销");
        Check(SegmentContains(ecs_src,"device->RegisterCloseContributor(this);",
                              "::hgl::render::vulkan::DeviceCloseReport ECSContext::Close",
                              "close_contributor_registered_ = true;"),
              "ECSContext 同样必须注册即置位，两个上下文口径一致");

        // ── 注销只发生在关闭终态出口，且按位判定后清位 ──
        Check(SegmentContains(gc_src,"::hgl::render::vulkan::DeviceCloseReport GraphicsContext::Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy)",
                              "void GraphicsContext::Shutdown()",
                              "if (close_contributor_registered_)")
               && SegmentContains(gc_src,"::hgl::render::vulkan::DeviceCloseReport GraphicsContext::Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy)",
                                  "void GraphicsContext::Shutdown()",
                                  "device->UnregisterCloseContributor(this);")
               && SegmentContains(gc_src,"::hgl::render::vulkan::DeviceCloseReport GraphicsContext::Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy)",
                                  "void GraphicsContext::Shutdown()",
                                  "close_contributor_registered_ = false;"),
              "GraphicsContext::Close 终态出口必须按位注销并清位（否则重复注销掩盖真实状态）");
        Check(SegmentContains(ecs_src,"::hgl::render::vulkan::DeviceCloseReport ECSContext::Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy)",
                              "void ECSContext::Shutdown()",
                              "if (close_contributor_registered_)")
               && SegmentContains(ecs_src,"::hgl::render::vulkan::DeviceCloseReport ECSContext::Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy)",
                                  "void ECSContext::Shutdown()",
                                  "dev->UnregisterCloseContributor(this);")
               && SegmentContains(ecs_src,"::hgl::render::vulkan::DeviceCloseReport ECSContext::Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy)",
                                  "void ECSContext::Shutdown()",
                                  "close_contributor_registered_ = false;"),
              "ECSContext::Close 终态出口必须按位注销并清位");

        // ── 兜底注销不得复活：析构里不能再出现第二个注销站点 ──
        Check(!SegmentContains(gc_src,"GraphicsContext::~GraphicsContext()",
                               "bool GraphicsContext::RegisterCloseDependent",
                               "UnregisterCloseContributor"),
              "GraphicsContext 析构不得再兜底注销（注销站点必须唯一）");
        Check(!SegmentContains(ecs_src,"ECSContext::~ECSContext()",
                               "bool ECSContext::RegisterCloseDependency",
                               "UnregisterCloseContributor"),
              "ECSContext 析构不得再兜底注销（与 GraphicsContext 口径一致）");

        // ── 析构快速失败：关闭入口 → 否定终态判断 → guarded fatal → abort ──
        const char *good_dtor =
            "void X::~X(){ Close(); if (!IsClosed()) { MLogFatalF(Log,\"fail {}\"); ::abort(); } }";
        Check(ValidateFailClosedDestructor(good_dtor,strlen(good_dtor),
                                           "Close();","!IsClosed()") == FailClosedCheckResult::Ok,
              "合法析构契约样例应通过（fatal/abort 均在否定终态判断块内且顺序正确）");

        {
            const char *missing_close =
                "void X::~X(){ if (!IsClosed()) { MLogFatalF(Log,\"fail {}\"); ::abort(); } }";
            const char *missing_guard =
                "void X::~X(){ Close(); if (IsClosed()) { MLogFatalF(Log,\"fail {}\"); ::abort(); } }";
            const char *missing_fatal =
                "void X::~X(){ Close(); if (!IsClosed()) { MLogErrorF(Log,\"fail {}\"); ::abort(); } }";
            const char *missing_abort =
                "void X::~X(){ Close(); if (!IsClosed()) { MLogFatalF(Log,\"fail {}\"); } }";
            const char *wrong_order =
                "void X::~X(){ Close(); if (!IsClosed()) { ::abort(); MLogFatalF(Log,\"fail {}\"); } }";
            const char *fatal_outside =
                "void X::~X(){ Close(); if (!IsClosed()) { ::abort(); } MLogFatalF(Log,\"fail {}\"); }";
            const char *abort_outside =
                "void X::~X(){ Close(); if (!IsClosed()) { MLogFatalF(Log,\"fail {}\"); } ::abort(); }";
            const char *commented_fatal =
                "void X::~X(){ Close(); if (!IsClosed()) { /* MLogFatalF(Log,\"x\"); */ ::abort(); } }";

            Check(ValidateFailClosedDestructor(missing_close,strlen(missing_close),
                                               "Close();","!IsClosed()") == FailClosedCheckResult::MissingCloseCall,
                  "析构契约必须检出缺少关闭调用");
            Check(ValidateFailClosedDestructor(missing_guard,strlen(missing_guard),
                                               "Close();","!IsClosed()") == FailClosedCheckResult::MissingGuardCondition,
                  "析构契约必须检出缺少否定终态判断");
            Check(ValidateFailClosedDestructor(missing_fatal,strlen(missing_fatal),
                                               "Close();","!IsClosed()") == FailClosedCheckResult::MissingFatalLog,
                  "析构契约必须检出缺少 fatal 日志");
            Check(ValidateFailClosedDestructor(missing_abort,strlen(missing_abort),
                                               "Close();","!IsClosed()") == FailClosedCheckResult::MissingAbort,
                  "析构契约必须检出缺少 abort");
            Check(ValidateFailClosedDestructor(wrong_order,strlen(wrong_order),
                                               "Close();","!IsClosed()") == FailClosedCheckResult::WrongOrder,
                  "析构契约必须检出 abort 早于 fatal 的顺序错误");
            Check(ValidateFailClosedDestructor(fatal_outside,strlen(fatal_outside),
                                               "Close();","!IsClosed()") == FailClosedCheckResult::MissingFatalLog,
                  "析构契约必须检出 fatal 不在否定判断块内");
            Check(ValidateFailClosedDestructor(abort_outside,strlen(abort_outside),
                                               "Close();","!IsClosed()") == FailClosedCheckResult::MissingAbort,
                  "析构契约必须检出 abort 不在否定判断块内");
            Check(ValidateFailClosedDestructor(commented_fatal,strlen(commented_fatal),
                                               "Close();","!IsClosed()") == FailClosedCheckResult::MissingFatalLog,
                  "注释中的 fatal 不能冒充有效日志调用");
        }

        {
            size_t gc_begin = 0, gc_end = 0;
            Check(ExtractDestructorBody(gc_src,"GraphicsContext::~GraphicsContext()",gc_begin,gc_end),
                  "必须能提取 GraphicsContext 析构体");
            Check(gc_begin < gc_end
                  && ValidateFailClosedDestructor(gc_src.c_str() + gc_begin,gc_end - gc_begin,
                                                  "Shutdown();","!IsClosed()") == FailClosedCheckResult::Ok,
                  "GraphicsContext 析构必须先走 Shutdown()，未到终态即 fatal + abort（不得静默放行）");

            size_t ecs_begin = 0, ecs_end = 0;
            Check(ExtractDestructorBody(ecs_src,"ECSContext::~ECSContext()",ecs_begin,ecs_end),
                  "必须能提取 ECSContext 析构体");
            Check(ecs_begin < ecs_end
                  && ValidateFailClosedDestructor(ecs_src.c_str() + ecs_begin,ecs_end - ecs_begin,
                                                  "Close();","!report.IsTerminalSuccess()") == FailClosedCheckResult::Ok,
                  "ECSContext 析构必须先走 Close() 并按终态判定，未成功即 fatal + abort");
        }
    }
}//namespace

// L3-2a：两条线管线的「绘制前用途证据」契约。
void TestLineDrawUseEvidenceContract()
{
    AnsiString common_src, line_src, sline_src;

    if (!ReadSource(OS_TEXT("src/ecs/support/line/LineBufferCommon.cpp"), common_src)
     || !ReadSource(OS_TEXT("src/ecs/support/line/LineRenderPipeline.cpp"), line_src)
     || !ReadSource(OS_TEXT("src/ecs/support/line/SimpleLineRenderPipeline.cpp"), sline_src))
    {
        Check(false, "L3-2a 线管线源文件必须可读（从仓库根运行本测试）");
        return;
    }

    // ① VertexAttribBuffer 有对象却拿不到本体身份 ⇒ 必须失败，不能 continue 静默跳过。
    Check(SegmentContains(common_src,
                          "if (!::hgl::render::vulkan::IsUsableResourceIdentity(key))",
                          "::hgl::render::vulkan::ResourceLease lease;",
                          "return false;"),
          "L3-2a 无本体身份的 VertexAttribBuffer 必须 fail-closed，不得静默跳过（证据缺失=不可画）");
    Check(!SegmentContains(common_src,
                           "if (!::hgl::render::vulkan::IsUsableResourceIdentity(key))",
                           "::hgl::render::vulkan::ResourceLease lease;",
                           "continue;"),
          "L3-2a 不得保留「查不到身份就 continue」的老行为");

    // ② per-draw 参数表也必须登记（它不在 VertexAttribBuffer 里，几何登记覆盖不到）。
    Check(ContainsToken(common_src, "bool RecordBufferReadUse("),
          "L3-2a 必须提供自有 Buffer 的 Read 用途登记入口");

    for (const AnsiString *src : { &line_src, &sline_src })
    {
        Check(ContainsToken(*src, "RecordBufferReadUse(cmd, mesh_draw_params->GetResourceIdentity()"),
              "L3-2a 线管线必须登记 mesh_draw_params 的 Read 用途");
        Check(OrderedBefore(*src, "RecordGeometryReadUses(cmd, geometry)",
                            "RecordBufferReadUse(cmd, mesh_draw_params->GetResourceIdentity()") &&
              OrderedBefore(*src, "RecordBufferReadUse(cmd, mesh_draw_params->GetResourceIdentity()",
                            "cmd->DrawMeshTasks("),
              "L3-2a 两处登记都必须早于 DrawMeshTasks");
        Check(ContainsToken(*src, "参数表用途登记失败，跳过本次绘制"),
              "L3-2a 参数表登记被拒时必须放弃本次绘制");
    }

    // ── L3-2b：扩容替换必须是「先建后换」，失败保留旧资源并可重试 ──
    for (const AnsiString *src : { &line_src, &sline_src })
    {
        Check(OrderedBefore(*src, "if (!replacement_installed)",
                            "candidate.Discard();") &&
              OrderedBefore(*src, "candidate.Discard();", "return record_failure();"),
              "L3-2b 替换未装成时必须丢弃候选并按失败退避，旧缓冲保持原样");

        Check(ContainsToken(*src, "Refusing to grow LineBuffer while draw commands are being recorded"),
              "L3-2b 录制窗口内不得扩容（会与在写视图冲突）");

        // 设备丢失时 GPU 已停止访问内存 ⇒ 旧缓冲可安全退休；否则扩容在丢失后
        // 会永久退避，等于整条线消失。
        //
        // L3-line-watermark：旧的「未静默就拒绝退休」判据已被有界退休取代 ——
        // 正常替换把旧三元组连同 retire_epoch 挂进 retired_buffers，由每帧的
        // FlushRetired(已证明完成水位) 放行；设备已丢失则当场放手。这里钉三条：
        //   ① 有界退休入口必须在（旧三元组连同阈值一起挂表）；
        //   ② 「设备已丢失 ⇒ 当场放手」分支必须先于有界退休判定；
        //   ③ 扩容路径**不得**再调用设备级 WaitIdleResult（那正是被替换掉的停顿）。
        Check(ContainsToken(*src, "retired_buffers.Add({ geometry, data_buffer, draw_range, retire_epoch })"),
              "L3-line-watermark 旧三元组必须连同退休阈值挂进待退休表");

        Check(OrderedBefore(*src, "if (dev->IsDeviceLost())", "retired_buffers.Add("),
              "L3-line-watermark 丢设备分支必须早于有界退休判定");

        Check(ContainsToken(*src, "detail::LineBufferRetireEpoch("),
              "L3-line-watermark 退休阈值必须由提交凭据换算（不得用帧计数）");

        Check(ContainsToken(*src, "FlushRetired(proven, proof_all)"),
              "L3-line-watermark 每帧必须按已证明完成水位尝试放行");

        Check(!SegmentContains(*src,
                               "::LineBuffer::EnsureCapacity",
                               "candidate.Install(geometry, data_buffer, draw_range);",
                               "WaitIdleResult"),
              "L3-line-watermark 扩容路径不得再用设备级静默作为退休前提");

        // ── L3-2c：关闭失败必须保留 owner 并可重试，析构不得静默丢弃 ──
        Check(ContainsToken(*src, "shutdown_deferred_ = true;"),
              "L3-2c 关闭被推迟时必须留下显式状态，供重试与析构报告");
        Check(SegmentContains(*src, "if (!device_->WaitIdle())", "current_line_buffer_ = nullptr;",
                              "return;"),
              "L3-2c 未证明完成时必须保留全部 GPU 资源并返回（可重试）");
        Check(OrderedBefore(*src, "Shutdown();", "if (shutdown_deferred_)"),
              "L3-2c 析构必须先尝试关闭，再报告仍未退休的槽位");
        Check(ContainsToken(*src, "shutdown deferred; leak reported, not silently dropped"),
              "L3-2c 析构路径必须如实报告残留，不得静默把 owner 带走");
    }
}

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
    TestRuntimeEntriesStayPinned();
    TestBeginRetireHandsOverOwnership();
    TestDetachForRetireLeavesHandleEmpty();
    TestEvidenceGateBlocksPoolMissing();
    TestEvidenceGateSkipsRecordsWithoutPoolResources();
    TestRegistryPumpAccountingAndSeal();
    TestRetirementGateSourceContract();
    TestDestructorDispositionWithoutPool();
    TestPublishedGeometryIDOnlyForActive();
    TestPublishedGeometryIDConsumerContract();
    TestObjectLifetimeCloseOrder();
    TestDestructorFailClosedSourceContract();
    TestPinModeRefusesSingleAssetUnload();
    TestBoundedEpochProofBoundaries();
    TestRetireClockDefaultsToUnbounded();
    TestTemplateOutlivesGeometryOrdering();
    TestAdmissionGateAtomicitySourceContract();
    TestSubmissionTrackerCloseGuardSourceContract();
    TestCloseContributorSymmetrySourceContract();
    TestLineDrawUseEvidenceContract();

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

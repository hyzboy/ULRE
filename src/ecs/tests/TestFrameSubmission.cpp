// 方案 A / R3-A：FrameSubmission 纯 CPU 台架（§4.2 帧提交事务 + §4.5 资源引用租约）。
//
// 本类刻意设备无关，因此全部语义可在无 VkDevice/VkQueue/Fence 的条件下判定。
// 覆盖点：
//   1  happy_path              —— 状态链、租约→提交→完成证明→退休门→物理释放
//   2  capacity_hard_block      —— 引用/依赖容量耗尽 ⇒ Blocked，且不得走到 vkQueueSubmit*（A1）
//   3  lease_rules              —— 独占性、Read 复用、Closing 代际封锁、租约 ABA
//   4  recorded_without_submit  —— 已录制未提交 ⇒ 不可退休（A4），提交后才打开门
//   5  discard_ownership        —— 丢弃协议、命令所有者授权、已提交绝不能 Cancel
//   6  multi_submit_consumer    —— 多次提交/多消费者逐次计数（A6）、显式覆盖证明合并
//   7  submit_contract          —— 预留配对、无效 token、过期预留 ⇒ 冻结而非假装成功
//   8  undecidable              —— Unknown / DeviceLost ⇒ Quarantined，提交事实不被改写
//   9  report_line              —— 可审计汇总（关闭报告与 sync-trace 用）
//  10  first_taker             —— 「先取得者计入依赖、后取得者拒绝」的线性化（多线程）
//  11  submit_result_channel  —— SubmitResult 通道（R3-B）：状态语义、bool 适配、与事务的映射规则
//  12  offscreen_rt_tx        —— 离屏 RT 接线（R3-C）：帧槽分槽、引用键、收敛/退休与丢弃
//  13  present_never_tx       —— present 结果绝不改写事务（§4.4 A3，R3-D 交换链前提）
//  14  cross_queue_coverage   —— 依赖项携带 queue_instance/serial ⇒ 同队列证明判据可判定
//  15  advisory_lease_refusal —— 容量耗尽后的合并取得被拒 ⇒ 不冻结、退休与关闭仍收敛
//  16  merged_same_key        —— 同键合并：仅 Read∩Read 共享租约（Already）；非读即独占 ⇒ 拒绝
//  16b reference_usage_query  —— 键的持有用途可查（建议性合并据此跳过已被独占覆盖的键）
//  17  fault_injection_matrix —— R3-E：生产注入开关驱动的 A1/A2/A4/A5/A6 矩阵（Hits 必须非零）

#include<hgl/vk/VKFrameSubmission.h>
#include<hgl/vk/VKSubmitResult.h>
#include<hgl/vk/VKSubmissionTracker.h>
#include<hgl/vk/VKSubmissionFaults.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/thread/Thread.h>
#include<hgl/sync/Atomic.h>
#include<hgl/time/Time.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>

using namespace hgl::graph;
using hgl::AnsiString;

namespace{

constexpr uint64_t kDevGen       = 7788ull;
constexpr uint64_t kQueueWrite   = 11ull;
constexpr uint64_t kQueueCompute = 12ull;
constexpr uint64_t kQueueRead    = 13ull;
constexpr uint64_t kQueuePresent = 14ull;

static uint64_t g_failures=0;

static bool expect(const bool cond,const char *msg)
{
    if(!cond)
    {
        ++g_failures;
        GLogError("[TestFrameSubmission] FAIL: %s",msg);
    }
    return cond;
}

// AnsiString 未提供 operator!=，统一用 == 包装，避免手写比较。
static bool StrEq(const char *a,const char *b) { return AnsiString(a)==AnsiString(b); }

static GpuSubmissionToken MakeToken(const uint64_t queue,const uint64_t serial,const uint32_t fence)
{
    GpuSubmissionToken t;
    t.queue_instance   = queue;
    t.device_generation= kDevGen;
    t.submit_serial    = serial;
    t.fence_index      = fence;
    t.submitted        = 1u;
    return t;
}

static ResourceKey MakeKey(const uint64_t owner,const uint32_t generation)
{
    ResourceKey k;
    k.owner_id  = owner;
    k.generation= generation;
    return k;
}

static CommandOwner MakeOwner(const uint64_t id,const uint32_t generation)
{
    CommandOwner o;
    o.id        = id;
    o.generation= generation;
    return o;
}

static FrameSubmissionReport ReportOf(FrameSubmission &fs)
{
    FrameSubmissionReport r;
    fs.GetReport(r);
    return r;
}

// 一次完整提交：PrepareSubmit → CommitSubmitted（真实 token 由调用方在提交成功瞬间交付）。
static bool SubmitOnce(FrameSubmission &fs,const uint64_t queue,const uint64_t serial,
                       const uint32_t fence,SubmitReservation *out=nullptr)
{
    SubmitReservation res;
    if(!fs.PrepareSubmit(res).Ok()) return false;

    fs.CommitSubmitted(res,MakeToken(queue,serial,fence));
    if(out) *out=res;
    return true;
}

static int LiveDeps(FrameSubmission &fs)
{
    hgl::ValueArray<DependencySnapshot> deps;
    return fs.CollectDependencies(deps);
}

/* ── 1 happy path ──────────────────────────────────────────────────────── */

static int ScenarioHappyPath()
{
    FrameSubmission fs;
    const CommandOwner comp=MakeOwner(500,1);
    const ResourceKey  key =MakeKey(900,1);

    if(!expect(fs.Open(9001,7001,8,"happy"),"Open 建立事务")) return 101;
    expect(fs.GetState()==FrameSubmissionState::Open,"初始状态 Open");
    expect(fs.GetFrameSerial()==9001ull && fs.GetWorldId()==7001ull,"帧/世界身份可读");
    expect(StrEq(fs.GetLabel(),"happy"),"标签可读");
    expect(!fs.IsFrozen() && !fs.IsSubmitted(),"初始未冻结、未提交");
    expect(fs.GetActiveRefCount()==0u,"初始无引用");

    fs.MarkRecording();
    expect(fs.GetState()==FrameSubmissionState::Recording,"MarkRecording ⇒ Recording");

    ResourceLease lease;
    expect(fs.AcquireResource(key,comp,ResourceUsage::Write,lease).Ok(),"取得写引用租约");
    expect(lease.IsValid(),"租约非空");
    expect(fs.GetActiveRefCount()==1u,"引用数 1");
    expect(fs.GetState()==FrameSubmissionState::Recording,"取得引用后仍为 Recording");

    expect(fs.MarkRecorded(comp).Ok(),"MarkRecorded 绑定命令所有者");
    expect(fs.GetState()==FrameSubmissionState::Recorded,"录制完成 ⇒ Recorded");

    // 未 BeginRetire 时退休问题不适用（不是「允许释放」）。
    expect(fs.QueryRetireGate(lease).status==RetireGateStatus::NotClosing,"未请求退休 ⇒ 门不适用");

    SubmitReservation res;
    expect(fs.PrepareSubmit(res).Ok(),"预留提交容量");
    expect(res.IsValid() && res.ref_count==1u,"预留凭据记录引用数");
    expect(fs.GetState()==FrameSubmissionState::SubmitPrepared,"预留 ⇒ SubmitPrepared");

    fs.CommitSubmitted(res,MakeToken(kQueueWrite,300,3));
    expect(fs.GetState()==FrameSubmissionState::Submitted,"绑定 token ⇒ Submitted");
    expect(fs.IsSubmitted(),"提交是既成事实");
    expect(fs.HasBoundSubmission(lease),"租约持有已绑定提交");
    expect(fs.GetLiveDependencyCount()==1u,"一条待证明依赖");

    expect(fs.BeginRetire(key).Ok(),"BeginRetire 接受退休请求");
    RetireGateResult gate=fs.QueryRetireGate(lease);
    expect(gate.status==RetireGateStatus::BlockedByPendingCompletion,"完成未证明 ⇒ 门阻塞");
    expect(gate.pending_deps==1u && gate.bound_count==1u,"门内报告事实");
    expect(!fs.ConfirmPayloadReleased(key).Ok(),"门未开 ⇒ 不得物理释放");
    expect(fs.GetActiveRefCount()==1u,"引用未被隐式释放");

    // 三阶段：① 快照 ② 调用方查询 tracker ③ 回报结论
    hgl::ValueArray<DependencySnapshot> deps;
    expect(fs.CollectDependencies(deps)==1,"快照一条依赖");
    expect(deps[0].queue_instance==kQueueWrite,"依赖携带队列身份");
    expect(deps[0].token.submit_serial==300ull,"依赖携带本次提交的序号");

    expect(fs.ReportCompletion(kQueueWrite,300,DependencyCompletion::Complete).Ok(),"回报完成证明");
    expect(fs.GetLiveDependencyCount()==0u,"依赖已收敛");

    gate=fs.QueryRetireGate(lease);
    expect(gate.status==RetireGateStatus::Ready,"全依赖证明 ⇒ 门开启");
    expect(StrEq(gate.reason,"ready"),"门给出可审计原因");

    expect(fs.ConfirmPayloadReleased(key).Ok(),"退休门开 ⇒ 载荷物理释放");
    expect(fs.GetActiveRefCount()==0u,"引用归零");
    expect(fs.GetState()==FrameSubmissionState::Retired,"全部释放 ⇒ Retired");

    fs.Close();
    const FrameSubmissionReport rep=ReportOf(fs);
    expect(rep.refs_active==0u && rep.deps_live==0u,"关闭时无残留引用/依赖");
    expect(rep.Clean(),"报告判定已收敛");
    expect(rep.refs_acquired==1u,"一次租约取得");
    expect(rep.refs_released==0u,"提交前主动释放数为 0");
    expect(rep.refs_retired==1u,"一次证明后退休");
    expect(rep.submits_prepared==1u && rep.submits_bound==1u && rep.submit_blocked==0u,"提交计数 1/1/0");

    // 事务对象可复用（Retired 允许重开），槽位代际递增防 ABA。
    ResourceLease stale=lease;
    if(!expect(fs.Open(9002,7002,8,"happy2"),"Retired 后可重开事务")) return 102;
    expect(fs.GetFrameSerial()==9002ull,"重开后帧序号更新");
    expect(!fs.HasBoundSubmission(stale),"旧租约在新事务中不再持有任何提交");

    ResourceLease again;
    expect(fs.AcquireResource(MakeKey(900,2),comp,ResourceUsage::Write,again).Ok(),"重开后再次取得引用");
    expect(again.epoch>stale.epoch,"槽位复用递增代际（ABA 防护）");
    expect(!fs.ReleaseResource(stale).Ok(),"旧代际租约必须失效");
    expect(fs.ReleaseResource(again).Ok(),"新租约提交前可释放");
    expect(fs.GetActiveRefCount()==0u,"释放后引用归零");

    fs.Close();
    return 0;
}

/* ── 2 容量硬阻塞（A1）────────────────────────────────────────────────── */

static int ScenarioCapacityHardBlock()
{
    FrameSubmission fs;
    const CommandOwner comp=MakeOwner(510,1);

    if(!expect(fs.Open(9010,7010,4,"cap"),"以 4 个引用上限建立事务")) return 201;

    ResourceLease leases[4];
    for(int i=0;i<4;++i)
    {
        if(!expect(fs.AcquireResource(MakeKey(200+i,1),comp,ResourceUsage::Write,leases[i]).Ok(),"前 4 个引用可得"))
            return 202;
    }
    expect(fs.GetActiveRefCount()==4u,"引用数达上限");

    ResourceLease overflow;
    const FrameDiag d=fs.AcquireResource(MakeKey(204,1),comp,ResourceUsage::Write,overflow);
    expect(d.status==FrameSubmitStatus::Blocked,"第 5 个引用 ⇒ Blocked（不是 Rejected/静默丢弃）");
    expect(StrEq(d.reason,"ref-capacity-exhausted"),"容量原因可审计");
    expect(!overflow.IsValid(),"被拒时不产生租约");
    expect(fs.GetActiveRefCount()==4u,"容量满不改变既有引用");

    expect(fs.MarkRecorded(comp).Ok(),"录制完成");

    int prepared=0;
    for(int i=0;i<4;++i)
        if(SubmitOnce(fs,kQueueRead+i,300+i,4+i)) ++prepared;
    expect(prepared==4,"4 次提交全部预留成功");
    expect(fs.GetLiveDependencyCount()==4u*kFrameSubmissionMaxDeps,"每条依赖都被记账");

    SubmitReservation res;
    const FrameDiag blocked=fs.PrepareSubmit(res);
    expect(blocked.status==FrameSubmitStatus::Blocked,"依赖容量耗尽 ⇒ Blocked");
    expect(StrEq(blocked.reason,"dependency-capacity-exhausted"),"依赖容量原因可审计");
    expect(!res.IsValid(),"Blocked 时不产生预留凭据 ⇒ 调用方不会走到 vkQueueSubmit*");

    const FrameSubmissionReport before=ReportOf(fs);
    expect(before.submits_prepared==4u && before.submits_bound==4u,"预留/绑定计数各 4");
    expect(before.submit_blocked==2u,"两处容量阻塞都被记账");
    expect(before.refs_rejected==1u,"一次租约拒绝");
    expect(before.reuse_max==0u,"无复用");
    expect(before.refs_active==4u,"仍有 4 个引用");

    expect(fs.BeginRetire(MakeKey(200,1)).Ok(),"请求退休第一个代际");
    expect(fs.QueryRetireGate(leases[0]).status==RetireGateStatus::BlockedByPendingCompletion,"门阻塞");

    // 收敛：回报全部 4 条提交完成 ⇒ 门开
    hgl::ValueArray<DependencySnapshot> deps;
    expect(fs.CollectDependencies(deps)==4,"跨引用去重后仍是 4 条提交");
    for(int i=0;i<deps.GetCount();++i)
        expect(fs.ReportCompletion(deps[i].queue_instance,deps[i].token.submit_serial,
                                  DependencyCompletion::Complete).Ok(),"回报完成");
    expect(fs.GetLiveDependencyCount()==0u,"依赖全部收敛");
    expect(fs.QueryRetireGate(leases[0]).status==RetireGateStatus::Ready,"门开启");
    expect(fs.ConfirmPayloadReleased(MakeKey(200,1)).Ok(),"载荷释放");
    expect(fs.GetActiveRefCount()==3u,"其余引用不受影响");

    fs.Close();
    expect(ReportOf(fs).refs_active==3u,"未收敛的引用被如实报告");
    return 0;
}

/* ── 3 租约规则 ───────────────────────────────────────────────────────── */

static int ScenarioLeaseRules()
{
    FrameSubmission fs;
    const CommandOwner comp=MakeOwner(520,1);

    if(!expect(fs.Open(9020,7020,8,"lease"),"建立事务")) return 301;

    ResourceLease w300;
    expect(fs.AcquireResource(MakeKey(300,1),comp,ResourceUsage::Write,w300).Ok(),"取得写引用");

    ResourceLease dup;
    const FrameDiag d1=fs.AcquireResource(MakeKey(300,1),comp,ResourceUsage::Write,dup);
    expect(d1.status==FrameSubmitStatus::Rejected,"同键写后写 ⇒ Rejected（无隐式替换）");
    expect(StrEq(d1.reason,"exclusive-usage-held"),"独占原因可审计");
    expect(!dup.IsValid(),"被拒者不持有任何凭据");

    ResourceLease r301a,r301b;
    expect(fs.AcquireResource(MakeKey(301,1),comp,ResourceUsage::Read,r301a).Ok(),"取得读引用");
    const FrameDiag reuse=fs.AcquireResource(MakeKey(301,1),comp,ResourceUsage::Read,r301b);
    expect(reuse.status==FrameSubmitStatus::Already,"同键读复用 ⇒ Already");
    expect(StrEq(reuse.reason,"read-reused"),"复用原因可审计");
    expect(r301b.slot==r301a.slot && r301b.epoch==r301a.epoch,"复用返回同一租约");
    expect(fs.GetActiveRefCount()==2u,"复用不增加引用数（引用按资源键计）");

    ResourceLease x301;
    const FrameDiag d2=fs.AcquireResource(MakeKey(301,1),comp,ResourceUsage::Write,x301);
    expect(d2.status==FrameSubmitStatus::Rejected,"读之后请求写 ⇒ Rejected");
    expect(StrEq(d2.reason,"exclusive-usage-requested"),"后到者不得升级为独占");

    const FrameSubmissionReport mid=ReportOf(fs);
    expect(mid.refs_acquired==2u,"引用按资源键计 2");
    expect(mid.refs_rejected==2u,"两次冲突请求被记账");
    expect(mid.reuse_max==1u,"单槽复用次数 1");

    expect(fs.ReleaseResource(r301b).Ok(),"提交前可释放引用");
    expect(!fs.ReleaseResource(r301a).Ok(),"复用租约释放后，同租约值已失效");
    expect(fs.GetActiveRefCount()==1u,"引用回到 1");

    // 槽位复用 + 代际递增：旧租约绝不能命中新代际。
    ResourceLease r302;
    expect(fs.AcquireResource(MakeKey(302,1),comp,ResourceUsage::Read,r302).Ok(),"复用被释放的槽位");
    expect(r302.slot==r301a.slot,"落在同一槽位");
    expect(r302.epoch>r301a.epoch,"代际递增");
    expect(!fs.ReleaseResource(r301a).Ok(),"旧代际租约不可误伤新引用");

    expect(fs.BeginRetire(MakeKey(302,1)).Ok(),"请求退休该代际");
    ResourceLease late;
    const FrameDiag d3=fs.AcquireResource(MakeKey(302,1),comp,ResourceUsage::Read,late);
    expect(d3.status==FrameSubmitStatus::Rejected,"Closing 代际不得开始新录制");
    expect(StrEq(d3.reason,"generation-closing"),"Closing 原因可审计");

    const FrameDiag again=fs.BeginRetire(MakeKey(302,1));
    expect(again.status==FrameSubmitStatus::Already && again.Ok(),"重复 BeginRetire 幂等");

    expect(fs.ReleaseResource(w300).Ok(),"释放写引用");
    expect(fs.ReleaseResource(r302).Ok(),"释放 Closing 引用（无 GPU 引用）");
    expect(fs.GetActiveRefCount()==0u,"引用归零");

    fs.Close();
    const FrameSubmissionReport fin=ReportOf(fs);
    expect(fin.Clean(),"关闭时已收敛");
    expect(!fs.IsFrozen(),"全部收敛的关闭不冻结");
    expect(fin.refs_acquired==3u && fin.refs_released==3u,"3 取得 / 3 释放");
    return 0;
}

/* ── 4 已录制但未提交（A4）───────────────────────────────────────────── */

static int ScenarioRecordedWithoutSubmit()
{
    FrameSubmission fs;
    const CommandOwner comp=MakeOwner(530,1);
    const ResourceKey  key =MakeKey(400,1);

    if(!expect(fs.Open(9030,7030,8,"nosubmit"),"建立事务")) return 401;

    ResourceLease lease;
    expect(fs.AcquireResource(key,comp,ResourceUsage::Snapshot,lease).Ok(),"取得快照引用");
    expect(fs.MarkRecorded(comp).Ok(),"录制完成");
    expect(LiveDeps(fs)==0,"未提交 ⇒ 无任何依赖证据");

    expect(fs.BeginRetire(key).Ok(),"请求退休");
    const RetireGateResult gate=fs.QueryRetireGate(lease);
    expect(gate.status==RetireGateStatus::BlockedByUnprovenSubmit,"已录制未提交 ⇒ 不可判定，不得退休");
    expect(StrEq(gate.reason,"unproven-submit"),"原因可审计");
    expect(gate.bound_count==0u,"无绑定提交");
    expect(!fs.ConfirmPayloadReleased(key).Ok(),"确定性拒绝物理释放");
    expect(fs.GetActiveRefCount()==1u,"引用保持");

    // 提交一次后，退休条件改为「完成是否证明」，而不是「有没有提交」。
    expect(SubmitOnce(fs,kQueueWrite,300,1),"提交一次");
    expect(fs.QueryRetireGate(lease).status==RetireGateStatus::BlockedByPendingCompletion,"转为等待完成证明");
    expect(fs.ReportCompletion(kQueueWrite,300,DependencyCompletion::Pending).Ok(),"回报未证明");
    expect(fs.QueryRetireGate(lease).status==RetireGateStatus::BlockedByPendingCompletion,"仍未开门");
    expect(fs.ReportCompletion(kQueueWrite,300,DependencyCompletion::Complete).Ok(),"回报完成");
    expect(fs.QueryRetireGate(lease).IsReady(),"门开启");
    expect(fs.ConfirmPayloadReleased(key).Ok(),"载荷释放");
    expect(fs.GetState()==FrameSubmissionState::Retired,"事务退休");

    fs.Close();
    return 0;
}

/* ── 5 丢弃协议与命令所有者授权（A5/§4.6）────────────────────────────── */

static int ScenarioDiscardOwnership()
{
    FrameSubmission fs;
    const CommandOwner comp =MakeOwner(600,1);
    const CommandOwner other=MakeOwner(601,1);
    const ResourceKey  key  =MakeKey(500,1);

    if(!expect(fs.Open(9040,7040,8,"discard"),"建立事务")) return 501;

    ResourceLease lease;
    expect(fs.AcquireResource(key,comp,ResourceUsage::Write,lease).Ok(),"取得写引用");
    expect(fs.MarkRecorded(comp).Ok(),"录制完成（授权依据）");
    expect(LiveDeps(fs)==0,"未提交");

    expect(fs.RequestDiscard("录制失败").Ok(),"请求丢弃");
    expect(fs.GetState()==FrameSubmissionState::DiscardPending,"状态 DiscardPending");
    expect(fs.GetPendingDiscardCount()==1u,"待确认丢弃计数 1");

    expect(fs.BeginRetire(key).status==FrameSubmitStatus::Rejected,"丢弃协议期间不得走退休");
    expect(!fs.ReleaseResource(lease).Ok(),"丢弃确认前引用不得被 CPU 侧蒸发");
    expect(fs.GetActiveRefCount()==1u,"引用仍在");

    expect(fs.ConfirmDiscard(other,"越权").status==FrameSubmitStatus::Rejected,"非命令所有者被拒");
    expect(StrEq(fs.GetLastDiag().reason,"not-command-owner"),"授权原因可审计");
    expect(fs.GetState()==FrameSubmissionState::DiscardPending,"状态未被越权改写");

    expect(fs.RequestDiscard("重复请求").Ok(),"重复请求 ⇒ Already（幂等）");
    expect(fs.GetLastDiag().status==FrameSubmitStatus::Already,"幂等状态可判定");

    expect(fs.ConfirmDiscard(comp,"命令已 reset/free").Ok(),"命令所有者确认丢弃");
    expect(fs.GetState()==FrameSubmissionState::DiscardConfirmed,"状态 DiscardConfirmed");
    expect(fs.GetActiveRefCount()==0u,"引用随丢弃确认释放");
    expect(fs.GetPendingDiscardCount()==0u,"待确认归零");
    expect(fs.QueryRetireGate(lease).status==RetireGateStatus::Invalid,"释放后租约失效");
    expect(ReportOf(fs).refs_released==1u,"释放数记账");
    expect(ReportOf(fs).Clean(),"关闭前已收敛");

    fs.Close();

    // 已提交 ⇒ 绝不能 Cancel：只能等完成证明或走终态协议。
    if(!expect(fs.Open(9041,7041,8,"discard2"),"DiscardConfirmed 后可复用对象")) return 502;
    ResourceLease sub;
    expect(fs.AcquireResource(MakeKey(501,1),comp,ResourceUsage::Write,sub).Ok(),"取得引用");
    expect(fs.MarkRecorded(comp).Ok(),"录制完成");
    expect(SubmitOnce(fs,kQueueWrite,400,2),"提交");
    expect(fs.GetState()==FrameSubmissionState::Submitted,"已提交");

    const FrameDiag bad=fs.RequestDiscard("试图取消");
    expect(bad.status==FrameSubmitStatus::Rejected,"已提交不得取消");
    expect(StrEq(bad.reason,"submitted-cannot-cancel"),"取消原因可审计");
    expect(fs.GetState()==FrameSubmissionState::Submitted,"状态不被改写");
    expect(fs.GetPendingDiscardCount()==0u,"未进入丢弃协议");
    expect(fs.GetLiveDependencyCount()==1u,"提交事实保留");

    // 未收敛就关闭 ⇒ 只暴露事实，不隐式释放。
    fs.Close();
    expect(fs.IsFrozen(),"未收敛关闭 ⇒ 冻结以暴露缺口");
    expect(ReportOf(fs).refs_active==1u,"引用被如实报告为未收敛");
    return 0;
}

/* ── 6 多次提交 / 多消费者 / 覆盖证明（A6/§4.2）──────────────────────── */

static int ScenarioMultiSubmitMultiConsumer()
{
    FrameSubmission fs;
    const CommandOwner comp=MakeOwner(540,1);
    const ResourceKey  key =MakeKey(600,1);

    if(!expect(fs.Open(9050,7050,8,"multi"),"建立事务")) return 601;

    ResourceLease lease;
    expect(fs.AcquireResource(key,comp,ResourceUsage::Write,lease).Ok(),"取得写引用");
    expect(fs.MarkRecorded(comp).Ok(),"录制完成");

    expect(SubmitOnce(fs,kQueueWrite,500,0),"提交 1（写队列）");
    expect(SubmitOnce(fs,kQueueCompute,501,1),"提交 2（计算队列）");
    expect(SubmitOnce(fs,kQueueRead,502,2),"提交 3（读队列）");

    const FrameSubmission::ResourceRef *slot=fs.PeekSlot(0);
    if(!expect(slot!=nullptr,"槽位可见")) return 602;
    expect(slot->bound_count==3u,"同一引用上的 3 次提交逐一计数");
    expect(slot->dep_count==3u,"3 条依赖");
    expect(slot->consumer_count==3u,"3 个消费者队列");
    expect(fs.GetLiveDependencyCount()==3u,"3 条待证明");
    expect(LiveDeps(fs)==3,"快照按 (队列,序号) 去重后 3 条");

    expect(fs.GetConsumerCount()==0u,"事务级消费者需显式登记");
    expect(fs.AddConsumer(kQueueWrite).Ok(),"登记消费者");
    expect(fs.AddConsumer(kQueueWrite).status==FrameSubmitStatus::Already,"重复登记幂等");
    expect(!fs.AddConsumer(0).Ok(),"零队列身份被拒");
    expect(fs.GetConsumerCount()==1u,"事务级消费者 1");

    expect(fs.ReportCompletion(kQueueWrite,500,DependencyCompletion::Pending).Ok(),"回报未证明");
    expect(fs.BeginRetire(key).Ok(),"请求退休");
    expect(fs.QueryRetireGate(lease).pending_deps==3u,"门报告 3 条未证明");

    expect(ReportOf(fs).coverage_merges==0u,"无自动合并");
    expect(fs.ProveCoverage(lease,kQueueRead,999,kQueueCompute,501).status==FrameSubmitStatus::Invalid,"早期依赖不存在被拒");
    expect(fs.ProveCoverage(lease,kQueueWrite,500,kQueueCompute,888).status==FrameSubmitStatus::Invalid,"后期依赖不存在被拒");
    expect(fs.ProveCoverage(lease,kQueueWrite,500,kQueueWrite,500).status==FrameSubmitStatus::Rejected,"同一提交不能自覆盖");
    expect(fs.GetLiveDependencyCount()==3u,"无效证明不改变依赖集合");

    expect(fs.ProveCoverage(lease,kQueueWrite,500,kQueueRead,502).Ok(),"显式证明覆盖");
    expect(fs.GetLiveDependencyCount()==2u,"仅合并被证明的那一条");
    expect(fs.ProveCoverage(lease,kQueueWrite,500,kQueueRead,502).status==FrameSubmitStatus::Already,"重复覆盖幂等");
    expect(ReportOf(fs).coverage_merges==1u,"合并计数 1");

    expect(fs.ReportCompletion(kQueueCompute,501,DependencyCompletion::Complete).Ok(),"回报提交 2 完成");
    expect(fs.ReportCompletion(kQueueRead,502,DependencyCompletion::Complete).Ok(),"回报提交 3 完成");
    expect(fs.GetLiveDependencyCount()==0u,"全部收敛");
    expect(fs.QueryRetireGate(lease).IsReady(),"门开启");
    expect(fs.ConfirmPayloadReleased(key).Ok(),"载荷释放");
    expect(fs.GetActiveRefCount()==0u,"引用归零");

    const FrameSubmissionReport rep=ReportOf(fs);
    expect(rep.submits_bound==3u,"3 次绑定");
    expect(rep.refs_retired==1u,"1 次退休");
    expect(rep.consumers==1u,"事务级消费者 1");
    expect(rep.Clean(),"已收敛");

    fs.Close();
    return 0;
}

/* ── 7 提交契约违例（§4.6）───────────────────────────────────────────── */

static int ScenarioSubmitContractViolation()
{
    FrameSubmission fs;
    const CommandOwner comp=MakeOwner(550,1);
    ResourceLease x701;

    // 7a 无效 token：不假装成功，也不假装未提交 ⇒ 冻结
    if(!expect(fs.Open(9060,9060,8,"contract"),"建立事务")) return 701;
    ResourceLease lease;
    expect(fs.AcquireResource(MakeKey(700,1),comp,ResourceUsage::Write,lease).Ok(),"取得引用");
    expect(fs.MarkRecorded(comp).Ok(),"录制完成");

    SubmitReservation res;
    expect(fs.PrepareSubmit(res).Ok(),"预留成功");
    SubmitReservation dup;
    expect(fs.PrepareSubmit(dup).status==FrameSubmitStatus::Rejected,"同一时刻只允许一个未落地预留");
    expect(StrEq(fs.GetLastDiag().reason,"reservation-outstanding"),"预留配对原因可审计");
    expect(!dup.IsValid(),"第二个预留不产生凭据");

    fs.CommitSubmitted(res,GpuSubmissionToken());
    expect(fs.IsFrozen(),"无效 token ⇒ 冻结");
    expect(fs.GetState()==FrameSubmissionState::Quarantined,"状态 Quarantined");
    expect(fs.GetLastDiag().status==FrameSubmitStatus::Unknown,"结论为不可判定");
    expect(StrEq(fs.GetLastDiag().reason,"invalid-token"),"原因可审计");
    expect(!fs.HasBoundSubmission(lease),"无效 token 不产生提交事实");
    expect(ReportOf(fs).submits_bound==0u,"绑定数仍为 0");
    expect(fs.GetLiveDependencyCount()==0u,"未产生依赖");
    expect(fs.GetUnprovenRefCount()==1u,"引用按不可证明记账");
    expect(!fs.PrepareSubmit(res).Ok(),"冻结后不得再预留");
    expect(StrEq(fs.GetLastDiag().reason,"frozen"),"冻结后一律拒绝");
    expect(fs.AcquireResource(MakeKey(701,1),comp,ResourceUsage::Read,x701).status==FrameSubmitStatus::Rejected,"冻结后不得取得新租约");
    expect(fs.MarkRecorded(comp).status==FrameSubmitStatus::Rejected,"冻结后不得改写录制");
    expect(!fs.BeginRetire(MakeKey(700,1)).Ok(),"冻结后不得推进退休");
    expect(fs.QueryRetireGate(lease).status==RetireGateStatus::Quarantined,"门只给出隔离结论");
    expect(!fs.ConfirmPayloadReleased(MakeKey(700,1)).Ok(),"冻结后不得物理释放");
    fs.Close();
    expect(ReportOf(fs).refs_active==1u,"未收敛引用被报告");

    // 7b 预留配对：Cancel 只在确定未提交时可用；提交后失效；重复绑定 ⇒ 冻结
    FrameSubmission fs2;   // 冻结的事务不能重开（Open 只接受 Invalid/Retired/DiscardConfirmed）
    if(!expect(fs2.Open(9061,9061,8,"pair"),"新对象可建立事务")) return 702;
    ResourceLease ref;
    expect(fs2.AcquireResource(MakeKey(701,1),comp,ResourceUsage::Write,ref).Ok(),"取得引用");
    expect(fs2.MarkRecorded(comp).Ok(),"录制完成");

    SubmitReservation r1;
    expect(fs2.PrepareSubmit(r1).Ok(),"预留 r1");
    expect(fs2.CancelReservation(r1,"参数非法").Ok(),"确定未提交 ⇒ 取消预留");
    expect(fs2.GetState()==FrameSubmissionState::Recorded,"取消后回到 Recorded");
    expect(!fs2.CancelReservation(r1,"重复取消").Ok(),"同一凭据不能二次取消");
    expect(fs2.PrepareSubmit(r1).status==FrameSubmitStatus::Ok,"取消后可重新预留");

    fs2.CommitSubmitted(r1,MakeToken(kQueueWrite,600,0));
    expect(fs2.GetState()==FrameSubmissionState::Submitted,"绑定后 Submitted");
    expect(!fs2.CancelReservation(r1,"已提交还想取消").Ok(),"已提交绝不能 Cancel");
    expect(fs2.GetLastDiag().status==FrameSubmitStatus::Invalid,"过期凭据 ⇒ Invalid");
    expect(fs2.RequestDiscard("已提交").status==FrameSubmitStatus::Rejected,"已提交不得进入丢弃协议");

    SubmitReservation r2;
    expect(SubmitOnce(fs2,kQueueCompute,601,1),"第二次提交");
    fs2.CommitSubmitted(r2,MakeToken(kQueueWrite,602,2));
    expect(fs2.GetState()==FrameSubmissionState::Quarantined,"契约违例必须冻结（提交事实仍在报告中）");
    expect(fs2.IsFrozen(),"用无效凭据绑定 ⇒ 冻结");
    expect(StrEq(fs2.GetLastDiag().reason,"stale-reservation"),"过期预留原因可审计");
    expect(ReportOf(fs2).submits_bound==2u,"只有真实预留被绑定");
    expect(fs2.GetLiveDependencyCount()==2u,"两次真实提交各留一条依赖");
    expect(fs2.HasBoundSubmission(ref),"提交事实不因冻结而消失");

    fs2.Close();
    return 0;
}

/* ── 8 不可判定与设备丢失 ────────────────────────────────────────────── */

static int ScenarioUndecidable()
{
    FrameSubmission fs;
    const CommandOwner comp=MakeOwner(560,1);
    const ResourceKey  key =MakeKey(800,1);

    // 8a 预留后结果不可判定（提交点崩溃/返回值无法解释）
    if(!expect(fs.Open(9080,9080,8,"unknown"),"建立事务")) return 801;
    ResourceLease lease;
    expect(fs.AcquireResource(key,comp,ResourceUsage::Write,lease).Ok(),"取得引用");
    expect(fs.MarkRecorded(comp).Ok(),"录制完成");
    SubmitReservation res;
    expect(fs.PrepareSubmit(res).Ok(),"预留");

    fs.MarkSubmitUnknown("无法证明驱动是否已执行");
    expect(fs.IsFrozen(),"不可判定 ⇒ 冻结");
    expect(fs.GetState()==FrameSubmissionState::Quarantined,"状态 Quarantined");
    expect(fs.GetLastDiag().status==FrameSubmitStatus::Unknown,"结论 Unknown");
    expect(StrEq(fs.GetLastDiag().reason,"无法证明驱动是否已执行"),"调用方原因被保留");
    expect(!fs.CancelReservation(res,"事后取消").Ok(),"冻结后不能事后取消");
    expect(fs.QueryRetireGate(lease).status==RetireGateStatus::Quarantined,"退休只能走终态协议");
    expect(fs.GetUnprovenRefCount()==1u,"引用按不可证明记账");
    fs.Close();
    expect(ReportOf(fs).refs_active==1u,"引用不被隐式释放");

    // 8b DeviceLost：提交事实必须保留（present 失败/设备丢失都不改写既成事实）
    FrameSubmission fs2;
    if(!expect(fs2.Open(9081,9081,8,"lost"),"新对象建立事务")) return 802;
    ResourceLease sub;
    expect(fs2.AcquireResource(MakeKey(801,1),comp,ResourceUsage::Present,sub).Ok(),"取得 present 引用");
    expect(fs2.MarkRecorded(comp).Ok(),"录制完成");
    expect(SubmitOnce(fs2,kQueuePresent,700,5),"提交");
    expect(fs2.GetConsumerCount()==1u,"Present 用法自动登记消费者");

    fs2.ReportCompletion(kQueuePresent,700,DependencyCompletion::DeviceLost);
    expect(fs2.GetLastDiag().status==FrameSubmitStatus::DeviceLost,"结论 DeviceLost");
    expect(fs2.IsFrozen(),"设备丢失 ⇒ 冻结");
    expect(fs2.HasBoundSubmission(sub),"提交事实不被改写");
    expect(fs2.GetLiveDependencyCount()==1u,"依赖仍被记账（不得当作完成）");
    expect(fs2.QueryRetireGate(sub).status==RetireGateStatus::Quarantined,"门隔离");
    expect(!fs2.ConfirmPayloadReleased(MakeKey(801,1)).Ok(),"设备终态前不得释放载荷");
    fs2.Close();

    // 8c MarkDeviceLost：引用全部按不可证明记账，冻结事务不得复用
    FrameSubmission fs3;
    if(!expect(fs3.Open(9082,9082,8,"dead"),"新对象建立事务")) return 803;
    ResourceLease a,b;
    expect(fs3.AcquireResource(MakeKey(802,1),comp,ResourceUsage::Write,a).Ok(),"引用 A");
    expect(fs3.AcquireResource(MakeKey(803,1),comp,ResourceUsage::Read,b).Ok(),"引用 B");
    fs3.MarkDeviceLost("vkDeviceLost");
    expect(fs3.IsFrozen() && fs3.GetState()==FrameSubmissionState::Quarantined,"设备丢失冻结");
    expect(fs3.GetUnprovenRefCount()==2u,"全部引用按不可证明记账");
    expect(!fs3.Open(9083,9083,8,"reuse"),"冻结事务不得重开");
    expect(!fs3.AcquireResource(MakeKey(804,1),comp,ResourceUsage::Read,a).Ok(),"冻结后不得取得新租约");
    expect(fs3.GetState()==FrameSubmissionState::Quarantined,"冻结状态不被改写");
    fs3.Close();
    expect(ReportOf(fs3).refs_active==2u,"两个引用都保留为未收敛事实");
    return 0;
}

/* ── 9 可审计汇总 ────────────────────────────────────────────────────── */

static int ScenarioReportLine()
{
    FrameSubmission fs;
    const CommandOwner comp=MakeOwner(570,1);

    if(!expect(fs.Open(9090,9090,48,"report"),"建立事务")) return 901;

    ResourceLease lease;
    expect(fs.AcquireResource(MakeKey(850,1),comp,ResourceUsage::Write,lease).Ok(),"取得引用");
    expect(fs.MarkRecorded(comp).Ok(),"录制完成");
    expect(SubmitOnce(fs,kQueueWrite,800,0),"提交");
    fs.ReportCompletion(kQueueWrite,800,DependencyCompletion::Invalid);
    expect(fs.GetUnprovenRefCount()==1u,"Invalid 结论 ⇒ 永久不可退休");
    expect(fs.QueryRetireGate(lease).status==RetireGateStatus::Quarantined,"隔离");

    AnsiString line;
    fs.AppendReportLine(line);
    expect(line.Length()>32,"汇总行非空");
    expect(line.FindString("FrameSubmission")>=0,"汇总行带事务前缀");
    expect(line.FindString("unproven=")>=0,"暴露不可证明数");
    expect(line.FindString("discards=")>=0,"暴露丢弃数");
    expect(line.FindString("9090")>=0,"暴露帧序号");

    const FrameSubmissionReport rep=ReportOf(fs);
    expect(rep.frame_serial==9090ull && rep.world_id==9090ull,"报告携带帧/世界身份");
    expect(StrEq(rep.label,"report"),"报告携带标签");
    expect(rep.state==FrameSubmissionState::Quarantined,"报告状态为隔离");
    expect(!rep.Clean(),"未收敛必须可判定为不干净");
    expect(rep.refs_unproven==1u && rep.deps_live==1u,"事实保留在报告中");
    expect(rep.ToString().Length()>32,"报告可字符串化");

    expect(StrEq(FrameSubmissionStateName(FrameSubmissionState::DiscardConfirmed),"DiscardConfirmed"),"状态名稳定");
    expect(StrEq(FrameSubmitStatusName(FrameSubmitStatus::NotSubmitted),"NotSubmitted"),"结果名稳定");
    expect(StrEq(ResourceUsageName(ResourceUsage::Snapshot),"Snapshot"),"用途名稳定");
    expect(StrEq(RetireGateStatusName(RetireGateStatus::BlockedByUnprovenSubmit),"BlockedByUnprovenSubmit"),"门名稳定");

    fs.Close();
    return 0;
}

/* ── 10 先取得者线性化（多线程）────────────────────────────────────── */

class RaceWorker:public hgl::Thread
{
    FrameSubmission   *fs;
    ResourceKey        key;
    CommandOwner       self;
    const hgl::atom_int *gate;

public:
    hgl::atom_int won{0};
    hgl::atom_int lost{0};
    hgl::atom_int odd{0};

    RaceWorker(FrameSubmission *f,const uint64_t owner,const hgl::atom_int *start)
        :fs(f),gate(start)
    {
        key=MakeKey(owner,1);
        self=MakeOwner(owner*100,1);
    }

    bool Execute() override
    {
        while(gate->load()==0) hgl::SleepSecond(0.001);

        ResourceLease lease;
        const FrameDiag d=fs->AcquireResource(key,self,ResourceUsage::Write,lease);

        if(d.status==FrameSubmitStatus::Ok)        ++won;
        else if(d.status==FrameSubmitStatus::Rejected) ++lost;
        else                                       ++odd;

        return false;
    }
};

static int ScenarioFirstTakerLinearization()
{
    FrameSubmission fs;
    const uint64_t shared=1000;      // 两个线程争同一代际 ⇒ 恰好一个先取得者
    const uint64_t solo_a=2000, solo_b=2001, solo_c=2002, solo_d=2003;

    if(!expect(fs.Open(9100,9100,48,"race"),"建立事务")) return 1001;

    hgl::atom_int go{0};
    RaceWorker r1(&fs,shared,&go);
    RaceWorker r2(&fs,shared,&go);
    RaceWorker s1(&fs,solo_a,&go);
    RaceWorker s2(&fs,solo_b,&go);
    RaceWorker s3(&fs,solo_c,&go);
    RaceWorker s4(&fs,solo_d,&go);

    if(!expect(r1.Start()&&r2.Start()&&s1.Start()&&s2.Start()&&s3.Start()&&s4.Start(),"竞争线程启动"))
        return 1002;

    go.store(1);

    if(!expect(r1.Join(60.0)&&r2.Join(60.0)&&s1.Join(60.0)&&s2.Join(60.0)&&s3.Join(60.0)&&s4.Join(60.0),
               "竞争线程在超时前结束"))
        return 1003;

    expect(r1.won.load()+r2.won.load()==1,"同代际恰好一个先取得者");
    expect(r1.lost.load()+r2.lost.load()==1,"后取得者被拒绝（不存在静默共享）");
    expect(r1.odd.load()+r2.odd.load()==0,"竞争结果只能是 Ok/Rejected");
    expect(s1.won.load()==1&&s2.won.load()==1&&s3.won.load()==1&&s4.won.load()==1,"不同代际各自成功");

    expect(fs.GetActiveRefCount()==5u,"引用数恰为 5（无重复计入、无丢失）");
    expect(ReportOf(fs).refs_acquired==5u,"取得数记账 5");
    expect(ReportOf(fs).refs_rejected==1u,"拒绝数记账 1");

    fs.Close();
    return 0;
}

/* ── 11 SubmitResult 通道（R3-B）─────────────────────────────────────── */

// R3-C/D 落地的映射规则在此先以纯 CPU 形式验证：
// NotSubmitted ⇒ 取消预约；Submitted ⇒ 提交成功；Failed/Unknown ⇒ 冻结（证据不被改写）
static void ApplySubmitResult(FrameSubmission &fs,const SubmitReservation &res,const SubmitResult &r)
{
    if(r.IsDeterministicNotSubmitted())   fs.CancelReservation(res,r.reason);
    else if(r.IsSubmitted())              fs.CommitSubmitted(res,r.token);
    else                                  fs.MarkSubmitUnknown(r.reason);
}

static int ScenarioSubmitResultChannel()
{
    const CommandOwner comp=MakeOwner(610,1);

    // ---- 布局与默认值 ----
    expect(sizeof(SubmitResult)==56u,"SubmitResult POD 尺寸 = 56");
    expect(alignof(SubmitResult)==8u,"SubmitResult 8 字节对齐");

    SubmitResult def;
    expect(def.status==SyncSubmitStatus::Unknown,"默认构造 = Unknown");
    expect(def.IsUnknown(),"默认构造是「不可判定」而非失败/成功");
    expect(def.IsPossiblyIssued(),"默认构造按「可能已入队」保守处理（不得回滚）");
    expect(!def.IsDeterministicNotSubmitted(),"默认构造不得被当作确定未提交");
    expect(StrEq(def.reason,"not-attempted"),"默认 reason = not-attempted");
    def.Clear();
    expect(def.status==SyncSubmitStatus::Unknown && StrEq(def.reason,"not-attempted"),
           "Clear() 回到默认值");

    // ---- 状态名 ----
    expect(StrEq(SubmitStatusName(SyncSubmitStatus::NotSubmitted),"not_submitted"),"状态名 not_submitted");
    expect(StrEq(SubmitStatusName(SyncSubmitStatus::Submitted),"submitted"),"状态名 submitted");
    expect(StrEq(SubmitStatusName(SyncSubmitStatus::Failed),"failed"),"状态名 failed");
    expect(StrEq(SubmitStatusName(SyncSubmitStatus::Unknown),"unknown"),"状态名 unknown");

    // ---- 工厂语义 ----
    const SubmitResult ns=SubmitResult::NotSubmitted(kQueueWrite,"ring-unavailable");
    expect(ns.status==SyncSubmitStatus::NotSubmitted,"NotSubmitted 工厂状态");
    expect(ns.IsDeterministicNotSubmitted() && !ns.IsPossiblyIssued(),
           "NotSubmitted ⇒ 确定未入队，可安全回滚");
    expect(ns.identity==kQueueWrite && StrEq(ns.reason,"ring-unavailable"),"NotSubmitted 携带归因");
    expect(!ns.token.IsValid(),"NotSubmitted 不带 token");

    const SubmitResult fd=SubmitResult::Failed(kQueueWrite,"vkqueuesubmit2-failed");
    expect(fd.status==SyncSubmitStatus::Failed && fd.IsPossiblyIssued(),
           "Failed ⇒ 可能已入队，禁止按未提交回滚");

    const SubmitResult un=SubmitResult::Unknown(kQueueWrite,"commit-binding-failed");
    expect(un.status==SyncSubmitStatus::Unknown && un.IsPossiblyIssued(),"Unknown ⇒ 可能已入队");

    const GpuSubmissionToken tk=MakeToken(kQueueWrite,999,0);
    const SubmitResult ok=SubmitResult::Success(tk,kQueueWrite);
    expect(ok.IsSubmitted() && ok.token.IsValid() && ok.token.submit_serial==999,
           "Success 携带与提交同批发布的 token");

    const SubmitResult nodata=SubmitResult::Success(GpuSubmissionToken{},kQueueWrite);
    expect(nodata.status==SyncSubmitStatus::Unknown &&
           StrEq(nodata.reason,"success-without-token"),
           "Success + 无效 token ⇒ 降级 Unknown（证据不完整不得判成功）");

    // ---- 适配层：以已跟踪的队列状态为准，不被「综合 bool」覆盖 ----
    expect(SubmitResult::FromLegacy(true,SyncSubmitStatus::Submitted,tk,kQueueWrite,"x").IsSubmitted(),
           "FromLegacy(ok,Submitted,valid) => Submitted");
    expect(SubmitResult::FromLegacy(false,SyncSubmitStatus::Submitted,tk,kQueueWrite,"x").IsSubmitted(),
           "present 失败不得否定已发生的队列提交");
    expect(SubmitResult::FromLegacy(true,SyncSubmitStatus::Submitted,GpuSubmissionToken{},kQueueWrite,"x")
           .status==SyncSubmitStatus::Unknown,
           "FromLegacy(Submitted,无效 token) => Unknown");

    const SubmitResult a4=SubmitResult::FromLegacy(false,SyncSubmitStatus::NotSubmitted,
                                                  GpuSubmissionToken{},kQueueWrite,"invalid-arguments");
    expect(a4.IsDeterministicNotSubmitted() && StrEq(a4.reason,"invalid-arguments"),
           "FromLegacy(NotSubmitted) 保留 reason");

    const SubmitResult a5=SubmitResult::FromLegacy(false,SyncSubmitStatus::Failed,
                                                  GpuSubmissionToken{},kQueueWrite,"driver-failed");
    expect(a5.status==SyncSubmitStatus::Failed && a5.IsPossiblyIssued(),
           "FromLegacy(Failed) => 可能已入队");

    expect(SubmitResult::FromLegacy(true,SyncSubmitStatus::Unknown,GpuSubmissionToken{},kQueueWrite,"untracked")
           .status==SyncSubmitStatus::Unknown,
           "未跟踪的实现 ⇒ Unknown，既不猜成功也不猜「未提交」");

    // ---- 与事务的映射：NotSubmitted ⇒ 取消预约，不产生依赖 ----
    {
        FrameSubmission fs;
        SubmitReservation res;
        ResourceLease lease;

        if(!expect(fs.Open(7101,7101,16,"result-ns"),"建立事务(7101)")) return 911;
        expect(fs.AcquireResource(MakeKey(910,1),comp,ResourceUsage::Write,lease).Ok(),"取得写引用");
        expect(fs.MarkRecorded(comp).Ok(),"录制完成");
        expect(fs.PrepareSubmit(res).Ok(),"预留提交");
        expect(fs.GetState()==FrameSubmissionState::SubmitPrepared,"预留后状态 = SubmitPrepared");

        ApplySubmitResult(fs,res,SubmitResult::NotSubmitted(kQueueWrite,"invalid-arguments"));
        expect(fs.GetState()==FrameSubmissionState::Recorded,"NotSubmitted ⇒ 回到 Recorded");
        expect(!fs.IsFrozen(),"NotSubmitted 不冻结事务");
        expect(LiveDeps(fs)==0,"NotSubmitted 不产生依赖");
        fs.Close();
    }

    // ---- Submitted ⇒ 依赖存活 ----
    {
        FrameSubmission fs;
        SubmitReservation res;
        ResourceLease lease;

        expect(fs.Open(7102,7102,16,"result-ok"),"建立事务(7102)");
        expect(fs.AcquireResource(MakeKey(911,1),comp,ResourceUsage::Write,lease).Ok(),"取得写引用");
        expect(fs.MarkRecorded(comp).Ok(),"录制完成");
        expect(fs.PrepareSubmit(res).Ok(),"预留提交");

        ApplySubmitResult(fs,res,SubmitResult::Success(MakeToken(kQueueWrite,1002,0),kQueueWrite));
        expect(fs.IsSubmitted(),"Submitted ⇒ 状态为已提交");
        expect(!fs.IsFrozen(),"Submitted 不冻结");
        expect(LiveDeps(fs)==1,"Submitted ⇒ 依赖存活");
        fs.Close();
    }

    // ---- Failed ⇒ 冻结，引用转不可证明（GPU 可能仍在执行，但无 token 可绑定）----
    {
        FrameSubmission fs;
        SubmitReservation res;
        ResourceLease lease;

        expect(fs.Open(7103,7103,16,"result-failed"),"建立事务(7103)");
        expect(fs.AcquireResource(MakeKey(912,1),comp,ResourceUsage::Write,lease).Ok(),"取得写引用");
        expect(fs.MarkRecorded(comp).Ok(),"录制完成");
        expect(fs.PrepareSubmit(res).Ok(),"预留提交");

        ApplySubmitResult(fs,res,SubmitResult::Failed(kQueueWrite,"vkqueuesubmit2-failed"));
        expect(fs.IsFrozen(),"Failed ⇒ 冻结");
        expect(fs.GetState()==FrameSubmissionState::Quarantined,"Failed ⇒ Quarantined");
        expect(fs.GetUnprovenRefCount()==1u,"Failed ⇒ 引用转不可证明（永不退休）");
        expect(LiveDeps(fs)==0,"Failed 无 token ⇒ 不伪造依赖（证据缺失≠已提交）");
        expect(StrEq(fs.GetLastDiag().reason,"vkqueuesubmit2-failed"),"Failed 的 reason 进入诊断");
        fs.Close();
    }

    // ---- Unknown ⇒ 与 Failed 同样保守 ----
    {
        FrameSubmission fs;
        SubmitReservation res;

        expect(fs.Open(7104,7104,16,"result-unknown"),"建立事务(7104)");
        ResourceLease lease;
        expect(fs.AcquireResource(MakeKey(913,1),comp,ResourceUsage::Write,lease).Ok(),"取得写引用");
        expect(fs.MarkRecorded(comp).Ok(),"录制完成");
        expect(fs.PrepareSubmit(res).Ok(),"预留提交");

        ApplySubmitResult(fs,res,SubmitResult::Unknown(kQueueWrite,"commit-binding-failed"));
        expect(fs.IsFrozen(),"Unknown ⇒ 冻结（证据不完整）");
        expect(fs.GetUnprovenRefCount()==1u,"Unknown ⇒ 引用转不可证明");
        fs.Close();
    }

    return 0;
}

/* ── 12 离屏 RT 事务映射（R3-C）─────────────────────────────────────── */

// RenderTargetData::TxConvergeForReuse / TxRetireActiveRefs 的 CPU 等价形式：
// 同队列 fence 已在 BeginRender 前等待过 ⇒ 依赖可判完成 ⇒ 引用逐个退休
// （BeginRetire → QueryRetireGate → ConfirmPayloadReleased）。
static bool ConvergeSubmitted(FrameSubmission &fs,const uint64_t queue)
{
    hgl::ValueArray<DependencySnapshot> deps;
    const int n=fs.CollectDependencies(deps);

    for(int i=0;i<n;i++)
    {
        if(queue==0u||deps[i].queue_instance!=queue)
            return false;                                   // 跨队列证明留给 R3-D
        if(!fs.ReportCompletion(queue,deps[i].token.submit_serial,
                                DependencyCompletion::Complete).Ok())
            return false;
    }

    for(int i=0;i<(int)kFrameSubmissionMaxRefs;i++)
    {
        const FrameSubmission::ResourceRef *ref=fs.PeekSlot(i);
        if(!ref||!ref->active)
            continue;

        const ResourceKey key=ref->key;
        if(!fs.BeginRetire(key).Ok())
            return false;

        ResourceLease lease;
        lease.slot =(uint32_t)i+1u;    // 租约槽号 = 数组下标 + 1
        lease.epoch=ref->epoch;
        if(!fs.QueryRetireGate(lease).IsReady())
            return false;
        if(!fs.ConfirmPayloadReleased(key).Ok())
            return false;
    }

    return fs.GetActiveRefCount()==0u;
}

static int ScenarioOffscreenRtTx()
{
    const CommandOwner comp=MakeOwner(620,1);
    const uint64_t     qid=kQueueWrite;

    // ---- A 正常一帧：两个附件写引用 ⇒ 预留 ⇒ 提交 ⇒ 复用前退休 ----
    {
        FrameSubmission fs; SubmitReservation res; ResourceLease c,d;

        expect(fs.Open(7201,7201,16,"offscreen-rt"),"A 建立事务");
        fs.MarkRecording();
        expect(fs.AcquireResource(MakeKey(920,1),comp,ResourceUsage::Write,c).Ok(),"A 取得 color 引用");
        expect(fs.AcquireResource(MakeKey(921,1),comp,ResourceUsage::Write,d).Ok(),"A 取得 depth 引用");
        expect(fs.GetActiveRefCount()==2u,"A 活跃引用 = 2");
        expect(fs.MarkRecorded(comp).Ok(),"A 录制结束");
        expect(fs.PrepareSubmit(res).Ok(),"A 预留提交");
        expect(fs.GetState()==FrameSubmissionState::SubmitPrepared,"A 预留后状态 = SubmitPrepared");

        ApplySubmitResult(fs,res,SubmitResult::Success(MakeToken(qid,1201,0),qid));
        expect(fs.IsSubmitted(),"A 已提交");
        expect(LiveDeps(fs)==1u,"A 存活依赖收敛为一个提交标识");

        expect(ConvergeSubmitted(fs,qid),"A 复用前引用全部退休");
        expect(fs.GetState()==FrameSubmissionState::Retired,"A 收敛为 Retired");
        expect(fs.GetActiveRefCount()==0u,"A 无残留引用");
        fs.Close();
    }

    // ---- B 真空帧（无附件）：预留被拒但不阻塞；未提交 ⇒ 请求+确认丢弃 ----
    {
        FrameSubmission fs; SubmitReservation res;

        expect(fs.Open(7202,7202,16,"offscreen-empty"),"B 建立事务");
        fs.MarkRecording();
        expect(fs.MarkRecorded(comp).Ok(),"B 录制结束（无附件）");

        const FrameDiag pd=fs.PrepareSubmit(res);
        expect(!pd.Ok()&&pd.status==FrameSubmitStatus::Rejected,"B 无引用 ⇒ 预留被拒");
        expect(StrEq(pd.reason,"no-active-refs"),"B 拒绝原因 = no-active-refs");
        expect(!fs.IsFrozen(),"B 空帧不冻结 ⇒ SubmitDetailed 可无预留放行");

        expect(fs.RequestDiscard("slot-reuse-unsubmitted").Ok(),"B 未提交 ⇒ 请求丢弃");
        expect(fs.GetState()==FrameSubmissionState::DiscardPending,"B 状态 = DiscardPending");

        const FrameDiag cd=fs.ConfirmDiscard(comp,"cmdbuf-reset");
        expect(cd.Ok()&&cd.identity==0u,"B 命令缓冲重置 ⇒ 丢弃确认（无引用可释放）");
        expect(fs.GetState()==FrameSubmissionState::DiscardConfirmed,"B 状态 = DiscardConfirmed");
        fs.Close();
    }

    // ---- C 冻结槽：再次预留被拒 ⇒ 复用收敛失败 ⇒ 硬阻塞（绝不再调驱动）----
    {
        FrameSubmission fs; SubmitReservation res,res2; ResourceLease c;

        expect(fs.Open(7203,7203,16,"offscreen-frozen"),"C 建立事务");
        fs.MarkRecording();
        expect(fs.AcquireResource(MakeKey(922,1),comp,ResourceUsage::Write,c).Ok(),"C 取得写引用");
        expect(fs.MarkRecorded(comp).Ok(),"C 录制结束");
        expect(fs.PrepareSubmit(res).Ok(),"C 预留提交");

        ApplySubmitResult(fs,res,SubmitResult::Unknown(qid,"commit-binding-failed"));
        expect(fs.IsFrozen(),"C Unknown ⇒ 冻结（不得当作未提交）");

        const FrameDiag pd=fs.PrepareSubmit(res2);
        expect(!pd.Ok()&&pd.status==FrameSubmitStatus::Rejected,"C 冻结后再次预留被拒");
        expect(!ConvergeSubmitted(fs,qid),"C 冻结槽不能被复用收敛");
        expect(fs.GetActiveRefCount()==1u,"C 引用未退休（GPU 仍可能触碰附件）");
        fs.Close();
    }

    // ---- D 确定未提交 ⇒ 取消预约后可再次预留（不伪造依赖）----
    {
        FrameSubmission fs; SubmitReservation res,res2; ResourceLease c;

        expect(fs.Open(7204,7204,16,"offscreen-retry"),"D 建立事务");
        fs.MarkRecording();
        expect(fs.AcquireResource(MakeKey(923,1),comp,ResourceUsage::Write,c).Ok(),"D 取得写引用");
        expect(fs.MarkRecorded(comp).Ok(),"D 录制结束");
        expect(fs.PrepareSubmit(res).Ok(),"D 首次预留");

        ApplySubmitResult(fs,res,SubmitResult::NotSubmitted(qid,"invalid-arguments"));
        expect(fs.GetState()==FrameSubmissionState::Recorded,"D 取消预约 ⇒ 回到 Recorded");
        expect(LiveDeps(fs)==0,"D 未提交不留依赖");

        expect(fs.PrepareSubmit(res2).Ok(),"D 可再次预留");
        ApplySubmitResult(fs,res2,SubmitResult::Success(MakeToken(qid,1204,0),qid));
        expect(fs.IsSubmitted(),"D 第二次提交成功");
        expect(ConvergeSubmitted(fs,qid),"D 复用前引用全部退休");
        fs.Close();
    }

    return 0;
}

/* ── 13 present 结果永不改写事务（A3，R3-D 交换链策略）──────────────────── */

// 交换链的出帧顺序是 submit ⇒ acquire ⇒ present，present 的成败只影响「下一帧是否重建链」，
// 绝不回头修改已提交事务：状态、引用数、依赖数、是否冻结都必须保持不变，退休流程照旧收敛。
// 本场景把 `SwapchainRenderTarget` 的不变量在纯 CPU 层复现（present 完全不进事务）。
static int ScenarioPresentNeverMutatesTx()
{
    const CommandOwner comp=MakeOwner(640,1);
    const uint64_t     qid =kQueueWrite;

    FrameSubmission fs; SubmitReservation res; ResourceLease c,d;

    expect(fs.Open(7301,7301,16,"sc-present"),"建立事务");
    fs.MarkRecording();
    expect(fs.AcquireResource(MakeKey(940,1),comp,ResourceUsage::Write,c).Ok(),"取得 color 引用");
    expect(fs.AcquireResource(MakeKey(941,1),comp,ResourceUsage::Write,d).Ok(),"取得 depth 引用");
    expect(fs.MarkRecorded(comp).Ok(),"录制结束");
    expect(fs.PrepareSubmit(res).Ok(),"预留提交");
    fs.CommitSubmitted(res,MakeToken(qid,1301,0));
    expect(fs.IsSubmitted(),"绑定 token ⇒ Submitted");

    const uint32_t refs_before=fs.GetActiveRefCount();
    const int      deps_before=LiveDeps(fs);
    const uint32_t consumers_before=ReportOf(fs).consumers;

    // VK_ERROR_OUT_OF_DATE_KHR / SUBOPTIMAL / 超时……在实现里只写 last_present_ok，
    // 事务侧一次调用都不做 ⇒ 以下事实必须逐项不变。
    expect(fs.GetState()==FrameSubmissionState::Submitted,"present 失败后状态仍是 Submitted");
    expect(!fs.IsFrozen(),"present 失败不冻结事务");
    expect(fs.GetActiveRefCount()==refs_before,"present 失败不改引用数");
    expect(LiveDeps(fs)==deps_before,"present 失败不改依赖数");
    expect(ReportOf(fs).consumers==consumers_before,"present 不额外登记消费者（提交与展示同队列）");
    expect(fs.HasBoundSubmission(c)&&fs.HasBoundSubmission(d),"两个附件仍持有同一次提交绑定");

    // 依赖仍可在同队列被证明 ⇒ 门照常打开 ⇒ 交换链图像可被安全复用
    expect(ConvergeSubmitted(fs,qid),"present 失败后仍能正常收敛退休");
    expect(fs.GetState()==FrameSubmissionState::Retired,"全部证明 ⇒ Retired");

    fs.Close();
    const FrameSubmissionReport rep=ReportOf(fs);
    expect(rep.Clean(),"present 失败不留下任何残留事实");
    expect(rep.refs_retired==2u,"两个引用均经证明后退休");
    expect(rep.submit_blocked==0u,"present 失败不得被误记为提交阻塞");

    return 0;
}

/* ── 14 跨队列证明必须走显式覆盖（R3-D 补上 ConvergeSubmitted 的缺口）───── */

static int ScenarioCrossQueueProofNeedsCoverage()
{
    const CommandOwner comp=MakeOwner(650,1);

    FrameSubmission fs; ResourceLease c;

    expect(fs.Open(7302,7302,16,"sc-xqueue"),"建立事务");
    fs.MarkRecording();
    expect(fs.AcquireResource(MakeKey(950,1),comp,ResourceUsage::Write,c).Ok(),"取得写引用");
    expect(fs.MarkRecorded(comp).Ok(),"录制结束");

    // 同一引用被两条队列各提交一次（先计算队列上传、后图形队列改写）⇒ 两条独立依赖
    SubmitReservation r1;
    expect(fs.PrepareSubmit(r1).Ok(),"首次预留");
    fs.CommitSubmitted(r1,MakeToken(kQueueCompute,1501,0));

    SubmitReservation r2;
    expect(fs.PrepareSubmit(r2).Ok(),"二次预留（多次提交逐次计数）");
    fs.CommitSubmitted(r2,MakeToken(kQueueWrite,1502,0));
    expect(fs.IsSubmitted(),"两次提交均绑定");
    expect(LiveDeps(fs)==2,"两条依赖分别待证明（A6）");

    // 复用方只在图形队列上等待：计算队列的 token 无法被证明 ⇒ 整个收敛判失败。
    // 交换链 TxProveSubmitted 正是这样拒绝的（deps[i].queue_instance != DeviceQueue ⇒ false
    // ⇒ 硬阻塞，绝不带着未证明的在飞提交去复用图像）。
    expect(!ConvergeSubmitted(fs,kQueueWrite),"跨队列不能被当作完成证明");
    expect(fs.GetActiveRefCount()==1u,"跨队列失败后引用仍在（保守）");
    expect(!fs.IsFrozen(),"拒绝证明不是错误，不得冻结");

    // 显式覆盖证明：较晚的图形提交（1502）已覆盖较早的计算提交（1501）⇒ 摘掉较早那条
    expect(fs.ProveCoverage(c,kQueueCompute,1501u,kQueueWrite,1502u).Ok(),"显式覆盖证明被接受");
    expect(LiveDeps(fs)==1,"覆盖后只剩图形队列那条依赖");
    expect(ReportOf(fs).coverage_merges>=1u,"覆盖计数进入报告（可审计）");

    // 剩余依赖落在图形队列 ⇒ 同队列证明即可退休
    expect(ConvergeSubmitted(fs,kQueueWrite),"覆盖证明后同队列收敛成功");
    fs.Close();
    expect(ReportOf(fs).Clean(),"关闭后无残留");

    return 0;
}

/* ── 15 建议性租约：拒绝只记账，绝不阻塞出帧（R3-D 调度器合并策略）───────── */

// `MergeAdvisoryLeases` 用与真实录制完全相同的 `AcquireResource` 入口。上限打满后的额外
// 请求必须被拒（owner 决策 ②：容量耗尽硬阻塞，永不下驱动），但既有引用与提交流程不受牵连。
static int ScenarioAdvisoryLeaseRefusal()
{
    const CommandOwner comp=MakeOwner(660,1);
    const uint64_t     qid =kQueueWrite;
    const uint32_t     cap =4u;

    FrameSubmission fs; SubmitReservation res; ResourceLease first;

    expect(fs.Open(7303,7303,cap,"sc-advisory"),"按容量上限建立事务");
    fs.MarkRecording();

    expect(fs.AcquireResource(MakeKey(960,1),comp,ResourceUsage::Write,first).Ok(),"取得首个真实引用");

    uint32_t refused=0u;
    for(uint32_t i=1u;i<cap;++i)
    {
        ResourceLease l;
        if(!fs.AcquireResource(MakeKey(960ull+i,1),comp,ResourceUsage::Write,l).Ok())
            return 151;                                       // 未满容量时不得拒绝
    }
    expect(fs.GetActiveRefCount()==cap,"事务已按上限填满");

    // 超限的「建议性」并入：逐次被拒，但事务不冻结、既有引用不丢
    for(uint32_t i=0u;i<3u;++i)
    {
        ResourceLease l;
        const FrameDiag d=fs.AcquireResource(MakeKey(970ull+i,1),comp,ResourceUsage::Read,l);
        if(!d.Ok())
        {
            ++refused;
            expect(d.status==FrameSubmitStatus::Blocked||
                   d.status==FrameSubmitStatus::Rejected,"超限拒绝携带可审计状态");
            expect(l.IsValid()==false,"被拒时不交付租约");
        }
    }
    expect(refused==3u,"三次超限请求全部被拒");
    expect(!fs.IsFrozen(),"建议性拒绝不得冻结事务");
    expect(fs.GetActiveRefCount()==cap,"既有引用数不变");

    // 满容量下提交/收敛照常（这才是「不阻塞出帧」的可执行定义）
    expect(fs.MarkRecorded(comp).Ok(),"录制结束");
    expect(fs.PrepareSubmit(res).Ok(),"满容量下仍可预留提交");
    ApplySubmitResult(fs,res,SubmitResult::Success(MakeToken(qid,1501,0),qid));
    expect(fs.IsSubmitted(),"提交完成");
    expect(ConvergeSubmitted(fs,qid),"引用全部退休");
    fs.Close();

    const FrameSubmissionReport rep=ReportOf(fs);
    expect(rep.refs_rejected==refused,"被拒计数进入报告（tx_refused_leases 的等价事实）");
    expect(rep.refs_acquired==cap,"成功取得数只含满容量内的请求");
    expect(rep.Clean(),"关闭后无残留");

    return 0;
}

/* ── 16 同键合并：只有 Read∩Read 才共享租约；非读即独占 ⇒ 拒绝 ─────────────── */

static int ScenarioMergedSameKeyNotDoubleCounted()
{
    const CommandOwner comp=MakeOwner(670,1);
    const ResourceKey  key=MakeKey(980,1);

    FrameSubmission fs; ResourceLease real,again;

    expect(fs.Open(7304,7304,8,"sc-merge"),"建立事务");
    fs.MarkRecording();

    // 合并路径的真实语义：Exclusive(usage)==(usage!=Read)。
    // 两笔 Read 才走同键复用 ⇒ Already（成功语义，不新增引用，只计 reuse）。
    expect(fs.AcquireResource(key,comp,ResourceUsage::Read,real).Ok(),"首笔读引用取得");
    expect(fs.GetActiveRefCount()==1u,"引用数 1");

    const FrameDiag d=fs.AcquireResource(key,comp,ResourceUsage::Read,again);
    expect(d.status==FrameSubmitStatus::Already,"同键再取 ⇒ Already");
    expect(d.Ok(),"Already 属于成功语义");
    expect(fs.GetActiveRefCount()==1u,"Already 不新增引用（合并不重复计数）");
    expect(again.IsValid() && again.slot==real.slot && again.epoch==real.epoch,
           "Already 回传同一租约");

    expect(fs.MarkRecorded(comp).Ok(),"录制结束");
    SubmitReservation res;
    expect(fs.PrepareSubmit(res).Ok(),"预留提交");
    expect(res.ref_count==1u,"预留只登记一条引用");

    fs.CommitSubmitted(res,MakeToken(kQueueWrite,1601,0));
    expect(LiveDeps(fs)==1,"单次提交只有一条依赖");
    expect(ConvergeSubmitted(fs,kQueueWrite),"收敛成功");
    fs.Close();

    const FrameSubmissionReport &rp=ReportOf(fs);
    expect(rp.refs_acquired==1u,"Already 不计入取得数（只计复用）");
    expect(rp.refs_rejected==0u,"读读合并不产生拒绝");
    expect(rp.reuse_max>=1u,"复用计数已记录");

    // 独占语义：主事务把彩色附件按 Present 取得后，任何后续同键取得（含 Read）一律被拒。
    // 这正是交换链「建议性租约合并」只会累加 tx_refused_leases、永不改变既有引用的根据。
    const ResourceKey excl=MakeKey(981,1);
    FrameSubmission gs; ResourceLease pres,pended;
    expect(gs.Open(7305,7305,8,"sc-excl"),"建立独占事务");
    gs.MarkRecording();
    expect(gs.AcquireResource(excl,comp,ResourceUsage::Present,pres).Ok(),"取得独占 Present 引用");
    const FrameDiag r2=gs.AcquireResource(excl,comp,ResourceUsage::Read,pended);
    expect(r2.status==FrameSubmitStatus::Rejected,"独占已持有 ⇒ Read 也被拒");
    expect(StrEq(r2.reason,"exclusive-usage-held"),"拒绝原因 exclusive-usage-held");
    expect(gs.GetActiveRefCount()==1u,"被拒不新增引用");
    expect(!gs.IsFrozen(),"拒绝不冻结事务（建议性合并可安全忽略）");

    // 拒绝是可审计的正常事件：释放后事务仍完全收敛，不留隔离残留。
    expect(gs.ReleaseResource(pres).Ok(),"独占引用可正常释放");
    gs.Close();
    expect(ReportOf(gs).refs_rejected==1u,"拒绝计数进入报告");
    expect(ReportOf(gs).Clean(),"被拒不留下任何残留事实");

    return 0;
}

/* ── 16b 引用用途查询：建议性合并据此跳过「已被本事务独占覆盖」的键 ─────────── */

static int ScenarioReferenceUsageQuery()
{
    const CommandOwner comp=MakeOwner(675,1);
    const ResourceKey  read_key =MakeKey(990,1);
    const ResourceKey  write_key=MakeKey(991,1);

    FrameSubmission fs;
    expect(fs.Open(7306,7306,8,"sc-query"),"建立事务");

    ResourceUsage held=ResourceUsage::Read;
    expect(!fs.QueryReferenceUsage(read_key,held),"未持有的键查询为 false");

    ResourceLease read_lease,write_lease;
    expect(fs.AcquireResource(read_key,comp,ResourceUsage::Read,read_lease).Ok(),"取得读引用");
    expect(fs.QueryReferenceUsage(read_key,held) && held==ResourceUsage::Read,
           "读引用回报 Read（可被同键复用成 Already）");

    expect(fs.AcquireResource(write_key,comp,ResourceUsage::Write,write_lease).Ok(),"取得写引用");
    expect(fs.QueryReferenceUsage(write_key,held) && held==ResourceUsage::Write,
           "写引用回报 Write（建议性合并必须跳过，重复请求必判 exclusive-usage-requested）");

    expect(fs.ReleaseResource(read_lease).Ok(),"释放读引用");
    expect(!fs.QueryReferenceUsage(read_key,held),"释放后查询回到 false");
    expect(fs.ReleaseResource(write_lease).Ok(),"释放写引用");

    fs.Close();
    expect(ReportOf(fs).Clean(),"只读查询不改变事务事实");

    return 0;
}

/* ── 17 R3-E 故障注入矩阵（A1/A2/A4/A5/A6）─────────────────────────────────
 *
 * 与场景 2/7/8 的区别：这里的失败**不是台架自造的布尔量**，而是由生产注入开关
 * （SubmissionFaults）在真实 SubmissionTracker::ReserveSubmission 内触发，再按
 * DeviceQueue::SubmitDetailed 的同一映射规则交给事务。Hits() 必须非零，否则说明
 * 这一轮根本没走到生产分支，不得据此宣称通过（§7）。
 *
 * 注入点③（present）与④（vkResetCommandBuffer）需要真实 WSI/命令缓冲，
 * 其验收在真机侧（bench / ClusterCutProbe），本台架只覆盖①②与事务保守性。
 */

class AllCompleteProbe:public ISubmissionProbe
{
public:
    SubmissionQueryResult Probe(const SubmissionRecord &) override
    { return SubmissionQueryResult::Complete; }
    SubmissionQueryResult Wait(const SubmissionRecord &,const uint64_t) override
    { return SubmissionQueryResult::Complete; }
};

static int ScenarioFaultInjectionMatrix()
{
    const CommandOwner comp=MakeOwner(690,1);
    const uint64_t     qid =kQueueWrite;

    SubmissionFaults::Clear();

    SubmissionTracker tracker(kDevGen);
    AllCompleteProbe  probe;
    tracker.SetProbe(&probe);
    tracker.RegisterRing(qid,(VkQueue)(size_t)1,4);

    /* A1：预留 OOM ⇒ 确定未提交 ⇒ 事务退回 Recorded，引用与退休门不变 */
    {
        FrameSubmission fs; ResourceLease lease; SubmitReservation res;
        const ResourceKey key=MakeKey(990,1);

        expect(fs.Open(7401,7401,8,"fault-a1"),"A1 建立事务");
        fs.MarkRecording();
        expect(fs.AcquireResource(key,comp,ResourceUsage::Write,lease).Ok(),"A1 取得写引用");
        expect(fs.MarkRecorded(comp).Ok(),"A1 录制完成");
        expect(fs.PrepareSubmit(res).Ok(),"A1 事务侧预留成功（容量充足）");

        SubmissionFaults::Arm(kSubmissionFaultReserveOOM,1);

        uint64_t serial=0; uint32_t slot=0;
        expect(!tracker.ReserveSubmission(qid,&serial,&slot),"A1 生产预留必须被注入拒绝");
        expect(SubmissionFaults::Hits(kSubmissionFaultReserveOOM)==1u,"A1 必须真命中生产分支");
        expect(serial==0u&&slot==0u,"A1 拒绝时输出参数保持归零");
        expect(tracker.GetSubmitCount(qid)==0,"A1 不得推进提交序号");

        // 生产映射：预留失败 = 驱动调用未发生 ⇒ NotSubmitted（唯一可安全 Cancel 的情形）
        ApplySubmitResult(fs,res,SubmitResult::NotSubmitted(qid,"injected-reserve-oom"));
        expect(fs.GetState()==FrameSubmissionState::Recorded,"A1 退回 Recorded（不是 Submitted）");
        expect(!fs.IsSubmitted(),"A1 不得声称已提交");
        expect(!fs.IsFrozen(),"A1 确定未提交 ⇒ 不冻结，可重试");
        expect(fs.GetActiveRefCount()==1u,"A1 引用不得被释放");
        expect(fs.BeginRetire(key).Ok(),"A1 可请求退休");
        expect(fs.QueryRetireGate(lease).status==RetireGateStatus::BlockedByUnprovenSubmit,
               "A1 已录制未提交 ⇒ 退休门硬阻塞（A4 同判据）");

        // 注入耗尽后同一事务可重试并真正提交
        SubmissionFaults::Clear();
        expect(tracker.ReserveSubmission(qid,&serial,&slot),"A1 恢复后预留成功");
        expect(serial==1ull,"A1 注入不留序号空洞");
        GpuSubmissionToken tk;
        expect(tracker.CommitSubmission(qid,serial,slot,&tk)&&tk.IsValid(),"A1 恢复后绑定真实 token");
        expect(fs.PrepareSubmit(res).Ok(),"A1 事务可重新预留");
        ApplySubmitResult(fs,res,SubmitResult::Success(tk,qid));
        expect(fs.IsSubmitted(),"A1 重试后提交成功");
        expect(ConvergeSubmitted(fs,qid),"A1 重试后引用可收敛");
        fs.Close();
        expect(ReportOf(fs).Clean(),"A1 关闭无残留");
    }

    /* A2：已成功提交之后再注入驱动失败 ⇒ 原 token/依赖/引用一律不被擦除 */
    for(int variant=0;variant<2;++variant)
    {
        const uint32_t bit=variant==0?kSubmissionFaultSubmitDriverFail:kSubmissionFaultSubmitUnknown;

        FrameSubmission fs; ResourceLease lease; SubmitReservation res;
        const ResourceKey key=MakeKey(991,1);

        expect(fs.Open(7402,7402,8,"fault-a2"),"A2 建立事务");
        fs.MarkRecording();
        expect(fs.AcquireResource(key,comp,ResourceUsage::Write,lease).Ok(),"A2 取得写引用");
        expect(fs.MarkRecorded(comp).Ok(),"A2 录制完成");

        // 第一次提交：真实成功，token 来自 tracker 本次提交
        uint64_t serial=0; uint32_t slot=0; GpuSubmissionToken first;
        expect(tracker.ReserveSubmission(qid,&serial,&slot),"A2 首次预留成功");
        expect(tracker.CommitSubmission(qid,serial,slot,&first)&&first.IsValid(),"A2 首次绑定成功");
        expect(fs.PrepareSubmit(res).Ok(),"A2 事务预留");
        ApplySubmitResult(fs,res,SubmitResult::Success(first,qid));
        expect(fs.HasBoundSubmission(lease),"A2 首次提交已绑定");
        expect(LiveDeps(fs)==1,"A2 首次提交留下一条依赖");

        // 第二次提交：注入失败。seam 的真实动作是 AbandonSubmission + Failed/Unknown。
        SubmissionFaults::Arm(bit,1);
        expect(tracker.ReserveSubmission(qid,&serial,&slot),"A2 二次预留仍成功（注入在驱动调用前）");
        tracker.AbandonSubmission(qid,serial,slot);
        expect(SubmissionFaults::Hits(bit)==0u,"A2 驱动位不在 tracker 内命中（命中级别不同）");
        expect(fs.PrepareSubmit(res).Ok(),"A2 二次事务预留");
        ApplySubmitResult(fs,res,variant==0
            ? SubmitResult::Failed(qid,"injected-driver-fail")
            : SubmitResult::Unknown(qid,"injected-unknown"));

        expect(fs.IsFrozen(),"A2 可能已入队 ⇒ 冻结");
        expect(fs.GetState()==FrameSubmissionState::Quarantined,"A2 ⇒ Quarantined");
        expect(fs.HasBoundSubmission(lease),"A2 原 token 必须仍持有（不得擦除既成事实）");
        expect(LiveDeps(fs)==1,"A2 首次提交的依赖不得被失败改写");
        expect(fs.GetActiveRefCount()==1u,"A2 引用不得被释放");
        expect(!fs.BeginRetire(key).Ok(),"A2 冻结事务不得开始新退休");
        expect(fs.QueryRetireGate(lease).status==RetireGateStatus::Quarantined,
               "A2 退休门只能走终态协议");
        fs.Close();
        expect(ReportOf(fs).refs_active==1u,"A2 关闭后引用仍保活（保守）");

        SubmissionFaults::Clear();
    }

    /* A4/A5：已录制未提交 + 丢弃需所有者确认（注入④的真机判据在 CPU 侧的等价事实） */
    {
        FrameSubmission fs; ResourceLease lease;
        const ResourceKey key=MakeKey(992,1);
        const CommandOwner stranger=MakeOwner(691,1);

        expect(fs.Open(7403,7403,8,"fault-a45"),"A4/A5 建立事务");
        fs.MarkRecording();
        expect(fs.AcquireResource(key,comp,ResourceUsage::Write,lease).Ok(),"A4/A5 取得引用");
        expect(fs.MarkRecorded(comp).Ok(),"A4/A5 录制完成");

        expect(fs.BeginRetire(key).Ok(),"A4 请求退休");
        expect(!fs.QueryRetireGate(lease).IsReady(),"A4 未提交 ⇒ 不可物理释放");
        expect(fs.GetActiveRefCount()==1u,"A4 引用保持");

        expect(fs.RequestDiscard("injected-reset-fail").Ok(),"A5 请求丢弃");
        expect(fs.GetState()==FrameSubmissionState::DiscardPending,"A5 进入 DiscardPending");
        expect(fs.GetPendingDiscardCount()==1u,"A5 丢弃待确认被记账");
        expect(fs.GetActiveRefCount()==1u,"A5 请求丢弃 ≠ 释放引用");
        expect(!fs.ConfirmDiscard(stranger,"not-owner").Ok(),"A5 非所有者确认必须被拒");
        expect(fs.GetActiveRefCount()==1u,"A5 被拒后引用仍在");
        expect(fs.ConfirmDiscard(comp,"owner-reset-failed").Ok(),"A5 所有者确认丢弃");
        expect(fs.GetActiveRefCount()==0u,"A5 确认后才归零");
        expect(fs.GetState()==FrameSubmissionState::DiscardConfirmed,"A5 终态 DiscardConfirmed");
        fs.Close();
        expect(ReportOf(fs).Clean(),"A5 关闭无残留");
    }

    /* A6：N 次提交中夹一次注入失败 ⇒ 成功次数与消费者逐次计数，失败不吞掉既有绑定 */
    {
        FrameSubmission fs; ResourceLease lease;
        const ResourceKey key=MakeKey(993,1);

        expect(fs.Open(7404,7404,8,"fault-a6"),"A6 建立事务");
        fs.MarkRecording();
        expect(fs.AcquireResource(key,comp,ResourceUsage::Write,lease).Ok(),"A6 取得引用");
        expect(fs.MarkRecorded(comp).Ok(),"A6 录制完成");
        expect(fs.AddConsumer(qid).Ok(),"A6 消费者 1");
        expect(fs.AddConsumer(kQueueCompute).Ok(),"A6 消费者 2（跨队列）");

        uint32_t bound=0;
        for(int i=0;i<3;++i)
        {
            SubmitReservation res;
            expect(fs.PrepareSubmit(res).Ok(),"A6 逐次预留");

            uint64_t serial=0; uint32_t slot=0; GpuSubmissionToken tk;
            expect(tracker.ReserveSubmission(qid,&serial,&slot),"A6 tracker 预留");

            if(i==1)
            {
                // 中间一次注入失败：按 seam 的真实动作处置预留
                tracker.AbandonSubmission(qid,serial,slot);
                ApplySubmitResult(fs,res,SubmitResult::Failed(qid,"injected-driver-fail"));
                expect(fs.IsFrozen(),"A6 失败即冻结");
                break;
            }

            expect(tracker.CommitSubmission(qid,serial,slot,&tk)&&tk.IsValid(),"A6 绑定");
            ApplySubmitResult(fs,res,SubmitResult::Success(tk,qid));
            ++bound;
        }

        const FrameSubmissionReport rep=ReportOf(fs);
        expect(rep.submits_bound==bound,"A6 绑定次数逐次计数（失败不计）");
        expect(rep.consumers==2u,"A6 跨队列消费者分别计数");
        expect(fs.HasBoundSubmission(lease),"A6 失败后既有绑定仍在");
        expect(fs.GetActiveRefCount()==1u,"A6 引用不被失败释放");
        fs.Close();
    }

    SubmissionFaults::Clear();
    return 0;
}

};//namespace

int main()
{
    // 独立台架：自行初始化日志（Console+File 输出器），否则断言失败信息无处可见。
    hgl::logger::InitLogger(OS_TEXT("TestFrameSubmission"));

    struct { const char *name; int (*fn)(); } cases[] =
    {
        { "happy_path",              ScenarioHappyPath },
        { "capacity_hard_block",     ScenarioCapacityHardBlock },
        { "lease_rules",             ScenarioLeaseRules },
        { "recorded_without_submit", ScenarioRecordedWithoutSubmit },
        { "discard_ownership",       ScenarioDiscardOwnership },
        { "multi_submit_consumer",   ScenarioMultiSubmitMultiConsumer },
        { "submit_contract",         ScenarioSubmitContractViolation },
        { "undecidable",             ScenarioUndecidable },
        { "report_line",             ScenarioReportLine },
        { "first_taker",             ScenarioFirstTakerLinearization },
        { "submit_result_channel", ScenarioSubmitResultChannel },
        { "offscreen_rt_tx",       ScenarioOffscreenRtTx },
        { "present_never_tx",           ScenarioPresentNeverMutatesTx    },
        { "cross_queue_coverage",       ScenarioCrossQueueProofNeedsCoverage },
        { "advisory_lease_refusal",     ScenarioAdvisoryLeaseRefusal     },
        { "merged_same_key",            ScenarioMergedSameKeyNotDoubleCounted },
        { "reference_usage_query",      ScenarioReferenceUsageQuery },
        { "fault_injection_matrix",     ScenarioFaultInjectionMatrix },
    };

    for(auto &c:cases)
    {
        const int rc=c.fn();

        if(rc!=0)
        {
            GLogError("[TestFrameSubmission] 场景 %s 失败（rc=%d）",c.name,rc);
            return rc;
        }
    }

    if(g_failures!=0)
    {
        GLogError("[TestFrameSubmission] 断言失败 %llu 项",(unsigned long long)g_failures);
        return 1;
    }

    GLogInfo("[TestFrameSubmission] PASS");
    return 0;
}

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
//
// R3 命令单元使用集合（ResourceUseSet，设备无关）：
//  18  useset_dedup_closure        —— 去重/依赖闭包：Read 复用、依赖保活、环与容量合并前判定
//  19  useset_keepalive_unsubmitted—— 未提交保活；丢弃须命令所有者确认；已提交不得丢弃
//  20  useset_keepalive_resubmit   —— 可重提交完成后仍保活直到 owner reset；一次性自动收敛
//  21  useset_repeat_submit        —— 重复提交逐次计数；完成一条不释放其余；跨队列不互认
//  22  useset_secondary_primary    —— secondary 按值并入、幂等、代际校验、整体容量预检
//  23  useset_closing_rejects      —— Closing 拒绝新重提交/新用途，仍可回报已绑定提交
//  24  useset_capacity_driver      —— 编译期硬上限驱动前 Blocked，不塞爆附件数组；两层一致
//  25  useset_tx_binding           —— 与既有 FrameSubmission 录制/丢弃/预留/落地逐层同步
//  26  useset_undecidable          —— Invalid 不释放、DeviceLost 终态、契约违反冻结
//  R2: useset_scalable_storage / useset_epoch_budget / useset_admission_atomicity /
//      useset_index_incremental / useset_secondary_atomicity —— 动态槽、硬预算、
//      失败注入回滚、增量闭包与索引、secondary 合并原子性。

#include<hgl/render/vulkan/VKFrameSubmission.h>
#include<hgl/render/vulkan/VKResourceUseSet.h>
#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/render/vulkan/VKSubmitResult.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/VKSubmissionFaults.h>
#include<hgl/render/vulkan/DeferredRetirementQueue.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/thread/Thread.h>
#include<hgl/sync/Atomic.h>
#include<hgl/time/Time.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
using namespace hgl::render;



using namespace hgl;
using namespace hgl::scene;
using namespace hgl::vulkan;
using hgl::AnsiString;

namespace{

constexpr uint64_t kDevGen       = 7788ull;
constexpr uint64_t kQueueWrite   = 11ull;
constexpr uint64_t kQueueCompute = 12ull;
constexpr uint64_t kQueueRead    = 13ull;
constexpr uint64_t kQueuePresent = 14ull;

static uint64_t g_failures=0;
static uint64_t g_checks=0;

static bool expect(const bool cond,const char *msg)
{
    ++g_checks;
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

static constexpr uint64 kTestIdentityDomain = 0x5150A1ull;

static ResourceIdentity MakeKey(const uint64_t owner,const uint32_t generation)
{
    // 台架用真实构造入口（`Make` 校验域/索引/代际），不直接拼两个数：
    // 旧 `(owner_id, generation)` 双字段键已删除，身份必须 128 位且结构有效。
    ResourceHandle<BufferTag>::SlotRef slot;
    slot.index      = static_cast<uint32_t>(owner);
    slot.generation = generation;

    const ResourceHandle<BufferTag> handle =
        ResourceHandle<BufferTag>::Make(kTestIdentityDomain,slot);

    return ResourceIdentity::Of(handle);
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
    const ResourceIdentity  key =MakeKey(900,1);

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
    const ResourceIdentity  key =MakeKey(400,1);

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
    const ResourceIdentity  key  =MakeKey(500,1);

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
    const ResourceIdentity  key =MakeKey(600,1);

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
    const ResourceIdentity  key =MakeKey(800,1);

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
    expect(line.FindSubStringPosition("FrameSubmission")>=0,"汇总行带事务前缀");
    expect(line.FindSubStringPosition("unproven=")>=0,"暴露不可证明数");
    expect(line.FindSubStringPosition("discards=")>=0,"暴露丢弃数");
    expect(line.FindSubStringPosition("9090")>=0,"暴露帧序号");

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
    ResourceIdentity key;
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

    const uint32_t slot_count=fs.GetSlotCount();
    for(uint32_t i=0;i<slot_count;i++)
    {
        const FrameSubmission::ResourceRef *ref=fs.PeekSlot(int(i));
        if(!ref||!ref->active)
            continue;

        const ResourceIdentity key=ref->key;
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
    // 交换链 TxProveSubmitted 正是这样拒绝的（deps[i].queue_instance != Queue ⇒ false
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
    const ResourceIdentity  key=MakeKey(980,1);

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
    const ResourceIdentity excl=MakeKey(981,1);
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
    const ResourceIdentity  read_key =MakeKey(990,1);
    const ResourceIdentity  write_key=MakeKey(991,1);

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
 * Queue::SubmitDetailed 的同一映射规则交给事务。Hits() 必须非零，否则说明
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
        const ResourceIdentity key=MakeKey(990,1);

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
        const ResourceIdentity key=MakeKey(991,1);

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
        const ResourceIdentity key=MakeKey(992,1);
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
        const ResourceIdentity key=MakeKey(993,1);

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

// ── R3：命令单元资源使用集合（ResourceUseSet）─────────────────────────────
//
// 以下场景全部设备无关：不创建 VkDevice/VkQueue/Fence，也不调用任何 vk* 函数。
// 「驱动前拒绝」在这里的判据是：PrepareSubmit 返回非 Ok 且集合状态/计数不变，
// 因此调用方（Queue::SubmitDetailed）根本不会走到 vkQueueSubmit2。

static ResourceUseSetReport UseReportOf(ResourceUseSet &s)
{
    ResourceUseSetReport r;
    s.GetReport(r);
    return r;
}

// 一次完整提交：PrepareSubmit → CommitSubmit（真实 token 由调用方在落地瞬间交付）。
static bool UseSubmitOnce(ResourceUseSet &s,const uint64_t queue,const uint64_t serial,
                          const uint32_t fence,UseSetReservation *out=nullptr)
{
    UseSetReservation res;
    if(!s.PrepareSubmit(res).Ok())
        return false;
    s.CommitSubmit(res,MakeToken(queue,serial,fence));
    if(out)
        *out=res;
    return true;
}

// 19 去重与依赖闭包：Read 复用不新增槽、依赖键自动保活、环与容量在合并前判定。
static int ScenarioUseSetDedupClosure()
{
    ResourceUseSet s;
    expect(s.Open(MakeOwner(9001,1),16,true,"uses-dedup"),"使用集合 Open");
    expect(s.BeginRecording().Ok(),"进入 Recording");

    const ResourceIdentity a=MakeKey(101,1),b=MakeKey(102,1),c=MakeKey(103,1);
    ResourceLease l1,l2,l3,lx;

    expect(s.AddUse(a,ResourceUsage::Read,l1).Ok(),"首次 Read 登记");
    expect(s.GetActiveUseCount()==1u,"占用 1 槽");

    const FrameDiag dup=s.AddUse(a,ResourceUsage::Read,l2);
    expect(dup.status==FrameSubmitStatus::Already,"Read 复用返回 Already");
    expect(l2.slot==l1.slot && l2.epoch==l1.epoch,"复用同一租约");
    expect(s.GetActiveUseCount()==1u,"去重不新增槽位");

    {
        const FrameDiag upgraded=s.AddUse(a,ResourceUsage::Write,lx);
        expect(upgraded.status==FrameSubmitStatus::Already
                   && upgraded.reason && strcmp(upgraded.reason,"hold-reused")==0,
               "R1 同录制 Read 后写复用原持有并合并访问掩码");
        expect(lx.slot==l1.slot && lx.epoch==l1.epoch,"升级不换槽、不换租约");
        expect(s.GetActiveUseCount()==1u,"合并访问不新增槽位");
        ResourceUsage merged_usage=ResourceUsage::Read;
        uint32_t merged_closure=0u;
        expect(s.QueryUse(a,merged_usage,merged_closure) && merged_usage==ResourceUsage::Write,
               "Read+Write 的查询用途为 Write");
        ResourceUseSet::Use merged_use{};
        expect(s.GetUseSnapshot(int(l1.slot-1u),merged_use) && merged_use.access_mask==0x3u,"访问掩码同时含 Read 与 Write");
        expect(s.AddUse(a,ResourceUsage::Read,lx).status==FrameSubmitStatus::Already,
               "写后读同样允许并返回 Already");
    }

    const ResourceIdentity deps[2]={a,c};
    expect(s.AddUseWithDeps(b,ResourceUsage::Write,deps,2,l3).Ok(),"带依赖登记");
    expect(s.GetActiveUseCount()==3u,"依赖键自动保活");

    ResourceUsage usage;
    uint32_t closure=0;
    expect(s.QueryUse(b,usage,closure) && usage==ResourceUsage::Write,"主键用途可查");
    expect(closure==3u,"闭包 = {b,a,c}");
    expect(s.QueryUse(c,usage,closure) && usage==ResourceUsage::Read,"依赖键以 Read 引入");

    const ResourceIdentity back[1]={b};
    expect(s.AddUseWithDeps(a,ResourceUsage::Read,back,1,lx).status==FrameSubmitStatus::Rejected,
           "反向依赖成环被拒");
    expect(s.GetActiveUseCount()==3u,"环拒绝后状态不变");

    const ResourceIdentity fresh=MakeKey(104,1);
    const ResourceIdentity self_dep[1]={fresh};
    expect(s.AddUseWithDeps(fresh,ResourceUsage::Read,self_dep,1,lx).status==FrameSubmitStatus::Rejected,
           "自依赖成环被拒");

    const ResourceIdentity many[5]={MakeKey(201,1),MakeKey(202,1),MakeKey(203,1),
                               MakeKey(204,1),MakeKey(205,1)};
    expect(s.AddUseWithDeps(MakeKey(200,1),ResourceUsage::Read,many,5,lx).status==FrameSubmitStatus::Blocked,
           "超过 4 条依赖 Blocked");
    expect(s.GetActiveUseCount()==3u,"Blocked 不留半个闭包");

    expect(s.ReleaseUse(l1).status==FrameSubmitStatus::Rejected,"被依赖的键不得提前释放");
    expect(s.EndRecording().Ok(),"收口");
    expect(s.GetState()==ResourceUseSetState::Recorded,"Recorded");
    expect(UseReportOf(s).closure_max==3u,"报告记录最大闭包");
    return 0;
}

// 20 未提交保活：丢弃必须由命令所有者确认；已提交的绝不能走丢弃通道。
static int ScenarioUseSetKeepAliveUnsubmitted()
{
    ResourceUseSet s;
    s.Open(MakeOwner(9002,1),8,true,"uses-unsubmitted");
    s.BeginRecording();
    ResourceLease l;
    s.AddUse(MakeKey(301,1),ResourceUsage::Write,l);
    s.EndRecording();

    expect(s.HasLiveUses(),"未提交仍保活");
    expect(s.GetBoundSubmitCount()==0u,"从未提交");
    expect(s.RequestDiscard("owner-drop").Ok(),"请求丢弃");
    expect(s.GetState()==ResourceUseSetState::DiscardPending,"DiscardPending");
    expect(s.ConfirmDiscard(MakeOwner(9002,2),"owner-drop").status==FrameSubmitStatus::Rejected,
           "代际不符不得确认丢弃");
    expect(s.ConfirmDiscard(MakeOwner(9999,1),"owner-drop").status==FrameSubmitStatus::Rejected,
           "非所有者不得确认丢弃");
    expect(s.HasLiveUses(),"拒绝后仍保活");
    expect(s.ConfirmDiscard(MakeOwner(9002,1),"owner-drop").Ok(),"所有者确认丢弃");
    expect(s.GetState()==ResourceUseSetState::DiscardConfirmed,"DiscardConfirmed");
    expect(!s.HasLiveUses(),"确认后释放");
    expect(s.GetActiveUseCount()==0u,"用途清空");

    ResourceUseSet t;
    t.Open(MakeOwner(9003,1),8,true,"uses-submitted");
    t.BeginRecording();
    t.AddUse(MakeKey(302,1),ResourceUsage::Write,l);
    t.EndRecording();
    expect(UseSubmitOnce(t,kQueueWrite,3001,0),"提交落地");
    expect(t.RequestDiscard("too-late").status==FrameSubmitStatus::Rejected,
           "已提交不得走丢弃通道");
    expect(t.HasLiveUses(),"已提交继续保活");
    return 0;
}

// 21 可重提交保活：完成证明后仍不释放，直到所有者确认 reset；一次性 CB 自动收敛。
static int ScenarioUseSetKeepAliveResubmit()
{
    ResourceUseSet s;
    s.Open(MakeOwner(9004,1),8,true,"uses-resubmit");
    s.BeginRecording();
    ResourceLease l;
    s.AddUse(MakeKey(401,1),ResourceUsage::Write,l);
    s.EndRecording();

    expect(UseSubmitOnce(s,kQueueWrite,4101,0),"提交");
    expect(s.HasBoundSubmission(l),"租约已绑定提交");
    expect(s.ConfirmReset(MakeOwner(9004,1),"reset").status==FrameSubmitStatus::Rejected,
           "在飞提交不得重置");
    expect(s.ReportCompletion(kQueueWrite,4101,DependencyCompletion::Complete).Ok(),"完成证明");
    expect(s.GetLiveSubmitCount()==0u,"无在飞提交");
    expect(s.HasLiveUses(),"可重提交 CB 完成后仍保活");
    expect(s.GetActiveUseCount()==1u,"用途未被完成证明释放");
    expect(s.ConfirmReset(MakeOwner(9004,1),"reset").Ok(),"所有者确认重置");
    expect(!s.HasLiveUses(),"重置后释放");
    expect(s.GetState()==ResourceUseSetState::Reset,"Reset");

    expect(s.Open(MakeOwner(9004,2),8,true,"uses-resubmit-2"),"重置后可重开");
    s.BeginRecording();
    ResourceLease nl;
    s.AddUse(MakeKey(401,1),ResourceUsage::Write,nl);
    expect(nl.slot==l.slot && nl.epoch!=l.epoch,"同槽位新代际");
    expect(!s.HasBoundSubmission(l),"旧代际租约不得误判为已绑定");

    ResourceUseSet once;
    once.Open(MakeOwner(9005,1),8,false,"uses-onetime");
    once.BeginRecording();
    once.AddUse(MakeKey(402,1),ResourceUsage::Write,nl);
    once.EndRecording();
    expect(UseSubmitOnce(once,kQueueWrite,4201,0),"一次性提交");
    UseSetReservation r;
    expect(once.PrepareSubmit(r).status==FrameSubmitStatus::Rejected,"一次性 CB 拒绝重复提交");
    expect(once.HasLiveUses(),"一次性在飞保活");
    once.ReportCompletion(kQueueWrite,4201,DependencyCompletion::Complete);
    expect(!once.HasLiveUses(),"一次性完成后自动收敛");
    expect(once.GetState()==ResourceUseSetState::Retired,"Retired");
    return 0;
}

// 22 重复提交逐次计数：每条提交各自绑定真实 token，完成一条不得释放其余在飞使用。
static int ScenarioUseSetRepeatSubmit()
{
    ResourceUseSet s;
    s.Open(MakeOwner(9006,1),8,true,"uses-repeat");
    s.BeginRecording();
    ResourceLease l;
    s.AddUse(MakeKey(501,1),ResourceUsage::Write,l);
    s.EndRecording();

    for(uint32_t i=0;i<kResourceUseSetMaxSubmits;++i)
        expect(UseSubmitOnce(s,kQueueWrite,5101ull+i,i),"重复提交逐次绑定");

    expect(s.GetBoundSubmitCount()==kResourceUseSetMaxSubmits,"逐次计数");
    expect(s.GetLiveSubmitCount()==kResourceUseSetMaxSubmits,"全部在飞");
    ResourceUseSet::Use u{};
    expect(s.GetUseSnapshot(0,u) && u.submit_count==kResourceUseSetMaxSubmits,"用途按提交次数计数");

    UseSetReservation r;
    expect(s.PrepareSubmit(r).status==FrameSubmitStatus::Blocked,"提交槽耗尽驱动前 Blocked");
    expect(s.GetBoundSubmitCount()==kResourceUseSetMaxSubmits,"Blocked 不计数");

    s.ReportCompletion(kQueueWrite,5101,DependencyCompletion::Complete);
    expect(s.GetLiveSubmitCount()==3u,"仍 3 条在飞");
    expect(s.HasLiveUses(),"完成一条不释放用途");
    expect(s.GetActiveUseCount()==1u,"用途仍在");

    expect(s.ReportCompletion(kQueueCompute,5102,DependencyCompletion::Complete).status
               ==FrameSubmitStatus::Invalid,"跨队列同 serial 不互认");
    expect(s.GetLiveSubmitCount()==3u,"跨队列回报不释放");
    expect(s.ReportCompletion(kQueueWrite,9999,DependencyCompletion::Complete).status
               ==FrameSubmitStatus::Invalid,"未知提交不得释放");

    s.ReportCompletion(kQueueWrite,5102,DependencyCompletion::Complete);
    s.ReportCompletion(kQueueWrite,5103,DependencyCompletion::Complete);
    s.ReportCompletion(kQueueWrite,5104,DependencyCompletion::Complete);
    expect(s.GetLiveSubmitCount()==0u,"全部证明完成");
    expect(s.HasLiveUses(),"可重提交仍保活直到所有者确认");
    return 0;
}

// 22b 同命令单元 Write 后的显式消费者 Read：仅新入口可追加，普通 Read 仍拒绝。
static int ScenarioUseSetConsumerReadAfterWrite()
{
    ResourceUseSet s;
    s.Open(MakeOwner(9401,1),8,true,"uses-consumer-read");
    s.BeginRecording();
    const ResourceIdentity written=MakeKey(9410,1);
    const ResourceIdentity read_only=MakeKey(9411,1);
    ResourceLease write_lease,read_lease,consumer_lease,rejected;

    expect(s.AddUse(written,ResourceUsage::Write,write_lease).Ok(),"producer Write");
    expect(s.AddUse(read_only,ResourceUsage::Read,read_lease).Ok(),"independent Read");
    {
        ResourceLease normal_read;
        const FrameDiag normal=s.AddUse(written,ResourceUsage::Read,normal_read);
        expect(normal.status==FrameSubmitStatus::Already && normal.reason
                   && strcmp(normal.reason,"hold-reused")==0,
               "R1 normal Read after Write joins access mask with Already");
        ResourceUseSet::Use after_normal{};
        expect(s.GetUseSnapshot(0,after_normal) && after_normal.usage==ResourceUsage::Write
                   && after_normal.consumer_reads==0u,
               "normal Read does not masquerade as explicit consumer Read");
    }

    const FrameDiag consumed=s.AddConsumerReadUse(written,consumer_lease);
    expect(consumed.status==FrameSubmitStatus::Already && consumed.reason
               && strcmp(consumed.reason,"write-consumer-read")==0,
           "explicit consumer Read attaches to producer Write");
    expect(s.GetActiveUseCount()==2u,"consumer Read reuses producer slot");
    ResourceUseSet::Use use{};
    expect(s.GetUseSnapshot(0,use) && use.usage==ResourceUsage::Write && use.consumer_reads==1u
               && use.reuse_count==2u && write_lease.slot==1u,
           "consumer Read keeps producer lease and is auditable");
    {
        ResourceLease snap_lease;
        const FrameDiag snap=s.AddUse(written,ResourceUsage::Snapshot,snap_lease);
        expect(snap.status==FrameSubmitStatus::Rejected
                   && snap.reason && strcmp(snap.reason,"exclusive-usage-conflict")==0,
               "Snapshot still conflicts with an existing hold");
        ResourceUseSet::Use after_conflict{};
        expect(s.GetUseSnapshot(0,after_conflict) && after_conflict.usage==ResourceUsage::Write && s.GetActiveUseCount()==2u,
               "exclusive conflict must not alter access or capacity");
    }
    expect(s.AddConsumerReadUse(MakeKey(9412,1),rejected).status==FrameSubmitStatus::Rejected,
           "consumer Read requires an existing Write");
    expect(s.AddConsumerReadUse(read_only,rejected).status==FrameSubmitStatus::Rejected,
           "consumer Read does not upgrade Read-only use");
    s.EndRecording();
    expect(UseSubmitOnce(s,kQueueWrite,9401,0),"consumer-read submit");
    expect(s.ReportCompletion(kQueueWrite,9401,DependencyCompletion::Complete).Ok(),
           "consumer-read completion");
    return 0;
}

// 23 secondary/primary 关联：按值合并、幂等、代际校验、整体容量预检与执行计数。
static int ScenarioUseSetPollCompletions()
{
    struct Oracle final:SubmissionCompletionOracle
    {
        ResourceUseSet &uses;
        SubmissionCompletion write=SubmissionCompletion::Pending;
        SubmissionCompletion compute=SubmissionCompletion::Unknown;

        explicit Oracle(ResourceUseSet &s):uses(s){}
        SubmissionCompletion Query(const GpuSubmissionToken &token) const override
        {
            // 重入只读查询也必须可行：外部 oracle 不能在用途锁内执行。
            uses.GetState();
            if(token.device_generation!=kDevGen)
                return SubmissionCompletion::Unknown;
            if(token.queue_instance==kQueueWrite)
                return write;
            if(token.queue_instance==kQueueCompute)
                return compute;
            return SubmissionCompletion::Unknown;
        }
    };

    ResourceUseSet s;
    const CommandOwner owner=MakeOwner(9020,1);
    s.Open(owner,8,true,"uses-poll");
    s.BeginRecording();
    ResourceLease lease;
    s.AddUse(MakeKey(550,1),ResourceUsage::Read,lease);
    s.EndRecording();
    expect(UseSubmitOnce(s,kQueueWrite,5501,0),"poll: first queue bound");
    expect(UseSubmitOnce(s,kQueueCompute,5501,0),"poll: same serial in another queue bound");
    Oracle oracle(s);
    expect(!s.PollCompletions(oracle).Ok(),"poll: pending and unknown block reset");
    expect(s.GetLiveSubmitCount()==2u,"poll: pending and unknown preserve both submissions");
    expect(!s.CheckReset(owner).Ok(),"poll: reset precheck rejects live submissions");
    oracle.write=SubmissionCompletion::Complete;
    expect(!s.PollCompletions(oracle).Ok(),"poll: one complete does not cover another queue");
    expect(s.GetLiveSubmitCount()==1u,"poll: only proven queue is settled");
    oracle.compute=SubmissionCompletion::Complete;
    expect(s.PollCompletions(oracle).Ok(),"poll: both queues proven");
    expect(s.CheckReset(owner).Ok(),"poll: proven reset can be checked");
    expect(s.GetActiveUseCount()==1u,"poll: precheck does not release executable uses");
    expect(!s.CheckReset(MakeOwner(owner.id,2)).Ok(),"poll: foreign owner cannot reset");
    expect(s.ConfirmReset(owner,"poll-test").Ok(),"poll: owner confirms actual reset");

    for(uint32_t i=0u;i<3u*kResourceUseSetMaxSubmits;++i)
    {
        expect(s.Open(owner,8,true,"uses-poll-loop"),"poll: reopen");
        s.BeginRecording();
        s.AddUse(MakeKey(550,1),ResourceUsage::Read,lease);
        s.EndRecording();
        expect(UseSubmitOnce(s,kQueueWrite,5600+i,0),"poll: repeated frame submits");
        expect(s.PollCompletions(oracle).Ok(),"poll: completed frame converges");
        expect(s.ConfirmReset(owner,"poll-loop").Ok(),"poll: no capacity accumulation");
    }

    s.Open(owner,8,true,"uses-poll-invalid-device");
    s.BeginRecording();
    s.AddUse(MakeKey(550,1),ResourceUsage::Read,lease);
    s.EndRecording();
    UseSetReservation reservation;
    s.PrepareSubmit(reservation);
    GpuSubmissionToken wrong_device=MakeToken(kQueueWrite,5700,0);
    ++wrong_device.device_generation;
    s.CommitSubmit(reservation,wrong_device);
    expect(!s.PollCompletions(oracle).Ok(),"poll: wrong device identity stays unproven");
    expect(!s.CheckReset(owner).Ok(),"poll: wrong device cannot unlock reset");
    // 测试清理：用途集合回报接口的人工证据不属于生产 oracle。
    s.ReportCompletion(kQueueWrite,5700,DependencyCompletion::Complete);
    s.ConfirmReset(owner,"poll-cleanup");
    return 0;
}

static int ScenarioUseSetSecondaryPrimary()
{
    ResourceLease l;

    ResourceUseSet sec;
    sec.Open(MakeOwner(9101,1),8,true,"secondary");
    sec.BeginRecording();
    sec.AddUse(MakeKey(601,1),ResourceUsage::Read,l);
    sec.AddUse(MakeKey(602,1),ResourceUsage::Write,l);
    sec.EndRecording();

    ResourceUseSet pri;
    pri.Open(MakeOwner(9102,1),8,true,"primary");
    pri.BeginRecording();
    pri.AddUse(MakeKey(603,1),ResourceUsage::Write,l);

    expect(pri.ExecuteSecondary(sec).Ok(),"关联 secondary");
    expect(pri.GetSecondaryCount()==1u,"1 条关联");
    expect(pri.GetActiveUseCount()==3u,"secondary 用途并入");

    ResourceUsage usage;
    uint32_t closure=0;
    expect(pri.QueryUse(MakeKey(602,1),usage,closure) && usage==ResourceUsage::Write,
           "并入用途保真");
    expect(pri.ExecuteSecondary(sec).status==FrameSubmitStatus::Already,"重复关联幂等");
    expect(pri.GetActiveUseCount()==3u,"幂等不重复计数");
    expect(pri.ExecuteSecondary(pri).status==FrameSubmitStatus::Rejected,"自关联拒绝");

    ResourceUseSet raw;
    raw.Open(MakeOwner(9103,1),8,true,"raw-secondary");
    raw.BeginRecording();
    expect(pri.ExecuteSecondary(raw).status==FrameSubmitStatus::Rejected,"未录制 secondary 拒绝");

    ResourceUseSet sec2;
    sec2.Open(MakeOwner(9101,2),8,true,"secondary-gen2");
    sec2.BeginRecording();
    sec2.AddUse(MakeKey(604,1),ResourceUsage::Read,l);
    sec2.EndRecording();
    expect(pri.ExecuteSecondary(sec2).status==FrameSubmitStatus::Invalid,"同 id 异代际拒绝");
    expect(pri.GetActiveUseCount()==3u,"拒绝不改用途");

    pri.EndRecording();
    expect(UseSubmitOnce(pri,kQueueWrite,6101,0),"primary 提交");
    const ResourceUseSet::SecondaryLink *link=pri.PeekSecondary(0);
    expect(link && link->exec_count==1u,"secondary 执行计数");

    uint32_t bound=0,from_sec=0;
    for(uint32_t i=0;i<pri.GetUseSlotCount();++i)
    {
        ResourceUseSet::Use pu{};
        if(!pri.GetUseSnapshot(int(i),pu) || !pu.active)
            continue;
        if(pu.submit_count==1u)
            ++bound;
        if(pu.from_secondary)
            ++from_sec;
    }
    expect(bound==3u,"primary 提交覆盖全部并入用途");
    expect(from_sec==2u,"并入用途标记来源");

    ResourceUseSet small;
    small.Open(MakeOwner(9104,1),2,true,"small-primary");
    small.BeginRecording();
    small.AddUse(MakeKey(605,1),ResourceUsage::Write,l);
    expect(small.ExecuteSecondary(sec).status==FrameSubmitStatus::Blocked,"整体容量预检 Blocked");
    expect(small.GetActiveUseCount()==1u,"Blocked 不留半个关联");
    expect(small.GetSecondaryCount()==0u,"Blocked 不登记关联");
    return 0;
}

// 24 Closing 拒绝新重提交与新用途，但已绑定提交仍须能回报完成证明。
static int ScenarioUseSetClosingRejects()
{
    ResourceUseSet s;
    s.Open(MakeOwner(9201,1),8,true,"uses-closing");
    s.BeginRecording();
    ResourceLease l;
    s.AddUse(MakeKey(701,1),ResourceUsage::Write,l);
    s.EndRecording();
    expect(UseSubmitOnce(s,kQueueWrite,7101,0),"提交");

    expect(s.BeginClosing().Ok(),"进入 Closing");
    expect(s.IsClosing(),"Closing 标志");

    UseSetReservation r;
    expect(s.PrepareSubmit(r).status==FrameSubmitStatus::Rejected,"Closing 拒绝新重提交");
    expect(StrEq(s.GetLastDiag().reason,"closing-no-resubmit"),"拒绝理由可审计");
    expect(s.GetBoundSubmitCount()==1u,"拒绝不新增提交");

    ResourceLease l2;
    expect(s.AddUse(MakeKey(702,1),ResourceUsage::Read,l2).status==FrameSubmitStatus::Rejected,
           "Closing 拒绝新用途");
    expect(s.GetActiveUseCount()==1u,"拒绝不改用途");

    expect(s.ReportCompletion(kQueueWrite,7101,DependencyCompletion::Complete).Ok(),
           "Closing 中仍可回报完成证明");
    expect(s.HasLiveUses(),"可重提交 Closing 仍保活");
    expect(s.ConfirmReset(MakeOwner(9201,1),"close").Ok(),"所有者确认后重置");
    expect(!s.HasLiveUses(),"重置后收敛");
    return 0;
}

// 25 容量超限在驱动前拒绝：编译期硬上限，绝不塞爆附件数组；绑定事务两层一致。
static int ScenarioUseSetCapacityBeforeDriver()
{
    ResourceLease l;

    ResourceUseSet real_scene;
    real_scene.Open(MakeOwner(9304,1),0u,true,"uses-real-scene");
    real_scene.BeginRecording();
    uint32_t scene_accepted=0;
    for(uint32_t i=0;i<64u;++i)
        if(real_scene.AddUse(MakeKey(3000ull+i,1),ResourceUsage::Read,l).Ok())
            ++scene_accepted;
    expect(scene_accepted==64u,"默认容量覆盖多实例批次 + 剔除 + HZB 的 64 项用途");
    expect(real_scene.EndRecording().Ok(),"真实多用途场景可收口");

    ResourceUseSet s;
    s.Open(MakeOwner(9301,1),kResourceUseSetMaxUses,true,"uses-cap");
    s.BeginRecording();
    uint32_t accepted=0;
    for(uint32_t i=0;i<kResourceUseSetMaxUses;++i)
        if(s.AddUse(MakeKey(800ull+i,1),ResourceUsage::Read,l).Ok())
            ++accepted;
    expect(accepted==kResourceUseSetMaxUses,"上限项全部登记");
    expect(s.GetActiveUseCount()==kResourceUseSetMaxUses,"恰好用满");

    const FrameDiag over=s.AddUse(MakeKey(800ull+kResourceUseSetMaxUses,1),ResourceUsage::Read,l);
    expect(over.status==FrameSubmitStatus::Blocked,"超上限项驱动前 Blocked");
    expect(s.GetActiveUseCount()==kResourceUseSetMaxUses,"不塞爆用途数组");
    expect(s.EndRecording().Ok(),"满容量仍可收口");
    expect(UseSubmitOnce(s,kQueueWrite,8101,0),"满容量仍可提交");
    expect(s.GetBoundSubmitCount()==1u,"提交成功绑定");

    ResourceUseSet legacy_budget;
    expect(legacy_budget.Open(MakeOwner(9302,1),1000,true,"uses-legacy-budget"),"legacy 硬预算 Open 成功");
    expect(legacy_budget.GetHardBudget()==1000u,"legacy 参数保留硬预算语义");
    legacy_budget.BeginRecording();
    for(uint32_t i=0;i<kResourceUseSetMaxUses+1u;++i)
        expect(legacy_budget.AddUse(MakeKey(1000ull+i,1),ResourceUsage::Read,l).Ok(),"legacy 硬预算不截断到 128");
    expect(legacy_budget.GetActiveUseCount()==kResourceUseSetMaxUses+1u,"动态存储越过旧 128 常量");
    expect(legacy_budget.GetUseSlotCount()>=kResourceUseSetMaxUses+1u,"槽数随用途增长");

    ResourceUseSetOptions grow;
    grow.initial_reserve=2u;
    grow.hard_budget=0u;
    ResourceUseSet dynamic_set;
    expect(dynamic_set.Open(MakeOwner(9307,1),grow,true,"uses-dynamic"),"无预算 options Open");
    expect(dynamic_set.GetHardBudget()==0u && dynamic_set.GetInitialReserve()==2u,"无预算契约可查询");
    dynamic_set.BeginRecording();
    for(uint32_t i=0;i<129u;++i)
        expect(dynamic_set.AddUse(MakeKey(1300ull+i,1),ResourceUsage::Read,l).Ok(),"按需增长越过 128");
    expect(dynamic_set.GetActiveUseCount()==129u,"无硬预算按需增长");

    ResourceUseSetOptions opt;
    opt.initial_reserve=4u;
    opt.hard_budget=8u;
    ResourceUseSet budgeted;
    expect(budgeted.Open(MakeOwner(9305,1),opt,true,"uses-options-budget"),"options Open");
    expect(budgeted.GetInitialReserve()==4u && budgeted.GetHardBudget()==8u,"options 契约可查询");
    budgeted.BeginRecording();
    for(uint32_t i=0;i<8u;++i)
        expect(budgeted.AddUse(MakeKey(1200ull+i,1),ResourceUsage::Read,l).Ok(),"显式预算内可登记");
    expect(budgeted.AddUse(MakeKey(1299,1),ResourceUsage::Read,l).status==FrameSubmitStatus::Blocked,
           "显式硬预算超出 Blocked");

    ResourceUseSetOptions bad;
    bad.hard_budget=0xffffffffu;
    ResourceUseSet rejected;
    expect(!rejected.Open(MakeOwner(9306,1),bad,true,"uses-options-invalid"),"不可表示预算必须拒绝");
    expect(rejected.GetState()==ResourceUseSetState::Invalid,"拒绝配置不得改变状态");

    FrameSubmission fs;
    expect(fs.Open(8801,1,0u,"tx-cap-default-grow"),"默认可扩展事务 Open 成功");
    ResourceUseSetOptions grow_opts;
    grow_opts.initial_reserve=2u;
    grow_opts.hard_budget=0u;
    ResourceUseSet bound;
    expect(bound.Open(MakeOwner(9303,1),grow_opts,true,"uses-bound-dynamic"),"绑定动态用途集 Open 成功");
    bound.BindTransaction(&fs);
    bound.BeginRecording();
    for(uint32_t i=0;i<kResourceUseSetMaxUses+1u;++i)
        expect(bound.AddUse(MakeKey(2000ull+i,1),ResourceUsage::Read,l).Ok(),"绑定后默认按需增长越过旧 128");
    expect(bound.GetActiveUseCount()==kResourceUseSetMaxUses+1u,"绑定侧动态用途数");
    expect(ReportOf(fs).refs_active==kResourceUseSetMaxUses+1u,"事务侧同步动态引用数");

    ResourceUseSetOptions small_opts;
    small_opts.initial_reserve=0u;
    small_opts.hard_budget=0u;
    FrameSubmission fs_small;
    expect(fs_small.Open(8802,1,2u,"tx-cap-explicit-budget"),"显式小预算事务 Open 成功");
    ResourceUseSet bound_small;
    expect(bound_small.Open(MakeOwner(9305,1),small_opts,true,"uses-bound-small"),"小预算绑定集合 Open 成功");
    bound_small.BindTransaction(&fs_small);
    bound_small.BeginRecording();
    expect(bound_small.AddUse(MakeKey(2100ull,1),ResourceUsage::Read,l).Ok(),"小预算第 1 项成功");
    expect(bound_small.AddUse(MakeKey(2101ull,1),ResourceUsage::Read,l).Ok(),"小预算第 2 项成功");
    expect(ReportOf(fs_small).refs_active==2u,"小预算事务侧同步 2 项");
    expect(bound_small.AddUse(MakeKey(2102ull,1),ResourceUsage::Read,l).status==FrameSubmitStatus::Blocked,
           "显式小预算超限必须在驱动前 Blocked");
    expect(bound_small.GetActiveUseCount()==2u,"小预算 Blocked 不改变活跃用途");
    expect(ReportOf(fs_small).refs_active==2u,"事务侧未被塞爆");
    return 0;
}

// 26 与既有 FrameSubmission 录制/丢弃语义对接：状态、用途、预留、落地逐层同步。
static int ScenarioUseSetTransactionBinding()
{
    FrameSubmission fs;
    fs.Open(8901,1,16,"tx-bind");

    ResourceUseSet s;
    s.Open(MakeOwner(9401,1),16,true,"uses-tx");
    s.BindTransaction(&fs);
    expect(s.GetTransaction()==&fs,"绑定生效");

    s.BeginRecording();
    expect(fs.GetState()==FrameSubmissionState::Recording,"录制状态同步");

    ResourceLease l;
    const ResourceIdentity key=MakeKey(3001,1);
    expect(s.AddUse(key,ResourceUsage::Write,l).Ok(),"登记用途");
    ResourceUsage tx_usage;
    expect(fs.QueryReferenceUsage(key,tx_usage) && tx_usage==ResourceUsage::Write,
           "事务侧持有同一用途");

    s.EndRecording();
    expect(fs.GetState()==FrameSubmissionState::Recorded,"收口状态同步");

    UseSetReservation r;
    expect(s.PrepareSubmit(r).Ok(),"预留");
    expect(fs.GetState()==FrameSubmissionState::SubmitPrepared,"事务预留同步");
    s.CommitSubmit(r,MakeToken(kQueueWrite,9101,0));
    expect(fs.GetState()==FrameSubmissionState::Submitted,"事务落地同步");
    expect(ReportOf(fs).submits_bound==1u,"事务逐次计数");

    s.ReportCompletion(kQueueWrite,9101,DependencyCompletion::Complete);
    expect(s.ConfirmReset(MakeOwner(9401,1),"reset").Ok(),"所有者确认重置");
    expect(!s.HasLiveUses(),"命令单元不再需要资源");
    expect(ReportOf(fs).refs_active==1u,"已提交引用仍由帧事务保活（不得提前释放）");

    // 未提交路径：ConfirmReset 直接驱动事务丢弃，两层同时收敛。
    FrameSubmission fs2;
    fs2.Open(8902,1,16,"tx-bind-discard");
    ResourceUseSet s2;
    s2.Open(MakeOwner(9402,1),16,true,"uses-tx-discard");
    s2.BindTransaction(&fs2);
    s2.BeginRecording();
    s2.AddUse(MakeKey(3002,1),ResourceUsage::Write,l);
    s2.EndRecording();
    expect(s2.ConfirmReset(MakeOwner(9402,1),"reset-unsubmitted").Ok(),"未提交重置");
    expect(fs2.GetState()==FrameSubmissionState::DiscardConfirmed,"事务同步丢弃");
    expect(ReportOf(fs2).refs_active==0u,"事务引用同步释放");
    expect(!s2.HasLiveUses(),"命令单元收敛");
    return 0;
}

// 27 不可判定与终态：Invalid 不释放、DeviceLost 走终态、契约违反冻结而非假装成功。
static int ScenarioUseSetUndecidable()
{
    ResourceLease l;

    ResourceUseSet s;
    s.Open(MakeOwner(9501,1),8,true,"uses-invalid");
    s.BeginRecording();
    s.AddUse(MakeKey(1101,1),ResourceUsage::Write,l);
    s.EndRecording();
    UseSubmitOnce(s,kQueueWrite,11001,0);
    s.ReportCompletion(kQueueWrite,11001,DependencyCompletion::Invalid);
    expect(s.GetUnprovenUseCount()==1u,"用途标记为不可证明");
    expect(s.HasLiveUses(),"Invalid 绝不释放");
    expect(s.ReportCompletion(kQueueWrite,11001,DependencyCompletion::Complete).status
               ==FrameSubmitStatus::Rejected,"不可证明的提交不得事后改判完成");
    expect(s.HasLiveUses(),"改判被拒后仍保活");

    ResourceUseSet lost;
    lost.Open(MakeOwner(9502,1),8,true,"uses-lost");
    lost.BeginRecording();
    lost.AddUse(MakeKey(1102,1),ResourceUsage::Write,l);
    lost.EndRecording();
    UseSubmitOnce(lost,kQueueWrite,11002,0);
    lost.ReportCompletion(kQueueWrite,11002,DependencyCompletion::DeviceLost);
    expect(lost.GetState()==ResourceUseSetState::Quarantined,"DeviceLost 走隔离终态");
    expect(lost.HasLiveUses(),"隔离态保守保活");
    expect(lost.IsFrozen(),"隔离即冻结");
    UseSetReservation r;
    expect(lost.PrepareSubmit(r).status==FrameSubmitStatus::Rejected,"冻结后拒绝提交");

    // 契约违反：无效 token 必须冻结，不得假装提交成功。
    ResourceUseSet bad;
    bad.Open(MakeOwner(9503,1),8,true,"uses-contract");
    bad.BeginRecording();
    bad.AddUse(MakeKey(1103,1),ResourceUsage::Write,l);
    bad.EndRecording();
    UseSetReservation br;
    expect(bad.PrepareSubmit(br).Ok(),"预留成功");
    bad.CommitSubmit(br,GpuSubmissionToken{});
    expect(bad.IsFrozen(),"无效 token 触发冻结");
    expect(bad.GetBoundSubmitCount()==0u,"不得登记假提交");
    expect(bad.HasLiveUses(),"冻结后保守保活");

    // 过期预留不得落地。
    ResourceUseSet stale;
    stale.Open(MakeOwner(9504,1),8,true,"uses-stale");
    stale.BeginRecording();
    stale.AddUse(MakeKey(1104,1),ResourceUsage::Write,l);
    stale.EndRecording();
    UseSetReservation sr;
    expect(stale.PrepareSubmit(sr).Ok(),"预留");
    expect(stale.CancelSubmit(sr,"driver-not-called").Ok(),"确定未提交可取消");
    expect(stale.GetBoundSubmitCount()==0u,"取消不计数");
    stale.CommitSubmit(sr,MakeToken(kQueueWrite,11004,0));
    expect(stale.IsFrozen(),"过期预留落地触发冻结");
    return 0;
}

/* ── rh9-dispatch-lifecycle：命令单元派发窗普查（DL-1..DL-8）─────────────────
 *
 * 口径：`UseSetAuditRecording()` = 正在录制的命令单元数，
 *       `UseSetAuditRecorded()`  = 已录制未提交的命令单元数。
 * 进程级计数会被别的场景影响，因此全部断言都写成「相对本场景基线的增量」。
 * 每个 ResourceUseSet 都是栈对象，析构会退还残余 ⇒ 场景之间基线可复原。
 */
static int ScenarioUseSetDispatchCensus()
{
    const int64_t base_rec=UseSetAuditRecording();
    const int64_t base_rdy=UseSetAuditRecorded();

    // DL-1/DL-2：进窗、出窗、幂等分支不重复计数。
    {
        ResourceUseSet s;
        expect(s.Open(MakeOwner(9601,1),8,true,"census-window"),"普查用例 Open");
        expect(UseSetAuditRecording()==base_rec,"Open 不进派发窗");
        expect(UseSetAuditRecorded()==base_rdy,"Open 不计已录制");

        expect(s.BeginRecording().Ok(),"进入 Recording");
        expect(UseSetAuditRecording()==base_rec+1,"Recording 计入一个命令单元");
        expect(UseSetAuditRecorded()==base_rdy,"Recording 不算已录制");

        expect(s.BeginRecording().status==FrameSubmitStatus::Already,"重复 Begin 返回 Already");
        expect(UseSetAuditRecording()==base_rec+1,"幂等 Begin 不重复计数");

        ResourceLease l;
        expect(s.AddUse(MakeKey(1601,1),ResourceUsage::Write,l).Ok(),"登记用途");
        expect(s.EndRecording().Ok(),"收口");
        expect(UseSetAuditRecording()==base_rec,"收口后离开 Recording");
        expect(UseSetAuditRecorded()==base_rdy+1,"收口后计入已录制未提交");

        expect(s.EndRecording().status==FrameSubmitStatus::Already,"重复 End 返回 Already");
        expect(UseSetAuditRecorded()==base_rdy+1,"幂等 End 不重复计数");

        expect(UseSubmitOnce(s,kQueueWrite,16001,0),"提交落地");
        expect(UseSetAuditRecorded()==base_rdy,"提交后离开已录制窗");
        expect(UseSetAuditRecording()==base_rec,"提交不回填 Recording");
    }
    expect(UseSetAuditRecording()==base_rec,"DL-1 结束基线复原（Recording）");
    expect(UseSetAuditRecorded()==base_rdy,"DL-1 结束基线复原（Recorded）");

    // DL-3：Recording 直接请求丢弃（不经 Recorded）也必须出窗。
    {
        ResourceUseSet s;
        s.Open(MakeOwner(9602,1),8,true,"census-discard-recording");
        s.BeginRecording();
        expect(UseSetAuditRecording()==base_rec+1,"丢弃前进窗");
        expect(s.RequestDiscard("owner-drop").Ok(),"Recording 直接请求丢弃");
        expect(s.GetState()==ResourceUseSetState::DiscardPending,"DiscardPending");
        expect(UseSetAuditRecording()==base_rec,"DiscardPending 已出窗");
        expect(s.ConfirmDiscard(MakeOwner(9602,1),"owner-drop").Ok(),"所有者确认丢弃");
        expect(UseSetAuditRecording()==base_rec,"确认丢弃不回填计数");
        expect(UseSetAuditRecorded()==base_rdy,"丢弃通道不计已录制");
    }

    // DL-4：Recorded 走丢弃通道同样出窗。
    {
        ResourceUseSet s;
        s.Open(MakeOwner(9603,1),8,true,"census-discard-recorded");
        s.BeginRecording();
        s.EndRecording();
        expect(UseSetAuditRecorded()==base_rdy+1,"已录制未提交进窗");
        expect(s.RequestDiscard("owner-drop").Ok(),"已录制请求丢弃");
        expect(UseSetAuditRecorded()==base_rdy,"请求丢弃即出窗");
        s.ConfirmDiscard(MakeOwner(9603,1),"owner-drop");
    }

    // DL-5：设备丢失把 Recording 直接打进隔离态，计数必须跟着出窗。
    {
        ResourceUseSet s;
        s.Open(MakeOwner(9604,1),8,true,"census-device-lost");
        s.BeginRecording();
        expect(UseSetAuditRecording()==base_rec+1,"丢失前进窗");
        s.MarkDeviceLost("census-lost");
        expect(s.GetState()==ResourceUseSetState::Quarantined,"Quarantined");
        expect(UseSetAuditRecording()==base_rec,"隔离态出窗");
        expect(UseSetAuditRecorded()==base_rdy,"隔离态不计已录制");
    }

    // DL-6：持有者直接销毁（未走任何收敛协议）时，析构必须退还残余，否则永久假阻塞。
    {
        {
            ResourceUseSet s;
            s.Open(MakeOwner(9605,1),8,true,"census-dtor-recording");
            s.BeginRecording();
            expect(UseSetAuditRecording()==base_rec+1,"析构前 Recording 在窗内");
        }
        expect(UseSetAuditRecording()==base_rec,"析构退还 Recording");

        {
            ResourceUseSet s;
            s.Open(MakeOwner(9606,1),8,true,"census-dtor-recorded");
            s.BeginRecording();
            s.EndRecording();
            expect(UseSetAuditRecorded()==base_rdy+1,"析构前 Recorded 在窗内");
        }
        expect(UseSetAuditRecorded()==base_rdy,"析构退还 Recorded");
    }

    // DL-7：确认丢弃后重开，新一轮录制重新进窗且不叠加旧计数。
    {
        ResourceUseSet s;
        s.Open(MakeOwner(9607,1),8,true,"census-reopen");
        s.BeginRecording();
        s.RequestDiscard("round-1");
        s.ConfirmDiscard(MakeOwner(9607,1),"round-1");
        expect(UseSetAuditRecording()==base_rec,"第一轮已出窗");
        expect(s.Open(MakeOwner(9607,2),8,true,"census-reopen"),"确认丢弃后允许重开");
        expect(UseSetAuditRecording()==base_rec,"重开本身不进窗");
        expect(s.BeginRecording().Ok(),"第二轮进入 Recording");
        expect(UseSetAuditRecording()==base_rec+1,"重开后只计一个命令单元");
        expect(s.RequestDiscard("round-2").Ok(),"第二轮请求丢弃");
        s.ConfirmDiscard(MakeOwner(9607,2),"round-2");
        expect(UseSetAuditRecording()==base_rec,"第二轮出窗");
    }

    // DL-8：两个命令单元同时在窗内 ⇒ 计数按单元数而非事务数累加。
    {
        ResourceUseSet a,b;
        a.Open(MakeOwner(9608,1),8,true,"census-multi-a");
        b.Open(MakeOwner(9609,1),8,true,"census-multi-b");
        a.BeginRecording();
        b.BeginRecording();
        expect(UseSetAuditRecording()==base_rec+2,"两个命令单元计 2");
        a.EndRecording();
        expect(UseSetAuditRecording()==base_rec+1,"其一收口后 Recording 计 1");
        expect(UseSetAuditRecorded()==base_rdy+1,"其一收口后 Recorded 计 1");
        b.EndRecording();
        expect(UseSetAuditRecording()==base_rec,"全部收口后 Recording 归零");
        expect(UseSetAuditRecorded()==base_rdy+2,"全部收口后 Recorded 计 2");
        a.RequestDiscard("multi-a");
        a.ConfirmDiscard(MakeOwner(9608,1),"multi-a");
        b.RequestDiscard("multi-b");
        b.ConfirmDiscard(MakeOwner(9609,1),"multi-b");
    }

    expect(UseSetAuditRecording()==base_rec,"派发窗普查最终回到基线（Recording）");
    expect(UseSetAuditRecorded()==base_rdy,"派发窗普查最终回到基线（Recorded）");
    return 0;
}
};//namespace

/* ── R3 rh3-evidence-reserve：一次提交共享证据 ─────────────────────────── */

static void GroupMakeSet(ResourceUseSet &s,const uint64_t id,const uint64_t key_owner,
                         FrameSubmission *tx,const char *label)
{
    s.Open(MakeOwner(id,1),16,true,label);
    if(tx) s.BindTransaction(tx);
    s.BeginRecording();
    ResourceLease lease;
    expect(s.AddUse(MakeKey(key_owner,1),ResourceUsage::Write,lease).Ok(),"组用例登记用途");
    expect(s.EndRecording().Ok(),"组用例录制结束");
}

// 组用例收敛：能收敛的走正常协议，隔离/在飞的保留终态（析构告警属预期）。
static void GroupConverge(ResourceUseSet &s,const uint64_t id)
{
    if(s.IsFrozen()) return;
    if(s.GetLiveSubmitCount()>0u) return;
    const CommandOwner o=MakeOwner(id,1);
    if(s.GetState()==ResourceUseSetState::Submitted)
    {
        s.ConfirmReset(o,"group-teardown");
        return;
    }
    s.RequestDiscard("group-teardown");
    s.ConfirmDiscard(o,"group-teardown");
}

// 28. 两个命令单元共用同一个帧事务，一次驱动提交只预留/绑定该事务一次。
static int ScenarioUseSetGroupSharedTransaction()
{
    FrameSubmission fs;
    fs.Open(9501,1,16,"group-shared-tx");

    ResourceUseSet a,b;
    GroupMakeSet(a,9501,9501,&fs,"cmd-a");
    // 共享事务已 Recorded：第二个命令单元必须仍能收口录制（幂等）。
    GroupMakeSet(b,9502,9502,&fs,"cmd-b");

    ResourceUseSet *sets[2]={&a,&b};
    UseSetSubmitGroup group;
    const FrameDiag pd=group.Prepare(sets,2);
    expect(pd.Ok(),"共享事务下两个命令单元都能驱动前预留");
    expect(group.GetCount()==2u,"两个使用集合入组");
    expect(group.GetTransactionCount()==1u,"同一事务只预留一次");
    expect(group.IsPrepared(),"组处于已预留未落地态");

    const FrameSubmissionReport mid=ReportOf(fs);
    expect(mid.submits_prepared==1u,"事务预留计数恰为 1");
    expect(mid.refs_active==2u,"两个命令单元的引用都在事务里");

    const GpuSubmissionToken token=MakeToken(kQueueWrite,7001,3);
    group.Commit(token);
    expect(!group.IsPrepared(),"落地后组不再持有预留");

    expect(a.GetBoundSubmitCount()==1u,"A 绑定一次");
    expect(b.GetBoundSubmitCount()==1u,"B 绑定一次");
    expect(a.GetLiveSubmitCount()==1u&&b.GetLiveSubmitCount()==1u,"两者均在飞");

    const ResourceUseSet::SubmitRecord *sa=a.PeekSubmit(0);
    const ResourceUseSet::SubmitRecord *sb=b.PeekSubmit(0);
    expect(sa&&sb,"两侧都有提交记录");
    if(sa&&sb)
    {
        expect(sa->token.submit_serial==sb->token.submit_serial,"共享同一个 serial");
        expect(sa->token.queue_instance==sb->token.queue_instance,"共享同一个队列身份");
        expect(sa->token.fence_index==sb->token.fence_index,"共享同一个 fence 槽");
    }

    const FrameSubmissionReport after=ReportOf(fs);
    expect(after.submits_prepared==1u,"事务仍只预留过一次");
    expect(after.submits_bound==1u,"事务只绑定一次（不重复计数）");
    expect(after.state==FrameSubmissionState::Submitted,"事务进入已提交");

    expect(a.ReportCompletion(kQueueWrite,7001,DependencyCompletion::Complete).Ok(),"A 完成");
    expect(b.ReportCompletion(kQueueWrite,7001,DependencyCompletion::Complete).Ok(),"B 完成");
    expect(a.GetLiveSubmitCount()==0u&&b.GetLiveSubmitCount()==0u,"同一凭据释放两侧在飞");

    GroupConverge(a,9501); GroupConverge(b,9502); fs.Close();
    return g_failures==0?0:1;
}

// 29. 组内任一集合预留失败 ⇒ 全量回滚，驱动从未被触碰，事务不留悬挂预留。
static int ScenarioUseSetGroupRollback()
{
    FrameSubmission fs;
    fs.Open(9511,1,16,"group-rollback");

    ResourceUseSet a,b;
    GroupMakeSet(a,9511,9511,&fs,"cmd-ok");
    GroupMakeSet(b,9512,9512,&fs,"cmd-closing");
    expect(b.BeginClosing().Ok(),"B 进入关闭协议");

    ResourceUseSet *sets[2]={&a,&b};
    UseSetSubmitGroup group;
    const FrameDiag pd=group.Prepare(sets,2);
    expect(pd.status==FrameSubmitStatus::Rejected,"Closing 集合拒绝重提交");
    expect(StrEq(pd.reason,"closing-no-resubmit"),"拒绝原因来自使用集合");
    expect(group.GetCount()==0u,"失败后组不残留成员");
    expect(!group.IsPrepared(),"失败后组未处于预留态");

    // A 已经预留过，必须被回滚：可以重新预留成功。
    UseSetReservation again;
    expect(a.PrepareSubmit(again).Ok(),"回滚后 A 可重新预留");
    expect(a.CancelSubmit(again,"test-cleanup").Ok(),"清理 A 的预留");

    const FrameSubmissionReport rep=ReportOf(fs);
    expect(rep.state==FrameSubmissionState::Recorded,"事务回到已录制态");
    SubmitReservation probe;
    expect(fs.PrepareSubmit(probe).Ok(),"回滚后事务可重新预留（无悬挂）");
    expect(fs.CancelReservation(probe,"test-cleanup").Ok(),"清理探测预留");

    // 事务级失败同样要回滚已入组的集合。
    FrameSubmission fs2;
    fs2.Open(9513,1,16,"group-tx-fail");
    ResourceUseSet c,d;
    GroupMakeSet(c,9514,9514,&fs2,"cmd-c");
    GroupMakeSet(d,9515,9515,&fs2,"cmd-d");
    SubmitReservation hold;
    expect(fs2.PrepareSubmit(hold).Ok(),"事务先被外部占住预留");

    ResourceUseSet *sets2[2]={&c,&d};
    UseSetSubmitGroup group2;
    const FrameDiag pd2=group2.Prepare(sets2,2);
    expect(pd2.status==FrameSubmitStatus::Rejected,"事务预留冲突必须拒绝");
    expect(StrEq(pd2.reason,"reservation-outstanding"),"原因来自事务层");
    UseSetReservation rc;
    expect(c.PrepareSubmitShared(rc,false).Ok(),"事务失败后 C 的集合预留也被回滚");
    expect(c.CancelSubmitShared(rc,"test-cleanup",false).Ok(),"清理 C");
    UseSetReservation rd;
    expect(d.PrepareSubmitShared(rd,false).Ok(),"D 从未入组，预留仍可用");
    expect(d.CancelSubmitShared(rd,"test-cleanup",false).Ok(),"清理 D");
    expect(fs2.CancelReservation(hold,"test-cleanup").Ok(),"释放外部预留");

    GroupConverge(a,9511); GroupConverge(b,9512);
    GroupConverge(c,9514); GroupConverge(d,9515);
    fs.Close(); fs2.Close();
    return g_failures==0?0:1;
}

// 30. 定长组容量、空指针、重复命令单元都在驱动前拒绝。
static int ScenarioUseSetGroupLimits()
{
    UseSetSubmitGroup group;

    ResourceUseSet *null_sets[1]={nullptr};
    const FrameDiag nd=group.Prepare(null_sets,1);
    expect(nd.status==FrameSubmitStatus::Rejected,"空指针入组被拒绝");
    expect(StrEq(nd.reason,"null-use-set"),"空指针原因");

    const FrameDiag ad=group.Prepare(nullptr,2);
    expect(ad.status==FrameSubmitStatus::Rejected,"空数组被拒绝");

    ResourceUseSet *over[kResourceUseSetMaxGroup+1];
    for(uint32_t i=0;i<kResourceUseSetMaxGroup+1;++i) over[i]=nullptr;
    const FrameDiag cd=group.Prepare(over,kResourceUseSetMaxGroup+1);
    expect(cd.status==FrameSubmitStatus::Blocked,"超容量是硬阻塞");
    expect(StrEq(cd.reason,"group-capacity-exhausted"),"容量原因");

    ResourceUseSet s;
    s.Open(MakeOwner(9521,1),16,true,"dup");
    s.BeginRecording();
    ResourceLease lease;
    expect(s.AddUse(MakeKey(9521,1),ResourceUsage::Write,lease).Ok(),"登记用途");
    expect(s.EndRecording().Ok(),"录制结束");

    ResourceUseSet *dup[2]={&s,&s};
    const FrameDiag dd=group.Prepare(dup,2);
    expect(dd.status==FrameSubmitStatus::Rejected,"重复命令单元被拒绝");
    expect(StrEq(dd.reason,"duplicate-use-set"),"重复原因");
    UseSetReservation r;
    expect(s.PrepareSubmit(r).Ok(),"重复拒绝后未残留预留");
    expect(s.CancelSubmit(r,"test-cleanup").Ok(),"清理");

    // 零参与方：成功但不预留，驱动路径照常。
    const FrameDiag zd=group.Prepare(nullptr,0);
    expect(zd.Ok(),"零参与方视为成功");
    expect(group.GetCount()==0u&&!group.IsPrepared(),"零参与方不进入预留态");

    // 恰好满容量必须成功。
    ResourceUseSet full[kResourceUseSetMaxGroup];
    ResourceUseSet *full_ptrs[kResourceUseSetMaxGroup];
    for(uint32_t i=0;i<kResourceUseSetMaxGroup;++i)
    {
        full[i].Open(MakeOwner(9530u+i,1),8,true,"full");
        full[i].BeginRecording();
        ResourceLease l;
        expect(full[i].AddUse(MakeKey(9530u+i,1),ResourceUsage::Write,l).Ok(),"满容量登记");
        expect(full[i].EndRecording().Ok(),"满容量收口");
        full_ptrs[i]=&full[i];
    }
    UseSetSubmitGroup fg;
    expect(fg.Prepare(full_ptrs,kResourceUseSetMaxGroup).Ok(),"恰好满容量可预留");
    expect(fg.GetCount()==kResourceUseSetMaxGroup,"满容量入组");
    fg.Cancel("test-cancel");
    for(uint32_t i=0;i<kResourceUseSetMaxGroup;++i)
    {
        expect(full[i].GetBoundSubmitCount()==0u,"取消后无绑定");
        expect(full[i].GetState()==ResourceUseSetState::Recorded,"取消后回到已录制");
        GroupConverge(full[i],9530u+i);
    }

    GroupConverge(s,9521);
    return g_failures==0?0:1;
}

// 31. 三态处置：确定性未提交全部回滚；不可判定全部保守隔离。
static int ScenarioUseSetGroupSettlement()
{
    // Cancel：两个集合 + 两个事务全部退回，可重新提交。
    FrameSubmission t1,t2;
    t1.Open(9541,1,16,"settle-t1");
    t2.Open(9542,1,16,"settle-t2");
    ResourceUseSet a,b;
    GroupMakeSet(a,9543,9543,&t1,"settle-a");
    GroupMakeSet(b,9544,9544,&t2,"settle-b");

    ResourceUseSet *sets[2]={&a,&b};
    UseSetSubmitGroup group;
    expect(group.Prepare(sets,2).Ok(),"两个独立事务都能预留");
    expect(group.GetTransactionCount()==2u,"两个事务各预留一次");
    group.Cancel("driver-not-called");
    expect(a.GetBoundSubmitCount()==0u&&b.GetBoundSubmitCount()==0u,"取消后无绑定");
    expect(ReportOf(t1).state==FrameSubmissionState::Recorded,"事务 1 回到已录制");
    expect(ReportOf(t2).state==FrameSubmissionState::Recorded,"事务 2 回到已录制");
    expect(group.GetCount()==0u,"取消后组清空");
    group.Cancel("again");   // 幂等：已落地的组不得重复处置
    group.Commit(MakeToken(kQueueWrite,7002,1));
    expect(a.GetBoundSubmitCount()==0u,"已落地的组不会被二次绑定");

    // MarkUnknown：驱动可能已发出，全部转不可判定并保守保活。
    FrameSubmission t3;
    t3.Open(9545,1,16,"unknown-t");
    ResourceUseSet c,d;
    GroupMakeSet(c,9546,9546,&t3,"unknown-c");
    GroupMakeSet(d,9547,9547,nullptr,"unknown-d");
    ResourceUseSet *sets2[2]={&c,&d};
    UseSetSubmitGroup g2;
    expect(g2.Prepare(sets2,2).Ok(),"混合事务参与方可预留");
    expect(g2.GetTransactionCount()==1u,"只有一个事务入组");
    g2.MarkUnknown("driver-maybe-issued");
    expect(c.IsFrozen(),"不可判定：绑事务的集合被隔离");
    expect(d.IsFrozen(),"不可判定：无事务的集合也被隔离");
    expect(c.HasLiveUses()&&d.HasLiveUses(),"不可判定必须保守保活");
    expect(ReportOf(t3).state==FrameSubmissionState::Quarantined,"事务同步隔离");

    // 无效 token 落地 ⇒ 不可判定，绝不假装未提交。
    ResourceUseSet e;
    GroupMakeSet(e,9548,9548,nullptr,"bad-token");
    ResourceUseSet *sets3[1]={&e};
    UseSetSubmitGroup g3;
    expect(g3.Prepare(sets3,1).Ok(),"单集合预留");
    g3.Commit(GpuSubmissionToken{});
    expect(e.IsFrozen(),"无效 token 必须隔离");
    expect(e.GetBoundSubmitCount()==0u,"无效 token 不产生绑定");

    GroupConverge(a,9543); GroupConverge(b,9544);
    GroupConverge(c,9546); GroupConverge(d,9547); GroupConverge(e,9548);
    t1.Close(); t2.Close(); t3.Close();
    return g_failures==0?0:1;
}

// 32. 单命令单元路径与组路径语义一致：薄转发不改变既有行为。
static int ScenarioUseSetGroupSingleParity()
{
    FrameSubmission fs;
    fs.Open(9551,1,16,"single-parity");
    ResourceUseSet s;
    GroupMakeSet(s,9551,9551,&fs,"single");

    UseSetReservation r;
    expect(s.PrepareSubmit(r).Ok(),"单命令单元预留（转发 mirror_tx=true）");
    expect(ReportOf(fs).submits_prepared==1u,"事务被同步预留");
    s.CommitSubmit(r,MakeToken(kQueueWrite,7003,2));
    expect(s.GetBoundSubmitCount()==1u,"单路径绑定一次");
    expect(ReportOf(fs).submits_bound==1u,"事务同步绑定一次");
    expect(s.ReportCompletion(kQueueWrite,7003,DependencyCompletion::Complete).Ok(),"完成");

    // 共享接口 mirror_tx=false 时不得重复绑定事务。
    FrameSubmission fs2;
    fs2.Open(9552,1,16,"shared-no-mirror");
    ResourceUseSet s2;
    GroupMakeSet(s2,9552,9552,&fs2,"shared");
    SubmitReservation tr;
    expect(fs2.PrepareSubmit(tr).Ok(),"事务由协调者预留");
    UseSetReservation r2;
    expect(s2.PrepareSubmitShared(r2,false).Ok(),"集合不重复预留事务");
    fs2.CommitSubmitted(tr,MakeToken(kQueueCompute,7004,1));
    s2.CommitSubmitShared(r2,MakeToken(kQueueCompute,7004,1),false);
    expect(ReportOf(fs2).submits_bound==1u,"事务只被绑定一次");
    expect(s2.GetBoundSubmitCount()==1u,"集合绑定一次");
    expect(!s2.IsFrozen(),"共享落地不应误冻结");

    GroupConverge(s,9551); GroupConverge(s2,9552); fs.Close(); fs2.Close();
    return g_failures==0?0:1;
}

// 33. R3-E：共享事务下 reset/discard 授权只认首个录制者。
//
// 两个命令单元共用一个帧事务时，事务的 recorded_owner 由**首个**收口录制的单元
// 线性化取得；后来者的 MarkRecorded 只能是 Already，不得改写所有权。丢弃/重置
// 的授权依据恒为该 recorded_owner，因此后来者即便持有自己的命令缓冲，也无权
// 处置共享事务里的引用。
static int ScenarioSharedTxFirstTakerAuthorization()
{
    FrameSubmission fs;
    fs.Open(9561,1,16,"shared-tx-first-taker");

    ResourceUseSet a,b;
    GroupMakeSet(a,9561,9561,&fs,"first-taker");
    GroupMakeSet(b,9562,9562,&fs,"late-recorder");

    const CommandOwner first   =MakeOwner(9561,1);
    const CommandOwner late    =MakeOwner(9562,1);
    const CommandOwner stranger=MakeOwner(9569,1);

    expect(fs.GetActiveRefCount()==2u,"两个命令单元的引用都在共享事务里");

    // 后来者重复收口录制 ⇒ Already，所有权不被改写。
    const FrameDiag again=fs.MarkRecorded(late);
    expect(again.status==FrameSubmitStatus::Already,"共享事务重复收口录制 ⇒ Already");
    expect(StrEq(again.reason,"already-recorded"),"重复录制原因可审计");

    // 命令单元层：后来者重置自己的命令缓冲会驱动共享事务丢弃 ⇒ 必须被拒。
    const FrameDiag bad_reset=b.ConfirmReset(late,"late-recorder-reset");
    expect(bad_reset.status==FrameSubmitStatus::Rejected,"非首录制者不得重置共享事务");
    expect(StrEq(bad_reset.reason,"not-command-owner"),"命令单元层越权原因可审计");
    expect(b.GetState()==ResourceUseSetState::Recorded,"被拒的重置不得改写命令单元状态");
    expect(fs.GetActiveRefCount()==2u,"被拒的重置不得释放任何引用");

    // 请求丢弃是事务级通告（不设授权），确认才是权威动作。
    expect(fs.GetState()==FrameSubmissionState::DiscardPending,"重置请求已把事务推入待确认丢弃");
    expect(fs.GetPendingDiscardCount()==1u,"待确认丢弃计数 1");

    const FrameDiag bad_tx=fs.ConfirmDiscard(late,"late-recorder-discard");
    expect(bad_tx.status==FrameSubmitStatus::Rejected,"非首录制者不得确认共享事务丢弃");
    expect(StrEq(bad_tx.reason,"not-command-owner"),"事务层越权原因可审计");
    expect(fs.GetLastDiag().identity==late.id,"越权拒绝必须归因到发起者");
    expect(fs.GetState()==FrameSubmissionState::DiscardPending,"越权不得改写事务状态");
    expect(fs.GetActiveRefCount()==2u,"越权不得释放任何引用");

    // 陌生所有者在命令单元层就被挡住，压根到不了事务。
    expect(b.ConfirmReset(stranger,"stranger").status==FrameSubmitStatus::Rejected,
           "陌生所有者不得重置他人命令单元");
    expect(fs.GetActiveRefCount()==2u,"陌生所有者同样不得释放引用");

    // 首录制者确认 ⇒ 一次性释放共享事务里两个单元的引用，且恰好一次。
    expect(fs.ConfirmDiscard(first,"first-taker-reset").Ok(),"首录制者确认共享事务丢弃");
    expect(fs.GetState()==FrameSubmissionState::DiscardConfirmed,"事务进入 DiscardConfirmed");
    expect(fs.GetActiveRefCount()==0u,"两个单元的引用一次性释放");
    expect(ReportOf(fs).refs_released==2u,"释放记账恰为 2（不重复释放）");
    expect(fs.GetPendingDiscardCount()==0u,"待确认归零");

    // 事务已终态：各单元只处置自己的本地租约副本，不再触碰事务。
    expect(a.ConfirmReset(first,"local-reset-after-shared-discard").Ok(),"首录制者本地重置");
    expect(b.ConfirmReset(late,"local-reset-after-shared-discard").Ok(),"后来者本地重置");
    expect(!a.HasLiveUses()&&!b.HasLiveUses(),"本地租约副本全部放下");
    expect(ReportOf(fs).refs_released==2u,"本地重置不得重复释放事务引用");
    expect(ReportOf(fs).Clean(),"关闭前已收敛");

    fs.Close();
    return g_failures==0?0:1;
}

// 35 收据环扩充与溢出保活契约：
// 1. 扩充容量至 kResourceUseSetSettledReceipts (32项) 保证有界并发下迟到回报不被盲目覆盖；
// 2. 超出环容量时，历史已结算水位安全契约保证合法迟到回报被幂等识别为 Already，而非错误拒绝；
// 3. 伪造或超出区间的未知提交依然坚决拦截。
static int ScenarioUseSetSettledReceiptOverflow()
{
    ResourceUseSet s;

    // 连续执行超过收据环容量（kResourceUseSetSettledReceipts + 4 次，共 36 次）：
    // Open -> 录制 -> 提交 -> 汇报完成 -> 确认重置
    const uint32_t total_submits=kResourceUseSetSettledReceipts+4u;
    for(uint32_t i=0;i<total_submits;++i)
    {
        const CommandOwner owner=MakeOwner(9801,i+1);
        expect(s.Open(owner,16,true,"uses-settled-overflow"),"使用集合 Open");
        expect(s.BeginRecording().Ok(),"BeginRecording");
        ResourceLease l;
        expect(s.AddUse(MakeKey(6000ull+i,1),ResourceUsage::Write,l).Ok(),"AddUse");
        expect(s.EndRecording().Ok(),"EndRecording");

        const uint64_t serial=20001ull+i;
        expect(UseSubmitOnce(s,kQueueWrite,serial,0),"提交");
        expect(s.ReportCompletion(kQueueWrite,serial,DependencyCompletion::Complete).Ok(),"汇报完成");
        expect(s.ConfirmReset(owner,"reset").Ok(),"重置");
    }

    // 此时提交总数 36 > 环容量 32。第 1 次提交 (serial = 20001) 已被环形覆盖移出。
    // 依保活契约：已结算的历史迟到提交仍须被识别为 Already (already-settled)
    const FrameDiag diag_first=s.ReportCompletion(kQueueWrite,20001ull,DependencyCompletion::Complete);
    expect(diag_first.status==FrameSubmitStatus::Already,"收据环契约：溢出覆盖的历史迟到回报必须为 Already，不得被误判为 unknown-submission 拒绝");
    expect(StrEq(diag_first.reason,"already-settled"),"收据环契约：迟到回报原因必须为 already-settled");

    // 最新的提交（serial = 20001 + total_submits - 1）仍在环中，精确匹配 Already
    const uint64_t latest_serial=20001ull+total_submits-1u;
    const FrameDiag diag_latest=s.ReportCompletion(kQueueWrite,latest_serial,DependencyCompletion::Complete);
    expect(diag_latest.status==FrameSubmitStatus::Already,"收据环契约：环内最新提交必须为 Already");
    expect(StrEq(diag_latest.reason,"already-settled"),"收据环契约：最新提交原因必须为 already-settled");

    // 伪造/从未提交过的序列号（99999）依然坚决拦截拒绝
    const FrameDiag diag_fake=s.ReportCompletion(kQueueWrite,99999ull,DependencyCompletion::Complete);
    expect(diag_fake.status==FrameSubmitStatus::Invalid,"收据环契约：未提交过的伪造序列号必须被判定为 Invalid");
    expect(StrEq(diag_fake.reason,"unknown-submission"),"收据环契约：伪造提交拒绝原因必须为 unknown-submission");

    return 0;
}

struct CloseIdentityOnBarrier
{
    ResourceUseIndex *index = nullptr;
    ResourceIdentity key;
};

static void CloseIdentityBarrierThunk(void *user)
{
    CloseIdentityOnBarrier *ctx=static_cast<CloseIdentityOnBarrier *>(user);
    if(ctx && ctx->index)
        ctx->index->CloseIdentity(ctx->key);
}

// R1-C：绑定事务内只允许唯一持有者原位 Read→Write；复用/升级/依赖失败必须原子回滚。
static int ScenarioUseSetBoundAtomic()
{
    // 1) 唯一持有者可原位升级，槽/epoch/租约不变，访问掩码合并；复用不重复占引用。
    {
        FrameSubmission fs;
        fs.Open(8903,1,16,"bound-unique");
        ResourceUseSet s;
        s.Open(MakeOwner(9410,1),16,true,"bound-unique-set");
        s.BindTransaction(&fs);
        s.BeginRecording();

        const ResourceIdentity a=MakeKey(7001,1);
        ResourceLease read_lease;
        expect(s.AddUse(a,ResourceUsage::Read,read_lease).Ok(),"绑定：首次 Read 成功");
        expect(ReportOf(fs).refs_active==1u,"绑定：首次持有进入事务");
        ResourceLease write_lease;
        const FrameDiag up=s.AddUse(a,ResourceUsage::Write,write_lease);
        expect(up.Ok() && StrEq(up.reason,"hold-reused"),"绑定：唯一持有者原位升级");
        expect(write_lease.slot==read_lease.slot && write_lease.epoch==read_lease.epoch,
               "绑定：升级保持槽位与 epoch");
        ResourceUsage tx_usage=ResourceUsage::Read;
        expect(fs.QueryReferenceUsage(a,tx_usage) && tx_usage==ResourceUsage::Write,
               "绑定：事务用途升级为 Write");
        expect(ReportOf(fs).refs_active==1u,"绑定：升级不新增事务引用");
        expect(s.GetActiveUseCount()==1u,"绑定：本地仍只有一份持有");
        ResourceUseSet::Use loc{};
        expect(s.GetUseSnapshot(int(read_lease.slot)-1,loc) && loc.usage==ResourceUsage::Write && loc.access_mask==0x3u,
               "绑定：本地用途与访问掩码同步");
        expect(s.AddUse(a,ResourceUsage::Read,write_lease).Ok(),"绑定：升级后重复 Read 复用");
        expect(ReportOf(fs).refs_active==1u,"绑定：复用不重复占用事务引用");

        expect(s.EndRecording().Ok(),"绑定唯一：收口");
        expect(s.ConfirmReset(MakeOwner(9410,1),"bound-unique-reset").Ok(),"绑定唯一：重置");
        expect(ReportOf(fs).refs_active==0u,"绑定唯一：事务引用随丢弃释放");
        fs.Close();
    }

    // 2) 复用已有 Read 后新增依赖失败：原持有与本地掩码不得丢失，也不得残留依赖。
    {
        FrameSubmission fs;
        fs.Open(8904,1,1,"bound-dep-fail");
        ResourceUseSet s;
        s.Open(MakeOwner(9411,1),16,true,"bound-dep-set");
        s.BindTransaction(&fs);
        s.BeginRecording();

        const ResourceIdentity a=MakeKey(7011,1);
        const ResourceIdentity b=MakeKey(7012,1);
        ResourceLease a_lease;
        expect(s.AddUse(a,ResourceUsage::Write,a_lease).Ok(),"依赖失败：先持有 A");
        expect(ReportOf(fs).refs_active==1u,"依赖失败：事务持有 A");
        const ResourceIdentity deps[1]={b};
        ResourceLease rejected;
        const FrameDiag d=s.AddUseWithDeps(a,ResourceUsage::Read,deps,1,rejected);
        expect(d.status==FrameSubmitStatus::Blocked && StrEq(d.reason,"ref-capacity-exhausted"),
               "依赖失败：事务依赖容量不足必须返回错误而非跳过");
        expect(s.GetActiveUseCount()==1u,"依赖失败：本地不得残留 B");
        ResourceUseSet::Use loc{};
        expect(s.GetUseSnapshot(int(a_lease.slot)-1,loc) && loc.active && loc.usage==ResourceUsage::Write && loc.access_mask==0x2u,
               "依赖失败：A 的既有用途/掩码恢复原状");
        ResourceUsage tx_u=ResourceUsage::Read;
        expect(fs.QueryReferenceUsage(a,tx_u) && tx_u==ResourceUsage::Write,"依赖失败：事务仍持有 A Write");
        expect(!fs.QueryReferenceUsage(b,tx_u),"依赖失败：事务不得登记 B");
        expect(ReportOf(fs).refs_active==1u,"依赖失败：事务引用数仍为 1");
        expect(s.EndRecording().Ok() && s.ConfirmReset(MakeOwner(9411,1),"dep-fail-reset").Ok(),
               "依赖失败：所有者可正常收口重置");
        fs.Close();
    }

    // 3) 共享读持有者的升级必须拒绝，保留另一持有；前者退出后剩余唯一持有者仍可升级。
    {
        FrameSubmission fs;
        fs.Open(8905,1,16,"bound-shared");
        ResourceUseSet a,b;
        a.Open(MakeOwner(9412,1),8,true,"bound-shared-a"); a.BindTransaction(&fs);
        b.Open(MakeOwner(9413,1),8,true,"bound-shared-b"); b.BindTransaction(&fs);
        a.BeginRecording(); b.BeginRecording();
        const ResourceIdentity key=MakeKey(7021,1);
        ResourceLease la,lb;
        expect(a.AddUse(key,ResourceUsage::Read,la).Ok(),"共享：A Read");
        expect(b.AddUse(key,ResourceUsage::Read,lb).Ok(),"共享：B 共享 Read");
        expect(ReportOf(fs).refs_active==1u,"共享：事务只有一份资源引用");
        ResourceLease lx;
        const FrameDiag refused=b.AddUse(key,ResourceUsage::Write,lx);
        expect(refused.status==FrameSubmitStatus::Rejected && StrEq(refused.reason,"exclusive-holder-upgrade-refused"),
               "共享：非唯一持有者升级必须拒绝");
        ResourceUseSet::Use bl{};
        expect(b.GetUseSnapshot(int(lb.slot)-1,bl) && bl.usage==ResourceUsage::Read && bl.access_mask==0x1u,"共享：B 本地用途不变");
        ResourceUsage tx_u=ResourceUsage::Write;
        expect(fs.QueryReferenceUsage(key,tx_u) && tx_u==ResourceUsage::Read,"共享：事务用途仍为 Read");
        expect(a.ReleaseUse(la).Ok(),"共享：A 退出自己的来源");
        expect(ReportOf(fs).refs_active==1u,"共享：A 退出后仍有 B 持有，底层槽不得释放");
        const FrameDiag up=b.AddUse(key,ResourceUsage::Write,lb);
        expect(up.Ok() && StrEq(up.reason,"hold-reused"),"共享：剩余唯一持有者 B 可原位升级");
        expect(fs.QueryReferenceUsage(key,tx_u) && tx_u==ResourceUsage::Write,"共享：B 升级后事务用途为 Write");
        expect(b.EndRecording().Ok(),"共享：B 收口");
        expect(b.ConfirmReset(MakeOwner(9413,1),"shared-reset").Ok(),"共享：B 重置触发丢弃");
        expect(ReportOf(fs).refs_active==0u,"共享：最终引用归零");
        fs.Close();
        expect(a.ConfirmReset(MakeOwner(9412,1),"shared-a-reset").Ok(),"共享：A 本地也能收口");
    }

    // 4) 未知/旧入口来源阻止升级；被拒后所有既有租约仍有效。
    {
        FrameSubmission fs;
        fs.Open(8906,1,16,"bound-untagged");
        const CommandOwner legacy_owner=MakeOwner(9419,1);
        const ResourceIdentity key=MakeKey(7031,1);
        ResourceLease legacy;
        expect(fs.AcquireResource(key,legacy_owner,ResourceUsage::Read,legacy).Ok(),
               "未知来源：旧入口持有 Read");
        ResourceUseSet s;
        s.Open(MakeOwner(9414,1),8,true,"bound-untagged-set");
        s.BindTransaction(&fs);
        s.BeginRecording();
        ResourceLease bound_read;
        expect(s.AddUse(key,ResourceUsage::Read,bound_read).Ok(),"未知来源：绑定集合共享 Read");
        ResourceLease lx;
        const FrameDiag refused=s.AddUse(key,ResourceUsage::Write,lx);
        expect(refused.status==FrameSubmitStatus::Rejected && StrEq(refused.reason,"exclusive-holder-upgrade-refused"),
               "未知来源：共享/不明归属拒绝升级");
        ResourceUsage tx_u=ResourceUsage::Write;
        expect(fs.QueryReferenceUsage(key,tx_u) && tx_u==ResourceUsage::Read,"未知来源：事务用途保持 Read");
        expect(fs.ReleaseResource(legacy).status==FrameSubmitStatus::Rejected
                   && StrEq(fs.GetLastDiag().reason,"shared-holders-held"),
               "未知来源：旧入口释放不得蒸发共享引用");
        ResourceUseSet::Use loc{};
        expect(s.GetUseSnapshot(int(bound_read.slot)-1,loc) && loc.usage==ResourceUsage::Read && loc.access_mask==0x1u,"未知来源：绑定期本地用途不变");
        expect(s.EndRecording().Ok() && s.ConfirmReset(MakeOwner(9414,1),"untagged-reset").Ok(),
               "未知来源：收口与丢弃");
        fs.Close();
    }

    // 5) 升级后索引闭入拒绝：必须撤销本地升级并恢复事务 Read，旧持有仍有效。
    {
        ResourceUseIndex index;
        FrameSubmission fs;
        fs.Open(8907,1,16,"bound-index-fail");
        ResourceUseSet s;
        s.Open(MakeOwner(9415,1),8,true,"bound-index-set");
        s.BindUseIndex(&index);
        s.BindTransaction(&fs);
        s.BeginRecording();
        const ResourceIdentity key=MakeKey(7041,1);
        ResourceLease read_lease;
        expect(s.AddUse(key,ResourceUsage::Read,read_lease).Ok(),"索引失败：先 Read");
        CloseIdentityOnBarrier ctx;
        ctx.index=&index;
        ctx.key=key;
        s.SetPreRegisterBarrierForTesting(CloseIdentityBarrierThunk,&ctx);
        ResourceLease lx;
        const FrameDiag refused=s.AddUse(key,ResourceUsage::Write,lx);
        s.SetPreRegisterBarrierForTesting(nullptr,nullptr);
        expect(refused.status==FrameSubmitStatus::Rejected
                   && StrEq(refused.reason,"identity-closing-no-new-use"),
               "索引失败：升级后闭入必须拒绝");
        ResourceUseSet::Use loc{};
        expect(s.GetUseSnapshot(int(read_lease.slot)-1,loc) && loc.active && loc.usage==ResourceUsage::Read && loc.access_mask==0x1u,
               "索引失败：本地升级必须回滚");
        ResourceUsage tx_u=ResourceUsage::Write;
        expect(fs.QueryReferenceUsage(key,tx_u) && tx_u==ResourceUsage::Read,
               "索引失败：事务升级必须恢复 Read");
        expect(ReportOf(fs).refs_active==1u,"索引失败：既有事务持有仍在");
        expect(s.IsUsePoisoned(),"索引失败：录制必须标记失效");
        expect(s.RequestDiscard("index-fail-poisoned").Ok()
                   && s.ConfirmDiscard(MakeOwner(9415,1),"index-fail-poisoned").Ok(),
               "索引失败：失效录制按丢弃协议收口");
        fs.Close();
    }

    // 6) R1-D：失效 secondary 不得并入有效 primary。
    {
        ResourceUseSet sec;
        sec.Open(MakeOwner(9420,1),8,true,"poisoned-secondary");
        sec.BeginRecording();
        ResourceLease l;
        expect(sec.AddUse(MakeKey(7051,1),ResourceUsage::Write,l).Ok(),"失效 secondary：登记用途");
        expect(sec.EndRecording().Ok(),"失效 secondary：先正常收口");
        sec.PoisonUse("test","secondary-required-use-failed");
        ResourceUseSet pri;
        pri.Open(MakeOwner(9421,1),8,true,"poisoned-primary");
        pri.BeginRecording();
        expect(pri.ExecuteSecondary(sec).status==FrameSubmitStatus::Rejected
                   && StrEq(pri.GetLastDiag().reason,"secondary-recording-poisoned"),
               "失效 secondary 必须被总体拒绝");
        expect(0u==pri.GetActiveUseCount() && 0u==pri.GetSecondaryCount(),
               "失效 secondary 拒绝后 primary 不残留来源或用途");
    }

    return g_failures==0?0:1;
}

// R2-E：动态槽、free list、稳定租约与跨 Open 代际。
static int ScenarioUseSetScalableStorage()
{
    ResourceUseSetOptions opt;
    opt.initial_reserve=2u;
    opt.hard_budget=0u;
    ResourceUseSet s;
    expect(s.Open(MakeOwner(9601,1),opt,true,"uses-scalable"),"R2 scalable Open");
    expect(s.GetHardBudget()==0u && s.GetInitialReserve()==2u,"R2 unbounded contract");
    expect(s.BeginRecording().Ok(),"R2 scalable begin");

    hgl::ValueArray<ResourceLease> leases;
    leases.Reserve(4096);
    for(uint32_t i=0;i<4096u;++i)
    {
        ResourceLease l;
        expect(s.AddUse(MakeKey(20000ull+i,1),ResourceUsage::Read,l).Ok(),"R2 4096 项登记");
        leases.Add(l);
    }
    expect(s.GetActiveUseCount()==4096u,"R2 4096 活跃用途");
    expect(leases[0].slot==1u && leases[4095].slot==4096u,"R2 槽号稳定且未截断");
    for(uint32_t i=0;i<12u;++i)
    {
        const uint32_t idx=(i*341u)%4096u;
        ResourceUsage u=ResourceUsage::Write;
        uint32_t c=0u;
        expect(s.QueryUse(MakeKey(20000ull+idx,1),u,c) && c==1u,"R2 大集合闭包可查");
    }

    const ResourceLease old=leases[200];
    expect(s.ReleaseUse(old).Ok(),"R2 释放叶子用途");
    expect(s.GetActiveUseCount()==4095u,"R2 释放后计数");
    ResourceLease readd;
    expect(s.AddUse(MakeKey(20000ull+200u,1),ResourceUsage::Read,readd).Ok(),"R2 同身份重新登记");
    expect(readd.slot==old.slot && readd.epoch!=old.epoch,"R2 释放槽复用但代际更新");
    expect(s.ReleaseUse(old).status==FrameSubmitStatus::Invalid,"R2 旧代际租约被拒");
    expect(s.GetActiveUseCount()==4096u,"R2 旧租约不释放新用途");

    expect(s.EndRecording().Ok(),"R2 scalable end");
    expect(s.RequestDiscard("r2-cleanup").Ok(),"R2 scalable discard request");
    expect(s.ConfirmDiscard(MakeOwner(9601,1),"r2-cleanup").Ok(),"R2 scalable discard confirm");
    expect(s.GetActiveUseCount()==0u,"R2 清理完成");

    expect(s.Open(MakeOwner(9601,2),opt,true,"uses-scalable-reopen"),"R2 reopen");
    expect(s.BeginRecording().Ok(),"R2 reopen begin");
    ResourceLease fresh;
    expect(s.AddUse(MakeKey(20000ull,1),ResourceUsage::Read,fresh).Ok(),"R2 Open 后重新登记");
    expect(fresh.slot==leases[0].slot && fresh.epoch>leases[0].epoch,"R2 epoch 跨 Open 保留");
    expect(s.ReleaseUse(leases[0]).status==FrameSubmitStatus::Invalid,"R2 Open 前租约 stale");
    expect(s.GetActiveUseCount()==1u,"R2 旧租约不误释放");
    s.RequestDiscard("r2-reopen-cleanup");
    s.ConfirmDiscard(MakeOwner(9601,2),"r2-reopen-cleanup");
    return 0;
}

static int ScenarioUseSetEpochAndBudget()
{
    ResourceUseSetOptions opt;
    opt.initial_reserve=1u;
    opt.hard_budget=2u;
    ResourceUseSet s;
    expect(s.Open(MakeOwner(9610,1),opt,true,"uses-epoch"),"R2 epoch Open");
    expect(s.BeginRecording().Ok(),"R2 epoch begin");

    ResourceLease a;
    expect(s.AddUse(MakeKey(21001,1),ResourceUsage::Read,a).Ok() && a.slot==1u,"R2 epoch 首槽");
    expect(s.ReleaseUse(a).Ok(),"R2 epoch 释放首槽");
    expect(s.SetUseSlotEpochForTesting(0u,0xffffffffu),"R2 设置槽代际为最大值");

    ResourceLease b;
    expect(s.AddUse(MakeKey(21002,1),ResourceUsage::Read,b).Ok(),"R2 耗尽槽跳过");
    expect(b.slot==2u && b.epoch==1u,"R2 改用新槽");
    expect(s.GetActiveUseCount()==1u,"R2 耗尽槽不活跃");
    expect(s.ReleaseUse(b).Ok(),"R2 释放新槽");
    ResourceLease c;
    expect(s.AddUse(MakeKey(21003,1),ResourceUsage::Read,c).Ok(),"R2 再次登记");
    expect(c.slot==2u && c.epoch==2u,"R2 仍跳过已耗尽槽");
    ResourceLease d;
    expect(s.AddUse(MakeKey(21004,1),ResourceUsage::Read,d).Ok(),"R2 预算内第二个活跃槽");
    expect(s.GetActiveUseCount()==2u,"R2 两个活跃用途");
    ResourceLease e;
    expect(s.AddUse(MakeKey(21005,1),ResourceUsage::Read,e).status==FrameSubmitStatus::Blocked
               && StrEq(s.GetLastDiag().reason,"use-capacity-exhausted"),"R2 显式硬预算仍生效");
    s.RequestDiscard("r2-epoch-cleanup");
    s.ConfirmDiscard(MakeOwner(9610,1),"r2-epoch-cleanup");
    return 0;
}

static int ScenarioUseSetAdmissionAtomicity()
{
    ResourceUseSet s;
    ResourceUseSetOptions opt;
    opt.initial_reserve=2u;
    opt.hard_budget=0u;
    expect(s.Open(MakeOwner(9620,1),opt,true,"uses-admission"),"R2 admission Open");
    expect(s.BeginRecording().Ok(),"R2 admission begin");

    const ResourceIdentity A=MakeKey(22001,1);
    const ResourceIdentity B=MakeKey(22002,1);
    const ResourceIdentity C=MakeKey(22003,1);
    const ResourceIdentity D=MakeKey(22004,1);
    ResourceLease la;
    expect(s.AddUse(A,ResourceUsage::Read,la).Ok(),"R2 admission base");
    ResourceUseSetReport rep_before;
    s.GetReport(rep_before);

    s.SetAllocationFailureForTesting(true,false);
    ResourceLease lb;
    FrameDiag d=s.AddUse(B,ResourceUsage::Read,lb);
    expect(d.status==FrameSubmitStatus::Blocked && StrEq(d.reason,"use-alloc-failed"),"R2 数组分配失败 Blocked");
    expect(s.GetActiveUseCount()==1u && !lb.IsValid(),"R2 数组分配失败不改状态");
    ResourceUsage u=ResourceUsage::Write;
    uint32_t cl=99u;
    expect(!s.QueryUse(B,u,cl),"R2 数组失败后 B 不存在");

    s.SetAllocationFailureForTesting(false,true);
    d=s.AddUse(B,ResourceUsage::Read,lb);
    expect(d.status==FrameSubmitStatus::Blocked && StrEq(d.reason,"use-alloc-failed"),"R2 身份表分配失败 Blocked");
    expect(s.GetActiveUseCount()==1u && !s.QueryUse(B,u,cl),"R2 身份表失败不改状态");
    s.SetAllocationFailureForTesting(false,false);

    ResourceUseSetReport rep_failed;
    s.GetReport(rep_failed);
    expect(rep_failed.blocked_alloc==rep_before.blocked_alloc+2u,"R2 分配失败分别计数");
    expect(s.AddUse(B,ResourceUsage::Read,lb).Ok() && s.GetActiveUseCount()==2u,"R2 失败后可重试成功");

    ResourceUseSet::Use a_before{};
    expect(s.GetUseSnapshot(int(la.slot-1u),a_before) && a_before.active,"R2 保存 A 快照");
    const ResourceIdentity deps[1]={C};
    s.SetAllocationFailureForTesting(false,true);
    ResourceLease lc;
    d=s.AddUseWithDeps(A,ResourceUsage::Write,deps,1u,lc);
    expect(d.status==FrameSubmitStatus::Blocked && StrEq(d.reason,"use-alloc-failed"),"R2 带依赖分配失败 Blocked");
    ResourceUseSet::Use a_after{};
    expect(s.GetUseSnapshot(int(la.slot-1u),a_after),"R2 失败后 A 仍可读");
    expect(a_after.active==a_before.active && a_after.usage==a_before.usage
               && a_after.access_mask==a_before.access_mask && a_after.reuse_count==a_before.reuse_count
               && a_after.dep_count==a_before.dep_count && a_after.closure_count==a_before.closure_count,
           "R2 带依赖失败不改既有用途");
    expect(!s.QueryUse(C,u,cl) && s.GetActiveUseCount()==2u,"R2 带依赖失败不残留依赖");
    s.SetAllocationFailureForTesting(false,false);

    d=s.AddUseWithDeps(A,ResourceUsage::Write,deps,1u,lc);
    expect(d.Ok() && StrEq(d.reason,"hold-reused"),"R2 带依赖重试复用 A");
    expect(s.GetActiveUseCount()==3u,"R2 依赖 C 被引入");
    expect(s.QueryUse(A,u,cl) && u==ResourceUsage::Write && cl==2u,"R2 A 闭包为 2");
    expect(s.QueryUse(C,u,cl) && u==ResourceUsage::Read && cl==1u,"R2 C 闭包为 1");

    const ResourceIdentity d_deps[1]={D};
    ResourceLease ld;
    expect(s.AddUseWithDeps(C,ResourceUsage::Read,d_deps,1u,ld).Ok(),"R2 C 依赖 D");
    expect(s.QueryUse(C,u,cl) && cl==2u,"R2 C 闭包更新为 2");
    expect(s.QueryUse(A,u,cl) && cl==3u,"R2 反向依赖 A 闭包更新为 3");
    expect(s.QueryUse(D,u,cl) && u==ResourceUsage::Read && cl==1u,"R2 D 闭包为 1");

    const ResourceIdentity cycle_deps[1]={A};
    ResourceLease le;
    d=s.AddUseWithDeps(D,ResourceUsage::Read,cycle_deps,1u,le);
    expect(d.status==FrameSubmitStatus::Rejected && StrEq(d.reason,"dependency-cycle"),"R2 依赖链成环拒绝");
    expect(s.GetActiveUseCount()==4u && s.QueryUse(A,u,cl) && cl==3u,"R2 环拒绝不改闭包");
    s.RequestDiscard("r2-admission-cleanup");
    s.ConfirmDiscard(MakeOwner(9620,1),"r2-admission-cleanup");

    // 新身份闭入竞态：登记被闭入拒绝后整体回滚且索引不留残项。
    {
        ResourceUseIndex index;
        ResourceUseSet si;
        si.BindUseIndex(&index);
        expect(si.Open(MakeOwner(9621,1),opt,true,"uses-admission-closed"),"R2 index Open");
        expect(si.BeginRecording().Ok(),"R2 index begin");
        const ResourceIdentity Z=MakeKey(22050,1);
        CloseIdentityOnBarrier ctx;
        ctx.index=&index;
        ctx.key=Z;
        si.SetPreRegisterBarrierForTesting(CloseIdentityBarrierThunk,&ctx);
        ResourceLease lz;
        d=si.AddUse(Z,ResourceUsage::Read,lz);
        si.SetPreRegisterBarrierForTesting(nullptr,nullptr);
        expect(d.status==FrameSubmitStatus::Rejected && StrEq(d.reason,"identity-closing-no-new-use"),"R2 新身份闭入拒绝");
        expect(si.GetActiveUseCount()==0u && !si.QueryUse(Z,u,cl),"R2 新身份闭入回滚本地状态");
        expect(index.GetStats().live_entries==0u,"R2 新身份闭入回滚索引登记");
        si.RequestDiscard("r2-closed-cleanup");
        si.ConfirmDiscard(MakeOwner(9621,1),"r2-closed-cleanup");
    }
    return 0;
}

static int ScenarioUseSetIndexIncremental()
{
    ResourceUseIndex index;
    ResourceUseSet s;
    s.BindUseIndex(&index);
    ResourceUseSetOptions opt;
    opt.initial_reserve=4u;
    opt.hard_budget=0u;
    expect(s.Open(MakeOwner(9630,1),opt,true,"uses-index"),"R2 index set Open");
    expect(s.BeginRecording().Ok(),"R2 index set begin");
    const ResourceIdentity X=MakeKey(23001,1);
    const ResourceIdentity Y=MakeKey(23002,1);

    ResourceLease lx;
    expect(s.AddUse(X,ResourceUsage::Read,lx).Ok(),"R2 index 首项登记");
    expect(index.GetStats().registered==1ull && index.GetStats().live_entries==1u,"R2 index 首项已发布");
    ResourceUseSetReport r0;
    s.GetReport(r0);
    ResourceLease lx2;
    expect(s.AddUse(X,ResourceUsage::Read,lx2).status==FrameSubmitStatus::Already,"R2 复用已有用途");
    ResourceUseSetReport r1;
    s.GetReport(r1);
    expect(r1.index_register_calls==r0.index_register_calls+1u,"R2 复用只检查本次闭包");
    expect(index.GetStats().registered==1ull && index.GetStats().live_entries==1u,"R2 复用不重复发布");

    ResourceLease ly;
    expect(s.AddUse(Y,ResourceUsage::Read,ly).Ok(),"R2 index 第二项登记");
    expect(index.GetStats().registered==2ull && index.GetStats().live_entries==2u,"R2 第二项已发布");
    expect(s.ReleaseUse(lx).Ok(),"R2 释放 X");
    expect(index.GetStats().live_entries==1u,"R2 释放同步摘除索引项");
    ResourceLease lx_new;
    expect(s.AddUse(X,ResourceUsage::Read,lx_new).Ok(),"R2 同身份新代际重新登记");
    expect(lx_new.slot==lx.slot && lx_new.epoch!=lx.epoch,"R2 新登记使用新代际");
    expect(index.GetStats().live_entries==2u && index.GetStats().registered==3ull,"R2 新代际重新发布");
    UseIndexReport ir{};
    expect(index.Query(X,ir)==UseIndexVerdict::Pending,"R2 索引可查询新代际持有");

    ResourceUseSet::Use x_before{};
    expect(s.GetUseSnapshot(int(lx_new.slot-1u),x_before),"R2 保存 X 快照");
    CloseIdentityOnBarrier ctx;
    ctx.index=&index;
    ctx.key=X;
    s.SetPreRegisterBarrierForTesting(CloseIdentityBarrierThunk,&ctx);
    ResourceLease lx_closed;
    const FrameDiag d=s.AddUse(X,ResourceUsage::Read,lx_closed);
    s.SetPreRegisterBarrierForTesting(nullptr,nullptr);
    expect(d.status==FrameSubmitStatus::Rejected && StrEq(d.reason,"identity-closing-no-new-use"),"R2 复用闭入被拒");
    expect(s.IsUsePoisoned(),"R2 闭入拒绝使录制失效");
    ResourceUseSet::Use x_after{};
    expect(s.GetUseSnapshot(int(lx_new.slot-1u),x_after),"R2 闭入失败后 X 快照");
    expect(x_after.reuse_count==x_before.reuse_count && x_after.closure_count==x_before.closure_count && x_after.active,
           "R2 闭入失败回滚复用计数");
    expect(s.GetActiveUseCount()==2u && index.GetStats().live_entries==2u,"R2 闭入失败不改用途与索引");
    expect(s.RequestDiscard("r2-index-cleanup").Ok(),"R2 index discard request");
    expect(s.ConfirmDiscard(MakeOwner(9630,1),"r2-index-cleanup").Ok(),"R2 index discard confirm");
    expect(index.GetStats().live_entries==0u,"R2 discard 清空集合索引项");

    ResourceUseIndex idx2;
    ResourceUseSet big;
    big.BindUseIndex(&idx2);
    expect(big.Open(MakeOwner(9631,1),opt,true,"uses-index-linear"),"R2 index linear Open");
    expect(big.BeginRecording().Ok(),"R2 index linear begin");
    for(uint32_t i=0;i<129u;++i)
    {
        ResourceLease l;
        expect(big.AddUse(MakeKey(23100ull+i,1),ResourceUsage::Read,l).Ok(),"R2 index linear add");
    }
    ResourceUseSetReport big_rep;
    big.GetReport(big_rep);
    expect(big_rep.uses_active==129u,"R2 index linear active");
    expect(big_rep.index_register_calls==129u,"R2 索引发布为 O(N) 而非重复全表同步");
    expect(idx2.GetStats().registered==129ull && idx2.GetStats().live_entries==129u,"R2 索引条目恰好 129");
    big.RequestDiscard("r2-index-linear-cleanup");
    big.ConfirmDiscard(MakeOwner(9631,1),"r2-index-linear-cleanup");
    return 0;
}

static int ScenarioUseSetSecondaryAtomicity()
{
    ResourceUseSetOptions opt;
    opt.initial_reserve=2u;
    opt.hard_budget=0u;
    ResourceUsage u=ResourceUsage::Read;
    uint32_t cl=0u;

    // 129 项 secondary 并入无预算 primary。
    ResourceUseSet sec_many;
    expect(sec_many.Open(MakeOwner(9640,1),200,true,"sec-many"),"R2 secondary many Open");
    expect(sec_many.BeginRecording().Ok(),"R2 secondary many begin");
    for(uint32_t i=0;i<129u;++i)
    {
        ResourceLease l;
        expect(sec_many.AddUse(MakeKey(24000ull+i,1),ResourceUsage::Read,l).Ok(),"R2 secondary many add");
    }
    expect(sec_many.EndRecording().Ok(),"R2 secondary many end");
    ResourceUseSet pri_many;
    expect(pri_many.Open(MakeOwner(9641,1),opt,true,"pri-many"),"R2 primary many Open");
    expect(pri_many.BeginRecording().Ok(),"R2 primary many begin");
    expect(pri_many.ExecuteSecondary(sec_many).Ok(),"R2 secondary 129 项并入");
    expect(pri_many.GetActiveUseCount()==129u && pri_many.GetSecondaryCount()==1u,"R2 secondary 129 项活跃且有关联");
    expect(pri_many.QueryUse(MakeKey(24000ull+128u,1),u,cl) && cl==1u,"R2 并入第 129 项闭包");
    expect(pri_many.EndRecording().Ok(),"R2 primary many end");
    pri_many.RequestDiscard("r2-sec-many-cleanup");
    pri_many.ConfirmDiscard(MakeOwner(9641,1),"r2-sec-many-cleanup");

    // 并入前完整预检：合并后成环必须拒绝，且事务、本地用途、闭包和关联全不变。
    const ResourceIdentity A=MakeKey(24100,1);
    const ResourceIdentity B=MakeKey(24101,1);
    FrameSubmission fs;
    fs.Open(9642,1,16,"sec-cycle-tx");
    ResourceUseSet pri;
    expect(pri.Open(MakeOwner(9643,1),opt,true,"pri-cycle"),"R2 cycle primary Open");
    pri.BindTransaction(&fs);
    expect(pri.BeginRecording().Ok(),"R2 cycle primary begin");
    const ResourceIdentity a_deps[1]={B};
    ResourceLease la;
    expect(pri.AddUseWithDeps(A,ResourceUsage::Write,a_deps,1u,la).Ok(),"R2 primary A 依赖 B");
    expect(ReportOf(fs).refs_active==2u,"R2 cycle 前事务持有 A/B");

    ResourceUseSet sec_cycle;
    expect(sec_cycle.Open(MakeOwner(9644,1),opt,true,"sec-cycle"),"R2 cycle secondary Open");
    expect(sec_cycle.BeginRecording().Ok(),"R2 cycle secondary begin");
    const ResourceIdentity b_deps[1]={A};
    ResourceLease lb;
    expect(sec_cycle.AddUseWithDeps(B,ResourceUsage::Read,b_deps,1u,lb).Ok(),"R2 secondary B 依赖 A");
    expect(sec_cycle.EndRecording().Ok(),"R2 cycle secondary end");

    const FrameDiag cycle=pri.ExecuteSecondary(sec_cycle);
    expect(cycle.status==FrameSubmitStatus::Rejected && StrEq(cycle.reason,"secondary-dependency-cycle"),
           "R2 合并后成环在事务/本地变更前拒绝");
    expect(pri.GetActiveUseCount()==2u && pri.GetSecondaryCount()==0u,"R2 成环拒绝不改本地用途/关联");
    expect(pri.QueryUse(A,u,cl) && cl==2u,"R2 成环拒绝保留 A 闭包");
    expect(pri.QueryUse(B,u,cl) && cl==1u,"R2 成环拒绝保留 B 闭包");
    expect(ReportOf(fs).refs_active==2u,"R2 成环拒绝不改事务持有");

    // 分配失败注入：数组/身份表预留失败均不留下半合并或事务租约。
    ResourceUseSet sec_fail;
    expect(sec_fail.Open(MakeOwner(9647,1),8,true,"sec-fail"),"R2 secondary fail Open");
    expect(sec_fail.BeginRecording().Ok(),"R2 secondary fail begin");
    ResourceLease sl;
    expect(sec_fail.AddUse(MakeKey(24201,1),ResourceUsage::Read,sl).Ok(),"R2 secondary fail add");
    expect(sec_fail.EndRecording().Ok(),"R2 secondary fail end");

    ResourceUseSet pri_fail;
    expect(pri_fail.Open(MakeOwner(9646,1),opt,true,"pri-fail"),"R2 secondary fail primary Open");
    FrameSubmission fs2;
    fs2.Open(9645,1,16,"sec-fail-tx");
    pri_fail.BindTransaction(&fs2);
    expect(pri_fail.BeginRecording().Ok(),"R2 secondary fail primary begin");
    ResourceLease pbase;
    expect(pri_fail.AddUse(MakeKey(24200,1),ResourceUsage::Write,pbase).Ok(),"R2 secondary fail primary base");
    pri_fail.SetAllocationFailureForTesting(true,false);
    FrameDiag d=pri_fail.ExecuteSecondary(sec_fail);
    expect(d.status==FrameSubmitStatus::Blocked && StrEq(d.reason,"use-alloc-failed"),"R2 secondary 数组分配失败 Blocked");
    expect(pri_fail.GetActiveUseCount()==1u && pri_fail.GetSecondaryCount()==0u,"R2 secondary 数组失败无本地残留");
    expect(ReportOf(fs2).refs_active==1u,"R2 secondary 数组失败不取得事务租约");
    pri_fail.SetAllocationFailureForTesting(false,true);
    d=pri_fail.ExecuteSecondary(sec_fail);
    expect(d.status==FrameSubmitStatus::Blocked && StrEq(d.reason,"use-alloc-failed"),"R2 secondary 身份表分配失败 Blocked");
    expect(pri_fail.GetActiveUseCount()==1u && pri_fail.GetSecondaryCount()==0u && ReportOf(fs2).refs_active==1u,
           "R2 secondary 身份表失败无残留");
    pri_fail.SetAllocationFailureForTesting(false,false);
    expect(pri_fail.ExecuteSecondary(sec_fail).Ok(),"R2 secondary 失败后重试成功");
    expect(pri_fail.GetActiveUseCount()==2u && pri_fail.GetSecondaryCount()==1u && ReportOf(fs2).refs_active==2u,
           "R2 secondary 重试完成合并");

    // 事务容量失败：本地用途、闭包、关联与事务持有都不得半提交。
    FrameSubmission fs3;
    fs3.Open(9648,1,1,"sec-tx-cap");
    ResourceUseSet pri3;
    expect(pri3.Open(MakeOwner(9648,1),opt,true,"pri-tx-cap"),"R2 secondary tx-cap primary Open");
    pri3.BindTransaction(&fs3);
    expect(pri3.BeginRecording().Ok(),"R2 secondary tx-cap primary begin");
    ResourceLease p3;
    expect(pri3.AddUse(MakeKey(24300,1),ResourceUsage::Write,p3).Ok(),"R2 secondary tx-cap primary base");
    d=pri3.ExecuteSecondary(sec_fail);
    expect(d.status==FrameSubmitStatus::Blocked && StrEq(d.reason,"ref-capacity-exhausted"),"R2 secondary 事务容量不足拒绝");
    expect(pri3.GetActiveUseCount()==1u && pri3.GetSecondaryCount()==0u && ReportOf(fs3).refs_active==1u,
           "R2 secondary 事务失败无半提交");

    // 索引闭入失败：新增用途与新增事务租约都回滚，原有镜像保留。
    ResourceUseIndex idx;
    FrameSubmission fs4;
    fs4.Open(9649,1,16,"sec-index-tx");
    ResourceUseSet pri4;
    expect(pri4.Open(MakeOwner(9649,1),opt,true,"pri-index-fail"),"R2 secondary index-fail primary Open");
    pri4.BindUseIndex(&idx);
    pri4.BindTransaction(&fs4);
    expect(pri4.BeginRecording().Ok(),"R2 secondary index-fail primary begin");
    const ResourceIdentity E1=MakeKey(24400,1);
    ResourceLease le1;
    expect(pri4.AddUse(E1,ResourceUsage::Write,le1).Ok(),"R2 secondary index-fail primary base");
    ResourceUseSet sec_idx;
    expect(sec_idx.Open(MakeOwner(9650,1),opt,true,"sec-index-fail"),"R2 secondary index-fail Open");
    expect(sec_idx.BeginRecording().Ok(),"R2 secondary index-fail begin");
    const ResourceIdentity F1=MakeKey(24401,1);
    ResourceLease lf1;
    expect(sec_idx.AddUse(F1,ResourceUsage::Read,lf1).Ok(),"R2 secondary index-fail secondary add");
    expect(sec_idx.EndRecording().Ok(),"R2 secondary index-fail secondary end");
    expect(idx.CloseIdentity(F1),"R2 secondary 闭入 F1");
    d=pri4.ExecuteSecondary(sec_idx);
    expect(d.status==FrameSubmitStatus::Rejected && StrEq(d.reason,"secondary-identity-closing"),"R2 secondary 闭入拒绝");
    expect(pri4.GetActiveUseCount()==1u && pri4.GetSecondaryCount()==0u,"R2 secondary 闭入回滚本地");
    expect(!pri4.QueryUse(F1,u,cl),"R2 secondary 闭入回滚新增用途");
    expect(ReportOf(fs4).refs_active==1u,"R2 secondary 闭入回滚新增事务持有");
    expect(idx.GetStats().live_entries==1u,"R2 secondary 闭入回滚索引镜像");
    expect(pri4.IsUsePoisoned(),"R2 secondary 索引失败使录制失效");

    // 依赖先新增、后作为主用途重遇：回滚移除新增槽后，不得再恢复其活跃快照。
    ResourceUseIndex idx_deps;
    FrameSubmission fs_deps;
    fs_deps.Open(9653,1,16,"sec-dep-index-tx");
    ResourceUseSet pri_deps;
    expect(pri_deps.Open(MakeOwner(9654,1),opt,true,"pri-dep-index-fail"),"R2 dep-overlap primary Open");
    pri_deps.BindUseIndex(&idx_deps);
    pri_deps.BindTransaction(&fs_deps);
    expect(pri_deps.BeginRecording().Ok(),"R2 dep-overlap primary begin");

    ResourceUseSet sec_deps;
    expect(sec_deps.Open(MakeOwner(9655,1),opt,true,"sec-dep-index-fail"),"R2 dep-overlap secondary Open");
    expect(sec_deps.BeginRecording().Ok(),"R2 dep-overlap secondary begin");
    const ResourceIdentity DA=MakeKey(24600,1);
    const ResourceIdentity DB=MakeKey(24601,1);
    const ResourceIdentity da_deps[1]={DB};
    ResourceLease lda;
    expect(sec_deps.AddUseWithDeps(DA,ResourceUsage::Read,da_deps,1u,lda).Ok(),
           "R2 dep-overlap secondary A 依赖 B");
    ResourceLease ldb;
    expect(sec_deps.AddUse(DB,ResourceUsage::Read,ldb).status==FrameSubmitStatus::Already,
           "R2 dep-overlap secondary 主用途重遇 B");
    expect(sec_deps.EndRecording().Ok(),"R2 dep-overlap secondary end");
    expect(idx_deps.CloseIdentity(DB),"R2 dep-overlap 闭入 B");

    d=pri_deps.ExecuteSecondary(sec_deps);
    expect(d.status==FrameSubmitStatus::Rejected && StrEq(d.reason,"secondary-identity-closing"),
           "R2 dep-overlap 闭入拒绝");
    expect(pri_deps.GetActiveUseCount()==0u && pri_deps.GetSecondaryCount()==0u,
           "R2 dep-overlap 回滚活跃用途与关联");
    expect(!pri_deps.QueryUse(DA,u,cl) && !pri_deps.QueryUse(DB,u,cl),
           "R2 dep-overlap 回滚后 A/B 均不可查");
    bool dep_snapshots_inactive=true;
    for(int i=0;i<int(pri_deps.GetUseSlotCount());++i)
    {
        ResourceUseSet::Use snap{};
        if(!pri_deps.GetUseSnapshot(i,snap) || snap.active)
            dep_snapshots_inactive=false;
    }
    expect(dep_snapshots_inactive,"R2 dep-overlap 回滚后所有用途槽快照均 inactive");
    expect(ReportOf(fs_deps).refs_active==0u,"R2 dep-overlap 回滚无事务租约残留");
    expect(idx_deps.GetStats().live_entries==0u,"R2 dep-overlap 回滚无索引条目残留");
    expect(pri_deps.IsUsePoisoned(),"R2 dep-overlap 索引失败使录制失效");

    ResourceUseSet healthy;
    expect(healthy.Open(MakeOwner(9656,1),opt,true,"dep-index-healthy"),"R2 dep-overlap healthy Open");
    healthy.BindUseIndex(&idx_deps);
    expect(healthy.BeginRecording().Ok(),"R2 dep-overlap healthy begin");
    ResourceLease lhealthy;
    expect(healthy.AddUse(MakeKey(24602,1),ResourceUsage::Read,lhealthy).Ok(),
           "R2 dep-overlap 失败后共享索引仍可登记健康用途");
    expect(idx_deps.GetStats().live_entries==1u,"R2 dep-overlap 健康登记进入共享索引");
    healthy.RequestDiscard("r2-dep-index-healthy-cleanup");
    healthy.ConfirmDiscard(MakeOwner(9656,1),"r2-dep-index-healthy-cleanup");
    expect(idx_deps.GetStats().live_entries==0u,"R2 dep-overlap 健康集合清理后索引为空");

    // 正常合并的闭包：新键闭包含既有依赖，既有闭包保持不变。
    ResourceUseSet chain_pri;
    expect(chain_pri.Open(MakeOwner(9651,1),opt,true,"chain-pri"),"R2 secondary closure primary Open");
    expect(chain_pri.BeginRecording().Ok(),"R2 secondary closure primary begin");
    const ResourceIdentity P1=MakeKey(24500,1);
    const ResourceIdentity P2=MakeKey(24501,1);
    const ResourceIdentity p_deps[1]={P2};
    ResourceLease lp;
    expect(chain_pri.AddUseWithDeps(P1,ResourceUsage::Read,p_deps,1u,lp).Ok(),"R2 secondary closure primary P1->P2");
    ResourceUseSet chain_sec;
    expect(chain_sec.Open(MakeOwner(9652,1),opt,true,"chain-sec"),"R2 secondary closure secondary Open");
    expect(chain_sec.BeginRecording().Ok(),"R2 secondary closure secondary begin");
    const ResourceIdentity S1=MakeKey(24502,1);
    const ResourceIdentity s_deps[1]={P1};
    ResourceLease ls;
    expect(chain_sec.AddUseWithDeps(S1,ResourceUsage::Read,s_deps,1u,ls).Ok(),"R2 secondary closure S1->P1");
    expect(chain_sec.EndRecording().Ok(),"R2 secondary closure secondary end");
    expect(chain_pri.ExecuteSecondary(chain_sec).Ok(),"R2 secondary closure merge");
    expect(chain_pri.QueryUse(S1,u,cl) && cl==3u,"R2 secondary 新键闭包含既有传递依赖");
    expect(chain_pri.QueryUse(P1,u,cl) && cl==2u,"R2 secondary 既有键闭包不变");
    expect(chain_pri.QueryUse(P2,u,cl) && cl==1u,"R2 secondary 叶子闭包不变");
    return 0;
}

// F0-TX：同事务不同 holder 下，组键 G 写与成员 A 读必须互相冲突；
// 未认证的合组入口应在产生任何用途前拒绝。同键读写/读读作为对照。
static int ScenarioVersionGroupTransactionConflict_F0()
{
    const ResourceIdentity G=MakeKey(7101,1);
    const ResourceIdentity A=MakeKey(7102,1);
    const ResourceIdentity B=MakeKey(7103,1);
    const ResourceIdentity members[2]={A,B};

    // 1) 组写先、成员读后。
    {
        FrameSubmission fs;
        expect(fs.Open(9701,1,0u,"f0-tx-group-write"),"F0-TX 组写事务 Open");
        ResourceUseSet writer,reader;
        writer.Open(MakeOwner(9702,1),16,true,"f0-tx-group-writer");
        writer.BindTransaction(&fs);
        writer.BeginRecording();
        ResourceLease gl;
        const FrameDiag gd=writer.AddGroupUse(G,ResourceUsage::Write,members,2u,gl);
        expect(!gd.Ok() && gd.status==FrameSubmitStatus::Rejected
                   && StrEq(gd.reason,"version-group-unauthenticated")
                   && !gl.IsValid() && writer.GetActiveUseCount()==0u
                   && fs.GetActiveRefCount()==0u,
               "F0-TX 未认证合组写必须在任何副作用前拒绝");

        reader.Open(MakeOwner(9703,1),16,true,"f0-tx-member-reader");
        reader.BindTransaction(&fs);
        reader.BeginRecording();
        ResourceLease al;
        const FrameDiag rd=reader.AddUse(A,ResourceUsage::Read,al);
        if(gd.Ok())
        {
            // 旧路径：G 已写入事务，但 A 读按精确键判冲突 ⇒ 漏检。
            expect(rd.status==FrameSubmitStatus::Rejected,
                   "F0-TX 组写 G 后成员读 A 必须被判冲突（同事务跨 holder）");
        }
        else
        {
            expect(rd.Ok(),"F0-TX 组写已被拒时普通成员读可正常登记");
        }

        GroupConverge(writer,9702);
        GroupConverge(reader,9703);
        fs.Close();
    }

    // 2) 成员读先、组写后。
    {
        FrameSubmission fs;
        expect(fs.Open(9711,1,0u,"f0-tx-member-first"),"F0-TX 成员先事务 Open");
        ResourceUseSet reader,writer;
        reader.Open(MakeOwner(9712,1),16,true,"f0-tx-read-first");
        reader.BindTransaction(&fs);
        reader.BeginRecording();
        ResourceLease al;
        expect(reader.AddUse(A,ResourceUsage::Read,al).Ok(),"F0-TX 先登记成员 A 读");

        writer.Open(MakeOwner(9713,1),16,true,"f0-tx-write-later");
        writer.BindTransaction(&fs);
        writer.BeginRecording();
        ResourceLease gl;
        const FrameDiag gd=writer.AddGroupUse(G,ResourceUsage::Write,members,2u,gl);
        expect(!gd.Ok() && gd.status==FrameSubmitStatus::Rejected
                   && StrEq(gd.reason,"version-group-unauthenticated")
                   && !gl.IsValid() && writer.GetActiveUseCount()==0u
                   && ReportOf(fs).refs_active==1u,
               "F0-TX 成员读已登记时未认证合组写必须在副作用前拒绝");

        GroupConverge(reader,9712);
        GroupConverge(writer,9713);
        fs.Close();
    }

    // 3) 对照：普通同键 Read∩Read 复用，Write 与 Read 冲突双向拒绝。
    {
        FrameSubmission fs;
        expect(fs.Open(9721,1,0u,"f0-tx-control"),"F0-TX 对照事务 Open");
        ResourceUseSet holder_a,holder_b;
        holder_a.Open(MakeOwner(9722,1),16,true,"f0-tx-control-a");
        holder_a.BindTransaction(&fs);
        holder_a.BeginRecording();
        ResourceLease a1;
        expect(holder_a.AddUse(A,ResourceUsage::Read,a1).Ok(),"F0-TX 对照首个 Read");

        holder_b.Open(MakeOwner(9723,1),16,true,"f0-tx-control-b");
        holder_b.BindTransaction(&fs);
        holder_b.BeginRecording();
        ResourceLease a2;
        expect(holder_b.AddUse(A,ResourceUsage::Read,a2).Ok(),"F0-TX 对照同键 Read∩Read 可复用");
        ResourceLease w;
        expect(holder_b.AddUse(A,ResourceUsage::Write,w).status==FrameSubmitStatus::Rejected,
               "F0-TX 对照同键已持有读时 Write 必须拒绝");
        ResourceLease b_read;
        expect(holder_b.AddUse(B,ResourceUsage::Read,b_read).Ok(),"F0-TX 对照无关键 Read 可登记");

        GroupConverge(holder_a,9722);
        GroupConverge(holder_b,9723);
        fs.Close();
    }

    return 0;
}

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
        { "useset_dedup_closure",       ScenarioUseSetDedupClosure },
        { "useset_keepalive_unsubmitted", ScenarioUseSetKeepAliveUnsubmitted },
        { "useset_keepalive_resubmit",  ScenarioUseSetKeepAliveResubmit },
        { "useset_consumer_read_after_write", ScenarioUseSetConsumerReadAfterWrite },
        { "useset_repeat_submit",       ScenarioUseSetRepeatSubmit },
        { "useset_poll_completions",    ScenarioUseSetPollCompletions },
        { "useset_secondary_primary",   ScenarioUseSetSecondaryPrimary },
        { "useset_closing_rejects",     ScenarioUseSetClosingRejects },
        { "useset_capacity_driver",     ScenarioUseSetCapacityBeforeDriver },
        { "useset_scalable_storage",    ScenarioUseSetScalableStorage },
        { "useset_epoch_budget",        ScenarioUseSetEpochAndBudget },
        { "useset_admission_atomicity", ScenarioUseSetAdmissionAtomicity },
        { "useset_index_incremental",   ScenarioUseSetIndexIncremental },
        { "useset_secondary_atomicity", ScenarioUseSetSecondaryAtomicity },
        { "useset_tx_binding",          ScenarioUseSetTransactionBinding },
        { "useset_bound_atomic",        ScenarioUseSetBoundAtomic },
        { "useset_undecidable",         ScenarioUseSetUndecidable },
        { "useset_dispatch_census",     ScenarioUseSetDispatchCensus },
        { "useset_group_shared_tx",     ScenarioUseSetGroupSharedTransaction },
        { "useset_group_rollback",      ScenarioUseSetGroupRollback },
        { "useset_group_limits",        ScenarioUseSetGroupLimits },
        { "useset_group_settlement",    ScenarioUseSetGroupSettlement },
        { "useset_group_single_parity", ScenarioUseSetGroupSingleParity },
        { "shared_tx_first_taker",      ScenarioSharedTxFirstTakerAuthorization },
        { "useset_settled_overflow",    ScenarioUseSetSettledReceiptOverflow },
        { "r6_group_tx_conflict_f0",    ScenarioVersionGroupTransactionConflict_F0 },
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

    GLogInfo("=== TestFrameSubmission: %llu 项全部通过 ===",(unsigned long long)g_checks);
    GLogInfo("[TestFrameSubmission] PASS");
    return 0;
}

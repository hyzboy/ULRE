// 方案 A / R1 步骤 A：SubmissionTracker 纯 CPU 台架。
//
// 覆盖 §4.1 要求的全部可判定性语义，不依赖真实 VkDevice/VkQueue/Fence：
//   身份与槽位、租约计数、回收阻塞、注销后仍可判定、序号回绕冻结、
//   DeviceLost、BeginShutdown、物理队列同步域归并、多线程预留唯一性、
//   fence 槽位复用 API 与同域互斥（步骤 C）、未追踪 raw 路径记账与同域串行化（步骤 D）。
// 后端由 FakeProbe 注入；真实 Fence 后端在步骤 B 接入 Queue。

#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/VKSubmissionFaults.h>
#include<hgl/render/vulkan/VKDeviceClose.h>
#include<hgl/render/contracts/AssetAdmissionGate.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/String.h>
#include<hgl/thread/Thread.h>
#include<hgl/sync/Atomic.h>
#include<hgl/time/Time.h>

#include <utility>
using namespace hgl::render;



using namespace hgl::scene;
using namespace hgl::render::vulkan;
using hgl::AnsiString;      // VKDeviceClose.h 内的字段类型（声明在 namespace hgl 而非 hgl::render）

namespace{

constexpr uint64_t kDevGen = 7788ull;

static VkQueue MakeQueue(const size_t id) { return (VkQueue)(size_t)id; }

// GpuSubmissionToken 未提供 operator==（ABI 只保证值语义），逐字段比较。
static bool SameToken(const GpuSubmissionToken &a,const GpuSubmissionToken &b)
{
    return a.queue_instance  ==b.queue_instance
        && a.device_generation==b.device_generation
        && a.submit_serial   ==b.submit_serial
        && a.fence_index     ==b.fence_index
        && a.submitted       ==b.submitted;
}

static bool Check(const bool cond,const char *msg)
{
    if(!cond)
        GLogError("[TestSubmissionTracker] FAIL: %s",msg);

    return cond;
}

/* ── 假探针 ─────────────────────────────────────────────────────────────── */

class FakeProbe:public ISubmissionProbe
{
public:
    enum class Mode:uint8_t { AllPending, AllComplete, CompleteBelow };

    Mode     mode             = Mode::AllPending;
    uint64_t complete_below   = 0;
    bool     last_wait_was_zero = false;

    hgl::atom_int probe_calls{0};
    hgl::atom_int wait_calls{0};

    SubmissionQueryResult Probe(const SubmissionRecord &record) override
    {
        ++probe_calls;
        return Verdict(record);
    }

    SubmissionQueryResult Wait(const SubmissionRecord &record,const uint64_t timeout_ns) override
    {
        ++wait_calls;
        last_wait_was_zero=(timeout_ns==0u);
        return Verdict(record);
    }

private:
    SubmissionQueryResult Verdict(const SubmissionRecord &record) const
    {
        switch(mode)
        {
            case Mode::AllComplete:
                return SubmissionQueryResult::Complete;
            case Mode::CompleteBelow:
                return record.token.submit_serial<complete_below
                        ? SubmissionQueryResult::Complete
                        : SubmissionQueryResult::Pending;
            default:
                return SubmissionQueryResult::Pending;
        }
    }
};

static bool SubmitOnce(SubmissionTracker &tracker,const uint64_t ring_id,GpuSubmissionToken *out)
{
    uint64_t serial=0;
    uint32_t slot=0;

    out->Reset();

    if(!tracker.ReserveSubmission(ring_id,&serial,&slot))
        return false;

    return tracker.CommitSubmission(ring_id,serial,slot,out);
}

/* ── 场景 1：注册合法性 ─────────────────────────────────────────────────── */

static int ScenarioRegister()
{
    SubmissionTracker tracker(kDevGen);

    if(!Check(!tracker.RegisterRing(0,MakeQueue(1),2),"ring_id 0 必须被拒绝"))
        return 1;
    if(!Check(!tracker.RegisterRing(1,(VkQueue)0,2),"VK_NULL_HANDLE 队列必须被拒绝"))
        return 2;
    if(!Check(!tracker.RegisterRing(1,MakeQueue(1),0),"fence_count 0 必须被拒绝"))
        return 3;
    if(!Check(tracker.RegisterRing(1,MakeQueue(1),2),"首次注册必须成功"))
        return 4;
    if(!Check(!tracker.RegisterRing(1,MakeQueue(2),2),"重复 ring_id 必须被拒绝"))
        return 5;
    if(!Check(tracker.HasRing(1) && tracker.IsRingRegistered(1),"注册后 HasRing/IsRingRegistered 均为真"))
        return 6;
    if(!Check(tracker.GetRingCount()==1u,"GetRingCount 应为 1"))
        return 7;
    if(!Check(tracker.GetDeviceGeneration()==kDevGen,"设备代际应回显"))
        return 8;
    if(!Check(tracker.GetFenceCount(1)==2u,"GetFenceCount 应为 2"))
        return 9;
    if(!Check(!tracker.HasRing(99),"未注册 ring 不可见"))
        return 10;

    return 0;
}

/* ── 场景 2：token 身份与槽位轮转 ───────────────────────────────────────── */

static int ScenarioIdentityAndSlots()
{
    SubmissionTracker tracker(kDevGen);

    tracker.RegisterRing(11,MakeQueue(1),3);

    uint32_t expect_slot[6]={0,1,2,0,1,2};
    GpuSubmissionToken tok[6];

    for(int i=0;i<6;++i)
    {
        if(!Check(SubmitOnce(tracker,11,&tok[i]),"提交必须成功"))
            return 11;

        if(!Check(tok[i].IsValid(),"token 必须有效"))
            return 12;
        if(!Check(tok[i].queue_instance==11,"queue_instance 应为 ring_id"))
            return 13;
        if(!Check(tok[i].device_generation==kDevGen,"device_generation 应为 tracker 代际"))
            return 14;
        if(!Check(tok[i].submit_serial==(uint64_t)(i+1),"submit_serial 应从 1 递增"))
            return 15;
        if(!Check(tok[i].fence_index==expect_slot[i],"fence_index 应按 fence_count 轮转"))
            return 16;
        if(!Check(tracker.GetSubmitCount(11)==(uint64_t)(i+1),"submit_count 只在 Commit 后推进"))
            return 17;
    }

    if(!Check(tracker.GetLastSubmittedFenceIndex(11)==2,"last_submitted_fence 应为 2"))
        return 18;
    if(!Check(tracker.GetCurrentFenceIndex(11)==0,"current_fence 应回卷到 0"))
        return 19;

    // 跨设备代际的 token 必须判为 Invalid
    GpuSubmissionToken other_gen=tok[5];
    other_gen.device_generation=kDevGen+1;

    if(!Check(tracker.QueryToken(other_gen)==SubmissionQueryResult::Invalid,"异代际 token 必须 Invalid"))
        return 20;

    GpuSubmissionToken other_ring=tok[5];
    other_ring.queue_instance=12;

    if(!Check(tracker.QueryToken(other_ring)==SubmissionQueryResult::Invalid,"异队列 token 必须 Invalid"))
        return 21;

    GpuSubmissionToken bad_slot=tok[5];
    bad_slot.fence_index=1;

    if(!Check(tracker.QueryToken(bad_slot)==SubmissionQueryResult::Invalid,"槽位不自洽必须 Invalid"))
        return 22;

    GpuSubmissionToken zero;
    zero.Reset();

    if(!Check(tracker.QueryToken(zero)==SubmissionQueryResult::Invalid,"空 token 必须 Invalid"))
        return 23;

    GpuSubmissionToken future=tok[5];
    future.submit_serial=9999;

    if(!Check(tracker.QueryToken(future)==SubmissionQueryResult::Invalid,"超前序号必须 Invalid"))
        return 24;

    return 0;
}

/* ── 场景 3：Abandon 不推进提交计数、不可查询 ───────────────────────────── */

static int ScenarioAbandon()
{
    SubmissionTracker tracker(kDevGen);
    FakeProbe probe;
    probe.mode=FakeProbe::Mode::AllComplete;
    tracker.SetProbe(&probe);

    tracker.RegisterRing(21,MakeQueue(1),2);

    uint64_t serial=0;
    uint32_t slot=0;

    if(!Check(tracker.ReserveSubmission(21,&serial,&slot),"预留必须成功"))
        return 31;
    if(!Check(serial==1u,"首个序号应为 1"))
        return 32;

    GpuSubmissionToken half;
    half.Reset();
    half.queue_instance=21;
    half.device_generation=kDevGen;
    half.submit_serial=serial;
    half.fence_index=slot;
    half.submitted=0u;

    if(!Check(!half.IsValid(),"submitted=0 的 token 必须无效"))
        return 33;

    tracker.AbandonSubmission(21,serial,slot);

    if(!Check(tracker.GetSubmitCount(21)==0,"Abandon 不得推进 submit_count"))
        return 34;
    if(!Check(tracker.QueryToken(half)==SubmissionQueryResult::Invalid,"Abandon token 必须 Invalid"))
        return 35;

    SubmissionEvidence ev;
    if(!Check(!tracker.AcquireEvidence(half,&ev),"Abandon token 不得取得租约"))
        return 36;

    // 预留已释放，可再次预留（同一序号复用）
    GpuSubmissionToken tok;
    if(!Check(SubmitOnce(tracker,21,&tok),"Abandon 之后必须能重新提交"))
        return 37;
    if(!Check(tok.submit_serial==1u,"Abandon 的序号应被复用"))
        return 38;
    if(!Check(tracker.GetSubmitCount(21)==1,"提交计数应为 1"))
        return 39;
    if(!Check(tracker.QueryToken(tok)==SubmissionQueryResult::Complete,"已提交记录应可判定"))
        return 40;

    // 双重预留必须被拒绝（调用方漏了 Commit/Abandon）
    uint64_t s2=0;
    uint32_t sl2=0;
    if(!Check(tracker.ReserveSubmission(21,&s2,&sl2),"新预留必须成功"))
        return 41;
    uint64_t s3=0;
    uint32_t sl3=0;
    if(!Check(!tracker.ReserveSubmission(21,&s3,&sl3),"未绑定的预留只允许一个"))
        return 42;
    if(!Check(s3==0u,"被拒绝的预留不得写出序号"))
        return 43;
    tracker.AbandonSubmission(21,s2,sl2);

    return 0;
}

/* ── 场景 4：环复用证明（无需探针）+ 注销后仍可判定 ─────────────────────── */

static int ScenarioReuseProofAndUnregister()
{
    SubmissionTracker tracker(kDevGen);

    tracker.RegisterRing(31,MakeQueue(1),2);

    GpuSubmissionToken t1,t2,t3;

    if(!Check(SubmitOnce(tracker,31,&t1),"提交 1 必须成功"))
        return 51;
    // 无探针、且槽位尚未被复用 ⇒ 只能 Pending（不得谎报完成）
    if(!Check(tracker.GetProbe()==nullptr,"本场景不应有探针"))
        return 52;
    if(!Check(tracker.QueryToken(t1)==SubmissionQueryResult::Pending,"无证明时必须 Pending"))
        return 53;

    if(!Check(SubmitOnce(tracker,31,&t2),"提交 2 必须成功"))
        return 54;
    if(!Check(tracker.QueryToken(t1)==SubmissionQueryResult::Pending,"间隔不足 fence_count 时仍 Pending"))
        return 55;

    if(!Check(SubmitOnce(tracker,31,&t3),"提交 3 必须成功"))
        return 56;
    if(!Check(tracker.QueryToken(t1)==SubmissionQueryResult::Complete,"槽位复用后必须可证明完成"))
        return 57;

    // wrapper 注销：记录必须继续存活且可判定
    if(!Check(tracker.UnregisterRing(31),"注销必须成功"))
        return 58;
    if(!Check(!tracker.IsRingRegistered(31),"注销后 IsRingRegistered 为假"))
        return 59;
    if(!Check(tracker.HasRing(31),"注销后环仍应存在"))
        return 60;
    if(!Check(tracker.QueryToken(t3)==SubmissionQueryResult::Pending,"注销后仍可判定（无证明时 Pending）"))
        return 61;
    if(!Check(tracker.QueryToken(t1)==SubmissionQueryResult::Complete,"注销后旧证明仍成立"))
        return 62;
    if(!Check(tracker.GetSubmitCount(31)==3,"注销后计数保持"))
        return 63;

    uint64_t s=0;
    uint32_t sl=0;
    if(!Check(!tracker.ReserveSubmission(31,&s,&sl),"注销后的 wrapper 不得再提交"))
        return 64;

    // 探针接管后（真实 fence 由 tracker 持有），注销的环依然能给出完成判定
    FakeProbe probe;
    probe.mode=FakeProbe::Mode::AllComplete;
    tracker.SetProbe(&probe);

    if(!Check(tracker.QueryToken(t3)==SubmissionQueryResult::Complete,"探针必须能判定已注销环"))
        return 65;

    SubmissionEvidence ev;
    if(!Check(tracker.AcquireEvidence(t3,&ev),"已注销环仍可取租约"))
        return 66;
    if(!Check(ev.IsValid() && SameToken(ev.GetToken(),t3),"证据 token 应一致"))
        return 67;
    if(!Check(ev.Query()==SubmissionQueryResult::Complete,"证据查询应一致"))
        return 68;

    ev.Release();
    if(!Check(!ev.IsValid(),"Release 后租约失效"))
        return 69;
    if(!Check(tracker.GetOutstandingLeaseCount()==0u,"租约应全部释放"))
        return 70;

    return 0;
}

/* ── 场景 5：租约计数与复制 ─────────────────────────────────────────────── */

static int ScenarioLeases()
{
    SubmissionTracker tracker(kDevGen);
    FakeProbe probe;
    tracker.SetProbe(&probe);

    tracker.RegisterRing(41,MakeQueue(1),4);

    GpuSubmissionToken tok;
    if(!Check(SubmitOnce(tracker,41,&tok),"提交必须成功"))
        return 81;

    SubmissionEvidence a,b;

    if(!Check(tracker.AcquireEvidence(tok,&a),"第一次租约必须成功"))
        return 82;
    if(!Check(tracker.AcquireEvidence(tok,&b),"第二次租约必须成功"))
        return 83;
    if(!Check(tracker.GetOutstandingLeaseCount()==2u,"两个独立证据 = 2 租约"))
        return 84;

    SubmissionEvidence c(a);      // 复制 = 追加租约
    if(!Check(tracker.GetOutstandingLeaseCount()==3u,"复制证据必须追加租约"))
        return 85;
    if(!Check(c.IsValid() && SameToken(c.GetToken(),tok),"复制体应等价"))
        return 86;

    SubmissionEvidence d;
    d=std::move(c);              // 移动不改变租约总数
    if(!Check(tracker.GetOutstandingLeaseCount()==3u,"移动不得改变租约数"))
        return 87;
    if(!Check(!c.IsValid(),"移动后源对象应为空句柄"))
        return 88;

    a.Release();
    if(!Check(tracker.GetOutstandingLeaseCount()==2u,"Release 应减 1"))
        return 89;
    a.Release();
    if(!Check(tracker.GetOutstandingLeaseCount()==2u,"重复 Release 必须幂等"))
        return 90;
    if(!Check(!a.IsValid(),"Release 后为空调用安全"))
        return 91;

    d.Release();
    b.Release();
    if(!Check(tracker.GetOutstandingLeaseCount()==0u,"全部释放后应为 0"))
        return 92;

    SubmissionEvidence empty;
    if(!Check(empty.Query()==SubmissionQueryResult::Error,"空证据查询必须 Error"))
        return 93;
    if(!Check(empty.Wait(0u)==SubmissionQueryResult::Error,"空证据等待必须 Error"))
        return 94;
    if(!Check(!empty.IsValid(),"默认构造应为空句柄"))
        return 95;

    return 0;
}

/* ── 场景 6：记录上限 —— 在租约未释放时拒绝新提交（fail-closed） ────────── */

static int ScenarioRecordCap()
{
    SubmissionTracker tracker(kDevGen,2u);   // 每环最多 2 条
    FakeProbe probe;                          // AllPending：无法用探针证明完成
    tracker.SetProbe(&probe);

    tracker.RegisterRing(51,MakeQueue(1),1);

    GpuSubmissionToken t1,t2;
    SubmissionEvidence hold;

    if(!Check(SubmitOnce(tracker,51,&t1),"提交 1 必须成功"))
        return 101;
    if(!Check(tracker.AcquireEvidence(t1,&hold),"必须能持有提交 1 的证据"))
        return 102;
    if(!Check(SubmitOnce(tracker,51,&t2),"提交 2 必须成功"))
        return 103;

    // 队首仍被持有 ⇒ 无法腾出空间 ⇒ 拒绝提交（绝不覆盖未判定记录）
    uint64_t s=0;
    uint32_t sl=0;
    if(!Check(!tracker.ReserveSubmission(51,&s,&sl),"记录满且队首在租时必须拒绝"))
        return 104;
    if(!Check(tracker.GetRejectedReservations()>0u,"拒绝计数应增长"))
        return 105;
    if(!Check(tracker.GetRecordCount()==2u,"记录数应停在上限"))
        return 106;

    // 提交 1 被后续提交证明完成 ⇒ 释放租约后可回收
    if(!Check(tracker.QueryToken(t1)==SubmissionQueryResult::Complete,"提交 1 应已被槽位复用证明完成"))
        return 107;

    hold.Release();

    GpuSubmissionToken t3;
    if(!Check(SubmitOnce(tracker,51,&t3),"释放租约后必须能继续提交"))
        return 108;
    if(!Check(t3.submit_serial==3u,"序号应连续"))
        return 109;
    if(!Check(tracker.GetRecordCount()<=2u,"记录数应受上限约束"))
        return 110;

    // 被回收的记录不得再被猜测：必须 Invalid
    SubmissionEvidence gone;
    if(!Check(!tracker.AcquireEvidence(t1,&gone),"已回收记录不得取得租约"))
        return 111;
    if(!Check(tracker.QueryToken(t1)==SubmissionQueryResult::Invalid,"已回收记录必须 Invalid"))
        return 112;

    return 0;
}

/* ── 场景 7：探针驱动 + 有限等待语义 ───────────────────────────────────── */

static int ScenarioProbeAndWait()
{
    SubmissionTracker tracker(kDevGen);
    FakeProbe probe;
    probe.mode=FakeProbe::Mode::CompleteBelow;
    probe.complete_below=2u;
    tracker.SetProbe(&probe);

    tracker.RegisterRing(61,MakeQueue(1),8);   // 大环：排除槽位复用证明的干扰

    GpuSubmissionToken t1,t2;
    if(!Check(SubmitOnce(tracker,61,&t1) && SubmitOnce(tracker,61,&t2),"提交必须成功"))
        return 121;

    if(!Check(tracker.QueryToken(t1)==SubmissionQueryResult::Complete,"探针判定的完成应生效"))
        return 122;
    if(!Check(tracker.QueryToken(t2)==SubmissionQueryResult::Pending,"探针判定未完成时应为 Pending"))
        return 123;
    if(!Check(probe.probe_calls.load()>0,"无证明时应调用探针"))
        return 124;

    // 探针确认完成后状态被固化，之后即使探针改口也不再回退
    probe.mode=FakeProbe::Mode::AllPending;
    if(!Check(tracker.QueryToken(t1)==SubmissionQueryResult::Complete,"已固化的完成不得回退"))
        return 125;

    const int before=probe.wait_calls.load();
    SubmissionEvidence ev;
    if(!Check(tracker.AcquireEvidence(t2,&ev),"应能取得未完成任务的证据"))
        return 126;
    if(!Check(ev.Wait(0u)==SubmissionQueryResult::Pending,"超时 0 必须非阻塞返回 Pending"))
        return 127;
    if(!Check(probe.wait_calls.load()==before+1,"Wait(0) 应走探针等待"))
        return 128;
    if(!Check(probe.last_wait_was_zero,"Wait(0) 应把 timeout_ns=0 传给后端"))
        return 129;
    if(!Check(ev.Wait(hgl::HGL_NANO_SEC_PER_SEC)==SubmissionQueryResult::Pending,"后端未放行时仍为 Pending"))
        return 130;

    probe.mode=FakeProbe::Mode::AllComplete;
    if(!Check(ev.Wait(hgl::HGL_NANO_SEC_PER_SEC)==SubmissionQueryResult::Complete,"后端放行后应转为 Complete"))
        return 131;

    // 无探针 ⇒ 只能依赖证明，绝不谎报
    tracker.SetProbe(nullptr);
    GpuSubmissionToken t3;
    if(!Check(SubmitOnce(tracker,61,&t3),"无探针时仍可提交"))
        return 132;
    if(!Check(tracker.QueryToken(t3)==SubmissionQueryResult::Pending,"无探针且无证明时必须 Pending"))
        return 133;
    if(!Check(t3.fence_index==2u,"无探针不应影响槽位推进"))
        return 134;

    return 0;
}

/* ── 场景 8：序号回绕冻结 ───────────────────────────────────────────────── */

static int ScenarioWrapFreeze()
{
    SubmissionTracker tracker(kDevGen,4u,3u);  // 阈值 3：极小以便台架验证

    tracker.RegisterRing(71,MakeQueue(1),1);

    GpuSubmissionToken tok[4];

    for(int i=0;i<3;++i)
    {
        if(!Check(SubmitOnce(tracker,71,&tok[i]),"冻结前应能提交"))
            return 141;
    }

    uint64_t s=0;
    uint32_t sl=0;
    if(!Check(!tracker.ReserveSubmission(71,&s,&sl),"达到回绕阈值必须拒绝预留"))
        return 142;
    if(!Check(s==0u && sl==0u,"被拒绝的预留不得写出槽位"))
        return 143;
    if(!Check(tracker.IsFrozen(71),"环必须被冻结"))
        return 144;
    if(!Check(tracker.GetSubmitCount(71)==3,"冻结不得改变已提交计数"))
        return 145;

    // 已交给调用方的 token 仍必须可判定
    if(!Check(tracker.QueryToken(tok[0])==SubmissionQueryResult::Complete,"冻结后旧 token 仍可证明完成"))
        return 146;
    if(!Check(tracker.QueryToken(tok[2])==SubmissionQueryResult::Pending,"冻结后最后一个 token 无证明 ⇒ Pending"))
        return 147;

    // 冻结是永久状态
    if(!Check(!SubmitOnce(tracker,71,&tok[0]),"冻结后不得恢复提交"))
        return 148;

    return 0;
}

/* ── 场景 9：DeviceLost 与 BeginShutdown ────────────────────────────────── */

static int ScenarioDeviceLostAndShutdown()
{
    SubmissionTracker tracker(kDevGen);
    FakeProbe probe;
    probe.mode=FakeProbe::Mode::AllComplete;
    tracker.SetProbe(&probe);

    tracker.RegisterRing(81,MakeQueue(1),2);
    tracker.RegisterRing(82,MakeQueue(2),2);

    GpuSubmissionToken a,b;
    if(!Check(SubmitOnce(tracker,81,&a) && SubmitOnce(tracker,82,&b),"两个环都应能提交"))
        return 161;

    tracker.MarkDeviceLost(81);

    if(!Check(tracker.IsRingDeviceLost(81),"环 81 应标记设备丢失"))
        return 162;
    if(!Check(!tracker.IsRingDeviceLost(82),"环 82 不应受影响"))
        return 163;
    if(!Check(tracker.QueryToken(a)==SubmissionQueryResult::DeviceLost,"丢失环必须 DeviceLost"))
        return 164;
    if(!Check(tracker.QueryToken(b)==SubmissionQueryResult::Complete,"另一环仍可判定"))
        return 165;

    uint64_t s=0;
    uint32_t sl=0;
    if(!Check(!tracker.ReserveSubmission(81,&s,&sl),"丢失环必须拒绝新提交"))
        return 166;
    if(!Check(tracker.ReserveSubmission(82,&s,&sl),"健康环仍可提交"))
        return 167;
    if(!Check(s==2u && sl==1u,"健康环的预留应继续推进"))
        return 179;
    tracker.AbandonSubmission(82,s,sl);

    SubmissionEvidence refused;
    if(!Check(!tracker.AcquireEvidence(a,&refused),"丢失环不得再发放租约"))
        return 168;

    // 健康环上先取一份租约，用于验证关闭后的行为
    SubmissionEvidence held;
    if(!Check(tracker.AcquireEvidence(b,&held),"健康环应可发放租约"))
        return 173;

    tracker.MarkAllDeviceLost();
    if(!Check(tracker.QueryToken(b)==SubmissionQueryResult::DeviceLost,"全局标记后另一环也 DeviceLost"))
        return 169;
    if(!Check(!tracker.ReserveSubmission(82,&s,&sl),"全局丢失后所有环拒绝提交"))
        return 180;

    // 关闭：一切新操作 fail-closed，既有租约返回 Error
    tracker.BeginShutdown();

    if(!Check(tracker.IsClosed(),"关闭状态应可见"))
        return 170;
    if(!Check(!tracker.RegisterRing(83,MakeQueue(3),2),"关闭后不得注册"))
        return 171;

    s=0;
    sl=0;
    if(!Check(!tracker.ReserveSubmission(82,&s,&sl),"关闭后不得预留"))
        return 172;

    if(!Check(!tracker.AcquireEvidence(b,&refused),"关闭后不得发放新租约"))
        return 174;
    if(!Check(held.Query()==SubmissionQueryResult::Error,"关闭后既有租约必须 Error"))
        return 175;
    if(!Check(tracker.QueryToken(b)==SubmissionQueryResult::Error,"关闭后查询必须 Error"))
        return 176;
    if(!Check(tracker.WaitToken(b,0u)==SubmissionQueryResult::Error,"关闭后等待必须 Error"))
        return 177;

    held.Release();
    if(!Check(tracker.GetOutstandingLeaseCount()==0u,"关闭后仍可释放租约"))
        return 178;

    return 0;
}

/* ── 场景 10：物理队列同步域归并 ───────────────────────────────────────── */

static int ScenarioQueueDomains()
{
    const VkQueue qa=MakeQueue(0x1000);
    const VkQueue qb=MakeQueue(0x2000);

    SubmissionTracker tracker(kDevGen);

    if(!Check(tracker.GetQueueSyncMutex((VkQueue)0)==nullptr,"VK_NULL_HANDLE 无同步域"))
        return 181;
    if(!Check(tracker.GetDomainCount()==0u,"初始应无同步域"))
        return 182;

    hgl::Mutex *m1=tracker.GetQueueSyncMutex(qa);
    hgl::Mutex *m2=tracker.GetQueueSyncMutex(qa);
    hgl::Mutex *m3=tracker.GetQueueSyncMutex(qb);

    if(!Check(m1!=nullptr && m1==m2,"同一物理队列必须复用同一把域锁"))
        return 183;
    if(!Check(m3!=nullptr && m3!=m1,"不同物理队列必须分域"))
        return 184;
    if(!Check(tracker.GetDomainCount()==2u,"域数量应为 2"))
        return 185;

    // transfer_queue == graphics_queue 时两个环自动归并到同一域
    tracker.RegisterRing(91,qa,2);
    tracker.RegisterRing(92,qa,2);
    tracker.RegisterRing(93,qb,2);
    if(!Check(tracker.GetRingCount()==3u,"三个环都应注册"))
        return 186;

    {
        QueueSyncGuard g1(&tracker,qa);
        if(!Check(g1.IsHeld(),"域锁应已持有"))
            return 187;

        {
            hgl::Mutex *inner=tracker.GetQueueSyncMutex(qa);
            if(!Check(inner==m1,"查询同步域不应受持锁影响"))
                return 188;
        }

        QueueSyncGuard gnull(&tracker,(VkQueue)0);
        if(!Check(!gnull.IsHeld(),"空队列不应持锁"))
            return 189;
    }

    {
        QueueSyncGuard g2(&tracker,qa);
        if(!Check(g2.IsHeld(),"释放后应能重新获取域锁"))
            return 190;
    }

    {
        // 不同物理队列分域：两把域锁可同时持有（不会自锁）
        QueueSyncGuard ga(&tracker,qa);
        QueueSyncGuard gb(&tracker,qb);

        if(!Check(ga.IsHeld() && gb.IsHeld(),"不同物理队列可并行持锁"))
            return 191;
        if(!Check(m3==tracker.GetQueueSyncMutex(qb),"qb 域锁指针稳定"))
            return 192;
    }

    {
        // 空队列：不持锁，TryLock 安全返回假（不会自锁）
        QueueSyncGuard gn(&tracker,(VkQueue)0);

        if(!Check(!gn.IsHeld(),"空队列守卫不持锁"))
            return 193;
        if(!Check(!gn.TryLock(1.0),"空队列 TryLock 必须返回假"))
            return 194;

        gn.Unlock();
        if(!Check(!gn.IsHeld(),"未持锁时 Unlock 安全"))
            return 195;
    }

    // 注销 wrapper 不影响域锁（域按物理队列归并，生命周期属设备）
    tracker.RegisterRing(94,qa,2);
    if(!Check(tracker.UnregisterRing(94),"注销必须成功"))
        return 196;
    if(!Check(tracker.GetQueueSyncMutex(qa)==m1,"注销后同物理队列仍是同一域"))
        return 197;

    return 0;
}

/* ── 场景 11：多线程唯一性 ─────────────────────────────────────────────── */

constexpr int kThreadsPerRing=2;
constexpr int kSubmitsPerThread=200;

class RingWorker:public hgl::Thread
{
    SubmissionTracker &tracker_ref;
    const uint64_t     ring_id;
    const VkQueue      queue_id;
    const bool         use_guard;

public:
    hgl::ValueArray<uint64_t> serials;
    hgl::atom_int      successes{0};
    hgl::atom_int      rejections{0};

    RingWorker(SubmissionTracker &t,const uint64_t ring,const VkQueue queue,const bool guard)
        :tracker_ref(t),ring_id(ring),queue_id(queue),use_guard(guard) {}

    bool Execute() override
    {
        for(int i=0;i<kSubmitsPerThread;++i)
        {
            uint64_t serial=0;
            uint32_t slot=0;
            bool ok=false;

            if(use_guard)
            {
                // 同环并发必须由队列同步域串行化「预留→提交」这一对操作。
                QueueSyncGuard guard(&tracker_ref,queue_id);

                if(tracker_ref.ReserveSubmission(ring_id,&serial,&slot))
                {
                    GpuSubmissionToken tok;
                    ok=tracker_ref.CommitSubmission(ring_id,serial,slot,&tok);
                }
            }
            else
            {
                if(tracker_ref.ReserveSubmission(ring_id,&serial,&slot))
                {
                    GpuSubmissionToken tok;
                    ok=tracker_ref.CommitSubmission(ring_id,serial,slot,&tok);
                }
            }

            if(ok)
            {
                serials.Add(serial);
                ++successes;
            }
            else
                ++rejections;
        }

        return false;
    }
};

static int ScenarioThreaded()
{
    SubmissionTracker tracker(kDevGen);

    // 11a：每线程独立环 —— 无竞争，序号必须密集且计数精确
    for(int r=0;r<kThreadsPerRing;++r)
        tracker.RegisterRing(201+r,MakeQueue(1+r),4);

    RingWorker w0(tracker,201,MakeQueue(1),false);
    RingWorker w1(tracker,202,MakeQueue(2),false);

    if(!Check(w0.Start() && w1.Start(),"工作线程必须能启动"))
        return 201;
    if(!Check(w0.Join(60.0) && w1.Join(60.0),"工作线程必须在超时前结束"))
        return 202;

    if(!Check(w0.successes.load()==kSubmitsPerThread,"独立环不应出现提交失败"))
        return 203;
    if(!Check(tracker.GetSubmitCount(201)==(uint64_t)kSubmitsPerThread,"环 201 计数必须精确"))
        return 204;
    if(!Check(tracker.GetSubmitCount(202)==(uint64_t)kSubmitsPerThread,"环 202 计数必须精确"))
        return 205;
    if(!Check(tracker.GetTotalReservations()>=(uint64_t)(2*kSubmitsPerThread),"预留总数应覆盖"))
        return 206;

    // 11b：共享环 + 队列域锁 —— 序号唯一、总数精确
    FakeProbe probe;
    tracker.SetProbe(&probe);
    tracker.RegisterRing(301,MakeQueue(9),4);

    RingWorker s0(tracker,301,MakeQueue(9),true);
    RingWorker s1(tracker,301,MakeQueue(9),true);

    if(!Check(s0.Start() && s1.Start(),"共享环线程必须能启动"))
        return 207;
    if(!Check(s0.Join(60.0) && s1.Join(60.0),"共享环线程必须结束"))
        return 208;

    const int shared=s0.successes.load()+s1.successes.load();

    if(!Check(shared==2*kSubmitsPerThread,"持域锁的共享环提交应全部成功"))
        return 209;
    if(!Check(tracker.GetSubmitCount(301)==(uint64_t)shared,"共享环计数应等于成功数"))
        return 210;

    hgl::ValueArray<uint8_t> seen;
    seen.Resize(shared+2);
    for(int i=0;i<seen.GetCount();++i)
        seen[i]=0;

    bool dup=false;
    for(int t=0;t<2;++t)
    {
        const hgl::ValueArray<uint64_t> &src=(t==0?s0.serials:s1.serials);

        for(int i=0;i<src.GetCount();++i)
        {
            const uint64_t v=src[i];
            if(v==0u || v>(uint64_t)shared || seen[(int)v]!=0u)
            {
                dup=true;
                break;
            }
            seen[(int)v]=1;
        }
    }

    if(!Check(!dup,"并发提交的序号必须互不重复"))
        return 211;

    uint32_t dense=0;
    for(int i=1;i<=shared;++i)
    {
        if(seen[i]!=0u)
            ++dense;
    }
    if(!Check((int)dense==shared,"序号必须密集覆盖 1..N（无空洞无撕裂）"))
        return 212;

    if(!Check(tracker.GetOutstandingLeaseCount()==0u,"台架未持有租约"))
        return 213;

    return 0;
}

/* ── 场景 12：同环无锁竞争的 fail-closed 行为 ──────────────────────────── */

class UnprotectedWorker:public hgl::Thread
{
    SubmissionTracker &tracker_ref;
    const uint64_t     ring_id;
    const bool         release_reservation;

public:
    hgl::atom_int      successes{0};
    hgl::atom_int      rejections{0};

    UnprotectedWorker(SubmissionTracker &t,const uint64_t ring,const bool do_release)
        :tracker_ref(t),ring_id(ring),release_reservation(do_release) {}

    bool Execute() override
    {
        for(int i=0;i<kSubmitsPerThread;++i)
        {
            uint64_t serial=0;
            uint32_t slot=0;

            if(!tracker_ref.ReserveSubmission(ring_id,&serial,&slot))
            {
                ++rejections;
                continue;
            }

            if(!release_reservation)
            {
                // 模拟提交失败路径：必须交回预留
                tracker_ref.AbandonSubmission(ring_id,serial,slot);
                ++rejections;
                continue;
            }

            GpuSubmissionToken tok;
            if(tracker_ref.CommitSubmission(ring_id,serial,slot,&tok))
            {
                if(tracker_ref.QueryToken(tok)!=SubmissionQueryResult::Pending)
                    ++successes;
                else
                    ++rejections;
            }
            else
                ++rejections;
        }

        return false;
    }
};

static int ScenarioReservationExclusion()
{
    SubmissionTracker tracker(kDevGen);
    FakeProbe probe;
    probe.mode=FakeProbe::Mode::AllComplete;
    tracker.SetProbe(&probe);

    tracker.RegisterRing(401,MakeQueue(7),4);

    UnprotectedWorker u0(tracker,401,true);
    UnprotectedWorker u1(tracker,401,true);

    if(!Check(u0.Start() && u1.Start(),"竞争线程必须能启动"))
        return 221;
    if(!Check(u0.Join(60.0) && u1.Join(60.0),"竞争线程必须结束"))
        return 222;

    const int total=u0.successes.load()+u1.successes.load()+u0.rejections.load()+u1.rejections.load();

    if(!Check(total==2*kSubmitsPerThread,"每轮尝试都必须有明确结果（无悬挂）"))
        return 223;

    // 不变量：submit_count 只由成功 Commit 推进，与线程时序无关。
    if(!Check(tracker.GetSubmitCount(401)==(uint64_t)(u0.successes.load()+u1.successes.load()),
              "已提交计数必须等于成功提交数"))
        return 224;

    // 单预留约束本身是确定性的（见场景 3）；竞争拒绝数随时序变化，仅作观察记录。
    GLogInfo("[TestSubmissionTracker] 无域锁竞争：成功=%d，拒绝=%d",
             u0.successes.load()+u1.successes.load(), u0.rejections.load()+u1.rejections.load());

    // 预留-放弃混合路径不应破坏一致性
    uint64_t s=0;
    uint32_t sl=0;
    if(!Check(tracker.ReserveSubmission(401,&s,&sl),"竞争结束后主线程仍能预留"))
        return 226;
    tracker.AbandonSubmission(401,s,sl);
    if(!Check(tracker.ReserveSubmission(401,&s,&sl),"放弃后预留必须立即可用"))
        return 227;

    GpuSubmissionToken tok;
    if(!Check(tracker.CommitSubmission(401,s,sl,&tok),"提交应成功"))
        return 228;
    if(!Check(tracker.QueryToken(tok)==SubmissionQueryResult::Complete,"判定应正常"))
        return 229;
    if(!Check(!tracker.CommitSubmission(401,s,sl,&tok),"重复 Commit 必须被拒绝"))
        return 230;

    return 0;
}

/* ── 场景 13：无 fence 环的默认后端 + 槽位查询 ─────────────────────────── */

static int ScenarioSlotQueryAndFenceless()
{
    SubmissionTracker tracker(kDevGen);

    // 台架不持有真实 VkFence（注册时未移交 fence 环）⇒ 默认后端不可用，
    // 一切判定只能依赖环复用证明，绝不谎报完成。
    tracker.RegisterRing(251,MakeQueue(1),4);

    if(!Check(tracker.GetRingFence(251,0)==nullptr,"无 fence 环时槽位 fence 应为空"))
        return 231;
    if(!Check(tracker.GetRingFence(251,99)==nullptr,"越界槽位 fence 应为空"))
        return 232;
    if(!Check(tracker.GetRingFence(999,0)==nullptr,"未注册环的 fence 查询应为空"))
        return 233;

    // 槽位上没有在飞记录 ⇒ 视为可安全复用
    if(!Check(tracker.WaitSlot(251,0,0u)==SubmissionQueryResult::Complete,"空闲槽位应判为 Complete"))
        return 234;
    if(!Check(tracker.WaitSlot(251,9,0u)==SubmissionQueryResult::Invalid,"越界槽位应判为 Invalid"))
        return 235;
    if(!Check(tracker.WaitSlot(999,0,0u)==SubmissionQueryResult::Invalid,"未注册环应判为 Invalid"))
        return 236;

    GpuSubmissionToken t1;
    if(!Check(SubmitOnce(tracker,251,&t1),"提交必须成功"))
        return 237;

    if(!Check(tracker.QueryToken(t1)==SubmissionQueryResult::Pending,"无 fence 且无探针时必须 Pending"))
        return 238;
    if(!Check(tracker.WaitSlot(251,t1.fence_index,0u)==SubmissionQueryResult::Pending,"占用中的槽位应 Pending"))
        return 239;
    if(!Check(tracker.WaitToken(t1,0u)==SubmissionQueryResult::Pending,"WaitToken 无后端时应立即返回 Pending"))
        return 240;

    const uint32_t idle_slot=(t1.fence_index+1u)%4u;
    if(!Check(tracker.WaitSlot(251,idle_slot,0u)==SubmissionQueryResult::Complete,"其它空闲槽位仍应 Complete"))
        return 241;

    // 预留未绑定：该槽位归属未定，必须报错而不是放行
    uint64_t rserial=0;
    uint32_t rslot=0;
    if(!Check(tracker.ReserveSubmission(251,&rserial,&rslot),"应能预留下一个槽位"))
        return 242;
    if(!Check(tracker.WaitSlot(251,rslot,0u)==SubmissionQueryResult::Error,"预留未绑定的槽位应判为 Error"))
        return 243;

    // 放弃预留后槽位重新可用
    tracker.AbandonSubmission(251,rserial,rslot);
    if(!Check(tracker.WaitSlot(251,rslot,0u)==SubmissionQueryResult::Complete,"Abandon 后槽位应重新可用"))
        return 244;

    // 有探针时 WaitSlot 走探针
    FakeProbe probe;
    probe.mode=FakeProbe::Mode::AllComplete;

    SubmissionTracker probed(kDevGen);
    probed.SetProbe(&probe);
    probed.RegisterRing(252,MakeQueue(2),4);

    GpuSubmissionToken t2;
    if(!Check(SubmitOnce(probed,252,&t2),"探针环提交必须成功"))
        return 245;

    const int before=probe.probe_calls.load();
    if(!Check(probed.WaitSlot(252,t2.fence_index,0u)==SubmissionQueryResult::Complete,"探针放行后槽位应 Complete"))
        return 246;
    if(!Check(probe.probe_calls.load()==before+1,"WaitSlot 应经 QueryToken 咨询探针"))
        return 247;

    return 0;
}

/* ── 场景 14：fence 槽位复用 API 与同域并发互斥（R1 步骤 C）───────────────── */

// 持有某物理队列同步域一段时间，模拟一次正在进行的 Submit / WaitQueue。
class DomainHolder:public hgl::Thread
{
    SubmissionTracker &tracker_ref;
    const VkQueue      queue_id;
    const double       hold_sec;

public:
    hgl::atom_int entered{0};
    hgl::atom_int held{0};

    DomainHolder(SubmissionTracker &t,const VkQueue q,const double sec)
        :tracker_ref(t),queue_id(q),hold_sec(sec) {}

    bool Execute() override
    {
        QueueSyncGuard guard(&tracker_ref,queue_id);
        if(guard.IsHeld())
            ++held;
        ++entered;
        hgl::SleepSecond(hold_sec);
        return false;
    }
};

// 阻塞式取同域锁：只有前一个持锁者释放后才能进入临界区，用于证明同域被串行化。
class DomainWaiter:public hgl::Thread
{
    SubmissionTracker &tracker_ref;
    const VkQueue      queue_id;

public:
    hgl::atom_int acquired{0};
    hgl::atom_int done{0};

    DomainWaiter(SubmissionTracker &t,const VkQueue q)
        :tracker_ref(t),queue_id(q) {}

    bool Execute() override
    {
        QueueSyncGuard guard(&tracker_ref,queue_id);
        ++acquired;
        hgl::SleepSecond(0.02);
        ++done;
        return false;
    }
};

static int ScenarioFenceSlotRecycle()
{
    const VkQueue qa=MakeQueue(0x4000);
    const VkQueue qb=MakeQueue(0x5000);

    SubmissionTracker tracker(kDevGen);

    /* 14a：无效输入必须安全失败（台架不持有真实 Fence，只能覆盖失败分支） */

    if(!Check(tracker.RecycleFenceSlot(999,0,1000u)==VK_ERROR_INITIALIZATION_FAILED,
              "未注册环的槽位复用必须失败"))
        return 251;
    if(!Check(tracker.WaitFenceSlot(999,0,1000u)==VK_ERROR_INITIALIZATION_FAILED,
              "未注册环的 fence 等待必须失败"))
        return 252;

    // 未注册环 / 无效槽位：静默忽略，不得崩溃或死锁
    tracker.MarkFenceSubmitted(999,0);
    tracker.MarkFenceSubmitted(999,99);

    if(!Check(tracker.RegisterRing(411,qa,4),"无 fence 环注册必须成功"))
        return 253;

    if(!Check(tracker.RecycleFenceSlot(411,0,1000u)==VK_ERROR_INITIALIZATION_FAILED,
              "无 fence 的槽位不可复用"))
        return 254;
    if(!Check(tracker.WaitFenceSlot(411,0,1000u)==VK_ERROR_INITIALIZATION_FAILED,
              "无 fence 的槽位不可等待"))
        return 255;
    if(!Check(tracker.RecycleFenceSlot(411,4,1000u)==VK_ERROR_INITIALIZATION_FAILED,
              "槽位越界必须失败"))
        return 256;
    if(!Check(tracker.WaitFenceSlot(411,9,1000u)==VK_ERROR_INITIALIZATION_FAILED,
              "越界槽位等待必须失败"))
        return 257;

    // fence 不可用不影响记录路径（提交侧的 fence 失败由 wrapper 显式处理并 Abandon）
    GpuSubmissionToken t1;
    if(!Check(SubmitOnce(tracker,411,&t1),"无 fence 环仍可预留并提交"))
        return 258;
    if(!Check(tracker.GetSubmitCount(411)==1u,"提交计数应递增"))
        return 259;

    /* 14b：在册环计数与注销后的保活语义 */

    tracker.RegisterRing(412,qa,2);            // 与 411 同一物理队列的第二个 wrapper
    tracker.RegisterRing(413,qb,2);

    hgl::Mutex *mqa=tracker.GetQueueSyncMutex(qa);
    if(!Check(mqa!=nullptr && mqa==tracker.GetQueueSyncMutex(qa),"同物理队列复用同一域锁"))
        return 260;

    if(!Check(tracker.GetRegisteredRingCount()==3u,"在册 wrapper 环应为 3"))
        return 261;
    if(!Check(tracker.GetRingCount()==3u,"记录环数应与在册环数一致"))
        return 262;
    if(!Check(tracker.GetQueueSyncMutex(qb)!=nullptr && tracker.GetDomainCount()==2u,
              "两个物理队列对应两个域（同步域按 VkQueue 惰性建立）"))
        return 263;

    if(!Check(tracker.UnregisterRing(412),"注销必须成功"))
        return 264;
    if(!Check(tracker.GetRegisteredRingCount()==2u,"注销后在册环数递减"))
        return 265;
    if(!Check(tracker.GetRingCount()==3u,"注销后环仍保活（记录与 fence 不销毁）"))
        return 266;
    if(!Check(!tracker.IsRingRegistered(412),"注销后 wrapper 不再在册"))
        return 267;

    uint64_t rs=0;
    uint32_t rslot=0;
    if(!Check(!tracker.ReserveSubmission(412,&rs,&rslot),"注销后不得再接受预留"))
        return 268;
    if(!Check(tracker.WaitFenceSlot(412,0,0u)==VK_ERROR_INITIALIZATION_FAILED,
              "注销后 fence 等待仍应安全失败"))
        return 269;
    if(!Check(mqa==tracker.GetQueueSyncMutex(qa)
              && tracker.GetDomainCount()==2u,"注销 wrapper 不销毁同步域"))
        return 270;

    /* 14c：两个 wrapper 共用同一真实 VkQueue 时的同域互斥（§5.3 并发接缝） */

    tracker.RegisterRing(414,qa,2);            // 同域第三个 wrapper

    DomainHolder holder(tracker,qa,0.12);
    if(!Check(holder.Start(),"持锁线程必须能启动"))
        return 271;

    for(int i=0;i<3000 && holder.entered.load()==0;++i)
        hgl::SleepSecond(0.001);

    if(!Check(holder.entered.load()==1,"持锁线程应已进入临界区"))
        return 272;
    if(!Check(holder.held.load()==1,"持锁线程应确实取得域锁"))
        return 273;

    DomainWaiter waiter(tracker,qa);
    if(!Check(waiter.Start(),"争用线程必须能启动"))
        return 274;

    hgl::SleepSecond(0.04);
    if(!Check(waiter.acquired.load()==0,"同域争用线程在持锁期间必须被阻塞"))
        return 275;

    {
        // 不同物理队列不受同域竞争影响
        QueueSyncGuard other(&tracker,qb);
        if(!Check(other.IsHeld(),"异域持锁不应被同域竞争阻塞"))
            return 276;
    }

    if(!Check(holder.Join(10.0),"持锁线程必须结束"))
        return 277;
    if(!Check(waiter.Join(10.0),"争用线程必须结束"))
        return 278;
    if(!Check(waiter.acquired.load()==1 && waiter.done.load()==1,
              "释放后同域争用者必须依次进入临界区"))
        return 279;

    /* 14d：文档规定的唯一合法嵌套顺序（域锁 → 状态锁）不得死锁 */

    {
        QueueSyncGuard guard(&tracker,qa);

        uint64_t s=0;
        uint32_t sl=0;
        if(!Check(tracker.ReserveSubmission(411,&s,&sl),"域锁内应能预留"))
            return 280;

        GpuSubmissionToken tok;
        if(!Check(tracker.CommitSubmission(411,s,sl,&tok),"域锁内应能提交"))
            return 281;
        if(!Check(tracker.QueryToken(tok)==SubmissionQueryResult::Pending,
                  "无后端时域锁内查询应 Pending"))
            return 282;

        {
            SubmissionEvidence ev;
            if(!Check(tracker.AcquireEvidence(tok,&ev),"域锁内应能取得租约"))
                return 283;
            if(!Check(tracker.GetOutstandingLeaseCount()==1u,"应存在一个在飞租约"))
                return 284;
        }

        if(!Check(tracker.GetOutstandingLeaseCount()==0u,"离开作用域后租约应自动释放"))
            return 285;
        if(!Check(guard.IsHeld(),"嵌套期间域锁必须仍由本守卫持有"))
            return 286;
    }

    if(!Check(tracker.GetSubmitCount(411)==2u,"嵌套一轮后环 411 应有两次提交"))
        return 287;

    /* 14e：关闭后槽位复用与等待一律 fail-closed */

    tracker.BeginShutdown();
    if(!Check(tracker.RecycleFenceSlot(411,0,1000u)==VK_ERROR_INITIALIZATION_FAILED,
              "关闭后不得复用槽位"))
        return 288;
    if(!Check(tracker.WaitFenceSlot(411,0,1000u)==VK_ERROR_INITIALIZATION_FAILED,
              "关闭后 fence 等待应安全失败"))
        return 289;
    if(!Check(tracker.GetRegisteredRingCount()==3u,"关闭不影响在册环计数（保活至销毁）"))
        return 290;

    return 0;
}

/* ── 场景 15：R1-4 未追踪 raw 队列路径（记账 + 同域串行化）────────────────── */

// 在独立线程执行一次 raw 队列操作：域被占用时必须阻塞，直到前一个持锁者释放。
class RawQueueWorker:public hgl::Thread
{
    SubmissionTracker &tracker_ref;
    const VkQueue      queue_id;

public:
    hgl::atom_int entered{0};
    hgl::atom_int finished{0};

    RawQueueWorker(SubmissionTracker &t,const VkQueue q)
        :tracker_ref(t),queue_id(q) {}

    bool Execute() override
    {
        ++entered;

        RunRawQueueOp(&tracker_ref,queue_id,
            [this](){ hgl::SleepSecond(0.02); ++finished; return VK_SUCCESS; });

        return false;
    }
};

static int ScenarioUntrackedQueueOps()
{
    const VkQueue qa=MakeQueue(0x6000);
    const VkQueue qb=MakeQueue(0x7000);

    SubmissionTracker tracker(kDevGen);

    /* 15a：记账 API 的边界 */

    if(!Check(tracker.GetUntrackedQueueOpCount()==0ull,"初始未追踪计数应为 0"))
        return 291;

    tracker.NotifyUntrackedQueueOp(VK_NULL_HANDLE);
    if(!Check(tracker.GetUntrackedQueueOpCount()==0ull,"空队列不得计入未追踪操作"))
        return 292;

    tracker.NotifyUntrackedQueueOp(qa);
    tracker.NotifyUntrackedQueueOp(qa);
    if(!Check(tracker.GetUntrackedQueueOpCount()==2ull,"未追踪计数应逐次递增"))
        return 293;

    /* 15b：无 tracker / 空队列时必须直接执行（回退路径，不取锁不记账） */

    int calls=0;
    if(!Check(RunRawQueueOp(nullptr,qa,
                [&calls](){ ++calls; return VK_SUCCESS; })==VK_SUCCESS && calls==1,
              "无 tracker 时必须直接执行且仅执行一次"))
        return 294;
    if(!Check(tracker.GetUntrackedQueueOpCount()==2ull,"无 tracker 的调用不得计入本 tracker"))
        return 295;

    if(!Check(RunRawQueueOp(&tracker,VK_NULL_HANDLE,
                [&calls](){ ++calls; return VK_NOT_READY; })==VK_NOT_READY && calls==2,
              "空队列必须直接执行且不取域锁"))
        return 296;
    if(!Check(tracker.GetUntrackedQueueOpCount()==2ull,"空队列不得计入未追踪操作"))
        return 297;

    /* 15c：正常路径 —— 执行一次、记账一次、原样返回结果 */

    if(!Check(RunRawQueueOp(&tracker,qa,
                [&calls](){ ++calls; return VK_TIMEOUT; })==VK_TIMEOUT && calls==3,
              "必须原样返回队列操作结果"))
        return 298;
    if(!Check(tracker.GetUntrackedQueueOpCount()==3ull,"同域内的 raw 操作必须计入未追踪计数"))
        return 299;

    /* 15d：守卫在 op 返回后立即释放；不可重入的逃生阀是先 Unlock 再重建 */

    {
        QueueSyncGuard guard(&tracker,qa);
        if(!Check(guard.IsHeld(),"RunRawQueueOp 之后同域应可重新取得"))
            return 300;

        guard.Unlock();
        if(!Check(!guard.IsHeld(),"Unlock 后守卫必须已放锁"))
            return 301;

        QueueSyncGuard again(&tracker,qa);
        if(!Check(again.IsHeld(),"Unlock 后重建守卫必须能再次取得同一域锁"))
            return 302;
    }

    /* 15e：同域串行化 —— 持锁期间另一线程的 raw 队列操作必须被阻塞 */

    DomainHolder holder(tracker,qa,0.15);
    if(!Check(holder.Start(),"持锁线程必须能启动"))
        return 303;

    for(int i=0;i<3000 && holder.entered.load()==0;++i)
        hgl::SleepSecond(0.001);

    if(!Check(holder.entered.load()==1 && holder.held.load()==1,"持锁线程应确实取得域锁"))
        return 304;

    RawQueueWorker worker(tracker,qa);
    if(!Check(worker.Start(),"raw 操作线程必须能启动"))
        return 305;

    for(int i=0;i<3000 && worker.entered.load()==0;++i)
        hgl::SleepSecond(0.001);

    if(!Check(worker.entered.load()==1,"raw 操作线程应已开始"))
        return 306;

    hgl::SleepSecond(0.04);
    if(!Check(worker.finished.load()==0,"同域被占用时 raw 队列操作必须阻塞在域锁上"))
        return 307;

    if(!Check(holder.Join(10.0),"持锁线程必须结束"))
        return 308;
    if(!Check(worker.Join(10.0) && worker.finished.load()==1,"释放后 raw 操作必须完成"))
        return 309;
    if(!Check(tracker.GetUntrackedQueueOpCount()==4ull,"worker 的 raw 操作应恰好记账一次"))
        return 310;

    /* 15f：不同物理队列的域互相独立 */

    {
        QueueSyncGuard hold_qb(&tracker,qb);
        RawQueueWorker on_qa(tracker,qa);

        if(!Check(hold_qb.IsHeld(),"异域守卫必须能取得自己的域锁"))
            return 311;
        if(!Check(on_qa.Start(),"异域线程必须能启动"))
            return 312;

        for(int i=0;i<3000 && on_qa.finished.load()==0;++i)
            hgl::SleepSecond(0.001);

        if(!Check(on_qa.finished.load()==1,"异域 raw 操作不受本域持锁影响"))
            return 313;
        if(!Check(on_qa.Join(10.0),"异域线程必须结束"))
            return 314;
    }

    /* 15g：关闭后同步域仍然有效（拆除期的排空仍需互斥），记账继续但不产生记录 */

    tracker.BeginShutdown();

    const uint64_t before=tracker.GetUntrackedQueueOpCount();
    if(!Check(RunRawQueueOp(&tracker,qa,[&calls](){ ++calls; return VK_SUCCESS; })==VK_SUCCESS
              && calls==4,"关闭后 raw 队列操作仍应被执行（拆除期排空）"))
        return 315;
    if(!Check(tracker.GetUntrackedQueueOpCount()==before+1,"关闭后仍应记账（覆盖度证据不丢）"))
        return 316;
    if(!Check(tracker.GetRecordCount()==0u,"未追踪路径不得产生任何 tracker 记录"))
        return 317;

    return 0;
}

/* ── 场景 16：证据消费者侧的凭据语义（R1 步骤 E）─────────────────────────
 *
 * DebugSnapshotGPU::Poll 与 GpuQueryProfiler 的退休判据都改成「只持 token + tracker」，
 * 本场景锁定该用法依赖的性质（不依赖任何 Queue 实例）：
 *   1) 仅凭 tracker 即可判定，且环注销后证明能力保留（不再解引用可能悬垂的 wrapper）；
 *   2) 身份不符（误归属他环、旧设备代际、无效 token）绝不判 Complete；
 *   3) 按环隔离：他环提交不得影响本环判定；
 *   4) 未注册环上的 device_lost 仍返回 DeviceLost（消费者据此显式失败而非永久挂起）；
 *   5) BeginShutdown 后返回 Error，消费者不得视为完成。
 */

static int ScenarioConsumerCredentials()
{
    SubmissionTracker tracker(kDevGen);

    if(!Check(tracker.RegisterRing(61,MakeQueue(1),2),"注册环 61 必须成功"))
        return 318;
    if(!Check(tracker.RegisterRing(62,MakeQueue(2),2),"注册环 62 必须成功"))
        return 319;

    GpuSubmissionToken a1,a2,a3;
    if(!Check(SubmitOnce(tracker,61,&a1),"环 61 提交 1 必须成功"))
        return 320;
    if(!Check(SubmitOnce(tracker,61,&a2),"环 61 提交 2 必须成功"))
        return 321;
    if(!Check(SubmitOnce(tracker,61,&a3),"环 61 提交 3 必须成功"))
        return 322;

    /* 16a：无 wrapper、只有 tracker，也能给出证明；未证明者必须 Pending */

    if(!Check(tracker.QueryToken(a1)==SubmissionQueryResult::Complete,"槽位复用后 a1 应可证明完成"))
        return 323;
    if(!Check(tracker.QueryToken(a3)==SubmissionQueryResult::Pending,"a3 尚无证明时不得判完成"))
        return 324;

    /* 16b：身份不符 ⇒ Invalid（消费者据此放弃复用，绝不猜测） */

    GpuSubmissionToken stolen=a3;
    stolen.queue_instance=62;
    if(!Check(tracker.QueryToken(stolen)==SubmissionQueryResult::Invalid,"误归属他环的 token 必须 Invalid"))
        return 325;

    GpuSubmissionToken oldgen=a3;
    oldgen.device_generation=kDevGen+1;
    if(!Check(tracker.QueryToken(oldgen)==SubmissionQueryResult::Invalid,"设备代际不符必须 Invalid"))
        return 326;

    GpuSubmissionToken empty;
    empty.Reset();
    if(!Check(!empty.IsValid(),"Reset 后的 token 应无效"))
        return 327;
    if(!Check(tracker.QueryToken(empty)==SubmissionQueryResult::Invalid,"无效 token 必须 Invalid"))
        return 328;

    /* 16c：按环隔离 */

    GpuSubmissionToken b1;
    if(!Check(SubmitOnce(tracker,62,&b1),"环 62 提交必须成功"))
        return 329;
    if(!Check(tracker.QueryToken(a3)==SubmissionQueryResult::Pending,"他环提交不得影响本环判定"))
        return 330;

    /* 16d：wrapper 注销（~Queue 只做这件事）后仍可由 tracker 判定 */

    if(!Check(tracker.UnregisterRing(61),"注销环 61 必须成功"))
        return 331;
    if(!Check(!tracker.IsRingRegistered(61) && tracker.HasRing(61),"注销后环应保留记录但不再接受提交"))
        return 332;
    if(!Check(tracker.QueryToken(a1)==SubmissionQueryResult::Complete,"注销后旧证明仍成立"))
        return 333;
    if(!Check(tracker.QueryToken(a3)==SubmissionQueryResult::Pending,"注销后未证明者仍 Pending"))
        return 334;
    if(!Check(tracker.QueryToken(b1)==SubmissionQueryResult::Pending,"他环判定不受注销影响"))
        return 335;

    /* 16e：未注册环上的 device_lost 仍可判定（消费者的失败分支） */

    tracker.MarkDeviceLost(61);
    if(!Check(tracker.QueryToken(a3)==SubmissionQueryResult::DeviceLost,"未注册环的 device_lost 必须可判定"))
        return 336;
    // 丢失判定优先于完成判定：消费者（快照/探针）把 DeviceLost 视为「工作作废、可安全退役」
    if(!Check(tracker.QueryToken(a1)==SubmissionQueryResult::DeviceLost,"device_lost 应覆盖既有完成证明"))
        return 337;

    /* 16f：关闭后不得再给出完成证明（消费者须走显式失败/保留分支） */

    tracker.BeginShutdown();
    if(!Check(tracker.QueryToken(a1)==SubmissionQueryResult::Error,"关闭后不得再给出完成证明"))
        return 338;
    if(!Check(tracker.QueryToken(b1)==SubmissionQueryResult::Error,"关闭后一律 Error"))
        return 339;

    return 0;
}

/* ── 场景 17：可判定、可重试的关闭闸门（R2 步骤 A，D3 修复前置）────────────
 *
 * 现网缺陷：~DeviceRuntimeState 无条件 BeginShutdown() 先摧毁 tracker 的证明能力，
 * 使「关闭失败」与「无法证明」不可分辨。新闸门 TryBeginShutdown() 的契约：
 *   1) 无未决证据 ⇒ 关闭成功且幂等；
 *   2) 存在未证明的已提交记录 ⇒ 拒绝，且**完全不改状态**（仍可查询、仍可记账、
 *      仍可预留）⇒ 调用方能推进退休后重试；
 *   3) Blocked → 推进退休 → Closed 的重试路径可走通。
 */

static int ScenarioRetryableCloseGate()
{
    /* 17a：干净 tracker ⇒ CanClose 只判定不关闭；TryBeginShutdown 成功且幂等 */
    {
        SubmissionTracker tracker(kDevGen);

        if(!Check(tracker.RegisterRing(71,MakeQueue(1),4),"注册环 71 必须成功"))
            return 341;

        ShutdownBlockage blockage;
        blockage.unproven_submitted=999u;                   // 期望被采样覆盖

        if(!Check(tracker.CanClose(&blockage),"无未决证据时 CanClose 必须为 true"))
            return 342;
        if(!Check(!blockage.BlocksClose() && blockage.unproven_submitted==0u &&
                  blockage.unresolved_reserved==0u && blockage.outstanding_leases==0u &&
                  blockage.device_lost_records==0u,"CanClose 应把 blockage 全部清零"))
            return 343;
        if(!Check(!tracker.IsClosed(),"CanClose 只判定，不得关闭 tracker"))
            return 344;
        if(!Check(tracker.TryBeginShutdown(nullptr),"无未决证据时 TryBeginShutdown 必须成功"))
            return 345;
        if(!Check(tracker.IsClosed(),"关闭成功后必须进入终态"))
            return 346;
        if(!Check(tracker.TryBeginShutdown(nullptr) && tracker.CanClose(nullptr),
                 "重复关闭必须幂等"))
            return 347;
    }

    /* 17b：未证明的已提交记录 ⇒ 拒绝，且证明能力完好（D3 的修复点） */
    {
        FakeProbe probe;                                    // 默认 AllPending
        SubmissionTracker tracker(kDevGen);
        tracker.SetProbe(&probe);

        if(!Check(tracker.RegisterRing(72,MakeQueue(2),4),"注册环 72 必须成功"))
            return 348;

        GpuSubmissionToken t1;
        if(!Check(SubmitOnce(tracker,72,&t1),"环 72 提交必须成功"))
            return 349;

        ShutdownBlockage blockage;

        if(!Check(!tracker.TryBeginShutdown(&blockage),"存在未证明提交时不得关闭"))
            return 350;
        if(!Check(blockage.unproven_submitted==1u,"应上报 1 条未证明提交"))
            return 351;
        if(!Check(!tracker.IsClosed(),"拒绝关闭后 tracker 不得进入终态"))
            return 352;
        if(!Check(tracker.QueryToken(t1)==SubmissionQueryResult::Pending,"拒绝后仍可查询原记录"))
            return 353;
        if(!Check(tracker.GetRecordCount()==1u,"拒绝关闭不得改变记账"))
            return 354;

        const uint64_t ops_before=tracker.GetUntrackedQueueOpCount();
        tracker.NotifyUntrackedQueueOp(MakeQueue(2));
        if(!Check(tracker.GetUntrackedQueueOpCount()==ops_before+1,"拒绝关闭后同域记账仍生效"))
            return 355;

        /* 17c：推进退休（探针放行）后重试 ⇒ Blocked → Closed */
        if(!Check(tracker.WaitToken(t1,0)==SubmissionQueryResult::Pending,"探针未放行时仍 Pending"))
            return 356;

        probe.mode=FakeProbe::Mode::AllComplete;

        if(!Check(tracker.WaitToken(t1,0)==SubmissionQueryResult::Complete,"探针放行后应判完成"))
            return 357;
        if(!Check(tracker.TryBeginShutdown(&blockage),"证据全部证明后必须可关闭"))
            return 358;
        if(!Check(tracker.IsClosed() && blockage.unproven_submitted==0u,"关闭成功且计数清零"))
            return 359;
        if(!Check(tracker.QueryToken(t1)==SubmissionQueryResult::Error,"终态后一律 Error"))
            return 360;
    }

    return 0;
}

/* ── 场景 18：关闭闸门的其余阻塞条件（R2 步骤 A）──────────────────────────
 *
 * 覆盖仲裁方必须先处置的三类证据：未绑定预留、在租约、以及 device_lost 豁免；
 * 并锁定旧 BeginShutdown() 的无条件终态语义未被改动（既有契约）。
 */

static int ScenarioCloseBlockageKinds()
{
    /* 18a：未绑定的预留（Reserved）阻塞，AbandonSubmission 处置后放行 */
    {
        SubmissionTracker tracker(kDevGen);

        if(!Check(tracker.RegisterRing(81,MakeQueue(3),4),"注册环 81 必须成功"))
            return 361;

        uint64_t serial=0;
        uint32_t slot=0;

        if(!Check(tracker.ReserveSubmission(81,&serial,&slot),"预留必须成功"))
            return 362;

        ShutdownBlockage blockage;

        if(!Check(!tracker.CanClose(&blockage),"未绑定预留必须阻塞关闭"))
            return 363;
        if(!Check(blockage.unresolved_reserved==1u,"应上报 1 条未绑定预留"))
            return 364;
        if(!Check(!tracker.TryBeginShutdown(&blockage) && !tracker.IsClosed(),
                 "TryBeginShutdown 拒绝后不得进入终态"))
            return 365;

        tracker.AbandonSubmission(81,serial,slot);

        if(!Check(tracker.CanClose(&blockage),"预留处置后应可关闭"))
            return 366;
        if(!Check(blockage.unresolved_reserved==0u,"处置后计数应清零"))
            return 367;
        // 拒绝关闭未进入终态 ⇒ 仍接受新的预留（关闭被推迟而非作废）
        if(!Check(tracker.ReserveSubmission(81,&serial,&slot),"拒绝关闭后仍应接受新预留"))
            return 388;
        tracker.AbandonSubmission(81,serial,slot);
    }

    /* 18b：在租约阻塞；Release 后放行（已 Complete 但未退休的记录不阻塞） */
    {
        FakeProbe probe;
        probe.mode=FakeProbe::Mode::AllComplete;
        SubmissionTracker tracker(kDevGen);
        tracker.SetProbe(&probe);

        if(!Check(tracker.RegisterRing(82,MakeQueue(4),4),"注册环 82 必须成功"))
            return 368;

        GpuSubmissionToken t;
        if(!Check(SubmitOnce(tracker,82,&t),"环 82 提交必须成功"))
            return 369;
        if(!Check(tracker.WaitToken(t,0)==SubmissionQueryResult::Complete,"应判完成"))
            return 370;

        SubmissionEvidence ev;

        if(!Check(tracker.AcquireEvidence(t,&ev),"取证必须成功"))
            return 371;

        ShutdownBlockage blockage;

        if(!Check(!tracker.TryBeginShutdown(&blockage),"在租约未释放时不得关闭"))
            return 372;
        if(!Check(blockage.outstanding_leases==1u && blockage.unproven_submitted==0u,
                 "应只上报在租约，不重复计为未证明提交"))
            return 373;

        ev.Release();

        if(!Check(tracker.TryBeginShutdown(&blockage),"租约释放后必须可关闭"))
            return 374;
        if(!Check(tracker.IsClosed(),"应已进入终态"))
            return 375;
    }

    /* 18c：device_lost 环的未证明记录不阻塞（走 DeviceLostFinalized 终态出口） */
    {
        SubmissionTracker tracker(kDevGen);                 // 无探针 ⇒ 永远无法证明

        if(!Check(tracker.RegisterRing(83,MakeQueue(5),4),"注册环 83 必须成功"))
            return 376;

        GpuSubmissionToken t;
        if(!Check(SubmitOnce(tracker,83,&t),"环 83 提交必须成功"))
            return 377;

        ShutdownBlockage blockage;

        if(!Check(!tracker.CanClose(&blockage) && blockage.unproven_submitted==1u,
                 "丢失前未证明提交必须阻塞"))
            return 378;

        tracker.MarkDeviceLost(83);

        if(!Check(tracker.CanClose(&blockage),"device_lost 后应不再阻塞"))
            return 379;
        if(!Check(blockage.unproven_submitted==0u && blockage.device_lost_records==1u,
                 "丢失记录应单独上报，不再计为未证明"))
            return 380;
        if(!Check(tracker.TryBeginShutdown(nullptr),"丢失场景下必须能关闭"))
            return 381;
        if(!Check(tracker.QueryToken(t)==SubmissionQueryResult::Error,"关闭后回归 Error 契约"))
            return 382;
    }

    /* 18d：旧 BeginShutdown() 的无条件终态语义未改动（析构期兜底仍成立） */
    {
        SubmissionTracker tracker(kDevGen);

        if(!Check(tracker.RegisterRing(84,MakeQueue(6),4),"注册环 84 必须成功"))
            return 383;

        GpuSubmissionToken t;
        if(!Check(SubmitOnce(tracker,84,&t),"环 84 提交必须成功"))
            return 384;

        tracker.BeginShutdown();

        if(!Check(tracker.IsClosed(),"BeginShutdown 仍应无条件置终态"))
            return 385;
        if(!Check(tracker.QueryToken(t)==SubmissionQueryResult::Error,"终态后一律 Error"))
            return 386;
        if(!Check(tracker.CanClose(nullptr),"已终态时 CanClose 返回 true"))
            return 387;
    }

    /* 18f：关闭需要「观察」而非「等待」；阻塞证据必须能命名持有者（R2-E / N7） */
    {
        FakeProbe probe;
        probe.mode=FakeProbe::Mode::AllPending;             // GPU 还没跑完
        SubmissionTracker tracker(kDevGen);
        tracker.SetProbe(&probe);

        if(!Check(tracker.RegisterRing(91,MakeQueue(7),4),"注册环 91 必须成功"))
            return 470;

        GpuSubmissionToken t1,t2;
        if(!Check(SubmitOnce(tracker,91,&t1) && SubmitOnce(tracker,91,&t2),"环 91 应能提交两次"))
            return 471;

        ShutdownBlockage blockage;

        if(!Check(!tracker.CanClose(&blockage),"未证明提交必须阻塞关闭"))
            return 472;
        if(!Check(blockage.unproven_submitted==2u && blockage.blocking_rings==1u,
                 "应上报 2 条未证明记录、1 个阻塞环"))
            return 473;
        if(!Check(blockage.first_blocking_ring_id==91ull &&
                  blockage.first_blocking_queue==static_cast<uint64_t>(reinterpret_cast<size_t>(MakeQueue(7))),
                 "阻塞证据必须指名环身份与其物理队列"))
            return 474;

        const int calls_before=probe.probe_calls.load();

        if(!Check(tracker.ResolveSubmittedRecords()==0u,"探针说未完成时观察不得凭空放行"))
            return 475;
        if(!Check(probe.probe_calls.load()>calls_before,"ResolveSubmittedRecords 必须真的去问探针"))
            return 476;
        if(!Check(!tracker.CanClose(nullptr),"无进展时依旧阻塞"))
            return 477;

        // GPU 完成后的下一次观察才放行：轮询窗口若只睡不问，永远等不到证明。
        probe.mode=FakeProbe::Mode::AllComplete;

        if(!Check(tracker.ResolveSubmittedRecords()==2u,"应新证明 2 条完成"))
            return 478;
        if(!Check(tracker.CanClose(&blockage),"观察后证据应已清空"))
            return 479;
        if(!Check(blockage.unproven_submitted==0u && blockage.blocking_rings==0u &&
                  blockage.first_blocking_ring_id==0ull,"放行后诊断字段应一并归零"))
            return 480;
        if(!Check(tracker.TryBeginShutdown(nullptr),"清空后即可进入终态"))
            return 481;
        if(!Check(tracker.ResolveSubmittedRecords()==0u,"已终态时观察应是 no-op"))
            return 482;
    }

    /* 18g：wrapper 已注销的环（vk_queue 归零）只能靠观察救回——真机关闭的实际形态 */
    {
        FakeProbe probe;
        probe.mode=FakeProbe::Mode::AllPending;
        SubmissionTracker tracker(kDevGen);
        tracker.SetProbe(&probe);

        if(!Check(tracker.RegisterRing(92,MakeQueue(8),4),"注册环 92 必须成功"))
            return 483;

        GpuSubmissionToken t;
        if(!Check(SubmitOnce(tracker,92,&t),"环 92 提交必须成功"))
            return 484;
        if(!Check(tracker.UnregisterRing(92),"注销环 92 的 wrapper 必须成功"))
            return 485;

        ShutdownBlockage blockage;

        if(!Check(!tracker.CanClose(&blockage),"注销后记录按设计仍存活并阻塞关闭"))
            return 486;
        if(!Check(blockage.first_blocking_ring_id==92ull && blockage.first_blocking_queue==0ull,
                 "已注销环应报出 ring_id 且队列为 0"))
            return 487;

        probe.mode=FakeProbe::Mode::AllComplete;

        if(!Check(tracker.ResolveSubmittedRecords()==1u,"已注销环仍应可被观察证明"))
            return 488;
        if(!Check(tracker.CanClose(nullptr),"证明后即可放行"))
            return 489;
    }

    return 0;
}

/* ── R2-B：假关闭钩子（纯 CPU，零 Vk 引用）───────────────────────────────────
 *
 * 阶段调用顺序用单字母记录：
 *   A=StopAdmissions P=StopProducers R=ResolveRecorded S=SampleResidual
 *   D=DrainSubmitted Q=Quiesce T=RetireResources N=DestroyDependents X=DestroyDevice
 */
class FakeCloseHooks:public IDeviceCloseHooks
{
public:

    // 可编程故障开关
    bool fail_stop_admissions    = false;
    bool fail_stop_producers     = false;
    bool fail_resolve_recorded   = false;
    bool fail_retire_resources   = false;
    bool fail_close_domains      = false;   ///< R3-E：清域阶段拒绝
    bool fail_drain_use_index    = false;   ///< 索引仍有访问租约（应报告可重试 Blocked）
    bool fail_drain_submit_admissions = false; ///< CPU 提交窗口仍在飞
    bool fail_seal_use_index     = false;   ///< 退休期管理访问仍未排空
    bool fail_destroy_dependents = false;
    bool fail_destroy_device     = false;
    bool silent_fail             = false;   ///< 失败时不填 reason（测状态机补默认值）

    uint32_t drain_fail_times     = 0u;     ///< 前 N 次 DrainSubmitted 返回 false
    bool     drain_ok_but_blocked = false;  ///< 退休返回成功但证据仍阻塞（闸门必须拦住）
    bool     device_lost          = false;
    bool     lost_after_drain     = false;  ///< 过闸后才显现丢失（仍不得进静默点）

    ShutdownBlockage residual;              ///< SampleResidual 回填的证据
    ResourceCloseBlockage resource_residual;        ///< R3-E：静默点前的资源占用
    ResourceCloseBlockage resource_residual_at_close;///< R3-E：清域阶段重新普查到的占用

    // 观测点
    uint32_t stop_admissions=0u, stop_producers=0u, resolve_recorded=0u;
    uint32_t drain=0u, quiesce=0u, retire=0u, close_domains=0u, drain_use_index=0u;
    uint32_t drain_submit_admissions=0u;
    uint32_t destroy_dependents=0u, destroy_device=0u, sample_residual=0u;
    bool     drain_ok_happened=false;
    AnsiString order;

    // R3-E：清域时刻的先后事实（用来证明「清域严格晚于回收、早于销毁」）
    uint32_t quiesce_seen_at_close_domains    = 0u;
    uint32_t retire_seen_at_close_domains     = 0u;
    uint32_t dependents_seen_at_close_domains = 0u;
    uint32_t destroy_seen_at_close_domains    = 0u;

    void Mark(const char *tag) { order = order + tag; order = order + ">"; }

    bool StopAdmissions(DeviceCloseReport &io) override
    {
        ++stop_admissions; Mark("A");
        if(fail_stop_admissions && !silent_fail) io.reason = "fake admissions refusal";
        return !fail_stop_admissions;
    }

    bool StopProducers(DeviceCloseReport &io) override
    {
        ++stop_producers; Mark("P");
        if(fail_stop_producers && !silent_fail) io.reason = "fake producers refusal";
        return !fail_stop_producers;
    }

    bool ResolveRecorded(DeviceCloseReport &io) override
    {
        ++resolve_recorded; Mark("R");
        if(fail_resolve_recorded && !silent_fail) io.reason = "fake resolve refusal";
        return !fail_resolve_recorded;
    }

    bool DrainSubmitted(const DeviceClosePolicy &policy,DeviceCloseReport &io) override
    {
        (void)policy;
        ++drain; Mark("D");

        if(drain > drain_fail_times)
        {
            // 退休推进本身成功；证据是否足够由闸门判定（drain_ok_but_blocked 用来验证
            // 「钩子自称完成但证据未清」时，闸门仍然拦住销毁）。
            drain_ok_happened = true;
            if(drain_ok_but_blocked) io.reason = "fake drain ok but evidence incomplete";
            return true;
        }

        if(!silent_fail) io.reason = "fake drain refusal";
        return false;
    }

    bool DrainSubmitAdmissions(const DeviceClosePolicy &,DeviceCloseReport &io) override
    {
        ++drain_submit_admissions;
        if(fail_drain_submit_admissions)
        {
            io.reason = "fake CPU submitter still in flight";
            return false;
        }
        return true;
    }

    bool Quiesce(DeviceCloseReport &io) override
    {
        ++quiesce; Mark("Q");
        (void)io;
        return true;
    }

    bool RetireResources(DeviceCloseReport &io) override
    {
        ++retire; Mark("T");
        if(fail_retire_resources && !silent_fail) io.reason = "fake retire refusal";
        return !fail_retire_resources;
    }

    bool CloseDomains(DeviceCloseReport &io) override
    {
        ++close_domains; Mark("C");

        quiesce_seen_at_close_domains    = quiesce;
        retire_seen_at_close_domains     = retire;
        dependents_seen_at_close_domains = destroy_dependents;
        destroy_seen_at_close_domains    = destroy_device;

        // 清域阶段重新普查（真实实现同样会重采一次）。
        io.resource_blockage = resource_residual_at_close;

        if(fail_close_domains)
        {
            if(!silent_fail) io.reason = "fake domain close refusal";
            return false;
        }

        // 用生产侧同一个纯函数裁决，避免测试里另写一套判定。
        const DomainCloseVerdict verdict =
            EvaluateDomainClose(io.resource_blockage,/*quiesce_proven=*/true,IsDeviceLost());
        if(verdict.can_close)
            return true;

        io.device_lost = verdict.device_lost;
        if(!silent_fail) io.reason = verdict.reason;
        return false;
    }

    bool SealUseIndex(const DeviceClosePolicy &,DeviceCloseReport &io) override
    {
        Mark("K");

        if(!fail_seal_use_index)
            return true;

        io.use_index_leases = 1u;
        if(!silent_fail) io.reason = "fake retirement seal refusal";
        return false;
    }

    bool DrainUseIndex(const DeviceClosePolicy &policy,DeviceCloseReport &io) override
    {
        (void)policy;
        ++drain_use_index; Mark("I");

        if(!fail_drain_use_index)
            return true;

        io.use_index_leases = 1u;
        if(!silent_fail) io.reason = "fake use-index drain refusal";
        return false;
    }

    bool DestroyDependents(DeviceCloseReport &io) override
    {
        ++destroy_dependents; Mark("N");
        if(fail_destroy_dependents && !silent_fail) io.reason = "fake dependents refusal";
        return !fail_destroy_dependents;
    }

    bool DestroyDevice(DeviceCloseReport &io) override
    {
        ++destroy_device; Mark("X");
        if(fail_destroy_device && !silent_fail) io.reason = "fake device destroy refusal";
        return !fail_destroy_device;
    }

    bool IsDeviceLost() const override
    {
        return device_lost || (lost_after_drain && drain_ok_happened);
    }

    void SampleResidual(DeviceCloseReport &io) const override
    {
        const_cast<FakeCloseHooks*>(this)->Mark("S");
        ++const_cast<FakeCloseHooks*>(this)->sample_residual;
        io.blockage      = residual;
        io.resource_blockage = resource_residual;
        io.records_left  = residual.unproven_submitted + residual.unresolved_reserved
                         + residual.device_lost_records;
        io.leases_left   = residual.outstanding_leases;
        io.rings_left    = 1u;
        io.domains_left  = 1u;
        io.untracked_ops = 0ull;
    }
};

/* 19：权威次序全通过（§3.1 顺序 + 一次调用一次 + 审计字段完整）。rc 391-405 */
static int ScenarioCloseHappyPath()
{
    DeviceClosePolicy policy;
    policy.drain_attempts = 2u;
    policy.retry_sleep_us = 0ull;

    FakeCloseHooks hooks;
    DeviceCloseReport report;
    report.device_identity = kDevGen;

    const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);

    if(!Check(status==DeviceCloseStatus::Closed,"全通过必须得到 Closed"))
        return 391;
    if(!Check(report.IsTerminalSuccess(),"Closed 必须是终态成功"))
        return 392;
    if(!Check(report.status==status,"报告内状态与返回值一致"))
        return 393;
    if(!Check(report.stage==DeviceCloseStage::DestroyDevice,"终态停在最后阶段"))
        return 394;
    if(!Check(report.device_lost==false,"未丢失场景不得置丢失位"))
        return 395;
    if(!Check(report.attempts==1u,"首次退休尝试即成功"))
        return 396;
    if(!Check(hooks.order==AnsiString("A>P>R>S>D>S>Q>I>T>C>K>N>X>"),"阶段次序必须严格等于权威次序"))
        return 397;
    if(!Check(hooks.quiesce==1u && hooks.retire==1u && hooks.destroy_dependents==1u
              && hooks.destroy_device==1u,"每阶段恰好执行一次，不得重复"))
        return 398;
    if(!Check(hooks.sample_residual==2u,"闸门判定前后各采样一次证据"))
        return 399;
    if(!Check(report.reason==AnsiString("closed"),"无故障关闭应有明确 reason"))
        return 400;

    const AnsiString line = report.ToString();
    if(!Check(line.Contains("status=Closed"),"ToString 必须打印状态"))
        return 401;
    if(!Check(line.Contains("stage=DestroyDevice")
              && line.Contains(AnsiString("stage=") + AnsiString(DeviceCloseStageName(report.stage))),
              "ToString 必须打印阶段名"))
        return 402;
    if(!Check(line.Contains("identity="),"ToString 必须打印设备代际"))
        return 403;
    if(!Check(line.Contains("lost=0") && line.Contains("attempts=1"),"ToString 必须打印丢失位与尝试数"))
        return 404;

    // 无状态性：同一钩子集重跑一次仍得到同一终态（重入由调用方缓存报告实现）。
    DeviceCloseReport again;
    if(!Check(RunDeviceCloseStateMachine(hooks,policy,again)==DeviceCloseStatus::Closed,
              "仲裁本身无状态，重复运行结论稳定"))
        return 405;

    return 0;
}

/* 20：Blocked 与「重试后成功」；闸门未过时禁止任何销毁（§3.3-3）。rc 406-418 */
static int ScenarioCloseBlockedAndRetry()
{
    DeviceClosePolicy policy;
    policy.drain_attempts = 3u;
    policy.retry_sleep_us = 0ull;

    /* 20a：预算耗尽 -> Blocked，静默点与销毁一次都不许发生 */
    {
        FakeCloseHooks hooks;
        hooks.drain_fail_times = 99u;
        hooks.residual.unproven_submitted = 2u;

        DeviceCloseReport report;
        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(status==DeviceCloseStatus::Blocked,"退休预算耗尽必须 Blocked 而非 Error"))
            return 406;
        if(!Check(hooks.quiesce==0u,"Blocked 后禁止进入唯一静默点"))
            return 407;
        if(!Check(hooks.destroy_dependents==0u && hooks.destroy_device==0u,
                  "Blocked 后禁止任何销毁（依赖树必须存活）"))
            return 408;
        if(!Check(report.attempts==policy.drain_attempts,"报告需记录实际尝试次数"))
            return 409;
        if(!Check(report.stage==DeviceCloseStage::DrainSubmitted,"停在 DrainSubmitted 阶段"))
            return 410;
        if(!Check(report.blockage.unproven_submitted==2u,"阻塞证据必须原样上报"))
            return 411;
        if(!Check(report.reason.Contains("fake drain refusal"),"reason 必须保留钩子给出的原因"))
            return 412;
        if(!Check(hooks.order==AnsiString("A>P>R>S>D>S>D>S>D>S>"),"Blocked 路径次序固定"))
            return 413;
    }

    /* 20b：第 2 次尝试成功 -> Closed，attempts 记账准确 */
    {
        FakeCloseHooks hooks;
        hooks.drain_fail_times = 1u;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Closed,
                  "重试成功后必须关闭"))
            return 414;
        if(!Check(report.attempts==2u && hooks.drain==2u,"成功时的尝试数应为 2"))
            return 415;
        if(!Check(hooks.order==AnsiString("A>P>R>S>D>S>D>S>Q>I>T>C>K>N>X>"),"重试后次序仍严格"))
            return 416;
    }

    /* 20c：钩子自称退休完成但证据仍阻塞 -> 闸门拦住，禁止销毁 */
    {
        FakeCloseHooks hooks;
        hooks.drain_ok_but_blocked = true;
        hooks.residual.outstanding_leases = 1u;

        DeviceCloseReport report;
        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(status==DeviceCloseStatus::Blocked,"证据未清时即便 DrainSubmitted 返回真也要 Blocked"))
            return 417;
        if(!Check(hooks.destroy_device==0u && hooks.quiesce==0u,"闸门未过不得销毁或静默"))
            return 418;
    }

    return 0;
}

/* 21：设备丢失终态出口（O1=leak_and_report 的唯一例外路径）。rc 419-430 */
static int ScenarioCloseDeviceLostFinalize()
{
    DeviceClosePolicy policy;
    policy.drain_attempts = 2u;
    policy.retry_sleep_us = 0ull;

    /* 21a：丢失 -> 跳过静默点，显式销毁依赖与设备 */
    {
        FakeCloseHooks hooks;
        hooks.device_lost = true;

        DeviceCloseReport report;
        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(status==DeviceCloseStatus::DeviceLostFinalized,"丢失场景走终态出口"))
            return 419;
        if(!Check(report.IsTerminalSuccess(),"终态出口算成功"))
            return 420;
        if(!Check(report.device_lost==true,"报告必须带上丢失事实"))
            return 421;
        if(!Check(hooks.quiesce==0u,"丢失后绝不等待不可能的完成证明"))
            return 422;
        if(!Check(hooks.drain==0u,"丢失证据优先于继续重试"))
            return 423;
        if(!Check(hooks.destroy_dependents==1u && hooks.destroy_device==1u,
                  "终态出口必须销毁依赖再销毁设备"))
            return 424;
        if(!Check(hooks.drain_use_index==1u,
                  "终态出口必须先排空 CPU 侧用途索引，再拆依赖"))
            return 424;
        if(!Check(hooks.order==AnsiString("A>P>R>S>A>I>T>K>N>X>"),
                  "丢失出口必须排空 CPU 提交者、退休资源、封门后再销毁"))
            return 425;
    }

    /* 21b：finalize_on_device_lost=false -> 只上报，不销毁 */
    {
        DeviceClosePolicy refuse;
        refuse.drain_attempts = 2u;
        refuse.retry_sleep_us = 0ull;
        refuse.finalize_on_device_lost = false;

        FakeCloseHooks hooks;
        hooks.device_lost = true;

        DeviceCloseReport report;
        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,refuse,report);

        if(!Check(status==DeviceCloseStatus::Error,"宿主拒绝终态拆除时只能是 Error"))
            return 426;
        if(!Check(report.device_lost==true,"仍需记录丢失事实"))
            return 427;
        if(!Check(hooks.destroy_dependents==0u && hooks.destroy_device==0u,
                  "拒绝终态拆除时不得销毁任何东西"))
            return 428;
        if(!Check(report.reason.Contains("finalize_on_device_lost=false"),
                  "reason 必须写明为何没走终态出口"))
            return 429;
    }

    /* 21c：过闸后才显现丢失 -> 仍不得进入静默点 */
    {
        FakeCloseHooks hooks;
        hooks.lost_after_drain = true;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::DeviceLostFinalized,
                  "过闸后发现丢失也要改走终态出口"))
            return 430;
    }

    /* 21d：设备丢失仍必须排空 CPU 提交窗口；超时保留后可重试。 */
    {
        FakeCloseHooks hooks;
        hooks.device_lost = true;
        hooks.fail_drain_submit_admissions = true;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Blocked,
                  "丢失设备仍有 CPU 提交者时必须 Blocked"))
            return 431;
        if(!Check(hooks.drain_submit_admissions==1u && hooks.drain_use_index==0u
                  && hooks.destroy_dependents==0u && hooks.destroy_device==0u,
                  "CPU 提交窗口未排空时不得推进索引或销毁"))
            return 432;

        hooks.fail_drain_submit_admissions = false;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::DeviceLostFinalized,
                  "CPU 提交者退出后重试必须完成丢失终态"))
            return 433;
        if(!Check(hooks.drain_submit_admissions==2u && hooks.destroy_dependents==1u
                  && hooks.destroy_device==1u,
                  "重试重新排空 CPU 提交窗口后才能销毁"))
            return 434;
    }

    /* 21d：设备丢失但 CPU 索引用户未退出 -> Blocked，保留上下文，不得先拆依赖 */
    {
        FakeCloseHooks hooks;
        hooks.device_lost          = true;
        hooks.fail_drain_use_index = true;

        DeviceCloseReport report;
        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(status==DeviceCloseStatus::Blocked,
                  "丢失且索引未排空时必须 Blocked，而不是终态成功"))
            return 431;
        if(!Check(report.device_lost && report.stage==DeviceCloseStage::DrainUseIndex,
                  "必须记录丢失事实与真正阻塞的阶段"))
            return 432;
        if(!Check(hooks.destroy_dependents==0u && hooks.destroy_device==0u,
                  "索引未排空时终态出口不得部分拆除"))
            return 433;
        if(!Check(report.reason.Contains("context retained"),
                  "必须明确写出上下文被保留"))
            return 434;
    }

    /* 21e：依赖拆除失败 -> DeviceLostLeaked，不拆设备、不报终态成功 */
    {
        FakeCloseHooks hooks;
        hooks.device_lost            = true;
        hooks.fail_destroy_dependents = true;

        DeviceCloseReport report;
        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(status==DeviceCloseStatus::DeviceLostLeaked,
                  "依赖拆除失败必须报告 DeviceLostLeaked"))
            return 435;
        if(!Check(!report.IsTerminalSuccess(),
                  "DeviceLostLeaked 不得算终态成功"))
            return 436;
        if(!Check(hooks.destroy_dependents==1u && hooks.destroy_device==0u,
                  "依赖没拆完不得继续拆设备"))
            return 437;
        if(!Check(!report.reason.IsEmpty(),"DeviceLostLeaked 必须有原因"))
            return 438;
    }

    return 0;
}

/* 22：逐阶段 Error 的可追溯性（§4.6：Blocked/Error 必带非空 reason）。rc 431-439 */
static int ScenarioCloseStageErrorAudit()
{
    DeviceClosePolicy policy;
    policy.drain_attempts = 1u;
    policy.retry_sleep_us = 0ull;

    struct Case { int which; DeviceCloseStage stage; };
    const Case cases[] =
    {
        { 0, DeviceCloseStage::StopAdmissions   },
        { 1, DeviceCloseStage::StopProducers    },
        { 2, DeviceCloseStage::ResolveRecorded  },
        { 3, DeviceCloseStage::RetireResources  },
        { 4, DeviceCloseStage::DestroyDependents},
    };

    for(const Case &c:cases)
    {
        FakeCloseHooks hooks;
        switch(c.which)
        {
            case 0: hooks.fail_stop_admissions     = true; break;
            case 1: hooks.fail_stop_producers      = true; break;
            case 2: hooks.fail_resolve_recorded    = true; break;
            case 3: hooks.fail_retire_resources    = true; break;
            default:hooks.fail_destroy_dependents  = true; break;
        }

        DeviceCloseReport report;
        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);

        // 一个用例一个退出码：失败阶段各自的判定合并断言。
        if(!Check(status==DeviceCloseStatus::Error
                  && report.stage==c.stage
                  && !report.reason.IsEmpty()
                  && hooks.destroy_device==0u
                  && report.ToString().Contains("status=Error"),
                  "阶段失败必须：Error + 停在真正失败的阶段 + 带可追溯 reason + 绝不销毁 VkDevice"))
            return 431+c.which;
    }

    /* 22b：钩子不填 reason 时，状态机必须补默认值 */
    {
        FakeCloseHooks hooks;
        hooks.fail_stop_producers = true;
        hooks.silent_fail         = true;

        DeviceCloseReport report;
        RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(!report.reason.IsEmpty(),"钩子留空时状态机必须补 reason"))
            return 437;
        if(!Check(report.reason.Contains("StopProducers"),"补的 reason 至少指明阶段"))
            return 438;
    }

    /* 22c：DestroyDevice 自身失败 -> Error，且不会被静默吞掉 */
    {
        FakeCloseHooks hooks;
        hooks.fail_destroy_device = true;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Error,
                  "设备销毁失败必须 Error 上报"))
            return 439;
        if(!Check(report.stage==DeviceCloseStage::DestroyDevice,"停在 DestroyDevice 阶段"))
            return 439;
    }

    return 0;
}

/* ── R2-C：依赖树退休裁决 / 准入闸门 / 贡献者关闭契约 ───────────────────────── */

/* 23：EvaluateDeviceRetire 六条判定规则逐条固定。rc 441-449 */
static int ScenarioRetireVerdictRules()
{
    ShutdownBlockage clean;

    // 规则 1：无设备 —— 没有对象可退休，vacuous 通过
    {
        ShutdownBlockage busy; busy.unproven_submitted=3u;
        const DeviceRetireVerdict v=EvaluateDeviceRetire(busy,false,true,false,false);
        if(!Check(v.can_retire&&v.vacuous,"无设备必须判为可退休（vacuous）"))
            return 441;
        if(!Check(v.status==DeviceCloseStatus::Closed,"无设备的状态仍是 Closed"))
            return 441;
    }

    // 规则 2：有设备无 tracker —— 不存在可证明的在飞工作
    {
        ShutdownBlockage busy; busy.outstanding_leases=2u;
        const DeviceRetireVerdict v=EvaluateDeviceRetire(busy,true,false,false,false);
        if(!Check(v.can_retire&&v.vacuous,"无 tracker 必须判为可退休（vacuous）"))
            return 442;
        if(!Check(v.reason.Contains("tracker"),"无 tracker 的裁决要说明理由"))
            return 442;
    }

    // 规则 3：设备丢失 —— 不退休、整树保活、终态 DeviceLostFinalized
    {
        ShutdownBlockage lost; lost.device_lost_records=5u;
        const DeviceRetireVerdict v=EvaluateDeviceRetire(lost,true,true,true,false);
        if(!Check(!v.can_retire&&v.device_lost,"丢失设备必须拒绝退休并保活"))
            return 443;
        if(!Check(v.status==DeviceCloseStatus::DeviceLostFinalized,"丢失走终态出口"))
            return 443;
        if(!Check(v.reason.Contains("retained"),"上报里要写明「已保活」"))
            return 443;
    }

    // 规则 3 优先级：即使已静默，丢失仍然压过「可退休」
    {
        const DeviceRetireVerdict v=EvaluateDeviceRetire(ShutdownBlockage(),true,true,true,true);
        if(!Check(!v.can_retire&&v.device_lost,"设备丢失优先于静默证据"))
            return 444;
    }

    // 规则 4：唯一静默点已越过 —— 可退休（否则设备 RetireResources 阶段再采样必死锁）
    {
        ShutdownBlockage busy; busy.unproven_submitted=1u;
        const DeviceRetireVerdict v=EvaluateDeviceRetire(busy,true,true,false,true);
        if(!Check(v.can_retire&&!v.vacuous,"静默已证明即可退休"))
            return 445;
        if(!Check(v.reason.Contains("quiesced"),"静默裁决要写明依据"))
            return 445;
    }

    // 规则 5：tracker 证据干净 —— 无异议通过（reason 必须为空）
    {
        const DeviceRetireVerdict v=EvaluateDeviceRetire(clean,true,true,false,false);
        if(!Check(v.can_retire&&v.reason.IsEmpty(),"证据干净时不得留下异议"))
            return 446;
    }

    // 规则 6：证据未清 —— Blocked，blockage 原样带出，一个对象都不许销毁
    {
        ShutdownBlockage busy;
        busy.unproven_submitted=2u; busy.unresolved_reserved=1u; busy.outstanding_leases=4u;
        const DeviceRetireVerdict v=EvaluateDeviceRetire(busy,true,true,false,false);
        if(!Check(!v.can_retire&&v.status==DeviceCloseStatus::Blocked,"证据未清必须 Blocked"))
            return 447;
        if(!Check(v.blockage.unproven_submitted==2u&&v.blockage.outstanding_leases==4u,
                  "blockage 必须原样带出，不得被抹平"))
            return 447;
        if(!Check(v.reason.Contains("unproven"),"Blocked 理由必须含计数"))
            return 447;
    }

    // 只有 device_lost 记录不阻塞退休（终态出口口径，与 tracker 一致）
    {
        ShutdownBlockage only_lost; only_lost.device_lost_records=7u;
        const DeviceRetireVerdict v=EvaluateDeviceRetire(only_lost,true,true,false,false);
        if(!Check(v.can_retire,"仅 device_lost 记录不应阻止退休"))
            return 448;
    }

    return 0;
}

/* 修1.2：闸门字段原子化后，并发记账必须精确（普通 bool/uint32_t 是数据竞争）。 */
constexpr int kGateRefusalRounds=2000;

class GateRefusalWorker:public hgl::Thread
{
    ::hgl::render::AssetAdmissionGate &gate_ref;

public:
    explicit GateRefusalWorker(::hgl::render::AssetAdmissionGate &g):gate_ref(g) {}

    bool Execute() override
    {
        for(int i=0;i<kGateRefusalRounds;++i)
            gate_ref.NoteRetireRefusal("GeometryAsset::OnUnloadPayload");

        return false;
    }
};

/* 24：::hgl::render::AssetAdmissionGate —— 幂等关闸、分桶计数、刷屏抑制。rc 451-458 */
static int ScenarioAdmissionGate()
{
    ::hgl::render::AssetAdmissionGate gate;

    if(!Check(gate.AreAdmissionsOpen()&&gate.IsGPURetireOpen(),"新闸门默认全开（独立使用行为不变）"))
        return 451;
    if(!Check(gate.AdmissionsAllowed("CreateTexture2D"),"全开时准入必须放行"))
        return 451;
    if(!Check(gate.GetRefusedAdmissionCount()==0u&&gate.GetRefusedRetirementCount()==0u,
              "放行不得计数"))
        return 451;

    // 关准入、暂不开放退休：任何新建都必须被拒绝并计数
    gate.CloseAdmissions(false);
    if(!Check(!gate.AreAdmissionsOpen()&&!gate.IsGPURetireOpen(),"关闸后两位都应关闭"))
        return 452;
    if(!Check(!gate.AdmissionsAllowed("GetOrLoad"),"关闸后准入必须拒绝"))
        return 452;
    if(!Check(!gate.RefuseAdmission("LoadTexture2DAsync"),"显式拒绝入口返回 false"))
        return 452;
    if(!Check(gate.GetRefusedAdmissionCount()==2u,"两次准入拒绝都要被记账"))
        return 452;

    // 幂等：重复关闸不改变状态、不产生新计数
    gate.CloseAdmissions(false);
    if(!Check(gate.GetRefusedAdmissionCount()==2u,"重复 CloseAdmissions 必须幂等"))
        return 453;

    // 退休位单独开放（准入不回开）
    gate.SetGPURetireOpen(true);
    if(!Check(gate.IsGPURetireOpen()&&!gate.AreAdmissionsOpen(),"退休位单独放开不得回开准入"))
        return 454;

    // 退休关闭时的记账只进退休桶，不污染准入计数
    gate.SetGPURetireOpen(false);
    const uint32_t admissions_before=gate.GetRefusedAdmissionCount();
    if(!Check(!gate.RetireAllowed("GeometryAssetRegistry::Clear"),"退休未开放必须拒绝"))
        return 455;
    if(!Check(gate.GetRefusedRetirementCount()==1u&&
              gate.GetRefusedAdmissionCount()==admissions_before,
              "退休拒绝不得计入准入拒绝"))
        return 455;

    // 逐帧重访：计数累计（可审计），但不会因计数而丢失事实
    for(int i=0;i<4;++i)
        (void)gate.RetireAllowed("GeometryAsset::OnUnloadPayload");
    if(!Check(gate.GetRefusedRetirementCount()==5u,"每次退休拒绝都必须记账"))
        return 456;

    // NoteRetireRefusal：只告警一次的记账版本，同样累计
    gate.NoteRetireRefusal("PrimitiveAssetRegistry::Clear");
    if(!Check(gate.GetRefusedRetirementCount()==6u,"NoteRetireRefusal 必须累计计数"))
        return 457;

    // 退休开放后不再拒绝，且计数不再增长
    gate.SetGPURetireOpen(true);
    if(!Check(gate.RetireAllowed("MaterialDataBlockRegistry::Clear"),"退休开放时必须放行"))
        return 458;
    if(!Check(gate.GetRefusedRetirementCount()==6u,"放行不得新增计数"))
        return 458;

    // 修1.2：字段已原子化 —— 并发记账一次都不能丢，闸位读出来也不能是撕裂值。
    {
        ::hgl::render::AssetAdmissionGate shared;
        shared.CloseAdmissions(false);

        GateRefusalWorker w0(shared), w1(shared), w2(shared), w3(shared);

        if(!Check(w0.Start()&&w1.Start()&&w2.Start()&&w3.Start(),"记账线程必须能启动"))
            return 459;
        if(!Check(w0.Join(60.0)&&w1.Join(60.0)&&w2.Join(60.0)&&w3.Join(60.0),"记账线程必须在超时前结束"))
            return 459;
        if(!Check(shared.GetRefusedRetirementCount()==(uint32_t)(4*kGateRefusalRounds),
                  "并发 NoteRetireRefusal 的计数必须精确（普通计数器会丢）"))
            return 460;
        if(!Check(!shared.AreAdmissionsOpen()&&!shared.IsGPURetireOpen(),"并发读闸位不得读到回开的状态"))
            return 461;
    }

    return 0;
}

/**
 * 修2.6：AbandonSubmission 只处置「仍为 Reserved 且槽位一致」的记录。
 *
 * 旧回退扫描按 submit_serial 命中就改判，会把**在飞**（Submitted）提交写成 Abandoned
 * ⇒ CanClose 误判放行、fence 可能在 pending 时被销毁；槽位对不上的陈旧调用同样误伤他记录。
 * 当前所有调用点都传刚预留的 (serial,slot)，属潜在缺陷，此处把契约钉住。
 */
static int ScenarioAbandonScope()
{
    /* 2.6a：在飞记录不得被回退扫描改判 */
    {
        SubmissionTracker tracker(kDevGen);

        if(!Check(tracker.RegisterRing(441,MakeQueue(5),4),"注册环 441 必须成功"))
            return 490;

        uint64_t serial=0;
        uint32_t slot=0;
        GpuSubmissionToken tok;

        if(!Check(tracker.ReserveSubmission(441,&serial,&slot),"环 441 预留必须成功"))
            return 491;
        if(!Check(tracker.CommitSubmission(441,serial,slot,&tok),"环 441 提交必须成功"))
            return 492;

        ShutdownBlockage blockage;

        if(!Check(!tracker.CanClose(&blockage),"未证明的在飞提交必须阻塞关闭"))
            return 493;
        if(!Check(blockage.unproven_submitted==1u,"应上报 1 条未证明提交"))
            return 494;

        // Commit 已清零 reserved_serial ⇒ 本次调用只会走回退扫描。
        tracker.AbandonSubmission(441,serial,slot);

        if(!Check(!tracker.CanClose(&blockage),"回退扫描不得把在飞提交当作已处置"))
            return 495;
        if(!Check(blockage.unproven_submitted==1u && blockage.unresolved_reserved==0u,
                  "在飞提交仍须计为未证明，且不得凭空多出未绑定预留"))
            return 496;
        if(!Check(tracker.QueryToken(tok)==SubmissionQueryResult::Pending,
                  "被误改判的记录会立刻失去 Pending 语义"))
            return 497;
    }

    /* 2.6b：槽位不一致的调用不改判；随后正确调用仍能处置 */
    {
        SubmissionTracker tracker(kDevGen);

        if(!Check(tracker.RegisterRing(442,MakeQueue(6),4),"注册环 442 必须成功"))
            return 498;

        uint64_t serial=0;
        uint32_t slot=0;

        if(!Check(tracker.ReserveSubmission(442,&serial,&slot),"环 442 预留必须成功"))
            return 499;

        tracker.AbandonSubmission(442,serial,(slot+1u)%4u);

        ShutdownBlockage blockage;

        if(!Check(!tracker.CanClose(&blockage),"槽位不一致时不得误处置在途预留"))
            return 500;
        if(!Check(blockage.unresolved_reserved==1u,"未绑定预留必须仍在账"))
            return 501;

        tracker.AbandonSubmission(442,serial,slot);

        if(!Check(tracker.CanClose(&blockage) && blockage.unresolved_reserved==0u,
                  "正确槽位的 Abandon 仍必须完成处置"))
            return 502;
    }

    /* 修1.3：closed 只能在锁内读；关闭后一律拒绝新租约 */
    {
        SubmissionTracker tracker(kDevGen);

        if(!Check(tracker.RegisterRing(443,MakeQueue(7),4),"注册环 443 必须成功"))
            return 503;

        GpuSubmissionToken tok;

        if(!Check(SubmitOnce(tracker,443,&tok),"环 443 提交必须成功"))
            return 504;

        SubmissionEvidence ev;

        if(!Check(tracker.AcquireEvidence(tok,&ev),"未关闭时应能取得租约"))
            return 505;

        ev.Release();
        tracker.BeginShutdown();

        if(!Check(!tracker.AcquireEvidence(tok,&ev),"已关闭的 tracker 不得再发放租约"))
            return 506;
    }

    return 0;
}

/* ── R5-a：GPU 静默水位线 GetProvenCompletedSerial ──────────────────────── */

static int ScenarioProvenCompletedSerial()
{
    /* A：未注册环与空环都不声称任何完成事实 */
    {
        SubmissionTracker tracker(kDevGen);

        if(!Check(tracker.GetProvenCompletedSerial(999)==0ull,"未注册环必须返回 0"))
            return 510;

        if(!Check(tracker.RegisterRing(451,MakeQueue(11),4),"注册环 451 必须成功"))
            return 511;

        if(!Check(tracker.GetProvenCompletedSerial(451)==0ull,"空环水位线必须为 0"))
            return 512;
    }

    /* B：只有已证明（探针落定）的记录才推进；未证明记录截断连续前缀 */
    {
        SubmissionTracker tracker(kDevGen);
        FakeProbe probe;

        probe.mode=FakeProbe::Mode::AllPending;
        tracker.SetProbe(&probe);

        if(!Check(tracker.RegisterRing(452,MakeQueue(12),8),"注册环 452 必须成功"))
            return 513;

        GpuSubmissionToken tok;

        if(!Check(SubmitOnce(tracker,452,&tok),"环 452 首次提交必须成功"))
            return 514;

        if(!Check(tracker.GetProvenCompletedSerial(452)==0ull,"未证明的在飞提交不得推进水位线"))
            return 515;

        probe.mode=FakeProbe::Mode::AllComplete;

        if(!Check(tracker.ResolveSubmittedRecords()==1u,"首轮应解析掉 1 条记录"))
            return 516;

        if(!Check(tracker.GetProvenCompletedSerial(452)==1ull,"已证明完成必须推进到 serial=1"))
            return 517;

        // 大环（fence_count=8）排除槽位复用证明的干扰：新提交只能靠探针落定。
        probe.mode=FakeProbe::Mode::AllPending;

        if(!Check(SubmitOnce(tracker,452,&tok),"环 452 第二次提交必须成功"))
            return 518;
        if(!Check(SubmitOnce(tracker,452,&tok),"环 452 第三次提交必须成功"))
            return 519;

        if(!Check(tracker.GetProvenCompletedSerial(452)==1ull,"前缀后的未证明记录必须截断水位线"))
            return 520;

        probe.mode=FakeProbe::Mode::CompleteBelow;
        probe.complete_below=4ull;

        if(!Check(tracker.ResolveSubmittedRecords()==2u,"应解析掉 serial 2、3"))
            return 521;

        if(!Check(tracker.GetProvenCompletedSerial(452)==3ull,"全部证明后水位线等于提交总数"))
            return 522;
    }

    /* C：无探针时靠「槽位被后续提交绕过」证明推进，且只推进连续前缀 */
    {
        SubmissionTracker tracker(kDevGen);

        if(!Check(tracker.RegisterRing(453,MakeQueue(13),2),"注册环 453 必须成功"))
            return 523;

        GpuSubmissionToken tok;

        for(int i=0;i<3;++i)
        {
            if(!Check(SubmitOnce(tracker,453,&tok),"环 453 提交必须成功"))
                return 524;
        }

        // submit_count=3：serial1 绕过 2 槽（>=fence_count）可证明，serial2 仅 1 槽不可证明。
        if(!Check(tracker.GetProvenCompletedSerial(453)==1ull,"环复用证明只推进到连续前缀末尾"))
            return 525;

        if(!Check(SubmitOnce(tracker,453,&tok),"环 453 第四次提交必须成功"))
            return 526;

        if(!Check(tracker.GetProvenCompletedSerial(453)==2ull,"再多一次提交应放行 serial2"))
            return 527;
    }

    /* D：被放弃记录的 serial 会被后续提交复用，不得据其推进水位线 */
    {
        SubmissionTracker tracker(kDevGen);
        FakeProbe probe;

        probe.mode=FakeProbe::Mode::AllPending;
        tracker.SetProbe(&probe);

        if(!Check(tracker.RegisterRing(454,MakeQueue(14),8),"注册环 454 必须成功"))
            return 528;

        uint64_t serial=0;
        uint32_t slot=0;
        GpuSubmissionToken tok;

        if(!Check(tracker.ReserveSubmission(454,&serial,&slot),"环 454 预留必须成功"))
            return 529;

        tracker.AbandonSubmission(454,serial,slot);

        if(!Check(tracker.GetProvenCompletedSerial(454)==0ull,"仅有放弃记录时水位线仍为 0"))
            return 530;

        // 复用同一 serial 的真实提交：账本里同时存在 1:Abandoned 与 1:Submitted。
        if(!Check(SubmitOnce(tracker,454,&tok),"环 454 复用 serial 提交必须成功"))
            return 531;

        if(!Check(tok.submit_serial==serial,"复用后 serial 应与被放弃记录相同"))
            return 532;

        if(!Check(tracker.GetProvenCompletedSerial(454)==0ull,
                  "未证明的真实提交不得被同序号的放弃记录顶替"))
            return 533;

        probe.mode=FakeProbe::Mode::AllComplete;

        if(!Check(tracker.ResolveSubmittedRecords()==1u,"应解析掉复用后的记录"))
            return 534;

        if(!Check(tracker.GetProvenCompletedSerial(454)==1ull,"证明落定后应推进到 serial=1"))
            return 535;
    }

    /* E：设备丢失与关闭一律回到 0（不声称完成，交关闭仲裁处理） */
    {
        SubmissionTracker tracker(kDevGen);
        FakeProbe probe;

        probe.mode=FakeProbe::Mode::AllComplete;
        tracker.SetProbe(&probe);

        if(!Check(tracker.RegisterRing(455,MakeQueue(15),4),"注册环 455 必须成功"))
            return 536;
        if(!Check(tracker.RegisterRing(456,MakeQueue(16),4),"注册环 456 必须成功"))
            return 537;

        GpuSubmissionToken tok;

        if(!Check(SubmitOnce(tracker,455,&tok),"环 455 提交必须成功"))
            return 538;
        if(!Check(SubmitOnce(tracker,456,&tok),"环 456 提交必须成功"))
            return 539;

        if(!Check(tracker.ResolveSubmittedRecords()==2u,"两条记录都应解析完成"))
            return 540;
        if(!Check(tracker.GetProvenCompletedSerial(455)==1ull,"环 455 水位线应为 1"))
            return 541;

        tracker.MarkDeviceLost(455);

        if(!Check(tracker.GetProvenCompletedSerial(455)==0ull,"设备丢失环不得声称已完成"))
            return 542;
        if(!Check(tracker.GetProvenCompletedSerial(456)==1ull,"丢失判定不得波及其它环"))
            return 543;

        tracker.BeginShutdown();

        if(!Check(tracker.GetProvenCompletedSerial(456)==0ull,"关闭后一律返回 0"))
            return 544;
    }

    /* F：租约只阻塞账本回收，不得停滞水位线
       （否则一个长期持有证据的提交会让其后全部已完成提交永远无法回收 = 无限 pin） */
    {
        SubmissionTracker tracker(kDevGen);
        FakeProbe probe;

        probe.mode=FakeProbe::Mode::AllComplete;
        tracker.SetProbe(&probe);

        if(!Check(tracker.RegisterRing(457,MakeQueue(17),8),"注册环 457 必须成功"))
            return 545;

        GpuSubmissionToken tok;
        GpuSubmissionToken first;

        for(int i=0;i<3;++i)
        {
            if(!Check(SubmitOnce(tracker,457,&tok),"环 457 提交必须成功"))
                return 546;

            if(i==0)
                first=tok;
        }

        if(!Check(tracker.ResolveSubmittedRecords()==3u,"环 457 三条记录都应证明完成"))
            return 547;

        if(!Check(tracker.GetProvenCompletedSerial(457)==3ull,"环 457 水位线应为 3"))
            return 548;

        SubmissionEvidence hold;

        if(!Check(tracker.AcquireEvidence(first,&hold),"必须能对 serial=1 取得租约"))
            return 549;

        if(!Check(tracker.GetProvenCompletedSerial(457)==3ull,"持有租约不得停滞水位线"))
            return 550;

        if(!Check(!tracker.CanClose(nullptr),"租约未释放时不得允许关闭"))
            return 551;

        hold.Release();

        if(!Check(tracker.GetProvenCompletedSerial(457)==3ull,"释放租约后水位线保持不变"))
            return 552;
    }

    return 0;
}

/* 假贡献者：记录被反调的次数与次序（与 GraphicsContext 对设备所做的事同形）。 */
class BenchTreeContributor:public IDeviceCloseContributor
{
public:

    const char *name       ="BenchTree";
    bool        fail_stop  =false;
    bool        fail_retire=false;
    bool        silent     =false;
    uint32_t    stop_calls =0u;
    uint32_t    retire_calls=0u;
    AnsiString  order;

    void Mark(const char *tag) { order=order+tag; order=order+">"; }

    const char *CloseContributorName() const override { return name; }

    bool ContributorStopProducers(AnsiString &reason) override
    {
        ++stop_calls; Mark("p");
        if(fail_stop&&!silent) reason="bench producers not stopped";
        return !fail_stop;
    }

    bool ContributorRetireResources(AnsiString &reason) override
    {
        ++retire_calls; Mark("t");
        if(fail_retire&&!silent) reason="bench retire refused";
        return !fail_retire;
    }
};

/*
 * 贡献者驱动版假钩子：与 `Device::CloseStopProducers` /
 * `CloseRetireResources` 同一口径 —— 逐个反调在册贡献者，任一拒绝即整阶段失败，
 * reason 必须带上拒绝者的名字（否则 [CLOSE] 日志无法定位是哪棵树）。
 */
class ContributorCloseHooks:public FakeCloseHooks
{
public:

    IDeviceCloseContributor *trees[3]={nullptr,nullptr,nullptr};
    uint32_t                 tree_count=0u;

    /// 模拟生产实现：成功退休的贡献者被摘除，重试不得再次退休。
    bool                     retire_once=false;
    bool                     retired[3]={false,false,false};

    void Add(IDeviceCloseContributor *c) { if(tree_count<3u) trees[tree_count++]=c; }

    bool StopProducers(DeviceCloseReport &io) override
    {
        ++stop_producers; Mark("P");

        for(uint32_t i=0u;i<tree_count;++i)
        {
            AnsiString reason;
            if(trees[i]->ContributorStopProducers(reason)) continue;

            if(reason.IsEmpty()) reason="contributor refused without reason";
            io.reason=AnsiString(trees[i]->CloseContributorName())+AnsiString(": ")+reason;
            return false;
        }

        return true;
    }

    bool RetireResources(DeviceCloseReport &io) override
    {
        ++retire; Mark("T");

        for(uint32_t i=0u;i<tree_count;++i)
        {
            if(retire_once && retired[i])
                continue;

            AnsiString reason;
            if(trees[i]->ContributorRetireResources(reason))
            {
                if(retire_once)
                    retired[i]=true;
                continue;
            }

            if(reason.IsEmpty()) reason="contributor refused without reason";
            io.reason=AnsiString(trees[i]->CloseContributorName())+AnsiString(": ")+reason;
            return false;
        }

        return true;
    }
};

/* 25：贡献者关闭契约（次序 / 拒绝传播 / Blocked 后不销毁依赖）。rc 461-468 */
static int ScenarioContributorCloseContract()
{
    DeviceClosePolicy policy;
    policy.drain_attempts=2u;
    policy.retry_sleep_us=0ull;

    /* 461-463：全通过 —— 每棵树都被停一次、退休一次，且退休晚于停生产者 */
    {
        ContributorCloseHooks hooks;
        BenchTreeContributor  a,b;
        a.name="TreeA"; b.name="TreeB";
        hooks.Add(&a); hooks.Add(&b);

        DeviceCloseReport report;
        const DeviceCloseStatus status=RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(status==DeviceCloseStatus::Closed,"贡献者全部通过时必须 Closed"))
            return 461;
        if(!Check(a.stop_calls==1u&&a.retire_calls==1u&&b.stop_calls==1u&&b.retire_calls==1u,
                  "每棵树在两个阶段各被反调一次"))
            return 461;
        if(!Check(a.order=="p>t>", "同一棵树：先停生产者再退休"))
            return 462;
        if(!Check(hooks.order.Contains("P>")&&
                  hooks.order.FindString(AnsiString("T>"))>hooks.order.FindString(AnsiString("P>")),
                  "阶段次序：StopProducers 必须早于 RetireResources"))
            return 463;
        if(!Check(hooks.destroy_dependents==1u,"退休成功后才允许销毁依赖"))
            return 463;
    }

    /* 464-465：某棵树停生产者失败 —— 阶段失败、后续阶段一次都不许跑 */
    {
        ContributorCloseHooks hooks;
        BenchTreeContributor  a,b;
        a.name="TreeA"; b.name="TreeB"; b.fail_stop=true;
        hooks.Add(&a); hooks.Add(&b);

        DeviceCloseReport report;
        const DeviceCloseStatus status=RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(status!=DeviceCloseStatus::Closed,"生产者未证明停止不得判成功"))
            return 464;
        if(!Check(b.retire_calls==0u&&a.retire_calls==0u,"停生产者失败后不得进入退休阶段"))
            return 464;
        if(!Check(hooks.destroy_dependents==0u&&hooks.destroy_device==0u,
                  "任一阶段失败都不得销毁依赖或设备"))
            return 465;
        if(!Check(report.reason.Contains("TreeB"),"拒绝理由必须点名是哪棵树"))
            return 465;
    }

    /* 466：静默拒绝（钩子没填 reason）也要有可读上报 */
    {
        ContributorCloseHooks hooks;
        BenchTreeContributor  a;
        a.name="TreeA"; a.fail_stop=true; a.silent=true;
        hooks.Add(&a);

        DeviceCloseReport report;
        RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(!report.reason.IsEmpty(),"贡献者留空时必须有兜底 reason"))
            return 466;
        if(!Check(report.reason.Contains("TreeA"),"兜底 reason 仍要能定位贡献者"))
            return 466;
    }

    /* 467：退休阶段失败 —— 已过静默点也不得继续销毁依赖 */
    {
        ContributorCloseHooks hooks;
        BenchTreeContributor  a;
        a.name="TreeA"; a.fail_retire=true;
        hooks.Add(&a);

        DeviceCloseReport report;
        const DeviceCloseStatus status=RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(status!=DeviceCloseStatus::Closed,"退休被拒绝不得判成功"))
            return 467;
        if(!Check(a.retire_calls==1u,"退休阶段确实被反调过"))
            return 467;
        if(!Check(hooks.destroy_dependents==0u&&hooks.destroy_device==0u,
                  "退休未完成 ⇒ 依赖与设备都必须保活"))
            return 467;
        if(!Check(report.reason.Contains("retire refused"),"理由要带出贡献者原文"))
            return 467;
    }

    /* 468-469：Blocked 后重试 —— 贡献者必须可被重复推进（幂等契约） */
    {
        ContributorCloseHooks hooks;
        BenchTreeContributor  a;
        a.name="TreeA"; a.fail_stop=true;
        hooks.Add(&a);

        DeviceCloseReport report;
        const DeviceCloseStatus first=RunDeviceCloseStateMachine(hooks,policy,report);
        if(!Check(first!=DeviceCloseStatus::Closed,"第一次推进应失败"))
            return 468;

        a.fail_stop=false;
        DeviceCloseReport again;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,again)==DeviceCloseStatus::Closed,
                  "证据补齐后同一批贡献者应能重试成功"))
            return 468;
        if(!Check(a.stop_calls==2u&&a.retire_calls==1u,"重试会再停一次，但只退休一次"))
            return 469;
    }

    return 0;
}

/* 25e：索引排空失败后重试 —— 退休一次都没发生，重试才退休且只退休一次。
 *
 * 这是「DrainUseIndex 位于退休之前」的判别点：Blocked 时零副作用（没有贡献者
 * 被退休、没有域被清），重试推进后依赖与设备各拆除一次。 */
static int ScenarioDrainRetryDoesNotRepeatRetirement()
{
    DeviceClosePolicy policy;
    policy.drain_attempts = 1u;
    policy.retry_sleep_us = 0ull;

    ContributorCloseHooks hooks;
    hooks.retire_once = true;

    BenchTreeContributor tree;
    tree.name = "TreeA";
    hooks.Add(&tree);

    hooks.fail_drain_use_index = true;

    DeviceCloseReport report;
    if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Blocked,
              "索引未排空必须 Blocked"))
        return 632;
    if(!Check(tree.retire_calls==0u,"排空失败前不得退休任何贡献者"))
        return 633;
    if(!Check(!report.resources_retired && !report.domains_closed,
              "Blocked 不得报告已退休/已清域（零副作用）"))
        return 634;
    if(!Check(hooks.destroy_dependents==0u && hooks.destroy_device==0u,
              "Blocked 时不得拆除依赖或设备"))
        return 634;

    hooks.fail_drain_use_index = false;

    if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Closed,
              "排空成功后重试必须 Closed"))
        return 635;
    if(!Check(tree.retire_calls==1u,"重试不得重复退休同一贡献者"))
        return 636;
    if(!Check(hooks.destroy_dependents==1u && hooks.destroy_device==1u,
              "整个流程依赖与设备各拆除一次"))
        return 636;

    return 0;
}

/* ── 场景 26：R3-E 故障注入 seam（注入点①：预留失败）─────────────────────
 *
 * 走的是**生产函数** SubmissionTracker::ReserveSubmission 内部的注入分支，
 * 不是台架自造的失败：Hits() 必须非零才算真的走到了该分支（§7）。
 */

static int ScenarioFaultInjection()
{
    /* 470：名字解析 —— 拼写错误绝不静默降级成「无故障」 */
    {
        uint32_t bit=0;
        if(!Check(SubmissionFaults::ParseFaultName("reserve-oom",bit)
                  && bit==kSubmissionFaultReserveOOM,"reserve-oom 必须可解析"))
            return 470;
        if(!Check(SubmissionFaults::ParseFaultName("none",bit)&&bit==0u,"none 合法且贡献 0"))
            return 470;
        if(!Check(!SubmissionFaults::ParseFaultName("no-such-fault",bit)&&bit==0u,
                  "未知名字必须拒绝且归零"))
            return 470;

        uint32_t mask=0xFFFFFFFFu;
        if(!Check(SubmissionFaults::ParseFaultList("reserve-oom,ring-full|submit-fail reset-fail",mask)
                  && mask==(kSubmissionFaultReserveOOM|kSubmissionFaultRingFull
                            |kSubmissionFaultSubmitDriverFail|kSubmissionFaultResetFail),
                  "混合分隔符的名字列表必须全部生效"))
            return 470;
        if(!Check(!SubmissionFaults::ParseFaultList("reserve-oom,typo",mask)&&mask==0u,
                  "任一非法名 ⇒ 整个列表拒绝且掩码归零"))
            return 470;
        if(!Check(SubmissionFaults::ParseFaultList("",mask)&&mask==0u,"空列表 ⇒ 掩码 0"))
            return 470;
    }

    /* 471：注入点①（ReserveOOM）—— 不推进序号、不占槽、不产生 token */
    {
        SubmissionFaults::Clear();

        SubmissionTracker tracker(kDevGen);
        FakeProbe probe;
        probe.mode=FakeProbe::Mode::AllComplete;
        tracker.SetProbe(&probe);
        tracker.RegisterRing(31,MakeQueue(1),2);

        const uint64_t reserved_before=tracker.GetTotalReservations();
        const uint64_t rejected_before=tracker.GetRejectedReservations();

        SubmissionFaults::Arm(kSubmissionFaultReserveOOM,1);

        GpuSubmissionToken token;
        if(!Check(!SubmitOnce(tracker,31,&token),"武装后预留必须失败"))
            return 471;
        if(!Check(!token.IsValid(),"预留失败不得交出 token"))
            return 471;
        if(!Check(SubmissionFaults::Hits(kSubmissionFaultReserveOOM)==1u,
                  "命中计数必须为 1（否则根本没走到生产注入分支）"))
            return 471;
        if(!Check(tracker.GetSubmitCount(31)==0,"预留失败不得推进 submit_count"))
            return 471;
        // total_reservations 统计的是**尝试**次数（R1 既有语义，健康判定前自增），
        // 真正的不变量是「不推进序号 / 不占槽 / 不产生 token」，由 submit_count 与
        // 恢复后首个序号==1 共同证明。
        if(!Check(tracker.GetTotalReservations()==reserved_before+1,"拒绝的尝试仍须被记账"))
            return 471;
        if(!Check(tracker.GetOutstandingLeaseCount()==0&&tracker.GetRecordCount()==0,
                  "预留失败不得留下记录或租约"))
            return 471;
        if(!Check(tracker.GetRejectedReservations()==rejected_before+1,"拒绝必须被记账"))
            return 471;

        // shots 耗尽 ⇒ 同一环立刻恢复健康，且序号从 1 开始（无空洞）
        if(!Check(SubmitOnce(tracker,31,&token)&&token.IsValid(),"次数耗尽后必须恢复"))
            return 471;
        if(!Check(token.submit_serial==1ull,"恢复后的首个序号仍是 1（注入不留空洞）"))
            return 471;

        SubmissionFaults::Clear();
    }

    /* 472：注入点①（RingFull）—— 与 OOM 同一保守语义，但独立计数 */
    {
        SubmissionFaults::Clear();

        SubmissionTracker tracker(kDevGen);
        FakeProbe probe;
        tracker.SetProbe(&probe);
        tracker.RegisterRing(32,MakeQueue(1),2);

        SubmissionFaults::Arm(kSubmissionFaultRingFull,1);

        GpuSubmissionToken token;
        if(!Check(!SubmitOnce(tracker,32,&token),"环满注入必须拒绝预留"))
            return 472;
        if(!Check(SubmissionFaults::Hits(kSubmissionFaultRingFull)==1u,"环满分支必须真命中"))
            return 472;
        if(!Check(SubmissionFaults::Hits(kSubmissionFaultReserveOOM)==0u,"两个位不得互相串味"))
            return 472;
        if(!Check(tracker.GetSubmitCount(32)==0&&tracker.GetOutstandingLeaseCount()==0,
                  "拒绝后不得留下记录或租约"))
            return 472;

        SubmissionFaults::Clear();
    }

    /* 473-474：shots 语义 —— 有限次精确耗尽；0 ⇒ 不限次数 */
    {
        SubmissionFaults::Clear();

        SubmissionTracker tracker(kDevGen);
        FakeProbe probe;
        tracker.SetProbe(&probe);
        tracker.RegisterRing(33,MakeQueue(1),4);

        SubmissionFaults::Arm(kSubmissionFaultReserveOOM,2);

        GpuSubmissionToken token;
        for(int i=0;i<2;++i)
            if(!Check(!SubmitOnce(tracker,33,&token),"前两次必须都被注入拒绝"))
                return 473;
        if(!Check(SubmitOnce(tracker,33,&token),"第三次必须恢复"))
            return 473;
        if(!Check(SubmissionFaults::Hits(kSubmissionFaultReserveOOM)==2u,"命中恰好 2 次"))
            return 473;

        SubmissionFaults::Arm(kSubmissionFaultReserveOOM,0);   // 不限次数
        for(int i=0;i<3;++i)
            if(!Check(!SubmitOnce(tracker,33,&token),"不限次数时每次都拒绝"))
                return 474;
        if(!Check(SubmissionFaults::Hits(kSubmissionFaultReserveOOM)==3u,"重新 Arm 会清零命中"))
            return 474;

        SubmissionFaults::Clear();
        if(!Check(SubmissionFaults::Mask()==0u&&SubmissionFaults::TotalHits()==0u,
                  "Clear 必须同时清掩码与命中"))
            return 474;
        if(!Check(SubmitOnce(tracker,33,&token)&&token.submit_serial==2ull,
                  "Clear 后恢复健康且序号连续"))
            return 474;
    }

    /* 475：Consume/Hits 只接受单个已知位 */
    {
        SubmissionFaults::Clear();
        SubmissionFaults::Arm(kSubmissionFaultReserveOOM|kSubmissionFaultRingFull,1);

        if(!Check(SubmissionFaults::Mask()==(kSubmissionFaultReserveOOM|kSubmissionFaultRingFull),
                  "Mask 必须回读武装位"))
            return 475;
        if(!Check(!SubmissionFaults::Consume(kSubmissionFaultReserveOOM|kSubmissionFaultRingFull),
                  "多位一起 Consume 必须拒绝"))
            return 475;
        if(!Check(SubmissionFaults::Hits(kSubmissionFaultReserveOOM|kSubmissionFaultRingFull)==0u,
                  "非单位 Hits 必须为 0"))
            return 475;
        if(!Check(!SubmissionFaults::Consume(0u)&&!SubmissionFaults::Consume(1u<<20),
                  "0 与未知位都不得命中"))
            return 475;

        SubmissionFaults::Clear();
    }

    return 0;
}

/* ── R2：提交环拆除口径 / 留存记录逐条归因 ─────────────────────────────────── */

/* 29：EvaluateRingTeardown 把「未注销」与「有意保活」分开。rc 561-566
 *
 * 真机缺陷复现口径：Queue 析构已注销唯一 wrapper，但记录/fence 仍被保活，
 * 于是 GetRegisteredRingCount()==0 而 GetRingCount()==1。旧代码取后者当告警判据，
 * 报出「仍有 1 个提交环未注销」的假阳性，并在闸门拒绝路径上夸大 rings_left。 */
static int ScenarioRingTeardownVerdict()
{
    // 真机形状：全部已注销，但环仍保活 —— 不是泄漏，不得告警
    {
        const RingTeardownVerdict v=EvaluateRingTeardown(0u,1u);
        if(!Check(!v.wrapper_leak,"已注销但保活的环不得判为 wrapper 泄漏"))
            return 561;
        if(!Check(v.registered==0u,"rings_left 口径必须是未注销数"))
            return 561;
        if(!Check(v.kept_alive==1u,"保活环数要作为中性事实带出"))
            return 561;
    }

    // 真有 wrapper 没注销 —— 必须告警
    {
        const RingTeardownVerdict v=EvaluateRingTeardown(1u,1u);
        if(!Check(v.wrapper_leak&&v.registered==1u,"未注销的 wrapper 必须判为泄漏"))
            return 562;
        if(!Check(v.kept_alive==0u,"未注销的环不算保活"))
            return 562;
    }

    // 混合：2 个未注销 + 3 个已注销保活
    {
        const RingTeardownVerdict v=EvaluateRingTeardown(2u,5u);
        if(!Check(v.wrapper_leak&&v.registered==2u&&v.kept_alive==3u,"混合口径必须分别计数"))
            return 563;
    }

    // 空 tracker：两者皆 0，无泄漏也无保活
    {
        const RingTeardownVerdict v=EvaluateRingTeardown(0u,0u);
        if(!Check(!v.wrapper_leak&&v.registered==0u&&v.kept_alive==0u,"空 tracker 必须是干净裁决"))
            return 564;
    }

    // 防御性夹紧：registered>total 不得让 kept_alive 回绕成巨大无符号数
    {
        const RingTeardownVerdict v=EvaluateRingTeardown(7u,3u);
        if(!Check(v.registered==3u&&v.kept_alive==0u,"registered 超过 total 必须按 total 夹紧"))
            return 565;
    }

    // 与真实 tracker 的两个计数器对接：注销前后口径必须一致
    {
        SubmissionTracker tracker(kDevGen);
        tracker.RegisterRing(901,MakeQueue(0x9000),2);
        tracker.RegisterRing(902,MakeQueue(0x9000),2);

        GpuSubmissionToken tok;
        if(!Check(SubmitOnce(tracker,901,&tok),"环上提交必须成功"))
            return 566;

        const RingTeardownVerdict before=
            EvaluateRingTeardown(tracker.GetRegisteredRingCount(),tracker.GetRingCount());
        if(!Check(before.wrapper_leak&&before.registered==2u&&before.kept_alive==0u,
                  "两个 wrapper 都在册时必须判为泄漏"))
            return 566;

        tracker.UnregisterRing(901);
        tracker.UnregisterRing(902);

        const RingTeardownVerdict after=
            EvaluateRingTeardown(tracker.GetRegisteredRingCount(),tracker.GetRingCount());
        if(!Check(!after.wrapper_leak,"全部注销后不得再判为泄漏（真机假阳性的根因）"))
            return 566;
        if(!Check(after.kept_alive==2u&&tracker.GetRingCount()==2u,
                  "注销只交出身份，环与记录仍保活"))
            return 566;
    }

    return 0;
}

/* 30：AuditRecords 逐条归因留存记录。rc 571-579
 *
 * 关闭时 records!=0 是设计行为（静默点不清空记录），因此「是否仍需处理」必须逐条
 * 判定，不能靠 WaitIdle 成功推断。本场景固定每种状态的归因口径。 */
static int ScenarioRecordAudit()
{
    // 空 tracker：无留存记录，自然全部已归因
    {
        SubmissionTracker tracker(kDevGen);
        const SubmissionTracker::RecordAudit a=tracker.AuditRecords();
        if(!Check(a.total==0u&&a.AllAccounted(),"空 tracker 的审计必须是干净的"))
            return 571;
    }

    SubmissionTracker tracker(kDevGen);
    tracker.RegisterRing(910,MakeQueue(0x9100),2);

    // 刚提交、环复用不足 —— 不可证明，属于未收口项
    GpuSubmissionToken t1;
    if(!Check(SubmitOnce(tracker,910,&t1),"首次提交必须成功"))
        return 572;
    {
        const SubmissionTracker::RecordAudit a=tracker.AuditRecords();
        if(!Check(a.total==1u&&a.unproven==1u&&a.provable==0u,"新提交在复用证明前必须记为不可证明"))
            return 572;
        if(!Check(a.unaccounted==1u&&!a.AllAccounted(),"不可证明的记录不得被判为已归因"))
            return 572;
        if(!Check(a.leases==tracker.GetOutstandingLeaseCount(),"审计租约数必须与既有口径一致"))
            return 572;
    }

    // 再提交两次：serial=1 的记录获得环复用证明（submit_count-serial>=fence_count）
    GpuSubmissionToken t2,t3;
    if(!Check(SubmitOnce(tracker,910,&t2)&&SubmitOnce(tracker,910,&t3),"后续提交必须成功"))
        return 573;
    {
        const SubmissionTracker::RecordAudit a=tracker.AuditRecords();
        if(!Check(a.total==3u&&a.provable==1u&&a.unproven==2u,"只有获得复用证明的记录才算已归因"))
            return 573;
        if(!Check(a.unaccounted==2u,"其余两条仍是未收口项"))
            return 573;
        if(!Check(a.total==tracker.GetRecordCount(),"审计总数必须等于 GetRecordCount"))
            return 573;
    }

    // 预留未绑定 —— Reserved 也是未收口项，且可被 Abandon 处置
    {
        uint64_t serial=0;
        uint32_t slot=0;
        if(!Check(tracker.ReserveSubmission(910,&serial,&slot),"预留必须成功"))
            return 574;

        const SubmissionTracker::RecordAudit before=tracker.AuditRecords();
        if(!Check(before.reserved==1u&&before.unaccounted==3u,"Reserved 必须计入未收口"))
            return 574;

        tracker.AbandonSubmission(910,serial,slot);

        const SubmissionTracker::RecordAudit after=tracker.AuditRecords();
        if(!Check(after.reserved==0u&&after.abandoned==1u,"Abandon 必须把 Reserved 改判为终态"))
            return 575;
        if(!Check(after.unaccounted==2u,"Abandoned 从未到达 GPU，属于已归因"))
            return 575;
    }

    // 在租证据 —— 即使记录可证明，租约未归还也不得判为全部已归因
    {
        SubmissionEvidence held;
        if(!Check(tracker.AcquireEvidence(t1,&held),"租约必须成功"))
            return 576;

        const SubmissionTracker::RecordAudit a=tracker.AuditRecords();
        if(!Check(a.leases==1u&&!a.AllAccounted(),"在租证据必须阻止「全部已归因」结论"))
            return 576;
        if(!Check(a.leases==tracker.GetOutstandingLeaseCount(),"租约口径必须一致"))
            return 576;
    }

    // 注销后记录仍保活：审计口径不变，且环裁决不得报泄漏（真机形状）
    {
        const SubmissionTracker::RecordAudit before=tracker.AuditRecords();
        tracker.UnregisterRing(910);
        const SubmissionTracker::RecordAudit after=tracker.AuditRecords();

        if(!Check(after.total==before.total&&after.provable==before.provable&&
                  after.abandoned==before.abandoned,"注销不得改变留存记录的归因分布"))
            return 577;
        if(!Check(tracker.GetRegisteredRingCount()==0u&&tracker.GetRingCount()==1u,
                  "注销后在册环归零但环仍保活"))
            return 577;

        const RingTeardownVerdict v=
            EvaluateRingTeardown(tracker.GetRegisteredRingCount(),tracker.GetRingCount());
        if(!Check(!v.wrapper_leak&&v.kept_alive==1u,"保活环不得被误报为未注销"))
            return 577;
    }

    // 只读性：审计不得推进任何记录状态或改变计数
    {
        const uint32_t records=tracker.GetRecordCount();
        const uint64_t submits=tracker.GetSubmitCount(910);
        const SubmissionTracker::RecordAudit a=tracker.AuditRecords();
        const SubmissionTracker::RecordAudit b=tracker.AuditRecords();

        if(!Check(a.total==b.total&&a.provable==b.provable&&a.unproven==b.unproven&&
                  a.leases==b.leases,"重复审计必须得到同一结果"))
            return 578;
        if(!Check(tracker.GetRecordCount()==records&&tracker.GetSubmitCount(910)==submits,
                  "审计必须是只读的"))
            return 578;
    }

    return 0;
}

/* 31：R3-E 清域协议之一 —— 外部持有者占用在静默点前阻塞，且零销毁。rc 580-586
 *
 * 缺陷背景：关闭闸门此前只看 `ShutdownBlockage`（提交追踪器一侧），资源句柄域的
 * 未归还借用/仍在录制/在世依赖租约完全不在其中，设备可以在资源域仍被占用时判
 * Closed，那些域随后只能由析构里的违约兜底收场。 */
static int ScenarioCloseDomainPreQuiesceBlock()
{
    DeviceClosePolicy policy;
    policy.drain_attempts = 1u;
    policy.retry_sleep_us = 0ull;

    struct Case { ResourceCloseBlockage occ; const char *tag; };
    Case cases[3];
    cases[0].occ.borrow_slots      = 2u; cases[0].tag = "borrow=2";
    cases[1].occ.recording_units   = 1u; cases[1].tag = "recording=1";
    cases[2].occ.dependency_leases = 3u; cases[2].tag = "dep_leases=3";

    for(int i=0;i<3;++i)
    {
        FakeCloseHooks hooks;
        hooks.resource_residual = cases[i].occ;

        DeviceCloseReport report;
        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(status==DeviceCloseStatus::Blocked,"外部资源占用必须在静默点前阻塞关闭"))
            return 580+i;
        if(!Check(hooks.quiesce==0u && hooks.retire==0u && hooks.close_domains==0u,
                  "资源占用未清时不得静默、回收或清域"))
            return 580+i;
        if(!Check(hooks.destroy_dependents==0u && hooks.destroy_device==0u,
                  "资源占用未清时不得销毁任何东西"))
            return 580+i;
        if(!Check(report.reason.Contains(cases[i].tag),"reason 必须逐项归因到具体占用"))
            return 580+i;
        if(!Check(report.reason.Contains("close blocked by resource occupancy"),
                  "纯资源阻塞必须写明是资源占用而不是 tracker 证据"))
            return 580+i;
        if(!Check(report.resource_blockage.BlocksBeforeQuiesce(),"报告必须带回资源占用快照"))
            return 580+i;
    }

    // tracker 单独阻塞：reason 必须与既有口径逐字一致，不得被资源侧改写
    {
        FakeCloseHooks hooks;
        hooks.residual.unproven_submitted  = 1u;
        hooks.residual.unresolved_reserved = 2u;
        hooks.residual.outstanding_leases  = 3u;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Blocked,
                  "tracker 证据未清仍必须 Blocked"))
            return 583;
        if(!Check(report.reason==AnsiString("close blocked by tracker evidence: unproven=1 reserved=2 leases=3"),
                  "tracker 单独阻塞的 reason 必须逐字不变"))
            return 583;
    }

    // 两侧同时阻塞：tracker 原文在前，资源占用追加在后
    {
        FakeCloseHooks hooks;
        hooks.residual.outstanding_leases    = 1u;
        hooks.resource_residual.borrow_slots = 4u;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Blocked,
                  "两侧同时阻塞仍是 Blocked"))
            return 584;
        if(!Check(report.reason==AnsiString("close blocked by tracker evidence: unproven=0 reserved=0 leases=1"
                                            "; resource occupancy: borrow=4 recording=0 recorded=0 dep_leases=0"
                                            " external_holders=0"),
                  "合并归因必须保留 tracker 原文并追加资源占用"))
            return 584;
    }

    // 域仅仅存活不算阻塞：否则任何尚未回收的空表都会把关闭永久堵死
    {
        FakeCloseHooks hooks;
        hooks.resource_residual.domains_alive         = 7u;
        hooks.resource_residual.domains_closing       = 2u;
        hooks.resource_residual.first_blocking_domain = 0x1234ull;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Closed,
                  "纯诊断字段不得参与闸门判定"))
            return 585;
    }

    // 摘要必须把资源侧占用一并日志化，否则线上无从判断「还差什么」
    {
        FakeCloseHooks hooks;
        hooks.resource_residual.borrow_slots = 1u;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Blocked,
                  "有借用未归还时必须 Blocked"))
            return 586;
        const AnsiString s=report.ToString();
        if(!Check(s.Contains("res_blockage=1/0/0/0"),"摘要必须带上资源占用前四段（第五段见 35i）"))
            return 586;
        if(!Check(s.Contains("res_domains=0/0"),"摘要必须带上域存活/关闭中计数"))
            return 586;
    }

    return 0;
}

/* 32：R3-E 清域协议之二 —— 在途释放任务不构成静默点前的租约循环。rc 590-596
 *
 * 在途释放任务要靠 GPU 完成证明收敛，而完成证明要靠关闭协议推进。把它算进静默点
 * 前的闸门就是真正的互等；它由贡献者在回收阶段驱动到终态，清域阶段再校验。 */
static int ScenarioCloseDomainPendingTaskNoCycle()
{
    DeviceClosePolicy policy;
    policy.drain_attempts = 1u;
    policy.retry_sleep_us = 0ull;

    /* 32a：只有在途任务 -> 静默点照常通过，回收照常执行 */
    {
        FakeCloseHooks hooks;
        hooks.resource_residual.pending_release_tasks = 2u;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Closed,
                  "在途释放任务单独存在时不得阻塞关闭"))
            return 590;
        if(!Check(hooks.quiesce==1u && hooks.retire==1u,"在途任务不得挡住静默点与回收"))
            return 590;
        if(!Check(hooks.close_domains==1u,"必须走到清域阶段"))
            return 590;
    }

    /* 32b：回收后在途任务仍未收敛 -> 清域阶段拦住，禁止销毁 */
    {
        FakeCloseHooks hooks;
        hooks.resource_residual.pending_release_tasks        = 2u;
        hooks.resource_residual_at_close.pending_release_tasks = 2u;

        DeviceCloseReport report;
        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);

        if(!Check(status==DeviceCloseStatus::Error,"过静默点后清域失败只能是 Error"))
            return 591;
        if(!Check(report.stage==DeviceCloseStage::CloseDomains,"失败阶段必须归因到清域"))
            return 591;
        if(!Check(hooks.destroy_dependents==0u && hooks.destroy_device==0u,
                  "清域未过不得销毁依赖或设备"))
            return 591;
        if(!Check(report.reason.Contains("release_tasks=2"),"清域 reason 必须写明在途任务数"))
            return 591;
    }

    /* 32c：回收把在途任务驱动到终态 -> 清域通过 */
    {
        FakeCloseHooks hooks;
        hooks.resource_residual.pending_release_tasks = 5u;
        // resource_residual_at_close 保持全零：贡献者已在回收里把任务收敛完毕

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Closed,
                  "在途任务收敛后清域必须放行"))
            return 592;
        if(!Check(hooks.destroy_device==1u,"清域通过后必须销毁设备"))
            return 592;
    }

    /* 32d：清域时新普查到外部占用（回收期间归还失败）-> 同样拦住 */
    {
        FakeCloseHooks hooks;
        hooks.resource_residual_at_close.borrow_slots = 1u;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Error,
                  "清域时仍有借用未归还必须 Error"))
            return 593;
        if(!Check(hooks.destroy_device==0u,"此时不得销毁设备"))
            return 593;
        if(!Check(report.reason.Contains("borrow=1"),"必须归因到具体借用数"))
            return 593;
    }

    /* 32e：贡献者直接拒绝清域 -> Error，且 reason 不得为空 */
    {
        FakeCloseHooks hooks;
        hooks.fail_close_domains = true;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Error,
                  "清域钩子拒绝时只能是 Error"))
            return 594;
        if(!Check(report.reason.Contains("fake domain close refusal"),"必须保留钩子给出的原因"))
            return 594;
        if(!Check(hooks.destroy_dependents==0u && hooks.destroy_device==0u,"拒绝清域后零销毁"))
            return 594;
    }

    /* 32f：拒绝却不填原因 -> 状态机补默认原因（禁止「失败但无从追溯」） */
    {
        FakeCloseHooks hooks;
        hooks.fail_close_domains = true;
        hooks.silent_fail        = true;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Error,
                  "静默失败同样只能是 Error"))
            return 595;
        if(!Check(!report.reason.IsEmpty(),"Blocked/Error 必带非空 reason"))
            return 595;
        if(!Check(report.reason.Contains("CloseDomains"),"默认原因必须点名失败阶段"))
            return 595;
    }

    /* 32g：清域失败不得退回 Blocked（静默点已过，不可中断） */
    {
        FakeCloseHooks hooks;
        hooks.fail_close_domains = true;

        DeviceCloseReport report;
        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);
        if(!Check(status!=DeviceCloseStatus::Blocked,"过静默点后不得再退回 Blocked"))
            return 596;
        if(!Check(!report.IsTerminalSuccess(),"清域失败不算终态成功"))
            return 596;
        if(!Check(report.attempts==1u,"清域失败不触发重试"))
            return 596;
    }

    return 0;
}

/* 33：R3-E 清域协议之三 —— 阶段序里清域严格晚于回收、早于销毁。rc 600-603 */
static int ScenarioCloseDomainStageOrder()
{
    DeviceClosePolicy policy;
    policy.drain_attempts = 1u;
    policy.retry_sleep_us = 0ull;

    FakeCloseHooks hooks;
    hooks.resource_residual.domains_alive = 1u;

    DeviceCloseReport report;
    if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::Closed,
              "干净场景必须关闭成功"))
        return 600;
    if(!Check(hooks.order==AnsiString("A>P>R>S>D>S>Q>I>T>C>K>N>X>"),"清域与索引排空必须插在回收与销毁依赖之间"))
        return 601;
    if(!Check(hooks.close_domains==1u,"清域一次调用一次"))
        return 601;
    if(!Check(hooks.quiesce_seen_at_close_domains==1u && hooks.retire_seen_at_close_domains==1u,
              "进入清域时静默点与回收必须都已完成"))
        return 602;
    if(!Check(hooks.dependents_seen_at_close_domains==0u && hooks.destroy_seen_at_close_domains==0u,
              "进入清域时不得已经销毁任何东西"))
        return 603;
    if(!Check(report.stage==DeviceCloseStage::DestroyDevice,"成功时停在销毁设备阶段"))
        return 603;

    return 0;
}

/* 34：R3-E 清域协议之四 —— device lost 走终态，不清域、不伪造完成。rc 610-614 */
static int ScenarioCloseDomainDeviceLost()
{
    DeviceClosePolicy policy;
    policy.drain_attempts = 1u;
    policy.retry_sleep_us = 0ull;

    /* 34a：丢失且资源域仍被占用 -> 终态出口，整棵树保活，绝不违约关域 */
    {
        FakeCloseHooks hooks;
        hooks.device_lost = true;
        hooks.resource_residual.borrow_slots          = 3u;
        hooks.resource_residual.pending_release_tasks = 4u;
        hooks.resource_residual.domains_alive         = 2u;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::DeviceLostFinalized,
                  "丢失场景走终态出口而不是 Blocked"))
            return 610;
        if(!Check(hooks.close_domains==0u,"丢失设备上不得清域"))
            return 610;
        if(!Check(hooks.quiesce==0u,"丢失后绝不等待不可能的完成证明"))
            return 610;
        if(!Check(report.device_lost==true,"报告必须带上丢失事实"))
            return 610;
        if(!Check(hooks.destroy_dependents==1u && hooks.destroy_device==1u,"终态出口仍显式拆除"))
            return 610;
    }

    /* 34b：纯函数优先级 —— 丢失优先于「未过静默点」与「仍有占用」 */
    {
        ResourceCloseBlockage occ;
        occ.borrow_slots          = 1u;
        occ.pending_release_tasks = 1u;

        const DomainCloseVerdict v = EvaluateDomainClose(occ,/*quiesce_proven=*/false,/*device_lost=*/true);
        if(!Check(v.device_lost && !v.can_close,"丢失时不得判定可清域"))
            return 611;
        if(!Check(v.status==DeviceCloseStatus::DeviceLostFinalized,"丢失优先于其它一切判定"))
            return 611;
        if(!Check(v.reason.Contains("tree retained"),"必须写明整棵树保活"))
            return 611;
        if(!Check(v.blockage.borrow_slots==1u,"裁决必须带回原始占用快照"))
            return 611;
    }

    /* 34c：丢失后即便宿主拒绝终态拆除，也不得改走清域 */
    {
        DeviceClosePolicy refuse;
        refuse.drain_attempts        = 1u;
        refuse.retry_sleep_us        = 0ull;
        refuse.finalize_on_device_lost = false;

        FakeCloseHooks hooks;
        hooks.device_lost = true;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,refuse,report)==DeviceCloseStatus::Error,
                  "宿主拒绝终态拆除时只能是 Error"))
            return 612;
        if(!Check(hooks.close_domains==0u && hooks.destroy_device==0u,"拒绝终态拆除时零清域零销毁"))
            return 612;
    }

    /* 34d：过闸后才显现丢失 -> 终态出口，同样不清域 */
    {
        FakeCloseHooks hooks;
        hooks.lost_after_drain = true;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::DeviceLostFinalized,
                  "过闸后丢失也走终态出口"))
            return 613;
        if(!Check(hooks.close_domains==0u,"过闸后丢失同样不得清域"))
            return 613;
    }

    /* 34e：终态出口不得把在途任务伪造成已完成 */
    {
        FakeCloseHooks hooks;
        hooks.device_lost = true;
        hooks.resource_residual.pending_release_tasks = 9u;

        DeviceCloseReport report;
        if(!Check(RunDeviceCloseStateMachine(hooks,policy,report)==DeviceCloseStatus::DeviceLostFinalized,
                  "丢失终态出口成立"))
            return 614;
        if(!Check(report.resource_blockage.pending_release_tasks==9u,
                  "终态出口必须原样保留在途任务数，不得抹成零来伪造收敛"))
            return 614;
        if(!Check(report.resource_blockage.BlocksClose(),
                  "终态出口的占用快照必须仍显示未收敛"))
            return 614;
        if(!Check(report.status!=DeviceCloseStatus::Closed,"丢失不得报成正常 Closed"))
            return 614;
    }

    return 0;
}

/* 35：R3-E 清域协议之五 —— EvaluateDomainClose 优先级与 Accumulate 归因。rc 620-631 */
static int ScenarioDomainCloseVerdictRules()
{
    /* 35a：未过静默点 -> 一律 Blocked（清域必须晚于回收） */
    {
        const ResourceCloseBlockage empty;
        const DomainCloseVerdict v = EvaluateDomainClose(empty,/*quiesce_proven=*/false,/*device_lost=*/false);
        if(!Check(!v.can_close && v.status==DeviceCloseStatus::Blocked,"未过静默点不得清域"))
            return 620;
        if(!Check(v.reason.Contains("quiesce point"),"必须写明卡在静默点"))
            return 620;
    }

    /* 35b：过了静默点且无占用 -> 可清域，reason 为空 */
    {
        const ResourceCloseBlockage empty;
        const DomainCloseVerdict v = EvaluateDomainClose(empty,/*quiesce_proven=*/true,/*device_lost=*/false);
        if(!Check(v.can_close && v.status==DeviceCloseStatus::Closed,"干净域必须可清"))
            return 621;
        if(!Check(v.reason.IsEmpty(),"成功裁决不带原因"))
            return 621;
        if(!Check(!v.device_lost,"未丢失不得置丢失位"))
            return 621;
    }

    /* 35c：四类占用逐一在清域阶段阻塞，且 reason 四项齐全 */
    {
        ResourceCloseBlockage cases[4];
        cases[0].borrow_slots          = 1u;
        cases[1].recording_units       = 2u;
        cases[2].dependency_leases     = 3u;
        cases[3].pending_release_tasks = 4u;

        for(int i=0;i<4;++i)
        {
            const DomainCloseVerdict v = EvaluateDomainClose(cases[i],true,false);
            if(!Check(!v.can_close && v.status==DeviceCloseStatus::Blocked,"清域阶段四类占用都必须阻塞"))
                return 622+i;
            if(!Check(v.reason.Contains("borrow=") && v.reason.Contains("recording=") &&
                      v.reason.Contains("dep_leases=") && v.reason.Contains("release_tasks="),
                      "清域 reason 必须四项齐全，便于逐项归因"))
                return 622+i;
        }
    }

    /* 35d：纯诊断字段不参与判定 */
    {
        ResourceCloseBlockage occ;
        occ.domains_alive         = 9u;
        occ.domains_closing       = 3u;
        occ.first_blocking_domain = 77ull;

        if(!Check(!occ.BlocksBeforeQuiesce() && !occ.BlocksClose(),"诊断字段不得参与任何闸门"))
            return 626;
        const DomainCloseVerdict v = EvaluateDomainClose(occ,true,false);
        if(!Check(v.can_close,"仅存活的域必须可清"))
            return 626;
    }

    /* 35e：Accumulate 六个计数求和，首个非零域只认第一个 */
    {
        ResourceCloseBlockage a;
        a.borrow_slots          = 1u;
        a.recording_units       = 2u;
        a.dependency_leases     = 3u;
        a.pending_release_tasks = 4u;
        a.domains_alive         = 5u;
        a.domains_closing       = 6u;
        a.first_blocking_domain = 0xAAAAull;

        ResourceCloseBlockage b;
        b.borrow_slots          = 10u;
        b.recording_units       = 20u;
        b.dependency_leases     = 30u;
        b.pending_release_tasks = 40u;
        b.domains_alive         = 50u;
        b.domains_closing       = 60u;
        b.first_blocking_domain = 0xBBBBull;

        a.Accumulate(b);
        if(!Check(a.borrow_slots==11u && a.recording_units==22u && a.dependency_leases==33u &&
                  a.pending_release_tasks==44u,"四项占用必须求和"))
            return 627;
        if(!Check(a.domains_alive==55u && a.domains_closing==66u,"诊断计数同样求和"))
            return 627;
        if(!Check(a.first_blocking_domain==0xAAAAull,"首个非零域不得被后来者覆盖"))
            return 627;

        // 首个为零时才接受后来者的归因
        ResourceCloseBlockage zero;
        zero.Accumulate(b);
        if(!Check(zero.first_blocking_domain==0xBBBBull,"首个为零时接受后来者归因"))
            return 627;

        // 累加空快照是恒等操作（幂等采样重入时不得改变结论）
        const ResourceCloseBlockage before=a;
        a.Accumulate(ResourceCloseBlockage());
        if(!Check(a.borrow_slots==before.borrow_slots &&
                  a.first_blocking_domain==before.first_blocking_domain,"累加空快照必须是恒等"))
            return 627;
    }

    /* 35f：两个闸门口径必须不同 —— 这正是「无租约循环」的判据 */
    {
        ResourceCloseBlockage occ;
        occ.pending_release_tasks = 1u;
        if(!Check(!occ.BlocksBeforeQuiesce() && occ.BlocksClose(),
                  "在途任务只挡清域、不挡静默点"))
            return 628;

        occ.pending_release_tasks = 0u;
        occ.recording_units       = 1u;
        if(!Check(occ.BlocksBeforeQuiesce() && occ.BlocksClose(),"录制占用两个闸门都挡"))
            return 628;
    }

    /* 35g：DeviceCloseStageName 必须给清域一个稳定名字（日志/probe 对齐） */
    {
        if(!Check(AnsiString(DeviceCloseStageName(DeviceCloseStage::CloseDomains))==AnsiString("CloseDomains"),
                  "清域阶段名必须稳定"))
            return 629;
    }

    /* 35h：rh9-dispatch-lifecycle —— 已录制未提交的命令单元是第五类外部占用。
       它和 recording_units 同属「静默点之前必须收敛」的一侧：录制完了但还没提交，
       驱动里仍有未落地的命令，此时静默/清域都不成立。 */
    {
        ResourceCloseBlockage occ;
        occ.recorded_units = 1u;
        if(!Check(occ.BlocksBeforeQuiesce() && occ.BlocksClose(),
                  "已录制未提交的命令单元两个闸门都必须挡"))
            return 630;

        const DomainCloseVerdict v = EvaluateDomainClose(occ,true,false);
        if(!Check(!v.can_close && v.status==DeviceCloseStatus::Blocked,"已录制未提交不得清域"))
            return 630;
        if(!Check(v.reason.Contains("recorded=1"),"清域 reason 必须单列已录制未提交计数"))
            return 630;

        // 与在途释放任务相反：后者只挡清域，前者连静默点一起挡
        ResourceCloseBlockage inflight;
        inflight.pending_release_tasks = 1u;
        if(!Check(!inflight.BlocksBeforeQuiesce(),"在途任务不得升级为静默点阻塞"))
            return 630;

        ResourceCloseBlockage a;
        a.recorded_units = 2u;
        ResourceCloseBlockage b;
        b.recorded_units = 20u;
        a.Accumulate(b);
        if(!Check(a.recorded_units==22u,"已录制未提交计数必须求和"))
            return 630;

        const ResourceCloseBlockage before=a;
        a.Accumulate(ResourceCloseBlockage());
        if(!Check(a.recorded_units==before.recorded_units,"累加空快照对新字段同样是恒等"))
            return 630;
    }

    /* 35j（R1-c）：外部消费者份额是与"协议自身可推进"严格分开的一类占用。
       它必须挡静默点（消费者仍以为资源可用），但不能被算成在途释放任务
       （那会把可推进/不可推进混为一谈，导致关闭归因错误或无谓阻塞）。 */
    {
        ResourceCloseBlockage shares;
        shares.external_holders = 3u;

        if(!Check(shares.BlocksBeforeQuiesce() && shares.BlocksClose(),
                  "R1-c 在世份额必须同时挡住静默点与清域"))
            return 631;

        if(!Check(shares.pending_release_tasks == 0u,
                  "R1-c 份额不得被计入协议自身可推进的在途任务"))
            return 631;

        // 与在途任务对照：后者只挡清域，前者连静默点一起挡。
        ResourceCloseBlockage inflight;
        inflight.pending_release_tasks = 1u;
        if(!Check(!inflight.BlocksBeforeQuiesce() && inflight.BlocksClose(),
                  "R1-c 在途任务与外部份额的闸门口径必须不同"))
            return 631;

        // 清域 reason 必须单列份额，便于逐项归因。
        const DomainCloseVerdict v = EvaluateDomainClose(shares,true,false);
        if(!Check(!v.can_close && v.status==DeviceCloseStatus::Blocked,
                  "R1-c 有在世份额时不得清域"))
            return 631;
        if(!Check(v.reason.Contains("external_holders=3"),
                  "R1-c 清域 reason 必须单列在世份额计数"))
            return 631;

        // 求和与空快照恒等。
        ResourceCloseBlockage a;
        a.external_holders = 2u;
        ResourceCloseBlockage b;
        b.external_holders = 20u;
        a.Accumulate(b);
        if(!Check(a.external_holders==22u,"R1-c 份额计数必须求和"))
            return 631;

        const ResourceCloseBlockage before=a;
        a.Accumulate(ResourceCloseBlockage());
        if(!Check(a.external_holders==before.external_holders,"R1-c 累加空快照必须是恒等"))
            return 631;
    }

    /* 35i：摘要第五段只在末尾追加，前四段位置不变（历史样本与既有子串断言不受影响） */
    {
        DeviceCloseReport report;
        report.resource_blockage.borrow_slots          = 1u;
        report.resource_blockage.recording_units       = 2u;
        report.resource_blockage.dependency_leases     = 3u;
        report.resource_blockage.pending_release_tasks = 4u;
        report.resource_blockage.recorded_units        = 5u;

        const AnsiString s=report.ToString();
        if(!Check(s.Contains("res_blockage=1/2/3/4/5/0"),
                  "摘要必须按 borrow/recording/dep/Release/recorded/external_holders 六段输出"))
            return 631;
        if(!Check(s.Contains("res_blockage=1/2/3/4/5/0 res_domains="),
                  "R1-c 份额段必须紧邻 res_domains（追加在末尾，不插进前五段中间）"))
            return 631;

        DeviceCloseReport legacy;
        legacy.resource_blockage.borrow_slots = 1u;
        const AnsiString t=legacy.ToString();
        if(!Check(t.Contains("res_blockage=1/0/0/0"),"新字段为零时前四段必须与历史样本逐字节一致"))
            return 631;
        if(!Check(t.Contains("res_blockage=1/0/0/0/0/0"),"新字段为零时第五、六段必须是 0"))
            return 631;
    }

    return 0;
}

}//anonymous namespace

int main()
{
    // 独立台架：自行初始化日志，否则断言失败信息无处可见（与 TestFrameSubmission 同约定）。
    hgl::logger::InitLogger(OS_TEXT("TestSubmissionTracker"));

    struct { const char *name; int (*fn)(); } cases[] =
    {
        { "register",              ScenarioRegister },
        { "identity_and_slots",    ScenarioIdentityAndSlots },
        { "abandon",               ScenarioAbandon },
        { "reuse_and_unregister",  ScenarioReuseProofAndUnregister },
        { "leases",                ScenarioLeases },
        { "record_cap",            ScenarioRecordCap },
        { "probe_and_wait",        ScenarioProbeAndWait },
        { "wrap_freeze",           ScenarioWrapFreeze },
        { "device_lost_shutdown",  ScenarioDeviceLostAndShutdown },
        { "queue_domains",         ScenarioQueueDomains },
        { "threaded",              ScenarioThreaded },
        { "reservation_exclusion", ScenarioReservationExclusion },
        { "slot_query_fenceless",  ScenarioSlotQueryAndFenceless },
        { "fence_slot_recycle",    ScenarioFenceSlotRecycle },
        { "untracked_queue_ops",   ScenarioUntrackedQueueOps },
        { "consumer_credentials",  ScenarioConsumerCredentials },
        { "retryable_close_gate",  ScenarioRetryableCloseGate },
        { "close_blockage_kinds",  ScenarioCloseBlockageKinds },
        { "close_happy_path",      ScenarioCloseHappyPath },
        { "close_blocked_retry",   ScenarioCloseBlockedAndRetry },
        { "close_device_lost",     ScenarioCloseDeviceLostFinalize },
        { "close_stage_error",     ScenarioCloseStageErrorAudit },
        { "retire_verdict_rules",  ScenarioRetireVerdictRules },
        { "admission_gate",        ScenarioAdmissionGate },
        { "abandon_scope",         ScenarioAbandonScope },
        { "proven_completed_serial", ScenarioProvenCompletedSerial },
        { "contributor_close",     ScenarioContributorCloseContract },
        { "drain_retry_retirement", ScenarioDrainRetryDoesNotRepeatRetirement },
        { "fault_injection",       ScenarioFaultInjection },
        { "ring_teardown_verdict", ScenarioRingTeardownVerdict },
        { "record_audit",          ScenarioRecordAudit },
        { "domain_pre_quiesce",    ScenarioCloseDomainPreQuiesceBlock },
        { "domain_pending_task",   ScenarioCloseDomainPendingTaskNoCycle },
        { "domain_stage_order",    ScenarioCloseDomainStageOrder },
        { "domain_device_lost",    ScenarioCloseDomainDeviceLost },
        { "domain_verdict_rules",  ScenarioDomainCloseVerdictRules },
    };

    for(auto &c:cases)
    {
        const int rc=c.fn();

        if(rc!=0)
        {
            GLogError("[TestSubmissionTracker] 场景 %s 失败（rc=%d）",c.name,rc);
            return rc;
        }
    }

    GLogInfo("[TestSubmissionTracker] PASS");
    return 0;
}

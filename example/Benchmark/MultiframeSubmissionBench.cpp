// MultiframeSubmissionBench —— 多帧离屏 RT 提交基线
// 统计 1/4/8 个 RT、Shared/PerFrame 附件下的 CPU 提交耗时与关闭审计。
// 不设置脆弱耗时门限，仅输出可比较基线；可用 MSB_RT / MSB_FRAMES / MSB_MODE 指定单项。

#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/ecs/support/render/WorldRenderRunner.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/time/Time.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::world;
using namespace hgl::render::vulkan;

static bool RunCase(GraphicsContext *graphics,OffscreenWorld *host,uint32_t count,uint32_t frames,bool per_frame)
{
    auto *rtm=graphics->GetRenderTargetManager();
    constexpr uint32_t kSlots=2;
    RenderTargetOwnership targets[8];
    for(uint32_t i=0;i<count;++i)
    {
        RenderTargetDesc d=RenderTargetDesc::OffscreenColorDepth(64,64,AnsiString("MultiframeBench.")+AnsiString::numberOf(i));
        d.slot_count=kSlots;
        d.attachment_mode=per_frame?scene::RenderTargetAttachmentMode::PerFrame:scene::RenderTargetAttachmentMode::Shared;
        targets[i]=rtm->Create(d);
        if(!targets[i]) return false;
    }

    WorldRenderRunner &runner=host->GetWorld()->Runner();
    runner.ResetPrepareWaitIdleStats();

    double elapsed=0.0;
    for(uint32_t f=0;f<frames;++f)
    {
        const double t0=GetTimeSec();
        for(uint32_t i=0;i<count;++i)
        {
            TargetPassRequest req;
            req.target=targets[i].get();
            req.delta_time=1.0f/60.0f;
            req.use_target_clear=true;
            if(!host->GetWorld()->RenderTo(req)) return false;
        }
        elapsed+=GetTimeSec()-t0;
    }

    const uint64_t wait_calls=runner.GetPrepareWaitIdleCalls();
    const double wait_ms=double(runner.GetPrepareWaitIdleNs())/1000000.0;
    const double post_wait_ms=elapsed*1000.0>wait_ms?elapsed*1000.0-wait_ms:0.0;
    const size_t tracked_live=graphics->GetDevice() ? graphics->GetDevice()->GetTrackedObjectCount() : 0;
    GLogInfo(u8"[MultiframeBench] rt=%u slots=%u mode=%s frames=%u inflight_max=1 "
             "cpu_total_ms=%.3f cpu_avg_ms=%.3f wait_idle_calls=%llu wait_idle_total_ms=%.3f "
             "wait_idle_avg_ms=%.3f post_wait_ms=%.3f tracked_objects_live=%llu",
             count,kSlots,per_frame?"PerFrame":"Shared",frames,
             elapsed*1000.0,elapsed*1000.0/double(frames),
             static_cast<unsigned long long>(wait_calls),wait_ms,
             wait_calls?wait_ms/double(wait_calls):0.0,post_wait_ms,
             static_cast<unsigned long long>(tracked_live));
    for(uint32_t i=0;i<count;++i) targets[i].reset();
    return true;
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("MultiframeSubmissionBench"));
    AppFramework app(OS_TEXT("MultiframeSubmissionBench"));
    if(!app.Init(64,64)) return 77;
    auto *graphics=app.GetECSContext()->Environment().GetGraphicsContext();
    bool ok=graphics && graphics->GetRenderTargetManager();
    OffscreenWorldDesc desc;
    desc.width=64; desc.height=64;
    desc.name="MultiframeBench.Host"; desc.resource_prefix=desc.name; desc.has_depth=true;
    OffscreenWorld *host_raw=OffscreenWorld::Create(graphics,app.GetECSContext(),desc).release();
    AutoDelete<OffscreenWorld> host(host_raw);
    ok = (bool)host && ok;
    uint32_t frames=30;
    const uint32_t counts[3]={1,4,8};
    if(ok)
        for(uint32_t n : counts)
        {
            ok = RunCase(graphics,host_raw,n,frames,false) && ok;
            ok = RunCase(graphics,host_raw,n,frames,true) && ok;
        }
    const auto prepared=app.PrepareClose();
    ok = (prepared.status==DeviceCloseStatus::GatePrepared) && ok;
    if(host)
    {
        AnsiString reason;
        ok = host->DestroyDependents(reason) && ok;
    }
    ok = app.Close().IsTerminalSuccess() && ok;
    return ok?0:1;
}

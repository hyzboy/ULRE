// MultiframeTargets —— 多帧离屏目标、共享/逐帧附件与超旧槽上限演示
// 运行有限帧后做真实读回并退出；也用于手工观察多目标提交与关闭审计。
// 环境变量 MFT_FRAMES 可调整帧数（默认 60）。

#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKOffscreenRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::world;
using namespace hgl::render::vulkan;

int main()
{
    hgl::logger::InitLogger(OS_TEXT("MultiframeTargets"));
    AppFramework app(OS_TEXT("MultiframeTargets"));
    if(!app.Init(128,128))
        return 77;

    auto *graphics=app.GetECSContext()->Environment().GetGraphicsContext();
    auto *rtm=graphics ? graphics->GetRenderTargetManager() : nullptr;
    if(!rtm)
    {
        (void)app.Close();
        return 1;
    }

    OffscreenWorldDesc host_desc;
    host_desc.width=96; host_desc.height=96;
    host_desc.name="MultiframeTargets.Host";
    host_desc.resource_prefix="MultiframeTargets.Host";
    host_desc.has_depth=true;

    AutoDelete<OffscreenWorld> host(
        OffscreenWorld::Create(graphics,app.GetECSContext(),host_desc).release());
    if(!host)
    {
        (void)app.Close();
        return 1;
    }

    constexpr uint32_t kTargetCount=6;
    RenderTargetOwnership targets[kTargetCount];
    bool ok=true;
    for(uint32_t i=0;i<kTargetCount;++i)
    {
        RenderTargetDesc d=RenderTargetDesc::OffscreenColorDepth(48+i*8,48+i*4,AnsiString("MultiframeTargets.")+AnsiString::numberOf(i));
        d.slot_count=2;
        d.attachment_mode=(i&1u)?scene::RenderTargetAttachmentMode::PerFrame:scene::RenderTargetAttachmentMode::Shared;
        targets[i]=rtm->Create(d);
        if(!targets[i])
        {
            GLogError("[MultiframeTargets] create target %u failed",i);
            ok=false;
            break;
        }
        if(i&1u)
        {
            auto *off=dynamic_cast<::hgl::render::vulkan::OffscreenRenderTarget *>(targets[i].get());
            if(!off || off->GetAttachmentFrameCount()!=2u)
            {
                GLogError("[MultiframeTargets] PerFrame target %u did not allocate 2 attachment sets",i);
                ok=false;
                break;
            }
        }
    }

    uint32_t frames=60;
    if(const char *v=getenv("MFT_FRAMES"))
    {
        const int n=atoi(v);
        if(n>0) frames=uint32_t(n);
    }

    for(uint32_t f=0;ok && f<frames;++f)
        for(uint32_t i=0;i<kTargetCount;++i)
        {
            TargetPassRequest req;
            req.target=targets[i].get();
            req.use_target_clear=true;
            req.clear=Color4f(float((f+i)&7u)/7.0f,float(i)/float(kTargetCount),0.25f,1.0f);
            req.delta_time=1.0f/60.0f;
            if(!host->GetWorld()->RenderTo(req))
            {
                GLogError("[MultiframeTargets] render failed frame=%u target=%u",f,i);
                ok=false;
                break;
            }
        }

    if(ok)
    {
        ValueArray<uint8_t> px;
        TextureReadbackInfo info;
        if(!::hgl::render::vulkan::ReadbackColorTarget(targets[0].get(),px,0,&info) || !info.valid
           || info.width!=48 || info.height!=48 || px.GetCount()==0)
        {
            GLogError("[MultiframeTargets] readback failed");
            ok=false;
        }
        else
            GLogInfo(u8"[MultiframeTargets] %u 帧、%u 个目标完成，共享/PerFrame 附件与读回正常",frames,kTargetCount);
    }

    const auto prepared=app.PrepareClose();
    if(prepared.status!=DeviceCloseStatus::GatePrepared)
    {
        GLogError("[MultiframeTargets] PrepareClose failed");
        ok=false;
    }
    for(uint32_t i=0;i<kTargetCount;++i)
        targets[i].reset();
    AnsiString reason;
    if(!host->DestroyDependents(reason))
    {
        GLogError("[MultiframeTargets] DestroyDependents failed: %s",reason.c_str());
        host.Discard();
        ok=false;
    }
    if(!app.Close().IsTerminalSuccess())
        ok=false;
    return ok?0:1;
}

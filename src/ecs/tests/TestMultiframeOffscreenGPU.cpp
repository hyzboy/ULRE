#include<hgl/app/AppFramework.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/vk/VKRenderTarget.h>
#include<hgl/vk/VKTextureReadback.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>
#include<hgl/util/hash/FNV1a.h>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::world;
using namespace hgl::vk;

static bool Check(bool v,const char *m){ if(!v) GLogError("[MultiframeOffscreen] %s",m); return v; }

static bool Render(OffscreenWorld *host,IRenderTarget *rt,const Color4f &clear)
{
    TargetPassRequest req;
    req.target=rt; req.use_target_clear=false; req.clear=clear; req.delta_time=1.0f/60.0f;
    return Check(host->GetWorld()->RenderTo(req),"RenderTo failed");
}

static bool Hash(IRenderTarget *rt,uint64_t &out)
{
    ValueArray<uint8_t> px; TextureReadbackInfo info;
    if(!Check(ReadbackColorTarget(rt,px,0,&info),"readback failed")) return false;
    if(!Check(info.valid && info.width>0 && info.height>0 && px.GetCount()>0,"invalid readback")) return false;
    hgl::hash::FNV1aHasher64 h; h.AppendBytes(px.GetData(),size_t(info.row_pitch)*info.height); out=uint64_t(h);
    return true;
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMultiframeOffscreenGPU"));
    AppFramework app(OS_TEXT("TestMultiframeOffscreenGPU"));
    if(!app.Init(128,128))
    {
        const bool env_unavailable=app.IsInitEnvironmentUnavailable();
        if(env_unavailable)
        {
            GLogWarning("[MultiframeOffscreen] no graphics session/Vulkan device; skipping");
        }
        else
        {
            GLogError("[MultiframeOffscreen] AppFramework::Init failed (failure=%d)",
                      static_cast<int>(app.GetInitFailure()));
        }
        (void)app.Close();
        return env_unavailable?77:1;
    }
    bool ok=true;
    auto *graphics=app.GetECSContext()->Environment().GetGraphicsContext();
    auto *rtm=graphics?graphics->GetRenderTargetManager():nullptr;
    OffscreenWorldDesc desc; desc.width=96; desc.height=96; desc.name="MFO.Host"; desc.resource_prefix="MFO.Host"; desc.has_depth=true;
    OffscreenWorld *host_raw=OffscreenWorld::Create(graphics,app.GetECSContext(),desc).release();
    AutoDelete<OffscreenWorld> host(host_raw);
    ok=Check(host && rtm,"host creation failed") && ok;
    RenderTargetDesc dp=RenderTargetDesc::OffscreenColorDepth(64,64,"MFO.PerFrame");
    dp.attachment_mode=scene::RenderTargetAttachmentMode::PerFrame;
    RenderTargetDesc ds=RenderTargetDesc::OffscreenColorDepth(64,64,"MFO.Shared");
    ds.attachment_mode=scene::RenderTargetAttachmentMode::Shared;
    RenderTargetOwnership rt_p=rtm?rtm->Create(dp):RenderTargetOwnership{};
    RenderTargetOwnership rt_s=rtm?rtm->Create(ds):RenderTargetOwnership{};
    ok=Check((bool)rt_p && (bool)rt_s,"targets creation failed") && ok;
    if(ok)
    {
        EnsureCoreEcsSystems(host_raw->GetWorld(),rt_p.get());
        Entity *ce=host_raw->GetWorld()->CreateEntity<Entity>("MFOCamera");
        auto *cam=ce?host_raw->GetWorld()->GetOrCreateCamera(ce):nullptr;
        ok=Check(cam!=nullptr,"camera creation failed") && ok;
        if(ok)
        {
            cam->control_mode=CameraControlMode::ViewModel;
            cam->target=math::Vector3f(0,0,0); cam->distance=6.0f; cam->yaw=0.0f; cam->pitch=0.0f;
            cam->matrix_dirty=true; cam->is_main_camera=true;
            auto *pipe=dynamic_cast<InstanceRenderPipeline *>(
                host_raw->GetWorld()->PipelineRegistry().Get(InstanceRenderPipeline::kName));
            ok=Check(pipe!=nullptr,"instance pipeline missing") && ok;
            if(pipe)
            {
                ssbo::InstanceTransformBatchConfig cfg;
                cfg.orientation=ssbo::InstanceOrientationMode::ScreenParallel;
                uint32_t bi=pipe->CreateBatch(cfg,1,"MFO");
                ssbo::InstanceTransformRow row;
                ok=Check(pipe->GetBatch(bi) && pipe->GetBatch(bi)->AddInstance(row)!=InstanceBatch::InvalidInstanceIndex,
                         "instance batch failed") && ok;
            }
        }
    }
    if(ok)
    {
        uint64_t a=0,b=0,c=0,pb=0;
        ok=Render(host_raw,rt_p.get(),Color4f(0.9f,0.1f,0.1f,1.0f)) && Hash(rt_p.get(),a) && ok;
        ok=Render(host_raw,rt_p.get(),Color4f(0.1f,0.9f,0.1f,1.0f)) && Hash(rt_p.get(),b) && ok;
        ok=Check(a!=b,"consecutive frames produced identical readback") && ok;
        ok=Render(host_raw,rt_s.get(),Color4f(0.1f,0.1f,0.9f,1.0f)) && Hash(rt_s.get(),c) && ok;
        ok=Hash(rt_p.get(),pb) && ok;
        ok=Check(b==pb,"shared target render overwrote per-frame target") && ok;
        ok=Check(b!=c,"different targets produced identical pixels") && ok;
    }
    const auto prepared=app.PrepareClose();
    ok=Check(prepared.status==DeviceCloseStatus::GatePrepared,"prepare close failed") && ok;
    rt_p.reset(); rt_s.reset();
    if(host)
    {
        AnsiString reason;
        if(!host->DestroyDependents(reason)){ GLogError("[MultiframeOffscreen] destroy failed: %s",reason.c_str()); host.Discard(); ok=false; }
    }
    ok=Check(app.Close().IsTerminalSuccess(),"close failed") && ok;
    if(ok) GLogInfo(u8"=== TestMultiframeOffscreenGPU passed ===");
    return ok?0:1;
}

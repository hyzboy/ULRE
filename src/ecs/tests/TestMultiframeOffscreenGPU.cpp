#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include "InstanceTestSupport.h"
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/ecs/support/render/ShadowPassUse.h>
#include<hgl/render/vulkan/VKOffscreenRenderTarget.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>
#include<hgl/util/hash/FNV1a.h>

#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::world;
using namespace hgl::render::vulkan;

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

struct SubmittedClear
{
    hgl::render::vulkan::Queue *    queue = nullptr;
    GpuSubmissionToken  token{};
    Texture2D *         color = nullptr;
    Texture2D *         depth = nullptr;
};

static bool WaitProven(hgl::render::vulkan::Queue &queue,const GpuSubmissionToken &token)
{
    if(!token.IsValid())
        return false;

    for(int i=0;i<1000;++i)
    {
        if(queue.IsSubmissionComplete(token))
            return true;
        SleepSecond(0.01);
    }
    return false;
}

/// 直接录制一次真实清屏（可选颜色/深度），提交但不等待；
/// 用于验证多槽在途时每槽附件的内容与顺序，而不是仅验证提交对象创建成功。
static bool SubmitClear(OffscreenRenderTarget *rt,const Color4f &clear,float clear_depth,SubmittedClear &out)
{
    out=SubmittedClear{};
    if(!Check(rt!=nullptr,"slot target is null"))
        return false;

    RenderCmdBuffer *cmd=rt->BeginRender();
    if(!Check(cmd!=nullptr,"BeginRender failed"))
        return false;

    uint32_t refused=9;
    const FrameDiag diag=RecordShadowTargetUses(cmd,rt,&refused);
    if(!Check(diag.Ok() && 0u==refused,"RecordShadowTargetUses failed"))
        return false;

    out.color=rt->GetColorCount()>0?rt->GetColorTexture(0):nullptr;
    out.depth=rt->hasDepth()?rt->GetDepthTexture():nullptr;

    RenderPassOptions opts;
    opts.bind_color=rt->GetColorCount()>0;
    opts.bind_depth=rt->hasDepth();
    opts.load_color=false;
    opts.load_depth=false;
    opts.clear_depth_value=clear_depth;

    if(out.color)
    {
        cmd->SetClearColor(0,clear);
    }

    if(!Check(cmd->BeginRendering(rt,&opts),"BeginRendering failed"))
        return false;

    cmd->EndRenderingPresent(rt);

    rt->EndRender();

    out.queue=rt->GetQueue();
    if(!Check(out.queue!=nullptr,"slot queue is null"))
        return false;

    const SubmitResult res=rt->SubmitDetailed(nullptr,0u);
    if(!Check(res.IsSubmitted() && res.token.IsValid(),"SubmitDetailed failed"))
        return false;

    out.token=res.token;
    return true;
}

static uint32_t FindFrameSlot(OffscreenRenderTarget *rt,Texture2D *color,Texture2D *depth)
{
    if(!rt)
        return UINT32_MAX;

    if(rt->GetAttachmentFrameCount()<=1u)
        return 0u;

    for(uint32_t f=0;f<rt->GetAttachmentFrameCount();++f)
    {
        if(rt->GetColorCount()>0 && rt->GetFrameColorTexture(f)!=color)
            continue;
        if(rt->hasDepth() && rt->GetFrameDepthTexture(f)!=depth)
            continue;
        return f;
    }
    return UINT32_MAX;
}

static bool CheckColorTexture(Device *device,Texture2D *tex,uint32_t w,uint32_t h,float gray)
{
    ValueArray<uint8_t> px;
    TextureReadbackInfo info;
    if(!Check(ReadbackTexture(device,tex,px,&info),"explicit color texture readback failed"))
        return false;
    if(!Check(info.valid && info.width==w && info.height==h && info.pixel_size==4u
               && info.format==VK_FORMAT_R8G8B8A8_UNORM,
               "explicit color texture info mismatch"))
        return false;

    const int expected=int(gray*255.0f+0.5f);
    const uint8_t *data=px.GetData();
    for(uint32_t y=0;y<h;++y)
        for(uint32_t x=0;x<w;++x)
        {
            const uint8_t *p=data+size_t(y)*info.row_pitch+size_t(x)*info.pixel_size;
            for(uint32_t c=0;c<3;++c)
            {
                if(int(p[c])<expected-2 || int(p[c])>expected+2)
                {
                    GLogError("[MultiframeOffscreen] explicit color mismatch tex=%p fmt=%d pixel_size=%u pixel=(%u,%u) channel=%u got=%u expected=%d bytes=%02x %02x %02x %02x",
                              (void*)tex,int(info.format),info.pixel_size,x,y,c,unsigned(p[c]),expected,
                              unsigned(p[0]),unsigned(p[1]),unsigned(p[2]),info.pixel_size>3?unsigned(p[3]):0u);
                    return false;
                }
            }
        }
    return true;
}

static bool CheckDepthTexture(Device *device,Texture2D *tex,uint32_t w,uint32_t h,float expected)
{
    ValueArray<uint8_t> px;
    TextureReadbackInfo info;
    if(!Check(ReadbackTexture(device,tex,px,&info),"explicit depth texture readback failed"))
        return false;
    if(!Check(info.valid && info.is_depth && info.width==w && info.height==h
               && info.pixel_size==4u && info.format==VK_FORMAT_D32_SFLOAT,
               "explicit depth texture info mismatch"))
        return false;

    const uint8_t *data=px.GetData();
    for(uint32_t y=0;y<h;++y)
        for(uint32_t x=0;x<w;++x)
        {
            float value=0.0f;
            std::memcpy(&value,data+size_t(y)*info.row_pitch+size_t(x)*info.pixel_size,sizeof(float));
            if(value<expected-0.02f || value>expected+0.02f)
            {
                GLogError("[MultiframeOffscreen] explicit depth mismatch tex=%p pixel=(%u,%u) got=%f expected=%f",
                          (void*)tex,x,y,double(value),double(expected));
                return false;
            }
        }
    return true;
}

static bool TestPerFrameColorDepth(RenderTargetManager *rtm,Device *device)
{
    RenderTargetDesc desc=RenderTargetDesc::OffscreenColorDepth(64,64,"MFO.PF.ColorDepth",VK_FORMAT_D32_SFLOAT);
    desc.color_formats.Add(VK_FORMAT_R8G8B8A8_UNORM);
    desc.slot_count=2;
    desc.attachment_mode=scene::RenderTargetAttachmentMode::PerFrame;

    RenderTargetOwnership owner=rtm->Create(desc);
    auto *rt=dynamic_cast<OffscreenRenderTarget *>(owner.get());
    if(!Check(rt!=nullptr && rt->GetAttachmentFrameCount()==2u,"PF color+depth target must have 2 attachment sets"))
        return false;
    if(!Check(rt->GetFrameColorTexture(0) && rt->GetFrameColorTexture(1)
               && rt->GetFrameColorTexture(0)!=rt->GetFrameColorTexture(1)
               && rt->GetFrameDepthTexture(0) && rt->GetFrameDepthTexture(1)
               && rt->GetFrameDepthTexture(0)!=rt->GetFrameDepthTexture(1),
               "PF color+depth slots must own independent color and depth textures"))
        return false;

    SubmittedClear a{}, b{};
    if(!SubmitClear(rt,Color4f(0.80f,0.80f,0.80f,1.0f),0.25f,a))
        return false;
    // 不等待 a：第二次录制/提交必须落到另一槽，且不得等待第一槽的完成凭据。
    if(!SubmitClear(rt,Color4f(0.20f,0.20f,0.20f,1.0f),0.75f,b))
        return false;

    const uint32_t sa=FindFrameSlot(rt,a.color,a.depth);
    const uint32_t sb=FindFrameSlot(rt,b.color,b.depth);
    if(!Check(sa<2u && sb<2u && sa!=sb,"PF color+depth in-flight slots must alternate"))
        return false;
    if(!Check(WaitProven(*a.queue,a.token) && WaitProven(*b.queue,b.token),"PF color+depth tokens must complete"))
        return false;

    if(!CheckColorTexture(device,a.color,64,64,0.80f) || !CheckColorTexture(device,b.color,64,64,0.20f))
        return false;
    if(!CheckDepthTexture(device,a.depth,64,64,0.25f) || !CheckDepthTexture(device,b.depth,64,64,0.75f))
        return false;

    // 再读回第一槽，确认读取第二槽不会改写第一槽内容。
    if(!CheckColorTexture(device,a.color,64,64,0.80f) || !CheckDepthTexture(device,a.depth,64,64,0.25f))
        return false;

    // 槽复用：第三帧完成后，新槽内容正确且另一槽保留原值。
    SubmittedClear c{};
    if(!SubmitClear(rt,Color4f(0.50f,0.50f,0.50f,1.0f),0.50f,c))
        return false;
    const uint32_t sc=FindFrameSlot(rt,c.color,c.depth);
    if(!Check(sc==sa || sc==sb,"PF color+depth reuse must pick an existing slot"))
        return false;
    if(!Check(WaitProven(*c.queue,c.token),"PF color+depth reuse token must complete"))
        return false;
    if(!CheckColorTexture(device,c.color,64,64,0.50f) || !CheckDepthTexture(device,c.depth,64,64,0.50f))
        return false;

    const uint32_t so=(sc==sa)?sb:sa;
    const float other_gray=(sc==sa)?0.20f:0.80f;
    const float other_depth=(sc==sa)?0.75f:0.25f;
    if(!CheckColorTexture(device,rt->GetFrameColorTexture(so),64,64,other_gray)
       || !CheckDepthTexture(device,rt->GetFrameDepthTexture(so),64,64,other_depth))
        return false;

    return true;
}

static bool TestPerFrameColorOnly(RenderTargetManager *rtm,Device *device)
{
    RenderTargetDesc desc=RenderTargetDesc::OffscreenColorOnly(40,40,"MFO.PF.Color");
    desc.color_formats.Add(VK_FORMAT_R8G8B8A8_UNORM);
    desc.slot_count=2;
    desc.attachment_mode=scene::RenderTargetAttachmentMode::PerFrame;

    RenderTargetOwnership owner=rtm->Create(desc);
    auto *rt=dynamic_cast<OffscreenRenderTarget *>(owner.get());
    if(!Check(rt!=nullptr && rt->GetAttachmentFrameCount()==2u,"PF color-only target must have 2 attachment sets"))
        return false;
    if(!Check(rt->GetFrameColorTexture(0) && rt->GetFrameColorTexture(1)
               && rt->GetFrameColorTexture(0)!=rt->GetFrameColorTexture(1),
               "PF color-only slots must own independent color textures"))
        return false;

    SubmittedClear a{}, b{};
    if(!SubmitClear(rt,Color4f(0.75f,0.75f,0.75f,1.0f),0.0f,a)
       || !SubmitClear(rt,Color4f(0.25f,0.25f,0.25f,1.0f),0.0f,b))
        return false;
    const uint32_t sa=FindFrameSlot(rt,a.color,nullptr);
    const uint32_t sb=FindFrameSlot(rt,b.color,nullptr);
    if(!Check(sa<2u && sb<2u && sa!=sb,"PF color-only in-flight slots must alternate"))
        return false;
    if(!Check(WaitProven(*a.queue,a.token) && WaitProven(*b.queue,b.token),"PF color-only tokens must complete"))
        return false;
    if(!CheckColorTexture(device,rt->GetFrameColorTexture(sa),40,40,0.75f)
       || !CheckColorTexture(device,rt->GetFrameColorTexture(sb),40,40,0.25f))
        return false;

    float slot_value[2]={0.0f,0.0f};
    slot_value[sa]=0.75f;
    slot_value[sb]=0.25f;
    for(uint32_t round=0;round<4u;++round)
    {
        const float value=0.35f+0.15f*float(round);
        SubmittedClear c{};
        if(!SubmitClear(rt,Color4f(value,value,value,1.0f),0.0f,c))
            return false;
        const uint32_t sc=FindFrameSlot(rt,c.color,nullptr);
        if(!Check(sc<2u,"PF color-only reuse slot index out of range"))
            return false;
        if(!Check(WaitProven(*c.queue,c.token),"PF color-only reuse token must complete"))
            return false;
        slot_value[sc]=value;
        if(!CheckColorTexture(device,rt->GetFrameColorTexture(0),40,40,slot_value[0])
           || !CheckColorTexture(device,rt->GetFrameColorTexture(1),40,40,slot_value[1]))
            return false;
    }
    return true;
}

static bool TestPerFrameDepthOnly(RenderTargetManager *rtm,Device *device)
{
    RenderTargetDesc desc=RenderTargetDesc::OffscreenDepthOnly(48,32,"MFO.PF.Depth",VK_FORMAT_D32_SFLOAT);
    desc.slot_count=2;
    desc.attachment_mode=scene::RenderTargetAttachmentMode::PerFrame;

    RenderTargetOwnership owner=rtm->Create(desc);
    auto *rt=dynamic_cast<OffscreenRenderTarget *>(owner.get());
    if(!Check(rt!=nullptr && rt->GetColorCount()==0u && rt->hasDepth() && rt->GetAttachmentFrameCount()==2u,
               "PF depth-only target must have 2 independent depth attachment sets"))
        return false;
    if(!Check(rt->GetFrameDepthTexture(0) && rt->GetFrameDepthTexture(1)
               && rt->GetFrameDepthTexture(0)!=rt->GetFrameDepthTexture(1),
               "PF depth-only slots must own independent depth textures"))
        return false;

    SubmittedClear a{}, b{};
    if(!SubmitClear(rt,Color4f(0,0,0,1),0.25f,a)
       || !SubmitClear(rt,Color4f(0,0,0,1),0.75f,b))
        return false;
    const uint32_t sa=FindFrameSlot(rt,nullptr,a.depth);
    const uint32_t sb=FindFrameSlot(rt,nullptr,b.depth);
    if(!Check(sa<2u && sb<2u && sa!=sb,"PF depth-only in-flight slots must alternate"))
        return false;
    if(!Check(WaitProven(*a.queue,a.token) && WaitProven(*b.queue,b.token),"PF depth-only tokens must complete"))
        return false;
    if(!CheckDepthTexture(device,a.depth,48,32,0.25f) || !CheckDepthTexture(device,b.depth,48,32,0.75f))
        return false;
    if(!CheckDepthTexture(device,b.depth,48,32,0.75f) || !CheckDepthTexture(device,a.depth,48,32,0.25f))
        return false;
    return true;
}

static bool TestSharedMultiSlot(RenderTargetManager *rtm,Device *device)
{
    RenderTargetDesc desc=RenderTargetDesc::OffscreenColorOnly(32,32,"MFO.SharedMulti");
    desc.color_formats.Add(VK_FORMAT_R8G8B8A8_UNORM);
    desc.slot_count=2;
    desc.attachment_mode=scene::RenderTargetAttachmentMode::Shared;

    RenderTargetOwnership owner=rtm->Create(desc);
    auto *rt=dynamic_cast<OffscreenRenderTarget *>(owner.get());
    if(!Check(rt!=nullptr && rt->GetAttachmentFrameCount()==1u,"Shared multi-slot must keep one attachment set"))
        return false;
    if(!Check(rt->GetFrameColorTexture(0)==rt->GetFrameColorTexture(1),
               "Shared multi-slot must expose the same attachment on every slot"))
        return false;

    SubmittedClear a{}, b{};
    if(!SubmitClear(rt,Color4f(0.80f,0.80f,0.80f,1.0f),0.0f,a)
       || !SubmitClear(rt,Color4f(0.20f,0.20f,0.20f,1.0f),0.0f,b))
        return false;
    if(!Check(a.color==b.color && a.token.IsValid() && b.token.IsValid(),
               "Shared multi-slot submissions must share attachment but own distinct tokens"))
        return false;
    if(!Check(WaitProven(*a.queue,a.token) && WaitProven(*b.queue,b.token),"Shared tokens must complete"))
        return false;
    // 同队列按提交顺序执行：后一次写覆盖共享附件，最终内容必须是后一帧。
    if(!CheckColorTexture(device,rt->GetFrameColorTexture(0),32,32,0.20f))
        return false;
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
    dp.slot_count=2;
    dp.attachment_mode=scene::RenderTargetAttachmentMode::PerFrame;
    RenderTargetDesc ds=RenderTargetDesc::OffscreenColorDepth(64,64,"MFO.Shared");
    ds.slot_count=2;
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
    instance_test::Harness test_batches(pipe);
            ok=Check(pipe!=nullptr,"instance pipeline missing") && ok;
            if(pipe)
            {
                ssbo::InstanceTransformBatchConfig cfg;
                cfg.orientation=ssbo::InstanceOrientationMode::ScreenParallel;
                uint32_t bi=test_batches.CreateBatch(cfg,1,"MFO");
                ssbo::InstanceTransformRow row;
                ok=Check(test_batches.GetBatch(bi) && test_batches.AddBatchInstance(bi,row)!=InstanceBatch::InvalidInstanceIndex,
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
    if(ok && graphics && graphics->GetDevice())
    {
        ok=Check(TestPerFrameColorDepth(rtm,graphics->GetDevice()),"multi-slot PF color+depth failed") && ok;
        ok=Check(TestPerFrameColorOnly(rtm,graphics->GetDevice()),"multi-slot PF color-only failed") && ok;
        ok=Check(TestPerFrameDepthOnly(rtm,graphics->GetDevice()),"multi-slot PF depth-only failed") && ok;
        ok=Check(TestSharedMultiSlot(rtm,graphics->GetDevice()),"multi-slot Shared failed") && ok;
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

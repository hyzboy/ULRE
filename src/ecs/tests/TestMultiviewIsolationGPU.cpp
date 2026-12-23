#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include "InstanceTestSupport.h"
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/RenderTargetManager.h>
#include <hgl/scene/render/RenderTargetDesc.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/world/assembly/OffscreenWorld.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/Smart.h>
#include <hgl/util/hash/FNV1a.h>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace
{
    bool Check(bool v, const char *m)
    {
        if(!v) GLogError("[MultiviewIsolation] %s",m);
        return v;
    }

    bool Capture(IRenderTarget *rt, uint32_t w, uint32_t h, uint64_t &hash, uint32_t &changed)
    {
        ValueArray<uint8_t> px;
        TextureReadbackInfo info;
        if(!Check(ReadbackColorTarget(rt,px,0,&info),"readback failed")
           || !Check(info.valid && info.width==w && info.height==h && info.pixel_size>=3,"unexpected image info"))
            return false;
        const uint8_t *data=px.GetData();
        const uint8_t *corner=data;
        changed=0;
        for(uint32_t y=0;y<h;++y)
            for(uint32_t x=0;x<w;++x)
            {
                const uint8_t *p=data+y*info.row_pitch+x*info.pixel_size;
                if(p[0]!=corner[0]||p[1]!=corner[1]||p[2]!=corner[2]) ++changed;
            }
        hgl::hash::FNV1aHasher64 h64;
        h64.AppendBytes(data,size_t(info.row_pitch)*h);
        hash=uint64_t(h64);
        return true;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMultiviewIsolationGPU"));
    AppFramework app(OS_TEXT("TestMultiviewIsolationGPU"));
    if(!app.Init(128,128))
    {
        const bool env_unavailable=app.IsInitEnvironmentUnavailable();
        if(env_unavailable)
        {
            GLogWarning("[MultiviewIsolation] no graphics session/Vulkan device; skipping");
        }
        else
        {
            GLogError("[MultiviewIsolation] AppFramework::Init failed (failure=%d)",
                      static_cast<int>(app.GetInitFailure()));
        }
        (void)app.Close();
        return env_unavailable?77:1;
    }

    bool ok=true;
    auto *graphics=app.GetECSContext()->Environment().GetGraphicsContext();
    auto *rtm=graphics ? graphics->GetRenderTargetManager() : nullptr;
    OffscreenWorldDesc desc;
    desc.width=96; desc.height=96; desc.name="MultiviewHost"; desc.resource_prefix="MultiviewHost";
    desc.has_depth=true;
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics,app.GetECSContext(),desc).release());
    ok=Check(host && host->GetRenderTarget() && rtm,"host world creation failed");

    RenderTargetDesc d0=RenderTargetDesc::OffscreenColorDepth(64,64,"MultiviewIsolation.A");
    RenderTargetDesc d1=RenderTargetDesc::OffscreenColorDepth(96,80,"MultiviewIsolation.B");
    RenderTargetOwnership rt0=rtm?rtm->Create(d0):RenderTargetOwnership{};
    RenderTargetOwnership rt1=rtm?rtm->Create(d1):RenderTargetOwnership{};
    ok=Check((bool)rt0 && (bool)rt1,"extra render targets creation failed") && ok;

    ECSContext *world=host?host->GetWorld():nullptr;
    if(ok)
    {
        {
            EnsureCoreEcsSystems(world,host->GetRenderTarget());
            Entity *entity0=world->CreateEntity<Entity>("ViewA");
            auto *cam0=world->GetOrCreateCamera(entity0);
            auto *cam1=world->GetOrCreateCamera(world->CreateEntity<Entity>("ViewB"));
            ok=Check(entity0 && cam0 && cam1,"cameras creation failed") && ok;
            if(ok)
            {
                for(auto *cam : {cam0,cam1})
                {
                    cam->control_mode=CameraControlMode::ViewModel;
                    cam->target=math::Vector3f(0,0,0);
                    cam->distance=6.0f;
                    cam->yaw=0.0f; cam->pitch=0.0f;
                    cam->matrix_dirty=true;
                    cam->viewport_info=host->GetRenderTarget()->GetViewportInfo();
                }
                cam0->is_main_camera=true;
                cam1->yaw=0.75f;
                cam1->viewport_info=rt1->GetViewportInfo();

                auto *pipeline=dynamic_cast<InstanceRenderPipeline *>(
                    world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
    instance_test::Harness test_batches(pipeline);
                ok=Check(pipeline!=nullptr,"instance pipeline missing") && ok;
                if(ok)
                {
                    ssbo::InstanceTransformBatchConfig cfg;
                    cfg.orientation=ssbo::InstanceOrientationMode::ScreenParallel;
                    uint32_t batch=test_batches.CreateBatch(cfg,1,"MultiviewBatch");
                    ssbo::InstanceTransformRow row;
                    ok=Check(test_batches.GetBatch(batch) && test_batches.AddBatchInstance(batch,row)!=InstanceBatch::InvalidInstanceIndex,
                             "instance batch creation failed") && ok;
                    if(ok)
                    {
                        TargetPassRequest a{}; a.target=rt0.get(); a.camera=cam0; a.delta_time=0.016f;
                        TargetPassRequest b{}; b.target=rt1.get(); b.camera=cam1; b.delta_time=0.016f;
                        for(uint32_t i=0;i<3;++i)
                        {
                            world->RenderTo(a);
                            world->RenderTo(b);
                            world->RenderTo(b); // 重复视图顺序，检查 A 不被后一个视图覆盖
                        }
                        uint64_t refA=0,refB=0; uint32_t changedA=0,changedB=0;
                        ok=Capture(rt0.get(),64,64,refA,changedA) && Capture(rt1.get(),96,80,refB,changedB) && ok;
                        ok=Check(changedA>32 && changedB>32,"views produced blank images") && ok;
                        ok=Check(refA!=refB,"different views must produce distinguishable reference summaries") && ok;

                        // 反序与重复视图：后一个视图不得改写前一个视图已提交的 RT。
                        ok=world->RenderTo(b) && ok;
                        uint64_t h0=0; uint32_t c0=0;
                        ok=Capture(rt0.get(),64,64,h0,c0) && ok;
                        ok=Check(refA==h0,"later view B overwrote view A RT") && ok;
                        ok=world->RenderTo(a) && ok;
                        uint64_t h1=0; uint32_t c1=0;
                        ok=Capture(rt1.get(),96,80,h1,c1) && ok;
                        ok=Check(refB==h1,"later view A overwrote view B RT") && ok;

                        // 批次启用/禁用：禁用后画面变化，恢复后回到参考摘要，且不影响另一视图。
                        test_batches.SetBatchEnabled(batch,false);
                        ok=world->RenderTo(a) && ok;
                        uint64_t hDisabled=0; uint32_t cDisabled=0;
                        ok=Capture(rt0.get(),64,64,hDisabled,cDisabled) && ok;
                        ok=Check(hDisabled!=refA,"disabling instance batch did not change view A") && ok;
                        ok=Capture(rt1.get(),96,80,h1,c1) && ok;
                        ok=Check(h1==refB,"batch disable changed another view's RT") && ok;
                        test_batches.SetBatchEnabled(batch,true);
                        ok=world->RenderTo(a) && ok;
                        uint64_t hRestored=0; uint32_t cRestored=0;
                        ok=Capture(rt0.get(),64,64,hRestored,cRestored) && ok;
                        ok=Check(hRestored==refA,"re-enabling batch did not restore view A") && ok;

                        // 相机矩阵更新：只改变视图 B 的相机参数，不应污染视图 A。
                        cam1->yaw=1.25f;
                        cam1->distance=7.0f;
                        cam1->matrix_dirty=true;
                        ok=world->RenderTo(b) && ok;
                        uint64_t refBChanged=0; uint32_t cBChanged=0;
                        ok=Capture(rt1.get(),96,80,refBChanged,cBChanged) && ok;
                        ok=Check(refBChanged!=refB && cBChanged>32,"camera matrix update did not refresh view B") && ok;
                        ok=world->RenderTo(a) && ok;
                        uint64_t hA=0; uint32_t cA=0;
                        ok=Capture(rt0.get(),64,64,hA,cA) && ok;
                        ok=Check(hA==refA,"view B camera update overwrote view A RT") && ok;
                        ok=Capture(rt1.get(),96,80,h1,c1) && ok;
                        ok=Check(h1==refBChanged,"view A render overwrote updated view B RT") && ok;
                        refB=refBChanged;

                        // 相机重建：销毁并重建视图 A 的宿主实体/相机，恢复同参数后与参考摘要一致。
                        if(entity0)
                        {
                            world->DestroyEntity(entity0);
                            entity0=nullptr;
                        }
                        Entity *rebuiltEntity=world->CreateEntity<Entity>("ViewA_Rebuilt");
                        auto *cam0b=world->GetOrCreateCamera(rebuiltEntity);
                        ok=Check(cam0b!=nullptr,"camera rebuild failed") && ok;
                        if(cam0b)
                        {
                            cam0=cam0b;
                            cam0->control_mode=CameraControlMode::ViewModel;
                            cam0->target=math::Vector3f(0,0,0);
                            cam0->distance=6.0f;
                            cam0->yaw=0.0f; cam0->pitch=0.0f;
                            cam0->matrix_dirty=true;
                            cam0->viewport_info=host->GetRenderTarget()->GetViewportInfo();
                            cam0->is_main_camera=true;
                            a.camera=cam0;
                            ok=world->RenderTo(a) && ok;
                            uint64_t hRebuilt=0; uint32_t cRebuilt=0;
                            ok=Capture(rt0.get(),64,64,hRebuilt,cRebuilt) && ok;
                            ok=Check(hRebuilt==refA,"rebuilt camera did not reproduce reference view A") && ok;
                            ok=Capture(rt1.get(),96,80,h1,c1) && ok;
                            ok=Check(h1==refB,"camera rebuild overwrote view B RT") && ok;
                        }

                        // 单视图 RT resize：仅视图 B 改尺寸并更新 viewport，视图 A 保持原摘要与尺寸。
                        ok=Check(rtm->Resize(rt1.get(),112,88),"single view RT resize failed") && ok;
                        ok=Check(rt1->GetExtent().width==112 && rt1->GetExtent().height==88,"resized view extent mismatch") && ok;
                        cam1->viewport_info=rt1->GetViewportInfo();
                        cam1->matrix_dirty=true;
                        ok=world->RenderTo(b) && ok;
                        uint64_t refBResized=0; uint32_t cBResized=0;
                        ok=Capture(rt1.get(),112,88,refBResized,cBResized) && ok;
                        ok=Check(cBResized>32 && refBResized!=refB,"resized view B did not produce valid new content") && ok;
                        ok=world->RenderTo(a) && ok;
                        uint64_t hAAfterResize=0; uint32_t cAAfterResize=0;
                        ok=Capture(rt0.get(),64,64,hAAfterResize,cAAfterResize) && ok;
                        ok=Check(hAAfterResize==refA && rt0->GetExtent().width==64 && rt0->GetExtent().height==64,
                                 "view B resize changed view A") && ok;
                        ok=Capture(rt1.get(),112,88,h1,c1) && ok;
                        ok=Check(h1==refBResized,"view A render overwrote resized view B RT") && ok;
                    }
                }
            }
        }
    }
    const auto prepared=app.PrepareClose();
    ok=Check(prepared.status==DeviceCloseStatus::GatePrepared,"prepare close failed") && ok;
    rt0.reset(); rt1.reset();
    if(host)
    {
        AnsiString reason;
        if(!host->DestroyDependents(reason))
        {
            GLogError("[MultiviewIsolation] DestroyDependents failed: %s",reason.c_str());
            host.Discard();
            ok=false;
        }
    }
    ok=Check(app.Close().IsTerminalSuccess(),"close failed") && ok;
    if(ok) GLogInfo(u8"=== TestMultiviewIsolationGPU passed ===");
    return ok?0:1;
}

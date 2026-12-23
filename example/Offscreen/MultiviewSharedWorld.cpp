#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include <hgl/ecs/components/InstanceBatchComponent.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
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
        GLogWarning("[MultiviewIsolation] no Vulkan device/window; skipping");
        (void)app.Close();
        return 77;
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
            auto *cam0=world->GetOrCreateCamera(world->CreateEntity<Entity>("ViewA"));
            auto *cam1=world->GetOrCreateCamera(world->CreateEntity<Entity>("ViewB"));
            ok=Check(cam0 && cam1,"cameras creation failed") && ok;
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
                ok=Check(pipeline!=nullptr,"instance pipeline missing") && ok;
                if(ok)
                {
                    Entity *batch_entity=world->CreateEntity<Entity>("MultiviewBatch");
                    ok=Check(batch_entity!=nullptr,"instance batch entity creation failed") && ok;
                    InstanceBatchComponent *batch_component=batch_entity
                        ? batch_entity->AddComponent<InstanceBatchComponent>() : nullptr;
                    ok=Check(batch_component!=nullptr,"instance batch component creation failed") && ok;
                    if(ok)
                    {
                        const TransformAccessor transform=world->Spatial().GetTransform(
                            world->Spatial().CreateTransform(batch_entity->GetEntityID(),Mobility::Static));
                        if(transform.IsValid())
                            transform.SetLocalTRS(glm::vec3(0.0f),glm::quat(1.0f,0.0f,0.0f,0.0f),glm::vec3(1.0f));
                        batch_component->config.orientation=ssbo::InstanceOrientationMode::ScreenParallel;
                        batch_component->capacity=1u;
                        batch_component->cast_shadow=false;
                        batch_component->receive_shadow=false;
                        ssbo::InstanceTransformRow row;
                        batch_component->SetRows(&row,1u);
                    }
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
                        uint64_t h0a=0,h1=0; uint32_t c0=0,c1=0;
                        ok=Capture(rt0.get(),64,64,h0a,c0) && Capture(rt1.get(),96,80,h1,c1) && ok;
                        ok=Check(c0>32 && c1>32,"views produced blank images") && ok;

                        world->RenderTo(b);
                        uint64_t h0b=0; uint32_t c0b=0;
                        ok=Capture(rt0.get(),64,64,h0b,c0b) && ok;
                        ok=Check(h0a==h0b,"later view overwrote earlier RT") && ok;

                        // 视图 A 再次渲染，检查 viewport/RT 变化不污染视图 B。
                        ok=Check(world->RenderTo(a), "view A render failed") && ok;
                        uint64_t h1b=0; uint32_t c1b=0;
                        ok=Capture(rt1.get(),96,80,h1b,c1b) && ok;
                        ok=Check(h1==h1b,"view A overwrote view B RT") && ok;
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

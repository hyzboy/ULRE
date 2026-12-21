#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include<hgl/render/vulkan/buffer/StructView.h>
#include<cstdlib>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/support/pipeline/RenderResource.h>
#include<hgl/ecs/systems/render/frame/RenderTargetSystem.h>
#include<hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/core/render/MaterialBatch.h>
#include<hgl/ecs/core/render/RenderItem.h>
#include<hgl/ecs/core/render/PrimitiveRenderItem.h>
#include<hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/VKBindlessTextureManager.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/SSBOBufferRegistry.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/module/EnvironmentManager.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/render/RenderContext.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<cstdint>
#include<cstring>
#include<unordered_set>
#include<string>



namespace hgl::ecs
{
    namespace
    {
        scene::BufferManager *GetBufferManager(hgl::ecs::ECSContext *ctx)
        {
            if (!ctx)
                return nullptr;

            if (auto *rc = ctx->Environment().GetRenderContext())
            {
                if (auto *gc = rc->GetGraphicsContext())
                    return gc->GetBufferManager();
            }

            if (auto *gc = ctx->Environment().GetGraphicsContext())
                return gc->GetBufferManager();

            return nullptr;
        }

        scene::SSBOBufferRegistry *GetSSBOBufferRegistry(hgl::ecs::ECSContext *ctx)
        {
            if (!ctx)
                return nullptr;

            if (auto *rc = ctx->Environment().GetRenderContext())
            {
                if (auto *gc = rc->GetGraphicsContext())
                    return gc->GetSSBOBufferRegistry();
            }

            if (auto *gc = ctx->Environment().GetGraphicsContext())
                return gc->GetSSBOBufferRegistry();

            return nullptr;
        }

    }

    RenderSceneUBOSystem::RenderSceneUBOSystem(const std::string& name)
        : RenderSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderFrameSync);
    }

    RenderSceneUBOSystem::~RenderSceneUBOSystem()
    {
        ReleaseViewportUBO();
    }

    void RenderSceneUBOSystem::EnsureViewportUBO()
    {
        if (viewport_ubo || !context)
            return;

        auto *bm = GetBufferManager(context);
        if (!bm)
            return;

        // BDA：viewport 数据自 S2 起经 global_addresses.addr_viewport 解引用（单份 buffer ⇒
        // 全帧槽同址），不再吃 Scene 集绑定 ⇒ 必须以带 SHADER_DEVICE_ADDRESS usage 的方式创建
        //（只有 CreateSSBO 带该 usage）。
        auto *buf = bm->CreateSSBO("ViewportInfoUBO", ::hgl::render::vulkan::StructView<::hgl::render::ViewportInfo>::GetSize());
        if (!buf)
            return;

        buf->SetUpdateClass(::hgl::render::vulkan::BufferUpdateClass::CriticalPerFrame);
        viewport_ubo = ::hgl::render::vulkan::StructView<::hgl::render::ViewportInfo>::Create(buf, false);
        if (!viewport_ubo)
            return;

        uint32_t w = pending_viewport_width;
        uint32_t h = pending_viewport_height;
        if (w == 0 && h == 0)
        {
            auto *rt = context->Environment().GetRenderTarget();
            if (rt) { w = rt->GetExtent().width; h = rt->GetExtent().height; }
        }
        viewport_ubo->Data()->Set(w, h);
        viewport_ubo->MarkDirty();

        // 地址进表：**在物化处注册**（地址唯一会变的地方，取不到即 fail-fast）。viewport 是
        // 单份 buffer（内容按 pass/RT 覆盖写、地址恒定）⇒ 一个地址写满所有帧槽。
        scene::GraphicsContext *gc = nullptr;
        if (auto *rc = context->Environment().GetRenderContext())
            gc = rc->GetGraphicsContext();
        if (!gc)
            gc = context->Environment().GetGraphicsContext();

        auto *registry = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        if (!registry)
        {
            MLogErrorF(ECSRenderSystems,"[SceneUBO] viewport 地址入表失败：GlobalSSBOBufferRegistry 不可用");
            ReleaseViewportUBO();
            return;
        }

        const uint64_t viewport_addr =
            gc->GetDevice()->GetBufferDeviceAddressAligned16(buf->GetBuffer());
        if (viewport_addr == 0)
        {
            // 取不到地址 = shader 解引用 0 基址（UB）⇒ fail-fast（0 校验层消息抓不到这类崩）
            MLogErrorF(ECSRenderSystems,"[SceneUBO] viewport 取不到设备地址（usage / 16B 对齐）");
            ReleaseViewportUBO();
            return;
        }

        registry->SetViewportAddress(viewport_addr);
        MLogInfoF(ECSRenderSystems,"[SceneUBO] viewport addr=0x{:X} 入表（全帧槽）",
                 (unsigned long long)viewport_addr);
    }

    void RenderSceneUBOSystem::ReleaseViewportUBO()
    {
        if (!viewport_ubo)
            return;

        auto *buf = viewport_ubo->GetBuffer();
        delete viewport_ubo;
        viewport_ubo = nullptr;

        if (buf)
        {
            if (auto *bm = GetBufferManager(context))
            {
                // Failed ⇒ 一字未改，责任仍在调用方；必须上报而不是静默丢弃。
                if (bm->ReleaseByHandle(buf->GetHandle(), buf->GetBufferKind(), "scene-ubo") == scene::BufferReleaseStatus::Failed)
                    MLogErrorF(ECSRenderSystems,"[SceneUBO] viewport 缓冲释放被拒（身份未变），责任仍在系统侧");
            }
        }
    }

    // 全局地址表（SSBO，经 pc_root.addr_global_addresses 寻址）里已不再有渲染项 / 绘制项字段：
    // 它们是**世界私有** buffer 的地址，随世界表（WorldAddresses）下发 —— 见
    // doc/world-addresses-and-camera-model-plan.md §1 与 ECSContext::SyncWorldAddresses()。

    void RenderSceneUBOSystem::CommitViewportUBO()
    {
        EnsureViewportUBO();
        if (!viewport_ubo)
            return;

        if (context)
        {
            if (auto *rt = context->Environment().GetRenderTarget())
            {
                if (const auto *vi = rt->GetViewportInfo())
                {
                    viewport_ubo->Update(*vi);
                    viewport_ubo->Commit();
                    return;
                }
            }
        }

        // 视图三件套契约：pass 开始固定写入，extent 取 pending 或当前 RT
        uint32_t w = pending_viewport_width;
        uint32_t h = pending_viewport_height;
        if ((w == 0 && h == 0) && context)
        {
            if (auto *rt = context->Environment().GetRenderTarget())
            {
                w = rt->GetExtent().width;
                h = rt->GetExtent().height;
            }
        }

        if (w == 0 || h == 0)
            return;

        ::hgl::render::ViewportInfo vi{};
        vi.Set(w, h);
        viewport_ubo->Update(vi);    // 拷贝数据 + 置脏
        viewport_ubo->Commit();      // 标脏交 L2（上传/直写由 RenderBufferUploadSystem 统一处理）
    }

    ::hgl::render::ViewportInfo *RenderSceneUBOSystem::GetViewportInfo()
    {
        if (context)
        {
            if (auto *rt = context->Environment().GetRenderTarget())
                return rt->GetViewportInfo();
        }

        if (!viewport_ubo)
            EnsureViewportUBO();

        return viewport_ubo ? viewport_ubo->Data() : nullptr;
    }

    void RenderSceneUBOSystem::SetViewportExtent(uint32_t w, uint32_t h)
    {
        pending_viewport_width  = w;
        pending_viewport_height = h;

        if (viewport_ubo)
        {
            viewport_ubo->Data()->Set(w, h);
            viewport_ubo->MarkDirty();
        }
    }

    uint32_t RenderSceneUBOSystem::RegisterTextureResource(const std::string &resource_id,
                                                                    ::hgl::render::vulkan::Texture *tex,
                                                                    ::hgl::render::vulkan::BindlessTextureManager *bindless_mgr)
    {
        if (!tex || !bindless_mgr)
            return 0;

        std::string rid = resource_id;
        if (rid.empty())
            rid = BuildTextureResourceId(tex);

        if (rid.empty())
            return 0;

        const uint32_t handle = bindless_mgr->RegisterTexture(tex);
        if (handle == 0)
            return 0;

        const AnsiString key(rid.c_str());
        if (uint32_t *existing = materialization_resource_handles.GetValuePointer(key))
            *existing = handle;
        else
            materialization_resource_handles.Add(key, handle);

        return handle;
    }

    uint32_t RenderSceneUBOSystem::GetBindlessHandle(const AnsiString &resource_id) const
    {
        if (resource_id.IsEmpty())
            return 0;

        const uint32_t *handle = materialization_resource_handles.GetValuePointer(resource_id);
        return handle ? *handle : 0;
    }

    void RenderSceneUBOSystem::Update(float /*deltaTime*/)
    {
        SyncBindingsForCurrentCommand();
    }

    void RenderSceneUBOSystem::RenderCommand(::hgl::render::vulkan::RenderCmdBuffer *cmd, float /*deltaTime*/)
    {
        // Critical for RenderDrawOnly path: Update() is not called there.
        SyncBindingsForCurrentCommand();
    }

    void RenderSceneUBOSystem::SyncBindingsForCurrentCommand()
    {
        if (!context)
            return;

        // 2026-10-10（审计 §1.1）：原 `ApplyResourceLayoutBindings()`（空体 + 「无绑定可推」说明）
        // 与 `ResolveViewportUBO()` 已删除 —— 全局地址表 BDA 化后确实无可推字段：Scene 集已于 S3 整体退场；
        // viewport 地址在全局表内，shader 经 global_addresses 解引用；世界私有各列地址
        // 由**世界表**（WorldAddresses）随 ECSContext::SetFrameIndex 写本帧槽；per-material
        // apply_requirement / MP / 批覆盖那段绑定时代死段已随 desc_manager 退役整删（2026-09-08）。
        // 留下的是**真动作**：物化本帧 viewport UBO。
        EnsureViewportUBO();
    }


}

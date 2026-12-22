#include<hgl/world/assembly/OffscreenWorld.h>
#include <hgl/render/vulkan/VkFwd.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/scene/render/RenderContext.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/assets/TextureURI.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/systems/render/frame/RenderTargetSystem.h>
#include<hgl/ecs/systems/render/collect/RenderCollectSystem.h>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/utf.h>
#include<stdlib.h>



namespace hgl::render
{
struct ViewportInfo;
}

namespace hgl::world
{
    namespace
    {
        /// 连续多少帧资源未就绪后打印一次告警（避免每帧刷屏，又不至于静默失败）
        constexpr uint32_t kPendingWarnFrames = 120;
    }

    struct OffscreenWorld::Impl
    {
        scene::GraphicsContext *   gc_              = nullptr;
        ecs::ECSContext *          main_world_      = nullptr;
        scene::RenderContext *     render_context_  = nullptr;

        /// RT 的 RAII 句柄；声明在 world_ 之前，故析构时晚于 world_ 释放
        scene::RenderTargetOwnership  rt_;

        /// 本世界 pass 的剔除模式（取自 desc，显式声明）
        ecs::CullMode       cull_mode_       = ecs::CullMode::Inherit;

        /// 离屏输出是否已产出可采样内容（生产侧就绪位，供下游 `CanRender` 使用）
        bool                content_ready_   = false;

        /// 本 RT 的名字（`RenderTargetDesc::name` 的 OSString 形式，用于寻址 rt: 句柄）
        OSString            rt_name_;

        /// 等待资源就绪的帧数（诊断用：长时间不就绪时打印一次告警）
        uint32_t            pending_frames_  = 0;

        std::unique_ptr<ecs::ECSContext> world_;

        /// R2-D：`DestroyDependents()` 的幂等位（Blocked 时保持 false 以便重试）
        bool dependents_destroyed_ = false;

        std::shared_ptr<ecs::RenderTargetSystem>            rt_system_;
        std::shared_ptr<ecs::RenderCollectSystem>  collect_system_;
        std::shared_ptr<ecs::RenderSceneUBOSystem>          ubo_system_;
        std::shared_ptr<ecs::CameraSystem>                  camera_system_;
    };

    OffscreenWorld::OffscreenWorld() : impl_(std::make_unique<Impl>())
    {
    }

    std::unique_ptr<OffscreenWorld> OffscreenWorld::Create(scene::GraphicsContext *gc,
                                                           ecs::ECSContext *main_world,
                                                           const OffscreenWorldDesc &desc)
    {
        auto world = std::unique_ptr<OffscreenWorld>(new OffscreenWorld());

        if(!world->Init(gc, main_world, desc))
            return nullptr;

        return world;
    }

    OffscreenWorld::~OffscreenWorld()
    {
        // R2-D：三段析构顺序上移到 `DestroyDependents()`，宿主可在设备关闭序列内显式调用；
        // 这里只是兜底 —— 顺序敏感的注释与幂等语义都集中在那一个函数里。
        AnsiString reason;
        if(!DestroyDependents(reason))
        {
            MLogFatalF(WorldAssembly, "[OffscreenWorld] destruction after unsuccessful close: {}",
                       reason.c_str());
            ::abort();
        }
    }

    bool OffscreenWorld::DestroyDependents(AnsiString &io_reason)
    {
        if(impl_->dependents_destroyed_)
            return true;

        // 1. 本类持有的四个系统 shared_ptr 必须在 ECSContext 存活时先放掉。
        //    `ecs::System::context` 是裸指针，若 ECSContext 已销毁而这里还持有最后一个
        //    引用，系统析构路径（如 ~RenderSceneUBOSystem → ReleaseViewportUBO →
        //    GetBufferManager(context) → context->Environment().GetRenderContext()）会解引用悬垂 context：
        //    RenderToTexture 系列实测 AV @ 0xFEEEFEEE。
        //    放掉后系统仍由 ECSContext 自身的 shared_ptr 持有，最终在 Close 内销毁，
        //    那时 context 仍是有效对象。
        impl_->camera_system_.reset();
        impl_->ubo_system_.reset();
        impl_->collect_system_.reset();
        impl_->rt_system_.reset();

        // 2. ECSContext 显式关闭（其 RenderSystemCore 持有 RT 指针）；
        //    未达终态就不释放 world_，让整棵依赖树保活并可重试。
        if(impl_->world_)
        {
            const ::hgl::render::vulkan::DeviceCloseReport report = impl_->world_->Close();
            if(!report.IsTerminalSuccess())
            {
                io_reason = AnsiString("world close not terminal at stage ")
                    + AnsiString(::hgl::render::vulkan::DeviceCloseStageName(report.stage))
                    + ": " + report.reason;
                return false;
            }

            impl_->world_.reset();
        }

        // Close above proves device quiescence. The shared managers must not
        // retain this target's queue after the target destroys it.
        ::hgl::render::vulkan::Queue *queue = impl_->rt_ ? impl_->rt_->GetQueue() : nullptr;
        if(queue && impl_->gc_)
        {
            if(auto *textures = impl_->gc_->GetTextureManager())
                if(textures->GetRetireClockQueue() == queue)
                    textures->SetRetireClockQueue(nullptr);
            if(auto *geometry = impl_->gc_->GetGeometryManager())
                if(geometry->GetRetireClockQueue() == queue)
                    geometry->SetRetireClockQueue(nullptr);
            if(auto *assets = impl_->gc_->GetGeometryAssetRegistry())
                if(assets->GetRetireClockQueue() == queue)
                    assets->SetRetireClockQueue(nullptr);
        }

        // 3. RT 最后释放
        impl_->rt_.reset();

        impl_->dependents_destroyed_ = true;
        io_reason.Clear();
        return true;
    }

    bool OffscreenWorld::Init(scene::GraphicsContext *gc, ecs::ECSContext *main_world, const OffscreenWorldDesc &desc)
    {
        if(!gc)
        {
            MLogErrorF(WorldAssembly, "[OffscreenWorld] GraphicsContext is null");
            return false;
        }

        impl_->gc_         = gc;
        impl_->main_world_ = main_world;
        impl_->cull_mode_  = desc.cull_mode;

        if(impl_->main_world_)
            impl_->render_context_ = impl_->main_world_->Environment().GetRenderContext();

        ::hgl::render::vulkan::Device *device = gc->GetDevice();
        scene::RenderTargetManager *rtm = gc->GetRenderTargetManager();

        if(!device || !rtm)
        {
            MLogErrorF(WorldAssembly, "[OffscreenWorld] device or RenderTargetManager is null");
            return false;
        }

        if(!desc.has_depth && (desc.depth_only || desc.depth_format != PF_UNDEFINED))
        {
            MLogErrorF(WorldAssembly, "[OffscreenWorld] color-only target cannot request depth-only or a depth format");
            return false;
        }

        // 声明式创建离屏 RT：颜色/深度格式的默认值由 Create() 按设备解析
        scene::RenderTargetDesc rt_desc;
        if(desc.depth_only)
            rt_desc = scene::RenderTargetDesc::OffscreenDepthOnly(
                desc.width, desc.height, desc.resource_prefix, desc.depth_format);
        else if(desc.has_depth)
            rt_desc = scene::RenderTargetDesc::OffscreenColorDepth(
                desc.width, desc.height, desc.resource_prefix, desc.depth_format);
        else
            rt_desc = scene::RenderTargetDesc::OffscreenColorOnly(
                desc.width, desc.height, desc.resource_prefix);

        rt_desc.clear_color = desc.clear_color;
        rt_desc.env_profile = desc.env_profile;

        // RT 名 = rt: 寻址的键。必须在 Create 之前取，创建后 desc 不再被读。
        impl_->rt_name_ = scene::FromRenderTargetName(rt_desc.name);

        impl_->rt_ = rtm->Create(rt_desc);

        if(!impl_->rt_)
        {
            MLogErrorF(WorldAssembly, "[OffscreenWorld] create render target failed ({}x{})", desc.width, desc.height);
            return false;
        }

        impl_->world_ = std::make_unique<ecs::ECSContext>(desc.name);

        if(!impl_->world_)
            return false;

        impl_->world_->Environment().SetGraphicsContext(gc);
        if(impl_->render_context_)
            impl_->world_->Environment().SetRenderContext(impl_->render_context_);

        impl_->rt_system_      = impl_->world_->RegisterSystem<ecs::RenderTargetSystem>();
        impl_->collect_system_ = impl_->world_->RegisterSystem<ecs::RenderCollectSystem>();
        impl_->ubo_system_     = impl_->world_->RegisterSystem<ecs::RenderSceneUBOSystem>();

        if(!impl_->ubo_system_)
        {
            MLogErrorF(WorldAssembly, "[OffscreenWorld] register RenderSceneUBOSystem failed");
            return false;
        }

        if(desc.register_input_system)
            impl_->world_->RegisterSystem<ecs::InputSystem>();

        if(desc.register_camera_system)
            impl_->camera_system_ = impl_->world_->EnsureCameraSystem();

        ::hgl::render::vulkan::IRenderTarget *rt = impl_->rt_.get();

        if(impl_->rt_system_)
        {
            impl_->rt_system_->SetRenderContext(impl_->render_context_);
            impl_->rt_system_->SetRenderTarget(rt);
        }

        if(impl_->collect_system_)
            impl_->collect_system_->SetWorld(impl_->world_.get());

        // W3 合并后单一入口：GPU 绑定 + 系统初始化
        // 失败（相机行存储 / WorldAddresses 创建失败）⇒ 世界处于半初始化状态，
        // 后续每帧渲染会访问空地址表。必须上抛而不是继续跑。
        if(!impl_->world_->Initialize(device, rt))
        {
            MLogErrorF(WorldAssembly, "[OffscreenWorld] ECSContext::Initialize failed for '{}'", desc.name.c_str());
            return false;
        }

        if(impl_->camera_system_)
        {
            impl_->camera_system_->SetRenderContext(impl_->render_context_);
            impl_->camera_system_->SetViewportInfo(rt->GetViewportInfo());
        }

        return true;
    }

    void OffscreenWorld::Render(float delta_time)
    {
        if(!impl_->rt_)
            return;

        // 清屏色以 RT 上声明的值为准
        Render(impl_->rt_->GetClearColor(), delta_time);
    }

    void OffscreenWorld::Render(const Color4f &clear_color, float delta_time)
    {
        if(!impl_->world_ || !impl_->rt_)
            return;

        // **绘制前**判定资源就绪：本帧若现在提交，画出来的是不是完整内容。
        // 必须在 Tick/RenderTo 之前取，否则可能被本帧 DriveResources 改过状态。
        const bool scene_ready = !impl_->world_->Runner().HasPendingRenderableResources();

        impl_->world_->Tick(delta_time);

        // 复用与主窗口路径相同的帧驱动（BeginManagedRenderFrame + RenderDrawOnly + EndManagedRenderFrame）
        impl_->world_->RenderTo(impl_->rt_.get(), clear_color, delta_time, impl_->cull_mode_);

        RestoreMainRenderContext();

        // **资源就绪 ≠ 内容已画出**：资源刚 Resident 的那一帧，图元可能还卡在材质物化链
        // （`materialBatches` 为空 ⇒ 一个 DrawCall 都没有），此时若置就绪位，下游会把
        // 「只有清屏色」当内容采样，而离屏侧随后停止驱动 ⇒ 内容永远补不上（离屏示例实测：
        // 主场景看到的是纯清屏色）。所以判据必须再看本帧**真建出了批**。
        // 没有图元进收集（空场景 / 全被剔除）不算残缺 —— 那种情况下清屏色就是内容。
        const auto &frame_cache = impl_->world_->Runner().FrameCache();
        const bool drew_content = frame_cache.renderItems.empty()
                                ? true
                                : frame_cache.materialBatches.GetCount() > 0;

        if(scene_ready && drew_content)
        {
            MarkContentReady();
            return;
        }

        // 内容还不完整：本帧内容残缺，不置就绪位。下游材质因此继续被 CanRender 拦住，
        // 不会把「只有清屏色 / 少了贴图」的画面采样出去。
        ++impl_->pending_frames_;

        if(impl_->pending_frames_ == kPendingWarnFrames)
            MLogWarningF(WorldAssembly, "[OffscreenWorld] 已连续 {} 帧离屏内容不可用（资源就绪={}，本帧建批={}），输出暂不可用",
                         impl_->pending_frames_,
                         scene_ready ? 1 : 0,
                         static_cast<uint32_t>(frame_cache.materialBatches.GetCount()));
    }

    bool OffscreenWorld::IsSceneContentReady() const
    {
        return impl_->world_ ? !impl_->world_->Runner().HasPendingRenderableResources() : true;
    }

    void OffscreenWorld::MarkContentReady()
    {
        const bool first_ready = !impl_->content_ready_;

        impl_->content_ready_  = true;
        impl_->pending_frames_ = 0;

        // 把就绪位传播到 rt:<name>:<attachment> 句柄 —— 这是下游材质看到的唯一状态源。
        // 句柄可能在内容首次产出后才创建（例如主窗口的合成 Sprite2D 晚于离屏首帧），
        // 每次仍须传播；否则新句柄保持未就绪，永远跨不过 CanRender。
        if(scene::TextureManager *tm = impl_->gc_ ? impl_->gc_->GetTextureManager() : nullptr)
        {
            if(impl_->rt_name_.IsEmpty())
                return;

            const int count = tm->MarkRenderTargetContentReady(impl_->rt_name_);

            if(first_ready)
                MLogInfoF(WorldAssembly, "[OffscreenWorld] 离屏输出就绪（rt:{}，{} 个句柄）",
                          reinterpret_cast<const char *>(ToU8String(impl_->rt_name_).c_str()),
                          count);
        }
    }

    bool OffscreenWorld::Resize(const uint32_t width, const uint32_t height)
    {
        if(!impl_->gc_ || !impl_->rt_)
            return false;

        auto *rtm = impl_->gc_->GetRenderTargetManager();
        if(!rtm)
            return false;

        if(!rtm->Resize(impl_->rt_.get(), width, height))
            return false;

        // RT 重建 ⇒ 附件纹理换了，内容回到"未产出"。就绪位在重新画过一帧后由
        // Render() 自动置回，下游材质在此期间被 CanRender 拦住。
        impl_->content_ready_  = false;
        impl_->pending_frames_ = 0;

        // RT 重建后视口信息随之变化，需重新接线相机与收集系统
        ::hgl::render::vulkan::IRenderTarget *rt = impl_->rt_.get();

        if(impl_->rt_system_)
            impl_->rt_system_->SetRenderTarget(rt);

        if(impl_->camera_system_)
            impl_->camera_system_->SetViewportInfo(rt->GetViewportInfo());

        if(impl_->world_)
            impl_->world_->Environment().SetRenderTarget(rt);

        return true;
    }

    void OffscreenWorld::RestoreMainRenderContext()
    {
        // 原"恢复 RenderContext::current_render_target"已随 RenderContext 双状态
        // 删除而不再需要：主世界的渲染目标权威在主世界 ECSContext::render_target，
        // 子世界 Render() 期间的临时切换由 ECSContext::RenderTo 内部保存/恢复，
        // 不会外泄到主世界。
    }

    bool OffscreenWorld::IsValid() const
    {
        return impl_->world_ && impl_->rt_;
    }

    bool OffscreenWorld::IsContentReady() const
    {
        return impl_->content_ready_;
    }

    ::hgl::render::vulkan::IRenderTarget *OffscreenWorld::GetRenderTarget() const
    {
        return impl_->rt_.get();
    }

    ecs::ECSContext *OffscreenWorld::GetWorld() const
    {
        return impl_->world_.get();
    }

    std::shared_ptr<ecs::CameraSystem> OffscreenWorld::GetCameraSystem() const
    {
        return impl_->camera_system_;
    }

    ::hgl::render::vulkan::Texture2D *OffscreenWorld::GetColorTexture(const uint32_t index)const
    {
        return impl_->rt_ ? impl_->rt_->GetColorTexture(static_cast<int>(index)) : nullptr;
    }

    ::hgl::render::vulkan::Texture2D *OffscreenWorld::GetDepthTexture()const
    {
        return impl_->rt_ ? impl_->rt_->GetDepthTexture() : nullptr;
    }

}//namespace hgl::world

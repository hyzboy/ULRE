#include<hgl/app/WorkObject.h>
#include<hgl/app/AppExit.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/scene/render/RenderContext.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/scene/module/SwapchainModule.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/vulkan/assets/GeometryAsset.h>
#include<hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/time/Time.h>
#include<hgl/utf.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include<hgl/mtl/MtlIncludes.h>
//#include<iostream>

namespace hgl::scene
{
    template<typename T> T *GetGraphicsManager(GraphicsContext *gc)
    {
        return gc ? gc->GetManager<T>() : nullptr;
    }

    template RenderPassManager *GetGraphicsManager<RenderPassManager>(GraphicsContext *);
    template TextureManager *GetGraphicsManager<TextureManager>(GraphicsContext *);
    template RenderTargetManager *GetGraphicsManager<RenderTargetManager>(GraphicsContext *);
    template ShaderProgramManager *GetGraphicsManager<ShaderProgramManager>(GraphicsContext *);
    template BufferManager *GetGraphicsManager<BufferManager>(GraphicsContext *);
    template SamplerManager *GetGraphicsManager<SamplerManager>(GraphicsContext *);
    template GeometryManager *GetGraphicsManager<GeometryManager>(GraphicsContext *);
    template SSBOBufferRegistry *GetGraphicsManager<SSBOBufferRegistry>(GraphicsContext *);
    template GlobalSSBOBufferRegistry *GetGraphicsManager<GlobalSSBOBufferRegistry>(GraphicsContext *);
    template GraphModuleManager *GetGraphicsManager<GraphModuleManager>(GraphicsContext *);
    template EnvironmentManager *GetGraphicsManager<EnvironmentManager>(GraphicsContext *);
    template ::hgl::render::vulkan::BindlessTextureManager *GetGraphicsManager<::hgl::render::vulkan::BindlessTextureManager>(GraphicsContext *);
}

namespace hgl::app
{
    scene::RenderContext *WorkObject::GetRenderContext() const
    {
        return world ? world->Environment().GetRenderContext() : nullptr;
    }

    scene::GraphicsContext *WorkObject::GetGraphicsContext() const
    {
        return world ? world->Environment().GetGraphicsContext() : nullptr;
    }

    ::hgl::render::vulkan::Device *WorkObject::GetDevice() const
    {
        auto *gc = GetGraphicsContext();
        return gc ? gc->GetDevice() : nullptr;
    }

    WorkObject::~WorkObject()
    {
        // 外部事件循环宿主可能先销毁 WorkObject 再退出：解绑，避免退出请求写入已释放对象。
        UnbindAppExitTarget(this);
    }

    void WorkObject::SetECSContext(ecs::ECSContext *ctx)
    {
        world = ctx;
    }

    const ::hgl::mtl::MaterialRecipe *WorkObject::GetRecipe(const char *name)
    {
        auto *graphics = GetGraphicsContext();
        if (!graphics)
        {
            MLogErrorF(App, "[WorkObject] 无法查找材质配方：GraphicsContext 未就绪 recipe={}",
                       name ? name : "<null>");
            return nullptr;
        }
        return graphics->FindOrLoadMaterialRecipe(name);
    }

    const scene::GeometryAsset *WorkObject::GetGeometryAsset(const char *uri,
                                                             const scene::GeometryVertexFormat *format_override)
    {
        auto *graphics = GetGraphicsContext();
        if (!graphics)
        {
            MLogErrorF(App, "[WorkObject] 无法解析几何 URI：GraphicsContext 未就绪 uri={}",
                       uri ? uri : "<null>");
            return nullptr;
        }

        if (!uri || !uri[0])
        {
            MLogErrorF(App, "[WorkObject] 无法解析几何 URI：URI 为空");
            return nullptr;
        }

        return graphics->GetGeometryAssetRegistry()->GetOrLoadURI(ToOSString(uri), format_override);
    }

    scene::Geometry *WorkObject::GetGeometry(const char *uri,
                                             const scene::GeometryVertexFormat *format_override)
    {
        const scene::GeometryAsset *asset = GetGeometryAsset(uri, format_override);

        return asset ? asset->GetGeometry() : nullptr;
    }

    scene::GeometryAssetRegistry *WorkObject::GetGeometryAssetRegistry()const
    {
        auto *graphics = GetGraphicsContext();
        return graphics ? graphics->GetGeometryAssetRegistry() : nullptr;
    }

    bool WorkObject::GetMaterialDataBinding(const char *uri, const uint32_t row_index,
                                            scene::GlobalSSBOBinding &out)
    {
        if (!uri || !uri[0])
        {
            MLogErrorF(App, "[WorkObject] 无法解析数据块 URI：URI 为空");
            return false;
        }

        auto *graphics = GetGraphicsContext();
        if (!graphics)
        {
            MLogErrorF(App, "[WorkObject] 无法解析数据块 URI：GraphicsContext 未就绪 uri={}", uri);
            return false;
        }

        auto *blocks = graphics->GetMaterialDataBlockRegistry();
        if (!blocks)
        {
            MLogErrorF(App, "[WorkObject] 无法解析数据块 URI：MaterialDataBlockRegistry 未就绪 uri={}", uri);
            return false;
        }

        return blocks->GetRowBinding(GetManager<scene::GlobalSSBOBufferRegistry>(),
                                     ToOSString(uri), row_index, out);
    }

    bool WorkObject::GetMaterialDataBinding(const char *uri, const uint32_t row_index,
                                            ::hgl::mtl::MaterialDataRowBinding &out)
    {
        if (!uri || !uri[0])
        {
            out.Fail(::hgl::mtl::MaterialDataRowBindingStatus::InvalidUri,
                     "material data row binding: URI is empty");
            MLogErrorF(App, "[WorkObject] 无法解析数据块 URI：URI 为空");
            return false;
        }

        auto *graphics = GetGraphicsContext();
        if (!graphics)
        {
            out.Fail(::hgl::mtl::MaterialDataRowBindingStatus::RegistryUnavailable,
                     "material data row binding: GraphicsContext is not ready");
            MLogErrorF(App, "[WorkObject] 无法解析数据块 URI：GraphicsContext 未就绪 uri={}", uri);
            return false;
        }

        auto *blocks = graphics->GetMaterialDataBlockRegistry();
        if (!blocks)
        {
            out.Fail(::hgl::mtl::MaterialDataRowBindingStatus::RegistryUnavailable,
                     "material data row binding: MaterialDataBlockRegistry is not ready");
            MLogErrorF(App, "[WorkObject] 无法解析数据块 URI：MaterialDataBlockRegistry 未就绪 uri={}", uri);
            return false;
        }

        return blocks->GetRowBinding(GetManager<scene::GlobalSSBOBufferRegistry>(),
                                     ToOSString(uri), row_index, out);
    }

    bool WorkObject::LoadRecipeFile(const OSString &path)
    {
        auto *graphics = GetGraphicsContext();
        return graphics && graphics->LoadMaterialRecipeFile(path);
    }

    bool WorkObject::LoadRecipeDirectory(const OSString &path)
    {
        auto *graphics = GetGraphicsContext();
        return graphics && graphics->LoadMaterialRecipeDirectory(path);
    }

    void WorkObject::SetClearColor(const Color4f &color)
    {
        // 清屏色唯一权威在渲染目标上（RenderTargetDesc::clear_color）。
        // 写主世界绑定的 RT；world 未就绪时丢弃（Init 前不应设置）。
        if (world)
            if (auto *rt = world->Environment().GetRenderTarget())
                rt->SetClearColor(color);
    }

    const VkExtent2D *WorkObject::GetExtent()
    {
        if (world)
        {
            auto target = world->Environment().GetRenderTarget();
            return target ? &target->GetExtent() : nullptr;
        }

        return nullptr;
    }

    const ::hgl::render::ViewportInfo *WorkObject::GetViewportInfo() const
    {
        if (world)
        {
            auto camera_system = world->GetSystem<ecs::CameraSystem>();
            if (camera_system)
                return camera_system->GetViewportInfo();

            auto target = world->Environment().GetRenderTarget();
            return target ? target->GetViewportInfo() : nullptr;
        }

        return nullptr;
    }

    const math::Vector2i *WorkObject::GetMouseCoord() const
    {
        if (!world)
            return nullptr;

        auto input_system = world->GetSystem<ecs::InputSystem>();
        return input_system ? &input_system->GetMouseCoord() : nullptr;
    }

    void WorkObject::Tick(double delta)
    {
        if (world)
            world->Tick(static_cast<float>(delta));
    }

    // WorkObject::OnRenderPass：渲染帧内录制钩子（BeginRenderPass 之后、
    // 系统绘制之前），基类无操作。

    // Resource helpers removed. Use RenderContext/GraphicsContext directly.
}//namespace hgl::app

#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/systems/render/light_shadow/ColorPaletteSystem.h>
#include<hgl/color/Color.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/scene/render/RenderContext.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>



namespace hgl::ecs
{
    ColorPaletteSystem::ColorPaletteSystem(const std::string &name)
        : RenderSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderPreBeginFrame);

        // 使用 Color.h 的命名颜色表填充默认调色板（不足 256 项时循环填充）。
        const int color_count = int(hgl::COLOR::RANGE_SIZE);
        for (int i = 0; i < scene::ColorPalette::kSize; ++i)
            palette_cpu_.color[i] = hgl::GetABGR(static_cast<hgl::COLOR>(i % color_count));

        // 初始白板需在首次 EnsureResources 后写入 GPU。
        palette_dirty_ = true;
    }

    ColorPaletteSystem::~ColorPaletteSystem()
    {
        if (palette_ubo)
        {
            ::hgl::render::vulkan::BufferOwner *buf = palette_ubo->GetBuffer();
            delete palette_ubo;
            palette_ubo = nullptr;

            if (palette_ubo_managed && buf)
            {
                scene::BufferManager *buffer_manager = nullptr;
                if (render_context)
                {
                    if (auto *gc = render_context->GetGraphicsContext())
                        buffer_manager = gc->GetBufferManager();
                }
                if (!buffer_manager && context)
                {
                    if (auto *gc = context->Environment().GetGraphicsContext())
                        buffer_manager = gc->GetBufferManager();
                }

                if (buffer_manager)
                    buffer_manager->ReleaseByHandle(buf->GetHandle(), buf->GetBufferKind(), "color-palette");
            }
            palette_ubo_managed = false;
        }
    }

    void ColorPaletteSystem::Flush()
    {
        if (!palette_dirty_ || !palette_ubo)
            return;

        const bool ok = palette_ubo->Write(palette_cpu_.color, 0, uint32_t(sizeof(scene::ColorPalette)));
        if (ULRE_DEBUG_ON(Upload))
            MLogInfoF(ECSRenderSystems,"[ColorPaletteSystem] Flush: Write result={} size={} bytes",
                     ok ? 1 : 0, sizeof(scene::ColorPalette));
        palette_dirty_ = false;
    }

    void ColorPaletteSystem::Initialize()
    {
        EnsureResources();
        Flush();
    }

    void ColorPaletteSystem::Update(float /*deltaTime*/)
    {
        EnsureResources();
        Flush();
    }

    void ColorPaletteSystem::EnsureResources()
    {
        if (palette_ubo)
            return;

        if (!render_context && context)
            render_context = context->Environment().GetRenderContext();

        auto *gc = context ? context->Environment().GetGraphicsContext() : nullptr;
        if (!gc && render_context)
            gc = render_context->GetGraphicsContext();

        if (!gc)
            return;

        auto *bm = gc->GetBufferManager();
        if (!bm)
            return;

        // BDA：buffer 必须以 SHADER_DEVICE_ADDRESS usage 创建（CreateSSBO 全带，
        // 内存分配 flag 由 usage 派生）——shader 侧无条件解引用该地址，
        // 地址取不到即 fail-fast。
        auto *buf = bm->CreateSSBO("ColorPaletteSSBO", UBOColorPalette::GetSize());
        if (!buf)
            return;

        buf->SetUpdateClass(::hgl::render::vulkan::BufferUpdateClass::Default);

        palette_ubo = UBOColorPalette::Create(buf, false);
        if (!palette_ubo)
            return;

        palette_ubo_managed = true;

        // 地址注册进全局地址表：调色板属于「长期有效」的数据，**不进 pc_root**
        //（后者只承载每 pass / 每帧变化的地址）。buffer 全程不 realloc ⇒ 地址稳定。
        ::hgl::render::vulkan::Device *device = bm->GetDevice();
        if (!device)
            return;

        const uint64_t palette_addr =
            device->GetBufferDeviceAddressAligned16(buf->GetBuffer());
        if (palette_addr == 0)
        {
            MLogErrorF(ECSRenderSystems,"[ColorPaletteSystem] ColorPaletteSSBO 取不到设备地址（usage/16B 对齐不满足）");
            return;
        }

        if (auto *registry = gc->GetGlobalSSBOBufferRegistry())
            registry->UpdateColorPaletteAddress(palette_addr);

        MLogInfoF(ECSRenderSystems,"[ColorPaletteSystem] ColorPaletteSSBO 就绪: addr=0x{:x} size={}",
                 static_cast<unsigned long long>(palette_addr),
                 sizeof(scene::ColorPalette));
    }
}//namespace hgl::ecs

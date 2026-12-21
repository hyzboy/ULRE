// TestMultiWindowOffscreenGPU.cpp
// 多窗口纯颜色离屏 RT：独立绘制、主画面拼接、resize 与关闭的真机验收。
//
// 覆盖：
//   MW-1 三个独立的纯颜色离屏窗口同时存在，均有独立纹理身份与不同背景；
//   MW-2 只修改窗口 1 的随机图元并重绘全部窗口，窗口 0/2 像素不变；
//   MW-3 只修改窗口 2，窗口 0/1 保持；
//   MW-4 主世界用 Sprite2D 按屏幕矩形拼接采样三个 RT，逐像素与各自 RT 内容对照，
//        间隙保持主画面清屏色；
//   MW-5 单窗口 resize 后其余窗口不变，失效 resize 被拒绝且不破坏原目标，
//        主画面布局重排并重新对照；
//   MW-6 关闭后共享管理器的 retire clock queue 不残留已销毁 RT 的队列。

#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/Transform2DComponent.h>
#include<hgl/ecs/components/Sprite2DComponent.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/support/render/WorldRenderRunner.h>
#include<hgl/ecs/support/debug/ProfOverlaySystem.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/assets/TextureURI.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Random.h>
#include<hgl/util/hash/FNV1a.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/utf.h>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cstdint>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }

    constexpr uint32_t kWindowCount  = 3u;
    constexpr uint32_t kShapeCount   = 5u;
    constexpr uint32_t kPaletteCount = 4u;
    constexpr uint32_t kWindowHeight = 128u;
    constexpr uint32_t kGap          = 16u;
    constexpr uint32_t kComposeW     = 512u;

    struct WindowDesc
    {
        const char *name;
        uint32_t width;
        Color4f clear_color;
        uint64_t seed;
        bool animate;
    };

    const WindowDesc kWindowDescs[kWindowCount] =
    {
        { "MultiWindowTest.W0", 160u, Color4f(0.06f, 0.10f, 0.18f, 1.0f), 0x1111222233334444ull, false },
        { "MultiWindowTest.W1",  96u, Color4f(0.16f, 0.07f, 0.09f, 1.0f), 0x5555666677778888ull, true  },
        { "MultiWindowTest.W2", 128u, Color4f(0.07f, 0.15f, 0.09f, 1.0f), 0x9999AAAABBBBCCCCull, true  },
    };

    const Color4f kPaletteColors[kPaletteCount] =
    {
        Color4f(0.95f, 0.27f, 0.23f, 1.0f),
        Color4f(0.96f, 0.72f, 0.18f, 1.0f),
        Color4f(0.22f, 0.78f, 0.42f, 1.0f),
        Color4f(0.22f, 0.62f, 0.94f, 1.0f),
    };

    constexpr float kQuadPosition[12] =
    {
        -1.0f, -1.0f, -1.0f,  1.0f,  1.0f, -1.0f,
         1.0f, -1.0f, -1.0f,  1.0f,  1.0f,  1.0f,
    };

    struct Palette
    {
        ::hgl::mtl::MaterialRecipe recipe{};
        PrimitiveAsset assets[kPaletteCount]{};

        bool Init(GraphicsContext *gc)
        {
            auto *device = gc ? gc->GetDevice() : nullptr;
            auto *buffer_manager = gc ? gc->GetBufferManager() : nullptr;
            auto *registry = gc ? gc->GetGeometryAssetRegistry() : nullptr;
            if (!device || !buffer_manager || !registry)
                return false;

            const ::hgl::mtl::MaterialRecipe *loaded =
                gc->FindOrLoadMaterialRecipe("AutoInstance.VertexColor");
            if (!loaded)
                return false;
            recipe = *loaded;

            const GeometryVertexFormat format{
                {VertexSemantic::Position, VF_V2F},
                {VertexSemantic::Color,    VF_V4F},
            };

            for (uint32_t i = 0; i < kPaletteCount; ++i)
            {
                float color_data[6 * 4]{};
                for (uint32_t v = 0; v < 6; ++v)
                {
                    color_data[v * 4 + 0] = kPaletteColors[i].r;
                    color_data[v * 4 + 1] = kPaletteColors[i].g;
                    color_data[v * 4 + 2] = kPaletteColors[i].b;
                    color_data[v * 4 + 3] = 1.0f;
                }

                GeometryCreater creater(device, format, buffer_manager);
                if (!creater.Init("MultiWindowTest.Shape", 6u)
                 || !creater.WriteVertexAttribBuffer(VertexSemantic::Position, VF_V2F, kQuadPosition)
                 || !creater.WriteVertexAttribBuffer(VertexSemantic::Color, VF_V4F, color_data))
                    return false;

                Geometry *geometry = creater.Create();
                if (!geometry)
                    return false;

                geometry = registry->AdoptRuntimeGeometry(
                    geometry,
                    ToU8String(AnsiString("runtime:MultiWindowTest.Shape") + AnsiString::numberOf(i)),
                    "[MultiWindowTest]");
                if (!geometry)
                    return false;

                assets[i] = PrimitiveAsset(geometry, &recipe, PrimitiveType::Triangles);
            }

            return true;
        }
    };

    struct Shape
    {
        Entity *entity = nullptr;
        TransformAccessor transform;
        uint32_t color = 0u;
        float center_x = 0.0f;
        float center_y = 0.0f;
        float half_width = 0.0f;
        float half_height = 0.0f;
    };

    struct TestWindow
    {
        AnsiString name;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint64_t seed = 0u;
        bool animate = false;
        bool active = false;
        hgl::math::RandomGenerator rng;
        AutoDelete<OffscreenWorld> offscreen;
        Shape shapes[kShapeCount]{};
        EntityID composite_entity{};
        Transform2DComponent *composite_transform = nullptr;
        Sprite2DComponent *composite_sprite = nullptr;

        bool Init(GraphicsContext *gc, ECSContext *main_world, Palette *palette,
                  const WindowDesc &desc)
        {
            name = desc.name;
            width = desc.width;
            height = kWindowHeight;
            seed = desc.seed;
            animate = desc.animate;
            rng.Seed(seed);

            OffscreenWorldDesc rt_desc;
            rt_desc.width = width;
            rt_desc.height = height;
            rt_desc.name = name;
            rt_desc.resource_prefix = name;
            rt_desc.has_depth = false;
            rt_desc.clear_color = desc.clear_color;

            offscreen = OffscreenWorld::Create(gc, main_world, rt_desc).release();
            if (!offscreen || !offscreen->GetWorld())
                return false;

            ECSContext *world = offscreen->GetWorld();
            for (uint32_t i = 0; i < kShapeCount; ++i)
            {
                Shape &shape = shapes[i];
                shape.entity = world->CreateEntity<Entity>("Shape");
                if (!shape.entity)
                    return false;
                const TransformID tid = world->Spatial().CreateTransform(
                    shape.entity->GetEntityID(), Mobility::Movable);
                if (tid == INVALID_TRANSFORM_ID)
                    return false;
                shape.transform = world->Spatial().GetTransform(tid);
                shape.color = static_cast<uint32_t>(rng.NextInt(0, static_cast<int>(kPaletteCount) - 1));
                shape.center_x = rng.NextFloat(-0.58f, 0.58f);
                shape.center_y = rng.NextFloat(-0.58f, 0.58f);
                shape.half_width = rng.NextFloat(0.07f, 0.17f);
                shape.half_height = rng.NextFloat(0.07f, 0.17f);
                ApplyShape(world, palette, shape);
            }

            Entity *composite = main_world->CreateEntity<Entity>(
                AnsiString("Composite_") + name);
            if (!composite
             || !(composite_transform = composite->AddComponent<Transform2DComponent>())
             || !(composite_sprite = composite->AddComponent<Sprite2DComponent>()))
                return false;

            composite_entity = composite->GetEntityID();
            OSString uri = OSString(OS_TEXT("rt:")) + FromRenderTargetName(name) + OSString(OS_TEXT(":color0"));
            composite_sprite->SetTextureURI(uri);
            active = true;
            return true;
        }

        void ApplyShape(ECSContext *world, Palette *palette, Shape &shape)
        {
            auto *geometry_data = world->GetOrCreateGeometryData(shape.entity);
            if (geometry_data)
                geometry_data->SetPrimitiveAsset(&palette->assets[shape.color]);
            shape.transform.SetLocalPosition(glm::vec3(shape.center_x, shape.center_y, 0.0f));
            shape.transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
            shape.transform.SetLocalScale(glm::vec3(shape.half_width, shape.half_height, 1.0f));
        }

        void UpdateRandomShape(Palette *palette)
        {
            if (!animate || !offscreen)
                return;
            ECSContext *world = offscreen->GetWorld();
            Shape &shape = shapes[static_cast<uint32_t>(rng.NextInt(0, static_cast<int>(kShapeCount) - 1))];
            shape.color = static_cast<uint32_t>(rng.NextInt(0, static_cast<int>(kPaletteCount) - 1));
            shape.center_x = rng.NextFloat(-0.58f, 0.58f);
            shape.center_y = rng.NextFloat(-0.58f, 0.58f);
            shape.half_width = rng.NextFloat(0.07f, 0.17f);
            shape.half_height = rng.NextFloat(0.07f, 0.17f);
            ApplyShape(world, palette, shape);
        }

        void Render()
        {
            if (active && offscreen)
                offscreen->Render(0.016f);
        }

        bool Resize(const uint32_t new_width, const uint32_t new_height)
        {
            if (!offscreen || !offscreen->Resize(new_width, new_height))
                return false;
            width = new_width;
            height = new_height;
            return true;
        }

        bool Release(AnsiString &io_reason)
        {
            if (!offscreen)
                return true;
            return offscreen->DestroyDependents(io_reason);
        }
    };

    struct Image
    {
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        uint64_t hash = 0ull;
    };

    bool Capture(IRenderTarget *rt, Image &out)
    {
        out.pixels.Clear();
        out.info = TextureReadbackInfo{};
        out.hash = 0ull;
        if (!rt || !ReadbackColorTarget(rt, out.pixels, 0, &out.info)
         || !out.info.valid || out.info.width == 0u || out.info.height == 0u
         || out.info.pixel_size < 3u)
            return false;

        const size_t bytes = static_cast<size_t>(out.info.row_pitch) * out.info.height;
        if (out.pixels.GetCount() < bytes)
            return false;

        hgl::hash::FNV1aHasher64 hasher;
        hasher.AppendBytes(out.pixels.GetData(), bytes);
        out.hash = static_cast<uint64_t>(hasher);
        return true;
    }

    uint32_t CountChanged(const Image &image)
    {
        const uint8_t *data = image.pixels.GetData();
        const uint8_t *corner = data;
        uint32_t changed = 0u;
        for (uint32_t y = 0; y < image.info.height; ++y)
            for (uint32_t x = 0; x < image.info.width; ++x)
            {
                const uint8_t *p = data + y * image.info.row_pitch + x * image.info.pixel_size;
                if (p[0] != corner[0] || p[1] != corner[1] || p[2] != corner[2])
                    ++changed;
            }
        return changed;
    }

    uint32_t CompareImageRect(const Image &src, const Image &dst,
                              const uint32_t dst_x, const uint32_t w, const uint32_t h,
                              const int tolerance)
    {
        if (src.info.width != w || src.info.height != h || dst.info.height != h
         || dst_x + w > dst.info.width)
            return UINT32_MAX;

        uint32_t bad = 0u;
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x)
            {
                const uint8_t *s = src.pixels.GetData() + y * src.info.row_pitch + x * src.info.pixel_size;
                const uint8_t *d = dst.pixels.GetData() + y * dst.info.row_pitch
                                 + (dst_x + x) * dst.info.pixel_size;
                for (uint32_t c = 0; c < 3u; ++c)
                {
                    const int diff = static_cast<int>(s[c]) - static_cast<int>(d[c]);
                    if (diff > tolerance || diff < -tolerance)
                    {
                        ++bad;
                        break;
                    }
                }
            }
        return bad;
    }

    uint32_t CompareRegionToColor(const Image &dst, const uint32_t dst_x, const uint32_t w,
                                  const uint32_t h, const uint8_t *color, const int tolerance)
    {
        if (dst_x + w > dst.info.width || h > dst.info.height)
            return UINT32_MAX;
        uint32_t bad = 0u;
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x)
            {
                const uint8_t *p = dst.pixels.GetData() + y * dst.info.row_pitch
                                 + (dst_x + x) * dst.info.pixel_size;
                for (uint32_t c = 0; c < 3u; ++c)
                {
                    const int diff = static_cast<int>(color[c]) - static_cast<int>(p[c]);
                    if (diff > tolerance || diff < -tolerance)
                    {
                        ++bad;
                        break;
                    }
                }
            }
        return bad;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMultiWindowOffscreenGPU"));
    AppFramework app(OS_TEXT("TestMultiWindowOffscreenGPU"));
    if (!app.Init(512, 128))
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过多窗口离屏验收");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
#if ULRE_ENABLE_PROFILING
    if (auto overlay = app.GetECSContext()->GetSystem<ProfOverlaySystem>())
        overlay->Disable();
#endif
    GraphicsContext *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
    ECSContext *main_world = app.GetECSContext();

    {
        Palette palette;
        ok = Check(palette.Init(graphics), "MW-0 palette initialization failed") && ok;

        SwapchainRenderTarget *swapchain = dynamic_cast<SwapchainRenderTarget *>(
            main_world->Environment().GetRenderTarget());
        ok = Check(swapchain != nullptr && swapchain->GetColorCount() == 1u,
                   "MW-0 main swapchain unavailable") && ok;

        TestWindow windows[kWindowCount]{};
        for (uint32_t i = 0; i < kWindowCount && ok; ++i)
        {
            ok = Check(windows[i].Init(graphics, main_world, &palette, kWindowDescs[i]),
                       "MW-1 window creation failed") && ok;
        }

        if (ok)
        {
            for (uint32_t i = 0; i < kWindowCount; ++i)
            {
                IRenderTarget *rt = windows[i].offscreen->GetRenderTarget();
                ok = Check(rt && rt->GetColorCount() == 1u && rt->GetColorTexture(0)
                           && !rt->hasDepth() && !rt->GetDepthTexture(),
                           "MW-1 window must be color-only") && ok;
            }

            // 让各窗口的 pipeline/material 资源就绪。
            for (uint32_t frame = 0; frame < 4u; ++frame)
                for (uint32_t i = 0; i < kWindowCount; ++i)
                    windows[i].Render();

            for (uint32_t i = 0; i < kWindowCount; ++i)
                ok = Check(windows[i].offscreen->GetWorld()->Runner().GetFrameLaneWaitCount() == 0u,
                           "MW-1 dedicated offscreen world accumulated frame lane waits") && ok;

            Image initial[kWindowCount]{};
            for (uint32_t i = 0; i < kWindowCount; ++i)
            {
                ok = Check(Capture(windows[i].offscreen->GetRenderTarget(), initial[i]),
                           "MW-1 initial window readback failed") && ok;
                if (ok)
                    ok = Check(CountChanged(initial[i]) > 64u,
                               "MW-1 window has no visible shapes") && ok;
            }

            if (ok)
            {
                ok = Check(initial[0].hash != initial[1].hash
                           && initial[1].hash != initial[2].hash
                           && initial[0].hash != initial[2].hash,
                           "MW-1 windows must contain independent content") && ok;
            }

            // 布局：三个等高窗口并排，间隙 kGap。
            auto update_layout = [&]()
            {
                float x = 0.0f;
                for (uint32_t i = 0; i < kWindowCount; ++i)
                {
                    if (!windows[i].active || !windows[i].composite_transform)
                        continue;
                    windows[i].composite_transform->SetLocalPosition(x, 0.0f);
                    windows[i].composite_transform->SetSize(
                        static_cast<float>(windows[i].width),
                        static_cast<float>(windows[i].height));
                    x += static_cast<float>(windows[i].width + kGap);
                }
            };

            auto render_compose = [&](Image &out) -> bool
            {
                update_layout();
                main_world->Tick(0.016f);

                bool captured = false;
                swapchain->SetInFrameReadbackHook([&]()
                {
                    captured = Capture(swapchain, out);
                });
                main_world->Render(0.016f, [](float) {});
                swapchain->SetInFrameReadbackHook(nullptr);
                return captured;
            };

            Image compose{};
            if (ok)
            {
                bool compose_ok = true;
                for (uint32_t frame = 0; frame < 8u; ++frame)
                {
                    for (uint32_t i = 0; i < kWindowCount; ++i)
                        windows[i].Render();
                    compose_ok = render_compose(compose) && compose_ok;
                }
                ok = Check(compose_ok, "MW-4 compose render/readback failed") && ok;

                if (ok)
                {
                    const uint8_t clear_rgb[3] = { 0u, 0u, 0u };
                    const uint32_t gap_bad = CompareRegionToColor(
                        compose, 160u, kGap, kWindowHeight, clear_rgb, 3);
                    ok = Check(gap_bad == 0u, "MW-4 gap area must keep compose clear color") && ok;

                    uint32_t x = 0u;
                    for (uint32_t i = 0; i < kWindowCount; ++i)
                    {
                        const uint32_t bad = CompareImageRect(
                            initial[i], compose, x, windows[i].width, kWindowHeight, 3);
                        if (bad != 0u)
                            GLogError(u8"[FAIL] MW-4 window=%u rect x=%u width=%u mismatches=%u",
                                      i, x, windows[i].width, bad);
                        ok = Check(bad == 0u, "MW-4 composed region does not match window RT") && ok;
                        x += windows[i].width + kGap;
                    }
                }
            }

            // MW-2：只更新 W1，其他保持。
            if (ok)
            {
                Image before[kWindowCount]{};
                for (uint32_t i = 0; i < kWindowCount; ++i)
                    Capture(windows[i].offscreen->GetRenderTarget(), before[i]);

                windows[1].UpdateRandomShape(&palette);
                for (uint32_t i = 0; i < kWindowCount; ++i)
                    windows[i].Render();

                Image after[kWindowCount]{};
                for (uint32_t i = 0; i < kWindowCount; ++i)
                    Capture(windows[i].offscreen->GetRenderTarget(), after[i]);

                ok = Check(after[0].hash == before[0].hash
                           && after[2].hash == before[2].hash,
                           "MW-2 updating W1 changed W0/W2") && ok;
                ok = Check(after[1].hash != before[1].hash,
                           "MW-2 W1 content did not change") && ok;
            }

            // MW-3：只更新 W2，其他保持。
            if (ok)
            {
                Image before[kWindowCount]{};
                for (uint32_t i = 0; i < kWindowCount; ++i)
                    Capture(windows[i].offscreen->GetRenderTarget(), before[i]);

                windows[2].UpdateRandomShape(&palette);
                for (uint32_t i = 0; i < kWindowCount; ++i)
                    windows[i].Render();

                Image after[kWindowCount]{};
                for (uint32_t i = 0; i < kWindowCount; ++i)
                    Capture(windows[i].offscreen->GetRenderTarget(), after[i]);

                ok = Check(after[0].hash == before[0].hash
                           && after[1].hash == before[1].hash,
                           "MW-3 updating W2 changed W0/W1") && ok;
                ok = Check(after[2].hash != before[2].hash,
                           "MW-3 W2 content did not change") && ok;
            }

            // MW-5：失效 resize 必须拒绝且不影响剩余窗口；合法 resize 后布局更新。
            if (ok)
            {
                const uint64_t before0 = initial[0].hash;
                ok = Check(!windows[0].Resize(0u, kWindowHeight),
                           "MW-5 invalid resize must be rejected") && ok;
                windows[0].Render();
                Image w0_after{};
                Capture(windows[0].offscreen->GetRenderTarget(), w0_after);
                ok = Check(w0_after.info.width == windows[0].width
                           && w0_after.info.height == kWindowHeight
                           && w0_after.hash == before0,
                           "MW-5 rejected resize changed W0") && ok;

                Image before[kWindowCount]{};
                for (uint32_t i = 0; i < kWindowCount; ++i)
                    Capture(windows[i].offscreen->GetRenderTarget(), before[i]);

                ok = Check(windows[1].Resize(144u, kWindowHeight),
                           "MW-5 W1 resize failed") && ok;

                for (uint32_t frame = 0; frame < 2u; ++frame)
                    for (uint32_t i = 0; i < kWindowCount; ++i)
                        windows[i].Render();

                Image after[kWindowCount]{};
                for (uint32_t i = 0; i < kWindowCount; ++i)
                    Capture(windows[i].offscreen->GetRenderTarget(), after[i]);

                ok = Check(after[1].info.width == 144u && after[1].info.height == kWindowHeight
                           && after[1].hash != before[1].hash,
                           "MW-5 resized window content/size not updated") && ok;
                ok = Check(after[0].hash == before[0].hash
                           && after[2].hash == before[2].hash,
                           "MW-5 resize changed other windows") && ok;

                bool compose_ok = true;
                Image new_compose{};
                for (uint32_t frame = 0; frame < 2u; ++frame)
                {
                    for (uint32_t i = 0; i < kWindowCount; ++i)
                        windows[i].Render();
                    compose_ok = render_compose(new_compose) && compose_ok;
                }
                ok = Check(compose_ok, "MW-5 resized compose render/readback failed") && ok;

                if (ok)
                {
                    uint32_t x = 0u;
                    for (uint32_t i = 0; i < kWindowCount; ++i)
                    {
                        const uint32_t bad = CompareImageRect(
                            after[i], new_compose, x, windows[i].width, kWindowHeight, 3);
                        if (bad != 0u)
                            GLogError(u8"[FAIL] MW-5 window=%u rect x=%u width=%u mismatches=%u",
                                      i, x, windows[i].width, bad);
                        ok = Check(bad == 0u,
                                   "MW-5 resized composed region does not match window RT") && ok;
                        x += windows[i].width + kGap;
                    }

                    const uint8_t clear_rgb[3] = { 0u, 0u, 0u };
                    const uint32_t gap_bad = CompareRegionToColor(
                        new_compose, 176u + 144u, kGap, kWindowHeight,
                        clear_rgb, 3);
                    ok = Check(gap_bad == 0u, "MW-5 new gap area must be clear") && ok;
                }
            }
        }

        // MW-6：宿主关闭时显式拆除全部子世界。
        {
            const auto prepared = app.PrepareClose();
            ok = Check(prepared.status == DeviceCloseStatus::GatePrepared,
                       "MW-6 application failed to prove quiescence") && ok;

            for (uint32_t i = 0; i < kWindowCount; ++i)
            {
                if (!windows[i].offscreen)
                    continue;
                ::hgl::render::vulkan::Queue *queue = windows[i].offscreen->GetRenderTarget()->GetQueue();
                AnsiString reason;
                if (!windows[i].Release(reason))
                {
                    GLogError(u8"[FAIL] MW-6 window=%u close failed: %s", i, reason.c_str());
                    windows[i].offscreen.Discard();
                    ok = false;
                    continue;
                }
                ok = Check(graphics->GetTextureManager()->GetRetireClockQueue() != queue
                           && graphics->GetGeometryManager()->GetRetireClockQueue() != queue
                           && graphics->GetGeometryAssetRegistry()->GetRetireClockQueue() != queue,
                           "MW-6 retirement clock retained destroyed RT queue") && ok;
            }
        }
    }

    ok = Check(app.Close().IsTerminalSuccess(), "MW-6 application close failed") && ok;
    if (ok)
    {
        GLogInfo(u8"=== TestMultiWindowOffscreenGPU: %d checks passed ===", g_checks);
    }
    else
    {
        GLogError(u8"=== TestMultiWindowOffscreenGPU: %d checks, %d failed ===", g_checks, g_failed);
    }
    return ok ? 0 : 1;
}

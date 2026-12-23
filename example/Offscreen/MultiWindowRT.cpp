// MultiWindowRT —— 多个独立纯颜色离屏窗口与主画面拼接示例
//
// 演示目标：
//   · 3 个 OffscreenWorld 各自拥有独立 ECSContext、纯颜色 RT 和随机图元内容；
//   · 每帧先更新/绘制全部离屏窗口，再由主世界用 Sprite2D 按屏幕矩形拼接采样；
//   · 窗口 0 内容固定作隔离参照，窗口 1/2 按固定种子随机改变图元；
//   · 窗口 2 在中途 resize，主画面拼接收敛到新尺寸；各窗口互不覆盖。
//
// 本示例只验证多表面绘制与合成基建：不实现输入事件、命中测试、透明排序、
// 脏矩形或真实操作系统窗口。离屏目标无深度附件，图元按平面提交顺序绘制。
//
// 环境变量（前缀 MWR）：
//   MWR_FRAMES=30    有限帧后退出
//   MWR_SELFCHECK=1  在第 16 帧做离屏读回自检并退出（0 通过 / 1 失败；主画面合成逐像素验收见 TestMultiWindowOffscreenGPU）
//   MWR_DUMP=<tag>   通过示例框架落盘主窗口帧（可选）
//
// 每个离屏 RT 独立管理私有在途提交；本示例使用 3 个纯颜色
// 窗口且不启用 CSM，第 4 个槽位留给将来合成/中间表面。每个窗口独立维护
// RT 与内容，但主机侧按顺序驱动，不声称并行执行。

#include<hgl/app/WorkManager.h>
#include<hgl/app/AppExit.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/Transform2DComponent.h>
#include<hgl/ecs/components/Sprite2DComponent.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/assets/TextureURI.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Random.h>
#include<hgl/util/hash/FNV1a.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/log/Log.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/utf.h>

#include "../Shared/ExampleAppBase.h"

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>

using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::mtl;
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::world;

namespace
{
    constexpr uint32_t kWindowCount     = 3u;
    constexpr uint32_t kShapeCount      = 6u;
    constexpr uint32_t kPaletteCount    = 6u;
    constexpr uint32_t kSelfCheckFrame  = 16u;
    constexpr uint32_t kResizeFrame     = 8u;

    struct WindowDesc
    {
        const char *name;
        uint32_t    width;
        uint32_t    height;
        Color4f     clear_color;
        uint64_t    seed;
        bool        animate;
    };

    const WindowDesc kWindowDescs[kWindowCount] =
    {
        { "MultiWindowRT.Window0", 176u, 144u, Color4f(0.07f, 0.11f, 0.18f, 1.0f), 0x4D57523001020304ull, false },
        { "MultiWindowRT.Window1", 132u, 160u, Color4f(0.15f, 0.08f, 0.11f, 1.0f), 0x4D57523111223344ull, true  },
        { "MultiWindowRT.Window2", 160u, 128u, Color4f(0.08f, 0.15f, 0.10f, 1.0f), 0x4D57523255667788ull, true  },
    };

    const Color4f kPaletteColors[kPaletteCount] =
    {
        Color4f(0.95f, 0.28f, 0.24f, 1.0f),
        Color4f(0.96f, 0.72f, 0.18f, 1.0f),
        Color4f(0.23f, 0.78f, 0.43f, 1.0f),
        Color4f(0.22f, 0.62f, 0.94f, 1.0f),
        Color4f(0.66f, 0.39f, 0.94f, 1.0f),
        Color4f(0.94f, 0.42f, 0.74f, 1.0f),
    };

    constexpr float kQuadPosition[12] =
    {
        -1.0f, -1.0f,
        -1.0f,  1.0f,
         1.0f, -1.0f,
         1.0f, -1.0f,
        -1.0f,  1.0f,
         1.0f,  1.0f,
    };

    struct QuadPalette
    {
        ::hgl::mtl::MaterialRecipe recipe{};
        PrimitiveAsset assets[kPaletteCount]{};
        Geometry *geometries[kPaletteCount]{};

        bool Init(GraphicsContext *gc)
        {
            if (!gc)
                return false;

            auto *device = gc->GetDevice();
            auto *buffer_manager = gc->GetBufferManager();
            auto *registry = gc->GetGeometryAssetRegistry();
            if (!device || !buffer_manager || !registry)
                return false;

            const ::hgl::mtl::MaterialRecipe *loaded =
                gc->FindOrLoadMaterialRecipe("AutoInstance.VertexColor");
            if (!loaded)
            {
                GLogError(u8"[MultiWindowRT] 无法加载 AutoInstance.VertexColor 配方");
                return false;
            }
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

                AnsiString geo_name = "MultiWindowRT.Shape" + AnsiString::numberOf(i);
                GeometryCreater creater(device, format, buffer_manager);
                if (!creater.Init(geo_name.c_str(), 6u)
                 || !creater.WriteVertexAttribBuffer(VAN::Position, VF_V2F, kQuadPosition)
                 || !creater.WriteVertexAttribBuffer(VAN::Color, VF_V4F, color_data))
                {
                    GLogError(u8"[MultiWindowRT] 图元顶点流创建失败 palette=%u", i);
                    return false;
                }

                Geometry *geometry = creater.Create();
                if (!geometry)
                    return false;

                geometry = registry->AdoptRuntimeGeometry(
                    geometry,
                    ToU8String(AnsiString("runtime:MultiWindowRT.Shape") + AnsiString::numberOf(i)),
                    "[MultiWindowRT]");
                if (!geometry)
                    return false;

                geometries[i] = geometry;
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

    struct WindowState
    {
        AnsiString name;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint64_t seed = 0u;
        bool animate = false;
        hgl::math::RandomGenerator rng;
        AutoDelete<OffscreenWorld> offscreen;
        Shape shapes[kShapeCount]{};
        Transform2DComponent *composite_transform = nullptr;
        Sprite2DComponent *composite_sprite = nullptr;
        bool resize_applied = false;

        bool Init(WorkObject *owner, QuadPalette *palette, const WindowDesc &desc)
        {
            if (!owner || !palette)
                return false;

            name = desc.name;
            width = desc.width;
            height = desc.height;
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

            offscreen = OffscreenWorld::Create(owner->GetGraphicsContext(),
                                               owner->GetECSContext(), rt_desc).release();
            if (!offscreen || !offscreen->GetWorld())
            {
                GLogError(u8"[MultiWindowRT] 离屏窗口创建失败: %s", name.c_str());
                return false;
            }

            ECSContext *world = offscreen->GetWorld();
            for (uint32_t i = 0; i < kShapeCount; ++i)
            {
                Shape &shape = shapes[i];
                shape.entity = world->CreateEntity<Entity>(
                    AnsiString("Shape_") + AnsiString::numberOf(i));
                if (!shape.entity)
                    return false;

                const TransformID tid = world->Spatial().CreateTransform(
                    shape.entity->GetEntityID(), Mobility::Movable);
                if (tid == INVALID_TRANSFORM_ID)
                    return false;

                shape.color = static_cast<uint32_t>(rng.NextInt(0, static_cast<int>(kPaletteCount) - 1));
                shape.center_x = rng.NextFloat(-0.58f, 0.58f);
                shape.center_y = rng.NextFloat(-0.58f, 0.58f);
                shape.half_width = rng.NextFloat(0.07f, 0.17f);
                shape.half_height = rng.NextFloat(0.07f, 0.17f);
                shape.transform = world->Spatial().GetTransform(tid);
                ApplyShape(world, palette, shape, true);
            }

            ECSContext *main_world = owner->GetECSContext();
            Entity *composite = main_world->CreateEntity<Entity>(
                AnsiString("Composite_") + name);
            if (!composite)
                return false;

            composite_transform = composite->AddComponent<Transform2DComponent>();
            composite_sprite = composite->AddComponent<Sprite2DComponent>();
            if (!composite_transform || !composite_sprite)
                return false;

            OSString uri = OSString(OS_TEXT("rt:")) + FromRenderTargetName(name) + OSString(OS_TEXT(":color0"));
            composite_sprite->SetTextureURI(uri);
            return true;
        }

        void ApplyShape(ECSContext *world, QuadPalette *palette, Shape &shape, bool set_asset)
        {
            if (!world || !palette || !shape.entity)
                return;

            if (set_asset)
            {
                hgl::ecs::GeometryData *geometry_data = world->GetOrCreateGeometryData(shape.entity);
                if (geometry_data)
                    geometry_data->SetPrimitiveAsset(&palette->assets[shape.color]);
            }

            shape.transform.SetLocalPosition(glm::vec3(shape.center_x, shape.center_y, 0.0f));
            shape.transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
            shape.transform.SetLocalScale(glm::vec3(shape.half_width, shape.half_height, 1.0f));
        }

        void UpdateRandomShape(QuadPalette *palette)
        {
            if (!animate || !offscreen || !offscreen->GetWorld())
                return;

            ECSContext *world = offscreen->GetWorld();
            Shape &shape = shapes[static_cast<uint32_t>(rng.NextInt(0, static_cast<int>(kShapeCount) - 1))];
            shape.color = static_cast<uint32_t>(rng.NextInt(0, static_cast<int>(kPaletteCount) - 1));
            shape.center_x = rng.NextFloat(-0.58f, 0.58f);
            shape.center_y = rng.NextFloat(-0.58f, 0.58f);
            shape.half_width = rng.NextFloat(0.07f, 0.17f);
            shape.half_height = rng.NextFloat(0.07f, 0.17f);
            ApplyShape(world, palette, shape, true);
        }

        bool Resize(const uint32_t new_width, const uint32_t new_height)
        {
            if (!offscreen)
                return false;
            if (!offscreen->Resize(new_width, new_height))
                return false;

            width = new_width;
            height = new_height;
            return true;
        }

        void Render(float delta_time)
        {
            if (offscreen)
                offscreen->Render(delta_time);
        }

        bool Release(AnsiString &io_reason)
        {
            if (!offscreen)
                return true;
            if (!offscreen->DestroyDependents(io_reason))
                return false;
            return true;
        }
    };

    struct TargetImage
    {
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t changed = 0u;
        uint64_t hash = 0ull;
    };

    bool CaptureTarget(IRenderTarget *rt, TargetImage &out)
    {
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!rt || !ReadbackColorTarget(rt, pixels, 0, &info)
         || !info.valid || info.width == 0u || info.height == 0u
         || info.pixel_size < 3u)
            return false;

        const size_t byte_count = static_cast<size_t>(info.row_pitch) * info.height;
        if (pixels.GetCount() < byte_count)
            return false;

        const uint8_t *data = pixels.GetData();
        const uint8_t *corner = data;
        uint32_t changed = 0u;
        for (uint32_t y = 0; y < info.height; ++y)
        {
            for (uint32_t x = 0; x < info.width; ++x)
            {
                const uint8_t *pixel = data + y * info.row_pitch + x * info.pixel_size;
                if (pixel[0] != corner[0] || pixel[1] != corner[1] || pixel[2] != corner[2])
                    ++changed;
            }
        }

        hgl::hash::FNV1aHasher64 hasher;
        hasher.AppendBytes(data, byte_count);

        out.width = info.width;
        out.height = info.height;
        out.changed = changed;
        out.hash = static_cast<uint64_t>(hasher);
        return true;
    }
}

class MultiWindowRTApp final : public ulre_example::ExampleAppBase
{
    QuadPalette palette_;
    WindowState windows_[kWindowCount]{};
    bool initialized_ = false;
    bool initial_captured_ = false;
    TargetImage initial_images_[kWindowCount]{};

public:
    MultiWindowRTApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "MWR";
        cfg.dump_prefix = "mwrdump";
        cfg.selfcheck_tag = "MWRSELF";
        // 自检由本示例在 OnTick 中根据真实离屏读回执行；禁用基类的固定摘要比对。
        cfg.selfcheck_frame = 0xFFFFFFFFu;
        SetupExampleConfig(cfg);
    }

    bool OnInit() override
    {
        GraphicsContext *gc = GetGraphicsContext();
        if (!gc || !GetECSContext())
            return false;

        if (!palette_.Init(gc))
            return false;

        for (uint32_t i = 0; i < kWindowCount; ++i)
        {
            if (!windows_[i].Init(this, &palette_, kWindowDescs[i]))
            {
                GLogError(u8"[MultiWindowRT] 窗口初始化失败 index=%u", i);
                return false;
            }
        }

        SetClearColor(Color4f(0.025f, 0.03f, 0.04f, 1.0f));
        initialized_ = true;
        return true;
    }

    bool ReleaseOwnedTrees(AnsiString &io_reason) override
    {
        for (uint32_t i = 0; i < kWindowCount; ++i)
        {
            if (!windows_[i].Release(io_reason))
            {
                GLogError(u8"[MultiWindowRT] 离屏窗口释放失败 index=%u: %s", i, io_reason.c_str());
                return false;
            }
        }
        return true;
    }

    void OnPreTick(double /*delta_time*/) override
    {
        if (!initialized_)
            return;

        const uint32_t frame = GetCurrentFrame();
        if (frame == kResizeFrame && !windows_[2].resize_applied)
        {
            windows_[2].resize_applied = true;
            if (!windows_[2].Resize(200u, 112u))
                GLogWarning(u8"[MultiWindowRT] Window2 resize 被拒绝，保留旧尺寸");
        }

        for (uint32_t i = 0; i < kWindowCount; ++i)
        {
            windows_[i].UpdateRandomShape(&palette_);
            windows_[i].Render(0.016f);
        }

        UpdateCompositeLayout();
    }

    void OnTick(double delta_time) override
    {
        (void)delta_time;
        if (!initialized_)
            return;

        if (IsSelfCheckEnabled())
        {
            if (!initial_captured_ && GetCurrentFrame() == kResizeFrame)
            {
                initial_captured_ = true;
                for (uint32_t i = 0; i < kWindowCount; ++i)
                {
                    if (!CaptureTarget(windows_[i].offscreen->GetRenderTarget(), initial_images_[i]))
                    {
                        GLogError(u8"[MultiWindowRT] 初始离屏读回失败 window=%u", i);
                        RequestExit(1);
                        return;
                    }
                }
            }

            if (GetCurrentFrame() == kSelfCheckFrame)
                CheckWindows();
        }
    }

private:
    void UpdateCompositeLayout()
    {
        const VkExtent2D *extent = GetExtent();
        if (!extent || extent->width == 0u || extent->height == 0u)
            return;

        const float main_w = static_cast<float>(extent->width);
        const float main_h = static_cast<float>(extent->height);
        float total_w = 0.0f;
        float max_h = 0.0f;
        for (uint32_t i = 0; i < kWindowCount; ++i)
        {
            total_w += static_cast<float>(windows_[i].width);
            if (static_cast<float>(windows_[i].height) > max_h)
                max_h = static_cast<float>(windows_[i].height);
        }
        const float gap = 16.0f;
        total_w += gap * static_cast<float>(kWindowCount - 1u);

        float scale = 1.0f;
        if (total_w * scale > main_w * 0.9f)
            scale = main_w * 0.9f / total_w;
        if (max_h * scale > main_h * 0.9f)
            scale = main_h * 0.9f / max_h;

        float x = (main_w - total_w * scale) * 0.5f;
        for (uint32_t i = 0; i < kWindowCount; ++i)
        {
            WindowState &window = windows_[i];
            if (!window.composite_transform)
                continue;

            const float w = static_cast<float>(window.width) * scale;
            const float h = static_cast<float>(window.height) * scale;
            const float y = (main_h - h) * 0.5f;
            window.composite_transform->SetLocalPosition(x, y);
            window.composite_transform->SetSize(w, h);
            x += w + gap * scale;
        }
    }

    void CheckWindows()
    {
        if (!initial_captured_)
        {
            GLogError(u8"[MultiWindowRT] 缺少基准读回");
            NotifyExampleSelfCheckResult(false);
            RequestExit(1);
            return;
        }

        bool ok = true;
        TargetImage current[kWindowCount]{};
        for (uint32_t i = 0; i < kWindowCount; ++i)
        {
            if (!CaptureTarget(windows_[i].offscreen->GetRenderTarget(), current[i]))
            {
                GLogError(u8"[MultiWindowRT] 自检读回失败 window=%u", i);
                NotifyExampleSelfCheckResult(false);
                RequestExit(1);
                return;
            }

            if (current[i].changed < 64u)
            {
                GLogError(u8"[MultiWindowRT] window=%u 未绘制出可见图元 changed=%u",
                          i, current[i].changed);
                ok = false;
            }

            if (i == 0u && current[i].hash != initial_images_[i].hash)
            {
                GLogError(u8"[MultiWindowRT] 静态窗口内容意外改变");
                ok = false;
            }
            if (i != 0u && current[i].hash == initial_images_[i].hash)
            {
                GLogError(u8"[MultiWindowRT] 动态窗口内容未产生变化 window=%u", i);
                ok = false;
            }
        }

        if (current[2].width != 200u || current[2].height != 112u)
        {
            GLogError(u8"[MultiWindowRT] Window2 resize 后尺寸不符：%ux%u",
                      current[2].width, current[2].height);
            ok = false;
        }

        GLogInfo(u8"[MWRSELF] 多窗口离屏自检%s：window0=%ux%u hash=0x%016llX，window1=%ux%u hash=0x%016llX，window2=%ux%u hash=0x%016llX",
                 ok ? "通过" : "失败",
                 current[0].width, current[0].height, static_cast<unsigned long long>(current[0].hash),
                 current[1].width, current[1].height, static_cast<unsigned long long>(current[1].hash),
                 current[2].width, current[2].height, static_cast<unsigned long long>(current[2].hash));
        NotifyExampleSelfCheckResult(ok);
        RequestExit(ok ? 0 : 1);
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<MultiWindowRTApp>(OS_TEXT("Multi Window Color-Only Offscreen RT"), argc, argv, 1280, 720);
}

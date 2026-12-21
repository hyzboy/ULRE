// Editor/Debug 常用线框几何体展示：全部通过 DebugLineShapeManager 无 Entity/Component 合并绘制
// Showcases common editor/debug wire shapes rendered by DebugLineShapeManager (native LineList, palette colors).

#include<hgl/app/WorkManager.h>
#include<hgl/app/AppExit.h>
#include "../Shared/ExampleBoundedRun.h"
#include<hgl/color/Color.h>
#include<hgl/log/Log.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/String.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/support/line/DebugLineShapeManager.h>
#include<hgl/ecs/support/line/LineShapeTypes.h>
#if ULRE_ENABLE_PROFILING
#include<hgl/ecs/support/debug/ProfOverlaySystem.h>
#endif

#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/render/vulkan/Format.h>
#include<hgl/util/hash/FNV1a.h>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cmath>
#include<cstring>
#include<cstdlib>

using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;

using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    constexpr uint32_t EXPECTED_SHAPE_COUNT = 30u;
    constexpr float SELFCHECK_CLEAR_RGB[3] = { 0.2f, 0.2f, 0.2f };
    constexpr float SELFCHECK_CLEAR_TOLERANCE = 0.03f;

    struct SelfCheckRGB
    {
        float r = 0.0f;
        float g = 0.0f;
        float b = 0.0f;
    };

    bool DecodeSelfCheckRGB(const VkFormat format, const uint8_t *px, SelfCheckRGB &out)
    {
        switch (format)
        {
            case VK_FORMAT_R8G8B8A8_UNORM:
            case VK_FORMAT_R8G8B8A8_SRGB:
                out = { float(px[0]) / 255.0f, float(px[1]) / 255.0f, float(px[2]) / 255.0f };
                return true;
            case VK_FORMAT_B8G8R8A8_UNORM:
            case VK_FORMAT_B8G8R8A8_SRGB:
                out = { float(px[2]) / 255.0f, float(px[1]) / 255.0f, float(px[0]) / 255.0f };
                return true;
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            {
                uint32_t v = 0;
                std::memcpy(&v, px, sizeof(v));
                out = { float(v & 1023u) / 1023.0f,
                        float((v >> 10) & 1023u) / 1023.0f,
                        float((v >> 20) & 1023u) / 1023.0f };
                return true;
            }
            case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            {
                uint32_t v = 0;
                std::memcpy(&v, px, sizeof(v));
                out = { float((v >> 20) & 1023u) / 1023.0f,
                        float((v >> 10) & 1023u) / 1023.0f,
                        float(v & 1023u) / 1023.0f };
                return true;
            }
            default:
                return false;
        }
    }

    float MaxRGBDelta(const SelfCheckRGB &a, const SelfCheckRGB &b)
    {
        const float dr = std::fabs(a.r - b.r);
        const float dg = std::fabs(a.g - b.g);
        const float db = std::fabs(a.b - b.b);
        return dr > dg ? (dr > db ? dr : db) : (dg > db ? dg : db);
    }

    LineColorScheme MakePrimaryColors(const COLOR primary, const COLOR secondary = COLOR::LightGray)
    {
        LineColorScheme colors{};
        colors.palette_index[size_t(LineColorRole::Primary)] = static_cast<uint8_t>(primary);
        colors.palette_index[size_t(LineColorRole::Secondary)] = static_cast<uint8_t>(secondary);
        return colors;
    }

    // 相机本地空间 +Y 朝上、-Z 朝前；先绕 X +90° 立起，再按世界 Z 旋转。
    math::Matrix4f MakeCameraIconMatrix(const glm::vec3 &position, const float yaw_deg)
    {
        return math::TranslateMatrix(position)
             * math::AxisZRotate(glm::radians(yaw_deg))
             * math::AxisXRotate(glm::radians(90.0f));
    }
}

class RenderDebugLineShapesApp : public WorkObject
{
private:
    ECSContext *ecs_context = nullptr;
    DebugLineShapeManager *line_shape_manager = nullptr;
    Entity *camera_entity = nullptr;

    ulre_example::BoundedRun bounded_run_{"DLS"};
    bool selfcheck = false;
    uint32_t selfcheck_frame = 0;
    uint32_t selfcheck_samples = 0;
    uint64_t selfcheck_first_hash = 0;

    LineShapeHandle AddShapeMatrix(const LineShapeDesc &desc,
                                   const LineColorScheme &colors,
                                   const math::Matrix4f &matrix)
    {
        const LineShapeHandle handle = line_shape_manager->CreateShape(desc, colors, matrix);
        if (!handle.IsValid())
            GLogError(u8"[DLS] CreateShape failed (type=%d)", int(desc.type));
        return handle;
    }

    LineShapeHandle AddShapeAt(const LineShapeDesc &desc,
                               const LineColorScheme &colors,
                               const glm::vec3 &position,
                               const float rotate_z_deg = 0.0f)
    {
        math::Matrix4f matrix = glm::translate(math::Matrix4f(1.0f), position);
        if (rotate_z_deg != 0.0f)
            matrix = matrix * glm::rotate(math::Matrix4f(1.0f), glm::radians(rotate_z_deg), glm::vec3(0.0f, 0.0f, 1.0f));
        return AddShapeMatrix(desc, colors, matrix);
    }

    bool InitShapes()
    {
        line_shape_manager = GetDebugLineShapeManager(ecs_context);
        if (!line_shape_manager)
        {
            GLogError(u8"[DLS] DebugLineShapeManager not registered");
            return false;
        }

        // 6x5 展区：列 -10..10、行 8..-8，行内按类别分组。
        int created = 0;

        // 第 0 行：既有基础/圆滑/复合形状。
        if (AddShapeAt(MakeBoxShapeDesc({2.0f, 2.0f, 2.0f}), MakePrimaryColors(COLOR::GoldenYellow),
                       glm::vec3(-10.0f, 8.0f, 1.5f), 25.0f).IsValid()) ++created;
        if (AddShapeAt(MakeRoundedBoxShapeDesc({2.2f, 1.8f, 1.6f}, 0.35f, 6), MakePrimaryColors(COLOR::Cyan, COLOR::White),
                       glm::vec3(-6.0f, 8.0f, 1.5f), 20.0f).IsValid()) ++created;
        if (AddShapeAt(MakeRoundedSphereShapeDesc(0.9f, 32, 2), MakePrimaryColors(COLOR::Orange, COLOR::White),
                       glm::vec3(-2.0f, 8.0f, 1.8f)).IsValid()) ++created;
        if (AddShapeAt(MakeCapsuleShapeDesc(0.5f, 0.7f, 24, 4), MakePrimaryColors(COLOR::Lime, COLOR::LightGray),
                       glm::vec3(2.0f, 8.0f, 1.8f), 30.0f).IsValid()) ++created;
        if (AddShapeAt(MakeCylinderShapeDesc(0.65f, 0.9f, 24, 4), MakePrimaryColors(COLOR::Magenta, COLOR::White),
                       glm::vec3(6.0f, 8.0f, 1.8f)).IsValid()) ++created;
        {
            LineShapeDesc compound;
            compound.type = LineShapeType::Compound;
            compound.compound_part_count = 2;
            compound.compound_parts[0].type = LineShapeType::Box;
            compound.compound_parts[0].params.box.size = {1.4f, 1.0f, 1.0f};
            compound.compound_parts[1].type = LineShapeType::Axis;
            compound.compound_parts[1].params.axis.length = 1.2f;
            compound.compound_parts[1].local_matrix = math::TranslateMatrix(0.0f, 0.0f, 0.8f);
            if (AddShapeAt(compound, MakePrimaryColors(COLOR::Tomato, COLOR::White),
                           glm::vec3(10.0f, 8.0f, 1.5f), -20.0f).IsValid()) ++created;
        }

        // 第 1 行：坐标轴、基础方向图元、十字。
        if (AddShapeAt(MakeAxisShapeDesc(1.8f), LineColorScheme{},
                       glm::vec3(-10.0f, 4.0f, 0.8f)).IsValid()) ++created;
        if (AddShapeAt(MakeLineSegmentShapeDesc({-1.2f, -0.5f, 0.0f}, {1.2f, 0.6f, 0.0f}),
                       MakePrimaryColors(COLOR::Lime), glm::vec3(-6.0f, 4.0f, 1.5f)).IsValid()) ++created;
        if (AddShapeAt(MakeRayShapeDesc({-1.0f, -0.5f, 0.0f}, {1.0f, 0.6f, 0.4f}, 2.0f),
                       MakePrimaryColors(COLOR::Cyan), glm::vec3(-2.0f, 4.0f, 1.5f)).IsValid()) ++created;
        if (AddShapeAt(MakeArrowShapeDesc({-1.4f, 0.0f, 0.0f}, {1.4f, 0.0f, 0.0f}, 0.45f, 0.35f),
                       MakePrimaryColors(COLOR::GoldenYellow, COLOR::White), glm::vec3(2.0f, 4.0f, 1.5f), 15.0f).IsValid()) ++created;
        if (AddShapeAt(MakeDoubleArrowShapeDesc({-1.4f, 0.0f, 0.0f}, {1.4f, 0.0f, 0.0f}, 0.35f, 0.3f),
                       MakePrimaryColors(COLOR::Orange, COLOR::White), glm::vec3(6.0f, 4.0f, 1.5f), 15.0f).IsValid()) ++created;
        if (AddShapeAt(MakeCrossShapeDesc(0.9f), MakePrimaryColors(COLOR::Magenta),
                       glm::vec3(10.0f, 4.0f, 1.5f)).IsValid()) ++created;

        // 第 2 行：平面曲线、矩形、网格、菱形标记。
        if (AddShapeAt(MakeCircleShapeDesc(0.9f, 32), MakePrimaryColors(COLOR::Cyan),
                       glm::vec3(-10.0f, 0.0f, 1.5f)).IsValid()) ++created;
        if (AddShapeAt(MakeArcShapeDesc(1.0f, 15.0f, 130.0f, 24), MakePrimaryColors(COLOR::Cyan, COLOR::White),
                       glm::vec3(-6.0f, 0.0f, 1.5f), 20.0f).IsValid()) ++created;
        if (AddShapeAt(MakeSectorShapeDesc(1.0f, 20.0f, 100.0f, 20), MakePrimaryColors(COLOR::Orange, COLOR::White),
                       glm::vec3(-2.0f, 0.0f, 1.5f), -20.0f).IsValid()) ++created;
        if (AddShapeAt(MakeRectangleShapeDesc(1.8f, 1.2f), MakePrimaryColors(COLOR::Lime),
                       glm::vec3(2.0f, 0.0f, 1.5f), 25.0f).IsValid()) ++created;
        if (AddShapeAt(MakePlaneGridShapeDesc(2.6f, 2.6f, 4, 4), MakePrimaryColors(COLOR::LightGray, COLOR::White),
                       glm::vec3(6.0f, 0.0f, 1.5f)).IsValid()) ++created;
        if (AddShapeAt(MakeDiamondShapeDesc({1.1f, 1.1f, 1.8f}), MakePrimaryColors(COLOR::Tomato, COLOR::White),
                       glm::vec3(10.0f, 0.0f, 1.8f)).IsValid()) ++created;

        // 第 3 行：体积体、定位标记、圆环体。
        if (AddShapeAt(MakeSpotlightConeShapeDesc(0.8f, 2.0f, 24, 4, true), MakePrimaryColors(COLOR::DeepSkyBlue, COLOR::White),
                       glm::vec3(-10.0f, -4.0f, 1.8f)).IsValid()) ++created;
        if (AddShapeAt(MakeTruncatedConeShapeDesc(0.9f, 0.45f, 1.8f, 24, 4), MakePrimaryColors(COLOR::Magenta, COLOR::White),
                       glm::vec3(-6.0f, -4.0f, 1.8f)).IsValid()) ++created;
        if (AddShapeAt(MakePyramidShapeDesc(1.8f, 1.4f, 1.8f), MakePrimaryColors(COLOR::Lime, COLOR::White),
                       glm::vec3(-2.0f, -4.0f, 1.6f)).IsValid()) ++created;
        if (AddShapeAt(MakeTruncatedPyramidShapeDesc(1.8f, 1.4f, 0.8f, 0.6f, 1.8f), MakePrimaryColors(COLOR::Cyan, COLOR::White),
                       glm::vec3(2.0f, -4.0f, 1.6f)).IsValid()) ++created;
        if (AddShapeAt(MakeMarkerShapeDesc(0.45f, 1.5f), MakePrimaryColors(COLOR::GoldenYellow, COLOR::White),
                       glm::vec3(6.0f, -4.0f, 0.8f)).IsValid()) ++created;
        if (AddShapeAt(MakeTorusShapeDesc(1.0f, 0.28f, 32, 12, 8), MakePrimaryColors(COLOR::Magenta, COLOR::White),
                       glm::vec3(10.0f, -4.0f, 1.6f)).IsValid()) ++created;

        // 第 4 行：路径、旋转环、旧 Camera、复古 Camera 与独立视锥。
        const math::Vector3f polyline_points[4] = {
            {-1.1f, -0.8f, 0.0f}, {-1.1f, 0.8f, 0.0f}, {0.5f, 1.0f, 0.0f}, {1.2f, -0.6f, 0.0f}
        };
        if (AddShapeAt(MakePolylineShapeDesc(polyline_points, 4, true), MakePrimaryColors(COLOR::Lime),
                       glm::vec3(-10.0f, -8.0f, 1.6f)).IsValid()) ++created;

        const math::Vector3f path_points[4] = {
            {-1.2f, -0.6f, 0.0f}, {-0.2f, 0.7f, 0.0f}, {0.7f, 0.1f, 0.0f}, {1.2f, 0.9f, 0.0f}
        };
        if (AddShapeAt(MakePathArrowShapeDesc(path_points, 4, 0.3f, true), MakePrimaryColors(COLOR::Orange, COLOR::White),
                       glm::vec3(-6.0f, -8.0f, 1.6f)).IsValid()) ++created;

        if (AddShapeAt(MakeRotationRingsShapeDesc(1.0f, 32, 360.0f), LineColorScheme{},
                       glm::vec3(-2.0f, -8.0f, 1.8f)).IsValid()) ++created;

        // 旧 Camera 保持原有语义：机身 + 视锥合在一个形状。
        if (AddShapeMatrix(MakeCameraShapeDesc(50.0f, 1.6f, 0.2f, 2.2f, 0.25f),
                           MakePrimaryColors(COLOR::CornflowerBlue, COLOR::LightGray),
                           MakeCameraIconMatrix(glm::vec3(2.0f, -8.0f, 1.8f), 20.0f)).IsValid()) ++created;

        // 新 RetroCamera 仅绘制机身/胶卷盘/镜头；真实视锥由独立 CameraFrustum 句柄绘制。
        if (AddShapeMatrix(MakeRetroCameraShapeDesc(0.8f), LineColorScheme{},
                           MakeCameraIconMatrix(glm::vec3(6.0f, -8.0f, 1.8f), 20.0f)).IsValid()) ++created;
        if (AddShapeMatrix(MakeCameraFrustumShapeDesc(55.0f, 1.6f, 0.15f, 2.4f),
                           MakePrimaryColors(COLOR::CornflowerBlue, COLOR::LightGray),
                           MakeCameraIconMatrix(glm::vec3(10.0f, -8.0f, 1.8f), 20.0f)).IsValid()) ++created;

        if (created != int(EXPECTED_SHAPE_COUNT))
        {
            GLogError(u8"[DLS] shape creation incomplete: %d/%u", created, EXPECTED_SHAPE_COUNT);
            return false;
        }
        return true;
    }

    void CheckFrame()
    {
        if (!line_shape_manager || line_shape_manager->GetShapeCount() != EXPECTED_SHAPE_COUNT
            || !line_shape_manager->IsDrawReady() || line_shape_manager->GetTotalLineCount() == 0)
        {
            GLogError(u8"[DLS] FAIL: manager state invalid (shapes=%u lines=%u draw_ready=%d)",
                      line_shape_manager ? line_shape_manager->GetShapeCount() : 0u,
                      line_shape_manager ? line_shape_manager->GetTotalLineCount() : 0u,
                      (line_shape_manager && line_shape_manager->IsDrawReady()) ? 1 : 0);
            hgl::app::RequestAppExit(1);
            return;
        }

        auto *target = ecs_context->Environment().GetRenderTarget();
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info{};
        if (!ReadbackColorTarget(target, pixels, 0, &info) || pixels.IsEmpty() || !info.valid
            || info.width == 0 || info.height == 0 || info.pixel_size < 3)
        {
            GLogError(u8"[DLS] FAIL: frame readback unavailable");
            hgl::app::RequestAppExit(1);
            return;
        }

        SelfCheckRGB expected_clear{SELFCHECK_CLEAR_RGB[0], SELFCHECK_CLEAR_RGB[1], SELFCHECK_CLEAR_RGB[2]};
        const uint8_t *base = pixels.GetData();
        uint64_t non_clear_pixels = 0;

        for (uint32_t y = 0; y < info.height; ++y)
        {
            const uint8_t *row = base + size_t(y) * size_t(info.row_pitch);
            for (uint32_t x = 0; x < info.width; ++x)
            {
                SelfCheckRGB rgb{};
                if (!DecodeSelfCheckRGB(info.format, row + size_t(x) * size_t(info.pixel_size), rgb))
                {
                    GLogError(u8"[DLS] FAIL: unsupported readback format=%s", GetVulkanFormatName(info.format));
                    hgl::app::RequestAppExit(1);
                    return;
                }
                if (MaxRGBDelta(rgb, expected_clear) > SELFCHECK_CLEAR_TOLERANCE)
                    ++non_clear_pixels;
            }
        }

        const uint64_t pixel_count = uint64_t(info.width) * uint64_t(info.height);
        if (non_clear_pixels < 500ull || non_clear_pixels * 1000ull < pixel_count)
        {
            GLogError(u8"[DLS] FAIL: wireframe pixels not found (non_clear=%llu total=%llu)",
                      static_cast<unsigned long long>(non_clear_pixels),
                      static_cast<unsigned long long>(pixel_count));
            hgl::app::RequestAppExit(1);
            return;
        }

        hash::FNV1aHasher64 digest;
        digest.AppendBytes(pixels.GetData(), pixels.GetCount());
        const uint64_t frame_hash = digest.Result();

        GLogInfo(u8"[DLS] FRAME sample=%u hash=%016llx shape_count=%u line_count=%u non_clear=%llu format=%s",
                 selfcheck_samples, static_cast<unsigned long long>(frame_hash),
                 line_shape_manager->GetShapeCount(), line_shape_manager->GetTotalLineCount(),
                 static_cast<unsigned long long>(non_clear_pixels), GetVulkanFormatName(info.format));

        if (selfcheck_samples == 0)
        {
            selfcheck_first_hash = frame_hash;
        }
        else if (frame_hash != selfcheck_first_hash)
        {
            GLogError(u8"[DLS] FAIL: frame hash unstable sample=%u hash=%016llx first=%016llx",
                      selfcheck_samples, static_cast<unsigned long long>(frame_hash),
                      static_cast<unsigned long long>(selfcheck_first_hash));
            hgl::app::RequestAppExit(1);
            return;
        }

        if (++selfcheck_samples == 3u)
        {
            GLogInfo(u8"[DLS] PASS: DebugLineShape showcase rendered %u shapes / %u lines stably across three frames",
                     line_shape_manager->GetShapeCount(), line_shape_manager->GetTotalLineCount());
            hgl::app::RequestAppExit(0);
        }
    }

public:
    bool Init() override
    {
        selfcheck = getenv("DLS_SELFCHECK") != nullptr;
        SetClearColor(Color4f(0.2f, 0.2f, 0.2f, 1.0f));

        ecs_context = GetECSContext();
        if (!ecs_context)
            return false;

        if (!InitShapes())
            return false;

        if (!ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);
        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance = 46.0f;
        camera->yaw = 45.0f;
        camera->pitch = -32.0f;
        camera->is_main_camera = true;
        camera->matrix_dirty = true;
        camera->viewport_info = GetViewportInfo();

#if ULRE_ENABLE_PROFILING
        if (selfcheck)
            if (auto overlay = ecs_context->GetSystem<ProfOverlaySystem>())
                overlay->Disable();
#endif
        return true;
    }

    const bool IsDestroy() const override
    {
        return bounded_run_.ShouldExit() || WorkObject::IsDestroy();
    }

    void Tick(double delta_time) override
    {
        bounded_run_.TickFrame();
        WorkObject::Tick(delta_time);
        if (!selfcheck)
            return;

        if (++selfcheck_frame >= 60u)
        {
            GLogError(u8"[DLS] FAIL: self-check frame budget exhausted");
            hgl::app::RequestAppExit(1);
            return;
        }

        if (selfcheck_frame >= 8u)
        {
            auto *target = dynamic_cast<SwapchainRenderTarget *>(ecs_context->Environment().GetRenderTarget());
            if (!target)
            {
                GLogError(u8"[DLS] FAIL: self-check requires a swapchain");
                hgl::app::RequestAppExit(1);
                return;
            }
            target->SetInFrameReadbackHook([this]() { CheckFrame(); });
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<RenderDebugLineShapesApp>(OS_TEXT("Render Debug Line Shapes"), argc, argv, 1280, 720);
}

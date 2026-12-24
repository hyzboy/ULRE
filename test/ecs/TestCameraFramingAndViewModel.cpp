// TestCameraFramingAndViewModel.cpp —— 相机取景/交互换算判据
//
// 判据（红的样子）：
//   段 1：取景距离由垂直/水平半视角较小者决定（窄视口必须比宽视口更远）
//   段 2：每像素世界尺寸 = 2·d·tan(fovY/2)/viewport_height（分辨率/FOV/距离变化时同式）
//   段 3：FocusCameraOnSphere 写目标/距离/缩放范围，并记住聚焦球供 F 键复用
#include <hgl/ecs/support/camera/CameraFraming.h>
#include <hgl/ecs/components/CameraComponent.h>
#include <hgl/scene/ubo/ViewportInfo.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cmath>

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::render;

namespace
{
    bool Near(const float a, const float b, const float eps = 1e-4f)
    {
        return std::fabs(a - b) <= eps;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCameraFramingAndViewModel"));

    // 段 1：宽视口受垂直 FOV 限制；窄视口受水平半视角限制，距离必须更大
    {
        const float wide = CameraFraming::ComputeDistanceForSphere(1.0f, 45.0f, 16.0f / 9.0f, 1.0f);
        const float expect_wide = 1.0f / std::sin(22.5f * CameraFraming::kDegToRad);
        if (!Near(wide, expect_wide, 1e-3f))
        {
            GLogError(u8"Test 1 Failed: 宽视口取景距离错误 got=%.6f want=%.6f", wide, expect_wide);
            return 1;
        }

        const float narrow = CameraFraming::ComputeDistanceForSphere(1.0f, 45.0f, 0.5f, 1.0f);
        const float tan_h = std::tan(22.5f * CameraFraming::kDegToRad) * 0.5f;
        const float expect_narrow = std::sqrt(1.0f + tan_h * tan_h) / tan_h;
        if (!Near(narrow, expect_narrow, 1e-3f) || !(narrow > wide))
        {
            GLogError(u8"Test 1 Failed: 窄视口取景距离错误 got=%.6f want=%.6f wide=%.6f",
                      narrow, expect_narrow, wide);
            return 1;
        }

        if (CameraFraming::ComputeDistanceForSphere(0.0f, 45.0f, 1.0f) != 0.0f
            || CameraFraming::ComputeDistanceForSphere(1.0f, 180.0f, 1.0f) != 0.0f
            || CameraFraming::ComputeDistanceForSphere(1.0f, 45.0f, 0.0f) != 0.0f)
        {
            GLogError(u8"Test 1 Failed: 非法输入应返回 0");
            return 1;
        }

        const float margin_distance = CameraFraming::ComputeDistanceForSphere(1.0f, 45.0f, 16.0f / 9.0f,
                                                                              CameraFraming::kDefaultFramingMargin);
        if (!Near(margin_distance, expect_wide * CameraFraming::kDefaultFramingMargin, 1e-3f))
        {
            GLogError(u8"Test 1 Failed: 留白系数未生效");
            return 1;
        }

        GLogInfo(u8"Test 1 Passed: 宽/窄视口取景距离与留白系数符合预期。");
    }

    // 段 2：每像素世界尺寸
    {
        CameraComponent camera("FramingTest");
        ViewportInfo vp;
        vp.Set(1280, 720);
        camera.viewport_info = &vp;
        camera.fov = 45.0f;
        camera.distance = 10.0f;

        const float wpp = CameraFraming::ComputeWorldUnitsPerPixel(camera);
        const float expect = 2.0f * 10.0f * std::tan(22.5f * CameraFraming::kDegToRad) / 720.0f;
        if (!Near(wpp, expect, 1e-6f))
        {
            GLogError(u8"Test 2 Failed: world-per-pixel 错误 got=%.8f want=%.8f", wpp, expect);
            return 2;
        }

        // 视口高度翻倍 ⇒ 每像素世界尺寸减半（同样距离/FOV 下画面覆盖更大范围）
        ViewportInfo vp2;
        vp2.Set(1280, 1440);
        camera.viewport_info = &vp2;
        if (!Near(CameraFraming::ComputeWorldUnitsPerPixel(camera), expect * 0.5f, 1e-6f))
        {
            GLogError(u8"Test 2 Failed: 视口高度变化时 world-per-pixel 未按比例变化");
            return 2;
        }

        camera.viewport_info = nullptr;
        if (CameraFraming::ComputeWorldUnitsPerPixel(camera) != 0.0f)
        {
            GLogError(u8"Test 2 Failed: 无视口时应返回 0");
            return 2;
        }

        GLogInfo(u8"Test 2 Passed: 每像素世界尺寸随 FOV/距离/视口高度正确换算。");
    }

    // 段 3：FocusCameraOnSphere 写目标/距离/缩放范围 + 记录聚焦球；窄视口取景距离仍在范围内
    {
        CameraComponent camera("FocusTest");
        ViewportInfo vp;
        vp.Set(1280, 720);
        camera.viewport_info = &vp;
        camera.fov = 45.0f;
        camera.near_plane = 0.1f;

        const math::Vector3f center(1.0f, 2.0f, 3.0f);
        const float radius = 2.0f;
        if (!CameraFraming::FocusCameraOnSphere(&camera, center, radius))
        {
            GLogError(u8"Test 3 Failed: 有效包围球取景失败");
            return 3;
        }

        const float expect_distance = CameraFraming::ComputeDistanceForSphere(radius, 45.0f, 16.0f / 9.0f);
        if (!Near(camera.target.x, center.x) || !Near(camera.target.y, center.y) || !Near(camera.target.z, center.z)
            || !Near(camera.distance, expect_distance, 1e-3f)
            || camera.focus_radius != radius
            || !Near(camera.focus_center.x, center.x) || !Near(camera.focus_center.y, center.y) || !Near(camera.focus_center.z, center.z)
            || !camera.matrix_dirty)
        {
            GLogError(u8"Test 3 Failed: 聚焦结果未写回相机（distance=%.4f want=%.4f）",
                      camera.distance, expect_distance);
            return 3;
        }

        // 半径 2 / near 0.1：最近 = max(0.1, 0.2) = 0.2；最远 = 200
        if (!Near(camera.min_distance, 0.2f, 1e-4f) || !Near(camera.max_distance, 200.0f, 1e-2f))
        {
            GLogError(u8"Test 3 Failed: 缩放范围错误 min=%.4f max=%.4f",
                      camera.min_distance, camera.max_distance);
            return 3;
        }

        // 极小模型：最近距离由 2×近平面托底，避免钻进近裁剪面
        CameraComponent small_cam("SmallFocus");
        ViewportInfo small_vp;
        small_vp.Set(1280, 720);
        small_cam.viewport_info = &small_vp;
        small_cam.near_plane = 0.1f;
        if (!CameraFraming::FocusCameraOnSphere(&small_cam, math::Vector3f(0, 0, 0), 0.01f))
        {
            GLogError(u8"Test 3 Failed: 小模型取景失败");
            return 3;
        }
        if (!Near(small_cam.min_distance, 0.2f, 1e-4f))
        {
            GLogError(u8"Test 3 Failed: 小模型最近距离未受近平面保护 got=%.4f", small_cam.min_distance);
            return 3;
        }

        // 窄视口：取景距离变大，但 max_distance 必须容纳它
        CameraComponent narrow_cam("NarrowFocus");
        ViewportInfo narrow_vp;
        narrow_vp.Set(400, 800);
        narrow_cam.viewport_info = &narrow_vp;
        if (!CameraFraming::FocusCameraOnSphere(&narrow_cam, math::Vector3f(0, 0, 0), 2.0f)
            || !Near(narrow_cam.distance, CameraFraming::ComputeDistanceForSphere(2.0f, narrow_cam.fov, 0.5f), 1e-3f)
            || narrow_cam.max_distance < narrow_cam.distance)
        {
            GLogError(u8"Test 3 Failed: 窄视口取景被 max_distance 截断（distance=%.4f max=%.4f）",
                      narrow_cam.distance, narrow_cam.max_distance);
            return 3;
        }

        if (CameraFraming::FocusCameraOnSphere(&camera, center, 0.0f))
        {
            GLogError(u8"Test 3 Failed: 零半径不应改变相机");
            return 3;
        }

        GLogInfo(u8"Test 3 Passed: 取景目标/距离/缩放范围与近平面保护正确。");
    }

    GLogInfo(u8"=== Camera framing contracts passed! ===");
    return 0;
}

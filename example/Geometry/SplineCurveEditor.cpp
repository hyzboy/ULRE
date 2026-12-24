// SplineCurveEditor —— 用 TransformGizmoSystem 拖动控制点，实时编辑单段三次 Bezier Spline。
//
// 交互：
//   [1]/[2]/[3]/[4] 或 [Tab] 选择控制点 P0/P1/P2/P3；
//   鼠标左键拖动 Gizmo 的 X/Y/Z 箭头移动当前控制点，道路网格随曲线实时重发布；
//   [R] 恢复初始曲线；左键拖空白旋转相机，右键平移，滚轮缩放。
//   黄色菱形为当前选中的控制点，蓝色为端点，橙色为控制柄；橙色折线为控制多边形，青色为实际曲线。
//   操作提示同时输出到日志（本示例的 SplineMesh + DynamicMesh + Gizmo 叠加下不再添加 Text HUD，
//   避免单个命令缓冲的 48 项资源用途槽被文字绘制推至越界）。
//   SCE_SELF_TEST=1 配合 SCE_FRAMES 可自动拖拽 P0~P3 并校验网格发布版本变化。
//
// 范围：只有一条曲线、一个三次 Bezier 分段和四个控制点（P0/P3 为端点，P1/P2 为控制柄），
// 不提供多段曲线、增删节点或旋转/缩放 Gizmo。源几何由示例注册为图元资产，编辑只更新正式
// SplineMeshComponent 的曲线与修订；局部烘焙、候选发布和绘制由 ECS 管理。
#include<hgl/world/assembly/gizmo/TransformGizmoSystem.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/render/SystemGroupPolicy.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include<hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include<hgl/ecs/components/SplineMeshComponent.h>
#include<hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/scene/vulkan/assets/GeometryAsset.h>
#include<hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/geo/GeometryBuilder.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/render/DynamicMesh.h>
#include<hgl/io/event/MouseEvent.h>
#include<hgl/io/event/KeyboardEvent.h>
#include<hgl/graph/CameraInfo.h>
#include<hgl/math/Vector.h>
#include<hgl/log/Log.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/app/WorkManager.h>
#include "../Shared/ExampleAppBase.h"
#include<glm/glm.hpp>
#include<cmath>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::mtl;
using namespace hgl::ecs;
using namespace hgl::curve;
using namespace hgl::scene;
using namespace hgl::world;

namespace
{
    constexpr char kRoadRecipe[] =
        "rcp:pack(ShaderLibrary):asset/recipe/Examples/Environment/BasicLitSunDirection.Lit";
    constexpr char kRoadMaterialData[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/basic_lit_sun_direction";

    constexpr uint32_t kControlPointCount = 4u;
    constexpr uint32_t kCurveSections = 64u;
    constexpr uint32_t kRoadLongitudinalSegments = 64u;
    constexpr uint32_t kGuidePointCount = 65u;
    constexpr float kRoadHalfWidth = 1.15f;

    // 一条 S 形单段三次 Bezier：P0/P3 是曲线端点，P1/P2 是独立可拖动的控制柄。
    const math::Vector3f kInitialControlPoints[kControlPointCount] = {
        { -5.2f, 0.0f,  0.2f },
        { -2.4f, 0.0f,  4.6f },
        {  2.4f, 0.0f, -4.6f },
        {  5.2f, 0.0f,  0.2f },
    };

    const char *ControlPointName(const uint32_t index)
    {
        switch(index)
        {
            case 0u: return "P0 起点";
            case 1u: return "P1 起点控制柄";
            case 2u: return "P2 终点控制柄";
            case 3u: return "P3 终点";
            default: return "未知";
        }
    }

    bool KeyPressed(const bool down, bool &previous)
    {
        const bool pressed = down && !previous;
        previous = down;
        return pressed;
    }

    DynamicMeshVertex MakeDMVertex(const math::Vector3f &p, const float r, const float g, const float b, const float a = 1.0f)
    {
        DynamicMeshVertex v{};
        v.position[0] = p.x;
        v.position[1] = p.y;
        v.position[2] = p.z;
        v.color[0] = r;
        v.color[1] = g;
        v.color[2] = b;
        v.color[3] = a;
        return v;
    }

    // 面向相机的细带，用于画控制多边形与实际 Bezier 中心线。
    void AppendGuideSegment(ValueArray<DynamicMeshVertex> &vertices,
                            ValueArray<uint32_t> &indices,
                            const math::Vector3f &a,
                            const math::Vector3f &b,
                            const math::Vector3f &camera_pos,
                            const float half_width,
                            const float r, const float g, const float bl)
    {
        const math::Vector3f view = camera_pos - (a + b) * 0.5f;
        math::Vector3f side = glm::cross(b - a, view);
        const float side_len = glm::length(side);
        if(side_len <= 1e-6f)
            return;
        side *= half_width / side_len;

        const uint32_t base = static_cast<uint32_t>(vertices.GetCount());
        vertices.Add(MakeDMVertex(a - side, r, g, bl));
        vertices.Add(MakeDMVertex(a + side, r, g, bl));
        vertices.Add(MakeDMVertex(b + side, r, g, bl));
        vertices.Add(MakeDMVertex(b - side, r, g, bl));

        static const uint32_t kQuad[6] = { 0u, 1u, 2u, 0u, 2u, 3u };
        for(uint32_t i = 0u; i < 6u; ++i)
            indices.Add(base + kQuad[i]);
    }

    void AppendDiamond(ValueArray<DynamicMeshVertex> &vertices,
                       ValueArray<uint32_t> &indices,
                       const math::Vector3f &center,
                       const float radius,
                       const float r, const float g, const float b)
    {
        const uint32_t base = static_cast<uint32_t>(vertices.GetCount());
        vertices.Add(MakeDMVertex(center + math::Vector3f( 0.0f,  0.0f,  radius), r, g, b));
        vertices.Add(MakeDMVertex(center + math::Vector3f( 0.0f,  0.0f, -radius), r, g, b));
        vertices.Add(MakeDMVertex(center + math::Vector3f( radius, 0.0f,  0.0f), r, g, b));
        vertices.Add(MakeDMVertex(center + math::Vector3f( 0.0f,  radius, 0.0f), r, g, b));
        vertices.Add(MakeDMVertex(center + math::Vector3f(-radius, 0.0f,  0.0f), r, g, b));
        vertices.Add(MakeDMVertex(center + math::Vector3f( 0.0f, -radius, 0.0f), r, g, b));

        static const uint32_t kFaces[24] = {
            0u, 2u, 3u,  0u, 3u, 4u,  0u, 4u, 5u,  0u, 5u, 2u,
            1u, 3u, 2u,  1u, 4u, 3u,  1u, 5u, 4u,  1u, 2u, 5u,
        };
        for(uint32_t i = 0u; i < 24u; ++i)
            indices.Add(base + kFaces[i]);
    }

    // 道路源几何由调用方构建：局部 Y 是变形主轴（必须纵向细分），局部 X 是路宽。
    Geometry *CreateRoadGeometry(GeometryCreater &creater, const uint32_t segments)
    {
        constexpr uint32_t kAcrossSegments = 2u;
        constexpr uint32_t kRowVertices = kAcrossSegments + 1u;
        if(!creater.Init("SplineCurveEditorRoad", (segments + 1u) * kRowVertices,
                         segments * kAcrossSegments * 6u))
            return nullptr;

        inline_geometry::GeometryBuilder builder(&creater);
        if(!builder.IsValid())
            return nullptr;

        for(uint32_t y = 0u; y <= segments; ++y)
        {
            const float v = static_cast<float>(y) / static_cast<float>(segments);
            for(uint32_t x = 0u; x <= kAcrossSegments; ++x)
            {
                const float u = static_cast<float>(x) / static_cast<float>(kAcrossSegments);
                builder.WriteVertex((u * 2.0f - 1.0f) * kRoadHalfWidth, v - 0.5f, 0.0f);
                builder.WriteNTB(0.0f, 0.0f, 1.0f);
                builder.WriteTexCoord(u, v);
            }
        }

        auto indices = creater.GetIndexAccessor<uint32>();
        uint32_t *ip = indices;
        if(!ip)
            return nullptr;
        for(uint32_t y = 0u; y < segments; ++y)
        {
            for(uint32_t x = 0u; x < kAcrossSegments; ++x)
            {
                const uint32_t a = y * kRowVertices + x;
                *ip++ = a; *ip++ = a + 1u; *ip++ = a + kRowVertices;
                *ip++ = a + 1u; *ip++ = a + kRowVertices + 1u; *ip++ = a + kRowVertices;
            }
        }

        return creater.CreateWithAABB(math::Vector3f(-kRoadHalfWidth, -0.5f, 0.0f),
                                     math::Vector3f(kRoadHalfWidth, 0.5f, 0.0f));
    }
}

class SplineCurveEditorApp final : public ulre_example::ExampleAppBase
{
    struct RoadSource
    {
        Entity *entity = nullptr;
        Geometry *geometry = nullptr;
        ::hgl::mtl::MaterialRecipe recipe{};
        PrimitiveAsset primitive{};
    };

    ECSContext *world = nullptr;
    SplineMeshRenderPipeline *spline_pipeline = nullptr;
    DynamicMeshRenderPipeline *dynamic_pipeline = nullptr;
    TransformGizmoSystem *gizmo_system = nullptr;
    CameraComponent *camera = nullptr;

    RoadSource road_source;
    SplineMeshComponent *road_component = nullptr;
    uint32_t overlay_mesh_id = 0u;

    Entity *control_point_entities[kControlPointCount]{};
    math::Vector3f control_points[kControlPointCount]{};
    ValueArray<math::Vector3f> curve_guide_points;
    uint32_t selected_point = 0u;
    bool curve_dirty = false;
    bool publish_failed = false;
    uint64_t frame_index = 0u;
    uint32_t gizmo_change_count = 0u;
    uint32_t reset_count = 0u;

    bool prev_1 = false;
    bool prev_2 = false;
    bool prev_3 = false;
    bool prev_4 = false;
    bool prev_tab = false;
    bool prev_r = false;

    bool GetRoadMeshStats(SplineMeshRecordStats &out) const
    {
        if (!spline_pipeline || !road_source.entity)
            return false;
        return spline_pipeline->GetComponentRecordStats(road_source.entity->GetEntityID(), out);
    }

    // SCE_SELF_TEST=1 时用真实 InputSystem 事件驱动同一套 Gizmo/曲线/发布路径，配合 SCE_FRAMES 有界自检。
    struct SelfTestMove
    {
        uint32_t point;
        uint32_t axis;
        float pixel_distance;
    };
    enum class SelfTestPhase : uint8_t
    {
        WaitReady,
        HoverAxis,
        PressAxis,
        DragAxis,
        ReleaseDrag,
        VerifyAxis,
        ReleaseSelect,
        WaitReset,
        ReleaseReset,
        VerifyReset,
        Complete,
        Failed,
    };
    bool self_test_enabled = false;
    SelfTestPhase self_test_phase = SelfTestPhase::WaitReady;
    uint32_t self_test_move = 0u;
    uint32_t self_test_checks = 0u;
    uint32_t self_test_wait = 0u;
    uint64_t self_test_revision = 0ull;
    math::Vector3f self_test_start_pos{};
    math::Vector2i self_test_start_px{};
    math::Vector2i self_test_end_px{};
    static constexpr SelfTestMove kSelfTestMoves[kControlPointCount] = {
        { 0u, 2u, 60.0f },  // P0 沿 +Z
        { 1u, 0u, 55.0f },  // P1 沿 +X
        { 2u, 1u, 55.0f },  // P2 沿 +Y
        { 3u, 2u, 60.0f },  // P3 沿 +Z
    };

    math::Vector3f AxisVector(const uint32_t axis) const
    {
        if(axis == 0u) return math::Vector3f(1.0f, 0.0f, 0.0f);
        if(axis == 1u) return math::Vector3f(0.0f, 1.0f, 0.0f);
        return math::Vector3f(0.0f, 0.0f, 1.0f);
    }

    io::KeyboardButton SelfTestSelectKey(const uint32_t point) const
    {
        switch(point)
        {
            case 0u: return io::KeyboardButton::_1;
            case 1u: return io::KeyboardButton::_2;
            case 2u: return io::KeyboardButton::_3;
            default: return io::KeyboardButton::_4;
        }
    }

    void SendSelfTestKey(const io::KeyboardButton key, const io::KeyboardEventID event_id)
    {
        auto input_holder = world ? world->GetSystem<InputSystem>() : decltype(world->GetSystem<InputSystem>())();
        if(!input_holder)
            return;
        io::EventHeader header{};
        header.type = io::InputEventSource::Keyboard;
        header.id = static_cast<uint16_t>(event_id);
        io::KeyboardEventData data{};
        data.key = static_cast<uint32_t>(key);
        input_holder->GetEventDispatcher()->OnEvent(header, data.data);
    }

    void SendSelfTestMouse(const io::MouseAction action, const int x, const int y)
    {
        auto input_holder = world ? world->GetSystem<InputSystem>() : decltype(world->GetSystem<InputSystem>())();
        if(!input_holder)
            return;
        io::EventHeader header{};
        header.type = io::InputEventSource::Mouse;
        header.id = static_cast<uint16_t>(action);
        io::MouseEventData data{};
        data.x = static_cast<int16_t>(x);
        data.y = static_cast<int16_t>(y);
        data.button = static_cast<uint8_t>(io::MouseButton::Left);
        data.action = static_cast<uint8_t>(action);
        input_holder->GetEventDispatcher()->OnEvent(header, data.data);
    }

    bool PrepareSelfTestDragPixels(const uint32_t point, const uint32_t axis, const float pixel_distance)
    {
        const ViewportInfo *viewport = GetViewportInfo();
        if(!viewport || !camera)
            return false;
        const math::Vector2u size = viewport->GetViewport();
        if(size.x == 0u || size.y == 0u)
            return false;

        const math::Vector2i root_px = WorldPositionToScreen(control_points[point], &camera->camera_info, size);
        const math::Vector2i along_px = WorldPositionToScreen(control_points[point] + AxisVector(axis),
                                                                &camera->camera_info, size);
        const float dx = static_cast<float>(along_px.x - root_px.x);
        const float dy = static_cast<float>(along_px.y - root_px.y);
        const float len = std::sqrt(dx * dx + dy * dy);
        if(len < 1e-4f)
            return false;
        const float ux = dx / len;
        const float uy = dy / len;
        // 固定像素直径 250 的 Gizmo 箭头可见长度约 52.5px；在 32px 处的轴线上按下。
        self_test_start_px.x = root_px.x + static_cast<int>(std::lround(ux * 32.0f));
        self_test_start_px.y = root_px.y + static_cast<int>(std::lround(uy * 32.0f));
        self_test_end_px.x = self_test_start_px.x + static_cast<int>(std::lround(ux * pixel_distance));
        self_test_end_px.y = self_test_start_px.y + static_cast<int>(std::lround(uy * pixel_distance));
        return self_test_start_px.x > 0 && self_test_start_px.y > 0
            && self_test_start_px.x < static_cast<int>(size.x)
            && self_test_start_px.y < static_cast<int>(size.y)
            && self_test_end_px.x > 0 && self_test_end_px.y > 0
            && self_test_end_px.x < static_cast<int>(size.x)
            && self_test_end_px.y < static_cast<int>(size.y);
    }

    void FailSelfTest(const char *reason)
    {
        self_test_phase = SelfTestPhase::Failed;
        GLogError(u8"[SCE][TEST] FAIL move=%u point=P%u reason=%s",
                  self_test_move, kSelfTestMoves[self_test_move].point, reason);
        RequestExit(1);
    }

    void UpdateSelfTest()
    {
        if(!self_test_enabled || self_test_phase == SelfTestPhase::Complete || self_test_phase == SelfTestPhase::Failed)
            return;
        auto input_holder = world ? world->GetSystem<InputSystem>() : decltype(world->GetSystem<InputSystem>())();
        if(!input_holder)
            return;

        switch(self_test_phase)
        {
            case SelfTestPhase::WaitReady:
            {
                SplineMeshRecordStats stats{};
                const bool ready = frame_index >= 4u && GetRoadMeshStats(stats)
                    && stats.drawable && stats.section_count == kCurveSections;
                if(!ready)
                {
                    if(++self_test_wait > 180u)
                        FailSelfTest("drawable spline mesh not ready");
                    return;
                }
                self_test_revision = stats.published_revision;
                self_test_start_pos = control_points[kSelfTestMoves[0].point];
                if(!PrepareSelfTestDragPixels(kSelfTestMoves[0].point, kSelfTestMoves[0].axis,
                                              kSelfTestMoves[0].pixel_distance))
                {
                    FailSelfTest("invalid projected drag position");
                    return;
                }
                self_test_phase = SelfTestPhase::HoverAxis;
                return;
            }
            case SelfTestPhase::HoverAxis:
                // 先把鼠标停在箭头上（不按键），避免相机在按下帧看到大位移。
                SendSelfTestMouse(io::MouseAction::Move, self_test_start_px.x, self_test_start_px.y);
                self_test_phase = SelfTestPhase::PressAxis;
                return;
            case SelfTestPhase::PressAxis:
                SendSelfTestMouse(io::MouseAction::Pressed, self_test_start_px.x, self_test_start_px.y);
                self_test_phase = SelfTestPhase::DragAxis;
                return;
            case SelfTestPhase::DragAxis:
                if(!input_holder->IsMouseCaptured())
                {
                    FailSelfTest("gizmo did not capture mouse on axis press");
                    return;
                }
                SendSelfTestMouse(io::MouseAction::Move, self_test_end_px.x, self_test_end_px.y);
                self_test_phase = SelfTestPhase::ReleaseDrag;
                return;
            case SelfTestPhase::ReleaseDrag:
                SendSelfTestMouse(io::MouseAction::Released, self_test_end_px.x, self_test_end_px.y);
                self_test_phase = SelfTestPhase::VerifyAxis;
                return;
            case SelfTestPhase::VerifyAxis:
            {
                const SelfTestMove &move = kSelfTestMoves[self_test_move];
                const math::Vector3f axis = AxisVector(move.axis);
                const math::Vector3f delta = control_points[move.point] - self_test_start_pos;
                const float along = glm::dot(delta, axis);
                const float off_axis = glm::length(delta - axis * along);
                SplineMeshRecordStats stats{};
                const bool stats_ok = GetRoadMeshStats(stats);
                if(!stats_ok || !stats.drawable || stats.section_count != kCurveSections)
                {
                    FailSelfTest("mesh not drawable after drag");
                    return;
                }
                if(!(along > 0.15f) || off_axis > 1e-3f)
                {
                    FailSelfTest("control point did not move along requested gizmo axis");
                    return;
                }
                if(stats.published_revision <= self_test_revision)
                {
                    FailSelfTest("SplineMesh revision did not advance after control point move");
                    return;
                }
                ++self_test_checks;
                GLogInfo(u8"[SCE][TEST] P%u axis=%u moved=%.4f published_revision=%llu",
                         move.point, move.axis, along,
                         static_cast<unsigned long long>(stats.published_revision));
                ++self_test_move;
                if(self_test_move >= kControlPointCount)
                {
                    self_test_revision = stats.published_revision;
                    self_test_phase = SelfTestPhase::WaitReset;
                    return;
                }
                const SelfTestMove &next = kSelfTestMoves[self_test_move];
                SendSelfTestKey(SelfTestSelectKey(next.point), io::KeyboardEventID::Pressed);
                self_test_phase = SelfTestPhase::ReleaseSelect;
                return;
            }
            case SelfTestPhase::ReleaseSelect:
            {
                const SelfTestMove &move = kSelfTestMoves[self_test_move];
                SendSelfTestKey(SelfTestSelectKey(move.point), io::KeyboardEventID::Released);
                if(selected_point != move.point)
                {
                    FailSelfTest("keyboard selection did not select expected control point");
                    return;
                }
                SplineMeshRecordStats stats{};
                if(!GetRoadMeshStats(stats))
                {
                    FailSelfTest("record stats unavailable");
                    return;
                }
                self_test_revision = stats.published_revision;
                self_test_start_pos = control_points[move.point];
                if(!PrepareSelfTestDragPixels(move.point, move.axis, move.pixel_distance))
                {
                    FailSelfTest("invalid projected drag position for next control point");
                    return;
                }
                // 下一帧鼠标先移到新控制点的箭头上（按键已松开）。
                self_test_phase = SelfTestPhase::HoverAxis;
                return;
            }
            case SelfTestPhase::WaitReset:
                // 留出若干帧让外部定帧截图记录编辑后的网格，再验证 R 重置。
                if(frame_index < 35u)
                    return;
                SendSelfTestKey(io::KeyboardButton::R, io::KeyboardEventID::Pressed);
                self_test_phase = SelfTestPhase::ReleaseReset;
                return;
            case SelfTestPhase::ReleaseReset:
                SendSelfTestKey(io::KeyboardButton::R, io::KeyboardEventID::Released);
                self_test_phase = SelfTestPhase::VerifyReset;
                return;
            case SelfTestPhase::VerifyReset:
            {
                for(uint32_t i = 0u; i < kControlPointCount; ++i)
                {
                    if(glm::length(control_points[i] - kInitialControlPoints[i]) > 1e-4f)
                    {
                        FailSelfTest("reset did not restore an initial control point");
                        return;
                    }
                }
                SplineMeshRecordStats stats{};
                if(!GetRoadMeshStats(stats)
                   || !stats.drawable || stats.section_count != kCurveSections
                   || stats.published_revision <= self_test_revision || reset_count == 0u)
                {
                    FailSelfTest("reset did not republish a drawable spline mesh");
                    return;
                }
                ++self_test_checks;
                self_test_phase = SelfTestPhase::Complete;
                GLogInfo(u8"[SCE][TEST] PASS moves=%u reset=1 checks=%u published_revision=%llu",
                         kControlPointCount, self_test_checks,
                         static_cast<unsigned long long>(stats.published_revision));
                return;
            }
            default:
                return;
        }
    }

    CurveData BuildEditedCurve() const
    {
        const math::Vector3f endpoints[2] = { control_points[0], control_points[3] };
        CurveData curve = MakeBezierCurve(endpoints, 2u, false);
        curve.nodes[0].handle_out = control_points[1] - control_points[0];
        curve.nodes[1].handle_in = control_points[2] - control_points[3];
        return curve;
    }

    void RebuildCurveGuide(const CurveData &curve)
    {
        curve_guide_points.Clear();
        for(uint32_t i = 0u; i < kGuidePointCount; ++i)
        {
            CurveEvalResult eval{};
            const float t = static_cast<float>(i) / static_cast<float>(kGuidePointCount - 1u);
            if(EvaluateCurve(curve, t, eval) != CurveStatus::Ok)
            {
                curve_guide_points.Clear();
                return;
            }
            curve_guide_points.Add(eval.position);
        }
    }

    bool PublishEditedCurve()
    {
        if(!road_component)
            return false;

        const CurveData curve = BuildEditedCurve();
        bool ok = false;
        CurveStatus status = CurveStatus::InvalidParameter;
        CurvePath path;
        CurveBakeOptions bake{};
        bake.tolerance = 0.005f;
        status = BakeCurvePath(curve, bake, path);
        if(status == CurveStatus::Ok)
        {
            CurveArray<SplineMeshSection> sections;
            CurveFrameOptions frame_options{};
            // 道路通常躺在这个初始上方向决定的平面内；只有切线与其平行时才换参考轴。
            const math::Vector3f candidate_ups[3] = {
                math::Vector3f(0.0f, -1.0f, 0.0f),
                math::Vector3f(0.0f,  0.0f, 1.0f),
                math::Vector3f(1.0f,  0.0f, 0.0f),
            };
            for(uint32_t i = 0u; i < 3u; ++i)
            {
                frame_options.initial_up = candidate_ups[i];
                status = BuildSplineMeshSections(curve, path, kCurveSections, frame_options, sections);
                if(status == CurveStatus::Ok)
                {
                    road_component->curve = curve;
                    road_component->bake_mode = SplineBakeMode::Curve3D;
                    road_component->forward_axis = SplineForwardAxis::Y;
                    road_component->section_count = kCurveSections;
                    road_component->bake_options = bake;
                    road_component->frame_options = frame_options;
                    road_component->range_start = 0.0f;
                    road_component->range_end = 1.0f;
                    road_component->MarkDirty();
                    RebuildCurveGuide(curve);
                    curve_dirty = false;
                    ok = true;
                    break;
                }
            }
        }

        if(!ok)
        {
            if(!publish_failed)
                GLogWarning(u8"[SCE] 曲线暂时退化，保留最后一次有效 SplineMesh (status=%u)", static_cast<uint32_t>(status));
            publish_failed = true;
            return false;
        }
        if(publish_failed)
            GLogInfo(u8"[SCE] 曲线恢复有效，SplineMesh 已重新发布");
        publish_failed = false;
        return true;
    }

    void OnGizmoChanged(const GizmoTransformChange &change)
    {
        if(selected_point >= kControlPointCount)
            return;
        control_points[selected_point] = change.current_position;
        curve_dirty = true;
        ++gizmo_change_count;
    }

    bool SyncControlPointsFromTransforms()
    {
        if(!world)
            return false;
        bool changed = false;
        for(uint32_t i = 0u; i < kControlPointCount; ++i)
        {
            Entity *entity = control_point_entities[i];
            if(!entity)
                continue;
            const TransformAccessor transform =
                world->Spatial().GetTransformByEntity(entity->GetEntityID());
            if(!transform.IsValid())
                continue;
            const math::Vector3f current = transform.GetLocalPosition();
            if(glm::length(current - control_points[i]) > 1e-5f)
            {
                control_points[i] = current;
                changed = true;
            }
        }
        if(changed)
            curve_dirty = true;
        return changed;
    }

    void SelectControlPoint(const uint32_t index)
    {
        if(index >= kControlPointCount)
            return;
        selected_point = index;
        if(gizmo_system && control_point_entities[selected_point])
        {
            if(!gizmo_system->SetTargetEntity(control_point_entities[selected_point]))
                GLogError(u8"[SCE] Gizmo 绑定控制点 P%u 失败", index);
        }
        GLogInfo(u8"[SCE] 选择控制点 P%u (%s)", index, ControlPointName(index));
    }

    void ResetControlPoints()
    {
        if(!world)
            return;
        for(uint32_t i = 0u; i < kControlPointCount; ++i)
        {
            Entity *entity = control_point_entities[i];
            if(!entity)
                continue;
            const TransformAccessor transform =
                world->Spatial().GetTransformByEntity(entity->GetEntityID());
            if(transform.IsValid())
                transform.SetLocalPosition(kInitialControlPoints[i]);
            control_points[i] = kInitialControlPoints[i];
        }
        if(gizmo_system && control_point_entities[selected_point])
            gizmo_system->SetTargetEntity(control_point_entities[selected_point]);
        curve_dirty = true;
        ++reset_count;
        GLogInfo(u8"[SCE] 控制点已重置为初始 S 曲线");
    }

    bool EnsureInputSystem()
    {
        if(!world)
            return false;
        if(!world->GetSystem<InputSystem>())
            world->RegisterSystem<InputSystem>();
        return world->GetSystem<InputSystem>() != nullptr;
    }

    bool CreateRoadSource()
    {
        GraphicsContext *graphics = world ? world->Environment().GetGraphicsContext() : nullptr;
        GeometryManager *geometry_manager = graphics ? graphics->GetGeometryManager() : nullptr;
        GeometryAssetRegistry *geometry_registry = graphics ? graphics->GetGeometryAssetRegistry() : nullptr;
        ::hgl::mtl::MaterialDataBlockRegistry *material_blocks =
            graphics ? graphics->GetMaterialDataBlockRegistry() : nullptr;
        GlobalSSBOBufferRegistry *global_ssbo =
            graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        if(!geometry_manager || !geometry_registry || !material_blocks || !global_ssbo)
            return false;

        const GeometryVertexFormat road_format{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2F},
            {VertexSemantic::Normal,   VF_V3F},
        };
        GeometryBufferPool *source_pool =
            geometry_manager->CreateGeometryBufferPool(road_format);
        if(!source_pool || !source_pool->Init(HGL_SIZE_1MB, HGL_SIZE_1MB, IndexType::U32))
            return false;

        GlobalSSBOBinding material_binding;
        const ::hgl::mtl::MaterialRecipe *loaded_recipe =
            graphics->FindOrLoadMaterialRecipe(kRoadRecipe);
        if(!loaded_recipe
        || !material_blocks->GetRowBinding(global_ssbo, ToOSString(kRoadMaterialData), 0u, material_binding))
            return false;

        GeometryCreater creater(source_pool);
        SharedCreaterScope scope(geometry_registry, &creater);
        Geometry *raw_geometry = CreateRoadGeometry(creater, kRoadLongitudinalSegments);
        Geometry *geometry = raw_geometry
            ? geometry_registry->AdoptRuntimeGeometry(raw_geometry,
                                                      U8String(u8"runtime:SplineCurveEditor.Road"),
                                                      "[SplineCurveEditor]")
            : nullptr;
        road_source.entity = world->CreateEntity<Entity>("EditedSplineRoad");
        if(!road_source.entity || !geometry
        || !geometry->EnsureMeshDrawParams(global_ssbo, graphics->GetDevice()))
            return false;

        road_source.geometry = geometry;
        road_source.recipe = *loaded_recipe;
        road_source.primitive = PrimitiveAsset(geometry, &road_source.recipe, PrimitiveType::Triangles);
        if(!road_source.primitive.IsValid())
            return false;

        PrimitiveAssetRegistry *primitive_registry = graphics->GetPrimitiveAssetRegistry();
        if(!primitive_registry)
            return false;
        const PrimitiveHandle road_handle = primitive_registry->RegisterRuntimeAsset(
            road_source.primitive, U8String(u8"runtime:SplineCurveEditor.RoadPrimitive"));
        if(!road_handle.IsValid())
            return false;

        auto *material_data = world->RenderData().GetOrCreateMaterialData(road_source.entity->GetEntityID());
        if(!material_data)
            return false;
        material_data->SetDataResource(material_binding);

        road_component = road_source.entity->AddComponent<SplineMeshComponent>();
        if(!road_component)
            return false;
        road_component->primitive_handle = road_handle;
        road_component->bake_mode = SplineBakeMode::Curve3D;
        road_component->forward_axis = SplineForwardAxis::Y;
        road_component->section_count = kCurveSections;
        road_component->bake_options.tolerance = 0.005f;
        road_component->range_start = 0.0f;
        road_component->range_end = 1.0f;
        road_component->MarkDirty();

        if(!spline_pipeline)
            return false;

        overlay_mesh_id = dynamic_pipeline ? dynamic_pipeline->CreateMesh("SplineControlOverlay") : 0u;
        return overlay_mesh_id != 0u;
    }

    bool CreateControlPoints()
    {
        for(uint32_t i = 0u; i < kControlPointCount; ++i)
        {
            Entity *entity = world->CreateEntity<Entity>("SplineControlPoint");
            if(!entity)
                return false;
            const EntityID id = entity->GetEntityID();
            world->Spatial().CreateTransform(id, Mobility::Movable);
            const TransformAccessor transform = world->Spatial().GetTransformByEntity(id);
            if(!transform.IsValid())
                return false;
            transform.SetLocalPosition(kInitialControlPoints[i]);
            control_points[i] = kInitialControlPoints[i];
            control_point_entities[i] = entity;
        }
        return true;
    }

    bool CreateGizmo()
    {
        gizmo_system = world->GetSystem<TransformGizmoSystem>().get();
        if(!gizmo_system)
            gizmo_system = world->RegisterSystem<TransformGizmoSystem>().get();
        if(!gizmo_system)
            return false;

        gizmo_system->SetDefaultMode(GizmoMode::MoveWorld);
        gizmo_system->SetModeSwitchEnabled(false);
        gizmo_system->SetFixedPixelDiameter(250.0f);
        gizmo_system->SetChangedCallback([this](const GizmoTransformChange &change)
        {
            OnGizmoChanged(change);
        });
        return gizmo_system->SetTargetEntity(control_point_entities[selected_point]);
    }

    bool CreateCamera()
    {
        if(!world || !world->EnsureCameraSystem())
            return false;
        Entity *camera_entity = world->CreateEntity<Entity>("SplineCurveEditorCamera");
        camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        if(!camera)
            return false;

        camera->control_mode = CameraControlMode::ViewModel;
        camera->custom_matrices = false;
        camera->target = math::Vector3f(0.0f, 0.0f, 0.3f);
        camera->yaw = 68.0f;
        camera->pitch = -23.0f;
        camera->distance = 15.8f;
        camera->fov = 50.0f;
        camera->near_plane = 0.1f;
        camera->far_plane = 120.0f;
        const float yaw = glm::radians(camera->yaw);
        const float pitch = glm::radians(camera->pitch);
        camera->forward = math::Vector3f(std::cos(pitch) * std::cos(yaw),
                                         std::cos(pitch) * std::sin(yaw),
                                         std::sin(pitch));
        camera->position = camera->target - camera->forward * camera->distance;
        camera->right = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->is_main_camera = true;
        camera->viewport_info = GetViewportInfo();
        camera->matrix_dirty = true;
        return true;
    }

    void HandleInput()
    {
        auto input_holder = world ? world->GetSystem<InputSystem>() : decltype(world->GetSystem<InputSystem>())();
        InputSystem *input = input_holder.get();
        if(!input)
            return;

        const bool key_1 = input->IsKeyDown(io::KeyboardButton::_1);
        const bool key_2 = input->IsKeyDown(io::KeyboardButton::_2);
        const bool key_3 = input->IsKeyDown(io::KeyboardButton::_3);
        const bool key_4 = input->IsKeyDown(io::KeyboardButton::_4);
        const bool tab = input->IsKeyDown(io::KeyboardButton::Tab);
        const bool reset = input->IsKeyDown(io::KeyboardButton::R);

        // 拖动 Gizmo 期间不改绑目标，避免鼠标捕获中的箭头突然换到另一个控制点。
        if(!input->IsMouseCaptured())
        {
            if(KeyPressed(key_1, prev_1)) SelectControlPoint(0u);
            if(KeyPressed(key_2, prev_2)) SelectControlPoint(1u);
            if(KeyPressed(key_3, prev_3)) SelectControlPoint(2u);
            if(KeyPressed(key_4, prev_4)) SelectControlPoint(3u);
            if(KeyPressed(tab, prev_tab)) SelectControlPoint((selected_point + 1u) % kControlPointCount);
            if(KeyPressed(reset, prev_r)) ResetControlPoints();
        }
        else
        {
            prev_1 = key_1;
            prev_2 = key_2;
            prev_3 = key_3;
            prev_4 = key_4;
            prev_tab = tab;
            prev_r = reset;
        }
    }

    void PublishOverlay()
    {
        if(!dynamic_pipeline || overlay_mesh_id == 0u || !camera)
            return;

        const math::Vector3f camera_pos = camera->position;
        ValueArray<DynamicMeshVertex> vertices;
        ValueArray<uint32_t> indices;
        vertices.Reserve(640);
        indices.Reserve(900);

        // 橙色控制多边形：显示四个控制点如何构成一条三次 Bezier。
        for(uint32_t i = 0u; i + 1u < kControlPointCount; ++i)
            AppendGuideSegment(vertices, indices, control_points[i], control_points[i + 1u],
                               camera_pos, 0.027f, 1.0f, 0.62f, 0.18f);

        // 青色中心线略微朝相机偏移，紧贴道路表面显示实际求值出的曲线。
        for(int i = 0; i + 1 < curve_guide_points.GetCount(); ++i)
        {
            math::Vector3f a = curve_guide_points[i];
            math::Vector3f b = curve_guide_points[i + 1];
            const math::Vector3f mid = (a + b) * 0.5f;
            const math::Vector3f to_camera = camera_pos - mid;
            const float len = glm::length(to_camera);
            if(len > 1e-4f)
            {
                const math::Vector3f lift = to_camera * (0.055f / len);
                a += lift;
                b += lift;
            }
            AppendGuideSegment(vertices, indices, a, b, camera_pos, 0.026f, 0.16f, 0.91f, 1.0f);
        }

        for(uint32_t i = 0u; i < kControlPointCount; ++i)
        {
            const bool selected = (i == selected_point);
            const float radius = selected ? 0.32f : 0.225f;
            if(selected)
                AppendDiamond(vertices, indices, control_points[i], radius, 1.0f, 0.94f, 0.30f);
            else if(i == 0u || i == 3u)
                AppendDiamond(vertices, indices, control_points[i], radius, 0.22f, 0.72f, 1.0f);
            else
                AppendDiamond(vertices, indices, control_points[i], radius, 1.0f, 0.54f, 0.18f);
        }

        DynamicMeshData data;
        const DynamicMeshStatus status = data.Set(vertices.GetData(),
                                                  static_cast<uint32_t>(vertices.GetCount()),
                                                  indices.GetData(),
                                                  static_cast<uint32_t>(indices.GetCount()));
        if(status != DynamicMeshStatus::Ok || !dynamic_pipeline->Publish(overlay_mesh_id, data))
            GLogError(u8"[SCE] 控制点/引导线发布失败 status=%s", GetDynamicMeshStatusName(status));
    }

public:
    SplineCurveEditorApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "SCE";
        cfg.selfcheck_frame = 20u;
        cfg.dump_frame = 20u;
        SetupExampleConfig(cfg);
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.025f, 0.035f, 0.065f, 1.0f));
        world = GetECSContext();
        if(!world || !EnsureInputSystem() || !world->EnsureCameraSystem())
        {
            GLogError(u8"[SCE] ECS 世界、输入或相机系统不可用");
            return false;
        }

        world->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);
        // SplineMesh 提交自己的绘制、不消费 HZB；关闭它的历史占用可避免无意义 HZB 压力。
        if(auto cull_system = world->GetSystem<GPUCullSystem>())
            cull_system->SetHZBCullingEnabled(false);

        auto light_system = world->GetSystem<LightSystem>();
        if(!light_system)
            light_system = world->RegisterSystem<LightSystem>();
        if(!light_system)
            return false;
        light_system->SetMainLightDirection(math::Vector3f(0.35f, -0.75f, 0.55f));
        light_system->SetMainLightColor(Color4f(1.0f, 0.94f, 0.86f, 1.0f));
        light_system->SetMainLightIntensity(3.0f);

        if(!EnsureSystemGroupSystems(world, SystemGroupID::SplineMesh, GetActiveRenderTarget()))
        {
            GLogError(u8"[SCE] SplineMesh 系统组安装失败");
            return false;
        }

        spline_pipeline = dynamic_cast<SplineMeshRenderPipeline *>(
            world->PipelineRegistry().Get(SplineMeshRenderPipeline::kName));
        dynamic_pipeline = dynamic_cast<DynamicMeshRenderPipeline *>(
            world->PipelineRegistry().Get(DynamicMeshRenderPipeline::kName));
        if(!spline_pipeline || !dynamic_pipeline)
        {
            GLogError(u8"[SCE] SplineMesh/DynamicMesh 管线未注册");
            return false;
        }

        if(!CreateRoadSource() || !CreateControlPoints() || !CreateGizmo() || !CreateCamera())
        {
            GLogError(u8"[SCE] 场景初始化失败");
            return false;
        }

        self_test_enabled = ulre_example::ExampleEnvFlagIsOn("SCE_SELF_TEST");
        curve_dirty = true;
        if(!PublishEditedCurve())
            GLogWarning(u8"[SCE] 初始曲线发布失败，等待有效控制点");
        GLogInfo(u8"[SCE] 操作：[1-4/Tab] 选控制点  [左拖 Gizmo 箭头] 移动  [R] 重置  "
                 u8"[左拖空白] 旋转相机  [右拖] 平移  [滚轮] 缩放");
        return true;
    }

    void OnPreTick(double /*delta_time*/) override
    {
        UpdateSelfTest();
        HandleInput();
        SyncControlPointsFromTransforms();
        if(curve_dirty && !PublishEditedCurve())
            curve_dirty = true;
    }

    void OnTick(double /*delta_time*/) override
    {
        PublishOverlay();
        ++frame_index;
        if(frame_index == 1u || (frame_index % 60u) == 0u || self_test_enabled)
        {
            SplineMeshRecordStats stats{};
            const bool have_mesh = GetRoadMeshStats(stats);
            GLogInfo(u8"[SCE] frame=%llu selected=P%u edits=%u reset=%u drawable=%u revision=%llu sections=%u",
                     static_cast<unsigned long long>(frame_index), selected_point,
                     gizmo_change_count, reset_count, have_mesh && stats.drawable,
                     have_mesh ? static_cast<unsigned long long>(stats.published_revision) : 0ull,
                     have_mesh ? stats.section_count : 0u);
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<SplineCurveEditorApp>(
        OS_TEXT("SplineCurveEditor"), argc, argv, 1600, 900);
}

// DynamicMeshShowcase —— DynamicMeshRenderPipeline 不可变 GPU 快照与版本退休演示。
//
// 覆盖点：
//   1) 每帧发布完整 CPU 快照：波形丝带顶点/颜色/索引整体换新，旧版本在用途证据收敛后退休；
//   2) 自动/手动调整列数：顶点与索引容量增长、缩小均产生独立 GPU 版本；
//   3) R 键移除并重建旋转探针网格：RemoveMesh 后旧版本延迟退休、参数行复用；
//   4) HUD 显示 revision / live_versions / pending_retirement / owned_rows 等生命周期指标。
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/TextComponent.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include<hgl/scene/render/DynamicMesh.h>
#include<hgl/scene/font/FontSource.h>
#include<hgl/scene/font/TextCharSSBO.h>
#include<hgl/color/Color4ub.h>
#include<hgl/math/Vector.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/app/WorkManager.h>
#include "../Shared/ExampleAppBase.h"
#include<cmath>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::mtl;
using namespace hgl::ecs;
using namespace hgl::scene;

namespace
{
    uint32_t PackColor(const uint8_t r, const uint8_t g, const uint8_t b, const uint8_t a = 255u)
    {
        return Color4ub(r, g, b, a).packUnorm4x8();
    }

    bool KeyPressed(const bool down, bool &previous)
    {
        const bool pressed = down && !previous;
        previous = down;
        return pressed;
    }

    DynamicMeshVertex MakeVertex(const float x, const float y, const float z,
                                 const float r, const float g, const float b)
    {
        DynamicMeshVertex v{};
        v.position[0] = x;
        v.position[1] = y;
        v.position[2] = z;
        v.color[0] = r;
        v.color[1] = g;
        v.color[2] = b;
        v.color[3] = 1.0f;
        return v;
    }
}

class DynamicMeshShowcaseApp final : public ulre_example::ExampleAppBase
{
    ECSContext *world = nullptr;
    DynamicMeshRenderPipeline *pipeline = nullptr;
    FontSourceLease hud_font;
    TextComponent *hud = nullptr;

    uint32_t wave_id = 0u;
    uint32_t probe_id = 0u;
    uint32_t wave_cols = 48u;
    uint32_t probe_serial = 1u;

    double elapsed = 0.0;
    double resize_timer = 0.0;
    uint64_t frame_index = 0u;

    bool paused = false;
    bool auto_resize = true;
    bool geometry_dirty = true;

    bool prev_space = false;
    bool prev_a = false;
    bool prev_left = false;
    bool prev_right = false;
    bool prev_r = false;

    U16String last_hud;

    static DynamicMeshStatus BuildWave(const float phase,
                                       const uint32_t cols,
                                       DynamicMeshData &out)
    {
        ValueArray<DynamicMeshVertex> vertices;
        ValueArray<uint32_t> indices;

        const uint32_t column_count = cols + 1u;
        for (uint32_t c = 0u; c < column_count; ++c)
        {
            const float t = static_cast<float>(c) / static_cast<float>(cols);
            const float x = -5.2f + 10.4f * t;

            const float bottom_z = -1.15f + 0.18f * std::sin(phase * 0.7f + t * 8.0f);
            const float top_z = 2.15f
                              + 1.15f * std::sin(phase + t * 7.5f)
                              + 0.35f * std::sin(phase * 2.3f - t * 11.0f);

            const float glow = 0.5f + 0.5f * std::sin(phase * 1.4f + t * 5.0f);
            const float bottom_r = 0.05f + 0.10f * t;
            const float bottom_g = 0.22f + 0.18f * glow;
            const float bottom_b = 0.58f + 0.20f * glow;

            const float top_r = 0.35f + 0.55f * glow;
            const float top_g = 0.25f + 0.55f * (1.0f - t);
            const float top_b = 0.55f + 0.40f * t;

            vertices.Add(MakeVertex(x, 0.0f, bottom_z, bottom_r, bottom_g, bottom_b));
            vertices.Add(MakeVertex(x, 0.0f, top_z, top_r, top_g, top_b));
        }

        for (uint32_t c = 0u; c < cols; ++c)
        {
            const uint32_t base = c * 2u;
            indices.Add(base);
            indices.Add(base + 2u);
            indices.Add(base + 1u);
            indices.Add(base + 1u);
            indices.Add(base + 2u);
            indices.Add(base + 3u);
        }

        return out.Set(vertices.GetData(), static_cast<uint32_t>(vertices.GetCount()),
                       indices.GetData(), static_cast<uint32_t>(indices.GetCount()));
    }

    static DynamicMeshStatus BuildProbe(const float phase, DynamicMeshData &out)
    {
        ValueArray<DynamicMeshVertex> vertices;
        ValueArray<uint32_t> indices;

        const float center_x = -3.65f + 0.45f * std::cos(phase * 1.1f);
        const float center_z = 2.45f + 0.35f * std::sin(phase * 1.1f);

        const float colors[3][3] = {
            { 1.00f, 0.25f, 0.22f },
            { 0.25f, 1.00f, 0.35f },
            { 0.30f, 0.45f, 1.00f }
        };

        for (uint32_t i = 0u; i < 3u; ++i)
        {
            const float orbit = phase * 1.6f + static_cast<float>(i) * 2.0943951f;
            const float cx = center_x + 0.62f * std::cos(orbit);
            const float cz = center_z + 0.50f * std::sin(orbit);
            const float size = 0.32f + 0.06f * std::sin(phase * 2.5f + static_cast<float>(i));
            const uint32_t base = static_cast<uint32_t>(vertices.GetCount());

            for (uint32_t j = 0u; j < 3u; ++j)
            {
                const float angle = phase * 2.2f + static_cast<float>(j) * 2.0943951f;
                vertices.Add(MakeVertex(cx + std::cos(angle) * size,
                                        -0.10f,
                                        cz + std::sin(angle) * size,
                                        colors[i][0], colors[i][1], colors[i][2]));
            }

            indices.Add(base);
            indices.Add(base + 1u);
            indices.Add(base + 2u);
        }

        return out.Set(vertices.GetData(), static_cast<uint32_t>(vertices.GetCount()),
                       indices.GetData(), static_cast<uint32_t>(indices.GetCount()));
    }

    void PublishWave()
    {
        if (!pipeline || wave_id == 0u)
            return;

        DynamicMeshData data;
        const DynamicMeshStatus status = BuildWave(static_cast<float>(elapsed), wave_cols, data);
        if (status != DynamicMeshStatus::Ok || !pipeline->Publish(wave_id, data))
        {
            GLogError(u8"[DMS] 波形发布失败 status=%s",
                      GetDynamicMeshStatusName(status));
            return;
        }
    }

    void PublishProbe()
    {
        if (!pipeline || probe_id == 0u)
            return;

        DynamicMeshData data;
        const DynamicMeshStatus status = BuildProbe(static_cast<float>(elapsed), data);
        if (status != DynamicMeshStatus::Ok || !pipeline->Publish(probe_id, data))
        {
            GLogError(u8"[DMS] 探针发布失败 status=%s",
                      GetDynamicMeshStatusName(status));
        }
    }

    void RecreateProbe()
    {
        if (!pipeline)
            return;

        if (probe_id != 0u && !pipeline->RemoveMesh(probe_id))
            GLogError(u8"[DMS] 移除探针失败 id=%u", probe_id);

        probe_id = pipeline->CreateMesh("OrbitProbe");
        if (probe_id == 0u)
        {
            GLogError(u8"[DMS] 重建探针失败");
            return;
        }

        ++probe_serial;
        geometry_dirty = true;
        GLogInfo(u8"[DMS] 探针移除并重建 serial=%u id=%u", probe_serial, probe_id);
    }

    void HandleInput()
    {
        auto input_holder = world ? world->GetSystem<InputSystem>() : decltype(world->GetSystem<InputSystem>())();
        InputSystem *input = input_holder.get();
        if (!input)
            return;

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::Space), prev_space))
        {
            paused = !paused;
            GLogInfo(u8"[DMS] paused=%d", paused ? 1 : 0);
        }

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::A), prev_a))
        {
            auto_resize = !auto_resize;
            GLogInfo(u8"[DMS] auto_resize=%d", auto_resize ? 1 : 0);
        }

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::LeftBracket), prev_left))
        {
            if (wave_cols > 12u)
                wave_cols -= 8u;
            if (wave_cols < 12u)
                wave_cols = 12u;
            geometry_dirty = true;
        }

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::RightBracket), prev_right))
        {
            wave_cols += 8u;
            if (wave_cols > 192u)
                wave_cols = 192u;
            geometry_dirty = true;
        }

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::R), prev_r))
            RecreateProbe();
    }

    void UpdateHud()
    {
        if (!hud || !pipeline)
            return;

        DynamicMeshStats wave_stats{};
        DynamicMeshStats probe_stats{};
        const bool have_wave = pipeline->GetStats(wave_id, wave_stats);
        const bool have_probe = pipeline->GetStats(probe_id, probe_stats);

        DynamicMeshPipelineStats pipe{};
        pipeline->GetPipelineStats(pipe);

        U16String text = U16_TEXT("== DynamicMeshShowcase ==\n");
        text += U16_TEXT("[Space] ");
        text += paused ? U16_TEXT("继续") : U16_TEXT("暂停");
        text += U16_TEXT("   [A] 自动伸缩: ");
        text += auto_resize ? U16_TEXT("ON") : U16_TEXT("OFF");
        text += U16_TEXT("   [[] / []] 段数: ");
        text += U16String::numberOf(wave_cols);
        text += U16_TEXT("   [R] 移除并重建探针\n");

        if (have_wave)
        {
            text += U16_TEXT("wave id=");
            text += U16String::numberOf(wave_id);
            text += U16_TEXT(" rev=");
            text += U16String::numberOf(static_cast<uint64>(wave_stats.revision));
            text += U16_TEXT("/");
            text += U16String::numberOf(static_cast<uint64>(wave_stats.published_revision));
            text += U16_TEXT(" verts=");
            text += U16String::numberOf(wave_stats.draw_vertex_count);
            text += U16_TEXT(" idx=");
            text += U16String::numberOf(wave_stats.draw_index_count);
            text += U16_TEXT(" cap=");
            text += U16String::numberOf(wave_stats.gpu_vertex_capacity);
            text += U16_TEXT("/");
            text += U16String::numberOf(wave_stats.gpu_index_capacity);
        }

        if (have_probe)
        {
            text += U16_TEXT("\nprobe serial=");
            text += U16String::numberOf(probe_serial);
            text += U16_TEXT(" id=");
            text += U16String::numberOf(probe_id);
            text += U16_TEXT(" rev=");
            text += U16String::numberOf(static_cast<uint64>(probe_stats.revision));
            text += U16_TEXT("/");
            text += U16String::numberOf(static_cast<uint64>(probe_stats.published_revision));
        }

        text += U16_TEXT("\nlive_versions=");
        text += U16String::numberOf(pipe.live_versions);
        text += U16_TEXT("   pending_retirement=");
        text += U16String::numberOf(pipe.pending_retirement);
        text += U16_TEXT("   owned_rows=");
        text += U16String::numberOf(pipe.owned_rows);
        text += U16_TEXT("   records=");
        text += U16String::numberOf(pipe.record_count);
        text += U16_TEXT("\nversion_buffer_creations=");
        text += U16String::numberOf(static_cast<uint64>(pipe.version_buffer_creations));

        if (text != last_hud)
        {
            last_hud = text;
            hud->SetText(text);
        }
    }

public:
    DynamicMeshShowcaseApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "DMS";
        cfg.selfcheck_frame = 20u;
        cfg.dump_frame = 20u;
        SetupExampleConfig(cfg);
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.025f, 0.035f, 0.065f, 1.0f));

        world = GetECSContext();
        if (!world || !world->EnsureCameraSystem())
        {
            GLogError(u8"[DMS] ECS 世界或相机系统不可用");
            return false;
        }

        pipeline = dynamic_cast<DynamicMeshRenderPipeline *>(
            world->PipelineRegistry().Get(DynamicMeshRenderPipeline::kName));
        if (!pipeline)
        {
            GLogError(u8"[DMS] DynamicMeshRenderPipeline 未注册");
            return false;
        }

        Entity *camera_entity = world->CreateEntity<Entity>("DynamicMeshCamera");
        CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        if (!camera)
        {
            GLogError(u8"[DMS] 相机创建失败");
            return false;
        }

        camera->control_mode = CameraControlMode::Free;
        camera->custom_matrices = true;
        camera->position = math::Vector3f(0.0f, -13.0f, 4.2f);
        camera->forward = math::Vector3f(0.0f, 0.95f, -0.25f);
        camera->right = math::Vector3f(1.0f, 0.0f, 0.0f);
        camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->custom_view = math::LookAtMatrix(camera->position,
                                                  math::Vector3f(0.0f, 0.0f, 0.8f),
                                                  camera->world_up);
        camera->custom_projection = math::PerspectiveMatrixReversedZ(55.0f,
                                                                      1600.0f / 900.0f,
                                                                      0.1f, 100.0f);
        camera->is_main_camera = true;
        camera->viewport_info = GetViewportInfo();
        camera->matrix_dirty = true;

        hud_font = CreateFontSource(OS_TEXT("微软雅黑"), 20);
        if (!hud_font)
        {
            GLogError(u8"[DMS] 测试字体「微软雅黑」不可用");
            return false;
        }

        Entity *hud_entity = world->CreateEntity();
        hud = hud_entity ? hud_entity->AddComponent<TextComponent>() : nullptr;
        if (!hud)
            return false;

        layout::CharStyle hud_style{};
        hud_style.text_color = PackColor(205, 225, 245);
        hud->SetFontSource(hud_font.Get());
        hud->SetStartPosition({ 40, 30 });
        hud->SetCharStyle(hud_style);
        hud->SetText(U16_TEXT("== DynamicMeshShowcase =="));

        wave_id = pipeline->CreateMesh("WaveRibbon");
        probe_id = pipeline->CreateMesh("OrbitProbe");
        if (wave_id == 0u || probe_id == 0u)
        {
            GLogError(u8"[DMS] 动态网格创建失败");
            return false;
        }

        UpdateHud();
        return true;
    }

    void OnPreTick(double delta_time) override
    {
        HandleInput();

        if (!paused)
        {
            elapsed += delta_time;
            ++frame_index;

            if (auto_resize)
            {
                resize_timer += delta_time;
                if (resize_timer >= 3.5)
                {
                    resize_timer = 0.0;
                    wave_cols = (wave_cols >= 96u) ? 44u : 128u;
                    geometry_dirty = true;
                }
            }

            PublishWave();
            PublishProbe();
            geometry_dirty = false;
        }
        else if (geometry_dirty)
        {
            PublishWave();
            PublishProbe();
            geometry_dirty = false;
        }

        UpdateHud();
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<DynamicMeshShowcaseApp>(
        OS_TEXT("DynamicMeshShowcase"), argc, argv, 1600, 900);
}

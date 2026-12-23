#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/ParticleEmitterComponent.h>
#include<hgl/ecs/render/SystemGroupPolicy.h>
#include<hgl/ecs/support/particle/ParticleRenderPipeline.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/particle/ParticleSimulation.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>
#include<glm/glm.hpp>
#include<cmath>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::render::vulkan;
using namespace hgl::world;
using namespace hgl::scene::particle;

namespace
{
    constexpr uint32_t kSize = 128u;
    constexpr uint32_t kCapacity = 2u;
    constexpr float kFixedSize = 24.0f;
    constexpr float kFixedAlpha = 0.5f;
    constexpr float kDt = 0.1f;

    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool value, const char *message)
    {
        ++g_checks;
        if(!value)
        {
            ++g_failed;
            GLogError(u8"[ParticleRenderGPU] %s", message);
        }
        return value;
    }

    struct PixelStats
    {
        uint32_t nonblack = 0u;
        uint32_t total = 0u;
        double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0, sum_a = 0.0;
        uint32_t min_x = UINT32_MAX, max_x = 0u, min_y = UINT32_MAX, max_y = 0u;
        bool any_alpha_low = false;
    };

    bool DecodeRgba(const TextureReadbackInfo &info, const uint8_t *p, uint8_t rgba[4])
    {
        if(info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            uint32_t v = 0u;
            std::memcpy(&v, p, sizeof(v));
            rgba[0] = static_cast<uint8_t>(((v & 1023u) * 255u) / 1023u);
            rgba[1] = static_cast<uint8_t>((((v >> 10u) & 1023u) * 255u) / 1023u);
            rgba[2] = static_cast<uint8_t>((((v >> 20u) & 1023u) * 255u) / 1023u);
            rgba[3] = static_cast<uint8_t>((((v >> 30u) & 3u) * 255u) / 3u);
            return true;
        }
        if(info.format == VK_FORMAT_R8G8B8A8_UNORM || info.format == VK_FORMAT_R8G8B8A8_SRGB)
        {
            rgba[0] = p[0]; rgba[1] = p[1]; rgba[2] = p[2]; rgba[3] = p[3];
            return true;
        }
        if(info.format == VK_FORMAT_B8G8R8A8_UNORM || info.format == VK_FORMAT_B8G8R8A8_SRGB)
        {
            rgba[0] = p[2]; rgba[1] = p[1]; rgba[2] = p[0]; rgba[3] = p[3];
            return true;
        }
        return false;
    }

    bool ScanPixels(IRenderTarget *target, PixelStats &out)
    {
        out = PixelStats{};
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if(!Check(ReadbackColorTarget(target, pixels, 0, &info), "颜色目标读回失败")
         || !Check(info.valid && info.width == kSize && info.height == kSize && info.pixel_size >= 4u
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "颜色目标读回尺寸/格式不合法"))
            return false;

        const uint8_t *data = pixels.GetData();
        for(uint32_t y = 0u; y < kSize; ++y)
        {
            const uint8_t *row = data + static_cast<size_t>(y) * info.row_pitch;
            for(uint32_t x = 0u; x < kSize; ++x)
            {
                uint8_t rgba[4]{};
                if(!DecodeRgba(info, row + static_cast<size_t>(x) * info.pixel_size, rgba))
                    return false;

                ++out.total;
                const int r = rgba[0], g = rgba[1], b = rgba[2];
                if(r <= 8 && g <= 8 && b <= 8)
                    continue;

                ++out.nonblack;
                out.sum_r += r;
                out.sum_g += g;
                out.sum_b += b;
                out.sum_a += rgba[3];
                if(rgba[3] + 8 < 128u)
                    out.any_alpha_low = true;
                if(x < out.min_x) out.min_x = x;
                if(x > out.max_x) out.max_x = x;
                if(y < out.min_y) out.min_y = y;
                if(y > out.max_y) out.max_y = y;
            }
        }
        return true;
    }

    ParticleModulePlan MakeFixedAppearancePlan()
    {
        ParticleModulePlan plan;
        ParticleModuleDesc curves = MakeParticleModuleDesc(ParticleModuleKind::AgeCurves);
        curves.params[0] = kFixedSize; curves.params[1] = kFixedSize;
        curves.params[2] = kFixedSize; curves.params[3] = kFixedSize;
        curves.params[4] = kFixedAlpha; curves.params[5] = kFixedAlpha;
        curves.params[6] = 0.0f; curves.params[7] = 4.0f;
        plan.Append(curves);
        return plan;
    }

    void SetCamera(CameraComponent *camera, const glm::vec3 &target, float distance)
    {
        const glm::vec3 up(0.0f, 0.0f, 1.0f);
        const glm::vec3 pos = target + glm::vec3(0.0f, -distance, 0.0f);
        camera->control_mode = CameraControlMode::Free;
        camera->custom_matrices = true;
        camera->position = math::Vector3f(pos.x, pos.y, pos.z);
        camera->forward = math::Vector3f(0.0f, 1.0f, 0.0f);
        camera->right = math::Vector3f(1.0f, 0.0f, 0.0f);
        camera->world_up = math::Vector3f(up.x, up.y, up.z);
        camera->yaw = 90.0f;
        camera->pitch = 0.0f;
        camera->is_main_camera = true;
        camera->custom_view = math::LookAtMatrix(camera->position,
                                                  math::Vector3f(target.x, target.y, target.z),
                                                  camera->world_up);
        camera->custom_projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 60.0f);
        camera->matrix_dirty = true;
    }

    double ExpectedProjectedArea(const ParticleState &s)
    {
        const double vx = s.velocity[0], vy = s.velocity[1], vz = s.velocity[2];
        const double len = std::sqrt(vx * vx + vy * vy + vz * vz);
        const double facing = len > 1e-6 ? std::fabs(vy) / len : 1.0;
        return static_cast<double>(s.pixel_size[0]) * static_cast<double>(s.pixel_size[1]) * facing;
    }

    bool StateNear(const ParticleState &a, const ParticleState &b)
    {
        for(int k = 0; k < 3; ++k)
            if(std::fabs(a.position[k] - b.position[k]) > 1e-4f) return false;
        for(int k = 0; k < 2; ++k)
            if(std::fabs(a.pixel_size[k] - b.pixel_size[k]) > 1e-4f) return false;
        for(int k = 0; k < 4; ++k)
            if(std::fabs(a.color[k] - b.color[k]) > 1e-4f) return false;
        return a.stable_id == b.stable_id && a.texture_layer == b.texture_layer
            && a.state_flags == b.state_flags;
    }

    ParticleEmitterComponent *AddEmitter(ECSContext *world, const char *name,
                                         const uint32_t capacity, const uint32_t seed,
                                         const uint32_t burst, const float rate,
                                         const float fixed_dt, const uint32_t max_substeps,
                                         const ParticleModulePlan &plan)
    {
        Entity *entity = world ? world->CreateEntity<Entity>(name) : nullptr;
        ParticleEmitterComponent *component = entity
            ? entity->AddComponent<ParticleEmitterComponent>() : nullptr;
        if(!component)
            return nullptr;
        component->SetCapacity(capacity);
        component->SetSeed(seed);
        component->SetBurst(burst);
        component->SetRate(rate);
        component->SetFixedDt(fixed_dt);
        component->SetMaxSubsteps(max_substeps);
        component->SetModulePlan(plan);
        return component;
    }

    ComponentRow::Identity EmitterIdentity(const ParticleEmitterComponent *component)
    {
        return component ? component->GetIdentity(ComponentType::ParticleEmitter)
                         : ComponentRow::Identity{};
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestParticleRenderGPU"));
    AppFramework app(OS_TEXT("TestParticleRenderGPU"));
    if(!app.Init(128, 128))
    {
        const bool unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning(u8"[ParticleRenderGPU] 无可用图形环境，跳过真机验收（unavailable=%d）", unavailable ? 1 : 0);
        (void)app.Close();
        return unavailable ? 77 : 1;
    }

    bool ok = true;
    GraphicsContext *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
    OffscreenWorldDesc desc;
    desc.width = kSize;
    desc.height = kSize;
    desc.name = "ParticleRenderProbe";
    desc.resource_prefix = "ParticleRenderProbe";
    desc.has_depth = true;
    desc.clear_color = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "离屏世界创建失败") && ok;

    ECSContext *world = host ? host->GetWorld() : nullptr;
    IRenderTarget *target = host ? host->GetRenderTarget() : nullptr;
    ParticleRenderPipeline *pipeline = nullptr;
    CameraComponent *camera = nullptr;
    ParticleEmitterComponent *emitter = nullptr;
    ParticleEmitterComponent *emitter2 = nullptr;
    Entity *emitter2_entity = nullptr;
    ComponentRow::Identity emitter_identity{};
    ComponentRow::Identity emitter2_identity{};
    TargetPassRequest req{};
    ParticleRenderStats stats{};
    PixelStats pixels{};

    if(ok)
    {
        EnsureCoreEcsSystems(world, target);
        ok = Check(!world->GetSystemRegistry().IsSystemGroupInstalled(
                       ToSystemGroupKey(SystemGroupID::Particle)),
                   "默认核心不得预装 Particle 系统组") && ok;

        Entity *camera_entity = world->CreateEntity<Entity>("ParticleCamera");
        camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        ok = Check(camera != nullptr, "相机创建失败") && ok;
        if(camera)
            camera->viewport_info = target->GetViewportInfo();
    }

    const ParticleModulePlan plan = MakeFixedAppearancePlan();
    if(ok)
    {
        Entity *emitter_entity = world->CreateEntity<Entity>("ParticleEmitter");
        emitter = emitter_entity ? emitter_entity->AddComponent<ParticleEmitterComponent>() : nullptr;
        ok = Check(emitter != nullptr, "正式渲染必须经 ParticleEmitterComponent 挂载") && ok;
        if(emitter)
        {
            emitter->SetCapacity(kCapacity);
            emitter->SetSeed(0u);
            emitter->SetBurst(0u);
            emitter->SetRate(10.0f);
            emitter->SetFixedDt(kDt);
            emitter->SetMaxSubsteps(1u);
            emitter->SetModulePlan(plan);
            emitter_identity = EmitterIdentity(emitter);
        }
        ok = Check(world->GetSystemRegistry().IsSystemGroupInstalled(
                       ToSystemGroupKey(SystemGroupID::Particle)),
                   "ParticleEmitter 挂载必须按需安装 Particle 系统组") && ok;
        ok = Check(!world->GetSystemRegistry().IsSystemGroupInstalled(
                       ToSystemGroupKey(SystemGroupID::Primitive)),
                   "Particle 安装器不得强开 Primitive 组") && ok;
        pipeline = dynamic_cast<ParticleRenderPipeline *>(
            world->PipelineRegistry().Get(ParticleRenderPipeline::kName));
        ok = Check(pipeline != nullptr, "Particle 管线必须随正式组件按需安装") && ok;
    }

    req.target = target;
    req.camera = camera;
    req.delta_time = kDt;
    req.use_target_clear = false;
    req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
    req.wait_for_fence = true;

    auto RenderFrame = [&]() -> bool
    {
        return Check(world->RenderTo(req), "RenderTo 失败");
    };

    if(ok && camera && pipeline)
    {
        // 首次 RenderBuild 同步组件：尚未 Tick，GPU 初始间接命令 alive=0，不得产生像素。
        ok = RenderFrame() && ok;
        if(ok)
            ok = Check(pipeline->GetStats(stats), "取得初始统计失败") && ok;
        ok = Check(stats.last_status == ParticleRenderStatus::Ok && stats.source_ready
                   && stats.draw_submitted == 1u && stats.capacity == kCapacity
                   && stats.groups_x == 1u && stats.published_emitters == 1u
                   && stats.drawn_emitters == 1u,
                   "正式组件同步后的首次空绘制必须提交命令") && ok;
        hgl::ecs::presentation::FamilyPresentationFacts particle_facts{};
        ok = Check(pipeline->GetPresentationFacts(particle_facts)
                   && particle_facts.family == hgl::ecs::presentation::PresentationFamily::ParticleGPU
                   && particle_facts.item_count == stats.capacity
                   && particle_facts.revision == stats.draw_submitted
                   && particle_facts.visible && particle_facts.drawable,
                   "GPU 粒子公共事实数量与提交状态一致") && ok;
        if(ok)
            ok = Check(ScanPixels(target, pixels), "空粒子读回失败") && ok;
        ok = Check(pixels.nonblack == 0u, "alive=0 时不得产生像素") && ok;

        // 第 0 步：世界 Tick 累积并调度 1 个出生；对比 CPU 参考并验证像素。
        ParticleSimulationCPU cpu;
        ok = Check(cpu.Initialize(kCapacity), "CPU 参考初始化失败") && ok;
        ok = Check(cpu.Step(kDt, 1u, 0u, plan), "CPU 参考 step0 失败") && ok;
        world->Tick(kDt);
        if(ok)
        {
            ValueArray<ParticleState> gpu_states;
            ParticleSimulationControl control{};
            uint32_t indirect[3] = {0u, 0u, 0u};
            ok = Check(pipeline->ReadbackEmitterForDiagnostics(emitter_identity,
                                                               gpu_states, control, indirect),
                       "GPU 状态诊断读回失败") && ok;
            ok = Check(control.active_count == 1u && gpu_states.GetCount() == 1
                       && indirect[0] == 1u && indirect[1] == 1u && indirect[2] == 1u,
                       "1 个存活粒子的 GPU 间接命令必须为 {1,1,1}") && ok;
            ok = Check(cpu.GetActiveCount() == 1u && StateNear(cpu.GetStates()[0], gpu_states[0]),
                       "GPU 粒子状态必须与 CPU 参考一致") && ok;
            const ParticleState s = gpu_states[0];
            const glm::vec3 center(s.position[0], s.position[1], s.position[2]);
            SetCamera(camera, center, 8.0f);
            const uint64_t before = stats.draw_submitted;
            ok = RenderFrame() && ok;
            ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::Ok
                       && stats.source_ready && stats.draw_submitted == before + 1u
                       && stats.drawn_emitters == 1u,
                       "组件发射器必须由 GPU 间接命令直接绘制") && ok;
            ok = Check(ScanPixels(target, pixels), "单粒子读回失败") && ok;
            const double expected_single_area = ExpectedProjectedArea(s);
            const double area_tolerance = 18.0 + expected_single_area * 0.12;
            ok = Check(std::fabs(static_cast<double>(pixels.nonblack) - expected_single_area) <= area_tolerance,
                       "单个 24x24 速度对齐粒子的投影覆盖面积必须匹配") && ok;
            const double px = pixels.nonblack ? pixels.sum_r / pixels.nonblack : 0.0;
            const double py = pixels.nonblack ? pixels.sum_g / pixels.nonblack : 0.0;
            const double pz = pixels.nonblack ? pixels.sum_b / pixels.nonblack : 0.0;
            const double pa = pixels.nonblack ? pixels.sum_a / pixels.nonblack : 0.0;
            const double tol = 8.0;
            ok = Check(std::fabs(px - s.color[0] * 255.0) <= tol
                       && std::fabs(py - s.color[1] * 255.0) <= tol
                       && std::fabs(pz - s.color[2] * 255.0) <= tol,
                       "粒子像素颜色必须来自 ParticleState.color") && ok;
            const double quantized_alpha = std::round(s.color[3] * 3.0) * 85.0;
            ok = Check(std::fabs(pa - quantized_alpha) <= 8.0 && !pixels.any_alpha_low,
                       "粒子像素 alpha 必须来自 ParticleState.color.a") && ok;
            ok = Check(pixels.nonblack > 0u
                       && std::fabs(0.5 * (pixels.min_x + pixels.max_x) - 63.5) <= 3.0
                       && std::fabs(0.5 * (pixels.min_y + pixels.max_y) - 63.5) <= 3.0,
                       "粒子必须居中在相机目标投影位置") && ok;
            GLogInfo(u8"[ParticleRenderGPU] single pixels=%u expected_area=%.1f avg=(%.1f,%.1f,%.1f,%.1f) size=(%.1f,%.1f)",
                     pixels.nonblack, expected_single_area, px, py, pz, pa,
                     s.pixel_size[0], s.pixel_size[1]);
        }

        // 第 1 步：再出生 1 个粒子；检查数量/连续更新/面积。
        if(ok)
        {
            ok = Check(cpu.Step(kDt, 1u, 1u, plan), "CPU 参考 step1 失败") && ok;
            world->Tick(kDt);
            ValueArray<ParticleState> gpu_states;
            ParticleSimulationControl control{};
            uint32_t indirect[3] = {0u, 0u, 0u};
            ok = Check(pipeline->ReadbackEmitterForDiagnostics(emitter_identity,
                                                               gpu_states, control, indirect),
                       "GPU 状态诊断读回失败(step1)") && ok;
            ok = Check(control.active_count == 2u && gpu_states.GetCount() == 2
                       && indirect[0] == 1u && indirect[1] == 2u && indirect[2] == 1u,
                       "2 个存活粒子的 GPU 间接命令必须为 {1,2,1}") && ok;
            ok = Check(cpu.GetActiveCount() == 2u
                       && StateNear(cpu.GetStates()[0], gpu_states[0])
                       && StateNear(cpu.GetStates()[1], gpu_states[1]),
                       "连续更新后的 GPU 粒子状态必须与 CPU 参考一致") && ok;
            if(ok)
            {
                const ParticleState &s0 = gpu_states[0];
                const ParticleState &s1 = gpu_states[1];
                SetCamera(camera, glm::vec3((s0.position[0] + s1.position[0]) * 0.5f,
                                            (s0.position[1] + s1.position[1]) * 0.5f,
                                            (s0.position[2] + s1.position[2]) * 0.5f), 8.0f);
                const uint64_t before = stats.draw_submitted;
                ok = RenderFrame() && ok;
                ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::Ok
                           && stats.source_ready && stats.draw_submitted == before + 1u,
                           "连续更新必须由 GPU 间接命令直接绘制且不依赖 CPU 行数") && ok;
                ok = Check(ScanPixels(target, pixels), "双粒子读回失败") && ok;
                const double expected_two_area = ExpectedProjectedArea(s0) + ExpectedProjectedArea(s1);
                ok = Check(std::fabs(static_cast<double>(pixels.nonblack) - expected_two_area)
                           <= 30.0 + expected_two_area * 0.35,
                           "两个固定像素粒子的总投影覆盖面积必须约等于各自投影面积之和") && ok;
                GLogInfo(u8"[ParticleRenderGPU] two pixels=%u expected_area=%.1f indirect={%u,%u,%u}",
                         pixels.nonblack, expected_two_area, indirect[0], indirect[1], indirect[2]);
            }
        }

        // 设备单次 mesh 派发上限：容量等于 Y/total 上限可通过；超限必须拒绝且不发绘制。
        if(ok)
        {
            uint64_t before = stats.draw_submitted;
            pipeline->SetMeshDispatchLimitsForTesting(1u, kCapacity, 1u, kCapacity);
            ok = RenderFrame() && ok;
            ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::Ok
                       && stats.source_ready && stats.draw_submitted == before + 1u,
                       "容量恰等于设备上限时必须允许绘制") && ok;

            before = stats.draw_submitted;
            pipeline->SetMeshDispatchLimitsForTesting(1u, kCapacity - 1u, 1u, UINT32_MAX);
            ok = RenderFrame() && ok;
            ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::UnsupportedDispatch
                       && !stats.source_ready && stats.draw_submitted == before,
                       "容量超过 Y 上限必须拒绝且不得提交命令") && ok;
            if(ok)
                ok = Check(ScanPixels(target, pixels), "超限拒绝后读回失败") && ok;
            ok = Check(pixels.nonblack == 0u, "超限拒绝不得产生粒子像素") && ok;

            before = stats.draw_submitted;
            pipeline->SetMeshDispatchLimitsForTesting(1u, UINT32_MAX, 1u, kCapacity - 1u);
            ok = RenderFrame() && ok;
            ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::UnsupportedDispatch
                       && !stats.source_ready && stats.draw_submitted == before,
                       "总工作组上限超限必须拒绝且不得提交命令") && ok;

            pipeline->ClearMeshDispatchLimitsForTesting();
            before = stats.draw_submitted;
            ok = RenderFrame() && ok;
            ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::Ok
                       && stats.source_ready && stats.draw_submitted == before + 1u,
                       "解除限制后必须恢复绘制") && ok;
        }

        // 不调用世界 Tick（含暂停）时仍绘制最后有效 GPU 状态，不读回也不清空。
        if(ok)
        {
            const uint64_t before = stats.draw_submitted;
            ok = RenderFrame() && ok;
            ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::Ok
                       && stats.draw_submitted == before + 1u,
                       "未推进世界 Tick 时仍应使用最后有效 GPU 状态继续绘制") && ok;
            ok = Check(ScanPixels(target, pixels), "停止后读回失败") && ok;
            ok = Check(pixels.nonblack > 30u, "停止后最后有效状态不得消失") && ok;

            emitter->SetPaused(true);
            ParticleEmitterRecordStats paused_before{};
            ok = Check(pipeline->GetEmitterStats(emitter_identity, paused_before)
                       && paused_before.next_step_id == 2u,
                       "暂停前调度步号应为 2") && ok;
            world->Tick(kDt);
            ParticleEmitterRecordStats paused_after{};
            ok = Check(pipeline->GetEmitterStats(emitter_identity, paused_after)
                       && paused_after.paused && paused_after.next_step_id == paused_before.next_step_id
                       && std::fabs(paused_after.accumulated_time - paused_before.accumulated_time) < 1e-9,
                       "暂停必须保留调度记录与累积时间且不推进") && ok;
            ok = Check(emitter->status == ParticleEmitterStatus::Paused,
                       "暂停状态必须回写组件") && ok;
            const uint64_t pause_ticks_before = stats.draw_submitted;
            ok = RenderFrame() && ok;
            ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::Ok
                       && stats.draw_submitted == pause_ticks_before + 1u,
                       "暂停期间仍绘制保留的 GPU 状态") && ok;
            emitter->SetPaused(false);
        }

        // 容量上限与溢出：继续出生 1 个，活跃数不得超容量，溢出与 CPU 参考一致。
        if(ok)
        {
            ok = Check(cpu.Step(kDt, 1u, 2u, plan), "CPU 容量满时出生步骤失败") && ok;
            world->Tick(kDt);
            if(ok)
            {
                ValueArray<ParticleState> gpu_states;
                ParticleSimulationControl control{};
                uint32_t indirect[3] = {0u, 0u, 0u};
                ok = Check(pipeline->ReadbackEmitterForDiagnostics(emitter_identity,
                                                                   gpu_states, control, indirect),
                           "溢出后状态读回失败") && ok;
                ok = Check(control.active_count == kCapacity && control.overflow_count > 0u
                           && control.overflow_count == cpu.GetControl().overflow_count
                           && indirect[0] == 1u && indirect[1] == kCapacity && indirect[2] == 1u,
                           "容量满后的溢出必须被统计且间接命令仍不超过容量") && ok;
                ok = RenderFrame() && ok;
                ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::Ok,
                           "溢出后渲染状态必须保持有效") && ok;
                if(ok)
                    ok = Check(ScanPixels(target, pixels), "溢出后读回失败") && ok;
                ok = Check(pixels.nonblack > 30u, "溢出后仍应绘制容量内的存活粒子") && ok;
            }
        }

        // 全部死亡：alive=0，间接命令 {1,0,1} 不产生像素。
        if(ok)
        {
            emitter->SetRate(0.0f);
            emitter->SetFixedDt(0.25f);
            emitter->SetMaxSubsteps(1u);
            uint32_t next_id = 3u;
            bool all_dead = false;
            for(uint32_t step = 3u; step < 40u; ++step)
            {
                ok = Check(cpu.Step(0.25f, 0u, step, plan), "CPU 推进死亡回收失败") && ok;
                if(!ok)
                    break;
                world->Tick(0.25f);
                ++next_id;
                ValueArray<ParticleState> gpu_states;
                ParticleSimulationControl control{};
                uint32_t indirect[3] = {0u, 0u, 0u};
                // 诊断读回等待本次提交完成，使下一个紧邻 Tick 的允许提交条件为真。
                ok = Check(pipeline->ReadbackEmitterForDiagnostics(emitter_identity,
                                                                   gpu_states, control, indirect),
                           "死亡推进诊断读回失败") && ok;
                if(!ok)
                    break;
                if(cpu.GetActiveCount() == 0u)
                {
                    ok = Check(control.active_count == 0u && indirect[1] == 0u && indirect[0] == 1u,
                               "全部死亡后间接命令 alive 必须归零") && ok;
                    all_dead = true;
                    break;
                }
            }
            ok = Check(all_dead, "粒子必须能在寿命结束后全部死亡") && ok;
            if(ok)
                ok = RenderFrame() && ok;
            if(ok)
                ok = Check(ScanPixels(target, pixels), "死亡后读回失败") && ok;
            ok = Check(pixels.nonblack == 0u, "alive=0 后不得保留幽灵粒子") && ok;

            while(ok && next_id < 44u)
            {
                ok = Check(cpu.Step(0.25f, 0u, next_id, plan), "CPU 对齐重生步号失败") && ok;
                if(!ok)
                    break;
                world->Tick(0.25f);
                ValueArray<ParticleState> align_states;
                ParticleSimulationControl align_control{};
                uint32_t align_indirect[3] = {0u, 0u, 0u};
                ok = Check(pipeline->ReadbackEmitterForDiagnostics(emitter_identity,
                                                                   align_states, align_control,
                                                                   align_indirect),
                           "对齐步号诊断读回失败") && ok;
                if(!ok)
                    break;
                ++next_id;
            }

            // 死后再次出生：新稳定 ID 的粒子重新可见。
            if(ok)
            {
                emitter->SetRate(10.0f);
                emitter->SetFixedDt(kDt);
                emitter->SetMaxSubsteps(1u);
                ok = Check(cpu.Step(kDt, 1u, 44u, plan), "CPU 死后重新出生失败") && ok;
                world->Tick(kDt);
                ValueArray<ParticleState> gpu_states;
                ParticleSimulationControl control{};
                uint32_t indirect[3] = {0u, 0u, 0u};
                ok = Check(pipeline->ReadbackEmitterForDiagnostics(emitter_identity,
                                                                   gpu_states, control, indirect),
                           "重生后读回失败") && ok;
                ok = Check(control.active_count == 1u && gpu_states.GetCount() == 1
                           && gpu_states[0].stable_id == 44u * kCapacity + 1u,
                           "重生粒子必须获得新的确定稳定 ID") && ok;
                if(ok)
                {
                    const ParticleState &s = gpu_states[0];
                    SetCamera(camera, glm::vec3(s.position[0], s.position[1], s.position[2]), 8.0f);
                    ok = RenderFrame() && ok;
                    ok = Check(ScanPixels(target, pixels), "重生后读回失败") && ok;
                    const double min_area = ExpectedProjectedArea(s) * 0.70;
                    ok = Check(pixels.nonblack >= static_cast<uint32_t>(min_area > 20.0 ? min_area : 20.0),
                               "死后重生粒子必须重新可见") && ok;
                }
            }
        }

        // 第二个发射器：独立容量/步号/出生位置/种子；验证多实体与独立记录。
        if(ok)
        {
            const ParticleModulePlan plan2 = plan;
            emitter2_entity = world->CreateEntity<Entity>("ParticleEmitter2");
            emitter2 = emitter2_entity
                ? emitter2_entity->AddComponent<ParticleEmitterComponent>() : nullptr;
            ok = Check(emitter2 != nullptr, "第二个发射器组件创建失败") && ok;
            if(emitter2)
            {
                emitter2->SetCapacity(3u);
                emitter2->SetSeed(7u);
                emitter2->SetBurst(1u);
                emitter2->SetRate(0.0f);
                emitter2->SetFixedDt(kDt);
                emitter2->SetMaxSubsteps(1u);
                emitter2->SetSpawnPosition(8.0f, 0.0f, 0.0f);
                emitter2->SetSpawnSpread(0.0f);
                emitter2->SetSpawnVelocity(0.0f, 0.0f, 0.0f);
                emitter2->SetSpawnVelocitySpread(0.0f);
                emitter2->SetModulePlan(plan2);
                emitter2_identity = EmitterIdentity(emitter2);
            }

            ParticleEmitterRecordStats first_before{};
            ok = Check(emitter2 && pipeline->GetEmitterStats(emitter_identity, first_before)
                       && first_before.next_step_id == 45u,
                       "第一发射器重生后步号应为 45") && ok;
            world->Tick(kDt);

            ParticleEmitterRecordStats first_after{};
            ParticleEmitterRecordStats second_after{};
            ok = Check(pipeline->GetEmitterStats(emitter_identity, first_after)
                       && first_after.next_step_id == first_before.next_step_id + 1u,
                       "第一发射器与第二发射器独立推进") && ok;
            ok = Check(pipeline->GetEmitterStats(emitter2_identity, second_after)
                       && second_after.next_step_id == 1u && second_after.ticks == 1u
                       && second_after.capacity == 3u,
                       "第二发射器必须拥有独立调度记录") && ok;

            ValueArray<ParticleState> second_states;
            ParticleSimulationControl second_control{};
            uint32_t second_indirect[3] = {0u, 0u, 0u};
            ok = Check(pipeline->ReadbackEmitterForDiagnostics(emitter2_identity,
                                                               second_states, second_control,
                                                               second_indirect),
                       "第二发射器诊断读回失败") && ok;
            ok = Check(second_control.active_count == 1u && second_states.GetCount() == 1
                       && second_indirect[1] == 1u,
                       "第二发射器必须独立出生 1 个粒子") && ok;
            if(ok)
            {
                const ParticleState &s2 = second_states[0];
                ok = Check(std::fabs(s2.position[0] - 8.0f) < 1e-4f
                           && std::fabs(s2.position[1]) < 1e-4f
                           && std::fabs(s2.position[2] - 1.0f) < 1e-4f
                           && s2.stable_id == 1u,
                           "出生位置/种子必须经 push 参数生效") && ok;
            }

            SetCamera(camera, glm::vec3(4.0f, 0.0f, 2.0f), 14.0f);
            ok = Check(pipeline->GetStats(stats), "双发射器前读取统计失败") && ok;
            const uint64_t draws_before = stats.draw_submitted;
            ok = RenderFrame() && ok;
            ok = Check(pipeline->GetStats(stats), "双发射器读取统计失败") && ok;
            GLogInfo(u8"[ParticleRenderGPU] two-emitter status=%s published=%u drawn=%u draw=%llu before=%llu",
                     GetParticleRenderStatusName(stats.last_status), stats.published_emitters,
                     stats.drawn_emitters, static_cast<unsigned long long>(stats.draw_submitted),
                     static_cast<unsigned long long>(draws_before));
            ok = Check(stats.last_status == ParticleRenderStatus::Ok
                       && stats.published_emitters == 2u && stats.drawn_emitters == 2u
                       && stats.draw_submitted == draws_before + 2u,
                       "两个正式发射器必须在同一帧各提交一次绘制") && ok;
            if(ok)
                ok = Check(ScanPixels(target, pixels), "双发射器读回失败") && ok;
            ok = Check(pixels.nonblack > 0u, "双发射器绘制必须可见") && ok;
        }

        // 多视图重复 RenderBuild/Render 不得重复模拟。
        if(ok)
        {
            ParticleEmitterRecordStats a{};
            ParticleEmitterRecordStats b{};
            ok = Check(pipeline->GetEmitterStats(emitter_identity, a)
                       && pipeline->GetEmitterStats(emitter2_identity, b),
                       "多视图前读取调度记录失败") && ok;
            const uint64_t steps_before = stats.steps_submitted;
            const uint64_t draws_before = stats.draw_submitted;
            ok = RenderFrame() && ok;
            ok = RenderFrame() && ok;
            ParticleEmitterRecordStats a2{};
            ParticleEmitterRecordStats b2{};
            ok = Check(pipeline->GetEmitterStats(emitter_identity, a2)
                       && pipeline->GetEmitterStats(emitter2_identity, b2)
                       && a2.next_step_id == a.next_step_id && b2.next_step_id == b.next_step_id,
                       "多视图 RenderBuild 不得推进发射器模拟") && ok;
            ok = Check(pipeline->GetStats(stats) && stats.steps_submitted == steps_before
                       && stats.draw_submitted == draws_before + 4u,
                       "多视图只重复绘制不重复模拟") && ok;
        }

        // 隐藏实体继续模拟。
        if(ok)
        {
            world->Spatial().SetEntityVisible(emitter2_entity->GetEntityID(), false);
            ParticleEmitterRecordStats before_hidden{};
            ok = Check(pipeline->GetEmitterStats(emitter2_identity, before_hidden),
                       "隐藏前读取第二发射器失败") && ok;
            world->Tick(kDt);
            ParticleEmitterRecordStats after_hidden{};
            ok = Check(pipeline->GetEmitterStats(emitter2_identity, after_hidden)
                       && after_hidden.next_step_id == before_hidden.next_step_id + 1u,
                       "隐藏实体上的发射器必须继续模拟") && ok;
            world->Spatial().SetEntityVisible(emitter2_entity->GetEntityID(), true);
        }

    }

    // 禁用释放：立即撤发布，并把 GPU 模拟器交给退休队列在完成证据后释放。
    if(ok && camera && pipeline && emitter && emitter2)
    {
        emitter2->SetEnabled(false);
        world->Tick(0.0f);
        ok = Check(pipeline->GetStats(stats) && stats.published_emitters == 1u,
                   "禁用发射器必须立即撤发布记录") && ok;
        ok = Check(emitter2->status == ParticleEmitterStatus::Disabled,
                   "禁用状态必须回写组件") && ok;

        ParticleEmitterRecordStats removed{};
        ok = Check(!pipeline->GetEmitterStats(emitter2_identity, removed) || removed.retired,
                   "禁用后旧发射器记录不得保持发布") && ok;
        bool retired_ok = false;
        for(int attempt = 0; attempt < 60; ++attempt)
        {
            if(!RenderFrame())
            {
                ok = false;
                break;
            }
            world->Tick(0.0f);
            ok = Check(pipeline->GetStats(stats), "读取退休统计失败") && ok;
            if(!ok)
                break;
            if(stats.retired_pending == 0u && stats.retired_completed > 0u)
            {
                retired_ok = true;
                GLogInfo(u8"[ParticleRenderGPU] emitter retire converged attempt=%d completed=%llu",
                         attempt, static_cast<unsigned long long>(stats.retired_completed));
                break;
            }
        }
        ok = Check(retired_ok, "禁用发射器必须在完成证据后退休释放") && ok;

        // 组件身份替换：旧记录撤发布并退休，新记录按新容量发布。
        const ComponentRow::Identity old_identity = emitter_identity;
        const uint64_t old_generation = emitter->mount_generation;
        Entity *owner = emitter->GetOwner();
        ParticleEmitterComponent *replacement = owner
            ? owner->AddComponent<ParticleEmitterComponent>() : nullptr;
        ok = Check(replacement != nullptr && replacement->mount_generation > old_generation,
                   "同实体替换组件必须产生新挂载代际") && ok;
        if(replacement)
        {
            const ParticleModulePlan plan2 = MakeFixedAppearancePlan();
            replacement->SetCapacity(4u);
            replacement->SetSeed(1u);
            replacement->SetBurst(1u);
            replacement->SetRate(0.0f);
            replacement->SetFixedDt(kDt);
            replacement->SetMaxSubsteps(1u);
            replacement->SetModulePlan(plan2);
            emitter = replacement;
            emitter_identity = EmitterIdentity(replacement);

            const uint64_t retired_before = stats.retired_completed;
            world->Tick(0.0f);
            ok = Check(pipeline->GetStats(stats) && stats.published_emitters == 1u,
                       "替换后只保留新发射器发布") && ok;
            ParticleEmitterRecordStats new_stats{};
            ok = Check(pipeline->GetEmitterStats(emitter_identity, new_stats)
                       && new_stats.exists && new_stats.published && new_stats.capacity == 4u,
                       "新身份必须发布新容量记录") && ok;
            ParticleEmitterRecordStats old_stats{};
            ok = Check(!pipeline->GetEmitterStats(old_identity, old_stats) || old_stats.retired,
                       "旧身份记录必须撤发布并退休") && ok;
            bool retired_replacement = false;
            for(int attempt = 0; attempt < 60; ++attempt)
            {
                if(!RenderFrame())
                {
                    ok = false;
                    break;
                }
                world->Tick(0.0f);
                ok = Check(pipeline->GetStats(stats), "读取替换退休统计失败") && ok;
                if(!ok)
                    break;
                if(stats.retired_pending == 0u && stats.retired_completed > retired_before)
                {
                    retired_replacement = true;
                    break;
                }
            }
            ok = Check(retired_replacement, "身份失效发射器必须退休释放") && ok;
        }

        // 最后禁用全部发射器：RenderBuild 撤发布，Render 报告 NoSource 且无像素。
        if(ok)
        {
            emitter->SetEnabled(false);
            ok = RenderFrame() && ok;
            ok = Check(pipeline->GetStats(stats)
                       && stats.last_status == ParticleRenderStatus::NoSource
                       && !stats.source_ready && stats.draw_submitted > 0u
                       && stats.published_emitters == 0u,
                       "禁用全部发射器后必须停止提交并报告 NoSource") && ok;
            if(ok)
                ok = Check(ScanPixels(target, pixels), "全部禁用后读回失败") && ok;
            ok = Check(pixels.nonblack == 0u, "全部禁用后不得残留粒子") && ok;
        }
    }

    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "PrepareClose 未通过") && ok;
    if(host)
    {
        AnsiString reason;
        if(!host->DestroyDependents(reason))
        {
            GLogError(u8"[ParticleRenderGPU] DestroyDependents 失败：%s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    ok = Check(app.Close().IsTerminalSuccess(), "应用关闭未达终态") && ok;

    if(ok && g_failed == 0)
    {
        GLogInfo(u8"=== TestParticleRenderGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestParticleRenderGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}

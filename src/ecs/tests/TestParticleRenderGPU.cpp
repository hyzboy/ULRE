#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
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
    GPUParticleSimulation simulation;
    GPUParticleSimulation bad_simulation;
    TargetPassRequest req{};

    if(ok)
    {
        EnsureCoreEcsSystems(world, target);
        Entity *camera_entity = world->CreateEntity<Entity>("ParticleCamera");
        camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        ok = Check(camera != nullptr, "相机创建失败") && ok;
        if(camera)
            camera->viewport_info = target->GetViewportInfo();
        pipeline = dynamic_cast<ParticleRenderPipeline *>(
            world->PipelineRegistry().Get(ParticleRenderPipeline::kName));
        ok = Check(pipeline != nullptr, "默认核心系统必须注册 Particle 管线") && ok;
    }

    if(ok && camera && pipeline)
    {
        req.target = target;
        req.camera = camera;
        req.delta_time = kDt;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);

        auto RenderFrame = [&]() -> bool
        {
            return Check(world->RenderTo(req), "RenderTo 失败");
        };

        // 先验证不支持组合被显式拒绝且不绘制。
        ok = Check(bad_simulation.Initialize(graphics, 2u, 2u), "初始化 groups_x=2 模拟失败") && ok;
        if(ok)
            ok = Check(pipeline->BindSimulation(&bad_simulation), "绑定不支持组合失败") && ok;
        if(ok)
            ok = RenderFrame() && ok;
        ParticleRenderStats stats{};
        PixelStats pixels{};
        if(ok)
            ok = Check(pipeline->GetStats(stats), "取得拒绝统计失败") && ok;
        ok = Check(stats.last_status == ParticleRenderStatus::UnsupportedDispatch
                   && !stats.source_ready && stats.draw_submitted == 0u,
                   "groups_x!=1 必须显式拒绝且不提交绘制") && ok;
        if(ok)
            ok = Check(ScanPixels(target, pixels), "拒绝后读回失败") && ok;
        ok = Check(pixels.nonblack == 0u, "拒绝组合不得产生像素") && ok;
        pipeline->UnbindSimulation();
        bad_simulation.Shutdown();

        // 首版正式配置：capacity=2、groups_x=1，间接命令由 Compute Compact 产出。
        ok = Check(simulation.Initialize(graphics, kCapacity, 1u), "初始化 GPU 粒子模拟失败") && ok;
        if(ok)
            ok = Check(pipeline->BindSimulation(&simulation), "绑定 GPU 粒子模拟失败") && ok;

        // 尚未 Step：GPU 初始间接命令 alive=0，不得绘制任何粒子。
        if(ok)
            ok = RenderFrame() && ok;
        if(ok)
            ok = Check(pipeline->GetStats(stats), "取得初始统计失败") && ok;
        ok = Check(stats.last_status == ParticleRenderStatus::Ok && stats.source_ready
                   && stats.draw_submitted == 1u && stats.capacity == kCapacity && stats.groups_x == 1u,
                   "已绑定且源就绪的首次空绘制必须提交命令") && ok;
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

        // 第 0 步：出生 1 个粒子；对比 CPU 参考并验证颜色/alpha/尺寸/位置。
        const ParticleModulePlan plan = MakeFixedAppearancePlan();
        ParticleSimulationCPU cpu;
        ok = Check(cpu.Initialize(kCapacity) && cpu.Step(kDt, 1u, 0u, plan), "CPU 参考模拟失败") && ok;
        if(ok)
            ok = Check(simulation.Step(kDt, 1u, 0u, plan), "GPU 模拟 step0 失败") && ok;

        if(ok)
        {
            ValueArray<ParticleState> gpu_states;
            ParticleSimulationControl control{};
            uint32_t indirect[3] = {0u, 0u, 0u};
            ok = Check(simulation.Readback(gpu_states, control), "GPU 状态读回失败") && ok;
            ok = Check(simulation.ReadbackIndirect(indirect), "GPU 间接参数读回失败") && ok;
            ok = Check(control.active_count == 1u && gpu_states.GetCount() == 1
                       && indirect[0] == 1u && indirect[1] == 1u && indirect[2] == 1u,
                       "1 个存活粒子的 GPU 间接命令必须为 {1,1,1}") && ok;
            ok = Check(cpu.GetActiveCount() == 1u && StateNear(cpu.GetStates()[0], gpu_states[0]),
                       "GPU 粒子状态必须与 CPU 参考一致") && ok;
            const ParticleState s = gpu_states[0];
            const glm::vec3 center(s.position[0], s.position[1], s.position[2]);
            SetCamera(camera, center, 8.0f);
            if(ok)
                ok = RenderFrame() && ok;
            if(ok)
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
            // 目标使用 A2B10G10R10，2-bit alpha 量化到 {0,85,170,255}。
            const double quantized_alpha = std::round(s.color[3] * 3.0) * 85.0;
            ok = Check(std::fabs(pa - quantized_alpha) <= 8.0 && !pixels.any_alpha_low,
                       "粒子像素 alpha 必须来自 ParticleState.color.a") && ok;
            ok = Check(pixels.nonblack > 0u
                       && std::fabs(0.5 * (pixels.min_x + pixels.max_x) - 63.5) <= 3.0
                       && std::fabs(0.5 * (pixels.min_y + pixels.max_y) - 63.5) <= 3.0,
                       "粒子必须居中在相机目标投影位置") && ok;
            const ViewportInfo *vpi = target->GetViewportInfo();
            GLogInfo(u8"[ParticleRenderGPU] single pixels=%u expected_area=%.1f avg=(%.1f,%.1f,%.1f,%.1f) size=(%.1f,%.1f) vp=(%u,%u)",
                     pixels.nonblack, expected_single_area, px, py, pz, pa,
                     s.pixel_size[0], s.pixel_size[1],
                     vpi ? vpi->viewport_resolution.x : 0u, vpi ? vpi->viewport_resolution.y : 0u);
        }

        // 第 1 步：再出生 1 个粒子；仍不读回驱动正式绘制，检查数量与连续更新。
        if(ok)
            ok = Check(cpu.Step(kDt, 1u, 1u, plan) && simulation.Step(kDt, 1u, 1u, plan),
                       "GPU 模拟 step1 失败") && ok;
        if(ok)
        {
            ValueArray<ParticleState> gpu_states;
            ParticleSimulationControl control{};
            uint32_t indirect[3] = {0u, 0u, 0u};
            ok = Check(simulation.Readback(gpu_states, control), "GPU 状态读回失败(step1)") && ok;
            ok = Check(simulation.ReadbackIndirect(indirect), "GPU 间接参数读回失败(step1)") && ok;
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
                ok = RenderFrame() && ok;
                ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::Ok
                           && stats.draw_submitted == 3u,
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

        // 设备单次 mesh 派发上限：容量等于 Y/total 上限可通过；容量超限必须拒绝且不发绘制。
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

        // 生产者停止更新：仍绘制最后有效状态，不读回也不清空。
        if(ok)
        {
            const uint64_t before = stats.draw_submitted;
            ok = RenderFrame() && ok;
            ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::Ok
                       && stats.draw_submitted == before + 1u,
                       "停止 Step 后仍应使用最后有效 GPU 状态继续绘制") && ok;
            ok = Check(ScanPixels(target, pixels), "停止后读回失败") && ok;
            ok = Check(pixels.nonblack > 30u, "停止后最后有效状态不得消失") && ok;
        }

        // 容量上限与溢出：已满时继续出生 1 个，活跃数不得超容量，溢出计数与 CPU 参考一致。
        if(ok)
        {
            ok = Check(cpu.Step(kDt, 1u, 2u, plan) && simulation.Step(kDt, 1u, 2u, plan),
                       "容量满时出生步骤失败") && ok;
            if(ok)
            {
                ValueArray<ParticleState> gpu_states;
                ParticleSimulationControl control{};
                uint32_t indirect[3] = {0u, 0u, 0u};
                ok = Check(simulation.Readback(gpu_states, control), "溢出后状态读回失败") && ok;
                ok = Check(simulation.ReadbackIndirect(indirect), "溢出后间接参数读回失败") && ok;
                ok = Check(control.active_count == kCapacity && control.overflow_count > 0u
                           && control.overflow_count == cpu.GetControl().overflow_count
                           && indirect[0] == 1u && indirect[1] == kCapacity && indirect[2] == 1u,
                           "容量满后的溢出必须被统计且间接命令仍不超过容量") && ok;
                ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::Ok,
                           "溢出后渲染状态必须保持有效") && ok;
                if(ok)
                    ok = RenderFrame() && ok;
                if(ok)
                    ok = Check(ScanPixels(target, pixels), "溢出后读回失败") && ok;
                ok = Check(pixels.nonblack > 30u, "溢出后仍应绘制容量内的存活粒子") && ok;
            }
        }

        // 全部死亡：alive=0，间接命令 {1,0,1} 不产生像素。
        if(ok)
        {
            bool all_dead = false;
            for(uint32_t step = 3u; step < 40u; ++step)
            {
                ok = Check(cpu.Step(0.25f, 0u, step, plan)
                           && simulation.Step(0.25f, 0u, step, plan),
                           "推进死亡回收失败") && ok;
                if(!ok) break;
                if(cpu.GetActiveCount() == 0u && simulation.GetRenderCapacity() == kCapacity)
                {
                    ParticleSimulationControl control{};
                    ValueArray<ParticleState> gpu_states;
                    ok = Check(simulation.Readback(gpu_states, control), "死亡后读回失败") && ok;
                    uint32_t indirect[3] = {0u, 0u, 0u};
                    ok = Check(simulation.ReadbackIndirect(indirect), "死亡后间接读回失败") && ok;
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
        }

        // 死后再次出生：新稳定 ID 的粒子重新可见。
        if(ok)
        {
            ok = Check(cpu.Step(kDt, 1u, 44u, plan) && simulation.Step(kDt, 1u, 44u, plan),
                       "死后重新出生失败") && ok;
            if(ok)
            {
                ValueArray<ParticleState> gpu_states;
                ParticleSimulationControl control{};
                ok = Check(simulation.Readback(gpu_states, control), "重生后读回失败") && ok;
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

        // 解绑后停止提交；必须先解绑再销毁生产者。
        pipeline->UnbindSimulation();
        if(ok)
            ok = RenderFrame() && ok;
        if(ok)
            ok = Check(pipeline->GetStats(stats) && stats.last_status == ParticleRenderStatus::NoSource
                       && !stats.source_ready, "Unbind 后必须停止绘制并报告 NoSource") && ok;
        if(ok)
            ok = Check(ScanPixels(target, pixels), "解绑后读回失败") && ok;
        ok = Check(pixels.nonblack == 0u, "解绑后不得残留粒子") && ok;
        simulation.Shutdown();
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

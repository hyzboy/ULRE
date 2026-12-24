// GPUInstanceStaticParticles —— 批量粒子渲染基建展示（静态实例，无模拟）。
//
// 本示例通过正式 InstanceBatchComponent 描述静态实例行，由世界实例同步系统发布批次：
//   · 64 个实例由固定 seed 一次性生成随机位置/尺寸/纹理图层；
//   · 纹理数组走既有 texarray:pack 规约与 TextureStreamingSystem，不在示例手工拼装/上传；
//   · GSP_TEXTURE=0 时不读列表、不建数组、不排队；
//   · 保留朝向、固定像素、正交、图元与缺层失败观测（GSP_TEXARRAY_URI 可指向缺层测试规约）。
//
//   GSP_FACING=1        仅启用 FaceCameraLocalY + World（默认 1）
//   GSP_FIXED_PIXEL=1   仅启用 World + FixedPixelSize（默认 0）
//   GSP_TEXTURE=0       不使用纹理数组（纯白图元，默认 1）
//   GSP_TEXARRAY_URI    覆盖默认 texarray:pack(res):id:... 规约（用于缺层测试资源）
//   GSP_SKIP_LAYER=K    标记缺层测试层号（需配合 GSP_TEXARRAY_URI 指向缺层规约）
//   GSP_ORTHO=0         透视相机；默认正交相机(1600x800, 20x10 世界单位)
//   GSP_SEED=N          随机种子（默认 20261216）
//   GSP_PRIMITIVE=1/2   1=圆形，2=立方体(3D 验证)；默认方形
//   GSP_FRAMES=N        有界运行帧数（未设置时默认 60 帧自动退出）
//   GSP_DUMP=tag        导出指定帧原始图像（默认导出帧 40）

#include<hgl/app/WorkManager.h>
#include<hgl/log/Log.h>
#include<hgl/math/Random.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/InstanceBatchComponent.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include "../Shared/ExampleAppBase.h"

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cstdlib>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::mtl;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    constexpr uint32_t kParticleCount = 64u;
    constexpr uint32_t kTextureLayerCount = 50u;
    constexpr uint64_t kDefaultSeed = 20261216ull;
    constexpr const char *kDefaultTexArrayURI = "texarray:pack(res):id:01a28a3c5817730193e43da378dd6a91";
}

class GPUInstanceStaticParticlesApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_context = nullptr;
    Entity *batch_entity = nullptr;
    InstanceBatchComponent *batch_component = nullptr;
    uint64_t seed = kDefaultSeed;
    bool use_texture = true;
    bool facing = true;
    bool fixed_pixel = false;
    uint32_t skip_layer = UINT32_MAX;
    bool reported = false;
    bool rows_built = false;
    uint32_t monitor_frames = 0u;

    bool EnvFlag(const char *name, bool fallback) const
    {
        const char *v = getenv(name);
        if (!v || !v[0])
            return fallback;
        return strcmp(v, "0") != 0;
    }

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        Entity *camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);
        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance = 12.0f;
        camera->yaw = 25.0f;
        camera->pitch = -20.0f;
        camera->is_main_camera = true;

        const bool use_ortho = EnvFlag("GSP_ORTHO", true);
        if (use_ortho)
        {
            camera->control_mode = CameraControlMode::Free;
            camera->custom_matrices = true;
            camera->yaw = 90.0f;
            camera->pitch = 0.0f;
            camera->position = math::Vector3f(0.0f, -12.0f, 0.0f);
            camera->forward = math::Vector3f(0.0f, 1.0f, 0.0f);
            camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
            camera->custom_view = math::LookAtMatrix(camera->position,
                                                      math::Vector3f(0.0f, 0.0f, 0.0f),
                                                      camera->world_up);
            camera->custom_projection = math::OrthoMatrix(-10.0f, 10.0f, -5.0f, 5.0f, 0.1f, 100.0f);
        }

        camera->viewport_info = GetViewportInfo();
        camera->matrix_dirty = true;
        return true;
    }

    bool BuildRows()
    {
        if (!batch_component)
            return false;

        math::RandomGenerator rng(seed);
        ValueArray<scene::ssbo::InstanceTransformRow> rows;
        rows.Reserve(static_cast<int>(kParticleCount));
        for (uint32_t i = 0u; i < kParticleCount; ++i)
        {
            scene::ssbo::InstanceTransformRow instance{};

            instance.position[0] = rng.NextFloat(-7.0f, 7.0f);
            instance.position[1] = 0.0f;
            instance.position[2] = rng.NextFloat(-2.7f, 2.7f);

            const float world_scale = rng.NextFloat(0.24f, 0.56f);
            instance.scale[0] = world_scale;
            instance.scale[1] = world_scale;
            instance.scale[2] = world_scale;
            instance.rotation[3] = 1.0f;

            const float pixel_size = rng.NextFloat(48.0f, 116.0f);
            instance.pixel_size[0] = pixel_size;
            instance.pixel_size[1] = pixel_size;
            instance.texture_layer = use_texture ? (i % kTextureLayerCount) : 0u;

            rows.Add(instance);
        }

        batch_component->SetRows(rows.GetData(), static_cast<uint32_t>(rows.GetCount()));
        batch_component->capacity = kParticleCount;
        rows_built = true;
        GLogInfo(u8"[GSP] 已写入 %u 个静态实例（无逐帧更新/无模拟）component_rows=%d component_capacity=%u texture=%d layers=%s",
                 kParticleCount, batch_component->rows.GetCount(), batch_component->capacity,
                 use_texture ? 1 : 0, use_texture ? kDefaultTexArrayURI : "none");
        return true;
    }

    bool InitBatch()
    {
        ecs_context = GetECSContext();
        if (!ecs_context || !InitCamera())
            return false;

        const DomainCapabilities caps =
            ecs_context->QueryDomainCapabilities(ComponentType::InstanceBatch);
        if (caps.assembly != DomainAssemblyState::Assembled)
        {
            GLogError(u8"[GSP] 实例域未装配完成：assembly=%u group=%d pipeline=%d systems=%u/%u",
                      static_cast<uint32_t>(caps.assembly), caps.group_installed ? 1 : 0,
                      caps.pipeline_registered ? 1 : 0, caps.enabled_required_system_count,
                      caps.required_system_count);
            return false;
        }

        if (facing && fixed_pixel)
        {
            GLogError(u8"[GSP] GSP_FACING 与 GSP_FIXED_PIXEL 是两个独立策略，本阶段不支持同时启用");
            return false;
        }

        batch_entity = ecs_context->CreateEntity<Entity>("GPUInstanceStaticParticles");
        if (!batch_entity)
            return false;
        const TransformAccessor transform = ecs_context->Spatial().GetTransform(
            ecs_context->Spatial().CreateTransform(batch_entity->GetEntityID(), Mobility::Static));
        if (transform.IsValid())
            transform.SetLocalTRS(glm::vec3(0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));

        batch_component = batch_entity->AddComponent<InstanceBatchComponent>();
        if (!batch_component)
        {
            GLogError(u8"[GSP] 无法挂载 InstanceBatchComponent");
            return false;
        }

        scene::ssbo::InstanceTransformBatchConfig config{};
        if (facing)
            config.orientation = scene::ssbo::InstanceOrientationMode::FaceCameraLocalY;
        if (fixed_pixel)
            config.size = scene::ssbo::InstanceSizeMode::FixedPixelSize;

        uint32_t primitive_env = 0u;
        if (const char *primitive = getenv("GSP_PRIMITIVE"))
            primitive_env = static_cast<uint32_t>(atoi(primitive));
        batch_component->primitive = primitive_env == 1u
            ? InstanceBatchPrimitive::Circle
            : (primitive_env == 2u ? InstanceBatchPrimitive::Cube : InstanceBatchPrimitive::Square);
        batch_component->coverage = InstanceBatchCoverage::Opaque;
        batch_component->config = config;
        batch_component->capacity = kParticleCount;
        batch_component->cast_shadow = false;
        batch_component->receive_shadow = false;
        batch_component->enabled = true;

        if (use_texture)
        {
            const char *uri_override = getenv("GSP_TEXARRAY_URI");
            batch_component->texture_asset_uri = (uri_override && uri_override[0])
                ? uri_override : kDefaultTexArrayURI;
            if (skip_layer != UINT32_MAX && (!uri_override || !uri_override[0]))
            {
                GLogWarning(u8"[GSP] GSP_SKIP_LAYER=%u 需要 GSP_TEXARRAY_URI 指向缺层测试规约；当前使用完整 50 层规约",
                            skip_layer);
            }
        }
        batch_component->MarkDirty();

        GLogInfo(u8"[GSP] component config facing=%d fixed_pixel=%d texture=%d seed=%llu",
                 facing ? 1 : 0, fixed_pixel ? 1 : 0, use_texture ? 1 : 0,
                 static_cast<unsigned long long>(seed));
        return BuildRows();
    }

public:
    GPUInstanceStaticParticlesApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "GSP";
        cfg.selfcheck_frame = 40u;
        cfg.dump_frame = 40u;
        cfg.expected_digest = {1600, 800, 0, 50, 0x765F9A1624C04555ull};
        SetupExampleConfig(cfg);
        if (example_perf_frames == 0u)
            example_perf_frames = 60u;
    }

    bool OnInit() override
    {
        if (const char *skip_env = getenv("GSP_SKIP_LAYER"))
        {
            const int v = atoi(skip_env);
            if (v >= 0 && v < int(kTextureLayerCount))
                skip_layer = static_cast<uint32_t>(v);
        }

        if (const char *seed_env = getenv("GSP_SEED"))
            seed = strtoull(seed_env, nullptr, 10);
        facing = EnvFlag("GSP_FACING", true);
        fixed_pixel = EnvFlag("GSP_FIXED_PIXEL", false);
        use_texture = EnvFlag("GSP_TEXTURE", true);

        return InitBatch();
    }

    void OnTick(double /*delta_time*/) override
    {
        if (!batch_component || !rows_built)
            return;

        ++monitor_frames;
        if (!batch_component->ready)
        {
            const char *status_text = batch_component->status_reason.c_str();
            if (monitor_frames >= 8u && status_text
             && (strstr(status_text, "failed") != nullptr
              || strstr(status_text, "invalid") != nullptr
              || strstr(status_text, "rejected") != nullptr))
            {
                if (!reported)
                {
                    reported = true;
                    GLogError(u8"[GSP] 实例组件发布失败：%s（rows=%d capacity=%u）",
                              batch_component->status_reason.c_str(),
                              batch_component->rows.GetCount(), batch_component->capacity);
                    RequestExit(1);
                }
            }
            return;
        }

        if (!reported)
        {
            reported = true;
            GLogInfo(u8"[GSP] 组件批次已发布：instances=%u capacity=%u status=%s",
                     batch_component->published_count, batch_component->published_capacity,
                     batch_component->status_reason.c_str());
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<GPUInstanceStaticParticlesApp>(
        OS_TEXT("GPU Instance Static Particles (64 deterministic static instances)"),
        argc, argv, 1600, 800);
}

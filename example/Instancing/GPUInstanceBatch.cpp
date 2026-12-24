// GPUInstanceBatch —— 通用 GPU 批量实例变换演示（共享单位四边形）。
//
// 朝向与尺寸正交，GIB_MODE = orientation_index*2 + (FixedPixelSize?1:0)：
//   0 World+World, 1 World+Fixed, 2 FaceCamera+World, 3 FaceCamera+Fixed,
//   4 ScreenParallel+World, 5 ScreenParallel+Fixed,
//   6 AxisLocked+World, 7 AxisLocked+Fixed,
//   8 VelocityAligned+World, 9 VelocityAligned+Fixed。
//
// 不创建逐实例 ECS Entity/TransformAccessor；CPU 只上传紧凑 InstanceTransformRow。
// 使用 GIB_FRAMES=N 做有界运行。

#include<hgl/app/WorkManager.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/InstanceBatchComponent.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/color/Color.h>
#include<hgl/log/Log.h>
#include "../Shared/ExampleAppBase.h"
#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cstdlib>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    constexpr uint32_t kInstanceCount = 24u;
}

class GPUInstanceBatchApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_context = nullptr;
    Entity *batch_entity = nullptr;
    InstanceBatchComponent *batch_component = nullptr;
    uint32_t mode = 0u;
    uint32_t primitive_env = 0u;

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        Entity *camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);
        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance = 8.0f;
        camera->yaw = 25.0f;
        camera->pitch = -20.0f;
        camera->is_main_camera = true;
        camera->viewport_info = GetViewportInfo();

        if (getenv("GIB_ORTHO") && atoi(getenv("GIB_ORTHO")) != 0)
        {
            // 2D-style orthographic camera looking along +Y with world +Z as screen up.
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
            camera->custom_projection = math::OrthoMatrix(-10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 100.0f);
        }

        camera->matrix_dirty = true;
        return true;
    }

public:
    GPUInstanceBatchApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "GIB";
        cfg.selfcheck_frame = 3;
        cfg.dump_frame = 3;
        SetupExampleConfig(cfg);
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.08f, 0.10f, 0.14f, 1.0f));

        ecs_context = GetECSContext();
        if (!ecs_context || !InitCamera())
            return false;

        const DomainCapabilities caps =
            ecs_context->QueryDomainCapabilities(ComponentType::InstanceBatch);
        if (caps.assembly != DomainAssemblyState::Assembled)
        {
            GLogError(u8"[GPUInstanceBatch] 实例域未装配完成：assembly=%u group=%d pipeline=%d systems=%u/%u",
                      static_cast<uint32_t>(caps.assembly), caps.group_installed ? 1 : 0,
                      caps.pipeline_registered ? 1 : 0, caps.enabled_required_system_count,
                      caps.required_system_count);
            return false;
        }

        if (const char *mode_env = getenv("GIB_MODE"))
            mode = static_cast<uint32_t>(atoi(mode_env));
        if (mode > 9u)
            mode = 0u;

        ssbo::InstanceTransformBatchConfig config{};
        switch (mode / 2u)
        {
        case 1u: config.orientation = ssbo::InstanceOrientationMode::FaceCameraLocalY; break;
        case 2u: config.orientation = ssbo::InstanceOrientationMode::ScreenParallel; break;
        case 3u: config.orientation = ssbo::InstanceOrientationMode::AxisLocked; break;
        case 4u: config.orientation = ssbo::InstanceOrientationMode::VelocityAligned; break;
        default: config.orientation = ssbo::InstanceOrientationMode::World; break;
        }
        if ((mode & 1u) != 0u)
            config.size = ssbo::InstanceSizeMode::FixedPixelSize;

        if (const char *primitive = getenv("GIB_PRIMITIVE"))
            primitive_env = static_cast<uint32_t>(atoi(primitive));
        if (primitive_env >= static_cast<uint32_t>(InstancePrimitiveType::Count))
            primitive_env = 0u;
        const InstancePrimitiveType primitive = primitive_env == 1u
            ? InstancePrimitiveType::Circle
            : (primitive_env == 2u ? InstancePrimitiveType::Cube : InstancePrimitiveType::Square);

        batch_entity = ecs_context->CreateEntity<Entity>("GPUInstanceBatch.Demo");
        if (!batch_entity)
            return false;
        const TransformAccessor transform = ecs_context->Spatial().GetTransform(
            ecs_context->Spatial().CreateTransform(batch_entity->GetEntityID(), Mobility::Static));
        if (transform.IsValid())
            transform.SetLocalTRS(glm::vec3(0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));

        batch_component = batch_entity->AddComponent<InstanceBatchComponent>();
        if (!batch_component)
            return false;
        batch_component->primitive = primitive == InstancePrimitiveType::Circle
            ? InstanceBatchPrimitive::Circle
            : (primitive == InstancePrimitiveType::Cube ? InstanceBatchPrimitive::Cube : InstanceBatchPrimitive::Square);
        batch_component->coverage = InstanceBatchCoverage::Opaque;
        batch_component->config = config;
        batch_component->capacity = kInstanceCount;
        batch_component->cast_shadow = false;
        batch_component->receive_shadow = false;
        batch_component->enabled = true;

        ValueArray<ssbo::InstanceTransformRow> rows;
        rows.Reserve(static_cast<int>(kInstanceCount));
        for (uint32_t i = 0u; i < kInstanceCount; ++i)
        {
            const uint32_t col = i % 6u;
            const uint32_t row = i / 6u;

            ssbo::InstanceTransformRow instance{};
            instance.position[0] = (static_cast<float>(col) - 2.5f) * 1.8f;
            instance.position[1] = 0.0f;
            instance.position[2] = (1.5f - static_cast<float>(row)) * 1.8f;
            instance.scale[0] = 0.45f;
            instance.scale[1] = 0.45f;
            instance.scale[2] = 0.45f;
            instance.pixel_size[0] = 34.0f + static_cast<float>((col * 7u + row * 5u) % 5u) * 14.0f;
            instance.pixel_size[1] = 24.0f + static_cast<float>((col * 3u + row * 9u) % 4u) * 12.0f;
            instance.texture_layer = i;

            if (config.orientation == ssbo::InstanceOrientationMode::VelocityAligned)
            {
                if (i % 5u != 4u)
                {
                    const float angle = static_cast<float>(i) * 0.37f;
                    instance.rotation[0] = std::cos(angle);
                    instance.rotation[1] = 0.35f;
                    instance.rotation[2] = std::sin(angle);
                }
                instance.rotation[3] = 0.0f;
                instance.scale[0] = 0.5f;
                instance.scale[1] = 0.5f;
                instance.scale[2] = 0.5f;
            }
            else if (config.size == ssbo::InstanceSizeMode::World)
            {
                instance.rotation[0] = 0.0f;
                instance.rotation[1] = 0.0f;
                instance.rotation[2] = 0.0f;
                instance.rotation[3] = 1.0f;
                instance.scale[0] = 0.45f;
                instance.scale[1] = 0.45f;
                instance.scale[2] = 0.45f;
            }
            rows.Add(instance);
        }
        batch_component->SetRows(rows.GetData(), static_cast<uint32_t>(rows.GetCount()));

        const char *primitive_name = primitive_env == 1u ? "circle"
                                   : (primitive_env == 2u ? "cube" : "square");
        GLogInfo(u8"[GPUInstanceBatch] mode=%u primitive=%s batches=1 instances=%u",
                 mode, primitive_name, kInstanceCount);
        return true;
    }

};

int os_main(int argc, os_char **argv)
{
    return RunFramework<GPUInstanceBatchApp>(
        OS_TEXT("GPU Instance Batch (World / CameraFacing / FixedPixel)"),
        argc, argv, 1280, 720);
}

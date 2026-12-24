// GPUInstanceTextureArray —— 批量实例 + Texture2DArray 逐实例图层演示。
//
// 50 个图标共用一张 512x512x50 Texture2DArray（共享资产由 TextureStreamingSystem
// 自动异步装配）；每实例的 InstanceTransformRow.texture_layer 选择数组层号。
// 全部图标共用一个批次、一个 program、一个网格和一个数组纹理句柄，
// 图层不是每实例 recipe/pipeline key。
//
// 环境变量：
//   GITA_MODE=0/1/2  0=World+World, 1=FaceCamera+World, 2=World+FixedPixel(默认)
//   GITA_ORTHO=0     使用透视相机；默认正交相机(1600x800, 20x10 世界单位)
//   GITA_FRAMES=N    有界运行帧数（未设置时交互运行）
//   GITA_DUMP=tag    导出指定帧原始图像（配合 GITA_DUMP_FRAME）

#include<hgl/app/WorkManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/vulkan/assets/TextureAsset.h>
#include<hgl/scene/assets/TextureURI.h>
#include<hgl/log/Log.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/InstanceBatchComponent.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/scene/render/InstanceBatch.h>
#include "../Shared/ExampleAppBase.h"

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cstdlib>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    constexpr uint32_t kGridCols = 10u;
    constexpr uint32_t kGridRows = 5u;
    constexpr uint32_t kIconCount = kGridCols * kGridRows;
}

class GPUInstanceTextureArrayApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_context = nullptr;
    Entity *batch_entity = nullptr;
    InstanceBatchComponent *batch_component = nullptr;
    uint32_t mode = 2u;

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

        const bool use_ortho = !getenv("GITA_ORTHO") || atoi(getenv("GITA_ORTHO")) != 0;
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
            // 1600x800 aspect=2: 20 x 10 world units => 80 px/unit both axes.
            camera->custom_projection = math::OrthoMatrix(-10.0f, 10.0f, -5.0f, 5.0f, 0.1f, 100.0f);
        }

        camera->viewport_info = GetViewportInfo();
        camera->matrix_dirty = true;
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
            GLogError(u8"[GITA] 实例域未装配完成：assembly=%u group=%d pipeline=%d systems=%u/%u",
                      static_cast<uint32_t>(caps.assembly), caps.group_installed ? 1 : 0,
                      caps.pipeline_registered ? 1 : 0, caps.enabled_required_system_count,
                      caps.required_system_count);
            return false;
        }

        if (const char *mode_env = getenv("GITA_MODE"))
            mode = static_cast<uint32_t>(atoi(mode_env));
        if (mode > 2u)
            mode = 2u;

        ssbo::InstanceTransformBatchConfig config{};
        if (mode == 1u)
            config.orientation = ssbo::InstanceOrientationMode::FaceCameraLocalY;
        else if (mode == 2u)
            config.size = ssbo::InstanceSizeMode::FixedPixelSize;

        batch_entity = ecs_context->CreateEntity<Entity>("GPUInstanceTextureArray.Icons");
        if (!batch_entity)
            return false;
        const TransformAccessor transform = ecs_context->Spatial().GetTransform(
            ecs_context->Spatial().CreateTransform(batch_entity->GetEntityID(), Mobility::Static));
        if (transform.IsValid())
            transform.SetLocalTRS(glm::vec3(0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));

        batch_component = batch_entity->AddComponent<InstanceBatchComponent>();
        if (!batch_component)
            return false;
        batch_component->primitive = InstanceBatchPrimitive::Square;
        batch_component->coverage = InstanceBatchCoverage::Opaque;
        batch_component->config = config;
        batch_component->capacity = kIconCount;
        batch_component->texture_asset_uri = "texarray:pack(res):id:01a28a3c5817730193e43da378dd6a91";
        batch_component->cast_shadow = false;
        batch_component->receive_shadow = false;
        batch_component->enabled = true;

        ValueArray<ssbo::InstanceTransformRow> rows;
        rows.Reserve(static_cast<int>(kIconCount));
        for (uint32_t layer = 0u; layer < kIconCount; ++layer)
        {
            const uint32_t col = layer % kGridCols;
            const uint32_t row = layer / kGridCols;
            ssbo::InstanceTransformRow instance{};
            instance.position[0] = (static_cast<float>(col) - 4.5f) * 1.25f;
            instance.position[1] = 0.0f;
            instance.position[2] = (2.0f - static_cast<float>(row)) * 1.25f;
            instance.scale[0] = 0.6f;
            instance.scale[1] = 0.6f;
            instance.scale[2] = 0.6f;
            instance.rotation[3] = 1.0f;
            instance.pixel_size[0] = 84.0f;
            instance.pixel_size[1] = 84.0f;
            instance.texture_layer = layer;
            rows.Add(instance);
        }
        batch_component->SetRows(rows.GetData(), static_cast<uint32_t>(rows.GetCount()));

        GLogInfo(u8"[GITA] component batch ready mode=%u capacity=%u", mode, kIconCount);
        return true;
    }

public:
    GPUInstanceTextureArrayApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "GITA";
        cfg.selfcheck_frame = 60u;
        cfg.dump_frame = 60u;
        SetupExampleConfig(cfg);
    }

    ~GPUInstanceTextureArrayApp() override = default;

    bool OnInit() override
    {
        return InitBatch();
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<GPUInstanceTextureArrayApp>(
        OS_TEXT("GPU Instance Texture2DArray (async 50 icons, per-instance layer)"),
        argc, argv, 1600, 800);
}

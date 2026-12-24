// BillboardShowcase —— GPU 实例 Billboard 变换与覆盖模式可见示例。
//
// 环境变量：
//   BBS_SCENE=0..5   0=2D/3D 朝向与尺寸对照，1=Opaque/AlphaTest/Dither，2=ScreenParallel/AxisLocked/VelocityAligned，3=Cube 对照，4=AlphaBlend 与相机运动重排，5=批量 Billboard 粒子综合展示
//   BBS_ORTHO=1      使用正交相机；默认透视
//   BBS_FRAMES=N     有界运行帧数（建议 6）；未设置时交互运行
//   BBS_INJECT_USE_FAIL_FRAME=N  验收用：在第 N 个渲染帧注入一次必需用途失败（默认关闭）

#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/app/WorkManager.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/InstanceBatchComponent.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/systems/render/RenderSystem.h>
#include<hgl/ecs/render/vulkan/SystemExtension.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/color/Color.h>
#include<hgl/log/Log.h>
#include "../Shared/ExampleAppBase.h"
#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cstdlib>
#include<cmath>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    // 验收用：在指定帧的录制动命令缓冲上注入一次必需用途失败，
    // 验证该帧不提交、无泄漏持有且后续帧恢复正常；未设置环境变量时不注册。
    class BillboardUseFailureInjectionSystem final : public RenderSystem, public IVulkanRenderCommandSystem
    {
        const uint32_t *frame_counter = nullptr;
        uint32_t target_frame = 0u;
        bool injected = false;

    public:
        BillboardUseFailureInjectionSystem(const uint32_t *counter, const uint32_t target)
            : RenderSystem("BillboardUseFailureInjectionSystem")
            , frame_counter(counter)
            , target_frame(target)
        {
            SetExecutionPhase(ExecutionPhase::RenderDrawSubmit);
        }

        void RenderCommand(hgl::render::vulkan::RenderCmdBuffer *cmd, float /*delta_time*/) override
        {
            if (!cmd || injected || !frame_counter)
                return;
            if (*frame_counter != target_frame)
                return;

            injected = true;
            cmd->NoteUseFailure("BillboardShowcase", "injected-required-use-failure", true);
            GLogInfo(u8"[BBS-INJECT] required use failure injected frame=%u", *frame_counter);
        }
    };
}

class BillboardShowcaseApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_context = nullptr;
    CameraComponent *camera = nullptr;
    uint32_t scene = 0u;
    TextureHandle pattern_handle{};
    uint32_t batch_count = 0u;

    static constexpr uint32_t kPatternSize = 64u;
    static constexpr uint32_t kPatternLayers = 5u;
    static constexpr uint32_t kAlphaLayerCycle = UINT32_MAX - 1u;

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;
        Entity *camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        camera = camera_entity ? ecs_context->GetOrCreateCamera(camera_entity) : nullptr;
        if (!camera)
            return false;

        camera->control_mode = CameraControlMode::Free;
        camera->is_main_camera = true;
        camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);

        const bool ortho = getenv("BBS_ORTHO") && atoi(getenv("BBS_ORTHO")) != 0;
        camera->yaw = -90.0f;
        camera->pitch = ortho ? 0.0f : -8.0f;
        camera->position = math::Vector3f(0.0f, ortho ? 12.0f : 15.0f, ortho ? 0.0f : 2.0f);
        camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->viewport_info = GetViewportInfo();

        if (ortho)
        {
            camera->custom_matrices = true;
            camera->custom_view = math::LookAtMatrix(camera->position,
                                                      math::Vector3f(0.0f, 0.0f, 0.0f),
                                                      camera->world_up);
            camera->custom_projection = math::OrthoMatrix(-8.0f, 8.0f, -4.5f, 4.5f, 0.1f, 100.0f);
        }
        camera->matrix_dirty = true;
        return true;
    }

    bool InitPatterns()
    {
        auto *tex_manager = GetManager<TextureManager>();
        if (!tex_manager)
            return false;
        auto *array = tex_manager->CreateTexture2DArray("BBS.Patterns", kPatternSize, kPatternSize,
                                                       kPatternLayers, PF_RGBA8UN, 1u);
        if (!array)
            return false;

        ValueArray<uint8_t> texels;
        texels.Reserve(kPatternSize * kPatternSize * kPatternLayers * 4u);
        for (uint32_t layer = 0u; layer < kPatternLayers; ++layer)
            for (uint32_t y = 0u; y < kPatternSize; ++y)
                for (uint32_t x = 0u; x < kPatternSize; ++x)
                {
                    const float u = (float(x) + 0.5f) / float(kPatternSize) * 2.0f - 1.0f;
                    const float v = (float(y) + 0.5f) / float(kPatternSize) * 2.0f - 1.0f;
                    const bool checker = ((x / 8u) + (y / 8u)) % 2u == 0u;
                    const bool border = x < 3u || y < 3u || x >= kPatternSize - 3u || y >= kPatternSize - 3u;
                    uint8_t rgb[3] = { 255u, 255u, 255u };
                    uint8_t alpha = 255u;
                    if (layer == 0u)
                    {
                        rgb[0] = 255u; rgb[1] = checker ? 210u : 150u; rgb[2] = border ? 60u : 100u;
                    }
                    else if (layer == 1u)
                    {
                        const float r = std::sqrt(u * u + v * v);
                        rgb[0] = 70u; rgb[1] = 235u; rgb[2] = 245u;
                        alpha = r < 0.68f ? 255u : 0u;
                        if (border) rgb[0] = 255u;
                    }
                    else if (layer == 2u)
                    {
                        rgb[0] = 245u; rgb[1] = 80u; rgb[2] = 210u;
                        const uint32_t wave = ((x / 4u) + (y / 4u)) % 2u;
                        alpha = static_cast<uint8_t>(wave ? 170u : 85u);
                        if (border) alpha = 255u;
                    }
                    else if (layer == 3u)
                    {
                        rgb[0] = 70u; rgb[1] = 145u; rgb[2] = 255u;
                        alpha = 128u;
                    }
                    else
                    {
                        rgb[0] = 255u; rgb[1] = 135u; rgb[2] = 55u;
                        alpha = 128u;
                    }
                    const uint8_t pixel[4] = { rgb[0], rgb[1], rgb[2], alpha };
                    texels.Add(pixel, 4u);
                }

        const char *reason = nullptr;
        if (!tex_manager->RegisterProgramTextureArray(array, texels.GetData(),
                                                      static_cast<uint64_t>(texels.GetCount()), &reason))
        {
            GLogError(u8"[BBS] 程序纹理数组登记失败：%s", reason ? reason : "unknown");
            return false;
        }
        const uint64_t upload_id = tex_manager->BeginProgramTextureArrayInitialUpload(array, 0u, &reason);
        if (upload_id == 0u
            || tex_manager->SubmitTextureCandidateUpload(upload_id, &reason)
                != TextureCandidateSubmitOutcome::Submitted
            || !tex_manager->WaitTextureQueue())
            return false;
        const TextureCandidateState state = tex_manager->PollTextureCandidateUpload(upload_id);
        if (state != TextureCandidateState::Published)
            return false;
        if (!tex_manager->ReleaseTextureCandidateUpload(upload_id))
            return false;

        pattern_handle = tex_manager->WrapTextureAsset(array);
        return pattern_handle.IsValid();
    }

    uint32_t AddBatch(const char *name,
                      ssbo::InstanceOrientationMode orientation,
                      ssbo::InstanceSizeMode size,
                      InstancePrimitiveType primitive,
                      InstanceBatchCoverage coverage,
                      float z, float scale, float pixel_w, float pixel_h,
                      uint32_t count, uint32_t layer_mode, float spacing = 1.85f)
    {
        Entity *entity = ecs_context->CreateEntity<Entity>(name);
        if (!entity)
            return UINT32_MAX;
        const TransformAccessor transform = ecs_context->Spatial().GetTransform(
            ecs_context->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
        if (transform.IsValid())
            transform.SetLocalTRS(glm::vec3(0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));

        InstanceBatchComponent *component = entity->AddComponent<InstanceBatchComponent>();
        if (!component)
            return UINT32_MAX;
        component->primitive = primitive == InstancePrimitiveType::Circle
            ? InstanceBatchPrimitive::Circle
            : (primitive == InstancePrimitiveType::Cube ? InstanceBatchPrimitive::Cube : InstanceBatchPrimitive::Square);
        component->coverage = coverage == InstanceBatchCoverage::AlphaTest
            ? InstanceBatchCoverage::AlphaTest
            : (coverage == InstanceBatchCoverage::Dither
                ? InstanceBatchCoverage::Dither
                : (coverage == InstanceBatchCoverage::AlphaBlend
                    ? InstanceBatchCoverage::AlphaBlend : InstanceBatchCoverage::Opaque));
        component->config.orientation = orientation;
        component->config.size = size;
        component->capacity = count;
        component->texture_handle = pattern_handle;
        component->cast_shadow = false;
        component->receive_shadow = false;
        component->enabled = true;

        ValueArray<ssbo::InstanceTransformRow> rows;
        rows.Reserve(static_cast<int>(count));
        for (uint32_t i = 0u; i < count; ++i)
        {
            ssbo::InstanceTransformRow row;
            row.position[0] = (float(i) - float(count - 1u) * 0.5f) * spacing;
            row.position[1] = 0.0f;
            row.position[2] = z;
            row.scale[0] = row.scale[1] = row.scale[2] = scale;
            row.pixel_size[0] = pixel_w;
            row.pixel_size[1] = pixel_h;
            row.texture_layer = layer_mode == UINT32_MAX
                ? (i % kPatternLayers)
                : (layer_mode == kAlphaLayerCycle ? (i % 2u == 0u ? 3u : 4u) : layer_mode);
            if (orientation == ssbo::InstanceOrientationMode::VelocityAligned)
            {
                const float t = float(i) * 0.45f;
                row.rotation[0] = 0.15f + 0.2f * std::sin(t);
                row.rotation[1] = 1.0f;
                row.rotation[2] = 0.05f + 0.18f * std::cos(t);
                row.rotation[3] = 0.0f;
            }
            else if (orientation == ssbo::InstanceOrientationMode::World && size == ssbo::InstanceSizeMode::World)
            {
                row.rotation[1] = std::sin(0.28f);
                row.rotation[3] = std::cos(0.28f);
            }
            rows.Add(row);
        }
        component->SetRows(rows.GetData(), static_cast<uint32_t>(rows.GetCount()));
        ++batch_count;
        return 0u;
    }

    uint32_t AddParticleBatch(const char *name,
                              ssbo::InstanceOrientationMode orientation,
                              ssbo::InstanceSizeMode size,
                              InstancePrimitiveType primitive,
                              InstanceBatchCoverage coverage,
                              uint32_t count, uint32_t layer_mode)
    {
        Entity *entity = ecs_context->CreateEntity<Entity>(name);
        if (!entity)
            return UINT32_MAX;
        const TransformAccessor transform = ecs_context->Spatial().GetTransform(
            ecs_context->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
        if (transform.IsValid())
            transform.SetLocalTRS(glm::vec3(0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));

        InstanceBatchComponent *component = entity->AddComponent<InstanceBatchComponent>();
        if (!component)
            return UINT32_MAX;
        component->primitive = primitive == InstancePrimitiveType::Circle
            ? InstanceBatchPrimitive::Circle
            : (primitive == InstancePrimitiveType::Cube ? InstanceBatchPrimitive::Cube : InstanceBatchPrimitive::Square);
        component->coverage = coverage == InstanceBatchCoverage::AlphaTest
            ? InstanceBatchCoverage::AlphaTest
            : (coverage == InstanceBatchCoverage::Dither
                ? InstanceBatchCoverage::Dither
                : (coverage == InstanceBatchCoverage::AlphaBlend
                    ? InstanceBatchCoverage::AlphaBlend : InstanceBatchCoverage::Opaque));
        component->config.orientation = orientation;
        component->config.size = size;
        component->config.mobility = ssbo::InstanceBatchMobility::Dynamic;
        component->capacity = count;
        component->texture_handle = pattern_handle;
        component->cast_shadow = false;
        component->receive_shadow = false;
        component->enabled = true;

        ValueArray<ssbo::InstanceTransformRow> rows;
        rows.Reserve(static_cast<int>(count));
        uint32_t state = 0x51F15EA7u;
        const auto next_unit = [&state]()
        {
            state = state * 1664525u + 1013904223u;
            return float(state >> 8) / 16777216.0f;
        };
        for (uint32_t i = 0u; i < count; ++i)
        {
            ssbo::InstanceTransformRow row;
            row.position[0] = (next_unit() * 2.0f - 1.0f) * 5.2f;
            row.position[1] = (next_unit() * 2.0f - 1.0f) * 1.2f;
            row.position[2] = (next_unit() * 2.0f - 1.0f) * 2.5f;
            const float scale = 0.28f + next_unit() * 0.25f;
            row.scale[0] = row.scale[1] = row.scale[2] = scale;
            row.pixel_size[0] = 28.0f + next_unit() * 34.0f;
            row.pixel_size[1] = 28.0f + next_unit() * 30.0f;
            row.texture_layer = layer_mode == kAlphaLayerCycle
                ? (i % 2u == 0u ? 3u : 4u)
                : (layer_mode == UINT32_MAX ? (i % 3u) : layer_mode);
            if (orientation == ssbo::InstanceOrientationMode::VelocityAligned)
            {
                row.rotation[0] = next_unit() * 0.6f - 0.3f;
                row.rotation[1] = 0.8f + next_unit() * 0.4f;
                row.rotation[2] = next_unit() * 0.3f - 0.15f;
                row.rotation[3] = 0.0f;
            }
            rows.Add(row);
        }
        component->SetRows(rows.GetData(), static_cast<uint32_t>(rows.GetCount()));
        ++batch_count;
        return 0u;
    }

    bool InitScene()
    {
        using O = ssbo::InstanceOrientationMode;
        using S = ssbo::InstanceSizeMode;
        using C = InstanceBatchCoverage;
        uint32_t last = 0u;
        if (scene == 0u)
        {
            last = AddBatch("FaceCamera.Square.World", O::FaceCameraLocalY, S::World,
                            InstancePrimitiveType::Square, C::Opaque, 2.0f, 0.55f, 64, 44, 5, UINT32_MAX);
            last = AddBatch("World.Circle.Fixed", O::World, S::FixedPixelSize,
                            InstancePrimitiveType::Circle, C::Opaque, 0.5f, 0.6f, 70, 54, 5, UINT32_MAX);
            last = AddBatch("FaceCamera.Square.Fixed", O::FaceCameraLocalY, S::FixedPixelSize,
                            InstancePrimitiveType::Square, C::Opaque, -1.0f, 0.6f, 78, 48, 5, UINT32_MAX);
            last = AddBatch("FaceCamera.Cube.World", O::FaceCameraLocalY, S::World,
                            InstancePrimitiveType::Cube, C::Opaque, -2.75f, 0.42f, 64, 48, 4, UINT32_MAX);
        }
        else if (scene == 1u)
        {
            last = AddBatch("Opaque.Square.Fixed", O::FaceCameraLocalY, S::FixedPixelSize,
                            InstancePrimitiveType::Square, C::Opaque, 2.0f, 0.6f, 72, 52, 5, 0u);
            last = AddBatch("AlphaTest.Square", O::FaceCameraLocalY, S::World,
                            InstancePrimitiveType::Square, C::AlphaTest, 0.0f, 0.72f, 72, 52, 5, 1u);
            last = AddBatch("Dither.Circle.Fixed", O::World, S::FixedPixelSize,
                            InstancePrimitiveType::Circle, C::Dither, -2.0f, 0.6f, 78, 64, 5, 2u);
        }
        else if (scene == 2u)
        {
            last = AddBatch("ScreenParallel.Fixed", O::ScreenParallel, S::FixedPixelSize,
                            InstancePrimitiveType::Square, C::Opaque, 2.0f, 0.6f, 82, 40, 5, 3u);
            last = AddBatch("AxisLocked.Fixed", O::AxisLocked, S::FixedPixelSize,
                            InstancePrimitiveType::Square, C::Opaque, 0.0f, 0.6f, 82, 40, 5, 0u);
            last = AddBatch("VelocityAligned.World", O::VelocityAligned, S::World,
                            InstancePrimitiveType::Circle, C::Opaque, -2.0f, 0.68f, 72, 52, 5, UINT32_MAX);
        }
        else if (scene == 3u)
        {
            last = AddBatch("Cube.World.World", O::World, S::World,
                            InstancePrimitiveType::Cube, C::Opaque, 1.6f, 0.55f, 64, 48, 4, UINT32_MAX);
            last = AddBatch("Cube.FaceCamera.Fixed", O::FaceCameraLocalY, S::FixedPixelSize,
                            InstancePrimitiveType::Cube, C::Opaque, -1.8f, 0.55f, 72, 48, 4, 0u);
        }
        else if (scene == 4u)
        {
            last = AddBatch("Opaque.Foreground.Circle", O::FaceCameraLocalY, S::World,
                            InstancePrimitiveType::Circle, C::Opaque, 0.5f, 0.5f, 56, 56,
                            4, 0u, 1.55f);
            last = AddBatch("AlphaBlend.Overlapping.Square", O::FaceCameraLocalY, S::FixedPixelSize,
                            InstancePrimitiveType::Square, C::AlphaBlend, -0.25f, 0.55f, 88, 62,
                            6, kAlphaLayerCycle, 1.12f);
            last = AddBatch("AlphaBlend.Overlapping.Cube", O::World, S::World,
                            InstancePrimitiveType::Cube, C::AlphaBlend, -1.8f, 0.48f, 72, 56,
                            4, kAlphaLayerCycle, 1.35f);
        }
        else
        {
            last = AddParticleBatch("Particles.Opaque.Circle", O::World, S::FixedPixelSize,
                                    InstancePrimitiveType::Circle, C::Opaque, 16u, 0u);
            last = AddParticleBatch("Particles.AlphaTest.Square", O::FaceCameraLocalY, S::World,
                                    InstancePrimitiveType::Square, C::AlphaTest, 16u, 1u);
            last = AddParticleBatch("Particles.Dither.Circle", O::ScreenParallel, S::FixedPixelSize,
                                    InstancePrimitiveType::Circle, C::Dither, 16u, 2u);
            last = AddParticleBatch("Particles.AlphaBlend.Square", O::FaceCameraLocalY, S::FixedPixelSize,
                                    InstancePrimitiveType::Square, C::AlphaBlend, 32u, kAlphaLayerCycle);
        }
        return last != UINT32_MAX;
    }

public:
    BillboardShowcaseApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "BBS";
        cfg.selfcheck_frame = 3u;
        cfg.dump_frame = 3u;
        SetupExampleConfig(cfg);
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.025f, 0.035f, 0.055f, 1.0f));
        ecs_context = GetECSContext();
        if (!ecs_context || !InitCamera())
            return false;
        const DomainCapabilities caps =
            ecs_context->QueryDomainCapabilities(ComponentType::InstanceBatch);
        if (caps.assembly != DomainAssemblyState::Assembled)
        {
            GLogError(u8"[BBS] 实例域未装配完成：assembly=%u group=%d pipeline=%d systems=%u/%u",
                      static_cast<uint32_t>(caps.assembly), caps.group_installed ? 1 : 0,
                      caps.pipeline_registered ? 1 : 0, caps.enabled_required_system_count,
                      caps.required_system_count);
            return false;
        }
        if (const char *inject_env = getenv("BBS_INJECT_USE_FAIL_FRAME"))
        {
            const uint32_t inject_frame = static_cast<uint32_t>(atoi(inject_env));
            if (inject_frame > 0u)
            {
                ecs_context->RegisterSystem<BillboardUseFailureInjectionSystem>(&example_frame_seen, inject_frame);
                GLogInfo(u8"[BBS-INJECT] armed frame=%u", inject_frame);
            }
        }
        if (const char *scene_env = getenv("BBS_SCENE"))
            scene = static_cast<uint32_t>(atoi(scene_env));
        if (scene > 5u)
            scene = 0u;
        if (!InitPatterns() || !InitScene())
        {
            GLogError(u8"[BBS] 示例初始化失败 scene=%u", scene);
            return false;
        }
        GLogInfo(u8"[BBS] scene=%u ortho=%s batches=%u AlphaBlend=%s 阴影代理=见CardShadowSelfExclusion",
                 scene, (getenv("BBS_ORTHO") && atoi(getenv("BBS_ORTHO")) != 0) ? "1" : "0",
                 batch_count, (scene == 4u || scene == 5u) ? "逐批远到近(CPU排序基线)" : "本场景未启用");
        return true;
    }

    void OnPreTick(double delta_time) override
    {
        (void)delta_time;
        if ((scene != 4u && scene != 5u) || !camera)
            return;
        const float theta = 0.62f * std::sin(float(example_frame_seen) * 0.075f);
        camera->position = math::Vector3f(15.0f * std::sin(theta), 15.0f * std::cos(theta),
                                          camera->custom_matrices ? 0.0f : 2.0f);
        camera->yaw = -90.0f - theta * 57.2957795f;
        camera->pitch = camera->custom_matrices ? 0.0f : -8.0f;
        if (camera->custom_matrices)
            camera->custom_view = math::LookAtMatrix(camera->position,
                                                      math::Vector3f(0.0f, 0.0f, 0.0f), camera->world_up);
        camera->matrix_dirty = true;
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<BillboardShowcaseApp>(
        OS_TEXT("Billboard Showcase (Facing / Fixed Pixel / Coverage)"), argc, argv, 1280, 720);
}

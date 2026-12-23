#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include "InstanceTestSupport.h"
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/render/InstanceTransformMath.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<glm/glm.hpp>
#include<cmath>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::render::vulkan;
using namespace hgl::world;

static instance_test::Harness g_test_batches;

namespace
{
    constexpr uint32_t kSize = 256u;
    constexpr uint32_t kFramesPerCase = 2u;
    constexpr float kTolerancePx = 2.5f;
    constexpr uint8_t kBackgroundCutoff = 8u;
    const char *g_current_case = "startup";

    bool Check(bool value, const char *message)
    {
        if (!value)
            GLogError("[InstanceTransformGPU:%s] %s", g_current_case, message);
        return value;
    }

    struct PixelBounds
    {
        uint32_t min_x = UINT32_MAX;
        uint32_t max_x = 0u;
        uint32_t min_y = UINT32_MAX;
        uint32_t max_y = 0u;
        uint32_t count = 0u;
    };

    bool MeasureBounds(IRenderTarget *target, PixelBounds &bounds)
    {
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        if (!Check(ReadbackColorTarget(target, pixels, 0, &info), "color readback failed")
         || !Check(info.valid && info.width == kSize && info.height == kSize
                   && info.pixel_size >= 3
                   && pixels.GetCount() >= info.row_pitch * info.height,
                   "unexpected readback dimensions"))
            return false;

        const uint8_t *data = pixels.GetData();
        for (uint32_t y = 0u; y < kSize; ++y)
        {
            const uint8_t *row = data + size_t(y) * info.row_pitch;
            for (uint32_t x = 0u; x < kSize; ++x)
            {
                const uint8_t *p = row + size_t(x) * info.pixel_size;
                if (p[0] <= kBackgroundCutoff && p[1] <= kBackgroundCutoff
                 && p[2] <= kBackgroundCutoff)
                    continue;
                if (x < bounds.min_x) bounds.min_x = x;
                if (x > bounds.max_x) bounds.max_x = x;
                if (y < bounds.min_y) bounds.min_y = y;
                if (y > bounds.max_y) bounds.max_y = y;
                ++bounds.count;
            }
        }
        return true;
    }

    struct ExpectedBounds
    {
        float min_x = 0.0f;
        float max_x = 0.0f;
        float min_y = 0.0f;
        float max_y = 0.0f;
    };

    bool ProjectExpected(const ssbo::InstanceTransformBatchConfig &config,
                         const ssbo::InstanceTransformRow &row,
                         InstancePrimitiveType primitive,
                         const glm::vec3 &camera_pos,
                         const glm::vec3 &camera_up,
                         const glm::vec3 &camera_right,
                         const glm::vec3 &camera_view_line,
                         const glm::mat4 &view_projection,
                         const glm::mat4 &projection,
                         ExpectedBounds &out)
    {
        const bool cube = primitive == InstancePrimitiveType::Cube;
        const float ys[2] = { -1.0f, 1.0f };
        const uint32_t y_count = cube ? 2u : 1u;
        bool first = true;

        for (uint32_t yi = 0u; yi < y_count; ++yi)
            for (int xi = -1; xi <= 1; xi += 2)
                for (int zi = -1; zi <= 1; zi += 2)
                {
                    const glm::vec4 clip = ComputeInstanceClipPosition(
                        glm::vec4(float(xi), cube ? ys[yi] : 0.0f, float(zi), 1.0f),
                        row, config, camera_pos, camera_up, camera_right,
                        camera_view_line, view_projection, projection,
                        glm::vec2(float(kSize), float(kSize)), camera_view_line);
                    if (!Check(clip.w > 0.0f, "CPU reference projected behind the camera"))
                        return false;
                    const glm::vec3 ndc = glm::vec3(clip) / clip.w;
                    const float x = (ndc.x * 0.5f + 0.5f) * float(kSize);
                    const float y = (ndc.y * 0.5f + 0.5f) * float(kSize);
                    if (!Check(std::isfinite(x) && std::isfinite(y), "CPU reference produced non-finite pixel"))
                        return false;
                    if (first)
                    {
                        out.min_x = out.max_x = x;
                        out.min_y = out.max_y = y;
                        first = false;
                    }
                    else
                    {
                        if (x < out.min_x) out.min_x = x;
                        if (x > out.max_x) out.max_x = x;
                        if (y < out.min_y) out.min_y = y;
                        if (y > out.max_y) out.max_y = y;
                    }
                }
        return !first;
    }

    bool ValidateCase(ECSContext *world, InstanceRenderPipeline *pipeline,
                      CameraComponent *camera, IRenderTarget *target, Entity *camera_entity,
                      ssbo::InstanceTransformBatchConfig config,
                      InstancePrimitiveType primitive,
                      const glm::mat4 &view_projection,
                      const glm::mat4 &projection,
                      const glm::vec3 &camera_pos,
                      const glm::vec3 &camera_up,
                      const glm::vec3 &camera_right,
                      const glm::vec3 &camera_view_line,
                      const char *primitive_name,
                      const char *projection_name)
    {
        static const char *orientation_names[] = {
            "World", "FaceCamera", "ScreenParallel", "AxisLocked", "VelocityAligned"
        };
        const uint32_t oi = static_cast<uint32_t>(config.orientation);
        const bool fixed = config.size == ssbo::InstanceSizeMode::FixedPixelSize;
        static AnsiString case_name;
        case_name = AnsiString(primitive_name) + "/" + projection_name + "/" +
                    orientation_names[oi] + "/" + (fixed ? "Fixed" : "World");
        g_current_case = case_name.c_str();

        const uint32_t batch_index = g_test_batches.CreateBatch(config, 1u, case_name, true, primitive);
        if (!Check(batch_index != UINT32_MAX, "CreateBatch failed"))
            return false;
        const InstanceBatch *batch = g_test_batches.GetBatch(batch_index);
        if (!Check(batch != nullptr, "instance batch missing"))
            return false;

        ssbo::InstanceTransformRow row;
        row.position[0] = 1.5f;
        row.position[1] = 0.0f;
        row.position[2] = 1.0f;
        row.scale[0] = row.scale[1] = row.scale[2] = primitive == InstancePrimitiveType::Cube ? 0.55f : 0.75f;
        row.pixel_size[0] = 64.0f;
        row.pixel_size[1] = 40.0f;

        if (config.orientation == ssbo::InstanceOrientationMode::World)
        {
            const float half_yaw = 0.3f;
            row.rotation[0] = 0.0f;
            row.rotation[1] = std::sin(half_yaw);
            row.rotation[2] = 0.0f;
            row.rotation[3] = std::cos(half_yaw);
        }
        else if (config.orientation == ssbo::InstanceOrientationMode::VelocityAligned)
        {
            row.rotation[0] = 0.35f;
            row.rotation[1] = 1.0f;
            row.rotation[2] = 0.25f;
            row.rotation[3] = 0.0f;
        }

        if (!Check(g_test_batches.AddBatchInstance(batch_index, row) == 0u, "AddInstance failed"))
            return false;

        TargetPassRequest req{};
        req.target = target;
        req.camera = camera;
        req.delta_time = 0.016f;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);

        bool rendered = true;
        for (uint32_t frame = 0u; frame < kFramesPerCase && rendered; ++frame)
        {
            camera->matrix_dirty = true;
            rendered = Check(world->RenderTo(req), "RenderTo failed");
        }
        if (!rendered)
            return false;

        PixelBounds actual;
        ExpectedBounds expected;
        bool ok = Check(MeasureBounds(target, actual), "measure failed");
        ok = Check(actual.count > 32u, "instance did not produce visible pixels") && ok;
        ok = Check(ProjectExpected(config, row, primitive, camera_pos, camera_up,
                                   camera_right, camera_view_line, view_projection,
                                   projection, expected), "CPU reference failed") && ok;

        const float actual_width = float(actual.max_x - actual.min_x + 1u);
        const float actual_height = float(actual.max_y - actual.min_y + 1u);
        const float expected_width = expected.max_x - expected.min_x;
        const float expected_height = std::abs(expected.max_y - expected.min_y);
        const float actual_center_x = 0.5f * float(actual.min_x + actual.max_x + 1u);
        const float expected_center_x = 0.5f * (expected.min_x + expected.max_x);

        ok = Check(std::abs(actual_width - expected_width) <= kTolerancePx,
                   "projected width mismatch") && ok;
        ok = Check(std::abs(actual_height - expected_height) <= kTolerancePx,
                   "projected height mismatch") && ok;
        ok = Check(std::abs(actual_center_x - expected_center_x) <= kTolerancePx,
                   "projected horizontal center mismatch") && ok;

        if (!ok)
        {
            GLogError("[InstanceTransformGPU:%s] actual=%u..%u x %u..%u (%ux%u), expected x=%.2f..%.2f yspan=%.2f",
                      g_current_case, actual.min_x, actual.max_x, actual.min_y, actual.max_y,
                      actual.max_x - actual.min_x + 1u, actual.max_y - actual.min_y + 1u,
                      expected.min_x, expected.max_x, expected_height);
        }

        g_test_batches.SetBatchEnabled(batch_index, false);
        return ok;
    }

    bool ValidateBatchLifecycle(InstanceRenderPipeline *pipeline)
    {
        g_current_case = "BatchLifecycle";
        ssbo::InstanceTransformBatchConfig config{};
        config.orientation = ssbo::InstanceOrientationMode::World;
        config.size = ssbo::InstanceSizeMode::World;
        const uint32_t index = g_test_batches.CreateBatch(config, 2u, "LifecycleProbe", true);
        if (!Check(index != UINT32_MAX, "lifecycle CreateBatch failed"))
            return false;
        const InstanceRenderPipeline::BatchHandle handle = g_test_batches.GetBatchHandle(index);
        ssbo::InstanceTransformRow row;
        row.scale[0] = row.scale[1] = row.scale[2] = 1.0f;
        bool ok = Check(handle.IsValid() && g_test_batches.IsBatchHandleValid(handle),
                        "lifecycle initial handle invalid");
        ok = Check(g_test_batches.AddBatchInstance(index, row) == 0u, "lifecycle AddInstance failed") && ok;
        ok = Check(g_test_batches.DestroyBatch(index), "lifecycle DestroyBatch failed") && ok;
        ok = Check(g_test_batches.GetBatch(index) == nullptr, "destroyed batch still visible") && ok;
        ok = Check(!g_test_batches.IsBatchHandleValid(handle), "destroyed batch handle still valid") && ok;
        ok = Check(g_test_batches.AddBatchInstance(index, row) == InstanceBatch::InvalidInstanceIndex,
                   "destroyed batch accepted AddBatchInstance") && ok;
        ok = Check(!g_test_batches.DestroyBatch(index), "double DestroyBatch accepted") && ok;
        const uint32_t reused_index = g_test_batches.CreateBatch(config, 2u, "LifecycleReuse", true);
        ok = Check(reused_index == index, "destroyed batch slot was not reused") && ok;
        const InstanceRenderPipeline::BatchHandle reused_handle = g_test_batches.GetBatchHandle(reused_index);
        ok = Check(reused_handle.IsValid() && reused_handle.generation != handle.generation
                && !g_test_batches.IsBatchHandleValid(handle)
                && g_test_batches.IsBatchHandleValid(reused_handle),
                   "reused batch generation did not invalidate old handle") && ok;
        ok = Check(g_test_batches.DestroyBatch(reused_index), "reused batch DestroyBatch failed") && ok;
        return ok;
    }

    bool ValidateReconfiguredCase(ECSContext *world, InstanceRenderPipeline *pipeline,
                                  CameraComponent *camera, IRenderTarget *target,
                                  GraphicsContext *graphics,
                                  const glm::mat4 &view_projection,
                                  const glm::mat4 &projection,
                                  const glm::vec3 &camera_pos,
                                  const glm::vec3 &camera_up,
                                  const glm::vec3 &camera_right,
                                  const glm::vec3 &camera_view_line)
    {
        g_current_case = "ReconfigureWorldToFaceCameraFixed";
        ssbo::InstanceTransformBatchConfig initial_config{};
        initial_config.orientation = ssbo::InstanceOrientationMode::World;
        initial_config.size = ssbo::InstanceSizeMode::World;

        const uint32_t batch_index = g_test_batches.CreateBatch(
            initial_config, 1u, g_current_case, true, InstancePrimitiveType::Square);
        if (!Check(batch_index != UINT32_MAX, "reconfigure CreateBatch failed"))
            return false;
        const InstanceBatch *batch = g_test_batches.GetBatch(batch_index);
        if (!Check(batch != nullptr, "reconfigure instance batch missing"))
            return false;

        ssbo::InstanceTransformRow row;
        row.position[0] = 1.5f;
        row.position[1] = 0.0f;
        row.position[2] = 1.0f;
        row.scale[0] = row.scale[1] = row.scale[2] = 0.75f;
        row.pixel_size[0] = 64.0f;
        row.pixel_size[1] = 40.0f;
        if (!Check(g_test_batches.AddBatchInstance(batch_index, row) == 0u, "reconfigure initial AddInstance failed"))
            return false;

        TargetPassRequest req{};
        req.target = target;
        req.camera = camera;
        req.delta_time = 0.016f;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);

        bool ok = true;
        for (uint32_t frame = 0u; frame < kFramesPerCase && ok; ++frame)
        {
            camera->matrix_dirty = true;
            ok = Check(world->RenderTo(req), "reconfigure initial RenderTo failed");
        }
        if (!ok)
            return false;

        ssbo::InstanceTransformBatchConfig reconfigured = initial_config;
        reconfigured.orientation = ssbo::InstanceOrientationMode::FaceCameraLocalY;
        reconfigured.size = ssbo::InstanceSizeMode::FixedPixelSize;
        ok = Check(g_test_batches.ReleaseBatchGPU(batch_index, "shader mode reconfigure probe")
                   && g_test_batches.ConfigureBatch(batch_index, reconfigured, 1u)
                   && g_test_batches.AddBatchInstance(batch_index, row) == 0u,
                   "reconfigure ReleaseGPU/Configure/AddInstance failed");
        if (!ok)
            return false;

        for (uint32_t frame = 0u; frame < kFramesPerCase && ok; ++frame)
        {
            camera->matrix_dirty = true;
            ok = Check(world->RenderTo(req), "reconfigured RenderTo failed");
        }
        if (!ok)
            return false;

        PixelBounds actual;
        ExpectedBounds expected;
        ok = Check(MeasureBounds(target, actual), "reconfigure measure failed");
        ok = Check(actual.count > 32u, "reconfigured instance did not produce visible pixels") && ok;
        ok = Check(ProjectExpected(reconfigured, row, InstancePrimitiveType::Square,
                                   camera_pos, camera_up, camera_right, camera_view_line,
                                   view_projection, projection, expected), "reconfigure CPU reference failed") && ok;

        const float actual_width = float(actual.max_x - actual.min_x + 1u);
        const float actual_height = float(actual.max_y - actual.min_y + 1u);
        const float expected_width = expected.max_x - expected.min_x;
        const float expected_height = std::abs(expected.max_y - expected.min_y);
        const float actual_center_x = 0.5f * float(actual.min_x + actual.max_x + 1u);
        const float expected_center_x = 0.5f * (expected.min_x + expected.max_x);

        ok = Check(std::abs(actual_width - expected_width) <= kTolerancePx,
                   "reconfigured projected width mismatch") && ok;
        ok = Check(std::abs(actual_height - expected_height) <= kTolerancePx,
                   "reconfigured projected height mismatch") && ok;
        ok = Check(std::abs(actual_center_x - expected_center_x) <= kTolerancePx,
                   "reconfigured horizontal center mismatch") && ok;

        g_test_batches.SetBatchEnabled(batch_index, false);
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestInstanceTransformGPU"));
    AppFramework app(OS_TEXT("TestInstanceTransformGPU"));
    if (!app.Init(128, 128))
    {
        const bool env_unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning("[InstanceTransformGPU] no graphics session/Vulkan device; %s",
                    env_unavailable ? "skipping" : "init failed");
        (void)app.Close();
        return env_unavailable ? 77 : 1;
    }

    bool ok = true;
    auto *graphics = app.GetECSContext()->Environment().GetGraphicsContext();
    OffscreenWorldDesc desc;
    desc.width = kSize;
    desc.height = kSize;
    desc.name = "InstanceTransformProbe";
    desc.resource_prefix = "InstanceTransformProbe";
    desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(
        OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "offscreen world creation failed");

    ECSContext *world = host ? host->GetWorld() : nullptr;
    IRenderTarget *target = host ? host->GetRenderTarget() : nullptr;
    if (ok)
    {
        EnsureCoreEcsSystems(world, target);
        Entity *camera_entity = world->CreateEntity<Entity>("TransformCamera");
        auto *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        ok = Check(camera != nullptr, "camera creation failed");
        auto *pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
    g_test_batches.Bind(pipeline);
        ok = Check(pipeline != nullptr, "instance pipeline missing") && ok;

        if (ok)
        {
            const glm::vec3 camera_pos(0.0f, 12.0f, 0.0f);
            const glm::vec3 camera_up(0.0f, 0.0f, 1.0f);
            const glm::vec3 camera_right(-1.0f, 0.0f, 0.0f);
            const glm::vec3 camera_view_line(0.0f, -1.0f, 0.0f);

            camera->control_mode = CameraControlMode::Free;
            camera->custom_matrices = true;
            camera->position = math::Vector3f(camera_pos.x, camera_pos.y, camera_pos.z);
            camera->forward = math::Vector3f(camera_view_line.x, camera_view_line.y, camera_view_line.z);
            camera->right = math::Vector3f(camera_right.x, camera_right.y, camera_right.z);
            camera->world_up = math::Vector3f(camera_up.x, camera_up.y, camera_up.z);
            // Camera tick derives forward from yaw/pitch; keep it consistent with custom_view.
            camera->yaw = -90.0f;
            camera->pitch = 0.0f;
            camera->is_main_camera = true;
            camera->viewport_info = target->GetViewportInfo();

            const glm::mat4 view = math::LookAtMatrix(camera->position,
                                                      math::Vector3f(0, 0, 0), camera->world_up);
            const glm::mat4 projections[2] = {
                math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f),
                math::OrthoMatrixReversedZ(-6.0f, 6.0f, -6.0f, 6.0f, 0.1f, 50.0f)
            };
            const char *projection_names[2] = { "Perspective", "Ortho" };
            const InstancePrimitiveType primitives[2] = {
                InstancePrimitiveType::Square, InstancePrimitiveType::Cube
            };
            const char *primitive_names[2] = { "Square", "Cube" };

            for (uint32_t pi = 0u; pi < 2u; ++pi)
            {
                camera->custom_view = view;
                camera->custom_projection = projections[pi];
                const glm::mat4 view_projection = projections[pi] * view;

                for (uint32_t gi = 0u; gi < 2u; ++gi)
                    for (uint32_t oi = 0u; oi < 5u; ++oi)
                        for (uint32_t si = 0u; si < 2u; ++si)
                        {
                            ssbo::InstanceTransformBatchConfig config;
                            config.orientation = static_cast<ssbo::InstanceOrientationMode>(oi);
                            config.size = si == 0u
                                ? ssbo::InstanceSizeMode::World
                                : ssbo::InstanceSizeMode::FixedPixelSize;
                            ok = ValidateCase(world, pipeline, camera, target, camera_entity,
                                              config, primitives[gi], view_projection,
                                              projections[pi], camera_pos, camera_up,
                                              camera_right, camera_view_line,
                                              primitive_names[gi], projection_names[pi]) && ok;
                        }
            }

            camera->custom_view = view;
            camera->custom_projection = projections[0];
            ok = ValidateReconfiguredCase(world, pipeline, camera, target, graphics,
                                          projections[0] * view, projections[0],
                                          camera_pos, camera_up, camera_right,
                                          camera_view_line) && ok;
            ok = ValidateBatchLifecycle(pipeline) && ok;
        }
    }

    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "prepare close failed") && ok;
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError("[InstanceTransformGPU] DestroyDependents failed: %s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    ok = Check(app.Close().IsTerminalSuccess(), "close failed") && ok;
    if (ok)
        GLogInfo(u8"=== TestInstanceTransformGPU passed ===");
    return ok ? 0 : 1;
}


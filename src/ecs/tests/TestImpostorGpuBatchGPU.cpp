#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include "../support/instance/InstanceBatchInternalAccess.h"
#include<hgl/ecs/support/instance/ModelBatchSystem.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/GPUModelRefComponent.h>
#include<hgl/ecs/components/GPUInstancedModelBatchComponent.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/module/EnvironmentManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/scene/ubo/ModelExpansionArena.h>
#include<hgl/scene/impostor/ImpostorBillboard.h>
#include<hgl/scene/impostor/ImpostorDemandConsumer.h>
#include<hgl/scene/impostor/ImpostorFeedbackLedger.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/render/vulkan/VKQueryProfiler.h>
#include<hgl/core/ProfilePolicy.h>
#include<hgl/core/ProfileFrameStore.h>
#include<hgl/time/Time.h>
#include<cmath>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/type/RectScope.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<glm/gtc/matrix_transform.hpp>
#include<cmath>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace
{
    constexpr uint32_t kSize = 256u;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
            GLogError("[ImpostorGpuBatchGPU] %s", what);
        return ok;
    }

    Geometry *CreateModelQuadMesh(AppFramework &app, GraphicsContext *gc, const char *name)
    {
        auto *device = app.GetDevice();
        auto *buffer_manager = gc ? gc->GetBufferManager() : nullptr;
        auto *registry = gc ? gc->GetGeometryAssetRegistry() : nullptr;
        if (!device || !buffer_manager || !registry)
            return nullptr;
        const float positions[18] = {
            0.0f, -1.0f, -1.0f, 0.0f,  1.0f, -1.0f, 0.0f,  1.0f,  1.0f,
            0.0f, -1.0f, -1.0f, 0.0f,  1.0f,  1.0f, 0.0f, -1.0f,  1.0f
        };
        const float normals[18] = { 1,0,0, 1,0,0, 1,0,0, 1,0,0, 1,0,0, 1,0,0 };
        const float uvs[12] = { 0,1, 1,1, 1,0, 0,1, 1,0, 0,0 };
        const GeometryVertexFormat format{
            {::hgl::render::VertexSemantic::Position, VF_V3F},
            {::hgl::render::VertexSemantic::Normal,   VF_V3F},
            {::hgl::render::VertexSemantic::TexCoord, VF_V2F},
        };
        GeometryCreater creater(device, format, buffer_manager);
        if (!creater.Init(AnsiString(name), 6u)
         || !creater.WriteVertexAttribBuffer(::hgl::render::VertexSemantic::Position, VF_V3F, positions)
         || !creater.WriteVertexAttribBuffer(::hgl::render::VertexSemantic::Normal, VF_V3F, normals)
         || !creater.WriteVertexAttribBuffer(::hgl::render::VertexSemantic::TexCoord, VF_V2F, uvs))
            return nullptr;
        Geometry *geometry = creater.Create();
        return geometry ? registry->AdoptRuntimeGeometry(
            geometry, ToU8String(AnsiString("runtime:GpuBatch.") + AnsiString(name)),
            "[ImpostorGpuBatchGPU]") : nullptr;
    }

    struct Readback
    {
        ValueArray<uint8_t> color;
        ValueArray<uint8_t> depth;
        TextureReadbackInfo color_info;
        TextureReadbackInfo depth_info;
        bool valid = false;
    };

    bool ReadTargets(IRenderTarget *target, Readback &out)
    {
        out = Readback();
        if (!ReadbackColorTarget(target, out.color, 0u, &out.color_info)
         || !ReadbackDepthTarget(target, out.depth, &out.depth_info))
            return false;
        out.valid = out.color_info.valid && out.depth_info.valid
                 && out.color_info.width == kSize && out.color_info.height == kSize
                 && out.depth_info.width == kSize && out.depth_info.height == kSize
                 && out.color_info.pixel_size >= 3u && out.depth_info.pixel_size >= 4u
                 && out.color.GetCount() >= out.color_info.row_pitch * kSize
                 && out.depth.GetCount() >= out.depth_info.row_pitch * kSize;
        return out.valid;
    }

    struct Rgb { float r = 0.0f, g = 0.0f, b = 0.0f; };

    Rgb PixelColor(const Readback &rb, const uint32_t x, const uint32_t y)
    {
        const uint8_t *p = rb.color.GetData() + size_t(y) * rb.color_info.row_pitch
                         + size_t(x) * rb.color_info.pixel_size;
        Rgb out;
        if (rb.color_info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            const uint32_t v = uint32_t(p[0]) | (uint32_t(p[1]) << 8)
                             | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
            out.r = float(v & 1023u) / 1023.0f;
            out.g = float((v >> 10u) & 1023u) / 1023.0f;
            out.b = float((v >> 20u) & 1023u) / 1023.0f;
            return out;
        }
        if (rb.color_info.format == VK_FORMAT_B8G8R8A8_UNORM || rb.color_info.format == VK_FORMAT_B8G8R8A8_SRGB)
        {
            out.b = float(p[0]) / 255.0f; out.g = float(p[1]) / 255.0f; out.r = float(p[2]) / 255.0f;
        }
        else if (rb.color_info.format == VK_FORMAT_R8G8B8A8_UNORM || rb.color_info.format == VK_FORMAT_R8G8B8A8_SRGB)
        {
            out.r = float(p[0]) / 255.0f; out.g = float(p[1]) / 255.0f; out.b = float(p[2]) / 255.0f;
        }
        return out;
    }

    void ConfigureCamera(CameraComponent *camera, IRenderTarget *target,
                         const glm::vec3 &position, const glm::vec3 &target_pos,
                         const glm::vec3 &up, const glm::vec3 &forward,
                         const glm::mat4 &projection)
    {
        const glm::vec3 right = glm::normalize(glm::cross(forward, up));
        camera->control_mode = CameraControlMode::Free;
        camera->custom_matrices = true;
        camera->position = math::Vector3f(position.x, position.y, position.z);
        camera->forward = math::Vector3f(forward.x, forward.y, forward.z);
        camera->right = math::Vector3f(right.x, right.y, right.z);
        camera->world_up = math::Vector3f(up.x, up.y, up.z);
        camera->yaw = glm::degrees(std::atan2(forward.y, forward.x));
        camera->pitch = glm::degrees(std::asin(glm::clamp(forward.z, -1.0f, 1.0f)));
        camera->is_main_camera = true;
        camera->viewport_info = target->GetViewportInfo();
        camera->custom_view = math::LookAtMatrix(camera->position,
            math::Vector3f(target_pos.x, target_pos.y, target_pos.z), camera->world_up);
        camera->custom_projection = projection;
        camera->matrix_dirty = true;
    }

    bool BeginHostFrame(ECSContext *world)
    {
        GraphicsContext *gc = world ? world->Environment().GetGraphicsContext() : nullptr;
        return Check(gc && gc->BeginImpostorHostFrame() != 0u, "BeginImpostorHostFrame failed");
    }

    bool RenderAndRead(ECSContext *world, CameraComponent *camera, IRenderTarget *target, Readback &out)
    {
        TargetPassRequest req{};
        req.target = target;
        req.camera = camera;
        req.delta_time = 0.016f;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
        for (uint32_t frame = 0u; frame < 2u; ++frame)
        {
            camera->matrix_dirty = true;
            if (!BeginHostFrame(world) || !Check(world->RenderTo(req), "RenderTo failed"))
                return false;
        }
        return Check(ReadTargets(target, out), "color/depth readback failed");
    }

    bool RenderOnceAndRead(ECSContext *world, CameraComponent *camera, IRenderTarget *target, Readback &out)
    {
        TargetPassRequest req{};
        req.target = target;
        req.camera = camera;
        req.delta_time = 0.016f;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
        camera->matrix_dirty = true;
        if (!BeginHostFrame(world) || !Check(world->RenderTo(req), "RenderTo(once) failed"))
            return false;
        return Check(ReadTargets(target, out), "color/depth readback(once) failed");
    }

    bool RenderH2NoReadbackProbe(ECSContext *world, CameraComponent *camera,
                                 IRenderTarget *target, Device *device,
                                 const char *mode, const bool profiler_enabled)
    {
#if ULRE_ENABLE_PROFILING
        GpuQueryProfiler *profiler = GpuQueryProfiler::GetActive();
        hgl::render::vulkan::Queue *queue = target ? target->GetQueue() : nullptr;
        const bool profiler_was_enabled = profiler ? profiler->IsEnabled() : false;
        const hgl::profile::ProfilePolicy saved_profile_policy =
            hgl::profile::ProfileControl::Freeze();
        hgl::profile::ProfilePolicy probe_profile_policy;
        probe_profile_policy.level = hgl::profile::ProfileLevel::Benchmark;
        probe_profile_policy.budget.max_cpu_spans_per_frame = 256u;
        probe_profile_policy.budget.max_gpu_spans_per_frame = 64u;
        probe_profile_policy.budget.max_values_per_frame = 256u;
        probe_profile_policy.budget.max_pending_frames = 4u;
        probe_profile_policy.budget.max_history_frames = 8u;
        const bool profile_policy_set =
            hgl::profile::ProfileControl::SetPolicy(probe_profile_policy);
        if (profiler)
            profiler->SetEnabled(profiler_enabled);

        const uint64_t submits_before = queue ? queue->GetSubmitCount() : 0u;
        bool ok = true;
        for (uint32_t frame = 0u; frame < 4u && ok; ++frame)
        {
            TargetPassRequest req{};
            req.target = target;
            req.camera = camera;
            req.delta_time = 0.016f;
            req.use_target_clear = false;
            req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
            camera->matrix_dirty = true;
            ok = BeginHostFrame(world) && world->RenderTo(req);
        }

        if (device)
            ok = device->WaitIdle() && ok;
        const uint64_t submits_after = queue ? queue->GetSubmitCount() : 0u;

        if (profiler)
        {
            for (uint32_t i = 0u; i < GpuQueryProfiler::kMaxCollectAttempts; ++i)
                profiler->Collect();

            GpuQueryProfiler::FrameMetric metric{};
            const bool have_snapshot = profiler->GetLatestFrameSnapshot(metric);
            if (have_snapshot)
            {
                GLogInfo("[ImpostorGpuBatchGPU] I42-H2 probe mode=%s gpu_queries=%d "
                         "profile_policy=%d submit_delta=%llu snapshot=%s pass_count=%u "
                         "total_gpu_ms=%.3f partial=%d dropped_passes=%u history_count=%u",
                         mode, profiler_enabled ? 1 : 0,
                         profile_policy_set ? 1 : 0,
                         (unsigned long long)(submits_after - submits_before),
                         metric.pass_count == 0u ? "empty" : "available",
                         metric.pass_count, metric.total_gpu_ms,
                         metric.partial ? 1 : 0, metric.dropped_pass_count,
                         profiler->GetHistoryCount());
                for (uint32_t p = 0u; p < metric.pass_count; ++p)
                {
                    const GpuQueryProfiler::PassMetric &pass = metric.passes[p];
                    GLogInfo("[ImpostorGpuBatchGPU] I42-H2 probe mode=%s pass=%s gpu_ms=%.3f",
                             mode, pass.name.c_str(), pass.gpu_ms);
                }
            }
            else
            {
                GLogInfo("[ImpostorGpuBatchGPU] I42-H2 probe mode=%s gpu_queries=%d "
                         "profile_policy=%d submit_delta=%llu snapshot=unavailable history_count=%u "
                         "pending_logical_frame=%d",
                         mode, profiler_enabled ? 1 : 0,
                         profile_policy_set ? 1 : 0,
                         (unsigned long long)(submits_after - submits_before),
                         profiler->GetHistoryCount(),
                         profiler->HasPendingLogicalFrame() ? 1 : 0);
            }
            if (profiler_enabled)
            {
                ok = Check(profile_policy_set && have_snapshot &&
                           metric.pass_count > 0u && !metric.partial &&
                           metric.dropped_pass_count == 0u,
                           "I42-H2 GPU query probe requires a complete non-empty pass snapshot") && ok;
            }
            else if (have_snapshot && metric.pass_count != 0u)
            {
                ok = Check(false, "I42-H2 GPU query probe must not report passes while queries are disabled") && ok;
            }
            profiler->SetEnabled(profiler_was_enabled);
        }
        else
        {
            GLogInfo("[ImpostorGpuBatchGPU] I42-H2 probe mode=%s gpu_queries=0 "
                     "profile_policy=%d submit_delta=%llu snapshot=unavailable",
                     mode, profile_policy_set ? 1 : 0,
                     (unsigned long long)(submits_after - submits_before));
        }
        hgl::profile::ProfileControl::SetPolicy(saved_profile_policy);
        return ok;
#else
        (void)world;
        (void)camera;
        (void)target;
        (void)device;
        (void)mode;
        (void)profiler_enabled;
        GLogInfo("[ImpostorGpuBatchGPU] I42-H2 probe profiling_disabled");
        return true;
#endif
    }

    uint32_t CountLit(const Readback &rb)
    {
        uint32_t count = 0u;
        if (!rb.valid)
            return count;
        for (uint32_t y = 0u; y < kSize; ++y)
            for (uint32_t x = 0u; x < kSize; ++x)
            {
                const Rgb c = PixelColor(rb, x, y);
                if (c.r > 0.025f || c.g > 0.025f || c.b > 0.025f)
                    ++count;
            }
        return count;
    }

    void AddExpectedMissingIdeal(const scene::ModelBatchDecision &decision,
                                 const scene::impostor::ImpostorReadyBitmap &ready,
                                 scene::impostor::ImpostorDemandPacket &out)
    {
        const uint32_t count = (decision.flags >> scene::kModelBatchDecisionIdealCountShift)
                             & scene::kModelBatchDecisionIdealCountMask;
        const uint32_t layers[3] = {
            decision.reserved,
            decision.flags & scene::kModelBatchDecisionIdeaLayerMask,
            (decision.flags >> scene::kModelBatchDecisionIdeaLayer2Shift)
                & scene::kModelBatchDecisionIdeaLayerMask };
        for (uint32_t k = 0u; k < count && k < 3u; ++k)
        {
            const uint32_t layer = layers[k];
            if (layer >= scene::impostor::kImpostorDemandMaxLayers
             || ready.IsReady(layer))
                continue;
            const uint32_t mask = 1u << (layer & 31u);
            if ((out.words[layer >> 5u] & mask) == 0u)
            {
                out.words[layer >> 5u] |= mask;
                ++out.header.requested_count;
            }
        }
        out.header.flags =
            (scene::impostor::kImpostorDemandWireVersion
                << scene::impostor::kImpostorDemandWireVersionShift)
            | (out.header.requested_count > 0u
                ? scene::impostor::kImpostorDemandFlagRequested : 0u);
    }

    bool DemandWordsEqual(const scene::impostor::ImpostorDemandPacket &a,
                          const scene::impostor::ImpostorDemandPacket &b)
    {
        for (uint32_t w = 0u; w < scene::impostor::kImpostorDemandWordCount; ++w)
            if (a.words[w] != b.words[w])
                return false;
        return a.header.requested_count == b.header.requested_count
            && a.header.flags == b.header.flags;
    }

    uint32_t CountValidDepth(const Readback &rb)
    {
        uint32_t count = 0u;
        if (!rb.valid)
            return count;
        for (uint32_t y = 0u; y < kSize; ++y)
            for (uint32_t x = 0u; x < kSize; ++x)
            {
                const uint8_t *p = rb.depth.GetData() + size_t(y) * rb.depth_info.row_pitch
                                  + size_t(x) * rb.depth_info.pixel_size;
                float d = 0.0f;
                memcpy(&d, p, sizeof(float));
                if (d > 0.0f && d < 1.0f)
                    ++count;
            }
        return count;
    }

    bool RunH2GpuCapacityProbe(ECSContext *world, CameraComponent *camera, IRenderTarget *target,
                               Device *device, GPUInstancedModelBatchComponent *batch,
                               ModelBatchBuildSystem *batch_system, const EntityID batch_eid)
    {
        GPUCullSystem *cull = world ? world->GetSystem<GPUCullSystem>().get() : nullptr;
        if (!world || !camera || !target || !device || !batch || !batch_system
         || !batch_eid.IsValid() || !cull)
            return Check(false, "I42-H2 GPU capacity fixture unavailable");

        const uint32_t support_limit = scene::kModelBatchGpuDecisionCapacity;
        const uint32_t matrix_limit = scene::kModelExpansionBatchMatrixCapacity;
        const uint32_t capacity_limit = support_limit < matrix_limit ? support_limit : matrix_limit;
        const uint32_t buffer_count = capacity_limit + 1u;
        const VkDeviceSize capacity_bytes = VkDeviceSize(buffer_count) * sizeof(glm::mat4);
        ::hgl::render::vulkan::Buffer *capacity_matrices = device->CreateBuffer(
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
            capacity_bytes, capacity_bytes, BufferAllocPolicy::CPUVisible);
        if (!capacity_matrices)
            return Check(false, "I42-H2 GPU capacity matrix buffer creation failed");
#if ULRE_ENABLE_PROFILING
        GpuQueryProfiler *profiler = GpuQueryProfiler::GetActive();
        const bool profiler_was_enabled = profiler ? profiler->IsEnabled() : false;
        if (profiler)
            profiler->SetEnabled(false);
#endif

        bool mapped_ok = false;
        if (void *mapped = capacity_matrices->Map(0u, capacity_bytes))
        {
            glm::mat4 *dst = static_cast<glm::mat4 *>(mapped);
            const glm::mat4 identity(1.0f);
            for (uint32_t i = 0u; i < buffer_count; ++i)
                dst[i] = identity;
            capacity_matrices->Unmap();
            mapped_ok = true;
        }

        ::hgl::render::vulkan::Buffer *saved_matrices = batch->device_matrices;
        const uint32_t saved_count = batch->device_instance_count;
        bool ok = Check(mapped_ok, "I42-H2 GPU capacity matrix buffer map");
        if (ok)
        {
            const uint32_t counts[] = { 0u, 1u, 1024u, support_limit, support_limit + 1u };
            const char *names[] = { "zero", "one", "forest", "support_limit", "over_limit" };
            const uint32_t case_count = 5u;
            const uint32_t entity_index = static_cast<uint32_t>(batch_eid.index);
            for (uint32_t case_index = 0u; case_index < case_count && ok; ++case_index)
            {
                const uint32_t count = counts[case_index];
                const bool expect_supported = case_index >= 1u && case_index <= 3u;
                batch->device_matrices = capacity_matrices;
                batch->device_instance_count = count;

                Readback rb;
                const bool rendered = RenderAndRead(world, camera, target, rb);
                const ModelBatchUploadState state = batch_system->GetUploadState(batch_eid);
                const uint32_t models = batch_system->GetModelInstanceCount(batch_eid);
                const uint32_t impostors = batch_system->GetImpostorInstanceCount(batch_eid);
                const uint32_t fallback = batch_system->GetFallbackInstanceCount(batch_eid);
                const ModelBatchOutputUsage usage = cull->GetModelBatchOutputUsage(0u);
                ModelBatchOutputReservation reservation{};
                const bool have_reservation = cull->GetModelBatchGpuReservation(
                    0u, entity_index, reservation);
                scene::ModelBatchExtensionDesc ext{};
                const bool have_ext = cull->GetModelBatchExtension(
                    0u, entity_index, ext);
                const bool ext_valid = have_ext
                    && (ext.version_flags & scene::kModelBatchExtensionFlagValid) != 0u;
                const uint32_t lit = CountLit(rb);
                const uint32_t depth = CountValidDepth(rb);
                GLogInfo("[ImpostorGpuBatchGPU] I42-H2 capacity case=%s count=%u rendered=%d "
                         "state=%u models=%u impostors=%u fallback=%u usage_rows=%llu "
                         "decision_rows=%llu proxy_rows=%llu segments=%u lit=%u depth=%u "
                         "reservation=%d res_rows=%u res_segments=%u res_per_segment=%u ext_valid=%d",
                         names[case_index], count, rendered ? 1 : 0,
                         static_cast<uint32_t>(state), models, impostors, fallback,
                         (unsigned long long)usage.instance_rows,
                         (unsigned long long)usage.decision_rows,
                         (unsigned long long)usage.proxy_rows, usage.segments, lit, depth,
                         have_reservation ? 1 : 0, reservation.proxy_row_count,
                         reservation.segment_count, reservation.rows_per_segment,
                         ext_valid ? 1 : 0);

                if (expect_supported)
                {
                    ok = Check(rendered && lit > 0u && depth > 0u
                            && state == ModelBatchUploadState::BorrowedExternal
                            && models == count && fallback == 0u && impostors == 0u
                            && usage.instance_rows == count
                            && usage.decision_rows == count
                            && usage.proxy_rows == count
                            && usage.segments == 1u
                            && have_reservation
                            && reservation.result == ModelBatchReserveResult::Ok
                            && reservation.proxy_row_count == count
                            && reservation.segment_count == 1u
                            && reservation.rows_per_segment == count
                            && ext_valid,
                               "I42-H2 GPU capacity supports the default output boundary") && ok;
                }
                else if (count == 0u)
                {
                    ok = Check(rendered && lit == 0u && depth == 0u
                            && state == ModelBatchUploadState::Empty
                            && models == 0u && fallback == 0u && impostors == 0u
                            && usage.instance_rows == 0u && usage.decision_rows == 0u
                            && usage.proxy_rows == 0u && usage.segments == 0u
                            && !have_reservation && !ext_valid,
                               "I42-H2 GPU capacity reports empty zero-instance path") && ok;
                }
                else
                {
                    ok = Check(rendered && lit == 0u && depth == 0u
                            && state == ModelBatchUploadState::CapacityExceeded
                            && models == 0u && impostors == 0u && fallback == count
                            && usage.instance_rows == 0u && usage.decision_rows == 0u
                            && usage.proxy_rows == 0u && usage.segments == 0u
                            && !have_reservation && !ext_valid,
                               "I42-H2 GPU capacity rejects over-limit without partial reservation") && ok;
                }
            }
        }

        batch->device_matrices = saved_matrices;
        batch->device_instance_count = saved_count;
        if (saved_matrices && saved_count > 0u)
        {
            Readback restored_rb;
            ok = RenderAndRead(world, camera, target, restored_rb) && ok;
        }
        const bool idle_ok = device->WaitIdle();
        ok = Check(idle_ok, "I42-H2 GPU capacity buffer drain") && ok;
        BufferLifecycleAccess::Destroy(capacity_matrices);
#if ULRE_ENABLE_PROFILING
        if (profiler)
            profiler->SetEnabled(profiler_was_enabled);
#endif
        return ok;
    }

    bool RunH2DiagnosticsAbProbe(ECSContext *world, CameraComponent *camera,
                                 IRenderTarget *target, Device *device)
    {
#if ULRE_ENABLE_PROFILING
        if (!world || !camera || !target || !device)
            return Check(false, "I42-H2 diagnostics A/B fixture unavailable");
        GpuQueryProfiler *profiler = GpuQueryProfiler::GetActive();
        hgl::render::vulkan::Queue *queue = target ? target->GetQueue() : nullptr;
        if (!profiler || !queue)
            return Check(false, "I42-H2 diagnostics A/B profiler or queue unavailable");

        const bool saved_profiler_enabled = profiler->IsEnabled();
        const hgl::profile::ProfilePolicy saved_policy = hgl::profile::ProfileControl::Freeze();
        hgl::profile::ProfilePolicy policy;
        policy.level = hgl::profile::ProfileLevel::Benchmark;
        policy.budget.max_cpu_spans_per_frame = 256u;
        policy.budget.max_gpu_spans_per_frame = 64u;
        policy.budget.max_values_per_frame = 256u;
        policy.budget.max_pending_frames = 4u;
        policy.budget.max_history_frames = 8u;
        bool ok = Check(hgl::profile::ProfileControl::SetPolicy(policy),
                        "I42-H2 diagnostics A/B profiling policy install failed");

        constexpr uint32_t kWarmupFrames = 2u;
        constexpr uint32_t kMeasuredFrames = 4u;
        constexpr uint32_t kSegmentCount = 8u;
        const bool arm_enabled[kSegmentCount] = { false, true, true, false, false, true, true, false };
        uint64_t arm_cpu_sum[2] = { 0u, 0u };
        uint64_t arm_cpu_min[2] = { UINT64_MAX, UINT64_MAX };
        uint64_t arm_cpu_max[2] = { 0u, 0u };
        uint32_t arm_frames[2] = { 0u, 0u };
        uint64_t arm_submit_delta[2] = { 0u, 0u };
        double arm_gpu_sum[2] = { 0.0, 0.0 };
        uint32_t arm_gpu_metric_frames[2] = { 0u, 0u };
        uint32_t arm_gpu_pass_frames[2] = { 0u, 0u };

        for (uint32_t segment = 0u; segment < kSegmentCount && ok; ++segment)
        {
            const bool enabled = arm_enabled[segment];
            const uint32_t arm = enabled ? 1u : 0u;
            profiler->SetEnabled(enabled);
            bool segment_ok = true;
            for (uint32_t warmup = 0u; warmup < kWarmupFrames && segment_ok; ++warmup)
            {
                TargetPassRequest req{};
                req.target = target;
                req.camera = camera;
                req.delta_time = 0.016f;
                req.use_target_clear = false;
                req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
                camera->matrix_dirty = true;
                segment_ok = BeginHostFrame(world) && world->RenderTo(req);
            }
            if (segment_ok)
                segment_ok = device->WaitIdle();
            if (segment_ok)
            {
                for (uint32_t i = 0u; i < GpuQueryProfiler::kMaxCollectAttempts; ++i)
                    profiler->Collect();
            }
            ok = Check(segment_ok, "I42-H2 diagnostics A/B warmup or drain failed") && ok;
            if (!segment_ok)
                break;

            uint64_t cpu_samples[kMeasuredFrames] = {};
            hgl::profile::FrameKey frame_keys[kMeasuredFrames] = {};
            uint32_t measured_count = 0u;
            const uint64_t submits_before = queue->GetSubmitCount();
            for (uint32_t frame = 0u; frame < kMeasuredFrames && segment_ok; ++frame)
            {
                TargetPassRequest req{};
                req.target = target;
                req.camera = camera;
                req.delta_time = 0.016f;
                req.use_target_clear = false;
                req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
                camera->matrix_dirty = true;
                const uint64_t start_us = GetUptimeUs();
                const bool frame_ok = BeginHostFrame(world) && world->RenderTo(req);
                const uint64_t end_us = GetUptimeUs();
                if (!frame_ok)
                {
                    segment_ok = false;
                    break;
                }
                cpu_samples[measured_count] = end_us >= start_us ? end_us - start_us : 0u;
                const hgl::profile::ProfileFrameStore &store = world->Runner().GetProfileFrameStore();
                hgl::profile::FrameSnapshot snapshot{};
                if (store.HistoryCount() <= 0
                 || !store.GetHistorySnapshot(store.HistoryCount() - 1, snapshot)
                 || !snapshot.key.IsValid())
                {
                    segment_ok = false;
                    break;
                }
                frame_keys[measured_count] = snapshot.key;
                ++measured_count;
            }
            const uint64_t submits_after = queue->GetSubmitCount();
            const uint64_t submit_delta = submits_after >= submits_before ? submits_after - submits_before : 0u;
            if (segment_ok)
                segment_ok = device->WaitIdle();
            if (segment_ok)
            {
                for (uint32_t i = 0u; i < GpuQueryProfiler::kMaxCollectAttempts; ++i)
                    profiler->Collect();
            }

            uint64_t seg_cpu_sum = 0u;
            uint64_t seg_cpu_min = UINT64_MAX;
            uint64_t seg_cpu_max = 0u;
            uint32_t seg_metric_frames = 0u;
            uint32_t seg_pass_frames = 0u;
            double seg_gpu_sum = 0.0;
            for (uint32_t frame = 0u; frame < measured_count; ++frame)
            {
                const uint64_t us = cpu_samples[frame];
                seg_cpu_sum += us;
                if (us < seg_cpu_min)
                    seg_cpu_min = us;
                if (us > seg_cpu_max)
                    seg_cpu_max = us;

                GpuQueryProfiler::FrameMetric metric{};
                const bool have_metric = profiler->GetFrameByKey(
                    frame_keys[frame].session, frame_keys[frame].frame, metric);
                if (have_metric)
                {
                    ++seg_metric_frames;
                    if (metric.pass_count > 0u)
                    {
                        ++seg_pass_frames;
                        seg_gpu_sum += metric.total_gpu_ms;
                    }
                    if (enabled)
                        segment_ok = Check(metric.pass_count > 0u && !metric.partial
                                        && metric.dropped_pass_count == 0u,
                                           "I42-H2 diagnostics A/B on arm requires complete GPU pass metrics") && segment_ok;
                    else
                        segment_ok = Check(metric.pass_count == 0u,
                                           "I42-H2 diagnostics A/B off arm must not record GPU passes") && segment_ok;
                }
                else if (enabled)
                {
                    segment_ok = Check(false,
                                       "I42-H2 diagnostics A/B on arm is missing collected GPU frame metrics") && segment_ok;
                }
            }
            if (measured_count != kMeasuredFrames)
                segment_ok = Check(false, "I42-H2 diagnostics A/B did not complete measured frames") && segment_ok;
            if (!segment_ok)
                ok = false;

            const double seg_cpu_avg_ms = measured_count > 0u
                ? (double(seg_cpu_sum) / double(measured_count)) / 1000.0 : 0.0;
            const double seg_cpu_min_ms = measured_count > 0u ? double(seg_cpu_min) / 1000.0 : 0.0;
            const double seg_cpu_max_ms = measured_count > 0u ? double(seg_cpu_max) / 1000.0 : 0.0;
            const double seg_gpu_avg_ms = seg_pass_frames > 0u ? seg_gpu_sum / double(seg_pass_frames) : 0.0;
            GLogInfo("[ImpostorGpuBatchGPU] I42-H2 diag-ab segment=%u arm=%s profile_policy=1 "
                     "profile_level=Benchmark cpu_spans=256 gpu_spans=64 pending=4 history=8 "
                     "gpu_queries=%d warmup_frames=%u measured_frames=%u submit_delta=%llu "
                     "cpu_ms_avg=%.3f cpu_ms_min=%.3f cpu_ms_max=%.3f gpu_metric_frames=%u "
                     "gpu_pass_frames=%u gpu_ms_avg=%.4f",
                     segment, enabled ? "diagnostics_on" : "diagnostics_off",
                     enabled ? 1 : 0, kWarmupFrames, measured_count,
                     (unsigned long long)submit_delta, seg_cpu_avg_ms, seg_cpu_min_ms,
                     seg_cpu_max_ms, seg_metric_frames, seg_pass_frames, seg_gpu_avg_ms);

            arm_cpu_sum[arm] += seg_cpu_sum;
            if (seg_cpu_min < arm_cpu_min[arm])
                arm_cpu_min[arm] = seg_cpu_min;
            if (seg_cpu_max > arm_cpu_max[arm])
                arm_cpu_max[arm] = seg_cpu_max;
            arm_frames[arm] += measured_count;
            arm_submit_delta[arm] += submit_delta;
            arm_gpu_sum[arm] += seg_gpu_sum;
            arm_gpu_metric_frames[arm] += seg_metric_frames;
            arm_gpu_pass_frames[arm] += seg_pass_frames;
        }

        for (uint32_t arm = 0u; arm < 2u; ++arm)
        {
            const bool enabled = arm == 1u;
            const double arm_cpu_avg_ms = arm_frames[arm] > 0u
                ? (double(arm_cpu_sum[arm]) / double(arm_frames[arm])) / 1000.0 : 0.0;
            const double arm_cpu_min_ms = arm_frames[arm] > 0u && arm_cpu_min[arm] != UINT64_MAX
                ? double(arm_cpu_min[arm]) / 1000.0 : 0.0;
            const double arm_cpu_max_ms = double(arm_cpu_max[arm]) / 1000.0;
            const double arm_gpu_avg_ms = arm_gpu_pass_frames[arm] > 0u
                ? arm_gpu_sum[arm] / double(arm_gpu_pass_frames[arm]) : 0.0;
            GLogInfo("[ImpostorGpuBatchGPU] I42-H2 diag-ab-summary arm=%s profile_policy=1 "
                     "profile_level=Benchmark cpu_spans=256 gpu_spans=64 pending=4 history=8 "
                     "gpu_queries=%d segments=%u frames=%u submit_delta=%llu cpu_ms_avg=%.3f "
                     "cpu_ms_min=%.3f cpu_ms_max=%.3f gpu_metric_frames=%u gpu_pass_frames=%u "
                     "gpu_ms_avg=%.4f",
                     enabled ? "diagnostics_on" : "diagnostics_off", enabled ? 1 : 0,
                     kSegmentCount / 2u, arm_frames[arm],
                     (unsigned long long)arm_submit_delta[arm], arm_cpu_avg_ms,
                     arm_cpu_min_ms, arm_cpu_max_ms, arm_gpu_metric_frames[arm],
                     arm_gpu_pass_frames[arm], arm_gpu_avg_ms);
        }
        ok = Check(arm_frames[0] > 0u && arm_frames[1] > 0u
                && arm_gpu_pass_frames[1] > 0u,
                   "I42-H2 diagnostics A/B has both arms and GPU pass timing") && ok;
        profiler->SetEnabled(saved_profiler_enabled);
        hgl::profile::ProfileControl::SetPolicy(saved_policy);
        return ok;
#else
        (void)world;
        (void)camera;
        (void)target;
        (void)device;
        GLogInfo("[ImpostorGpuBatchGPU] I42-H2 diag-ab profiling_disabled");
        return true;
#endif
    }

    bool RunH2NormalPathAudit(ECSContext *world, CameraComponent *camera, IRenderTarget *target,
                              Device *device)
    {
        if (!world || !camera || !target || !device)
            return Check(false, "I42-H2 normal path audit fixture unavailable");
        hgl::render::vulkan::Queue *queue = target->GetQueue();
        bool ok = Check(queue != nullptr, "I42-H2 normal path audit queue unavailable");
#if ULRE_ENABLE_PROFILING
        GpuQueryProfiler *profiler = GpuQueryProfiler::GetActive();
        const bool saved_profiler_enabled = profiler ? profiler->IsEnabled() : false;
        const hgl::profile::ProfilePolicy saved_policy =
            hgl::profile::ProfileControl::Freeze();
        if (profiler)
            profiler->SetEnabled(false);
        ok = Check(hgl::profile::ProfileControl::SetPolicy(hgl::profile::ProfilePolicy{}),
                   "I42-H2 normal path audit could not install profiling Off policy") && ok;
#endif

        constexpr uint32_t kWarmupFrames = 2u;
        constexpr uint32_t kMeasuredFrames = 4u;
        auto render_once = [&]() -> bool
        {
            TargetPassRequest req{};
            req.target = target;
            req.camera = camera;
            req.delta_time = 0.016f;
            req.use_target_clear = false;
            req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
            camera->matrix_dirty = true;
            return BeginHostFrame(world) && world->RenderTo(req);
        };

        for (uint32_t warmup = 0u; warmup < kWarmupFrames && ok; ++warmup)
            ok = Check(render_once(), "I42-H2 normal path audit warmup render failed") && ok;
        if (ok)
            ok = Check(device->WaitIdle(), "I42-H2 normal path audit warmup drain failed") && ok;

        const uint64_t submits_before = queue ? queue->GetSubmitCount() : 0u;
        uint32_t measured_frames = 0u;
        uint32_t vram_readback_sum = 0u;
        uint32_t vram_readback_max = 0u;
        for (uint32_t frame = 0u; frame < kMeasuredFrames && ok; ++frame)
        {
            ok = Check(render_once(), "I42-H2 normal path audit measured render failed") && ok;
            if (!ok)
                break;
            ++measured_frames;
            const uint32_t vram_readback = world->Runner().FrameCache().vram_readback_count;
            vram_readback_sum += vram_readback;
            if (vram_readback > vram_readback_max)
                vram_readback_max = vram_readback;
        }
        const uint64_t submits_after = queue ? queue->GetSubmitCount() : 0u;
        const uint64_t submit_delta = submits_after >= submits_before ? submits_after - submits_before : 0u;
        const uint32_t readback_retire = device->GetReadbackRetirementCount();
        const uint32_t demand_selected = world->GetSystem<GPUCullSystem>()
            ? world->GetSystem<GPUCullSystem>()->GetModelBatchDemandSelectedCount(0u) : 0u;
        GLogInfo("[ImpostorGpuBatchGPU] I42-H2 normal-path-audit frames=%u warmup=%u "
                 "profile_policy=0 gpu_queries=0 submit_delta=%llu vram_readback_sum=%u "
                 "vram_readback_max=%u readback_retire=%u demand_selected=%u "
                 "full_row_readback_api_called=0",
                 measured_frames, kWarmupFrames, (unsigned long long)submit_delta,
                 vram_readback_sum, vram_readback_max, readback_retire, demand_selected);

        ok = Check(measured_frames == kMeasuredFrames && submit_delta == kMeasuredFrames,
                   "I42-H2 normal path audit measured frames advance submission without readback") && ok;
        const bool idle_ok = device->WaitIdle();
        ok = Check(idle_ok, "I42-H2 normal path audit drain failed") && ok;
#if ULRE_ENABLE_PROFILING
        if (profiler)
            profiler->SetEnabled(saved_profiler_enabled);
        hgl::profile::ProfileControl::SetPolicy(saved_policy);
#endif
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorGpuBatchGPU"));
    AppFramework app(OS_TEXT("TestImpostorGpuBatchGPU"));
    if (!app.Init(kSize, kSize))
    {
        const bool env_unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning("[ImpostorGpuBatchGPU] no graphics session/Vulkan device; %s",
                    env_unavailable ? "skipping" : "init failed");
        (void)app.Close();
        return env_unavailable ? 77 : 1;
    }

    bool ok = true;
    GraphicsContext *graphics = app.GetECSContext()
        ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    ok = Check(graphics != nullptr, "graphics context unavailable") && ok;
#if ULRE_ENABLE_PROFILING
    // Normal test frames run with profiling policy Off; keep timestamp queries off too so
    // they cannot populate unsealed query slots before the H2 bounded probes.
    if (GpuQueryProfiler *profiler = GpuQueryProfiler::GetActive())
        profiler->SetEnabled(false);
#endif

    OffscreenWorldDesc desc;
    desc.width = kSize;
    desc.height = kSize;
    desc.name = "ImpostorGpuBatchProbe";
    desc.resource_prefix = "ImpostorGpuBatchProbe";
    desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    AutoDelete<OffscreenWorld> host2;
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "offscreen world creation failed") && ok;

    ECSContext *world = host ? host->GetWorld() : nullptr;
    IRenderTarget *target = host ? host->GetRenderTarget() : nullptr;
    ::hgl::render::vulkan::Buffer *external_matrices = nullptr;
    BufferHandle managed_matrix_handle;
    if (ok && world && target)
    {
        EnsureCoreEcsSystems(world, target);
        Entity *camera_entity = world->CreateEntity<Entity>("ImpostorGpuBatchCamera");
        CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        InstanceRenderPipeline *pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        LightSystem *light = world->GetSystem<LightSystem>().get();
        auto *ssbo_registry = graphics->GetGlobalSSBOBufferRegistry();
        const mtl::MaterialRecipe *loaded_recipe = graphics->FindOrLoadMaterialRecipe("DualWorldShadows.Lit");
        Geometry *model_geo = CreateModelQuadMesh(app, graphics, "GpuBatchQuad");
        ok = Check(camera && pipeline && light && ssbo_registry && loaded_recipe && model_geo,
                   "GPU batch baseline fixture missing") && ok;
        if (ok)
        {
            mtl::MaterialRecipe std_recipe = *loaded_recipe;
            scene::GlobalSSBODataAccessor pbr_accessor = ssbo_registry->GetAccessor<scene::ssbo::PBRSurfaceRow>();
            scene::ssbo::PBRSurfaceRow pbr{};
            pbr.base_color = Color4f(1.0f, 1.0f, 1.0f, 1.0f);
            pbr.roughness = 0.85f;
            pbr.fresnel = 0.04f;
            ok = Check(pbr_accessor && pbr_accessor.Write(pbr), "material row write") && ok;

            Entity *proto = world->CreateEntity<Entity>("GpuBatchProto");
            PrimitiveAsset asset(model_geo, &std_recipe, ::hgl::render::PrimitiveType::Triangles);
            ecs::GeometryData *gd = proto ? world->GetOrCreateGeometryData(proto) : nullptr;
            MaterialData *md = proto ? world->RenderData().GetOrCreateMaterialData(proto) : nullptr;
            ok = Check(proto && asset.IsValid() && gd && md, "prototype entity missing") && ok;
            if (ok)
            {
                gd->SetPrimitiveAsset(&asset);
                MaterialData::MaterialDataAuthoringResource rr = pbr_accessor.GetGlobalSSBOBinding();
                ok = Check(md->SetDataResource(rr), "prototype material binding") && ok;
                ok = Check(IsValidTransformID(world->Spatial().CreateTransform(proto->GetEntityID(), Mobility::Static)),
                           "prototype transform") && ok;
            }
            if (auto *env = graphics->GetEnvironmentManager())
                env->SetAmbientProvider(::hgl::render::kEnvProfileDefault, "ambient_light_none");
            const scene::LightRow *current = light->GetMainLight();
            scene::LightRow row = current ? *current : scene::LightRow{};
            row.flags |= scene::kLightFlagEnabled;
            row.direction_intensity = math::Vector4f(1.0f, 0.0f, 0.0f, 1.4f);
            row.color_angle = math::Vector4f(1.0f, 1.0f, 1.0f, 8.0f);
            light->SetMainLight(row);

            // B4 contract: structural edits advance topology generation; pure
            // matrix content updates keep it stable.
            {
                GPUInstancedModelBatchComponent topology_probe;
                const uint64_t g0 = topology_probe.topology_generation;
                topology_probe.AddMatrix(glm::mat4(1.0f), 11u);
                const uint64_t g1 = topology_probe.topology_generation;
                topology_probe.SetMatrixAt(0u, glm::translate(glm::mat4(1.0f), glm::vec3(1.0f, 0.0f, 0.0f)));
                const uint64_t g2 = topology_probe.topology_generation;
                topology_probe.SetInstanceId(0u, 22u);
                const uint64_t g3 = topology_probe.topology_generation;
                topology_probe.RemoveMatrixAt(0u);
                const uint64_t g4 = topology_probe.topology_generation;
                topology_probe.ClearMatrices();
                const uint64_t g5 = topology_probe.topology_generation;
                ok = Check(g1 > g0 && g2 == g1 && g3 > g2 && g4 > g3 && g5 > g4,
                           "topology generation tracks structural edits only") && ok;
            }

            const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 120.0f);
            ConfigureCamera(camera, target, glm::vec3(20.0f, 0.0f, 0.0f), glm::vec3(0.0f),
                            glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(-1.0f, 0.0f, 0.0f), projection);
            Readback single_rb;
            ok = ok && RenderAndRead(world, camera, target, single_rb);
            const uint32_t single_pixels = CountLit(single_rb);
            GPUModelRefComponent *proto_ref = proto ? proto->GetComponent<GPUModelRefComponent>() : nullptr;
            GLogInfo("[ImpostorGpuBatchGPU] proto ready template=%u single_pixels=%u depth_pixels=%u rb_valid=%d",
                     proto_ref ? proto_ref->GetTemplateID() : 0u, single_pixels, CountValidDepth(single_rb),
                     single_rb.valid ? 1 : 0);
            ok = Check(proto_ref && proto_ref->GetTemplateID() != 0u && single_pixels > 64u,
                       "prototype template renders") && ok;
            if (ok && proto_ref)
            {
                const uint32_t template_id = proto_ref->GetTemplateID();
                world->Spatial().SetEntityVisible(proto->GetEntityID(), false);

                const glm::mat4 matrices[2] = {
                    glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, -2.2f, 0.0f)),
                    glm::translate(glm::mat4(1.0f), glm::vec3(0.0f,  2.2f, 0.0f)),
                };
                const VkDeviceSize bytes = sizeof(matrices);
                ::hgl::render::vulkan::Device *device = app.GetDevice();
                external_matrices = device ? device->CreateBuffer(
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                    bytes, bytes, BufferAllocPolicy::CPUVisible) : nullptr;
                ok = Check(external_matrices != nullptr, "external matrix buffer creation") && ok;
                BufferManager *buffer_manager = graphics->GetBufferManager();
                const ::hgl::render::vulkan::GpuSubmissionToken producer_token = (target && target->HasValidQueueSubmission())
                    ? target->GetLastQueueSubmission() : ::hgl::render::vulkan::GpuSubmissionToken{};
                if (external_matrices)
                {
                    void *mapped = external_matrices->Map(0u, bytes);
                    ok = Check(mapped != nullptr, "external matrix map") && ok;
                    if (mapped)
                    {
                        memcpy(mapped, matrices, sizeof(matrices));
                        external_matrices->Unmap();
                    }
                }
                if (buffer_manager && producer_token.IsValid())
                {
                    managed_matrix_handle = buffer_manager->CreateDeviceBuffer(
                        ::hgl::render::vulkan::ObjectNameBuilder("ImpostorGpuBatch.ManagedMatrices"),
                        ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress,
                        bytes, matrices, ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
                }

                Entity *batch_entity = world->CreateEntity<Entity>("GpuBatchEntity");
                GPUInstancedModelBatchComponent *batch = batch_entity
                    ? batch_entity->AddComponent<GPUInstancedModelBatchComponent>() : nullptr;
                ok = Check(batch != nullptr, "batch component mount") && ok;
                if (batch)
                {
                    batch->template_id = template_id;
                    if (const MaterialRuntimeSlot *slot =
                            world->RenderData().GetMaterialRuntimeSlot(proto->GetEntityID()))
                        batch->material_runtime_row = slot->row;
                    batch->device_matrices = external_matrices;
                    batch->device_instance_count = 2u;
                    ok = Check(IsValidTransformID(
                        world->Spatial().CreateTransform(batch_entity->GetEntityID(), Mobility::Static)),
                        "batch entity transform") && ok;
                }

                ModelBatchBuildSystem *batch_system = world->GetSystem<ModelBatchBuildSystem>().get();
                const EntityID batch_eid = batch_entity ? batch_entity->GetEntityID() : EntityID{};
                Readback external_rb;
                ok = ok && RenderAndRead(world, camera, target, external_rb);
                const uint32_t external_pixels = CountLit(external_rb);
                const uint32_t external_depth = CountValidDepth(external_rb);
                ok = Check(batch && batch_system
                        && batch_system->GetUploadState(batch_eid) == ModelBatchUploadState::BorrowedExternal
                        && external_pixels > single_pixels * 3u / 2u
                        && external_pixels < single_pixels * 5u / 2u
                        && external_depth > 64u,
                           "external GPU-authoritative matrices render two real models") && ok;
                if (ok)
                {
                    Device *probe_device = app.GetDevice();
                    ok = RenderH2NoReadbackProbe(world, camera, target, probe_device,
                                                 "gpu_queries_off", false) && ok;
                    ok = RenderH2NoReadbackProbe(world, camera, target, probe_device,
                                                 "gpu_queries_on", true) && ok;
                    if (ok && batch && batch_system)
                        ok = RunH2GpuCapacityProbe(world, camera, target, probe_device,
                                                   batch, batch_system, batch_eid) && ok;
                    if (ok)
                        ok = RunH2DiagnosticsAbProbe(world, camera, target, probe_device) && ok;
                    if (ok)
                        ok = RunH2NormalPathAudit(world, camera, target, probe_device) && ok;
                }
                if (!ok)
                    GLogError("[ImpostorGpuBatchGPU] external pixels=%u single=%u depth=%u",
                              external_pixels, single_pixels, external_depth);

                if (auto *cull = world->GetSystem<GPUCullSystem>().get())
                {
                    const uint32_t slot = world->Runner().GetFrameIndex() % GPUCullSystem::kCullSubmissionSlots;
                    const uint64_t arena_p0 = cull->GetModelExpansionArenaAddress(slot, 0u);
                    const uint64_t arena_p1 = cull->GetModelExpansionArenaAddress(slot, 1u);
                    GLogInfo("[ImpostorGpuBatchGPU] arena pass0=0x%llx pass1=0x%llx stride=%u",
                             (unsigned long long)arena_p0, (unsigned long long)arena_p1,
                             GPUCullSystem::GetExpansionArenaPassStrideValue());
                    ok = Check(arena_p0 != 0u && arena_p1 != 0u
                            && arena_p1 == arena_p0 + GPUCullSystem::GetExpansionArenaPassStrideValue(),
                               "model expansion arena has independent per-pass slices") && ok;
                    scene::ModelBatchExtensionDesc ext{};
                    const bool ext_ok = cull->GetModelBatchExtension(
                        0u, static_cast<uint32_t>(batch_eid.index), ext);
                    const uint32_t offset = ext_ok ? static_cast<uint32_t>(ext.reserved) : 0u;
                    scene::ModelBatchDecision decision{};
                    const bool read_ok = ext_ok && cull->ReadbackModelBatchDecision(
                        slot, 0u, offset, decision);
                    GLogInfo("[ImpostorGpuBatchGPU] classify ext=%d valid=%u off=%u read=%d state=%u reason=%u weight=%u",
                             ext_ok ? 1 : 0, (ext.version_flags >> 16) & 1u, offset,
                             read_ok ? 1 : 0, decision.state, decision.reason, decision.weight_q9);
                    ok = Check(read_ok
                            && (((ext.version_flags >> 16) & 1u) != 0u)
                            && decision.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                            && decision.weight_q9 == 511u,
                               "GPU classify writes a Model decision for the in-view external batch") && ok;

                    // C4: the same frame clears the shadow pass region independently.
                    scene::ModelBatchDecision pass1_decision{};
                    const bool pass1_ok = cull->ReadbackModelBatchDecision(
                        slot, 1u, offset, pass1_decision);
                    scene::ModelBatchExtensionDesc shadow_ext{};
                    const bool shadow_ext_ok = cull->GetModelBatchExtension(
                        1u, static_cast<uint32_t>(batch_eid.index), shadow_ext);
                    ok = Check(pass1_ok && pass1_decision.weight_q9 == 0u
                            && decision.weight_q9 == 511u
                            && (!shadow_ext_ok
                                || ((shadow_ext.version_flags >> 16) & 1u) == 0u),
                               "pass-local clear isolates main and shadow decision regions") && ok;
                }

                // D0c3: non-zero local bounds exercise the real frustum branches
                // through the template row read by ModelBatchBuildSystem.
                if (ssbo_registry && batch && template_id != 0u)
                {
                    const auto *orig_tpl = ssbo_registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
                        scene::GlobalSSBOType::ModelTemplatePool, template_id);
                    ok = Check(orig_tpl != nullptr, "template row readable for bounds test") && ok;
                    if (orig_tpl)
                    {
                        const scene::ssbo::ModelTemplateRow orig_copy = *orig_tpl;
                        scene::ssbo::ModelTemplateRow tpl = orig_copy;
                        tpl.local_bound_center_radius = math::Vector4f(0.0f, 0.0f, 0.0f, 1.0f);
                        tpl.local_bound_extents = math::Vector4f(0.01f, 1.0f, 1.0f, 0.0f);
                        ok = Check(ssbo_registry->Write(
                            scene::GlobalSSBOType::ModelTemplatePool, template_id, tpl),
                                   "template bounds write (in view)") && ok;
                        Readback in_rb;
                        ok = ok && RenderAndRead(world, camera, target, in_rb);
                        if (auto *cull = world->GetSystem<GPUCullSystem>().get())
                        {
                            const uint32_t slot = world->Runner().GetFrameIndex() % GPUCullSystem::kCullSubmissionSlots;
                            scene::ModelBatchExtensionDesc ext{};
                            cull->GetModelBatchExtension(0u, static_cast<uint32_t>(batch_eid.index), ext);
                            const uint32_t off = static_cast<uint32_t>(ext.reserved);
                            scene::ModelBatchDecision dec{};
                            const bool read_ok = cull->ReadbackModelBatchDecision(slot, 0u, off, dec);
                            GLogInfo("[ImpostorGpuBatchGPU] bounds in-view pixels=%u valid=%u state=%u reason=%u weight=%u",
                                     CountLit(in_rb), (ext.version_flags >> 16) & 1u,
                                     dec.state, dec.reason, dec.weight_q9);
                            ok = Check(CountLit(in_rb) > 64u
                                    && ((ext.version_flags >> 16) & 1u) != 0u
                                    && read_ok
                                    && dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                    && dec.reason == 0u && dec.weight_q9 == 511u,
                                       "in-view non-zero bounds classify as Model(reason=0)") && ok;

                            // D1: per-instance matrix transform classifies each slot independently.
                            if (external_matrices && ext.reserved == 0u)
                            {
                                glm::mat4 moved[2] = {
                                    matrices[0],
                                    glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 1000.0f, 0.0f))
                                };
                                if (void *mapped = external_matrices->Map(0u, bytes))
                                {
                                    memcpy(mapped, moved, bytes);
                                    external_matrices->Unmap();
                                }
                                Readback moved_rb;
                                ok = ok && RenderAndRead(world, camera, target, moved_rb);
                                scene::ModelBatchDecision dec0{};
                                scene::ModelBatchDecision dec1{};
                                const bool r0 = cull->ReadbackModelBatchDecision(slot, 0u, off, dec0);
                                const bool r1 = cull->ReadbackModelBatchDecision(slot, 0u, off + 1u, dec1);
                                GLogInfo("[ImpostorGpuBatchGPU] per-instance matrix dec0(state=%u,reason=%u) dec1(state=%u,reason=%u)",
                                         dec0.state, dec0.reason, dec1.state, dec1.reason);
                                ok = Check(r0 && r1
                                        && dec0.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                        && dec0.reason == 0u
                                        && dec1.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Hidden)
                                        && dec1.reason == 1u,
                                           "classifier transforms per-instance matrices for visibility") && ok;

                                moved[1] = glm::mat4(glm::vec4(NAN, 0.0f, 0.0f, 0.0f),
                                                     glm::vec4(0.0f, 1.0f, 0.0f, 0.0f),
                                                     glm::vec4(0.0f, 0.0f, 1.0f, 0.0f),
                                                     glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
                                if (void *mapped = external_matrices->Map(0u, bytes))
                                {
                                    memcpy(mapped, moved, bytes);
                                    external_matrices->Unmap();
                                }
                                Readback nan_rb;
                                ok = ok && RenderAndRead(world, camera, target, nan_rb);
                                scene::ModelBatchDecision nan_dec{};
                                const bool nan_ok = cull->ReadbackModelBatchDecision(slot, 0u, off + 1u, nan_dec);
                                GLogInfo("[ImpostorGpuBatchGPU] non-finite matrix state=%u reason=%u",
                                         nan_dec.state, nan_dec.reason);
                                ok = Check(nan_ok
                                        && nan_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                        && nan_dec.reason == 3u,
                                           "non-finite matrix keeps the model conservatively") && ok;

                                if (void *mapped = external_matrices->Map(0u, bytes))
                                {
                                    memcpy(mapped, matrices, bytes);
                                    external_matrices->Unmap();
                                }
                            }

                            tpl.local_bound_center_radius = math::Vector4f(1000.0f, 0.0f, 0.0f, 1.0f);
                            tpl.local_bound_extents = math::Vector4f(1.0f, 1.0f, 1.0f, 0.0f);
                            ok = Check(ssbo_registry->Write(
                                scene::GlobalSSBOType::ModelTemplatePool, template_id, tpl),
                                       "template bounds write (out of view)") && ok;
                            Readback out_rb;
                            ok = ok && RenderAndRead(world, camera, target, out_rb);
                            cull->GetModelBatchExtension(0u, static_cast<uint32_t>(batch_eid.index), ext);
                            const uint32_t out_off = static_cast<uint32_t>(ext.reserved);
                            scene::ModelBatchDecision out_dec{};
                            const bool out_ok = cull->ReadbackModelBatchDecision(slot, 0u, out_off, out_dec);
                            GLogInfo("[ImpostorGpuBatchGPU] bounds out-of-view pixels=%u state=%u reason=%u weight=%u",
                                     CountLit(out_rb), out_dec.state, out_dec.reason, out_dec.weight_q9);
                            ok = Check(out_ok
                                    && out_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Hidden)
                                    && out_dec.reason == 1u && out_dec.weight_q9 == 511u
                                    && CountLit(out_rb) == 0u,
                                       "out-of-view non-zero bounds classify as Hidden(reason=1)") && ok;
                        }
                        ok = Check(ssbo_registry->Write(
                            scene::GlobalSSBOType::ModelTemplatePool, template_id, orig_copy),
                                   "restore template bounds") && ok;
                    }
                }

                // D2: screen ratio, enter/exit hysteresis and crossfade quantization.
                if (ssbo_registry && batch && template_id != 0u && external_matrices)
                {
                    const auto *orig_tpl2 = ssbo_registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
                        scene::GlobalSSBOType::ModelTemplatePool, template_id);
                    GPUCullSystem *cull = world->GetSystem<GPUCullSystem>().get();
                    ModelBatchBuildSystem *mbs = world->GetSystem<ModelBatchBuildSystem>().get();
                    ok = Check(orig_tpl2 != nullptr && cull && mbs, "d2 fixture") && ok;
                    if (orig_tpl2 && cull && mbs)
                    {
                        const scene::ssbo::ModelTemplateRow orig_copy2 = *orig_tpl2;
                        scene::ssbo::ModelTemplateRow tpl = orig_copy2;
                        tpl.local_bound_center_radius = math::Vector4f(0.0f, 0.0f, 0.0f, 1.7f);
                        tpl.local_bound_extents = math::Vector4f(1.0f, 1.0f, 1.0f, 0.0f);
                        ok = Check(ssbo_registry->Write(
                            scene::GlobalSSBOType::ModelTemplatePool, template_id, tpl),
                                   "d2 template bounds write") && ok;

                        auto set_matrices = [&](const glm::mat4 &ma, const glm::mat4 &mb)
                        {
                            const glm::mat4 mm[2] = { ma, mb };
                            if (void *mapped = external_matrices->Map(0u, bytes))
                            {
                                memcpy(mapped, mm, bytes);
                                external_matrices->Unmap();
                            }
                        };
                        const uint32_t slot = world->Runner().GetFrameIndex() % GPUCullSystem::kCullSubmissionSlots;
                        auto read_dec = [&](const uint32_t inst, scene::ModelBatchExtensionDesc &ext,
                                            scene::ModelBatchDecision &dec) -> bool
                        {
                            cull->GetModelBatchExtension(0u, static_cast<uint32_t>(batch_eid.index), ext);
                            return cull->ReadbackModelBatchDecision(slot, 0u,
                                static_cast<uint32_t>(ext.reserved) + inst, dec);
                        };

                        batch->enable_dither_crossfade = true;
                        set_matrices(glm::translate(glm::mat4(1.0f), glm::vec3(12.0f, 0.0f, 0.0f)),
                                     glm::translate(glm::mat4(1.0f), glm::vec3(-20.0f, 0.0f, 0.0f)));
                        Readback d2_nearfar_rb;
                        ok = ok && RenderAndRead(world, camera, target, d2_nearfar_rb);
                        scene::ModelBatchExtensionDesc d2_ext{};
                        scene::ModelBatchDecision d2_near{};
                        scene::ModelBatchDecision d2_far{};
                        const bool d2_r0 = read_dec(0u, d2_ext, d2_near);
                        const bool d2_r1 = read_dec(1u, d2_ext, d2_far);
                        GLogInfo("[ImpostorGpuBatchGPU] d2 near(state=%u,w=%u,ratio=%.3f) far(state=%u,w=%u,ratio=%.3f)",
                                 d2_near.state, d2_near.weight_q9, d2_near.screen_ratio,
                                 d2_far.state, d2_far.weight_q9, d2_far.screen_ratio);
                        ok = Check(d2_r0 && d2_r1
                                && d2_near.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                && d2_near.reason == 0u && d2_near.weight_q9 == 511u
                                && d2_near.screen_ratio > 0.14f
                                && d2_far.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor)
                                && d2_far.reason == 0u && d2_far.weight_q9 == 1u
                                && d2_far.screen_ratio < 0.10f,
                                   "crossfade mode classifies near Model and far Impostor") && ok;

                        set_matrices(glm::translate(glm::mat4(1.0f), glm::vec3(12.0f, 0.0f, 0.0f)),
                                     glm::mat4(1.0f));
                        Readback d2_band_rb;
                        ok = ok && RenderAndRead(world, camera, target, d2_band_rb);
                        scene::ModelBatchDecision d2_band{};
                        const bool d2_r2 = read_dec(1u, d2_ext, d2_band);
                        GLogInfo("[ImpostorGpuBatchGPU] d2 band(state=%u,w=%u,ratio=%.3f)",
                                 d2_band.state, d2_band.weight_q9, d2_band.screen_ratio);
                        ok = Check(d2_r2
                                && d2_band.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Crossfade)
                                && d2_band.reason == 0u
                                && d2_band.screen_ratio > 0.10f && d2_band.screen_ratio < 0.14f
                                && d2_band.weight_q9 > 1u && d2_band.weight_q9 < 511u,
                                   "crossfade band yields bidirectional Crossfade weight") && ok;

                        // Hysteresis with crossfade disabled.
                        batch->enable_dither_crossfade = false;
                        const glm::mat4 near_m = glm::translate(glm::mat4(1.0f), glm::vec3(12.0f, 0.0f, 0.0f));
                        const glm::mat4 band_m = glm::mat4(1.0f);
                        const glm::mat4 far_m = glm::translate(glm::mat4(1.0f), glm::vec3(-20.0f, 0.0f, 0.0f));
                        const uint32_t expect_states[5] = {
                            static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor),
                            static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor),
                            static_cast<uint32_t>(scene::ModelBatchDecisionState::Model),
                            static_cast<uint32_t>(scene::ModelBatchDecisionState::Model),
                            static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor)
                        };
                        const glm::mat4 seq[5] = { far_m, band_m, near_m, band_m, far_m };
                        for (uint32_t s = 0; s < 5u && ok; ++s)
                        {
                            set_matrices(near_m, seq[s]);
                            Readback hyst_rb;
                            ok = ok && RenderAndRead(world, camera, target, hyst_rb);
                            scene::ModelBatchDecision hdec{};
                            const bool hr = read_dec(1u, d2_ext, hdec);
                            ok = Check(hr && hdec.state == expect_states[s]
                                    && hdec.reason == 0u
                                    && hdec.weight_q9 == (expect_states[s] ==
                                        static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor) ? 1u : 511u),
                                       "enter/exit hysteresis keeps state across band") && ok;
                            if (!hr || hdec.state != expect_states[s])
                                GLogInfo("[ImpostorGpuBatchGPU] d2 hysteresis step=%u got state=%u ratio=%.3f",
                                         s, hdec.state, hdec.screen_ratio);
                        }

                        // D5: exact threshold equality. Cold enter uses <= and
                        // warm exit uses strict <, matching CPU hysteresis.
                        {
                            const float saved_enter = batch->lod_enter_screen_ratio;
                            const float saved_exit = batch->lod_exit_screen_ratio;
                            const uint64_t saved_topology = batch->topology_generation;
                            batch->enable_dither_crossfade = false;
                            batch->topology_generation = saved_topology + 1u;
                            batch->lod_enter_screen_ratio = d2_far.screen_ratio;
                            batch->lod_exit_screen_ratio = d2_far.screen_ratio;
                            set_matrices(near_m, far_m);
                            Readback eq_enter_rb;
                            ok = ok && RenderOnceAndRead(world, camera, target, eq_enter_rb);
                            scene::ModelBatchDecision eq_enter_dec{};
                            const bool eq_enter_read = read_dec(1u, d2_ext, eq_enter_dec);
                            Readback eq_exit_rb;
                            ok = ok && RenderOnceAndRead(world, camera, target, eq_exit_rb);
                            scene::ModelBatchDecision eq_exit_dec{};
                            const bool eq_exit_read = read_dec(1u, d2_ext, eq_exit_dec);
                            GLogInfo("[ImpostorGpuBatchGPU] d5 threshold enter(state=%u ratio=%.5f) exit(state=%u ratio=%.5f)",
                                     eq_enter_dec.state, eq_enter_dec.screen_ratio,
                                     eq_exit_dec.state, eq_exit_dec.screen_ratio);
                            ok = Check(eq_enter_read && eq_exit_read
                                    && eq_enter_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor)
                                    && eq_exit_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model),
                                       "D5 exact enter/exit threshold equality matches CPU hysteresis") && ok;
                            batch->lod_enter_screen_ratio = saved_enter;
                            batch->lod_exit_screen_ratio = saved_exit;
                            batch->topology_generation = saved_topology;
                        }

                        batch->enable_dither_crossfade = false;
                        set_matrices(matrices[0], matrices[1]);
                        ok = Check(ssbo_registry->Write(
                            scene::GlobalSSBOType::ModelTemplatePool, template_id, orig_copy2),
                                   "d2 restore template bounds") && ok;
                    }
                }

                if (batch && batch_system)
                {
                    // Baseline observation: moving only the carrier entity away from the
                    // instances does not suppress the visible per-instance matrices in this
                    // external-matrix path. Record the actual pixel result rather than assuming
                    // a single-template early rejection.
                    TransformAccessor carrier = world->Spatial().GetTransformByEntity(batch_eid);
                    if (carrier.IsValid())
                    {
                        carrier.SetLocalPosition(math::Vector3f(200.0f, 0.0f, 0.0f));
                        Readback carrier_out_rb;
                        ok = ok && RenderAndRead(world, camera, target, carrier_out_rb);
                        const uint32_t carrier_out_pixels = CountLit(carrier_out_rb);
                        GLogInfo("[ImpostorGpuBatchGPU] carrier-out/mm-in pixels=%u expected=%u",
                                 carrier_out_pixels, external_pixels);
                        ok = Check(carrier_out_pixels == external_pixels,
                                   "moving carrier away does not cull in-view instance matrices") && ok;

                        carrier.SetLocalPosition(math::Vector3f(0.0f));
                        Readback carrier_back_rb;
                        ok = ok && RenderAndRead(world, camera, target, carrier_back_rb);
                        ok = Check(CountLit(carrier_back_rb) == external_pixels,
                                   "carrier origin restores external batch") && ok;
                    }

                    // Baseline defect: the external-matrix branch returns before Impostor LOD,
                    // so an unavailable asset still presents only real models.
                    batch->impostor_asset_uri = "missing://gpu-batch-baseline";
                    Readback missing_rb;
                    ok = ok && RenderAndRead(world, camera, target, missing_rb);
                    const uint32_t missing_pixels = CountLit(missing_rb);
                    GLogInfo("[ImpostorGpuBatchGPU] missing external state=%u pixels=%u (baseline bypasses LOD)",
                             static_cast<uint32_t>(batch_system->GetUploadState(batch_eid)), missing_pixels);
                    ok = Check(missing_pixels == external_pixels
                            && batch_system->GetUploadState(batch_eid) == ModelBatchUploadState::BorrowedExternal,
                               "baseline records external matrices bypassing asset LOD state") && ok;
                    batch->impostor_asset_uri.Clear();

                    // B1/B2 contract: explicit managed source with a valid producer
                    // completion token, mutually exclusive with raw/cpu inputs.
                    GPUModelBatchMatrixSource valid_source;
                    valid_source.buffer = managed_matrix_handle;
                    valid_source.byte_offset = 0u;
                    valid_source.instance_count = 2u;
                    valid_source.layout_version = kGPUModelBatchMatrixLayoutRowMajor4x4;
                    valid_source.topology_generation = 1u;
                    valid_source.lease_id = 1u;
                    valid_source.lease_generation = 1u;
                    valid_source.producer_completion = producer_token;
                    ok = Check(managed_matrix_handle.IsValid() && valid_source.IsDeclared()
                            && valid_source.IsLayoutSupported(),
                               "managed matrix source fixture") && ok;
                    if (managed_matrix_handle.IsValid())
                    {
                        batch->device_matrices = nullptr;
                        batch->device_instance_count = 0u;
                        batch->device_source = valid_source;
                        Readback managed_rb;
                        ok = ok && RenderAndRead(world, camera, target, managed_rb);
                        ok = Check(CountLit(managed_rb) == external_pixels
                                && batch_system->GetUploadState(batch_eid) == ModelBatchUploadState::BorrowedExternal,
                               "explicit managed source renders with offset/range contract") && ok;

                        GPUModelBatchMatrixSource bad = valid_source;
                        bad.layout_version = kGPUModelBatchMatrixLayoutRowMajor4x4 + 1u;
                        batch->device_source = bad;
                        Readback bad_rb;
                        ok = ok && RenderAndRead(world, camera, target, bad_rb);
                        ok = Check(CountLit(bad_rb) == 0u
                                && batch_system->GetUploadState(batch_eid) == ModelBatchUploadState::InvalidDeviceBuffer,
                               "unsupported layout version rejects explicit source") && ok;

                        bad = valid_source;
                        bad.byte_offset = 8u;
                        batch->device_source = bad;
                        ok = ok && RenderAndRead(world, camera, target, bad_rb);
                        ok = Check(CountLit(bad_rb) == 0u
                                && batch_system->GetUploadState(batch_eid) == ModelBatchUploadState::InvalidDeviceBuffer,
                               "unaligned explicit source rejected") && ok;

                        bad = valid_source;
                        bad.instance_count = 3u;
                        batch->device_source = bad;
                        ok = ok && RenderAndRead(world, camera, target, bad_rb);
                        ok = Check(CountLit(bad_rb) == 0u
                                && batch_system->GetUploadState(batch_eid) == ModelBatchUploadState::InvalidDeviceBuffer,
                               "short managed buffer rejected by byte range") && ok;

                        bad = valid_source;
                        bad.producer_completion = ::hgl::render::vulkan::GpuSubmissionToken{};
                        batch->device_source = bad;
                        ok = ok && RenderAndRead(world, camera, target, bad_rb);
                        ok = Check(CountLit(bad_rb) == 0u
                                && batch_system->GetUploadState(batch_eid) == ModelBatchUploadState::InvalidDeviceBuffer,
                               "source without producer completion rejected") && ok;

                        batch->device_source = valid_source;
                        batch->device_matrices = external_matrices;
                        batch->device_instance_count = 2u;
                        ok = ok && RenderAndRead(world, camera, target, bad_rb);
                        ok = Check(CountLit(bad_rb) == 0u
                                && batch_system->GetUploadState(batch_eid) == ModelBatchUploadState::InvalidDeviceBuffer,
                               "explicit and legacy GPU sources conflict") && ok;

                        batch->device_source = valid_source;
                        batch->device_matrices = nullptr;
                        batch->device_instance_count = 0u;
                        TargetPassRequest release_req{};
                        release_req.target = target;
                        release_req.camera = camera;
                        release_req.delta_time = 0.016f;
                        release_req.use_target_clear = false;
                        release_req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
                        camera->matrix_dirty = true;
                        const bool submitted = BeginHostFrame(world) && world->RenderTo(release_req);
                        const BufferReleaseStatus release_status = submitted
                            ? buffer_manager->ReleaseDeviceBuffer(managed_matrix_handle)
                            : BufferReleaseStatus::Failed;
                        GLogInfo("[ImpostorGpuBatchGPU] managed buffer immediate release status=%u submitted=%d",
                                 static_cast<uint32_t>(release_status), submitted ? 1 : 0);
                        ok = Check(submitted && release_status != BufferReleaseStatus::Failed,
                                   "managed source release accepted after use-set registration") && ok;
                        managed_matrix_handle = BufferHandle{};

                        batch->device_source = GPUModelBatchMatrixSource{};
                        batch->device_matrices = external_matrices;
                        batch->device_instance_count = 2u;
                    }

                    batch->device_instance_count = 0u;
                    Readback disabled_rb;
                    ok = ok && RenderAndRead(world, camera, target, disabled_rb);
                    ok = Check(CountLit(disabled_rb) == 0u
                            && batch_system->GetUploadState(batch_eid) == ModelBatchUploadState::Empty,
                               "disabled external batch leaves no model pixels") && ok;
                    uint64_t disabled_result_generation = 0u;
                    if (auto *cull = world->GetSystem<GPUCullSystem>().get())
                    {
                        const uint32_t slot = world->Runner().GetFrameIndex() % GPUCullSystem::kCullSubmissionSlots;
                        scene::ModelBatchExtensionDesc disabled_ext{};
                        const bool ext_ok = cull->GetModelBatchExtension(
                            0u, static_cast<uint32_t>(batch_eid.index), disabled_ext);
                        const uint32_t clear_offset = static_cast<uint32_t>(disabled_ext.reserved);
                        scene::ModelBatchDecision cleared{};
                        const bool cleared_ok = ext_ok && cull->ReadbackModelBatchDecision(
                            slot, 0u, clear_offset, cleared);
                        VkDrawMeshTasksIndirectCommandEXT cleared_cmd{};
                        const bool cleared_cmd_ok = cull->ReadbackModelBatchIndirectCommand(
                            slot, 0u, 0u, cleared_cmd);
                        uint32_t cleared_count = UINT32_MAX;
                        uint32_t cleared_overflow = UINT32_MAX;
                        const bool cleared_counter_ok = cull->ReadbackModelBatchCounter(
                            slot, 0u, 0u, cleared_count, cleared_overflow);
                        scene::ModelBatchObservationRecord cleared_obs{};
                        const bool cleared_obs_ok = cull->ReadbackModelBatchObservation(
                            slot, clear_offset, cleared_obs);
                        GPUCullSystem::ModelBatchObservationLease cleared_lease{};
                        const bool cleared_lease_ok = cull->GetModelBatchObservationLease(
                            0u, static_cast<uint32_t>(batch_eid.index), cleared_lease);
                        GPUCullSystem::ModelBatchResultInfo empty_result{};
                        const bool empty_result_ok = cull->GetModelBatchResultInfo(slot, 0u, empty_result);
                        disabled_result_generation = empty_result.generation;
                        ok = Check(ext_ok
                                && (((disabled_ext.version_flags >> 16) & 1u) == 0u)
                                && cleared_ok && cleared.weight_q9 == 0u && cleared.state == 0u
                                && cleared_cmd_ok && cleared_cmd.groupCountX == 0u
                                && cleared_cmd.groupCountY == 0u && cleared_cmd.groupCountZ == 0u
                                && cleared_counter_ok && cleared_count == 0u
                                && cleared_overflow == 0u
                                && cleared_obs_ok && cleared_obs.weight_q9 == 0u
                                && !cleared_lease_ok
                                && empty_result_ok && empty_result.valid && empty_result.empty
                                && empty_result.request_count == 0u && empty_result.generation != 0u
                                && !empty_result.Consumable(),
                                   "disabling a batch publishes a verifiable empty result and blocks stale outputs") && ok;
                    }

                    batch->device_matrices = nullptr;
                    Readback unbound_rb;
                    ok = ok && RenderAndRead(world, camera, target, unbound_rb);
                    ok = Check(CountLit(unbound_rb) == 0u
                            && batch_system->GetUploadState(batch_eid) == ModelBatchUploadState::Empty,
                               "unbound external batch leaves no model pixels") && ok;

                    batch->device_matrices = external_matrices;
                    batch->device_instance_count = 2u;
                    Readback rebound_rb;
                    ok = ok && RenderAndRead(world, camera, target, rebound_rb);
                    ok = Check(CountLit(rebound_rb) == external_pixels
                            && batch_system->GetUploadState(batch_eid) == ModelBatchUploadState::BorrowedExternal,
                               "rebinding same external source restores model batch") && ok;
                    if (auto *cull = world->GetSystem<GPUCullSystem>().get())
                    {
                        const uint32_t slot = world->Runner().GetFrameIndex() % GPUCullSystem::kCullSubmissionSlots;
                        GPUCullSystem::ModelBatchResultInfo rebound_result{};
                        ok = Check(cull->GetModelBatchResultInfo(slot, 0u, rebound_result)
                                && rebound_result.valid && rebound_result.Consumable()
                                && rebound_result.request_count != 0u
                                && rebound_result.generation > disabled_result_generation,
                                   "rebinding publishes a new consumable result generation") && ok;
                    }
                }
                GLogInfo("[ImpostorGpuBatchGPU] baseline single=%u external=%u depth=%u",
                         single_pixels, external_pixels, external_depth);

                // G1a: explicit source conflicts reject Impostor while preserving
                // the real CPU-authored model; auto mode without explicit sources is
                // reserved for G2 and still presents the real model in this step.
                if (batch && batch_system && template_id != 0u)
                {
                    Entity *source_probe_entity = world->CreateEntity<Entity>("GpuBatchSourceProbe");
                    GPUInstancedModelBatchComponent *source_probe = source_probe_entity
                        ? source_probe_entity->AddComponent<GPUInstancedModelBatchComponent>() : nullptr;
                    ok = Check(source_probe != nullptr, "source contract probe mount") && ok;
                    if (source_probe)
                    {
                        source_probe->template_id = template_id;
                        source_probe->material_runtime_row = batch->material_runtime_row;
                        source_probe->AddMatrix(glm::mat4(1.0f));
                        source_probe->impostor_source_mode = ModelBatchImpostorSourceMode::AutoGenerate;
                        source_probe->impostor_asset_uri = "missing://gpu-batch-source-conflict";
                        ok = Check(IsValidTransformID(world->Spatial().CreateTransform(
                            source_probe_entity->GetEntityID(), Mobility::Static)),
                            "source contract probe transform") && ok;
                        const EntityID source_probe_eid = source_probe_entity->GetEntityID();
                        batch->device_instance_count = 0u;
                        Readback conflict_rb;
                        ok = ok && RenderAndRead(world, camera, target, conflict_rb);
                        const uint32_t conflict_pixels = CountLit(conflict_rb);
                        GLogInfo("[ImpostorGpuBatchGPU] source conflict state=%u pixels=%u",
                                 static_cast<uint32_t>(batch_system->GetUploadState(source_probe_eid)),
                                 conflict_pixels);
                        ok = Check(conflict_pixels > 64u
                                && batch_system->GetUploadState(source_probe_eid)
                                   == ModelBatchUploadState::ImpostorSourceConflict,
                                   "explicit auto/URI conflict rejects Impostor and keeps model") && ok;

                        ModelBatchSourceGenerations source_gens =
                            batch_system->GetSourceGenerations(source_probe_eid);
                        ok = Check(source_gens.binding_generation == 0u
                                && source_gens.snapshot_generation == 0u,
                                   "conflicting source binding is inactive") && ok;

                        source_probe->impostor_asset_uri.Clear();
                        Readback auto_pending_rb;
                        ok = ok && RenderAndRead(world, camera, target, auto_pending_rb);
                        ok = Check(CountLit(auto_pending_rb) > 64u
                                && batch_system->GetUploadState(source_probe_eid)
                                   == ModelBatchUploadState::ImpostorGenerateSourceMissing,
                                   "auto source missing keeps real model and reports missing source") && ok;
                        source_gens = batch_system->GetSourceGenerations(source_probe_eid);
                        ok = Check(source_gens.binding_generation == 1u
                                && source_gens.snapshot_generation == 0u,
                                   "auto binding advances binding generation only") && ok;
                        scene::impostor::ImpostorAutoSourceInput auto_info{};
                        ok = Check(batch_system->GetAutoSourceInput(source_probe_eid, auto_info)
                                && auto_info.status == scene::impostor::ImpostorSourceInputStatus::SourceMissing
                                && !auto_info.source_prepared && !auto_info.IsReadyForClassification(),
                                   "auto input reports missing source") && ok;

                        source_probe->impostor_generate_model_uri = "model://gpu-batch-auto";
                        source_probe->impostor_generate_spec.name = "GpuBatchAuto";
                        Readback auto_no_bounds_rb;
                        ok = ok && RenderAndRead(world, camera, target, auto_no_bounds_rb);
                        ok = Check(CountLit(auto_no_bounds_rb) > 64u
                                && batch_system->GetUploadState(source_probe_eid)
                                   == ModelBatchUploadState::ImpostorGenerateBoundsUnavailable,
                                   "auto source without trusted bounds keeps real model") && ok;
                        source_gens = batch_system->GetSourceGenerations(source_probe_eid);
                        ok = Check(source_gens.binding_generation == 2u
                                && source_gens.snapshot_generation == 0u,
                                   "auto input identity change advances binding generation") && ok;
                        ok = Check(batch_system->GetAutoSourceInput(source_probe_eid, auto_info)
                                && auto_info.status
                                   == scene::impostor::ImpostorSourceInputStatus::BoundsUnavailable
                                && auto_info.source_prepared && auto_info.spec_valid
                                && !auto_info.bounds_trusted && !auto_info.IsReadyForClassification(),
                                   "auto input prepares source/spec but rejects missing bounds") && ok;

                        if (ssbo_registry && template_id != 0u)
                        {
                            const auto *probe_tpl = ssbo_registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
                                scene::GlobalSSBOType::ModelTemplatePool, template_id);
                            ok = Check(probe_tpl != nullptr, "template row readable for auto bounds probe") && ok;
                            if (probe_tpl)
                            {
                                const scene::ssbo::ModelTemplateRow probe_orig = *probe_tpl;
                                scene::ssbo::ModelTemplateRow probe_tpl = probe_orig;
                                probe_tpl.local_bound_center_radius = math::Vector4f(0.0f, 0.0f, 0.0f, 1.7f);
                                probe_tpl.local_bound_extents = math::Vector4f(1.0f, 1.0f, 1.0f, 0.0f);
                                ok = Check(ssbo_registry->Write(
                                    scene::GlobalSSBOType::ModelTemplatePool, template_id, probe_tpl),
                                           "template bounds write (auto source)") && ok;
                                Readback auto_ready_rb;
                                ok = ok && RenderAndRead(world, camera, target, auto_ready_rb);
                                ok = Check(CountLit(auto_ready_rb) > 64u
                                        && batch_system->GetUploadState(source_probe_eid)
                                           == ModelBatchUploadState::ImpostorAutoGenerationPending,
                                           "trusted bounds + valid spec prepare auto source") && ok;
                                ok = Check(batch_system->GetAutoSourceInput(source_probe_eid, auto_info)
                                        && auto_info.status
                                           == scene::impostor::ImpostorSourceInputStatus::Ok
                                        && auto_info.IsReadyForClassification()
                                        && auto_info.model_uri == "model://gpu-batch-auto"
                                        && auto_info.bounds.min.x == -1.0f
                                        && auto_info.bounds.max.y == 1.0f,
                                           "auto input exposes normalized spec and trusted bounds") && ok;
                                ok = Check(ssbo_registry->Write(
                                    scene::GlobalSSBOType::ModelTemplatePool, template_id, probe_orig),
                                           "template bounds restore (auto source)") && ok;
                            }
                        }

                        source_probe->impostor_source_mode = ModelBatchImpostorSourceMode::BakedAssetUri;
                        source_probe->impostor_asset_uri = "missing://gpu-batch-source-a";
                        Readback baked_a_rb;
                        ok = ok && RenderAndRead(world, camera, target, baked_a_rb);
                        source_gens = batch_system->GetSourceGenerations(source_probe_eid);
                        ok = Check(source_gens.binding_generation == 3u
                                && source_gens.snapshot_generation == 0u,
                                   "rebinding to baked URI advances binding generation") && ok;
                        source_probe->impostor_asset_uri = "missing://gpu-batch-source-b";
                        Readback baked_b_rb;
                        ok = ok && RenderAndRead(world, camera, target, baked_b_rb);
                        source_gens = batch_system->GetSourceGenerations(source_probe_eid);
                        ok = Check(source_gens.binding_generation == 4u
                                && source_gens.snapshot_generation == 0u,
                                   "same mode with different URI is a new binding") && ok;
                        source_probe->impostor_source_mode = ModelBatchImpostorSourceMode::Legacy;
                        source_probe->impostor_asset_uri.Clear();
                        Readback unbound_source_rb;
                        ok = ok && RenderAndRead(world, camera, target, unbound_source_rb);
                        source_gens = batch_system->GetSourceGenerations(source_probe_eid);
                        ok = Check(source_gens.binding_generation == 5u
                                && source_gens.snapshot_generation == 0u,
                                   "unbinding source advances binding generation") && ok;

                        source_probe->ClearMatrices();
                        batch->device_instance_count = 2u;
                        Readback restored_rb;
                        ok = ok && RenderAndRead(world, camera, target, restored_rb);
                        ok = Check(CountLit(restored_rb) == external_pixels
                                && batch_system->GetUploadState(batch_eid)
                                   == ModelBatchUploadState::BorrowedExternal,
                                   "restoring external batch after source contract probe") && ok;

                        // G2c: external auto source classifies cold-start with trusted
                        // bounds + zero ready bitmap, keeps Model(reason=5) until all
                        // layers are ready, then transitions to Impostor on the same
                        // GPU history/decision path. Production model drawing remains.
                        if (ssbo_registry && template_id != 0u)
                        {
                            const auto *auto_tpl = ssbo_registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
                                scene::GlobalSSBOType::ModelTemplatePool, template_id);
                            ok = Check(auto_tpl != nullptr, "template row readable for auto external probe") && ok;
                            if (auto_tpl)
                            {
                                const scene::ssbo::ModelTemplateRow auto_orig = *auto_tpl;
                                scene::ssbo::ModelTemplateRow auto_tpl_mod = auto_orig;
                                auto_tpl_mod.local_bound_center_radius = math::Vector4f(0.0f, 0.0f, 0.0f, 1.7f);
                                auto_tpl_mod.local_bound_extents = math::Vector4f(1.0f, 1.0f, 1.0f, 0.0f);
                                ok = Check(ssbo_registry->Write(
                                    scene::GlobalSSBOType::ModelTemplatePool, template_id, auto_tpl_mod),
                                           "template bounds write (auto external)") && ok;

                                const auto old_source_mode = batch->impostor_source_mode;
                                const float old_enter = batch->lod_enter_screen_ratio;
                                const float old_exit = batch->lod_exit_screen_ratio;
                                const AnsiString old_asset_uri = batch->impostor_asset_uri;
                                const AnsiString old_gen_uri = batch->impostor_generate_model_uri;
                                const scene::impostor::ImpostorGenerateSpec old_gen_spec =
                                    batch->impostor_generate_spec;
                                batch->impostor_source_mode = ModelBatchImpostorSourceMode::AutoGenerate;
                                batch->impostor_asset_uri.Clear();
                                batch->impostor_generate_model_uri = "model://gpu-batch-auto-external";
                                batch->impostor_generate_spec.name = "GpuBatchAutoExternal";
                                batch->lod_enter_screen_ratio = 0.5f;
                                batch->lod_exit_screen_ratio = 0.7f;

                                auto read_auto_decision = [&](scene::ModelBatchDecision &out_dec,
                                                              scene::ModelBatchExtensionDesc &out_ext) -> bool
                                {
                                    GPUCullSystem *probe_cull = world->GetSystem<GPUCullSystem>().get();
                                    if (!probe_cull)
                                        return false;
                                    const uint32_t pslot = world->Runner().GetFrameIndex()
                                        % GPUCullSystem::kCullSubmissionSlots;
                                    if (!probe_cull->GetModelBatchExtension(
                                            0u, static_cast<uint32_t>(batch_eid.index), out_ext))
                                        return false;
                                    return probe_cull->ReadbackModelBatchDecision(
                                        pslot, 0u, static_cast<uint32_t>(out_ext.reserved), out_dec);
                                };

                                Readback cold_auto_rb;
                                ok = ok && RenderAndRead(world, camera, target, cold_auto_rb);
                                scene::ModelBatchDecision cold_dec{};
                                scene::ModelBatchExtensionDesc cold_ext{};
                                const bool cold_read = read_auto_decision(cold_dec, cold_ext);
                                GLogInfo("[ImpostorGpuBatchGPU] g2c cold valid=%u state=%u reason=%u weight=%u pixels=%u",
                                         (cold_ext.version_flags >> 16) & 1u, cold_dec.state,
                                         cold_dec.reason, cold_dec.weight_q9, CountLit(cold_auto_rb));
                                ok = Check(cold_read
                                        && ((cold_ext.version_flags >> 16) & 1u) != 0u
                                        && cold_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                        && cold_dec.reason == 5u && cold_dec.weight_q9 == 511u
                                        && CountLit(cold_auto_rb) == external_pixels,
                                           "cold auto external keeps Model(reason=5) with zero ready bitmap") && ok;
                                {
                                    GPUCullSystem *g3_cull = world->GetSystem<GPUCullSystem>().get();
                                    scene::ModelBatchDecision cold_dec1{};
                                    const bool cold_read1 = g3_cull
                                        && g3_cull->ReadbackModelBatchDecision(
                                            world->Runner().GetFrameIndex() % GPUCullSystem::kCullSubmissionSlots,
                                            0u, static_cast<uint32_t>(cold_ext.reserved) + 1u, cold_dec1);
                                    scene::impostor::ImpostorReadyBitmap none_ready;
                                    scene::impostor::ImpostorDemandPacket expected{};
                                    AddExpectedMissingIdeal(cold_dec, none_ready, expected);
                                    AddExpectedMissingIdeal(cold_dec1, none_ready, expected);
                                    scene::impostor::ImpostorDemandPacket packet{};
                                    const uint32_t dslot = world->Runner().GetFrameIndex()
                                        % GPUCullSystem::kCullSubmissionSlots;
                                    const bool packet_read = g3_cull
                                        && g3_cull->GetModelBatchDemandSelectedCount(dslot) == 1u
                                        && g3_cull->ReadbackModelBatchDemandPacket(dslot, 0u, packet);
                                    GLogInfo("[ImpostorGpuBatchGPU] g3 cold packet read=%d req=%u/%u ticket=%llu domain=%llu topo=%llu bind=%llu seq=%llu words0=0x%x",
                                             packet_read ? 1 : 0, packet.header.requested_count,
                                             expected.header.requested_count,
                                             (unsigned long long)packet.header.subscription_ticket,
                                             (unsigned long long)packet.header.producer_domain,
                                             (unsigned long long)packet.header.topology_generation,
                                             (unsigned long long)packet.header.binding_generation,
                                             (unsigned long long)packet.header.sequence_generation,
                                             packet.words[0]);
                                    scene::impostor::ImpostorDemandSubscription cold_sub{};
                                    const bool cold_ticket_ok = g3_cull && packet.header.subscription_ticket != 0u
                                        && g3_cull->GetModelBatchDemandSubscription(
                                            packet.header.subscription_ticket, cold_sub);
                                    ok = Check(cold_read1 && packet_read && cold_ticket_ok
                                            && cold_sub.producer_domain == packet.header.producer_domain
                                            && cold_sub.source_id != 0u
                                            && cold_sub.view_identity == packet.header.view_identity
                                            && packet.header.topology_generation == batch->topology_generation
                                            && packet.header.binding_generation != 0u
                                            && packet.header.producer_domain != 0u
                                            && packet.header.view_identity != 0u
                                            && packet.header.sequence_generation != 0u
                                            && packet.header.layer_count > 0u
                                            && packet.header.layer_count <= scene::impostor::kImpostorDemandMaxLayers
                                            && expected.header.requested_count > 0u
                                            && DemandWordsEqual(packet, expected),
                                               "G3 cold all-missing bitmap requests ideal layers within one bounded ticket packet") && ok;

                                    uint32_t ring_slot = UINT32_MAX;
                                    uint32_t ring_count = 0u;
                                    const bool polled = g3_cull
                                        && g3_cull->PollModelBatchDemandFeedback(ring_slot, ring_count);
                                    scene::impostor::ImpostorDemandPacket ring_packet{};
                                    const bool ring_read = polled && ring_count == 1u
                                        && g3_cull->ReadModelBatchDemandFeedback(ring_slot, 0u, ring_packet);
                                    GLogInfo("[ImpostorGpuBatchGPU] c5c2 feedback polled=%d slot=%u count=%u seq=%llu req=%u",
                                             polled ? 1 : 0, ring_slot, ring_count,
                                             (unsigned long long)ring_packet.header.sequence_generation,
                                             ring_packet.header.requested_count);
                                    scene::impostor::ImpostorDemandConsumer consumer;
                                    scene::impostor::ImpostorDemandSubscription ring_sub{};
                                    ring_sub.producer_domain = ring_packet.header.producer_domain;
                                    ring_sub.subscription_ticket = ring_packet.header.subscription_ticket;
                                    ring_sub.source_id = cold_sub.source_id != 0u ? cold_sub.source_id : 1u;
                                    ring_sub.topology_generation = ring_packet.header.topology_generation;
                                    ring_sub.binding_generation = ring_packet.header.binding_generation;
                                    ring_sub.view_identity = ring_packet.header.view_identity;
                                    ring_sub.layer_count = ring_packet.header.layer_count;
                                    const bool consumer_ok = ring_read
                                        && consumer.RegisterSubscription(ring_sub)
                                        && consumer.ApplyRound(&ring_packet, ring_count);
                                    const scene::impostor::ImpostorDemandState *consumed = consumer_ok
                                        ? consumer.Find(ring_packet.header.producer_domain,
                                                        ring_packet.header.subscription_ticket) : nullptr;
                                    bool consumed_match = consumed != nullptr;
                                    if (consumed)
                                    {
                                        for (uint32_t w = 0u; w < scene::impostor::kImpostorDemandWordCount; ++w)
                                            if (consumed->words[w] != ring_packet.words[w])
                                                consumed_match = false;
                                    }
                                    ok = Check(ring_read
                                            && ring_packet.header.subscription_ticket == packet.header.subscription_ticket
                                            && ring_packet.header.producer_domain == packet.header.producer_domain
                                            && ring_packet.header.topology_generation == packet.header.topology_generation
                                            && ring_packet.header.binding_generation == packet.header.binding_generation
                                            && ring_packet.header.view_identity == packet.header.view_identity
                                            && ring_packet.header.sequence_generation != 0u
                                            && DemandWordsEqual(ring_packet, expected)
                                            && consumed_match
                                            && g3_cull->ReleaseModelBatchDemandFeedback(ring_slot)
                                            && !g3_cull->ReleaseModelBatchDemandFeedback(ring_slot),
                                               "C5c2/G4 completed feedback ring carries bounded demand into consumer") && ok;

                                    // C6b: fill all four ring slots without releasing; a busy ring must
                                    // skip only the feedback copy, never the GPU model/demand work.
                                    if (ring_read && g3_cull)
                                    {
                                        Readback ring_busy_rb;
                                        bool ring_frames_ok = true;
                                        for (uint32_t f = 0u; f < 4u; ++f)
                                            ring_frames_ok = RenderOnceAndRead(world, camera, target, ring_busy_rb)
                                                && ring_frames_ok;
                                        const uint32_t busy_dslot = world->Runner().GetFrameIndex()
                                            % GPUCullSystem::kCullSubmissionSlots;
                                        scene::ModelBatchDecision busy_dec{};
                                        scene::ModelBatchExtensionDesc busy_ext{};
                                        const bool busy_dec_ok = read_auto_decision(busy_dec, busy_ext);
                                        scene::impostor::ImpostorDemandPacket busy_packet{};
                                        const bool busy_demand_ok = g3_cull->GetModelBatchDemandSelectedCount(busy_dslot) == 1u
                                            && g3_cull->ReadbackModelBatchDemandPacket(busy_dslot, 0u, busy_packet)
                                            && busy_packet.header.sequence_generation > packet.header.sequence_generation
                                            && DemandWordsEqual(busy_packet, expected);
                                        bool all_slots_ready = true;
                                        uint32_t ready_mask = 0u;
                                        for (uint32_t k = 0u; k < 4u; ++k)
                                        {
                                            uint32_t slot = UINT32_MAX, count = 0u;
                                            if (!g3_cull->PollModelBatchDemandFeedback(slot, count)
                                             || slot >= 4u || count != 1u
                                             || (ready_mask & (1u << slot)) != 0u)
                                            {
                                                all_slots_ready = false;
                                                break;
                                            }
                                            ready_mask |= 1u << slot;
                                            if (!g3_cull->ReleaseModelBatchDemandFeedback(slot))
                                                all_slots_ready = false;
                                        }
                                        GLogInfo("[ImpostorGpuBatchGPU] c6b ring busy skip frames=%d demand=%d dec=%u mask=0x%x",
                                                 ring_frames_ok ? 1 : 0, busy_demand_ok ? 1 : 0,
                                                 busy_dec.state, ready_mask);
                                        ok = Check(ring_frames_ok && busy_demand_ok && busy_dec_ok
                                                && busy_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                                && busy_dec.reason == 5u
                                                && all_slots_ready && ready_mask == 0xFu
                                                && !g3_cull->PollModelBatchDemandFeedback(ring_slot, ring_count),
                                                   "C6b busy feedback ring skips copy without skipping model or demand") && ok;
                                        Readback ring_resume_rb;
                                        const bool ring_resume_frame = RenderAndRead(world, camera, target, ring_resume_rb);
                                        uint32_t resume_slot = UINT32_MAX, resume_count = 0u;
                                        const bool ring_resumed = ring_resume_frame && g3_cull
                                            && g3_cull->PollModelBatchDemandFeedback(resume_slot, resume_count)
                                            && resume_count == 1u
                                            && g3_cull->ReleaseModelBatchDemandFeedback(resume_slot);
                                        ok = Check(ring_resumed, "C6b released ring slots are reused after completion") && ok;
                                    }
                                }

                                scene::impostor::ImpostorGenerateSpec auto_spec =
                                    batch->impostor_generate_spec;
                                auto_spec.strategy = scene::impostor::ImpostorGenerationStrategy::OnDemand;
                                scene::impostor::ImpostorViewLayout auto_layout;
                                ok = Check(scene::impostor::BuildImpostorViewLayout(
                                    auto_spec.views, auto_layout), "auto layout builds") && ok;
                                ValueArray<scene::impostor::ImpostorViewState> partial_views;
                                const int auto_layer_count = auto_layout.views.GetCount();
                                for (int li = 0; li < auto_layer_count; ++li)
                                    partial_views.Add(li == auto_layer_count - 1
                                        ? scene::impostor::ImpostorViewState::Ready
                                        : scene::impostor::ImpostorViewState::Missing);
                                ok = Check(batch_system->PublishAutoSourceViews(
                                    batch_eid, auto_spec, auto_layout, partial_views.GetData(),
                                    static_cast<uint32_t>(partial_views.GetCount()), true),
                                           "partial auto ready publish") && ok;
                                Readback partial_auto_rb;
                                ok = ok && RenderAndRead(world, camera, target, partial_auto_rb);
                                scene::ModelBatchDecision partial_dec{};
                                scene::ModelBatchExtensionDesc partial_ext{};
                                const bool partial_read = read_auto_decision(partial_dec, partial_ext);
                                GLogInfo("[ImpostorGpuBatchGPU] g2c partial read=%d state=%u reason=%u weight=%u layer=%u",
                                         partial_read ? 1 : 0, partial_dec.state, partial_dec.reason,
                                         partial_dec.weight_q9, partial_dec.primary_layer);
                                ok = Check(partial_read
                                        && partial_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                        && partial_dec.reason == 5u && partial_dec.weight_q9 == 511u,
                                           "partial ready bitmap still keeps Model before all layers ready") && ok;

                                ok = Check(batch_system->PublishAutoSourceViews(
                                    batch_eid, auto_spec, auto_layout, nullptr, 0u, true),
                                           "full auto ready publish") && ok;
                                Readback ready_auto_rb;
                                ok = ok && RenderAndRead(world, camera, target, ready_auto_rb);
                                scene::ModelBatchDecision ready_dec{};
                                scene::ModelBatchExtensionDesc ready_ext{};
                                const bool ready_read = read_auto_decision(ready_dec, ready_ext);
                                GLogInfo("[ImpostorGpuBatchGPU] g2c ready state=%u reason=%u weight=%u pixels=%u",
                                         ready_dec.state, ready_dec.reason, ready_dec.weight_q9,
                                         CountLit(ready_auto_rb));
                                ok = Check(ready_read
                                        && ready_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor)
                                        && ready_dec.weight_q9 == 1u
                                        && CountLit(ready_auto_rb) == external_pixels,
                                           "all layers ready transitions auto external far instance to Impostor") && ok;
                                {
                                    GPUCullSystem *g3_full_cull = world->GetSystem<GPUCullSystem>().get();
                                    const uint32_t obs_slot = world->Runner().GetFrameIndex()
                                        % GPUCullSystem::kCullSubmissionSlots;
                                    scene::ModelBatchObservationRecord observation{};
                                    GPUCullSystem::ModelBatchObservationLease lease{};
                                    const bool obs_lease = g3_full_cull
                                        && g3_full_cull->GetModelBatchObservationLease(
                                            0u, static_cast<uint32_t>(batch_eid.index), lease);
                                    const bool obs_read = obs_lease
                                        && g3_full_cull->ReadbackModelBatchObservation(
                                            obs_slot, ready_ext.GetDecisionOffset(), observation);
                                    GLogInfo("[ImpostorGpuBatchGPU] f1 observation lease=%d read=%d intent=%u weight=%u flags=0x%x world=%llu observer=%llu epoch=%llu",
                                             obs_lease ? 1 : 0, obs_read ? 1 : 0,
                                             observation.intent, observation.weight_q9, observation.flags,
                                             (unsigned long long)lease.world_identity,
                                             (unsigned long long)lease.observer_identity,
                                             (unsigned long long)lease.outer_epoch);
                                    ok = Check(obs_lease && obs_read && lease.valid
                                            && lease.world_identity != 0u
                                            && lease.observer_identity != 0u
                                            && lease.logical_view_identity != 0u
                                            && lease.outer_epoch != 0u
                                            && lease.topology_generation == batch->topology_generation
                                            && lease.binding_generation != 0u
                                            && lease.source_generation != 0u
                                            && lease.draw_version != 0u
                                            && (observation.flags & scene::kModelBatchObservationFlagValid) != 0u
                                            && (observation.flags & scene::kModelBatchObservationFlagVisible) != 0u
                                            && observation.intent == static_cast<uint32_t>(
                                                scene::ModelBatchObservationIntent::Far)
                                            && observation.weight_q9 == 1u,
                                               "F1 shared observation record carries qualified outer identity and Far intent") && ok;

                                    // F1 offscreen caster: rotate the color view so the instance is
                                    // outside the color frustum but still in front. Color decision
                                    // becomes Hidden while observation intent stays valid/invisible.
                                    const float yaw = glm::radians(50.0f);
                                    const glm::vec3 off_forward(-std::cos(yaw), -std::sin(yaw), 0.0f);
                                    const glm::vec3 off_target = glm::vec3(20.0f, 0.0f, 0.0f)
                                        + off_forward * 10.0f;
                                    ConfigureCamera(camera, target, glm::vec3(20.0f, 0.0f, 0.0f),
                                        off_target, glm::vec3(0.0f, 0.0f, 1.0f), off_forward, projection);
                                    Readback offscreen_rb;
                                    const bool offscreen_frame = RenderOnceAndRead(world, camera, target, offscreen_rb);
                                    scene::ModelBatchDecision offscreen_dec{};
                                    const bool offscreen_dec_read = g3_full_cull
                                        && g3_full_cull->ReadbackModelBatchDecision(
                                            obs_slot, 0u, ready_ext.GetDecisionOffset(), offscreen_dec);
                                    scene::ModelBatchObservationRecord offscreen_obs{};
                                    const bool offscreen_obs_read = g3_full_cull
                                        && g3_full_cull->ReadbackModelBatchObservation(
                                            obs_slot, ready_ext.GetDecisionOffset(), offscreen_obs);
                                    GLogInfo("[ImpostorGpuBatchGPU] f1 offscreen frame=%d dec_state=%u dec_reason=%u obs_valid=%u obs_visible=%u intent=%u flags=0x%x",
                                             offscreen_frame ? 1 : 0, offscreen_dec.state, offscreen_dec.reason,
                                             (offscreen_obs.flags & scene::kModelBatchObservationFlagValid) ? 1u : 0u,
                                             (offscreen_obs.flags & scene::kModelBatchObservationFlagVisible) ? 1u : 0u,
                                             offscreen_obs.intent, offscreen_obs.flags);
                                    ok = Check(offscreen_frame && offscreen_dec_read && offscreen_obs_read
                                            && offscreen_dec.state == static_cast<uint32_t>(
                                                scene::ModelBatchDecisionState::Hidden)
                                            && (offscreen_obs.flags & scene::kModelBatchObservationFlagValid) != 0u
                                            && (offscreen_obs.flags & scene::kModelBatchObservationFlagVisible) == 0u
                                            && offscreen_obs.intent != static_cast<uint32_t>(
                                                scene::ModelBatchObservationIntent::Invalid),
                                               "F1 offscreen caster keeps valid observation intent while color visibility is Hidden") && ok;

                                    ConfigureCamera(camera, target, glm::vec3(20.0f, 0.0f, 0.0f),
                                        glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 1.0f),
                                        glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                                    Readback offscreen_restore_rb;
                                    const bool offscreen_restore = RenderAndRead(world, camera, target, offscreen_restore_rb);
                                    ok = Check(offscreen_restore && CountLit(offscreen_restore_rb) > 0u,
                                               "F1 offscreen probe restores color camera") && ok;

                                    // F2a: independent diagnostic slices per explicit cascade
                                    // owner/pass kind; original model suppression stays off.
                                    const RenderPassScopeState saved_scope =
                                        world->Runner().PassScope();
                                    GPUCullSystem::ModelBatchObservationLease f2_lease{};
                                    const bool f2_lease_ok = g3_full_cull
                                        && g3_full_cull->GetModelBatchObservationLease(
                                            0u, static_cast<uint32_t>(batch_eid.index), f2_lease)
                                        && f2_lease.valid;
                                    ObserverViewSnapshot shadow_snap{};
                                    shadow_snap.valid = true;
                                    shadow_snap.world_identity = f2_lease.world_identity;
                                    shadow_snap.observer_identity = f2_lease.observer_identity;
                                    shadow_snap.logical_view_identity = f2_lease.logical_view_identity;
                                    shadow_snap.outer_epoch = f2_lease.outer_epoch;
                                    shadow_snap.frame_serial = f2_lease.frame_serial;
                                    ShadowObservationOwner shadow_owner{};
                                    shadow_owner.explicit_owner = true;
                                    shadow_owner.valid = true;
                                    shadow_owner.owner_identity = f2_lease.observer_identity ^ 0x53480001ull;
                                    if (shadow_owner.owner_identity == 0u)
                                        shadow_owner.owner_identity = 1u;
                                    shadow_owner.outer_epoch = f2_lease.outer_epoch;
                                    shadow_owner.observer_view_identity = f2_lease.logical_view_identity;
                                    shadow_owner.cascade_count = 4u;
                                    shadow_owner.pass_kind = 0u;
                                    RenderPassScopeState &probe_scope = world->Runner().PassScope();
                                    probe_scope.SetObserverViewSnapshot(shadow_snap);
                                    probe_scope.BeginRoute(RenderPassRoute::ShadowMap);
                                    shadow_owner.cascade_index = 1u;
                                    probe_scope.SetShadowObservationOwner(shadow_owner);
                                    const math::Matrix4f light_identity{1.0f};
                                    g3_full_cull->BeginModelBatchShadowObservationPass(
                                        light_identity, light_identity);
                                    GPUCullSystem::ModelBatchShadowObservationSlice slice1{};
                                    bool slice_ok = false;
                                    uint64_t slice1_seq = 0u;
                                    for (uint32_t si = 0u;
                                         si < g3_full_cull->GetModelBatchShadowObservationCount(); ++si)
                                    {
                                        GPUCullSystem::ModelBatchShadowObservationSlice candidate{};
                                        if (!g3_full_cull->GetModelBatchShadowObservation(si, candidate))
                                            continue;
                                        if (candidate.entity_identity != f2_lease.entity_identity)
                                            continue;
                                        slice1 = candidate;
                                        slice1_seq = candidate.render_sequence;
                                        slice_ok = candidate.valid && candidate.diagnostic_only
                                            && !candidate.suppress_model && candidate.orthographic
                                            && candidate.cascade_index == 1u
                                            && candidate.cascade_count == 4u
                                            && candidate.observation_owner_identity == shadow_owner.owner_identity
                                            && candidate.outer_epoch == shadow_snap.outer_epoch
                                            && candidate.observer_view_identity == shadow_snap.logical_view_identity
                                            && candidate.source_generation == f2_lease.source_generation
                                            && candidate.draw_version == f2_lease.draw_version
                                            && candidate.command_count > 0u
                                            && candidate.rows_per_segment > 0u
                                            && candidate.light_forward.z < -0.99f;
                                        break;
                                    }
                                    shadow_owner.cascade_index = 2u;
                                    probe_scope.SetShadowObservationOwner(shadow_owner);
                                    g3_full_cull->BeginModelBatchShadowObservationPass(
                                        light_identity, light_identity);
                                    bool cascade2_ok = false;
                                    for (uint32_t si = 0u;
                                         si < g3_full_cull->GetModelBatchShadowObservationCount(); ++si)
                                    {
                                        GPUCullSystem::ModelBatchShadowObservationSlice candidate{};
                                        if (g3_full_cull->GetModelBatchShadowObservation(si, candidate)
                                         && candidate.entity_identity == f2_lease.entity_identity
                                         && candidate.cascade_index == 2u
                                         && candidate.render_sequence > slice1_seq)
                                        {
                                            cascade2_ok = true;
                                            break;
                                        }
                                    }
                                    ShadowObservationOwner stale_owner = shadow_owner;
                                    stale_owner.cascade_index = 0u;
                                    stale_owner.outer_epoch = shadow_snap.outer_epoch + 1u;
                                    probe_scope.SetShadowObservationOwner(stale_owner);
                                    g3_full_cull->BeginModelBatchShadowObservationPass(
                                        light_identity, light_identity);
                                    const bool stale_owner_cleared =
                                        g3_full_cull->GetModelBatchShadowObservationCount() == 0u;
                                    // Same owner/cascade view but a newer outer epoch:
                                    // the old binding lease must not be relabeled as current.
                                    ShadowObservationOwner newer_owner = shadow_owner;
                                    newer_owner.cascade_index = 3u;
                                    newer_owner.outer_epoch = shadow_snap.outer_epoch + 1u;
                                    ObserverViewSnapshot newer_snap = shadow_snap;
                                    newer_snap.outer_epoch = newer_owner.outer_epoch;
                                    probe_scope.SetObserverViewSnapshot(newer_snap);
                                    probe_scope.SetShadowObservationOwner(newer_owner);
                                    g3_full_cull->BeginModelBatchShadowObservationPass(
                                        light_identity, light_identity);
                                    const bool stale_lease_cleared =
                                        g3_full_cull->GetModelBatchShadowObservationCount() == 0u;
                                    GPUCullSystem::ModelBatchObservationLease missing_lease{};
                                    const bool missing_lease_rejected = !g3_full_cull
                                        ->GetModelBatchObservationLease(
                                            0u, scene::kModelExpansionBatchDescCount - 1u,
                                            missing_lease);
                                    world->Runner().PassScope() = saved_scope;
                                    GLogInfo("[ImpostorGpuBatchGPU] f2a slice=%d cascade2=%d stale_cleared=%d suppress=%u light_fwd_z=%.2f seq=%llu cmd=%u rows=%u ortho=%u cascade=%u",
                                             slice_ok ? 1 : 0, cascade2_ok ? 1 : 0,
                                             stale_owner_cleared ? 1 : 0,
                                             slice1.suppress_model ? 1u : 0u,
                                             slice1.light_forward.z,
                                             (unsigned long long)slice1_seq,
                                             slice1.command_count, slice1.rows_per_segment,
                                             slice1.orthographic ? 1u : 0u,
                                             slice1.cascade_index);
                                    GLogInfo("[ImpostorGpuBatchGPU] f2a stale_lease_cleared=%d missing_lease_rejected=%d",
                                             stale_lease_cleared ? 1 : 0,
                                             missing_lease_rejected ? 1 : 0);
                                    ok = Check(f2_lease_ok && slice_ok && cascade2_ok && stale_owner_cleared
                                            && stale_lease_cleared && missing_lease_rejected,
                                               "F2a diagnostic shadow slices isolate owner/epoch/cascade and never suppress original model") && ok;
                                }
                                {
                                    GPUCullSystem *g3_full_cull = world->GetSystem<GPUCullSystem>().get();
                                    const uint32_t full_slot = world->Runner().GetFrameIndex()
                                        % GPUCullSystem::kCullSubmissionSlots;
                                    scene::impostor::ImpostorDemandPacket full_packet{};
                                    const bool full_read = g3_full_cull
                                        && g3_full_cull->GetModelBatchDemandSelectedCount(full_slot) == 1u
                                        && g3_full_cull->ReadbackModelBatchDemandPacket(full_slot, 0u, full_packet);
                                    scene::impostor::ImpostorReadyBitmap all_ready_bits;
                                    all_ready_bits.words[0] = 0xFFFFFFFFu;
                                    for (uint32_t w = 1u; w < scene::impostor::kImpostorReadyBitmapWordCount; ++w)
                                        all_ready_bits.words[w] = 0xFFFFFFFFu;
                                    scene::impostor::ImpostorDemandPacket full_expected{};
                                    AddExpectedMissingIdeal(ready_dec, all_ready_bits, full_expected);
                                    GLogInfo("[ImpostorGpuBatchGPU] g3 full packet read=%d req=%u flags=0x%x",
                                             full_read ? 1 : 0, full_packet.header.requested_count,
                                             full_packet.header.flags);
                                    ok = Check(full_read
                                            && full_packet.header.layer_count == static_cast<uint32_t>(auto_layer_count)
                                            && DemandWordsEqual(full_packet, full_expected)
                                            && full_packet.header.requested_count == 0u
                                            && full_packet.header.flags == (scene::impostor::kImpostorDemandWireVersion << scene::impostor::kImpostorDemandWireVersionShift),
                                               "G3 fully ready layers request nothing") && ok;

                                    // R4 ticket reconciliation: slots absent from the active
                                    // entity set release their bindings; a later render reacquires.
                                    const uint32_t tickets_before = g3_full_cull
                                        ? g3_full_cull->GetActiveModelBatchDemandTicketCount() : 0u;
                                    const uint32_t reconciled = g3_full_cull
                                        ? g3_full_cull->ReconcileModelBatchDemandBindings(
                                              0u, nullptr, 0u)
                                        : 0u;
                                    const uint32_t tickets_after = g3_full_cull
                                        ? g3_full_cull->GetActiveModelBatchDemandTicketCount() : 0u;
                                    GLogInfo("[ImpostorGpuBatchGPU] r4 tickets before=%u released=%u after=%u refusals=%llu",
                                             tickets_before, reconciled, tickets_after,
                                             (unsigned long long)(g3_full_cull
                                                ? g3_full_cull->GetModelBatchDemandTicketRefusalCount() : 0u));
                                    ok = Check(tickets_before > 0u && reconciled == tickets_before
                                            && tickets_after == 0u,
                                               "R4 absent entities reconcile and release demand bindings") && ok;
                                }

                                // E1: diagnostic consumer submits the managed GPU proxy rows and
                                // finalized indirect commands through InstanceRenderPipeline.
                                if (ok)
                                {
                                    GPUCullSystem *e1_cull = world->GetSystem<GPUCullSystem>().get();
                                    TextureManager *e1_tm = graphics ? graphics->GetTextureManager() : nullptr;
                                    const uint32_t e1_layers = static_cast<uint32_t>(auto_layer_count);
                                    ::hgl::render::vulkan::Texture2DArray *e1_array = (e1_tm && e1_layers > 0u)
                                        ? e1_tm->CreateTexture2DArray("E1ProxyIndirectArray",
                                                                     4u, 4u, e1_layers, PF_RGBA8UN, 1u)
                                        : nullptr;
                                    TextureHandle e1_handle = (e1_tm && e1_array)
                                        ? e1_tm->WrapTextureAsset(e1_array) : TextureHandle{};
                                    ValueArray<uint8_t> e1_texels;
                                    if (e1_array)
                                    {
                                        for (uint32_t layer = 0u; layer < e1_layers; ++layer)
                                            for (uint32_t p = 0u; p < 16u; ++p)
                                            {
                                                const uint8_t red[4] = { 255u, 0u, 0u, 255u };
                                                e1_texels.Add(red, 4);
                                            }
                                        ::hgl::render::vulkan::Buffer *e1_upload = app.GetDevice()->CreateSSBO(
                                            AnsiString("E1ProxyIndirectUpload"),
                                            static_cast<VkDeviceSize>(e1_texels.GetCount()),
                                            e1_texels.GetData(), ::hgl::render::vulkan::BufferAllocPolicy::Auto,
                                            ::hgl::render::vulkan::SharingMode::Exclusive, ::hgl::render::vulkan::BufferUpdateClass::Default);
                                        RectScope2ui e1_scope;
                                        e1_scope.Width = 4u;
                                        e1_scope.Height = 4u;
                                        ok = Check(e1_upload && e1_tm->ChangeTexture2DArray(
                                                e1_array, e1_upload, e1_scope, 0u, e1_layers,
                                                VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
                                                    | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT),
                                                "E1 proxy texture array upload") && ok;
                                        if (e1_upload)
                                            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(e1_upload);
                                        e1_array->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                                    }
                                    scene::ssbo::InstanceTransformBatchConfig e1_cfg{};
                                    e1_cfg.orientation = scene::ssbo::InstanceOrientationMode::World;
                                    e1_cfg.size = scene::ssbo::InstanceSizeMode::World;
                                    const uint32_t e1_batch = (ok && pipeline && e1_handle.IsValid() && e1_cull)
                                        ? InstanceBatchInternalAccess::CreateBatch(pipeline, e1_cfg, 1u, "E1ProxyIndirectDiagnostic",
                                                                true, InstancePrimitiveType::Square)
                                        : UINT32_MAX;
                                    ok = Check(e1_batch != UINT32_MAX
                                            && InstanceBatchInternalAccess::SetBatchTextureArray(pipeline, e1_batch, e1_handle)
                                            && InstanceBatchInternalAccess::SetBatchCoverage(pipeline, 
                                                e1_batch, InstanceRenderPipeline::InstanceCoverageMode::AlphaTest)
                                            && InstanceBatchInternalAccess::BindBatchGpuIndirectSource(pipeline, 
                                                e1_batch, e1_cull, 0u,
                                                static_cast<uint32_t>(batch_eid.index)),
                                               "E1 managed GPU indirect source bind") && ok;
                                    if (e1_batch != UINT32_MAX)
                                    {
                                        Readback e1_rb;
                                        ok = ok && RenderAndRead(world, camera, target, e1_rb);
                                        uint32_t red_pixels = 0u;
                                        if (e1_rb.valid)
                                            for (uint32_t y = 0u; y < kSize; ++y)
                                                for (uint32_t x = 0u; x < kSize; ++x)
                                                {
                                                    const Rgb c = PixelColor(e1_rb, x, y);
                                                    if (c.r > 0.75f && c.g < 0.2f && c.b < 0.2f)
                                                        ++red_pixels;
                                                }
                                        GLogInfo("[ImpostorGpuBatchGPU] e1 indirect draw red_pixels=%u valid=%d",
                                                 red_pixels, e1_rb.valid ? 1 : 0);
                                        ok = Check(red_pixels > 64u,
                                                   "E1 managed proxy rows draw through DrawMeshTasksIndirect") && ok;
                                        auto count_red = [&](const Readback &rb) -> uint32_t
                                        {
                                            uint32_t red = 0u;
                                            if (rb.valid)
                                                for (uint32_t y = 0u; y < kSize; ++y)
                                                    for (uint32_t x = 0u; x < kSize; ++x)
                                                    {
                                                        const Rgb c = PixelColor(rb, x, y);
                                                        if (c.r > 0.75f && c.g < 0.2f && c.b < 0.2f)
                                                            ++red;
                                                    }
                                            return red;
                                        };

                                        // E2: controlled takeover via independent drawable qualification;
                                        // transition applies complementary alpha without touching RGB.
                                        {
                                            const bool saved_cf = batch->enable_dither_crossfade;
                                            const float saved_enter = batch->lod_enter_screen_ratio;
                                            const float saved_exit = batch->lod_exit_screen_ratio;
                                            batch->enable_dither_crossfade = true;
                                            batch->lod_enter_screen_ratio = 0.001f;
                                            batch->lod_exit_screen_ratio = 0.999f;
                                            Readback cf_rb;
                                            ok = ok && RenderAndRead(world, camera, target, cf_rb);
                                            scene::ModelBatchDecision cf_dec{};
                                            scene::ModelBatchExtensionDesc cf_ext{};
                                            const bool cf_read = read_auto_decision(cf_dec, cf_ext);
                                            const uint32_t cf_weight = cf_dec.weight_q9 & 0x1FFu;
                                            const float cf_alpha = float(cf_weight) / 511.0f;
                                            bool cf_custom_ok = false;
                                            for (uint32_t row = 0u; row < 64u && !cf_custom_ok; ++row)
                                            {
                                                math::Vector4f c{};
                                                if (!e1_cull->ReadbackModelBatchCustomColor(row, c))
                                                    continue;
                                                if (cf_weight > 1u && cf_weight < 511u
                                                 && std::fabs(c.x - 1.0f) < 1e-3f
                                                 && std::fabs(c.y - 1.0f) < 1e-3f
                                                 && std::fabs(c.z - 1.0f) < 1e-3f
                                                 && std::fabs(c.w - cf_alpha) < 0.01f)
                                                    cf_custom_ok = true;
                                            }
                                            const uint32_t cf_version =
                                                cf_dec.history_state >> scene::kModelBatchDecisionVersionShift;
                                            GLogInfo("[ImpostorGpuBatchGPU] e2 crossfade state=%u weight=%u ver=%u/%u drawable=%u custom=%d red=%u",
                                                     cf_dec.state, cf_weight, cf_version,
                                                     cf_ext.GetSubmissionVersion(),
                                                     (cf_ext.version_flags & scene::kModelBatchExtensionFlagDrawable) ? 1u : 0u,
                                                     cf_custom_ok ? 1 : 0, count_red(cf_rb));
                                            ok = Check(cf_read
                                                    && cf_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Crossfade)
                                                    && cf_weight > 1u && cf_weight < 511u
                                                    && cf_version != 0u
                                                    && cf_version == cf_ext.GetSubmissionVersion()
                                                    && (cf_ext.version_flags & scene::kModelBatchExtensionFlagDrawable) != 0u
                                                    && cf_custom_ok,
                                                       "E2 same-version crossfade forwards complementary alpha and preserves RGB") && ok;
                                            batch->enable_dither_crossfade = saved_cf;
                                            batch->lod_enter_screen_ratio = saved_enter;
                                            batch->lod_exit_screen_ratio = saved_exit;
                                            Readback cf_restore_rb;
                                            ok = ok && RenderOnceAndRead(world, camera, target, cf_restore_rb);

                                            // E4 pure model side: decision stays Model while drawable
                                            // graphics qualification exists; proxy must not draw.
                                            batch->enable_dither_crossfade = false;
                                            batch->lod_enter_screen_ratio = 0.001f;
                                            batch->lod_exit_screen_ratio = 0.001f;
                                            Readback near_rb;
                                            ok = ok && RenderOnceAndRead(world, camera, target, near_rb);
                                            scene::ModelBatchDecision near_dec{};
                                            scene::ModelBatchExtensionDesc near_ext{};
                                            const bool near_read = read_auto_decision(near_dec, near_ext);
                                            const uint32_t near_red = count_red(near_rb);
                                            const uint32_t near_lit = CountLit(near_rb);
                                            const uint32_t near_depth = CountValidDepth(near_rb);
                                            GLogInfo("[ImpostorGpuBatchGPU] e4 model-side state=%u red=%u lit=%u depth=%u drawable=%u",
                                                     near_dec.state, near_red, near_lit, near_depth,
                                                     (near_ext.version_flags & scene::kModelBatchExtensionFlagDrawable) ? 1u : 0u);
                                            ok = Check(near_read
                                                    && near_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                                    && near_dec.weight_q9 == 511u
                                                    && (near_ext.version_flags & scene::kModelBatchExtensionFlagDrawable) != 0u
                                                    && near_red == 0u && near_lit > 0u && near_depth > 0u,
                                                       "E4 model side keeps model color/depth and suppresses proxy draw") && ok;
                                            batch->enable_dither_crossfade = saved_cf;
                                            batch->lod_enter_screen_ratio = saved_enter;
                                            batch->lod_exit_screen_ratio = saved_exit;
                                            Readback near_restore_rb;
                                            ok = ok && RenderOnceAndRead(world, camera, target, near_restore_rb);
                                        }

                                        // E3: graphics preparation failure (disabled batch) must
                                        // withhold drawable qualification and keep the real model.
                                        InstanceBatchInternalAccess::SetBatchEnabled(pipeline, e1_batch, false);
                                        Readback prep_fail_rb;
                                        ok = ok && RenderOnceAndRead(world, camera, target, prep_fail_rb);
                                        const uint32_t prep_fail_red = count_red(prep_fail_rb);
                                        const uint32_t prep_fail_lit = CountLit(prep_fail_rb);
                                        ok = Check(prep_fail_red == 0u && prep_fail_lit > 0u,
                                               "E3 graphics preparation failure preserves real model") && ok;
                                        InstanceBatchInternalAccess::SetBatchEnabled(pipeline, e1_batch, true);
                                        Readback prep_ok_rb;
                                        ok = ok && RenderOnceAndRead(world, camera, target, prep_ok_rb);
                                        GLogInfo("[ImpostorGpuBatchGPU] e3 prep fail red=%u lit=%u restore_red=%u",
                                                 prep_fail_red, prep_fail_lit, count_red(prep_ok_rb));
                                        ok = Check(count_red(prep_ok_rb) > 64u,
                                               "E3 restored graphics preparation republishes indirect takeover") && ok;

                                        // E5: a record-stage failure after the drawable qualification
                                        // and model expansion must abort the frame instead of submitting
                                        // a missing-proxy half-frame. The next frame falls back to model.
                                        {
                                            auto run_late_failure = [&](InstanceRenderPipeline::GpuIndirectRecordFault fault,
                                                                        const char *label) -> bool
                                            {
                                                Readback ready_rb;
                                                if (!RenderOnceAndRead(world, camera, target, ready_rb)
                                                 || count_red(ready_rb) <= 64u)
                                                    return false;
                                                InstanceRenderPipeline::PreparedProxyDraw sealed{};
                                                GPUCullSystem::ModelBatchGpuDrawSource source_before{};
                                                const bool sealed_before = InstanceBatchInternalAccess::GetPreparedProxyDraw(pipeline, e1_batch, sealed)
                                                    && sealed.valid
                                                    && e1_cull->GetModelBatchGpuDrawSource(
                                                        0u, static_cast<uint32_t>(batch_eid.index), source_before);
                                                const ::hgl::render::vulkan::GpuSubmissionToken token_before =
                                                    target->GetLastQueueSubmission();
                                                TargetPassRequest e5_req{};
                                                e5_req.target = target;
                                                e5_req.camera = camera;
                                                e5_req.delta_time = 0.016f;
                                                e5_req.use_target_clear = false;
                                                e5_req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
                                                camera->matrix_dirty = true;
                                                InstanceBatchInternalAccess::InjectNextGpuIndirectRecordFault(pipeline, fault);
                                                const bool failed_frame_ok = BeginHostFrame(world) && world->RenderTo(e5_req);
                                                GPUCullSystem::ModelBatchGpuDrawSource source_after{};
                                                InstanceRenderPipeline::PreparedProxyDraw cleared{};
                                                const bool revoked =
                                                    !e1_cull->GetModelBatchGpuDrawSource(
                                                        0u, static_cast<uint32_t>(batch_eid.index), source_after)
                                                    && !InstanceBatchInternalAccess::GetPreparedProxyDraw(pipeline, e1_batch, cleared);
                                                const ::hgl::render::vulkan::GpuSubmissionToken token_after =
                                                    target->GetLastQueueSubmission();
                                                const bool no_submit =
                                                    token_before.submit_serial == token_after.submit_serial
                                                    && token_before.queue_instance == token_after.queue_instance;
                                                Readback next_rb;
                                                const bool next_frame_ok = RenderOnceAndRead(world, camera, target, next_rb);
                                                const uint32_t next_red = count_red(next_rb);
                                                const uint32_t next_lit = CountLit(next_rb);
                                                const uint32_t next_depth = CountValidDepth(next_rb);
                                                GLogInfo("[ImpostorGpuBatchGPU] e5 %s sealed=%u failed_frame=%u revoked=%u no_submit=%u next_red=%u next_lit=%u next_depth=%u",
                                                         label ? label : "?", sealed_before ? 1u : 0u,
                                                         failed_frame_ok ? 1u : 0u,
                                                         revoked ? 1u : 0u, no_submit ? 1u : 0u,
                                                         next_red, next_lit, next_depth);
                                                return Check(sealed_before && !failed_frame_ok && revoked
                                                          && no_submit && next_frame_ok
                                                          && next_red == 0u && next_lit > 0u && next_depth > 0u,
                                                             label);
                                            };
                                            ok = run_late_failure(
                                                     InstanceRenderPipeline::GpuIndirectRecordFault::ProxyRowUse,
                                                     "E5 late proxy row/use failure aborts frame and next frame restores model") && ok;
                                            ok = run_late_failure(
                                                     InstanceRenderPipeline::GpuIndirectRecordFault::BeforeRenderingUse,
                                                     "E5 before-rendering proxy use failure aborts frame and next frame restores model") && ok;
                                            Readback e5_restore_rb;
                                            ok = ok && RenderOnceAndRead(world, camera, target, e5_restore_rb);
                                            GLogInfo("[ImpostorGpuBatchGPU] e5 restore red=%u", count_red(e5_restore_rb));
                                            ok = Check(count_red(e5_restore_rb) > 64u,
                                                   "E5 diagnostic proxy resumes after fallback hold") && ok;
                                        }

                                        ok = Check(!InstanceBatchInternalAccess::BindBatchGpuIndirectSource(pipeline, 
                                                e1_batch, e1_cull, GPUCullSystem::kArenaPasses + 1u,
                                                static_cast<uint32_t>(batch_eid.index))
                                                && !InstanceBatchInternalAccess::BindBatchGpuIndirectSource(pipeline, 
                                                e1_batch, e1_cull, 0u, scene::kModelExpansionBatchDescCount)
                                                && !InstanceBatchInternalAccess::BindBatchGpuIndirectSource(pipeline, 
                                                1000000u, e1_cull, 0u,
                                                static_cast<uint32_t>(batch_eid.index)),
                                               "C6a invalid pass/entity/batch GPU binds rejected") && ok;
                                        GPUCullSystem::ModelBatchGpuDrawSource stale_source{};
                                        const bool live_source_ok = e1_cull->GetModelBatchGpuDrawSource(
                                            0u, static_cast<uint32_t>(batch_eid.index), stale_source);
                                        Readback advance_rb;
                                        ok = ok && RenderOnceAndRead(world, camera, target, advance_rb);
                                        GPUCullSystem::ModelBatchGpuDrawSource fresh_source{};
                                        const bool fresh_source_ok = e1_cull->GetModelBatchGpuDrawSource(
                                            0u, static_cast<uint32_t>(batch_eid.index), fresh_source);
                                        const bool generation_rejected = live_source_ok && fresh_source_ok
                                            && fresh_source.source_generation != stale_source.source_generation
                                            && fresh_source.frame_serial != stale_source.frame_serial;

                                        // Old binding generation: clear/rebind must produce a new
                                        // source generation before another diagnostic frame.
                                        InstanceBatchInternalAccess::ClearBatchGpuIndirectSource(pipeline, e1_batch);
                                        Readback cleared_rb;
                                        ok = ok && RenderOnceAndRead(world, camera, target, cleared_rb);
                                        const uint32_t cleared_red = count_red(cleared_rb);
                                        const uint32_t e1_lit = CountLit(e1_rb);
                                        const uint32_t cleared_lit = CountLit(cleared_rb);
                                        GLogInfo("[ImpostorGpuBatchGPU] c6a stale live=%d/%d gens=%llu/%llu cleared_red=%u lit=%u/%u",
                                                 live_source_ok ? 1 : 0, fresh_source_ok ? 1 : 0,
                                                 (unsigned long long)stale_source.source_generation,
                                                 (unsigned long long)fresh_source.source_generation, cleared_red,
                                                 e1_lit, cleared_lit);
                                        ok = Check(generation_rejected && cleared_red == 0u
                                                && e1_lit > 0u && e1_lit == red_pixels
                                                && cleared_lit > 0u,
                                               "E2 far proxy skips real model; E2/C6a cleared qualification restores model") && ok;

                                        ok = Check(InstanceBatchInternalAccess::BindBatchGpuIndirectSource(pipeline, 
                                                e1_batch, e1_cull, 1u,
                                                static_cast<uint32_t>(batch_eid.index)),
                                               "C6a bind alternate pass source") && ok;
                                        Readback wrong_pass_rb;
                                        ok = ok && RenderOnceAndRead(world, camera, target, wrong_pass_rb);
                                        const uint32_t wrong_pass_red = count_red(wrong_pass_rb);
                                        GLogInfo("[ImpostorGpuBatchGPU] c6a wrong_pass_red=%u", wrong_pass_red);
                                        ok = Check(wrong_pass_red == 0u,
                                               "C6a color pass rejects shadow-pass GPU source") && ok;

                                        ok = Check(InstanceBatchInternalAccess::BindBatchGpuIndirectSource(pipeline, 
                                                e1_batch, e1_cull, 0u,
                                                static_cast<uint32_t>(batch_eid.index)),
                                               "C6a rebind color GPU source") && ok;
                                        Readback rebound_rb;
                                        ok = ok && RenderAndRead(world, camera, target, rebound_rb);
                                        const uint32_t rebound_red = count_red(rebound_rb);
                                        GLogInfo("[ImpostorGpuBatchGPU] c6a rebound_red=%u", rebound_red);
                                        ok = Check(rebound_red > 64u,
                                               "C6a rebinding restores indirect drawing under a fresh generation") && ok;

                                        e1_cull->NotifyMainCullSubmitted(false);
                                        const bool failed_submit_rejected = !e1_cull->GetModelBatchGpuDrawSource(
                                            0u, static_cast<uint32_t>(batch_eid.index), stale_source)
                                            && !e1_cull->PublishModelBatchGpuDrawable(
                                                0u, static_cast<uint32_t>(batch_eid.index),
                                                fresh_source.source_generation, fresh_source.draw_version)
                                            && !e1_cull->PublishModelBatchGpuDrawable(
                                                0u, static_cast<uint32_t>(batch_eid.index),
                                                fresh_source.source_generation + 1u, fresh_source.draw_version);
                                        Readback recovered_rb;
                                        ok = ok && RenderAndRead(world, camera, target, recovered_rb);
                                        const uint32_t recovered_red = count_red(recovered_rb);
                                        GLogInfo("[ImpostorGpuBatchGPU] c6a failed_submit_rejected=%d recovered_red=%u",
                                                 failed_submit_rejected ? 1 : 0, recovered_red);
                                        ok = Check(failed_submit_rejected && recovered_red > 64u,
                                               "C6a failed submission revokes current GPU source and next frame rebuilds") && ok;

                                        InstanceBatchInternalAccess::ClearBatchGpuIndirectSource(pipeline, e1_batch);
                                        ok = Check(InstanceBatchInternalAccess::DestroyBatch(pipeline, e1_batch),
                                                   "E1 diagnostic batch cleanup") && ok;
                                    }
                                }

                                // D3/D4: compare GPU selection, compact proxy rows,
                                // counters and finalized indirect commands with CPU reference.
                                {
                                    const glm::vec3 cam_world(camera->position.x, camera->position.y, camera->position.z);
                                    struct CpuRowRef
                                    {
                                        scene::impostor::ImpostorBillboardQuad quad{};
                                        scene::ssbo::InstanceTransformRow row{};
                                        uint32_t layer = 0u;
                                        uint32_t blend_count = 0u;
                                    };
                                    auto build_cpu_row = [&](const glm::mat4 &model_matrix,
                                                             CpuRowRef &out) -> bool
                                    {
                                        const glm::vec3 center_world = glm::vec3(
                                            model_matrix * glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
                                        const glm::vec3 local_dir = glm::normalize(cam_world - center_world);
                                        scene::impostor::ImpostorViewSelection cpu_sel{};
                                        scene::impostor::ImpostorViewBlendSelection cpu_blend{};
                                        if (!scene::impostor::SelectImpostorView(
                                                auto_layout, local_dir,
                                                scene::impostor::ImpostorOutsidePolicy::FallbackToModel, cpu_sel)
                                         || cpu_sel.fallback_to_model
                                         || !scene::impostor::SelectImpostorViewWeighted(
                                                auto_layout, local_dir,
                                                scene::impostor::ImpostorOutsidePolicy::FallbackToModel,
                                                nullptr, 0u,
                                                scene::impostor::ImpostorMissingViewPolicy::FallbackToModel,
                                                35.0f, cpu_blend)
                                         || cpu_blend.fallback_to_model)
                                            return false;
                                        const auto &cv = auto_layout.views[static_cast<int>(cpu_sel.layer)];
                                        scene::impostor::ImpostorViewFraming cf{};
                                        if (!scene::impostor::ComputeImpostorViewFraming(
                                                cv, scene::impostor::ImpostorBounds{
                                                    glm::vec3(-1.0f), glm::vec3(1.0f) }, cf))
                                            return false;
                                        scene::impostor::ImpostorBillboardQuad &quad = out.quad;
                                        quad.selection = cpu_sel;
                                        quad.layer = cpu_sel.layer;
                                        quad.blend_count = cpu_blend.count;
                                        for (uint32_t bi = 0u; bi < 3u; ++bi)
                                        {
                                            quad.blend_layers[bi] = cpu_blend.layers[bi];
                                            quad.blend_weights[bi] = cpu_blend.weights[bi];
                                        }
                                        quad.draw_billboard = true;
                                        const glm::mat3 model_linear = glm::mat3(model_matrix);
                                        const float model_uniform = (glm::length(model_linear[0])
                                            + glm::length(model_linear[1])
                                            + glm::length(model_linear[2])) / 3.0f;
                                        quad.world_center = glm::vec3(model_matrix * glm::vec4(cf.center, 1.0f));
                                        quad.world_right = glm::normalize(model_linear * cv.right);
                                        quad.world_up = glm::normalize(model_linear * cv.up);
                                        quad.world_direction = glm::normalize(model_linear * cv.direction);
                                        quad.world_half_extent = cf.half_extent * model_uniform;
                                        const glm::mat3 basis(-quad.world_right, quad.world_direction, quad.world_up);
                                        quad.rotation = glm::normalize(glm::quat_cast(basis));
                                        quad.scale = glm::vec3(-quad.world_half_extent, 1.0f, quad.world_half_extent);
                                        out.layer = cpu_sel.layer;
                                        out.blend_count = cpu_blend.count;
                                        return scene::impostor::ApplyImpostorBillboardRow(quad, out.row);
                                    };
                                    auto rows_match = [](const scene::ssbo::InstanceTransformRow &a,
                                                         const scene::ssbo::InstanceTransformRow &b) -> bool
                                    {
                                        const float qdot = fabsf(a.rotation[0] * b.rotation[0]
                                            + a.rotation[1] * b.rotation[1]
                                            + a.rotation[2] * b.rotation[2]
                                            + a.rotation[3] * b.rotation[3]);
                                        return a.texture_layer == b.texture_layer
                                            && a.flags == b.flags
                                            && fabsf(a.position[0] - b.position[0]) < 1.0e-3f
                                            && fabsf(a.position[1] - b.position[1]) < 1.0e-3f
                                            && fabsf(a.position[2] - b.position[2]) < 1.0e-3f
                                            && fabsf(a.scale[0] - b.scale[0]) < 1.0e-3f
                                            && fabsf(a.scale[1] - b.scale[1]) < 1.0e-3f
                                            && fabsf(a.scale[2] - b.scale[2]) < 1.0e-3f
                                            && qdot > 0.9999f
                                            && fabsf(a.pixel_size[0] - b.pixel_size[0]) < 1.0e-4f
                                            && fabsf(a.pixel_size[1] - b.pixel_size[1]) < 1.0e-4f;
                                    };

                                    CpuRowRef expected0{};
                                    CpuRowRef expected1{};
                                    ok = Check(build_cpu_row(matrices[0], expected0)
                                            && build_cpu_row(matrices[1], expected1),
                                               "CPU layer selection/framing/row reference available") && ok;

                                    GPUCullSystem *probe_cull = world->GetSystem<GPUCullSystem>().get();
                                    const uint32_t pslot = world->Runner().GetFrameIndex()
                                        % GPUCullSystem::kCullSubmissionSlots;
                                    scene::ModelBatchDecision ready_dec1{};
                                    const uint32_t ready_base = static_cast<uint32_t>(ready_ext.reserved);
                                    const bool ready_read1 = probe_cull && probe_cull->ReadbackModelBatchDecision(
                                        pslot, 0u, ready_base + 1u, ready_dec1);
                                    hgl::ecs::ModelBatchOutputReservation base_res{};
                                    const bool base_res_ok = probe_cull && probe_cull->GetModelBatchGpuReservation(
                                        0u, static_cast<uint32_t>(batch_eid.index), base_res);
                                    uint32_t base_count = UINT32_MAX;
                                    uint32_t base_overflow = UINT32_MAX;
                                    VkDrawMeshTasksIndirectCommandEXT base_cmd{};
                                    const bool base_cmd_ok = probe_cull && probe_cull->ReadbackModelBatchIndirectCommand(
                                        pslot, 0u, base_res.command_offset, base_cmd);
                                    const bool base_counter_ok = probe_cull && probe_cull->ReadbackModelBatchCounter(
                                        pslot, 0u, 0u, base_count, base_overflow);
                                    scene::ssbo::InstanceTransformRow compact0{};
                                    scene::ssbo::InstanceTransformRow compact1{};
                                    const bool compact_read = probe_cull
                                        && probe_cull->ReadbackModelBatchRow(
                                            pslot, 0u, base_res.proxy_row_offset, compact0)
                                        && probe_cull->ReadbackModelBatchRow(
                                            pslot, 0u, base_res.proxy_row_offset + 1u, compact1);
                                    const bool compact_match = compact_read
                                        && ((rows_match(compact0, expected0.row) && rows_match(compact1, expected1.row))
                                         || (rows_match(compact0, expected1.row) && rows_match(compact1, expected0.row)));
                                    GLogInfo("[ImpostorGpuBatchGPU] d4 pack res=%d cnt=%u ovf=%u cmd=(%u,%u,%u) layers=%u/%u/%u",
                                             base_res_ok ? 1 : 0, base_count, base_overflow,
                                             base_cmd.groupCountX, base_cmd.groupCountY, base_cmd.groupCountZ,
                                             ready_dec.primary_layer, ready_dec1.primary_layer, expected0.layer);
                                    ok = Check(base_res_ok && base_res.result == hgl::ecs::ModelBatchReserveResult::Ok
                                            && base_res.proxy_row_count == 2u && base_res.segment_count == 1u
                                            && base_res.rows_per_segment == 2u
                                            && ready_dec.primary_layer == expected0.layer
                                            && ready_dec1.primary_layer == expected1.layer
                                            && base_counter_ok && base_count == 2u && base_overflow == 0u
                                            && base_cmd_ok && base_cmd.groupCountX == 1u
                                            && base_cmd.groupCountY == 2u && base_cmd.groupCountZ == 1u
                                            && compact_match,
                                               "D4 compact rows/counter/finalize command match CPU reference") && ok;

                                    // G3a: ideal layers are ready-independent; display layers follow
                                    // ready state, default fallback, and explicit nearest-ready angle.
                                    if (ok && probe_cull)
                                    {
                                        auto decode_ideal = [](const scene::ModelBatchDecision &d,
                                                               uint32_t &count, uint32_t &l1, uint32_t &l2)
                                        {
                                            count = (d.flags >> scene::kModelBatchDecisionIdealCountShift)
                                                  & scene::kModelBatchDecisionIdealCountMask;
                                            l1 = d.flags & scene::kModelBatchDecisionIdeaLayerMask;
                                            l2 = (d.flags >> scene::kModelBatchDecisionIdeaLayer2Shift)
                                               & scene::kModelBatchDecisionIdeaLayerMask;
                                        };
                                        auto ideal_matches = [&](const scene::ModelBatchDecision &d,
                                                                 const CpuRowRef &ref) -> bool
                                        {
                                            uint32_t count = 0u, l1 = 0u, l2 = 0u;
                                            decode_ideal(d, count, l1, l2);
                                            if (d.reserved != ref.layer || count != ref.blend_count)
                                                return false;
                                            if (count > 1u && l1 != ref.quad.blend_layers[1])
                                                return false;
                                            if (count > 2u && l2 != ref.quad.blend_layers[2])
                                                return false;
                                            return true;
                                        };
                                        uint32_t full_count0 = 0u, full_l1 = 0u, full_l2 = 0u;
                                        decode_ideal(ready_dec, full_count0, full_l1, full_l2);
                                        GLogInfo("[ImpostorGpuBatchGPU] g3a ideal full flags=0x%x primary=%u count=%u l1=%u l2=%u cpu=%u/%u/%u/%u",
                                                 ready_dec.flags, ready_dec.reserved, full_count0, full_l1, full_l2,
                                                 expected0.layer, expected0.blend_count,
                                                 expected0.quad.blend_layers[1], expected0.quad.blend_layers[2]);
                                        ok = Check(ideal_matches(ready_dec, expected0)
                                                && ideal_matches(ready_dec1, expected1),
                                                   "G3a ideal layers match full-layout CPU selection") && ok;

                                        const uint32_t layer_count = static_cast<uint32_t>(auto_layer_count);
                                        const uint32_t g3a_target_layer = ready_dec.reserved;
                                        const uint32_t other = (g3a_target_layer + 1u) % layer_count;
                                        const glm::mat4 matrices_before_g3a[2] = { matrices[0], matrices[1] };
                                        (void)matrices_before_g3a;

                                        ValueArray<scene::impostor::ImpostorViewState> target_only;
                                        ValueArray<scene::impostor::ImpostorViewState> other_only;
                                        ValueArray<scene::impostor::ImpostorViewState> all_ready;
                                        for (uint32_t li = 0u; li < layer_count; ++li)
                                        {
                                            target_only.Add(li == g3a_target_layer
                                                ? scene::impostor::ImpostorViewState::Ready
                                                : scene::impostor::ImpostorViewState::Missing);
                                            other_only.Add(li == other
                                                ? scene::impostor::ImpostorViewState::Ready
                                                : scene::impostor::ImpostorViewState::Missing);
                                            all_ready.Add(scene::impostor::ImpostorViewState::Ready);
                                        }

                                        ok = Check(batch_system->PublishAutoSourceViews(
                                                batch_eid, auto_spec, auto_layout, target_only.GetData(),
                                                layer_count, true),
                                               "G3a target-only ready publish") && ok;
                                        Readback g3a_target_rb;
                                        ok = ok && RenderAndRead(world, camera, target, g3a_target_rb);
                                        scene::ModelBatchDecision g3a_target_dec{};
                                        scene::ModelBatchExtensionDesc g3a_target_ext{};
                                        const bool g3a_target_read = read_auto_decision(
                                            g3a_target_dec, g3a_target_ext);
                                        hgl::ecs::ModelBatchOutputReservation g3a_res{};
                                        const bool g3a_res_ok = probe_cull->GetModelBatchGpuReservation(
                                            0u, static_cast<uint32_t>(batch_eid.index), g3a_res);
                                        scene::ssbo::InstanceTransformRow g3a_row0{};
                                        scene::ssbo::InstanceTransformRow g3a_row1{};
                                        const bool g3a_rows_ok = g3a_res_ok
                                            && probe_cull->ReadbackModelBatchRow(
                                                pslot, 0u, g3a_res.proxy_row_offset, g3a_row0)
                                            && probe_cull->ReadbackModelBatchRow(
                                                pslot, 0u, g3a_res.proxy_row_offset + 1u, g3a_row1);
                                        uint32_t g3a_count = UINT32_MAX;
                                        uint32_t g3a_ovf = UINT32_MAX;
                                        const bool g3a_counter_ok = probe_cull->ReadbackModelBatchCounter(
                                            pslot, 0u, 0u, g3a_count, g3a_ovf);
                                        const bool single_ready_row = g3a_rows_ok && g3a_counter_ok
                                            && g3a_count >= 1u
                                            && ((g3a_row0.texture_layer == g3a_target_layer
                                                    && (g3a_row0.flags & 0x80000000u) == 0u)
                                             || (g3a_row1.texture_layer == g3a_target_layer
                                                    && (g3a_row1.flags & 0x80000000u) == 0u));
                                        GLogInfo("[ImpostorGpuBatchGPU] g3a target-only state=%u reason=%u primary=%u cnt=%u flags0=0x%x",
                                                 g3a_target_dec.state, g3a_target_dec.reason,
                                                 g3a_target_dec.primary_layer, g3a_count, g3a_row0.flags);
                                        ok = Check(g3a_target_read
                                                && g3a_target_dec.state != static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                                && g3a_target_dec.primary_layer == g3a_target_layer
                                                && ideal_matches(g3a_target_dec, expected0)
                                                && single_ready_row,
                                                   "G3a ready target displays alone while ideal layers stay complete") && ok;
                                        {
                                            scene::ModelBatchDecision target_dec1{};
                                            const bool target_read1 = probe_cull->ReadbackModelBatchDecision(
                                                pslot, 0u, static_cast<uint32_t>(g3a_target_ext.reserved) + 1u,
                                                target_dec1);
                                            scene::impostor::ImpostorReadyBitmap target_ready;
                                            target_ready.SetReady(g3a_target_layer);
                                            scene::impostor::ImpostorDemandPacket expected{};
                                            AddExpectedMissingIdeal(g3a_target_dec, target_ready, expected);
                                            AddExpectedMissingIdeal(target_dec1, target_ready, expected);
                                            scene::impostor::ImpostorDemandPacket packet{};
                                            const bool packet_read = probe_cull->GetModelBatchDemandSelectedCount(pslot) == 1u
                                                && probe_cull->ReadbackModelBatchDemandPacket(pslot, 0u, packet);
                                            GLogInfo("[ImpostorGpuBatchGPU] g3 target-only packet read=%d req=%u/%u words=0x%x/0x%x",
                                                     packet_read ? 1 : 0, packet.header.requested_count,
                                                     expected.header.requested_count, packet.words[0], packet.words[1]);
                                            ok = Check(target_read1 && packet_read
                                                    && expected.header.requested_count > 0u
                                                    && DemandWordsEqual(packet, expected),
                                                       "G3 ready target still requests missing ideal blend neighbors") && ok;
                                        }

                                        ok = Check(batch_system->PublishAutoSourceViews(
                                                batch_eid, auto_spec, auto_layout, other_only.GetData(),
                                                layer_count, true),
                                               "G3a other-only ready publish") && ok;
                                        Readback g3a_missing_rb;
                                        ok = ok && RenderAndRead(world, camera, target, g3a_missing_rb);
                                        scene::ModelBatchDecision g3a_missing_dec{};
                                        scene::ModelBatchExtensionDesc g3a_missing_ext{};
                                        const bool g3a_missing_read = read_auto_decision(
                                            g3a_missing_dec, g3a_missing_ext);
                                        ok = Check(g3a_missing_read
                                                && g3a_missing_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                                && g3a_missing_dec.reason == 5u
                                                && ideal_matches(g3a_missing_dec, expected0),
                                                   "G3a default policy falls back while keeping ideal layers") && ok;
                                        {
                                            scene::ModelBatchDecision missing_dec1{};
                                            const bool missing_read1 = probe_cull->ReadbackModelBatchDecision(
                                                pslot, 0u, static_cast<uint32_t>(g3a_missing_ext.reserved) + 1u,
                                                missing_dec1);
                                            scene::impostor::ImpostorReadyBitmap other_ready;
                                            other_ready.SetReady(other);
                                            scene::impostor::ImpostorDemandPacket expected{};
                                            AddExpectedMissingIdeal(g3a_missing_dec, other_ready, expected);
                                            AddExpectedMissingIdeal(missing_dec1, other_ready, expected);
                                            scene::impostor::ImpostorDemandPacket packet{};
                                            const bool packet_read = probe_cull->GetModelBatchDemandSelectedCount(pslot) == 1u
                                                && probe_cull->ReadbackModelBatchDemandPacket(pslot, 0u, packet);
                                            GLogInfo("[ImpostorGpuBatchGPU] g3 other-only packet read=%d req=%u/%u words=0x%x/0x%x",
                                                     packet_read ? 1 : 0, packet.header.requested_count,
                                                     expected.header.requested_count, packet.words[0], packet.words[1]);
                                            ok = Check(missing_read1 && packet_read
                                                    && expected.header.requested_count > 0u
                                                    && DemandWordsEqual(packet, expected),
                                                       "G3 display fallback still requests every missing ideal layer") && ok;
                                        }

                                        glm::vec3 g3a_local_dir(0.0f);
                                        bool g3a_in_domain = false;
                                        const bool g3a_dir_ok = scene::impostor::ComputeLocalViewDirection(
                                            matrices[0], glm::vec3(0.0f, -2.2f, 0.0f),
                                            glm::vec3(20.0f, 0.0f, 0.0f), false,
                                            glm::vec3(-1.0f, 0.0f, 0.0f), g3a_local_dir, g3a_in_domain);
                                        const float other_dot = g3a_dir_ok && g3a_in_domain
                                            ? glm::dot(g3a_local_dir, auto_layout.views[static_cast<int>(other)].direction)
                                            : -2.0f;
                                        const float other_angle = std::acos(glm::clamp(other_dot, -1.0f, 1.0f))
                                                                * 180.0f / 3.14159265358979323846f;
                                        batch->impostor_allow_approximate_views = true;
                                        batch->impostor_missing_view_max_angle_deg = other_angle + 0.5f;
                                        scene::impostor::ImpostorViewBlendSelection cpu_near{};
                                        const bool cpu_near_ok = g3a_dir_ok && g3a_in_domain
                                            && scene::impostor::SelectImpostorViewWeighted(
                                                auto_layout, g3a_local_dir,
                                                scene::impostor::ImpostorOutsidePolicy::FallbackToModel,
                                                other_only.GetData(), layer_count,
                                                scene::impostor::ImpostorMissingViewPolicy::NearestReadyWithinAngle,
                                                other_angle + 0.5f, cpu_near)
                                            && !cpu_near.fallback_to_model && cpu_near.count == 1u
                                            && cpu_near.layers[0] == other;
                                        Readback g3a_near_rb;
                                        ok = ok && RenderAndRead(world, camera, target, g3a_near_rb);
                                        scene::ModelBatchDecision g3a_near_dec{};
                                        scene::ModelBatchExtensionDesc g3a_near_ext{};
                                        const bool g3a_near_read = read_auto_decision(
                                            g3a_near_dec, g3a_near_ext);
                                        GLogInfo("[ImpostorGpuBatchGPU] g3a nearest angle=%.3f state=%u primary=%u cpu=%u",
                                                 other_angle + 0.5f, g3a_near_dec.state,
                                                 g3a_near_dec.primary_layer, cpu_near.layers[0]);
                                        ok = Check(g3a_near_read && cpu_near_ok
                                                && g3a_near_dec.state != static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                                && g3a_near_dec.primary_layer == cpu_near.layers[0]
                                                && ideal_matches(g3a_near_dec, expected0),
                                                   "G3a nearest-ready within angle matches CPU") && ok;

                                        batch->impostor_missing_view_max_angle_deg = other_angle - 0.5f;
                                        Readback g3a_far_angle_rb;
                                        ok = ok && RenderAndRead(world, camera, target, g3a_far_angle_rb);
                                        scene::ModelBatchDecision g3a_far_angle_dec{};
                                        scene::ModelBatchExtensionDesc g3a_far_angle_ext{};
                                        const bool g3a_far_angle_read = read_auto_decision(
                                            g3a_far_angle_dec, g3a_far_angle_ext);
                                        ok = Check(g3a_far_angle_read
                                                && g3a_far_angle_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                                && g3a_far_angle_dec.reason == 5u
                                                && ideal_matches(g3a_far_angle_dec, expected0),
                                                   "G3a nearest-ready outside angle falls back with ideal layers") && ok;

                                        // Target ready with nearest-ready policy still applies the angle
                                        // budget to other ready neighbors (matches CPU).
                                        ok = Check(batch_system->PublishAutoSourceViews(
                                                batch_eid, auto_spec, auto_layout, nullptr, 0u, true),
                                               "G3a full ready restore") && ok;
                                        const float target_dot = g3a_dir_ok && g3a_in_domain
                                            ? glm::dot(g3a_local_dir, auto_layout.views[static_cast<int>(g3a_target_layer)].direction)
                                            : -2.0f;
                                        const float target_angle = std::acos(glm::clamp(target_dot, -1.0f, 1.0f))
                                                                 * 180.0f / 3.14159265358979323846f;
                                        batch->impostor_missing_view_max_angle_deg = target_angle + 0.2f;
                                        scene::impostor::ImpostorViewBlendSelection cpu_angle{};
                                        const bool cpu_angle_ok = g3a_dir_ok && g3a_in_domain
                                            && scene::impostor::SelectImpostorViewWeighted(
                                                auto_layout, g3a_local_dir,
                                                scene::impostor::ImpostorOutsidePolicy::FallbackToModel,
                                                all_ready.GetData(), layer_count,
                                                scene::impostor::ImpostorMissingViewPolicy::NearestReadyWithinAngle,
                                                target_angle + 0.2f, cpu_angle)
                                            && !cpu_angle.fallback_to_model
                                            && cpu_angle.layers[0] == g3a_target_layer;
                                        Readback g3a_angle_rb;
                                        ok = ok && RenderAndRead(world, camera, target, g3a_angle_rb);
                                        scene::ModelBatchDecision g3a_angle_dec{};
                                        scene::ModelBatchExtensionDesc g3a_angle_ext{};
                                        const bool g3a_angle_read = read_auto_decision(
                                            g3a_angle_dec, g3a_angle_ext);
                                        GLogInfo("[ImpostorGpuBatchGPU] g3a target-angle state=%u primary=%u cpu=%u/%u max=%.3f",
                                                 g3a_angle_dec.state, g3a_angle_dec.primary_layer,
                                                 cpu_angle.layers[0], cpu_angle.count, target_angle + 0.2f);
                                        ok = Check(g3a_angle_read && cpu_angle_ok
                                                && g3a_angle_dec.state != static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                                && g3a_angle_dec.primary_layer == cpu_angle.layers[0]
                                                && ideal_matches(g3a_angle_dec, expected0),
                                                   "G3a nearest-ready angle applies even when target is ready") && ok;
                                        {
                                            scene::impostor::ImpostorDemandPacket packet{};
                                            const bool packet_read = probe_cull->GetModelBatchDemandSelectedCount(pslot) == 1u
                                                && probe_cull->ReadbackModelBatchDemandPacket(pslot, 0u, packet);
                                            ok = Check(packet_read && packet.header.requested_count == 0u
                                                    && packet.header.flags == (scene::impostor::kImpostorDemandWireVersion << scene::impostor::kImpostorDemandWireVersionShift),
                                                       "G3 nearest-ready all-ready frame emits no demand") && ok;
                                        }
                                        batch->impostor_allow_approximate_views = false;
                                        batch->impostor_missing_view_max_angle_deg = 35.0f;

                                        Readback g3a_restore_rb;
                                        ok = ok && RenderAndRead(world, camera, target, g3a_restore_rb);
                                    }

                                    // D4: crossfade keeps compact packing and finalized Y=2.
                                    if (ok && probe_cull)
                                    {
                                        const float cf_enter = ready_dec.screen_ratio * 0.8f;
                                        const float cf_exit = ready_dec.screen_ratio * 1.25f;
                                        batch->enable_dither_crossfade = true;
                                        batch->lod_enter_screen_ratio = cf_enter;
                                        batch->lod_exit_screen_ratio = cf_exit;
                                        Readback cross_rb;
                                        ok = ok && RenderAndRead(world, camera, target, cross_rb);
                                        scene::ModelBatchDecision cross_dec0{};
                                        scene::ModelBatchDecision cross_dec1{};
                                        scene::ModelBatchExtensionDesc cross_ext{};
                                        const uint32_t cross_slot = world->Runner().GetFrameIndex()
                                            % GPUCullSystem::kCullSubmissionSlots;
                                        const bool cross_read = probe_cull->GetModelBatchExtension(
                                            0u, static_cast<uint32_t>(batch_eid.index), cross_ext)
                                            && probe_cull->ReadbackModelBatchDecision(
                                                cross_slot, 0u, static_cast<uint32_t>(cross_ext.reserved), cross_dec0)
                                            && probe_cull->ReadbackModelBatchDecision(
                                                cross_slot, 0u, static_cast<uint32_t>(cross_ext.reserved) + 1u, cross_dec1);
                                        hgl::ecs::ModelBatchOutputReservation cross_res{};
                                        const bool cross_res_ok = probe_cull->GetModelBatchGpuReservation(
                                            0u, static_cast<uint32_t>(batch_eid.index), cross_res);
                                        uint32_t cross_count = 0u, cross_overflow = 0u;
                                        const bool cross_counter_ok = probe_cull->ReadbackModelBatchCounter(
                                            cross_slot, 0u, 0u, cross_count, cross_overflow);
                                        VkDrawMeshTasksIndirectCommandEXT cross_cmd{};
                                        const bool cross_cmd_ok = probe_cull->ReadbackModelBatchIndirectCommand(
                                            cross_slot, 0u, cross_res.command_offset, cross_cmd);
                                        const float cross_alpha0 = (cf_exit - cross_dec0.screen_ratio)
                                                                   / (cf_exit - cf_enter);
                                        const uint32_t expected_cf0 = cross_alpha0 < 0.9999f
                                            ? static_cast<uint32_t>(glm::clamp(
                                                static_cast<int>(std::lround(cross_alpha0 * 511.0f)), 1, 511))
                                            : 0u;
                                        scene::ssbo::InstanceTransformRow cross_expected0 = expected0.row;
                                        scene::ssbo::InstanceTransformRow cross_expected1 = expected1.row;
                                        cross_expected0.flags = (cross_expected0.flags & ~(0x1FFu << 22u))
                                            | (expected_cf0 << 22u);
                                        cross_expected1.flags = (cross_expected1.flags & ~(0x1FFu << 22u))
                                            | (expected_cf0 << 22u);
                                        scene::ssbo::InstanceTransformRow cross_row0{};
                                        scene::ssbo::InstanceTransformRow cross_row1{};
                                        const bool cross_rows_ok = probe_cull->ReadbackModelBatchRow(
                                                cross_slot, 0u, cross_res.proxy_row_offset, cross_row0)
                                            && probe_cull->ReadbackModelBatchRow(
                                                cross_slot, 0u, cross_res.proxy_row_offset + 1u, cross_row1);
                                        const uint32_t actual_cf0 = (cross_row0.flags >> 22u) & 0x1FFu;
                                        GLogInfo("[ImpostorGpuBatchGPU] d4 crossfade cf=%u/%u flags=0x%x/0x%x cnt=%u cmdY=%u",
                                                 actual_cf0, expected_cf0, cross_row0.flags, cross_expected0.flags,
                                                 cross_count, cross_cmd.groupCountY);
                                        ok = Check(cross_read && cross_res_ok && cross_counter_ok && cross_cmd_ok
                                                && cross_dec0.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Crossfade)
                                                && cross_dec1.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Crossfade)
                                                && cross_count == 2u && cross_overflow == 0u
                                                && cross_cmd.groupCountX == 1u && cross_cmd.groupCountY == 2u
                                                && cross_cmd.groupCountZ == 1u
                                                && expected_cf0 > 0u && expected_cf0 < 511u
                                                && actual_cf0 == expected_cf0
                                                && cross_rows_ok
                                                && ((rows_match(cross_row0, cross_expected0)
                                                        && rows_match(cross_row1, cross_expected1))
                                                 || (rows_match(cross_row0, cross_expected1)
                                                        && rows_match(cross_row1, cross_expected0))),
                                                   "D4 crossfade rows and finalize command remain compact") && ok;
                                        batch->enable_dither_crossfade = false;
                                        batch->lod_enter_screen_ratio = 0.5f;
                                        batch->lod_exit_screen_ratio = 0.7f;
                                    }

                                    // D4: non-uniform transforms keep Model, publish zero rows/empty command.
                                    if (external_matrices)
                                    {
                                        const glm::mat4 bad_matrix = glm::translate(glm::mat4(1.0f),
                                            glm::vec3(0.0f, -2.2f, 0.0f))
                                            * glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 1.0f));
                                        const glm::mat4 mirror_matrix = glm::translate(glm::mat4(1.0f),
                                            glm::vec3(0.0f, 2.2f, 0.0f))
                                            * glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 1.0f));
                                        const glm::mat4 bad_matrices[2] = { bad_matrix, mirror_matrix };
                                        ::hgl::render::vulkan::Buffer *reject_buffer = device ? device->CreateBuffer(
                                            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                                                | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                            bytes, bytes, bad_matrices, BufferAllocPolicy::CPUVisible) : nullptr;
                                        ok = Check(reject_buffer != nullptr, "create D4 rejection matrix buffer") && ok;
                                        if (reject_buffer)
                                        {
                                            batch->device_matrices = reject_buffer;
                                            batch->device_instance_count = 2u;
                                            Readback rejected_auto_rb;
                                            ok = ok && RenderAndRead(world, camera, target, rejected_auto_rb);
                                            const uint32_t rej_slot = world->Runner().GetFrameIndex()
                                                % GPUCullSystem::kCullSubmissionSlots;
                                            scene::ModelBatchDecision reject0{};
                                            scene::ModelBatchDecision reject1{};
                                            scene::ModelBatchExtensionDesc reject_ext{};
                                            const bool reject_ok = probe_cull && probe_cull->GetModelBatchExtension(
                                                0u, static_cast<uint32_t>(batch_eid.index), reject_ext)
                                                && probe_cull->ReadbackModelBatchDecision(
                                                    rej_slot, 0u, static_cast<uint32_t>(reject_ext.reserved), reject0)
                                                && probe_cull->ReadbackModelBatchDecision(
                                                    rej_slot, 0u, static_cast<uint32_t>(reject_ext.reserved) + 1u, reject1);
                                            hgl::ecs::ModelBatchOutputReservation reject_res{};
                                            const bool reject_res_ok = probe_cull && probe_cull->GetModelBatchGpuReservation(
                                                0u, static_cast<uint32_t>(batch_eid.index), reject_res);
                                            uint32_t reject_count = UINT32_MAX, reject_overflow = UINT32_MAX;
                                            const bool reject_counter_ok = probe_cull && probe_cull->ReadbackModelBatchCounter(
                                                rej_slot, 0u, 0u, reject_count, reject_overflow);
                                            VkDrawMeshTasksIndirectCommandEXT reject_cmd{};
                                            const bool reject_cmd_ok = probe_cull
                                                && probe_cull->ReadbackModelBatchIndirectCommand(
                                                    rej_slot, 0u, reject_res.command_offset, reject_cmd);
                                            scene::ssbo::InstanceTransformRow rejected_row0{};
                                            const bool reject_row_read = probe_cull
                                                && probe_cull->ReadbackModelBatchRow(
                                                    rej_slot, 0u, reject_res.proxy_row_offset, rejected_row0);
                                            GLogInfo("[ImpostorGpuBatchGPU] d4 reject cnt=%u ovf=%u cmd=(%u,%u,%u) row0_scale=%.3f pixels=%u",
                                                     reject_count, reject_overflow, reject_cmd.groupCountX,
                                                     reject_cmd.groupCountY, reject_cmd.groupCountZ,
                                                     rejected_row0.scale[0], CountLit(rejected_auto_rb));
                                            ok = Check(reject_ok && reject_res_ok && reject_counter_ok
                                                    && reject_cmd_ok && reject_row_read
                                                    && reject0.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                                    && reject0.reason == 6u && reject0.weight_q9 == 511u
                                                    && reject1.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                                    && reject1.reason == 6u && reject1.weight_q9 == 511u
                                                    && reject_count == 0u && reject_overflow == 0u
                                                    && reject_cmd.groupCountX == 1u && reject_cmd.groupCountY == 0u
                                                    && reject_cmd.groupCountZ == 1u
                                                    && rejected_row0.scale[0] == 0.0f
                                                    && rejected_row0.scale[2] == 0.0f
                                                    && CountLit(rejected_auto_rb) > external_pixels,
                                                       "D4 non-uniform transform keeps Model and emits empty command") && ok;

                                            // Mixed valid + invalid: only valid row is compacted, Y=1.
                                            const glm::mat4 mixed_matrices[2] = { matrices[0], bad_matrix };
                                            ::hgl::render::vulkan::Buffer *mixed_buffer = device ? device->CreateBuffer(
                                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                                                    | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                                bytes, bytes, mixed_matrices, BufferAllocPolicy::CPUVisible) : nullptr;
                                            ok = Check(mixed_buffer != nullptr, "create D4 mixed matrix buffer") && ok;
                                            if (mixed_buffer)
                                            {
                                                batch->device_matrices = mixed_buffer;
                                                batch->device_instance_count = 2u;
                                                Readback mixed_rb;
                                                ok = ok && RenderAndRead(world, camera, target, mixed_rb);
                                                const uint32_t mix_slot = world->Runner().GetFrameIndex()
                                                    % GPUCullSystem::kCullSubmissionSlots;
                                                scene::ModelBatchDecision mix0{};
                                                scene::ModelBatchDecision mix1{};
                                                scene::ModelBatchExtensionDesc mix_ext{};
                                                const bool mix_dec_ok = probe_cull && probe_cull->GetModelBatchExtension(
                                                    0u, static_cast<uint32_t>(batch_eid.index), mix_ext)
                                                    && probe_cull->ReadbackModelBatchDecision(
                                                        mix_slot, 0u, static_cast<uint32_t>(mix_ext.reserved), mix0)
                                                    && probe_cull->ReadbackModelBatchDecision(
                                                        mix_slot, 0u, static_cast<uint32_t>(mix_ext.reserved) + 1u, mix1);
                                                hgl::ecs::ModelBatchOutputReservation mix_res{};
                                                const bool mix_res_ok = probe_cull && probe_cull->GetModelBatchGpuReservation(
                                                    0u, static_cast<uint32_t>(batch_eid.index), mix_res);
                                                uint32_t mix_count = UINT32_MAX, mix_overflow = UINT32_MAX;
                                                const bool mix_counter_ok = probe_cull && probe_cull->ReadbackModelBatchCounter(
                                                    mix_slot, 0u, 0u, mix_count, mix_overflow);
                                                VkDrawMeshTasksIndirectCommandEXT mix_cmd{};
                                                const bool mix_cmd_ok = probe_cull
                                                    && probe_cull->ReadbackModelBatchIndirectCommand(
                                                        mix_slot, 0u, mix_res.command_offset, mix_cmd);
                                                scene::ssbo::InstanceTransformRow mix_row0{};
                                                scene::ssbo::InstanceTransformRow mix_row1{};
                                                const bool mix_rows_ok = probe_cull
                                                    && probe_cull->ReadbackModelBatchRow(
                                                        mix_slot, 0u, mix_res.proxy_row_offset, mix_row0)
                                                    && probe_cull->ReadbackModelBatchRow(
                                                        mix_slot, 0u, mix_res.proxy_row_offset + 1u, mix_row1);
                                                GLogInfo("[ImpostorGpuBatchGPU] d4 mixed cnt=%u cmdY=%u states=%u/%u rows_ok=%d match0=%d",
                                                         mix_count, mix_cmd.groupCountY, mix0.state, mix1.state,
                                                         mix_rows_ok ? 1 : 0,
                                                         rows_match(mix_row0, expected0.row) ? 1 : 0);
                                                ok = Check(mix_dec_ok && mix_res_ok && mix_counter_ok && mix_cmd_ok
                                                        && mix_rows_ok && mix_count == 1u && mix_overflow == 0u
                                                        && mix_cmd.groupCountX == 1u && mix_cmd.groupCountY == 1u
                                                        && mix_cmd.groupCountZ == 1u
                                                        && mix0.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor)
                                                        && mix0.reason == 0u && mix0.weight_q9 == 1u
                                                        && mix1.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                                        && mix1.reason == 6u && mix1.weight_q9 == 511u
                                                        && rows_match(mix_row0, expected0.row)
                                                        && mix_row1.scale[0] == 0.0f && mix_row1.scale[2] == 0.0f,
                                                           "D4 mixed valid/invalid compacts only valid proxy row") && ok;
                                                device->WaitIdle();
                                                BufferLifecycleAccess::Destroy(mixed_buffer);
                                                mixed_buffer = nullptr;
                                            }

                                            batch->device_matrices = external_matrices;
                                            batch->device_instance_count = 2u;
                                            device->WaitIdle();
                                            BufferLifecycleAccess::Destroy(reject_buffer);
                                            reject_buffer = nullptr;
                                            Readback after_reject_rb;
                                            ok = ok && RenderAndRead(world, camera, target, after_reject_rb);
                                            const uint32_t after_slot = world->Runner().GetFrameIndex()
                                                % GPUCullSystem::kCullSubmissionSlots;
                                            scene::ModelBatchDecision after_reject{};
                                            scene::ModelBatchExtensionDesc after_ext{};
                                            hgl::ecs::ModelBatchOutputReservation after_res{};
                                            const bool after_ok = probe_cull && probe_cull->GetModelBatchExtension(
                                                0u, static_cast<uint32_t>(batch_eid.index), after_ext)
                                                && probe_cull->ReadbackModelBatchDecision(
                                                    after_slot, 0u, static_cast<uint32_t>(after_ext.reserved), after_reject)
                                                && probe_cull->GetModelBatchGpuReservation(
                                                    0u, static_cast<uint32_t>(batch_eid.index), after_res);
                                            VkDrawMeshTasksIndirectCommandEXT after_cmd{};
                                            const bool after_cmd_ok = probe_cull
                                                && probe_cull->ReadbackModelBatchIndirectCommand(
                                                    after_slot, 0u, after_res.command_offset, after_cmd);
                                            ok = Check(after_ok && after_cmd_ok
                                                    && after_reject.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor)
                                                    && after_cmd.groupCountY == 2u
                                                    && CountLit(after_reject_rb) == external_pixels,
                                                       "restoring uniform matrices restores Impostor command and rows") && ok;

                                            // D4: two requests in one pass must finalize independently
                                            // (verifies per-request params/counter/command slices).
                                            Entity *multi_entity = world->CreateEntity<Entity>("GpuBatchEntityD4Multi");
                                            GPUInstancedModelBatchComponent *multi_batch = multi_entity
                                                ? multi_entity->AddComponent<GPUInstancedModelBatchComponent>() : nullptr;
                                            ok = Check(multi_batch != nullptr, "D4 second batch mount") && ok;
                                            if (multi_batch)
                                            {
                                                multi_batch->template_id = template_id;
                                                multi_batch->material_runtime_row = batch->material_runtime_row;
                                                multi_batch->device_matrices = external_matrices;
                                                multi_batch->device_instance_count = 2u;
                                                multi_batch->impostor_source_mode = ModelBatchImpostorSourceMode::AutoGenerate;
                                                multi_batch->impostor_generate_model_uri = "model://gpu-batch-auto-multi";
                                                multi_batch->impostor_generate_spec = auto_spec;
                                                multi_batch->impostor_generate_spec.name = "GpuBatchAutoMulti";
                                                multi_batch->lod_enter_screen_ratio = 0.5f;
                                                multi_batch->lod_exit_screen_ratio = 0.7f;
                                                const EntityID multi_eid = multi_entity->GetEntityID();
                                                ok = Check(IsValidTransformID(
                                                    world->Spatial().CreateTransform(multi_eid, Mobility::Static)),
                                                           "D4 second batch transform") && ok;
                                                world->Spatial().SetEntityVisible(multi_eid, false);
                                                Readback multi_warm_rb;
                                                ok = ok && RenderAndRead(world, camera, target, multi_warm_rb);
                                                ok = Check(batch_system->PublishAutoSourceViews(
                                                    multi_eid, auto_spec, auto_layout, nullptr, 0u, true),
                                                           "D4 second batch ready publish") && ok;
                                                Readback multi_rb;
                                                ok = ok && RenderAndRead(world, camera, target, multi_rb);
                                                const uint32_t multi_slot = world->Runner().GetFrameIndex()
                                                    % GPUCullSystem::kCullSubmissionSlots;
                                                hgl::ecs::ModelBatchOutputReservation res0{};
                                                hgl::ecs::ModelBatchOutputReservation res1{};
                                                const bool multi_res_ok = probe_cull
                                                    && probe_cull->GetModelBatchGpuReservation(
                                                        0u, static_cast<uint32_t>(batch_eid.index), res0)
                                                    && probe_cull->GetModelBatchGpuReservation(
                                                        0u, static_cast<uint32_t>(multi_eid.index), res1);
                                                uint32_t count0 = 0u, ovf0 = 0u, count1 = 0u, ovf1 = 0u;
                                                const bool multi_counter_ok = probe_cull
                                                    && probe_cull->ReadbackModelBatchCounter(
                                                        multi_slot, 0u, 0u, count0, ovf0)
                                                    && probe_cull->ReadbackModelBatchCounter(
                                                        multi_slot, 0u, 1u, count1, ovf1);
                                                VkDrawMeshTasksIndirectCommandEXT cmd0{};
                                                VkDrawMeshTasksIndirectCommandEXT cmd1{};
                                                const bool multi_cmd_ok = probe_cull
                                                    && probe_cull->ReadbackModelBatchIndirectCommand(
                                                        multi_slot, 0u, res0.command_offset, cmd0)
                                                    && probe_cull->ReadbackModelBatchIndirectCommand(
                                                        multi_slot, 0u, res1.command_offset, cmd1);
                                                scene::ModelBatchDecision dec0{};
                                                scene::ModelBatchDecision dec1{};
                                                const bool multi_dec_ok = probe_cull
                                                    && probe_cull->ReadbackModelBatchDecision(
                                                        multi_slot, 0u, res0.decision_offset, dec0)
                                                    && probe_cull->ReadbackModelBatchDecision(
                                                        multi_slot, 0u, res1.decision_offset, dec1);
                                                GLogInfo("[ImpostorGpuBatchGPU] d4 multi req cnt=%u/%u ovf=%u/%u cmd=(%u,%u,%u)/(%u,%u,%u) dec=%u/%u ranges=%u,%u,%u",
                                                         count0, count1, ovf0, ovf1,
                                                         cmd0.groupCountX, cmd0.groupCountY, cmd0.groupCountZ,
                                                         cmd1.groupCountX, cmd1.groupCountY, cmd1.groupCountZ,
                                                         dec0.state, dec1.state,
                                                         res0.command_offset, res0.decision_offset, res0.proxy_row_offset);
                                                ok = Check(multi_res_ok && multi_counter_ok && multi_cmd_ok
                                                        && multi_dec_ok
                                                        && res0.command_offset != res1.command_offset
                                                        && res0.decision_offset != res1.decision_offset
                                                        && res0.proxy_row_offset != res1.proxy_row_offset
                                                        && count0 == 2u && count1 == 2u
                                                        && ovf0 == 0u && ovf1 == 0u
                                                        && cmd0.groupCountX == 1u && cmd0.groupCountY == 2u
                                                        && cmd0.groupCountZ == 1u
                                                        && cmd1.groupCountX == 1u && cmd1.groupCountY == 2u
                                                        && cmd1.groupCountZ == 1u
                                                        && dec0.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor)
                                                        && dec1.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor),
                                                           "D4 finalize publishes independent commands for two requests") && ok;
                                            }
                                            if (multi_entity)
                                                world->DestroyEntity(multi_entity->GetEntityID());

                                            // C5b: empty pass clears all four managed output regions
                                            // through transfer→compute/draw barriers and invalidates
                                            // the extension instead of consuming stale commands.
                                            if (probe_cull && external_matrices)
                                            {
                                                const uint32_t clear_slot = world->Runner().GetFrameIndex()
                                                    % GPUCullSystem::kCullSubmissionSlots;
                                                const uint32_t clear_row_offset = base_res.proxy_row_offset;
                                                const uint32_t clear_cmd_offset = base_res.command_offset;
                                                batch->device_instance_count = 0u;
                                                Readback clear_rb;
                                                ok = ok && RenderAndRead(world, camera, target, clear_rb);
                                                scene::ModelBatchExtensionDesc clear_ext{};
                                                const bool clear_ext_ok = probe_cull->GetModelBatchExtension(
                                                    0u, static_cast<uint32_t>(batch_eid.index), clear_ext);
                                                scene::ssbo::InstanceTransformRow clear_row0{};
                                                scene::ssbo::InstanceTransformRow clear_row1{};
                                                const bool clear_rows_ok = probe_cull->ReadbackModelBatchRow(
                                                        clear_slot, 0u, clear_row_offset, clear_row0)
                                                    && probe_cull->ReadbackModelBatchRow(
                                                        clear_slot, 0u, clear_row_offset + 1u, clear_row1);
                                                uint32_t clear_count = UINT32_MAX, clear_overflow = UINT32_MAX;
                                                const bool clear_counter_ok = probe_cull->ReadbackModelBatchCounter(
                                                    clear_slot, 0u, 0u, clear_count, clear_overflow);
                                                VkDrawMeshTasksIndirectCommandEXT clear_cmd{};
                                                const bool clear_cmd_ok = probe_cull->ReadbackModelBatchIndirectCommand(
                                                    clear_slot, 0u, clear_cmd_offset, clear_cmd);
                                                const bool clear_zero = clear_rows_ok && clear_counter_ok && clear_cmd_ok
                                                    && clear_row0.scale[0] == 0.0f && clear_row0.scale[2] == 0.0f
                                                    && clear_row1.scale[0] == 0.0f && clear_row1.scale[2] == 0.0f
                                                    && clear_count == 0u && clear_overflow == 0u
                                                    && clear_cmd.groupCountX == 0u && clear_cmd.groupCountY == 0u
                                                    && clear_cmd.groupCountZ == 0u;
                                                GLogInfo("[ImpostorGpuBatchGPU] c5b clear ext=%d zero=%d row_scale=%.3f/%.3f cnt=%u cmd=(%u,%u,%u)",
                                                         clear_ext_ok ? 1 : 0, clear_zero ? 1 : 0,
                                                         clear_row0.scale[0], clear_row1.scale[0],
                                                         clear_count, clear_cmd.groupCountX, clear_cmd.groupCountY,
                                                         clear_cmd.groupCountZ);
                                                ok = Check(clear_ext_ok
                                                        && ((clear_ext.version_flags >> 16) & 1u) == 0u
                                                        && clear_zero,
                                                           "C5b empty pass clears rows/counters/commands and invalidates extension") && ok;
                                                batch->device_instance_count = 2u;
                                                Readback c5b_restore_rb;
                                                ok = ok && RenderAndRead(world, camera, target, c5b_restore_rb);
                                            }

                                            // D5a: explicit view input and conservative proxy/model geometry.
                                            if (probe_cull && external_matrices)
                                            {
                                                const glm::mat4 vp_now =
                                                    camera->camera_info.projection * camera->camera_info.view;
                                                auto reset_matrices = [&]()
                                                {
                                                    if (void *mapped = external_matrices->Map(0u, bytes))
                                                    {
                                                        memcpy(mapped, matrices, sizeof(matrices));
                                                        external_matrices->Unmap();
                                                    }
                                                    batch->device_matrices = external_matrices;
                                                    batch->device_instance_count = 2u;
                                                };
                                                reset_matrices();

                                                // Eccentric non-zero bounds center must keep the proxy
                                                // anchored at the same local placement as CPU framing.
                                                scene::ssbo::ModelTemplateRow d5_tpl = auto_orig;
                                                d5_tpl.local_bound_center_radius = math::Vector4f(0.0f, 0.0f, 4.0f, 1.7f);
                                                d5_tpl.local_bound_extents = math::Vector4f(1.0f, 1.0f, 1.0f, 0.0f);
                                                ok = Check(ssbo_registry->Write(
                                                    scene::GlobalSSBOType::ModelTemplatePool, template_id, d5_tpl),
                                                    "D5a eccentric bounds write") && ok;
                                                Readback d5_bounds_rb;
                                                ok = ok && RenderAndRead(world, camera, target, d5_bounds_rb);
                                                scene::ModelBatchDecision d5_bounds_dec{};
                                                scene::ModelBatchExtensionDesc d5_bounds_ext{};
                                                const bool d5_bounds_read = read_auto_decision(d5_bounds_dec, d5_bounds_ext);
                                                const scene::impostor::ImpostorBounds d5_bounds{
                                                    glm::vec3(-1.0f, -1.0f, 3.0f),
                                                    glm::vec3( 1.0f,  1.0f, 5.0f) };
                                                float d5_ref_ratio = -1.0f;
                                                const bool d5_ref_ok = hgl::ecs::ComputeImpostorScreenRatio(
                                                    d5_bounds, matrices[0], vp_now, kSize, kSize, d5_ref_ratio);
                                                GLogInfo("[ImpostorGpuBatchGPU] d5a bounds state=%u reason=%u ratio=%.5f ref=%.5f pixels=%u",
                                                         d5_bounds_dec.state, d5_bounds_dec.reason,
                                                         d5_bounds_dec.screen_ratio, d5_ref_ratio, CountLit(d5_bounds_rb));
                                                ok = Check(d5_bounds_read && d5_ref_ok
                                                        && d5_bounds_dec.state != static_cast<uint32_t>(scene::ModelBatchDecisionState::Hidden)
                                                        && fabsf(d5_bounds_dec.screen_ratio - d5_ref_ratio) < 1.0e-3f,
                                                           "D5a nonzero bounds center matches CPU anchored screen ratio") && ok;

                                                // Model AABB entirely outside the frustum, proxy envelope inside.
                                                scene::ssbo::ModelTemplateRow d5_center = auto_orig;
                                                d5_center.local_bound_center_radius = math::Vector4f(0.0f, 0.0f, 0.0f, 1.7f);
                                                d5_center.local_bound_extents = math::Vector4f(1.0f, 1.0f, 1.0f, 0.0f);
                                                ok = Check(ssbo_registry->Write(
                                                    scene::GlobalSSBOType::ModelTemplatePool, template_id, d5_center),
                                                    "D5a centered bounds write") && ok;
                                                batch->impostor_local_anchor = math::Vector3f(0.0f, 0.0f, 0.0f);
                                                glm::mat4 geo_matrices[2] = {
                                                    glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 10.5f, 0.0f)),
                                                    glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 10.5f, 0.0f)),
                                                };
                                                ::hgl::render::vulkan::Buffer *geo_buffer = device ? device->CreateBuffer(
                                                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                                                        | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                                    bytes, bytes, BufferAllocPolicy::CPUVisible) : nullptr;
                                                ok = Check(geo_buffer != nullptr, "D5a geometry matrix buffer") && ok;
                                                if (geo_buffer)
                                                {
                                                    if (void *mapped = geo_buffer->Map(0u, bytes))
                                                    {
                                                        memcpy(mapped, geo_matrices, sizeof(geo_matrices));
                                                        geo_buffer->Unmap();
                                                    }
                                                    batch->device_matrices = geo_buffer;
                                                    batch->device_instance_count = 2u;
                                                    Readback proxy_out_rb;
                                                    ok = ok && RenderAndRead(world, camera, target, proxy_out_rb);
                                                    scene::ModelBatchDecision proxy_dec{};
                                                    scene::ModelBatchExtensionDesc proxy_ext{};
                                                    const bool proxy_read = read_auto_decision(proxy_dec, proxy_ext);
                                                    GLogInfo("[ImpostorGpuBatchGPU] d5a proxy-envelope state=%u reason=%u ratio=%.5f",
                                                             proxy_dec.state, proxy_dec.reason, proxy_dec.screen_ratio);
                                                    ok = Check(proxy_read
                                                            && proxy_dec.state != static_cast<uint32_t>(scene::ModelBatchDecisionState::Hidden)
                                                            && proxy_dec.reason != 1u,
                                                               "D5a proxy envelope prevents culling model-only outside view") && ok;
                                                    device->WaitIdle();
                                                    BufferLifecycleAccess::Destroy(geo_buffer);
                                                    geo_buffer = nullptr;
                                                }
                                                reset_matrices();

                                                // Near-plane straddling box is uncertain: never Hidden.
                                                glm::mat4 near_matrices[2] = {
                                                    glm::translate(glm::mat4(1.0f), glm::vec3(19.5f, 0.0f, 0.0f)),
                                                    glm::translate(glm::mat4(1.0f), glm::vec3(19.5f, 0.0f, 0.0f)),
                                                };
                                                ::hgl::render::vulkan::Buffer *near_buffer = device ? device->CreateBuffer(
                                                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                                                        | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                                    bytes, bytes, BufferAllocPolicy::CPUVisible) : nullptr;
                                                ok = Check(near_buffer != nullptr, "D5a near-plane matrix buffer") && ok;
                                                if (near_buffer)
                                                {
                                                    if (void *mapped = near_buffer->Map(0u, bytes))
                                                    {
                                                        memcpy(mapped, near_matrices, sizeof(near_matrices));
                                                        near_buffer->Unmap();
                                                    }
                                                    batch->device_matrices = near_buffer;
                                                    batch->device_instance_count = 2u;
                                                    Readback near_rb;
                                                    ok = ok && RenderAndRead(world, camera, target, near_rb);
                                                    scene::ModelBatchDecision near_dec{};
                                                    scene::ModelBatchExtensionDesc near_ext{};
                                                    const bool near_read = read_auto_decision(near_dec, near_ext);
                                                    GLogInfo("[ImpostorGpuBatchGPU] d5a near-straddle state=%u reason=%u ratio=%.5f",
                                                             near_dec.state, near_dec.reason, near_dec.screen_ratio);
                                                    ok = Check(near_read
                                                            && near_dec.state != static_cast<uint32_t>(scene::ModelBatchDecisionState::Hidden),
                                                               "D5a near-plane straddling instance stays conservative") && ok;
                                                    {
                                                        scene::impostor::ImpostorDemandPacket near_packet{};
                                                        const bool near_packet_read = probe_cull
                                                            ->ReadbackModelBatchDemandPacket(pslot, 0u, near_packet);
                                                        ok = Check(near_packet_read
                                                                && near_packet.header.requested_count == 0u
                                                                && near_packet.header.flags == (scene::impostor::kImpostorDemandWireVersion << scene::impostor::kImpostorDemandWireVersionShift),
                                                                   "G3 near model needs no direction demand") && ok;
                                                    }
                                                    device->WaitIdle();
                                                    BufferLifecycleAccess::Destroy(near_buffer);
                                                    near_buffer = nullptr;
                                                }
                                                reset_matrices();

                                                // Eccentric local anchor shifts ratio and row placement together.
                                                batch->impostor_local_anchor = math::Vector3f(0.0f, 0.0f, 1.0f);
                                                Readback anchor_rb;
                                                ok = ok && RenderAndRead(world, camera, target, anchor_rb);
                                                scene::ModelBatchDecision anchor_dec{};
                                                scene::ModelBatchExtensionDesc anchor_ext{};
                                                const bool anchor_read = read_auto_decision(anchor_dec, anchor_ext);
                                                const glm::mat4 anchor_inv = glm::translate(
                                                    glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, -1.0f));
                                                float anchor_ref_ratio = -1.0f;
                                                const scene::impostor::ImpostorBounds d5_center_bounds{
                                                    glm::vec3(-1.0f), glm::vec3(1.0f) };
                                                const bool anchor_ref_ok = hgl::ecs::ComputeImpostorScreenRatio(
                                                    d5_center_bounds, matrices[0] * anchor_inv, vp_now, kSize, kSize, anchor_ref_ratio);
                                                hgl::ecs::ModelBatchOutputReservation anchor_res{};
                                                const bool anchor_res_ok = probe_cull->GetModelBatchGpuReservation(
                                                    0u, static_cast<uint32_t>(batch_eid.index), anchor_res);
                                                scene::ssbo::InstanceTransformRow anchor_row0{};
                                                scene::ssbo::InstanceTransformRow anchor_row1{};
                                                const bool anchor_rows_ok = probe_cull->ReadbackModelBatchRow(
                                                        pslot, 0u, anchor_res.proxy_row_offset, anchor_row0)
                                                    && probe_cull->ReadbackModelBatchRow(
                                                        pslot, 0u, anchor_res.proxy_row_offset + 1u, anchor_row1);
                                                const auto row_at_anchor = [](const scene::ssbo::InstanceTransformRow &r,
                                                                               const glm::vec3 &center) -> bool
                                                {
                                                    return fabsf(r.position[0] - center.x) < 1.0e-3f
                                                        && fabsf(r.position[1] - center.y) < 1.0e-3f
                                                        && fabsf(r.position[2] - center.z) < 1.0e-3f;
                                                };
                                                GLogInfo("[ImpostorGpuBatchGPU] d5a anchor state=%u ratio=%.5f ref=%.5f rows_z=%.3f/%.3f",
                                                         anchor_dec.state, anchor_dec.screen_ratio, anchor_ref_ratio,
                                                         anchor_row0.position[2], anchor_row1.position[2]);
                                                ok = Check(anchor_read && anchor_ref_ok && anchor_res_ok && anchor_rows_ok
                                                        && anchor_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor)
                                                        && fabsf(anchor_dec.screen_ratio - anchor_ref_ratio) < 1.0e-3f
                                                        && row_at_anchor(anchor_row0, glm::vec3(0.0f, -2.2f, -1.0f))
                                                        && row_at_anchor(anchor_row1, glm::vec3(0.0f,  2.2f, -1.0f)),
                                                           "D5a eccentric anchor shifts ratio and rows consistently") && ok;
                                                batch->impostor_local_anchor = math::Vector3f(0.0f, 0.0f, 0.0f);

                                                // Orthographic direction comes from explicit forward, not inverse VP.
                                                const glm::mat4 ortho_proj = math::OrthoMatrixReversedZ(
                                                    -10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 100.0f);
                                                ConfigureCamera(camera, target, glm::vec3(20.0f, 0.0f, 0.0f),
                                                    glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 1.0f),
                                                    glm::vec3(-1.0f, 0.0f, 0.0f), ortho_proj);
                                                Readback ortho_rb;
                                                ok = ok && RenderAndRead(world, camera, target, ortho_rb);
                                                scene::ModelBatchDecision ortho_dec{};
                                                scene::ModelBatchExtensionDesc ortho_ext{};
                                                const bool ortho_read = read_auto_decision(ortho_dec, ortho_ext);
                                                const scene::impostor::ImpostorBounds d5_ortho_bounds{
                                                    glm::vec3(-1.0f), glm::vec3(1.0f) };
                                                glm::vec3 ortho_dir(0.0f);
                                                bool ortho_in_domain = false;
                                                const bool ortho_dir_ok = scene::impostor::ComputeLocalViewDirection(
                                                    matrices[0], glm::vec3(0.0f, -2.2f, 0.0f),
                                                    glm::vec3(20.0f, 0.0f, 0.0f), true,
                                                    glm::vec3(-1.0f, 0.0f, 0.0f), ortho_dir, ortho_in_domain);
                                                scene::impostor::ImpostorViewSelection ortho_sel{};
                                                const bool ortho_sel_ok = ortho_dir_ok && ortho_in_domain
                                                    && scene::impostor::SelectImpostorView(auto_layout, ortho_dir,
                                                        scene::impostor::ImpostorOutsidePolicy::FallbackToModel, ortho_sel);
                                                GLogInfo("[ImpostorGpuBatchGPU] d5a ortho state=%u reason=%u layer=%u cpu=%u",
                                                         ortho_dec.state, ortho_dec.reason,
                                                         ortho_dec.primary_layer, ortho_sel.layer);
                                                ok = Check(ortho_read && ortho_sel_ok
                                                        && ortho_dec.state != static_cast<uint32_t>(scene::ModelBatchDecisionState::Hidden)
                                                        && ortho_dec.reason != 4u
                                                        && ortho_dec.primary_layer == ortho_sel.layer,
                                                           "D5a orthographic explicit view selects CPU layer") && ok;
                                                (void)d5_ortho_bounds;
                                                ConfigureCamera(camera, target, glm::vec3(20.0f, 0.0f, 0.0f),
                                                    glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 1.0f),
                                                    glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                                                Readback d5_restore_rb;
                                                ok = ok && RenderAndRead(world, camera, target, d5_restore_rb);

                                                // D5b: per-view history retention, isolation, recreation and topology reset.
                                                {
                                                    batch->lod_enter_screen_ratio = 0.5f;
                                                    batch->lod_exit_screen_ratio = 0.7f;
                                                    batch->enable_dither_crossfade = false;
                                                    batch->impostor_local_anchor = math::Vector3f(0.0f, 0.0f, 0.0f);
                                                    const glm::mat4 identity_pair[2] = {
                                                        glm::mat4(1.0f), glm::mat4(1.0f) };
                                                    if (void *mapped = external_matrices->Map(0u, bytes))
                                                    {
                                                        memcpy(mapped, identity_pair, sizeof(identity_pair));
                                                        external_matrices->Unmap();
                                                    }
                                                    auto read_cur = [&](scene::ModelBatchDecision &d) -> bool
                                                    {
                                                        scene::ModelBatchExtensionDesc e{};
                                                        return read_auto_decision(d, e);
                                                    };
                                                    Readback h_rb;
                                                    scene::ModelBatchDecision h_dec{};
                                                    ok = ok && RenderAndRead(world, camera, target, h_rb);
                                                    const bool h_far = read_cur(h_dec);
                                                    GLogInfo("[ImpostorGpuBatchGPU] d5b A-far state=%u ratio=%.4f hist=%u",
                                                             h_dec.state, h_dec.screen_ratio, h_dec.history_state);
                                                    ok = Check(h_far
                                                            && h_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor),
                                                               "D5b far camera establishes Impostor history") && ok;

                                                    ConfigureCamera(camera, target, glm::vec3(5.0f, 0.0f, 0.0f),
                                                        glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 1.0f),
                                                        glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                                                    ok = ok && RenderAndRead(world, camera, target, h_rb);
                                                    const bool h_aband = read_cur(h_dec);
                                                    GLogInfo("[ImpostorGpuBatchGPU] d5b A-band state=%u ratio=%.4f hist=%u",
                                                             h_dec.state, h_dec.screen_ratio, h_dec.history_state);
                                                    ok = Check(h_aband
                                                            && h_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor),
                                                               "D5b warm camera retains hysteresis in band") && ok;

                                                    Entity *cam_b_entity = world->CreateEntity<Entity>("ImpostorGpuBatchD5bCamB");
                                                    CameraComponent *cam_b = cam_b_entity
                                                        ? world->GetOrCreateCamera(cam_b_entity) : nullptr;
                                                    ok = Check(cam_b != nullptr, "D5b second camera create") && ok;
                                                    if (cam_b)
                                                    {
                                                        ConfigureCamera(cam_b, target, glm::vec3(5.0f, 0.0f, 0.0f),
                                                            glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 1.0f),
                                                            glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                                                        Readback hb_rb;
                                                        ok = ok && RenderAndRead(world, cam_b, target, hb_rb);
                                                        scene::ModelBatchDecision hb_dec{};
                                                        const bool hb_ok = read_cur(hb_dec);
                                                        GLogInfo("[ImpostorGpuBatchGPU] d5b B-cold state=%u ratio=%.4f hist=%u",
                                                                 hb_dec.state, hb_dec.screen_ratio, hb_dec.history_state);
                                                        ok = Check(hb_ok
                                                                && hb_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model),
                                                                   "D5b second camera starts cold without inheriting first camera history") && ok;

                                                        Readback ha2_rb;
                                                        ok = ok && RenderAndRead(world, camera, target, ha2_rb);
                                                        scene::ModelBatchDecision ha2_dec{};
                                                        const bool ha2_ok = read_cur(ha2_dec);
                                                        GLogInfo("[ImpostorGpuBatchGPU] d5b A-again state=%u ratio=%.4f hist=%u",
                                                                 ha2_dec.state, ha2_dec.screen_ratio, ha2_dec.history_state);
                                                        ok = Check(ha2_ok
                                                                && ha2_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor),
                                                                   "D5b first camera retains history after interleaved second camera") && ok;

                                                        ConfigureCamera(cam_b, target, glm::vec3(20.0f, 0.0f, 0.0f),
                                                            glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 1.0f),
                                                            glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                                                        Readback hfb_rb;
                                                        ok = ok && RenderAndRead(world, cam_b, target, hfb_rb);
                                                        scene::ModelBatchDecision hfb_dec{};
                                                        const bool hfb_ok = read_cur(hfb_dec);
                                                        ok = Check(hfb_ok
                                                                && hfb_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor),
                                                                   "D5b second camera builds its own Impostor history") && ok;

                                                        const EntityID old_b_id = cam_b_entity->GetEntityID();
                                                        world->DestroyEntity(old_b_id);
                                                        cam_b_entity = world->CreateEntity<Entity>("ImpostorGpuBatchD5bCamB2");
                                                        cam_b = cam_b_entity ? world->GetOrCreateCamera(cam_b_entity) : nullptr;
                                                        ok = Check(cam_b != nullptr, "D5b recreated camera create") && ok;
                                                        if (cam_b)
                                                        {
                                                            ConfigureCamera(cam_b, target, glm::vec3(5.0f, 0.0f, 0.0f),
                                                                glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 1.0f),
                                                                glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                                                            Readback hnew_rb;
                                                            ok = ok && RenderAndRead(world, cam_b, target, hnew_rb);
                                                            scene::ModelBatchDecision hnew_dec{};
                                                            const bool hnew_ok = read_cur(hnew_dec);
                                                            GLogInfo("[ImpostorGpuBatchGPU] d5b B-recreated state=%u ratio=%.4f hist=%u",
                                                                     hnew_dec.state, hnew_dec.screen_ratio, hnew_dec.history_state);
                                                            ok = Check(hnew_ok
                                                                    && hnew_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model),
                                                                       "D5b recreated camera cold-starts without stale history") && ok;
                                                        }
                                                        if (cam_b_entity)
                                                            world->DestroyEntity(cam_b_entity->GetEntityID());
                                                    }

                                                    // Topology/binding change invalidates this batch entry's history.
                                                    ok = ok && RenderAndRead(world, camera, target, h_rb);
                                                    const uint64_t old_topology = batch->topology_generation;
                                                    batch->topology_generation = old_topology + 1u;
                                                    ok = ok && RenderAndRead(world, camera, target, h_rb);
                                                    scene::ModelBatchDecision htopo_dec{};
                                                    const bool htopo_ok = read_cur(htopo_dec);
                                                    GLogInfo("[ImpostorGpuBatchGPU] d5b topology state=%u ratio=%.4f hist=%u",
                                                             htopo_dec.state, htopo_dec.screen_ratio, htopo_dec.history_state);
                                                    ok = Check(htopo_ok
                                                            && htopo_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model),
                                                               "D5b topology change cold-starts history") && ok;
                                                    batch->topology_generation = old_topology;
                                                }

                                                reset_matrices();
                                                ConfigureCamera(camera, target, glm::vec3(20.0f, 0.0f, 0.0f),
                                                    glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 1.0f),
                                                    glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                                                Readback d5b_restore_rb;
                                                ok = ok && RenderAndRead(world, camera, target, d5b_restore_rb);
                                            }
                                        }
                                    }
                                }

                                batch->impostor_source_mode = old_source_mode;
                                batch->impostor_asset_uri = old_asset_uri;
                                batch->impostor_generate_model_uri = old_gen_uri;
                                batch->impostor_generate_spec = old_gen_spec;
                                batch->lod_enter_screen_ratio = old_enter;
                                batch->lod_exit_screen_ratio = old_exit;
                                ok = Check(ssbo_registry->Write(
                                    scene::GlobalSSBOType::ModelTemplatePool, template_id, auto_orig),
                                           "template bounds restore (auto external)") && ok;
                                Readback restored_auto_rb;
                                ok = ok && RenderAndRead(world, camera, target, restored_auto_rb);
                                scene::ModelBatchDecision restored_dec{};
                                scene::ModelBatchExtensionDesc restored_ext{};
                                const bool restored_read = read_auto_decision(restored_dec, restored_ext);
                                ok = Check(restored_read
                                        && restored_dec.state == static_cast<uint32_t>(scene::ModelBatchDecisionState::Model)
                                        && restored_dec.weight_q9 == 511u
                                        && CountLit(restored_auto_rb) == external_pixels,
                                           "restoring legacy external source returns to Model decision") && ok;

                                // R7 live opt-in producer wiring: real host tick drives
                                // on-demand generation from all-model to published proxy.
                                {
                                    const bool old_live = world->Runner().IsImpostorDemandLiveEnabled();
                                    world->Runner().SetImpostorDemandLiveEnabled(true);
                                    batch->impostor_source_mode = ModelBatchImpostorSourceMode::AutoGenerate;
                                    batch->impostor_asset_uri.Clear();
                                    batch->impostor_generate_model_uri =
                                        "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model";
                                    batch->impostor_generate_spec = old_gen_spec;
                                    batch->impostor_generate_spec.name = "LiveAutoExternal";
                                    batch->impostor_generate_spec.strategy =
                                        scene::impostor::ImpostorGenerationStrategy::OnDemand;
                                    batch->lod_enter_screen_ratio = 0.5f;
                                    batch->lod_exit_screen_ratio = 0.7f;
                                    ok = Check(ssbo_registry->Write(
                                        scene::GlobalSSBOType::ModelTemplatePool,
                                        template_id, auto_tpl_mod),
                                               "template bounds re-apply (live auto)") && ok;
                                    const uint64_t live_domain = batch_system->GetDemandProducerDomain();
                                    ModelBatchBuildSystem other_domain_probe("I42DemandDomainProbe");
                                    ok = Check(live_domain != 0u
                                            && other_domain_probe.GetDemandProducerDomain() != 0u
                                            && other_domain_probe.GetDemandProducerDomain() != live_domain,
                                               "R9 each ModelBatchBuildSystem owns a distinct demand producer domain") && ok;
                                    uint64_t live_ticket = 0u;
                                    bool first_model = false;
                                    bool published_ready = false;
                                    bool decision_impostor = false;
                                    uint64_t live_shared = 0u;
                                    uint64_t live_job = 0u;
                                    for (uint32_t lf = 0u; lf < 240u; ++lf)
                                    {
                                        Readback live_rb;
                                        if (!RenderAndRead(world, camera, target, live_rb))
                                            break;
                                        if (lf == 0u)
                                            first_model = CountLit(live_rb) > 64u;
                                        if (scene::impostor::ImpostorDemandCoordinator *coord =
                                                graphics->PeekImpostorDemandCoordinator())
                                        {
                                            uint64_t subscription_domain = 0u;
                                            uint64_t subscription_ticket = 0u;
                                            uint64_t subscription_shared = 0u;
                                            if (batch_system->GetDemandSubscription(
                                                    batch_eid, subscription_domain,
                                                    subscription_ticket, subscription_shared))
                                            {
                                                live_ticket = subscription_ticket;
                                                live_shared = subscription_shared;
                                                live_job = coord->FindSubscriptionJob(
                                                    subscription_domain, subscription_ticket);
                                            }
                                            if (live_shared != 0u && live_job != 0u)
                                            {
                                                scene::impostor::ImpostorJobInfo job_info{};
                                                SharedPtr<scene::impostor::ImpostorSnapshot> snap =
                                                    coord->GetSourceRegistry()
                                                        .AcquireSnapshot(live_shared);
                                                if (snap && snap->IsValid()
                                                 && coord->GetJobManager().GetJob(
                                                        live_job, job_info)
                                                 && job_info.ready_views > 0u)
                                                {
                                                    published_ready = true;
                                                    scene::ModelBatchDecision live_dec{};
                                                    scene::ModelBatchExtensionDesc live_ext{};
                                                    if (read_auto_decision(live_dec, live_ext))
                                                        decision_impostor =
                                                            live_dec.state == static_cast<uint32_t>(
                                                                scene::ModelBatchDecisionState::Impostor);
                                                    if (decision_impostor)
                                                        break;
                                                }
                                            }
                                        }
                                    }
                                    scene::impostor::ImpostorAutoSourceInput live_input{};
                                    const bool live_input_ok = batch_system->GetAutoSourceInput(
                                        batch_eid, live_input);
                                    scene::impostor::ImpostorJobInfo live_info{};
                                    bool live_job_info = false;
                                    uint32_t live_req = 0u, live_adv = 0u;
                                    if (scene::impostor::ImpostorDemandCoordinator *coord =
                                            graphics->PeekImpostorDemandCoordinator())
                                    {
                                        live_job_info = live_job != 0u
                                            && coord->GetJobManager().GetJob(live_job, live_info);
                                        live_req = coord->GetLastRequestedViewCount();
                                        live_adv = coord->GetLastAdvancedWork();
                                    }
                                    GLogInfo("[ImpostorGpuBatchGPU] r7 live first_model=%d shared=%llu job=%llu ready=%d impostor=%d upload=%u input_ok=%d input_status=%u spec_valid=%d job_info=%d status=%u reason=%u ready_views=%u/%u req=%u adv=%u",
                                             first_model ? 1 : 0,
                                             (unsigned long long)live_shared,
                                             (unsigned long long)live_job,
                                             published_ready ? 1 : 0, decision_impostor ? 1 : 0,
                                             static_cast<uint32_t>(batch_system->GetUploadState(batch_eid)),
                                             live_input_ok ? 1 : 0,
                                             static_cast<uint32_t>(live_input.status),
                                             live_input.spec_valid ? 1 : 0,
                                             live_job_info ? 1 : 0,
                                             static_cast<uint32_t>(live_info.status),
                                             static_cast<uint32_t>(live_info.reason),
                                             live_info.ready_views, live_info.total_views,
                                             live_req, live_adv);
                                    ok = Check(first_model && live_shared != 0u && live_job != 0u
                                            && published_ready && decision_impostor
                                            && live_job_info
                                            && live_info.ready_views > 0u
                                            && live_info.ready_views < live_info.total_views,
                                               "R7 live host tick generates only needed layers and publishes proxy") && ok;
                                    if (live_ticket != 0u)
                                        if (scene::impostor::ImpostorDemandCoordinator *coord =
                                                graphics->PeekImpostorDemandCoordinator())
                                            coord->Unsubscribe(live_domain, live_ticket);
                                    world->Runner().SetImpostorDemandLiveEnabled(old_live);
                                    batch->impostor_source_mode = old_source_mode;
                                    batch->impostor_asset_uri = old_asset_uri;
                                    batch->impostor_generate_model_uri = old_gen_uri;
                                    batch->impostor_generate_spec = old_gen_spec;
                                    batch->lod_enter_screen_ratio = old_enter;
                                    batch->lod_exit_screen_ratio = old_exit;
                                    ok = Check(ssbo_registry->Write(
                                        scene::GlobalSSBOType::ModelTemplatePool,
                                        template_id, auto_orig),
                                               "template bounds restore (live auto)") && ok;
                                    Readback live_restore_rb;
                                    ok = ok && RenderAndRead(world, camera, target, live_restore_rb);
                                }
                            }
                        }
                    }
                }

                // B6: second ECS context sharing the graphics device and the same
                // external matrix source must keep its state and outputs isolated.
                {
                    OffscreenWorldDesc desc2;
                    desc2.width = kSize;
                    desc2.height = kSize;
                    desc2.name = "ImpostorGpuBatchProbe2";
                    desc2.resource_prefix = "ImpostorGpuBatchProbe2";
                    desc2.has_depth = true;
                    host2 = OffscreenWorld::Create(graphics, app.GetECSContext(), desc2).release();
                    ECSContext *world2 = host2 ? host2->GetWorld() : nullptr;
                    IRenderTarget *target2 = host2 ? host2->GetRenderTarget() : nullptr;
                    ok = Check(world2 && target2, "second offscreen world creation") && ok;
                    if (world2 && target2)
                    {
                        EnsureCoreEcsSystems(world2, target2);
                        if (!world2->GetSystem<GPUCullSystem>())
                        {
                            auto gpu_cull2 = world2->RegisterSystem<GPUCullSystem>();
                            if (gpu_cull2)
                                gpu_cull2->Initialize(world2);
                        }
                        if (LightSystem *light2 = world2->GetSystem<LightSystem>().get())
                        {
                            const scene::LightRow *cur2 = light2->GetMainLight();
                            scene::LightRow row2 = cur2 ? *cur2 : scene::LightRow{};
                            row2.flags |= scene::kLightFlagEnabled;
                            row2.direction_intensity = math::Vector4f(1.0f, 0.0f, 0.0f, 1.4f);
                            row2.color_angle = math::Vector4f(1.0f, 1.0f, 1.0f, 8.0f);
                            light2->SetMainLight(row2);
                        }
                        Entity *camera2_entity = world2->CreateEntity<Entity>("ImpostorGpuBatchCamera2");
                        CameraComponent *camera2 = camera2_entity ? world2->GetOrCreateCamera(camera2_entity) : nullptr;
                        Entity *proto2 = world2->CreateEntity<Entity>("GpuBatchProto2");
                        PrimitiveAsset asset2(model_geo, &std_recipe, ::hgl::render::PrimitiveType::Triangles);
                        ecs::GeometryData *gd2 = proto2 ? world2->GetOrCreateGeometryData(proto2) : nullptr;
                        MaterialData *md2 = proto2 ? world2->RenderData().GetOrCreateMaterialData(proto2) : nullptr;
                        ok = Check(camera2 && proto2 && gd2 && md2, "second world fixture missing") && ok;
                        if (ok)
                        {
                            gd2->SetPrimitiveAsset(&asset2);
                            MaterialData::MaterialDataAuthoringResource rr2 = pbr_accessor.GetGlobalSSBOBinding();
                            ok = Check(md2->SetDataResource(rr2), "second prototype material binding") && ok;
                            ok = Check(IsValidTransformID(
                                world2->Spatial().CreateTransform(proto2->GetEntityID(), Mobility::Static)),
                                "second prototype transform") && ok;
                            ConfigureCamera(camera2, target2, glm::vec3(20.0f, 0.0f, 0.0f), glm::vec3(0.0f),
                                            glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                            Readback proto2_rb;
                            ok = ok && RenderAndRead(world2, camera2, target2, proto2_rb);
                            ok = ok && RenderAndRead(world2, camera2, target2, proto2_rb);
                            GPUModelRefComponent *proto2_ref = proto2->GetComponent<GPUModelRefComponent>();
                            ok = Check(proto2_ref && CountLit(proto2_rb) > 64u, "second prototype renders") && ok;
                            if (proto2_ref)
                            {
                                world2->Spatial().SetEntityVisible(proto2->GetEntityID(), false);
                                Entity *batch2_entity = world2->CreateEntity<Entity>("GpuBatchEntity2");
                                GPUInstancedModelBatchComponent *batch2 = batch2_entity
                                    ? batch2_entity->AddComponent<GPUInstancedModelBatchComponent>() : nullptr;
                                ok = Check(batch2 != nullptr, "second batch component mount") && ok;
                                if (batch2)
                                {
                                    batch2->template_id = proto2_ref->GetTemplateID();
                                    if (const MaterialRuntimeSlot *slot2 =
                                            world2->RenderData().GetMaterialRuntimeSlot(proto2->GetEntityID()))
                                        batch2->material_runtime_row = slot2->row;
                                    batch2->device_matrices = external_matrices;
                                    batch2->device_instance_count = 2u;
                                    ok = Check(IsValidTransformID(world2->Spatial().CreateTransform(
                                        batch2_entity->GetEntityID(), Mobility::Static)),
                                        "second batch entity transform") && ok;
                                    Readback w2_rb;
                                    ok = ok && RenderAndRead(world2, camera2, target2, w2_rb);
                                    ok = ok && RenderAndRead(world2, camera2, target2, w2_rb);
                                    GLogInfo("[ImpostorGpuBatchGPU] second world pixels=%u tpl2=%u",
                                             CountLit(w2_rb), proto2_ref->GetTemplateID());
                                    ok = Check(CountLit(w2_rb) > 64u, "second context renders shared source") && ok;

                                    GPUCullSystem *cull1 = world->GetSystem<GPUCullSystem>().get();
                                    GPUCullSystem *cull2 = world2->GetSystem<GPUCullSystem>().get();
                                    ok = Check(cull1 && cull2 && cull1 != cull2
                                            && cull1->GetModelExpansionArenaAddress(0u, 0u)
                                               != cull2->GetModelExpansionArenaAddress(0u, 0u),
                                               "contexts own distinct cull systems and arena regions") && ok;
                                    if (cull1 && cull2)
                                    {
                                        const EntityID batch2_eid = batch2_entity->GetEntityID();
                                        const uint32_t slot2 = world2->Runner().GetFrameIndex() % GPUCullSystem::kCullSubmissionSlots;
                                        const uint32_t slot1 = world->Runner().GetFrameIndex() % GPUCullSystem::kCullSubmissionSlots;
                                        scene::ModelBatchExtensionDesc e2{};
                                        scene::ModelBatchExtensionDesc e1{};
                                        cull2->GetModelBatchExtension(0u, static_cast<uint32_t>(batch2_eid.index), e2);
                                        cull1->GetModelBatchExtension(0u, static_cast<uint32_t>(batch_eid.index), e1);
                                        scene::ModelBatchDecision d2{};
                                        scene::ModelBatchDecision d1{};
                                        const bool r2 = cull2->ReadbackModelBatchDecision(
                                            slot2, 0u, static_cast<uint32_t>(e2.reserved), d2);
                                        const bool r1 = cull1->ReadbackModelBatchDecision(
                                            slot1, 0u, static_cast<uint32_t>(e1.reserved), d1);
                                        GLogInfo("[ImpostorGpuBatchGPU] contexts e1_valid=%u d1_weight=%u e2_valid=%u d2_weight=%u",
                                                 (e1.version_flags >> 16) & 1u, d1.weight_q9,
                                                 (e2.version_flags >> 16) & 1u, d2.weight_q9);
                                        ok = Check(r1 && r2
                                                && ((e1.version_flags >> 16) & 1u) != 0u
                                                && ((e2.version_flags >> 16) & 1u) != 0u
                                                && d1.weight_q9 == 511u && d2.weight_q9 == 511u,
                                                   "two contexts classify independently without output cross-talk") && ok;

                                        // Clearing world2 must not clear world1's extension/decision.
                                        batch2->device_instance_count = 0u;
                                        Readback w2_disabled_rb;
                                        ok = ok && RenderAndRead(world2, camera2, target2, w2_disabled_rb);
                                        ok = Check(CountLit(w2_disabled_rb) == 0u, "second context disabled batch clears pixels") && ok;
                                        cull2->GetModelBatchExtension(0u, static_cast<uint32_t>(batch2_eid.index), e2);
                                        cull1->GetModelBatchExtension(0u, static_cast<uint32_t>(batch_eid.index), e1);
                                        scene::ModelBatchDecision d2_after{};
                                        scene::ModelBatchDecision d1_after{};
                                        const bool r2a = cull2->ReadbackModelBatchDecision(
                                            slot2, 0u, static_cast<uint32_t>(e2.reserved), d2_after);
                                        const bool r1a = cull1->ReadbackModelBatchDecision(
                                            slot1, 0u, static_cast<uint32_t>(e1.reserved), d1_after);
                                        ok = Check(r1a && r2a
                                                && ((e2.version_flags >> 16) & 1u) == 0u
                                                && d2_after.weight_q9 == 0u
                                                && ((e1.version_flags >> 16) & 1u) != 0u
                                                && d1_after.weight_q9 == 511u,
                                                   "clearing one context leaves the other context output intact") && ok;

                                        // R11: two ECSContexts sharing one GraphicsContext must isolate
                                        // demand identities, pump at most once per host token, and
                                        // share the context feedback quota without refund on release.
                                        ModelBatchBuildSystem *batch_system2 =
                                            world2->GetSystem<ModelBatchBuildSystem>().get();
                                        const uint32_t template_id2 = proto2_ref->GetTemplateID();
                                        Entity *alias1_entity = world->CreateEntity<Entity>("R11Alias1");
                                        Entity *alias2_entity = world2->CreateEntity<Entity>("R11Alias2");
                                        uint32_t align_guard = 0u;
                                        while (alias1_entity && alias2_entity
                                            && alias1_entity->GetEntityID().index
                                               != alias2_entity->GetEntityID().index
                                            && align_guard++ < 4096u)
                                        {
                                            if (alias1_entity->GetEntityID().index
                                                < alias2_entity->GetEntityID().index)
                                                alias1_entity = world->CreateEntity<Entity>("R11Pad1");
                                            else
                                                alias2_entity = world2->CreateEntity<Entity>("R11Pad2");
                                        }
                                        while (alias1_entity && alias2_entity
                                            && alias1_entity->GetEntityID() != alias2_entity->GetEntityID()
                                            && align_guard++ < 4096u)
                                        {
                                            if (alias1_entity->GetEntityID().generation
                                                < alias2_entity->GetEntityID().generation)
                                            {
                                                world->DestroyEntity(alias1_entity);
                                                alias1_entity = world->CreateEntity<Entity>("R11Alias1");
                                            }
                                            else
                                            {
                                                world2->DestroyEntity(alias2_entity);
                                                alias2_entity = world2->CreateEntity<Entity>("R11Alias2");
                                            }
                                        }
                                        Entity *alias3_entity = world2->CreateEntity<Entity>("R11Alias3");
                                        GPUInstancedModelBatchComponent *alias_batch1 = alias1_entity
                                            ? alias1_entity->AddComponent<GPUInstancedModelBatchComponent>() : nullptr;
                                        GPUInstancedModelBatchComponent *alias_batch2 = alias2_entity
                                            ? alias2_entity->AddComponent<GPUInstancedModelBatchComponent>() : nullptr;
                                        GPUInstancedModelBatchComponent *alias_batch3 = alias3_entity
                                            ? alias3_entity->AddComponent<GPUInstancedModelBatchComponent>() : nullptr;
                                        const bool alias_fixture = alias_batch1 && alias_batch2 && alias_batch3
                                            && alias1_entity && alias2_entity && alias3_entity
                                            && alias1_entity->GetEntityID() == alias2_entity->GetEntityID()
                                            && batch_system && batch_system2
                                            && batch_system->GetDemandProducerDomain() != 0u
                                            && batch_system2->GetDemandProducerDomain() != 0u
                                            && batch_system->GetDemandProducerDomain()
                                               != batch_system2->GetDemandProducerDomain();
                                        GLogInfo("[ImpostorGpuBatchGPU] r11 fixture b1=%d b2=%d b3=%d e1=%d e2=%d e3=%d id1=(%u,%u) id2=(%u,%u) id3=(%u,%u) bs1=%u bs2=%u d1=%llu d2=%llu align=%u",
                                                 alias_batch1 ? 1 : 0, alias_batch2 ? 1 : 0, alias_batch3 ? 1 : 0,
                                                 alias1_entity ? 1 : 0, alias2_entity ? 1 : 0, alias3_entity ? 1 : 0,
                                                 alias1_entity ? alias1_entity->GetEntityID().index : UINT32_MAX,
                                                 alias1_entity ? alias1_entity->GetEntityID().generation : 0u,
                                                 alias2_entity ? alias2_entity->GetEntityID().index : UINT32_MAX,
                                                 alias2_entity ? alias2_entity->GetEntityID().generation : 0u,
                                                 alias3_entity ? alias3_entity->GetEntityID().index : UINT32_MAX,
                                                 alias3_entity ? alias3_entity->GetEntityID().generation : 0u,
                                                 batch_system ? 1 : 0, batch_system2 ? 1 : 0,
                                                 (unsigned long long)(batch_system ? batch_system->GetDemandProducerDomain() : 0u),
                                                 (unsigned long long)(batch_system2 ? batch_system2->GetDemandProducerDomain() : 0u),
                                                 align_guard);
                                        ok = Check(alias_fixture,
                                                "R11 dual contexts align same EntityID and own distinct producer domains") && ok;
                                        if (alias_fixture)
                                        {
                                            scene::ssbo::ModelTemplateRow alias_saved_tpl1{};
                                            scene::ssbo::ModelTemplateRow alias_saved_tpl2{};
                                            bool alias_have_tpl1 = false;
                                            bool alias_have_tpl2 = false;
                                            if (const auto *row = ssbo_registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
                                                    scene::GlobalSSBOType::ModelTemplatePool, template_id))
                                            {
                                                alias_saved_tpl1 = *row;
                                                alias_have_tpl1 = true;
                                                scene::ssbo::ModelTemplateRow mod = *row;
                                                mod.local_bound_center_radius = math::Vector4f(0.0f, 0.0f, 0.0f, 1.7f);
                                                mod.local_bound_extents = math::Vector4f(1.0f, 1.0f, 1.0f, 0.0f);
                                                ok = Check(ssbo_registry->Write(
                                                    scene::GlobalSSBOType::ModelTemplatePool,
                                                    template_id, mod), "R11 alias template1 bounds") && ok;
                                            }
                                            if (template_id2 != template_id)
                                            {
                                                if (const auto *row = ssbo_registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
                                                        scene::GlobalSSBOType::ModelTemplatePool, template_id2))
                                                {
                                                    alias_saved_tpl2 = *row;
                                                    alias_have_tpl2 = true;
                                                    scene::ssbo::ModelTemplateRow mod = *row;
                                                    mod.local_bound_center_radius = math::Vector4f(0.0f, 0.0f, 0.0f, 1.7f);
                                                    mod.local_bound_extents = math::Vector4f(1.0f, 1.0f, 1.0f, 0.0f);
                                                    ok = Check(ssbo_registry->Write(
                                                        scene::GlobalSSBOType::ModelTemplatePool,
                                                        template_id2, mod), "R11 alias template2 bounds") && ok;
                                                }
                                            }
                                            const AnsiString alias_model_uri =
                                                "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model";
                                            scene::impostor::ImpostorGenerateSpec alias_spec_a;
                                            alias_spec_a.name = "DualAliasA";
                                            alias_spec_a.width = 64u;
                                            alias_spec_a.height = 64u;
                                            alias_spec_a.strategy =
                                                scene::impostor::ImpostorGenerationStrategy::OnDemand;
                                            scene::impostor::ImpostorGenerateSpec alias_spec_b = alias_spec_a;
                                            alias_spec_b.name = "DualAliasB";
                                            alias_spec_b.width = 32u;
                                            alias_spec_b.height = 32u;

                                            const auto configure_alias = [&](GPUInstancedModelBatchComponent *b,
                                                                             const uint32_t tpl,
                                                                             const uint32_t material_row,
                                                                             const scene::impostor::ImpostorGenerateSpec &spec)
                                            {
                                                b->template_id = tpl;
                                                b->material_runtime_row = material_row;
                                                b->cpu_matrices.Add(math::Matrix4f(1.0f));
                                                b->impostor_source_mode = ModelBatchImpostorSourceMode::AutoGenerate;
                                                b->impostor_asset_uri.Clear();
                                                b->impostor_generate_model_uri = alias_model_uri;
                                                b->impostor_generate_spec = spec;
                                                b->lod_enter_screen_ratio = 0.5f;
                                                b->lod_exit_screen_ratio = 0.7f;
                                            };
                                            uint32_t material_row1 = 0xFFFFFFFFu;
                                            uint32_t material_row2 = 0xFFFFFFFFu;
                                            if (const MaterialRuntimeSlot *slot1 =
                                                    world->RenderData().GetMaterialRuntimeSlot(proto->GetEntityID()))
                                                material_row1 = slot1->row;
                                            if (const MaterialRuntimeSlot *slot2 =
                                                    world2->RenderData().GetMaterialRuntimeSlot(proto2->GetEntityID()))
                                                material_row2 = slot2->row;
                                            configure_alias(alias_batch1, template_id, material_row1, alias_spec_a);
                                            configure_alias(alias_batch2, template_id2, material_row2, alias_spec_b);
                                            configure_alias(alias_batch3, template_id2, material_row2, alias_spec_a);
                                            ok = Check(IsValidTransformID(world->Spatial().CreateTransform(
                                                    alias1_entity->GetEntityID(), Mobility::Static))
                                                    && IsValidTransformID(world2->Spatial().CreateTransform(
                                                        alias2_entity->GetEntityID(), Mobility::Static))
                                                    && IsValidTransformID(world2->Spatial().CreateTransform(
                                                        alias3_entity->GetEntityID(), Mobility::Static)),
                                                       "R11 alias transforms") && ok;

                                            const bool old_live1 = world->Runner().IsImpostorDemandLiveEnabled();
                                            const bool old_live2 = world2->Runner().IsImpostorDemandLiveEnabled();
                                            world->Runner().SetImpostorDemandLiveEnabled(true);
                                            world2->Runner().SetImpostorDemandLiveEnabled(true);

                                            Readback alias_rb1, alias_rb2;
                                            ok = ok && RenderOnceAndRead(world, camera, target, alias_rb1);
                                            ok = ok && RenderOnceAndRead(world2, camera2, target2, alias_rb2);

                                            scene::impostor::ImpostorAutoSourceInput in1{}, in2{}, in3{};
                                            const bool o1 = batch_system->GetAutoSourceInput(
                                                alias1_entity->GetEntityID(), in1);
                                            const bool o2 = batch_system2->GetAutoSourceInput(
                                                alias2_entity->GetEntityID(), in2);
                                            const bool o3 = batch_system2->GetAutoSourceInput(
                                                alias3_entity->GetEntityID(), in3);
                                            GLogInfo("[ImpostorGpuBatchGPU] r11 auto o=%d/%d/%d status=%u/%u/%u valid=%d/%d/%d bounds=%d/%d/%d upload=%u/%u/%u live=%d/%d",
                                                     o1 ? 1 : 0, o2 ? 1 : 0, o3 ? 1 : 0,
                                                     static_cast<uint32_t>(in1.status), static_cast<uint32_t>(in2.status),
                                                     static_cast<uint32_t>(in3.status), in1.spec_valid ? 1 : 0,
                                                     in2.spec_valid ? 1 : 0, in3.spec_valid ? 1 : 0,
                                                     in1.bounds_trusted ? 1 : 0, in2.bounds_trusted ? 1 : 0,
                                                     in3.bounds_trusted ? 1 : 0,
                                                     static_cast<uint32_t>(batch_system->GetUploadState(alias1_entity->GetEntityID())),
                                                     static_cast<uint32_t>(batch_system2->GetUploadState(alias2_entity->GetEntityID())),
                                                     static_cast<uint32_t>(batch_system2->GetUploadState(alias3_entity->GetEntityID())),
                                                     world->Runner().IsImpostorDemandLiveEnabled() ? 1 : 0,
                                                     world2->Runner().IsImpostorDemandLiveEnabled() ? 1 : 0);
                                            uint64_t d1 = 0u, t1 = 0u, s1 = 0u;
                                            uint64_t d2a = 0u, t2a = 0u, s2a = 0u;
                                            uint64_t d3 = 0u, t3 = 0u, s3 = 0u;
                                            const bool bound1 = batch_system->GetDemandSubscription(
                                                alias1_entity->GetEntityID(), d1, t1, s1);
                                            const bool bound2 = batch_system2->GetDemandSubscription(
                                                alias2_entity->GetEntityID(), d2a, t2a, s2a);
                                            const bool bound3 = batch_system2->GetDemandSubscription(
                                                alias3_entity->GetEntityID(), d3, t3, s3);
                                            scene::impostor::ImpostorDemandCoordinator *coord =
                                                graphics->PeekImpostorDemandCoordinator();
                                            const uint64_t j1 = coord
                                                ? coord->FindSubscriptionJob(d1, t1) : 0u;
                                            const uint64_t j2 = coord
                                                ? coord->FindSubscriptionJob(d2a, t2a) : 0u;
                                            const uint64_t j3 = coord
                                                ? coord->FindSubscriptionJob(d3, t3) : 0u;
                                            GLogInfo("[ImpostorGpuBatchGPU] r11 subscriptions b1=%d d1=%llu t1=%llu s1=%llu j1=%llu b2=%d d2a=%llu t2a=%llu s2a=%llu j2=%llu b3=%d d3=%llu t3=%llu s3=%llu j3=%llu",
                                                     bound1 ? 1 : 0, (unsigned long long)d1, (unsigned long long)t1,
                                                     (unsigned long long)s1, (unsigned long long)j1,
                                                     bound2 ? 1 : 0, (unsigned long long)d2a, (unsigned long long)t2a,
                                                     (unsigned long long)s2a, (unsigned long long)j2,
                                                     bound3 ? 1 : 0, (unsigned long long)d3, (unsigned long long)t3,
                                                     (unsigned long long)s3, (unsigned long long)j3);
                                            ok = Check(bound1 && bound2 && bound3 && coord
                                                    && d1 == batch_system->GetDemandProducerDomain()
                                                    && d2a == batch_system2->GetDemandProducerDomain()
                                                    && d3 == batch_system2->GetDemandProducerDomain()
                                                    && t1 != 0u && t2a != 0u && t3 != 0u
                                                    && t1 != t2a && t1 != t3 && t2a != t3
                                                    && j1 != 0u && j2 != 0u && j3 != 0u
                                                    && s1 != s2a && j1 != j2
                                                    && s3 == s1 && j3 == j1,
                                                       "R11 same EntityID different sources isolate jobs; same source shares source/job with distinct tickets") && ok;

                                            if (coord && bound1 && bound2 && bound3)
                                            {
                                                uint32_t demand_words[scene::impostor::kImpostorDemandWordCount] = {};
                                                demand_words[0] = (1u << 1u) | (1u << 2u);
                                                ok = Check(coord->SetSubscriptionDemand(d1, t1, demand_words, 4u)
                                                        && coord->SetSubscriptionDemand(d2a, t2a, demand_words, 4u),
                                                           "R11 dual-world demand queues") && ok;

                                                const auto render_same_token = [&](ECSContext *w,
                                                                                   CameraComponent *cam,
                                                                                   IRenderTarget *rt) -> bool
                                                {
                                                    TargetPassRequest req{};
                                                    req.target = rt;
                                                    req.camera = cam;
                                                    req.delta_time = 0.016f;
                                                    req.use_target_clear = false;
                                                    req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
                                                    cam->matrix_dirty = true;
                                                    return w->RenderTo(req);
                                                };
                                                const uint64_t outer_epoch1 = world->Runner().GetOuterFrameEpoch();
                                                const uint64_t outer_epoch2 = world2->Runner().GetOuterFrameEpoch();
                                                const uint64_t host_token = graphics->BeginImpostorHostFrame();
                                                const bool render_same_1 = host_token != 0u
                                                    && render_same_token(world, camera, target);
                                                const uint32_t token_work1 = coord->GetLastAdvancedWork();
                                                const uint32_t token_pumped1 = static_cast<uint32_t>(coord->GetLastPumpedEpoch());
                                                const uint32_t token_ready1 = coord->GetLastRequestedViewCount();
                                                scene::impostor::ImpostorJobInfo job_before_hold;
                                                coord->GetJobManager().GetJob(j1, job_before_hold);
                                                const bool render_same_2 =
                                                    render_same_token(world2, camera2, target2);
                                                const uint32_t token_work2 = coord->GetLastAdvancedWork();
                                                scene::impostor::ImpostorJobInfo job_after_hold;
                                                coord->GetJobManager().GetJob(j1, job_after_hold);
                                                const uint32_t used_same_token = coord->GetFeedbackLedger().GetUsedPackets();
                                                const uint32_t used_same_bytes = coord->GetFeedbackLedger().GetUsedBytes();

                                                scene::impostor::ImpostorFeedbackLedger &shared_ledger =
                                                    coord->GetFeedbackLedger();
                                                shared_ledger.BeginHostFrame(host_token);
                                                const uint32_t ledger_used_before = shared_ledger.GetUsedPackets();
                                                const bool shared_reg = shared_ledger.RegisterProducer(d1, 0xFFFF0001u)
                                                    && shared_ledger.RegisterProducer(d2a, 0xFFFF0002u);
                                                const uint32_t shared_g1 = shared_ledger.Reserve(
                                                    host_token, d1, 0xFFFF0001u, 16u);
                                                const uint32_t shared_g2 = shared_ledger.Reserve(
                                                    host_token, d2a, 0xFFFF0002u, 16u);
                                                const uint32_t ledger_used_granted = shared_ledger.GetUsedPackets();
                                                const bool shared_unreg = shared_ledger.UnregisterProducer(d2a, 0xFFFF0002u);
                                                const uint32_t ledger_used_after_unreg = shared_ledger.GetUsedPackets();
                                                const bool shared_rereg = shared_ledger.RegisterProducer(d1, 0xFFFF0003u);
                                                const uint32_t shared_g3 = shared_ledger.Reserve(
                                                    host_token, d1, 0xFFFF0003u, 16u);
                                                const uint32_t ledger_used_final = shared_ledger.GetUsedPackets();
                                                const bool shared_quota_ok = shared_reg && shared_unreg && shared_rereg
                                                    && shared_g1 + shared_g2 <= 16u - ledger_used_before
                                                    && ledger_used_granted == ledger_used_before + shared_g1 + shared_g2
                                                    && ledger_used_after_unreg == ledger_used_granted
                                                    && ledger_used_final == ledger_used_granted + shared_g3
                                                    && ledger_used_final <= 16u
                                                    && shared_g3 <= 16u - ledger_used_granted;
                                                shared_ledger.UnregisterProducer(d1, 0xFFFF0001u);
                                                shared_ledger.UnregisterProducer(d1, 0xFFFF0003u);

                                                const uint64_t next_token = graphics->BeginImpostorHostFrame();
                                                const bool render_next = next_token != 0u && next_token != host_token
                                                    && render_same_token(world2, camera2, target2);
                                                const uint32_t next_work = coord->GetLastAdvancedWork();
                                                const uint64_t next_pumped = coord->GetLastPumpedEpoch();
                                                GLogInfo("[ImpostorGpuBatchGPU] r11 host token outer_epoch1=%llu outer_epoch2=%llu token=%llu work1=%u req1=%u work2=%u next_token=%llu next_work=%u next_pumped=%llu job_cap=%llu/%llu used=%u bytes=%u shared_g=%u/%u/%u shared_used=%u/%u/%u",
                                                         (unsigned long long)outer_epoch1, (unsigned long long)outer_epoch2,
                                                         (unsigned long long)host_token, token_work1, token_ready1,
                                                         token_work2, (unsigned long long)next_token, next_work,
                                                         (unsigned long long)next_pumped,
                                                         (unsigned long long)job_before_hold.capture_attempts,
                                                         (unsigned long long)job_after_hold.capture_attempts,
                                                         used_same_token, used_same_bytes,
                                                         shared_g1, shared_g2, shared_g3,
                                                         ledger_used_before, ledger_used_after_unreg, ledger_used_final);
                                                ok = Check(render_same_1 && render_same_2 && render_next
                                                        && outer_epoch1 != outer_epoch2
                                                        && token_pumped1 == static_cast<uint32_t>(host_token)
                                                        && token_work1 <= coord->GetMaxCapturesPerStep()
                                                        && token_work2 == 0u
                                                        && job_before_hold.capture_attempts == job_after_hold.capture_attempts
                                                        && next_pumped == next_token
                                                        && next_work <= coord->GetMaxCapturesPerStep()
                                                        && used_same_token <= scene::impostor::kImpostorDemandMaxPackets
                                                        && used_same_bytes <= scene::impostor::kImpostorDemandFrameBytes
                                                        && shared_quota_ok
                                                        && coord->GetFeedbackLedger().GetHostFrameToken() == next_token,
                                                           "R11 same host token pumps once across desynced runners; next token advances; shared ledger stays within 16 packets") && ok;

                                                coord->Unsubscribe(d1, t1);
                                                coord->Unsubscribe(d2a, t2a);
                                                coord->Unsubscribe(d3, t3);
                                            }

                                            world->Runner().SetImpostorDemandLiveEnabled(old_live1);
                                            world2->Runner().SetImpostorDemandLiveEnabled(old_live2);
                                            if (alias_have_tpl1)
                                                ssbo_registry->Write(scene::GlobalSSBOType::ModelTemplatePool,
                                                                     template_id, alias_saved_tpl1);
                                            if (alias_have_tpl2)
                                                ssbo_registry->Write(scene::GlobalSSBOType::ModelTemplatePool,
                                                                     template_id2, alias_saved_tpl2);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "prepare close failed") && ok;
    if (host2)
    {
        AnsiString reason2;
        if (!host2->DestroyDependents(reason2))
        {
            GLogError("[ImpostorGpuBatchGPU] second DestroyDependents failed: %s", reason2.c_str());
            host2.Discard();
            ok = false;
        }
    }
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError("[ImpostorGpuBatchGPU] DestroyDependents failed: %s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    if (::hgl::render::vulkan::Device *device = app.GetDevice())
        device->WaitIdle();
    if (managed_matrix_handle.IsValid())
    {
        if (BufferManager *manager = graphics ? graphics->GetBufferManager() : nullptr)
            manager->ReleaseDeviceBuffer(managed_matrix_handle);
        managed_matrix_handle = BufferHandle{};
    }
    if (external_matrices)
    {
        BufferLifecycleAccess::Destroy(external_matrices);
        external_matrices = nullptr;
    }
    ok = Check(app.Close().IsTerminalSuccess(), "close failed") && ok;
    if (ok)
        GLogInfo(u8"=== TestImpostorGpuBatchGPU passed ===");
    return ok ? 0 : 1;
}



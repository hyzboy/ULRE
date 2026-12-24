// F7 formal measurement driver for DynamicMesh PerItem vs Composite A/B trials.
// The driver runs the real offscreen world and DynamicMeshRenderPipeline, records
// wall-time samples through RunBenchmarkABBA + BenchmarkRawLogger, and writes reports
// that are independently recomputed by VerifyBenchmarkReport from the raw stream.
//
// This tool is a benchmark harness, not a production Composite entry point. The
// production pipeline still accepts PerItem only; Composite is selected through the
// explicit test access used by the F7 fixture.

#include <hgl/app/AppFramework.h>
#include <hgl/core/ProfileBenchmark.h>
#include <hgl/core/ProfileBenchmarkText.h>
#include <hgl/core/ProfileFrameStore.h>
#include <hgl/core/ProfilePolicy.h>
#include <hgl/ecs/support/render/RenderProfileRuntime.h>
#include <hgl/render/vulkan/DeviceRuntimeState.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/VKFrameSubmission.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraComponent.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/components/DynamicMeshComponent.h>
#include <hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/world/assembly/OffscreenWorld.h>
#include <hgl/math/Projection.h>
#include <hgl/time/Time.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/util/hash/FNV1a.h>
#include <hgl/io/FileOutputStream.h>

#include <stdlib.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#endif

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::world;
using namespace hgl::render::vulkan;
using namespace hgl::profile;

namespace hgl::ecs
{
    struct DynamicMeshTestAccess
    {
        static bool SetVersionUseModeForTesting(DynamicMeshRenderPipeline &pipeline,
                                                const DynamicMeshRenderPipeline::VersionUseMode mode)
        {
            return pipeline.SetVersionUseModeForTesting(mode);
        }
    };
}

namespace
{
    constexpr uint32_t kMeshCount = 16u;
    constexpr uint32_t kTrianglesPerMesh = 1024u;
    constexpr uint32_t kIndicesPerMesh = kTrianglesPerMesh * 3u;

    struct PendingSample
    {
        BenchmarkSample sample;
        FrameKey render_key;
        bool gpu_complete = false;
    };

    struct IndexCounters
    {
        bool valid = false;
        uint64_t registers = 0;
        uint64_t queries = 0;
        uint64_t forgets = 0;
    };

    struct ProcessMemorySnapshot
    {
        uint64_t private_bytes = 0;
        uint64_t peak_working_set_bytes = 0;
        bool valid = false;
    };

    struct F7ValidationSink final : public ::hgl::render::vulkan::VKDebugOut
    {
        uint32_t *errors = nullptr;
        uint32_t *callbacks = nullptr;

        F7ValidationSink(uint32_t *error_count, uint32_t *callback_count)
            : errors(error_count), callbacks(callback_count) {}

        bool Init(VkInstance instance) override
        {
            const bool ok = VKDebugOut::Init(instance);
            if (callbacks)
                *callbacks = ok ? 1u : 0u;
            return ok;
        }

        VkBool32 OnDebugUtilsMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                     VkDebugUtilsMessageTypeFlagsEXT type,
                                     const VkDebugUtilsMessengerCallbackDataEXT *data) override
        {
            if (errors && (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT))
                ++*errors;
            return VKDebugOut::OnDebugUtilsMessage(severity, type, data);
        }

        VkBool32 OnDebugReport(VkDebugReportFlagsEXT flags, VkDebugReportObjectTypeEXT object_type,
                               uint64_t source, size_t location, int32_t code,
                               const char *layer, const char *message) override
        {
            if (errors && (flags & VK_DEBUG_REPORT_ERROR_BIT_EXT))
                ++*errors;
            return VKDebugOut::OnDebugReport(flags, object_type, source, location, code, layer, message);
        }
    };

    struct EquivalenceSegment
    {
        uint32_t block = 0u;
        uint32_t ordinal = 0u;
        uint32_t variant = 0u;
        uint64_t sample_draw_records = 0u;
        uint64_t sample_draw_groups = 0u;
        uint64_t sample_shared_use_requests = 0u;
        uint32_t max_pending_retirement = 0u;
        uint64_t color_hash = 0u;
        uint64_t depth_hash = 0u;
        uint64_t color_bytes = 0u;
        uint64_t depth_bytes = 0u;
        uint32_t color_width = 0u;
        uint32_t color_height = 0u;
        uint32_t depth_width = 0u;
        uint32_t depth_height = 0u;
    };

    bool SameEquivalence(const EquivalenceSegment &a, const EquivalenceSegment &b)
    {
        return a.sample_draw_records == b.sample_draw_records &&
               a.sample_draw_groups == b.sample_draw_groups &&
               a.sample_shared_use_requests == b.sample_shared_use_requests &&
               a.color_hash == b.color_hash && a.depth_hash == b.depth_hash &&
               a.color_bytes == b.color_bytes && a.depth_bytes == b.depth_bytes &&
               a.color_width == b.color_width && a.color_height == b.color_height &&
               a.depth_width == b.depth_width && a.depth_height == b.depth_height;
    }

    ProcessMemorySnapshot ReadProcessMemorySnapshot()
    {
        ProcessMemorySnapshot out;
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS_EX counters{};
        if (GetProcessMemoryInfo(GetCurrentProcess(),
                                 reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters),
                                 sizeof(counters)))
        {
            out.private_bytes = static_cast<uint64_t>(counters.PrivateUsage);
            out.peak_working_set_bytes = static_cast<uint64_t>(counters.PeakWorkingSetSize);
            out.valid = true;
        }
#endif
        return out;
    }

    uint64_t SumCpuMetric(const hgl::profile::ProfileMergedFrame &frame,
                          const hgl::ecs::profile::RenderProfileMetric metric)
    {
        const MetricID target = hgl::ecs::profile::RenderMetricID(metric);
        uint64_t total = 0;
        for (int i = 0; i < frame.spans.GetCount(); ++i)
        {
            const ProfileSpan &span = frame.spans[i];
            if (span.metric != target || span.open || span.end_ns < span.begin_ns ||
                span.status.state != SampleState::Complete)
                continue;
            total += span.end_ns - span.begin_ns;
        }
        return total;
    }

    bool CaptureCpuTelemetry(const FrameSnapshot &snapshot, BenchmarkSample &out)
    {
        if (!snapshot.key.IsValid() ||
            snapshot.source_status[static_cast<uint32>(ProfileSource::Cpu)].state != SampleState::Complete)
            return false;
        const ProfileMergedFrame &cpu = snapshot.source_data[static_cast<uint32>(ProfileSource::Cpu)];
        if (cpu.spans.GetCount() == 0)
            return false;
        using hgl::ecs::profile::RenderProfileMetric;
        out.build_ns = SumCpuMetric(cpu, RenderProfileMetric::ElementBuild);
        out.register_use_ns = SumCpuMetric(cpu, RenderProfileMetric::ElementRegisterUse);
        out.record_ns = SumCpuMetric(cpu, RenderProfileMetric::ElementRecord);
        out.retire_ns = SumCpuMetric(cpu, RenderProfileMetric::ElementRetire);
        const uint64_t batch_ns = SumCpuMetric(cpu, RenderProfileMetric::ElementBatch);
        const uint64_t execute_ns = SumCpuMetric(cpu, RenderProfileMetric::ElementExecute);
        out.cpu_ns = batch_ns + execute_ns + out.retire_ns;
        return execute_ns > 0u;
    }

    bool RefreshGpuTelemetry(const hgl::profile::ProfileFrameStore &store, PendingSample &pending)
    {
        if (pending.gpu_complete)
            return true;
        if (!pending.render_key.IsValid())
            return false;
        FrameSnapshot snapshot{};
        if (!store.GetSnapshot(pending.render_key, snapshot))
            return false;
        const SampleStatus status = snapshot.source_status[static_cast<uint32>(ProfileSource::Gpu)];
        if (status.state != SampleState::Complete)
            return false;
        const ProfileMergedFrame &gpu = snapshot.source_data[static_cast<uint32>(ProfileSource::Gpu)];
        const MetricID pass_metric = hgl::ecs::profile::RenderMetricID(
            hgl::ecs::profile::RenderProfileMetric::PassExecute);
        uint64_t gpu_ns = 0;
        bool found = false;
        for (int i = 0; i < gpu.aggregates.GetCount(); ++i)
        {
            const ProfileAggregate &aggregate = gpu.aggregates[i];
            if (aggregate.metric == pass_metric && aggregate.status.state == SampleState::Complete)
            {
                gpu_ns = aggregate.value;
                found = true;
                break;
            }
        }
        if (!found || gpu_ns == 0u)
            return false;
        pending.sample.gpu_ns = gpu_ns;
        pending.gpu_complete = true;
        return true;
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

    void BuildMesh(ValueArray<DynamicMeshVertex> &vertices, ValueArray<uint32_t> &indices,
                   const float dx_offset, const float r, const float g, const float b)
    {
        vertices.Reserve(static_cast<int>(kIndicesPerMesh));
        indices.Reserve(static_cast<int>(kIndicesPerMesh));
        for (uint32_t t = 0u; t < kTrianglesPerMesh; ++t)
        {
            const uint32_t base = static_cast<uint32_t>(vertices.GetCount());
            const float dx = static_cast<float>(t % 8u) * 0.01f + dx_offset;
            vertices.Add(MakeVertex(-1.0f + dx, 0.0f, -1.0f, r, g, b));
            vertices.Add(MakeVertex( 1.0f + dx, 0.0f, -1.0f, r, g, b));
            vertices.Add(MakeVertex( dx,        0.0f,  1.0f, r, g, b));
            indices.Add(base);
            indices.Add(base + 1u);
            indices.Add(base + 2u);
        }
    }

    class F7MeasureDriver final : public IBenchmarkDriver
    {
        AppFramework *app = nullptr;
        BenchmarkRawLogger *raw = nullptr;
        AnsiString load;
        uint64_t run_id = 0;
        uint32_t width = 1920u;
        uint32_t height = 1080u;

        AutoDelete<OffscreenWorld> host;
        ECSContext *world = nullptr;
        IRenderTarget *target = nullptr;
        DynamicMeshRenderPipeline *pipeline = nullptr;
        CameraComponent *camera = nullptr;
        GraphicsContext *graphics = nullptr;
        TargetPassRequest req{};
        Entity *mesh_entities[kMeshCount]{};
        DynamicMeshComponent *mesh_components[kMeshCount]{};
        ComponentRow::Identity mesh_ids[kMeshCount]{};

        ValueArray<DynamicMeshVertex> stable_vertices;
        ValueArray<uint32_t> stable_indices;
        ValueArray<DynamicMeshVertex> rebuilt_vertices;
        ValueArray<uint32_t> rebuilt_indices;
        DynamicMeshPart stable_part{};
        DynamicMeshPart rebuilt_part{};

        FrameKeySequence frame_keys;
        ManagedArray<BenchmarkRound> baseline_rounds;
        ManagedArray<BenchmarkRound> candidate_rounds;

        uint64_t prepare_count = 0u;
        uint64_t segment_block = 0u;
        uint64_t segment_ordinal = 0u;
        uint32_t segment_total_frames = 0u;
        uint32_t raw_written = 0u;
        bool segment_open = false;
        bool segment_failed = false;
        bool cleanup_failed = false;
        bool composite = false;
        bool telemetry_error = false;
        bool telemetry_enabled = true;
        bool equivalence_enabled = false;
        ValueArray<EquivalenceSegment> equivalence_segments;
        EquivalenceSegment equivalence_current{};
        uint32_t *validation_errors = nullptr;
        uint32_t segment_validation_base = 0u;
        bool inject_validation_fault = false;
        FrameKey last_render_key{};
        ValueArray<PendingSample> pending_samples;
        BenchmarkTelemetrySummary baseline_telemetry{};
        BenchmarkTelemetrySummary candidate_telemetry{};
        BenchmarkRawSegment raw_segment{};

        IndexCounters ReadIndexCounters() const
        {
            IndexCounters out;
            if (!graphics)
                return out;
            ::hgl::render::vulkan::DeviceRuntimeState *attr = graphics->GetDevAttr();
            if (!attr)
                return out;
            ::hgl::render::vulkan::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
            ::hgl::render::vulkan::ResourceUseIndex *index = access.Get();
            if (!index)
                return out;
            const ::hgl::render::vulkan::ResourceUseIndex::Stats stats = index->GetStats();
            out.valid = true;
            out.registers = stats.register_calls;
            out.queries = stats.queries;
            out.forgets = stats.forget_calls;
            return out;
        }

        void RefreshGpuSamples()
        {
            if (!world)
                return;
            const ProfileFrameStore &store = world->Runner().GetProfileFrameStore();
            for (int i = 0; i < pending_samples.GetCount(); ++i)
                RefreshGpuTelemetry(store, pending_samples[i]);
        }

        bool IsValidLoad() const
        {
            return load == "stable" || load == "rebuild" || load == "reuse" || load == "flight";
        }

        bool CreateMeshSlot(const uint32_t index, const DynamicMeshPart &part)
        {
            if (!world || !pipeline || index >= kMeshCount || mesh_entities[index])
                return false;
            mesh_entities[index] = world->CreateEntity<Entity>("F7Mesh");
            mesh_components[index] = mesh_entities[index]
                ? mesh_entities[index]->AddComponent<DynamicMeshComponent>() : nullptr;
            if (!mesh_components[index]
                || mesh_components[index]->Merge(&part, 1u) != DynamicMeshStatus::Ok)
                return false;
            mesh_ids[index] = mesh_components[index]->GetIdentity(ComponentType::DynamicMesh);
            return pipeline->ObserveMountedComponent(mesh_ids[index]);
        }

        bool RepublishMesh(const uint32_t index, const DynamicMeshPart &part)
        {
            if (!pipeline || index >= kMeshCount || !mesh_components[index])
                return false;
            return mesh_components[index]->Merge(&part, 1u) == DynamicMeshStatus::Ok
                && pipeline->ObserveMountedComponent(mesh_ids[index]);
        }

        void DestroyMeshSlot(const uint32_t index)
        {
            if (!world || index >= kMeshCount)
                return;
            if (mesh_entities[index])
                world->DestroyEntity(mesh_entities[index]);
            mesh_entities[index] = nullptr;
            mesh_components[index] = nullptr;
            mesh_ids[index] = ComponentRow::Identity{};
        }

        void DestroyAllMeshSlots()
        {
            for (uint32_t m = 0u; m < kMeshCount; ++m)
                DestroyMeshSlot(m);
        }

        bool ExecuteFlightFrame(const uint32_t frame_index, const uint32_t total_frames)
        {
            const uint32_t phase = frame_index % 3u;
            req.wait_for_fence = false;

            if (phase == 1u)
            {
                if (!RepublishMesh(0u, rebuilt_part))
                    return false;
            }
            else if (phase == 2u)
            {
                DestroyMeshSlot(1u);
            }

            if (!world->RenderTo(req))
                return false;

            if (phase == 2u && frame_index + 1u < total_frames)
            {
                // Approved F7-v2 protocol: no manual GPU wait in the sampled frame.
                // The removed mesh version is retired by resource-use evidence; the
                // replacement is a fresh mount identity and publishes on the next build.
                if (!CreateMeshSlot(1u, stable_part))
                    return false;
            }
            return true;
        }

        bool ExecuteFrame(const uint32_t frame_index, const uint32_t total_frames)
        {
            req.wait_for_fence = false;
            if (load == "rebuild")
            {
                const uint32_t index = frame_index % kMeshCount;
                if (!RepublishMesh(index, rebuilt_part))
                    return false;
            }
            else if (load == "reuse")
            {
                // Warmup fills the retired-buffer pool by cycling through all fixed slots;
                // sample frames then repeatedly reuse the fixed-capacity slot 0.
                const uint32_t index = frame_index < kMeshCount ? frame_index % kMeshCount : 0u;
                if (!RepublishMesh(index, rebuilt_part))
                    return false;
            }
            else if (load == "flight")
            {
                return ExecuteFlightFrame(frame_index, total_frames);
            }
            return world->RenderTo(req);
        }

        void ShutdownPipelineAndPump()
        {
            if (!pipeline || !world || !target)
                return;
            pipeline->Shutdown();
            for (uint32_t retry = 0u; retry < 8u && pipeline->IsShutdownDeferred(); ++retry)
            {
                req.wait_for_fence = true;
                const bool pumped = world->RenderTo(req);
                GLogInfo(u8"[F7Measure] shutdown retry=%u pumped=%d deferred=%d",
                         retry, pumped ? 1 : 0, pipeline->IsShutdownDeferred() ? 1 : 0);
                pipeline->Shutdown();
            }
            if (pipeline->IsShutdownDeferred())
                cleanup_failed = true;
        }

    public:
        F7MeasureDriver(AppFramework *application, BenchmarkRawLogger *raw_logger,
                        const AnsiString &load_name, const uint64_t run_id_value,
                        const uint32_t env_width, const uint32_t env_height,
                        const uint32_t abba_blocks, const bool enable_telemetry,
                        uint32_t *validation_error_counter = nullptr,
                        const bool inject_validation_error = false,
                        const bool enable_equivalence = false)
            : app(application), raw(raw_logger), load(load_name),
              run_id(run_id_value), width(env_width), height(env_height),
              telemetry_enabled(enable_telemetry), equivalence_enabled(enable_equivalence),
              validation_errors(validation_error_counter),
              inject_validation_fault(inject_validation_error)
        {
            BuildMesh(stable_vertices, stable_indices, 0.0f, 1.0f, 0.0f, 0.0f);
            BuildMesh(rebuilt_vertices, rebuilt_indices, 0.005f, 0.0f, 1.0f, 0.0f);
            stable_part.vertices = stable_vertices.GetData();
            stable_part.vertex_count = static_cast<uint32_t>(stable_vertices.GetCount());
            stable_part.indices = stable_indices.GetData();
            stable_part.index_count = static_cast<uint32_t>(stable_indices.GetCount());
            rebuilt_part.vertices = rebuilt_vertices.GetData();
            rebuilt_part.vertex_count = static_cast<uint32_t>(rebuilt_vertices.GetCount());
            rebuilt_part.indices = rebuilt_indices.GetData();
            rebuilt_part.index_count = static_cast<uint32_t>(rebuilt_indices.GetCount());
            for (uint32_t i = 0u; i < abba_blocks * 2u; ++i)
            {
                baseline_rounds.Create();
                candidate_rounds.Create();
            }
        }

        bool CleanupOk() const { return !cleanup_failed; }
        const AnsiString &LoadName() const { return load; }
        const ManagedArray<BenchmarkRound> &BaselineRounds() const { return baseline_rounds; }
        const ManagedArray<BenchmarkRound> &CandidateRounds() const { return candidate_rounds; }
        const BenchmarkTelemetrySummary &BaselineTelemetry() const { return baseline_telemetry; }
        const BenchmarkTelemetrySummary &CandidateTelemetry() const { return candidate_telemetry; }
        const ValueArray<EquivalenceSegment> &EquivalenceSegments() const { return equivalence_segments; }

        bool EquivalenceOk() const
        {
            if (!equivalence_enabled || equivalence_segments.GetCount() == 0 ||
                (equivalence_segments.GetCount() % 4) != 0)
                return false;
            for (int base = 0; base < equivalence_segments.GetCount(); base += 4)
            {
                const EquivalenceSegment &a0 = equivalence_segments[base];
                const EquivalenceSegment &b1 = equivalence_segments[base + 1];
                const EquivalenceSegment &b2 = equivalence_segments[base + 2];
                const EquivalenceSegment &a3 = equivalence_segments[base + 3];
                if (a0.variant != 0u || b1.variant != 1u || b2.variant != 1u || a3.variant != 0u)
                    return false;
                if (!SameEquivalence(a0, b1) || !SameEquivalence(b1, b2) ||
                    !SameEquivalence(b2, a3) || !SameEquivalence(a0, a3))
                    return false;
                if (a0.sample_draw_records == 0u || b1.sample_draw_records == 0u ||
                    a0.color_bytes == 0u || a0.depth_bytes == 0u)
                    return false;
            }
            return true;
        }

        void DestroyHostAfterAppPrepare()
        {
            if (!host)
                return;
            AnsiString reason("f7-measure-app-close");
            if (!host->DestroyDependents(reason))
            {
                cleanup_failed = true;
                host.Discard();
            }
            host = static_cast<OffscreenWorld *>(nullptr);
        }

        bool Prepare(const BenchmarkEnvironment &, const BenchmarkScenario &scenario,
                     const BenchmarkVariant &variant) override
        {
            if (!app || !raw || !IsValidLoad() || scenario.frames_per_segment == 0)
                return false;

            composite = variant.value == 1u;
            segment_block = prepare_count / 4u;
            segment_ordinal = prepare_count % 4u;
            ++prepare_count;

            if (!host)
            {
                graphics = app->GetECSContext()
                    ? app->GetECSContext()->Environment().GetGraphicsContext() : nullptr;
                if (!graphics)
                    return false;

                OffscreenWorldDesc desc;
                desc.width = width;
                desc.height = height;
                desc.name = "F7Measure";
                desc.resource_prefix = "F7Measure";
                desc.has_depth = true;
                host = OffscreenWorld::Create(graphics, app->GetECSContext(), desc).release();
                if (!host)
                    return false;
                world = host->GetWorld();
                target = host->GetRenderTarget();
                if (!world || !target)
                    return false;

                EnsureCoreEcsSystems(world, target);
                if (!EnsureSystemGroupSystems(world, SystemGroupID::DynamicMesh, target))
                    return false;
                Entity *camera_entity = world->CreateEntity<Entity>("F7Camera");
                camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
                pipeline = dynamic_cast<DynamicMeshRenderPipeline *>(
                    world->PipelineRegistry().Get(DynamicMeshRenderPipeline::kName));
                if (!camera || !pipeline)
                    return false;
                if (telemetry_enabled && !pipeline->SetFrameTelemetryEnabled(true))
                    return false;

                camera->control_mode = CameraControlMode::Free;
                camera->custom_matrices = true;
                camera->position = math::Vector3f(0.0f, 12.0f, 0.0f);
                camera->forward = math::Vector3f(0.0f, -1.0f, 0.0f);
                camera->right = math::Vector3f(-1.0f, 0.0f, 0.0f);
                camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
                camera->is_main_camera = true;
                camera->viewport_info = target->GetViewportInfo();
                camera->custom_view = math::LookAtMatrix(camera->position, math::Vector3f(0.0f, 0.0f, 0.0f),
                                                         camera->world_up);
                camera->custom_projection = math::PerspectiveMatrixReversedZ(
                    45.0f, static_cast<float>(width) / static_cast<float>(height), 0.1f, 50.0f);

                req = TargetPassRequest{};
                req.target = target;
                req.camera = camera;
                req.delta_time = 0.016f;
                req.use_target_clear = false;
                req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
                req.wait_for_fence = false;
            }
            if (!world || !target || !pipeline || !camera)
                return false;

            const auto mode = composite
                ? DynamicMeshRenderPipeline::VersionUseMode::Composite
                : DynamicMeshRenderPipeline::VersionUseMode::PerItem;
            if (!DynamicMeshTestAccess::SetVersionUseModeForTesting(*pipeline, mode))
                return false;

            for (uint32_t m = 0u; m < kMeshCount; ++m)
            {
                if (!CreateMeshSlot(m, stable_part))
                    return false;
            }

            raw_segment = BenchmarkRawSegment{};
            raw_segment.run_id = run_id;
            raw_segment.block = static_cast<uint32_t>(segment_block);
            raw_segment.segment = static_cast<uint32_t>(segment_ordinal);
            raw_segment.variant = variant;
            raw_segment.expected_frames = scenario.frames_per_segment;
            raw_written = 0u;
            segment_failed = false;
            telemetry_error = false;
            last_render_key = {};
            segment_validation_base = validation_errors ? *validation_errors : 0u;
            equivalence_current = EquivalenceSegment{};
            equivalence_current.block = static_cast<uint32_t>(segment_block);
            equivalence_current.ordinal = static_cast<uint32_t>(segment_ordinal);
            equivalence_current.variant = variant.value;
            pending_samples.Clear();
            pending_samples.Reserve(static_cast<int>(scenario.frames_per_segment));
            segment_open = raw->BeginSegment(raw_segment);
            return segment_open;
        }

        BenchmarkSegmentStatus Run(const BenchmarkEnvironment &, const BenchmarkScenario &,
                                   const BenchmarkVariant &, const uint32_t warmup,
                                   const uint32_t sample, uint32_t &out_frames) override
        {
            out_frames = 0u;
            segment_total_frames = warmup + sample;
            if (!world || !target || !pipeline || !segment_open)
            {
                segment_failed = true;
                return BenchmarkSegmentStatus::Failed;
            }

            const uint32_t round_index = static_cast<uint32>(
                segment_block * 2u + (segment_ordinal >= 2u ? 1u : 0u));
            ManagedArray<BenchmarkRound> &rounds = raw_segment.variant.value == 0u
                ? baseline_rounds : candidate_rounds;
            if (round_index >= static_cast<uint32_t>(rounds.GetCount()))
            {
                segment_failed = true;
                return BenchmarkSegmentStatus::Failed;
            }

            for (uint32_t frame = 0u; frame < segment_total_frames; ++frame)
            {
                const IndexCounters index_before =
                    (telemetry_enabled && frame >= warmup) ? ReadIndexCounters() : IndexCounters{};
                const uint64_t start_us = GetMonotonicUs();
                const bool rendered = ExecuteFrame(frame, segment_total_frames);
                const uint64_t end_us = GetMonotonicUs();
                if (!rendered)
                {
                    segment_failed = true;
                    return BenchmarkSegmentStatus::Failed;
                }
                if (inject_validation_fault && app && app->GetDevice())
                {
                    inject_validation_fault = false;
                    VkBufferCreateInfo bad_info{};
                    bad_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                    bad_info.size = 0u;
                    bad_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
                    bad_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
                    VkBuffer bad_buffer = VK_NULL_HANDLE;
                    (void)vkCreateBuffer(app->GetDevice()->GetDevice(), &bad_info, nullptr, &bad_buffer);
                    if (bad_buffer != VK_NULL_HANDLE)
                        vkDestroyBuffer(app->GetDevice()->GetDevice(), bad_buffer, nullptr);
                }
                if (validation_errors && *validation_errors > segment_validation_base)
                {
                    telemetry_error = true;
                    segment_failed = true;
                    return BenchmarkSegmentStatus::Failed;
                }
                if (!telemetry_enabled)
                {
                    if (frame < warmup)
                        continue;
                    PendingSample pending;
                    BenchmarkSample &value = pending.sample;
                    value.segment_frame = frame - warmup;
                    value.frame_key = frame_keys.Next();
                    value.wall_ns = (end_us >= start_us ? (end_us - start_us) : 0u) * 1000u;
                    value.status = {SampleState::Complete, SampleReason::None};
                    value.source_revision = frame + 1u;
                    value.telemetry_state = BenchmarkTelemetryState::Missing;
                    if (!value.frame_key.IsValid())
                    {
                        segment_failed = true;
                        return BenchmarkSegmentStatus::Failed;
                    }
                    pending_samples.Add(pending);
                    rounds[static_cast<int>(round_index)]->frames.Add(static_cast<double>(value.wall_ns));
                    ++out_frames;
                    continue;
                }

                const ProfileFrameStore &store = world->Runner().GetProfileFrameStore();
                FrameSnapshot snapshot{};
                const bool have_snapshot = store.HistoryCount() > 0 &&
                    store.GetHistorySnapshot(store.HistoryCount() - 1, snapshot);
                if (!have_snapshot || !snapshot.key.IsValid() ||
                    (last_render_key.IsValid() && snapshot.key == last_render_key))
                {
                    telemetry_error = true;
                    segment_failed = true;
                    return BenchmarkSegmentStatus::Failed;
                }
                last_render_key = snapshot.key;

                if (frame < warmup)
                    continue;

                PendingSample pending;
                pending.render_key = snapshot.key;
                BenchmarkSample &value = pending.sample;
                value.segment_frame = frame - warmup;
                value.frame_key = frame_keys.Next();
                value.wall_ns = (end_us >= start_us ? (end_us - start_us) : 0u) * 1000u;
                value.status = {SampleState::Complete, SampleReason::None};
                value.source_revision = frame + 1u;
                value.telemetry_state = BenchmarkTelemetryState::Complete;
                value.telemetry_flags = 0u;
                if (!value.frame_key.IsValid())
                {
                    segment_failed = true;
                    return BenchmarkSegmentStatus::Failed;
                }
                if (!CaptureCpuTelemetry(snapshot, value))
                    telemetry_error = true;

                const DynamicMeshFrameTelemetry dm = pipeline->GetFrameTelemetry();
                if (!dm.enabled)
                    telemetry_error = true;
                value.use_active_slots = dm.use_active_slots;
                value.tx_refs_active = 0u;
                if (dm.tx_present)
                {
                    value.tx_refs_active = dm.tx_refs_active;
                    value.telemetry_flags |= kBenchmarkTelemetryFlagTransactionPresent;
                }
                value.shared_use_requests = dm.shared_use_requests;
                if (dm.shared_resources != 3u || dm.shared_use_requests == 0u
                    || dm.draw_records == 0u
                    || dm.shared_draw_count_uses != dm.draw_records
                    || dm.shared_identity_l2w_uses != 0u
                    || dm.shared_identity_l2w_index_uses != 0u)
                    telemetry_error = true;
                if (equivalence_enabled)
                {
                    equivalence_current.sample_draw_records += dm.draw_records;
                    equivalence_current.sample_draw_groups += dm.draw_groups;
                    equivalence_current.sample_shared_use_requests += dm.shared_use_requests;
                    DynamicMeshPipelineStats ps{};
                    pipeline->GetPipelineStats(ps);
                    if (ps.pending_retirement > equivalence_current.max_pending_retirement)
                        equivalence_current.max_pending_retirement = ps.pending_retirement;
                }

                const IndexCounters index_after = ReadIndexCounters();
                if (!index_before.valid || !index_after.valid ||
                    index_after.registers < index_before.registers ||
                    index_after.queries < index_before.queries ||
                    index_after.forgets < index_before.forgets)
                {
                    telemetry_error = true;
                }
                else
                {
                    value.index_registers = index_after.registers - index_before.registers;
                    value.index_queries = index_after.queries - index_before.queries;
                    value.index_forgets = index_after.forgets - index_before.forgets;
                }

                const ProcessMemorySnapshot memory = ReadProcessMemorySnapshot();
                if (!memory.valid || memory.private_bytes == 0u || memory.peak_working_set_bytes == 0u)
                    telemetry_error = true;
                else
                {
                    value.process_private_bytes = memory.private_bytes;
                    value.process_peak_working_set_bytes = memory.peak_working_set_bytes;
                }
                if (telemetry_error)
                {
                    value.telemetry_state = BenchmarkTelemetryState::Error;
                    value.telemetry_flags = 0u;
                }
                pending_samples.Add(pending);
                RefreshGpuSamples();

                rounds[static_cast<int>(round_index)]->frames.Add(static_cast<double>(value.wall_ns));
                ++out_frames;
            }

            if (telemetry_enabled)
                RefreshGpuSamples();
            if ((telemetry_enabled && telemetry_error) ||
                pending_samples.GetCount() != static_cast<int>(sample))
            {
                segment_failed = true;
                return BenchmarkSegmentStatus::Failed;
            }
            if (equivalence_enabled)
            {
                // Correctness/equivalence channel only: wait and read back outside the
                // sampled per-frame timer. Main performance runs never take this path.
                target->WaitFence();
                ValueArray<uint8_t> color_pixels;
                ValueArray<uint8_t> depth_pixels;
                TextureReadbackInfo color_info{};
                TextureReadbackInfo depth_info{};
                if (!ReadbackColorTarget(target, color_pixels, 0u, &color_info) ||
                    !ReadbackDepthTarget(target, depth_pixels, &depth_info) ||
                    !color_info.valid || !depth_info.valid ||
                    color_pixels.GetCount() == 0 || depth_pixels.GetCount() == 0)
                {
                    segment_failed = true;
                    return BenchmarkSegmentStatus::Failed;
                }
                hgl::hash::FNV1aHasher64 color_hash;
                color_hash.AppendBytes(color_pixels.GetData(),
                                       static_cast<size_t>(color_pixels.GetCount()));
                hgl::hash::FNV1aHasher64 depth_hash;
                depth_hash.AppendBytes(depth_pixels.GetData(),
                                       static_cast<size_t>(depth_pixels.GetCount()));
                equivalence_current.color_hash = color_hash.Result();
                equivalence_current.depth_hash = depth_hash.Result();
                equivalence_current.color_bytes = static_cast<uint64_t>(color_pixels.GetCount());
                equivalence_current.depth_bytes = static_cast<uint64_t>(depth_pixels.GetCount());
                equivalence_current.color_width = color_info.width;
                equivalence_current.color_height = color_info.height;
                equivalence_current.depth_width = depth_info.width;
                equivalence_current.depth_height = depth_info.height;
                equivalence_segments.Add(equivalence_current);
            }
            return BenchmarkSegmentStatus::Complete;
        }

        bool Drain(const BenchmarkEnvironment &, const BenchmarkVariant &) override
        {
            // Exercise the deferred-close retry while the final flight batch is still in flight.
            if (load == "flight" && pipeline && !cleanup_failed && segment_open)
                ShutdownPipelineAndPump();
            else if (telemetry_enabled && world && target)
            {
                // End-of-segment drain, outside per-frame timing: one fence-waited frame
                // publishes the final GPU profile keys required by diagnostic telemetry.
                req.wait_for_fence = true;
                if (!world->RenderTo(req))
                    segment_failed = true;
                req.wait_for_fence = false;
            }
            if (telemetry_enabled)
                RefreshGpuSamples();
            if (segment_open && raw)
            {
                for (int i = 0; i < pending_samples.GetCount(); ++i)
                {
                    if (telemetry_enabled && !pending_samples[i].gpu_complete)
                    {
                        telemetry_error = true;
                        pending_samples[i].sample.telemetry_state = BenchmarkTelemetryState::Error;
                        pending_samples[i].sample.telemetry_flags = 0u;
                    }
                    const BenchmarkSample &sample = pending_samples[i].sample;
                    if (!raw->Append(sample))
                    {
                        segment_failed = true;
                        break;
                    }
                    if (telemetry_enabled &&
                        sample.telemetry_state == BenchmarkTelemetryState::Complete)
                    {
                        const uint64_t telemetry[14] = {
                            sample.cpu_ns, sample.gpu_ns, sample.process_private_bytes,
                            sample.process_peak_working_set_bytes,
                            sample.build_ns, sample.register_use_ns, sample.record_ns, sample.retire_ns,
                            sample.tx_refs_active, sample.use_active_slots, sample.index_registers,
                            sample.index_queries, sample.index_forgets, sample.shared_use_requests
                        };
                        hgl::profile::benchmark_raw_detail::AccumulateTelemetry(
                            raw_segment.variant.value == 0u ? baseline_telemetry : candidate_telemetry,
                            telemetry,
                            (sample.telemetry_flags & kBenchmarkTelemetryFlagTransactionPresent) != 0u);
                    }
                    ++raw_written;
                }
                if (telemetry_error || raw_written != raw_segment.expected_frames)
                    segment_failed = true;
            }
            pending_samples.Clear();
            if (cleanup_failed)
                segment_failed = true;
            return !segment_failed && !cleanup_failed;
        }

        bool Teardown(const BenchmarkEnvironment &, const BenchmarkVariant &) override
        {
            bool ok = true;
            if (segment_open && raw)
            {
                raw_segment.declared_frames = raw_written;
                raw_segment.failed = segment_failed || raw_written != raw_segment.expected_frames;
                if (!raw->EndSegment(raw_segment))
                {
                    segment_failed = true;
                    ok = false;
                }
                segment_open = false;
            }

            if (pipeline)
                ShutdownPipelineAndPump();
            DestroyAllMeshSlots();
            if (validation_errors && *validation_errors > segment_validation_base)
            {
                segment_failed = true;
                ok = false;
            }
            return ok && !segment_failed && !cleanup_failed;
        }

        void Cancel() override
        {
            if (segment_open && raw)
            {
                raw_segment.declared_frames = raw_written;
                raw_segment.failed = true;
                raw->EndSegment(raw_segment);
                segment_open = false;
            }
            if (pipeline)
                ShutdownPipelineAndPump();
            DestroyAllMeshSlots();
        }
    };

    struct MeasureOptions
    {
        AnsiString load = "stable";
        AnsiString output_dir = "build/f7-evidence";
        uint32_t blocks = 15u;
        uint32_t warmup = 30u;
        uint32_t samples = 300u;
        uint32_t width = 1920u;
        uint32_t height = 1080u;
        AnsiString channel = "main";
        bool channel_explicit = false;
        bool telemetry = false;
        bool telemetry_explicit = false;
        bool validation = false;
        bool validation_probe = false;
        bool validation_fault = false;
    };

    void SelectChannel(MeasureOptions &out)
    {
        if (!out.channel_explicit)
        {
            if (out.validation)
            {
                out.channel = "validation";
                out.telemetry = true;
            }
            else if (out.telemetry_explicit && out.telemetry)
                out.channel = "diagnostic";
            else
            {
                out.channel = "main";
                out.telemetry = false;
                out.validation = false;
            }
            return;
        }
        if (out.channel == "main")
        {
            if (!out.telemetry_explicit || !out.telemetry)
                out.telemetry = false;
            if (out.validation)
                out.validation = false;
        }
        else if (out.channel == "diagnostic")
        {
            out.telemetry = true;
            out.validation = false;
        }
        else if (out.channel == "equivalence")
        {
            out.telemetry = true;
            out.validation = !out.validation_probe && !out.validation_fault;
        }
    }

    bool ParseOptions(const int argc, char **argv, MeasureOptions &out)
    {
        for (int i = 1; i < argc; ++i)
        {
            const AnsiString option(argv[i]);
            if (option == "--load" && i + 1 < argc)
                out.load = argv[++i];
            else if (option == "--channel" && i + 1 < argc)
            {
                out.channel = argv[++i];
                out.channel_explicit = true;
            }
            else if (option == "--output-dir" && i + 1 < argc)
                out.output_dir = argv[++i];
            else if (option == "--blocks" && i + 1 < argc)
                out.blocks = static_cast<uint32_t>(atoi(argv[++i]));
            else if (option == "--warmup" && i + 1 < argc)
                out.warmup = static_cast<uint32_t>(atoi(argv[++i]));
            else if (option == "--samples" && i + 1 < argc)
                out.samples = static_cast<uint32_t>(atoi(argv[++i]));
            else if (option == "--width" && i + 1 < argc)
                out.width = static_cast<uint32_t>(atoi(argv[++i]));
            else if (option == "--height" && i + 1 < argc)
                out.height = static_cast<uint32_t>(atoi(argv[++i]));
            else if (option == "--telemetry" && i + 1 < argc)
            {
                const AnsiString mode(argv[++i]);
                if (mode == "on")
                    out.telemetry = true;
                else if (mode == "off")
                    out.telemetry = false;
                else
                    return false;
                out.telemetry_explicit = true;
            }
            else if (option == "--validation")
            {
                out.validation = true;
                out.validation_probe = false;
            }
            else if (option == "--validation-probe")
            {
                out.validation = true;
                out.validation_probe = true;
            }
            else if (option == "--validation-fault")
            {
                out.validation = true;
                out.validation_probe = false;
                out.validation_fault = true;
            }
            else
                return false;
        }
        if (out.channel != "main" && out.channel != "diagnostic" &&
            out.channel != "equivalence")
            return false;
        if (out.channel_explicit)
        {
            if (out.channel == "main" &&
                ((out.telemetry_explicit && out.telemetry) || out.validation))
                return false;
            if (out.channel == "diagnostic" &&
                ((out.telemetry_explicit && !out.telemetry) || out.validation))
                return false;
            if (out.channel == "equivalence" &&
                ((out.telemetry_explicit && !out.telemetry) ||
                 out.validation_probe || out.validation_fault))
                return false;
        }
        SelectChannel(out);
        return (out.load == "stable" || out.load == "rebuild" || out.load == "reuse" ||
                out.load == "flight") &&
               out.blocks > 0u && out.blocks <= 16u && out.samples > 0u &&
               out.width > 0u && out.height > 0u;
    }
}

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(OS_TEXT("TestProfileF7Measure"));

    MeasureOptions options;
    if (!ParseOptions(argc, argv, options))
    {
        GLogError(u8"用法: TestProfileF7Measure --load <stable|rebuild|reuse|flight> "
                  u8"[--channel main|diagnostic|equivalence] "
                  u8"[--blocks 15] [--warmup 30] [--samples 300] [--width 1920 --height 1080] "
                  u8"[--validation|--validation-probe|--validation-fault] "
                  u8"[--output-dir build/f7-evidence]");
        return 2;
    }

    BenchmarkEnvironment env;
#ifdef NDEBUG
    env.build = "Release";
#else
    env.build = "Debug";
#endif
    env.width = options.width;
    env.height = options.height;
    env.frame_rate_limit = 0u;
    env.random_seed = 20261221u;
    env.version = 2u; // approved F7-v2 gate revision
    const bool needs_profile = options.channel != "main";
    if (needs_profile)
    {
        env.profile.level = ProfileLevel::Benchmark;
        env.profile.budget.max_cpu_spans_per_frame = 256u;
        env.profile.budget.max_gpu_spans_per_frame = 64u;
        env.profile.budget.max_values_per_frame = 256u;
        env.profile.budget.max_pending_frames = 4u;
        env.profile.budget.max_history_frames = 8u;
        if (!ProfileControl::IsCompiled() || !ProfileControl::SetPolicy(env.profile))
        {
            GLogError(u8"F7 诊断/等价通道需要启用编译期性能剖析并成功安装 Benchmark 策略");
            return 1;
        }
    }
    else
    {
        env.profile = ProfilePolicy{};
        if (ProfileControl::IsCompiled() && !ProfileControl::SetPolicy(env.profile))
        {
            GLogError(u8"F7 主性能通道无法安装 Profile Off 策略");
            return 1;
        }
    }

    AppFramework app(OS_TEXT("TestProfileF7Measure"));
    uint32_t validation_errors = 0u;
    uint32_t validation_callbacks = 0u;
    if (options.validation)
    {
        F7ValidationSink *validation_sink =
            new F7ValidationSink(&validation_errors, &validation_callbacks);
        if (!app.SetExternalVulkanDebugOut(validation_sink))
        {
            delete validation_sink;
            return 1;
        }
    }
    if (!app.Init(128, 128))
        return app.IsInitEnvironmentUnavailable() ? 77 : 1;

    if (options.validation)
    {
        if (validation_callbacks == 0u)
        {
            GLogError(u8"F7 验证运行未安装 Vulkan 调试回调（验证层/扩展不可用）");
            (void)app.Close();
            return 1;
        }
        if (options.validation_probe)
        {
            const uint32_t before = validation_errors;
            VkBufferCreateInfo bad_info{};
            bad_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            bad_info.size = 0u;
            bad_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
            bad_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            VkBuffer bad_buffer = VK_NULL_HANDLE;
            const VkResult created = vkCreateBuffer(
                app.GetDevice()->GetDevice(), &bad_info, nullptr, &bad_buffer);
            if (bad_buffer != VK_NULL_HANDLE)
                vkDestroyBuffer(app.GetDevice()->GetDevice(), bad_buffer, nullptr);
            const bool detected = validation_errors > before;
            const auto closed = app.Close();
            GLogInfo(u8"ulre.f7-validation-probe/1 {\"callbacks\":%u,\"before\":%u,"
                     u8"\"after\":%u,\"detected\":%s,\"vk_result\":%d,\"closed\":%s}",
                     validation_callbacks, before, validation_errors,
                     detected ? "true" : "false", static_cast<int>(created),
                     closed.IsTerminalSuccess() ? "true" : "false");
            return detected && closed.IsTerminalSuccess() ? 0 : 1;
        }
        if (validation_errors != 0u)
        {
            GLogError(u8"F7 验证运行在初始化阶段已收到 %u 个 Vulkan 验证错误", validation_errors);
            (void)app.Close();
            return 1;
        }
    }

    GraphicsContext *graphics = app.GetECSContext()
        ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    if (!graphics)
    {
        app.Close();
        return 1;
    }

    PhysicalDevice *physical = graphics->GetPhyDevice();
    const VkPhysicalDeviceProperties *properties = physical ? &physical->GetProperties() : nullptr;
    env.device = (properties && properties->deviceName[0]) ? properties->deviceName : "unknown-device";
    env.driver = AnsiString("Vulkan ");
    env.driver += AnsiString::numberOf(static_cast<uint32_t>(properties ? properties->driverVersion : 0u));

    BenchmarkScenario scenario;
    scenario.name = options.load;
    scenario.frames_per_segment = options.samples;

    BenchmarkProtocol protocol;
    protocol.abba_blocks = options.blocks;
    protocol.warmup_frames = options.warmup;
    protocol.sample_frames = options.samples;
    protocol.max_failed_blocks = 0u;
    protocol.require_telemetry = options.telemetry;

    const BenchmarkVariant baseline{"PerItem", 0u};
    const BenchmarkVariant candidate{"Composite", 1u};
    const uint64_t run_id = 2026122100ull +
        (options.load == "stable" ? 0ull : options.load == "rebuild" ? 1ull :
         options.load == "reuse" ? 2ull : 3ull);

    hgl::filesystem::MakePath(hgl::ToOSString(options.output_dir.c_str()));
    AnsiString raw_path = options.output_dir;
    raw_path += "/f7_";
    raw_path += options.load;
    raw_path += "_raw.txt";
    AnsiString report_path = options.output_dir;
    report_path += "/f7_";
    report_path += options.load;
    report_path += "_report.json";

    BenchmarkRawTextSink raw_sink(raw_path);
    if (!raw_sink.IsOpen())
    {
        GLogError(u8"无法创建原始流文件: %s", raw_path.c_str());
        app.Close();
        return 1;
    }

    BenchmarkRawLogger raw_logger(&raw_sink);
    BenchmarkRawHeader raw_header;
    raw_header.run_id = run_id;
    raw_header.environment = env;
    raw_header.scenario = scenario;
    raw_header.protocol = protocol;
    bool ok = raw_logger.BeginRun(raw_header);

    F7MeasureDriver driver(&app, &raw_logger, options.load, run_id,
                           options.width, options.height, options.blocks, options.telemetry,
                           options.validation ? &validation_errors : nullptr,
                           options.validation_fault,
                           options.channel == "equivalence");
    auto close_app = [&]() -> bool
    {
        const ::hgl::render::vulkan::DeviceCloseReport prepared = app.PrepareClose();
        driver.DestroyHostAfterAppPrepare();
        const ::hgl::render::vulkan::DeviceCloseReport closed = app.Close();
        return prepared.status == ::hgl::render::vulkan::DeviceCloseStatus::GatePrepared && closed.IsTerminalSuccess();
    };
    const uint32_t max_segments = options.blocks * 4u;
    BenchmarkSegment segments[64]{};
    BenchmarkRunResult run_result;
    if (ok)
    {
        run_result = RunBenchmarkABBA(driver, env, scenario, baseline, candidate, protocol,
                                      segments, max_segments);
        ok = run_result.valid;
    }
    ok = raw_logger.Flush() && ok;
    raw_sink.Close();

    const uint64_t expected_samples = static_cast<uint64_t>(options.blocks) * 4ull * options.samples;
    if (!ok || !driver.CleanupOk() || raw_logger.Stats().written != expected_samples ||
        raw_logger.Stats().gaps != 0u ||
        (options.channel == "equivalence" && !driver.EquivalenceOk()))
    {
        GLogError(u8"F7 测量失败: load=%s valid=%d reason=%s written=%llu expected=%llu gaps=%llu cleanup=%d",
                  options.load.c_str(), run_result.valid ? 1 : 0, run_result.reason.c_str(),
                  static_cast<unsigned long long>(raw_logger.Stats().written),
                  static_cast<unsigned long long>(expected_samples),
                  static_cast<unsigned long long>(raw_logger.Stats().gaps),
                  driver.CleanupOk() ? 1 : 0);
        close_app();
        return 1;
    }

    BenchmarkReport report;
    report.run_id = run_id;
    report.environment = env;
    report.scenario = scenario;
    report.protocol = protocol;
    report.raw_stream_path = raw_path;
    report.raw_sample_count = raw_logger.Stats().written;
    report.raw_stream_complete = true;
    report.baseline = SummarizeBenchmark(driver.BaselineRounds());
    report.candidate = SummarizeBenchmark(driver.CandidateRounds());
    report.comparison = CompareBenchmarks(report.baseline, report.candidate);
    report.baseline_telemetry = driver.BaselineTelemetry();
    report.candidate_telemetry = driver.CandidateTelemetry();

    AnsiString reason;
    if (!VerifyBenchmarkReport(report, reason))
    {
        GLogError(u8"F7 报告复算失败: %s", reason.c_str());
        close_app();
        return 1;
    }

    BenchmarkReportFileSink report_sink(report_path);
    const BenchmarkReportWriteStatus write_status = WriteBenchmarkReport(report, report_sink);
    GLogInfo(u8"ulre.f7-measure/2 {\"protocol_version\":2,\"channel\":\"%s\","
             u8"\"load\":\"%s\",\"blocks\":%u,\"warmup\":%u,"
             u8"\"samples\":%u,\"raw_written\":%llu,\"conclusion\":\"%s\","
             u8"\"baseline_median_ns\":%.2f,\"candidate_median_ns\":%.2f,"
             u8"\"median_improvement_percent\":%.3f,\"p95_improvement_percent\":%.3f,"
             u8"\"p99_regression_percent\":%.3f,\"ci_non_overlap\":%s,"
             u8"\"validation\":%d,\"validation_errors\":%u}",
             options.channel.c_str(), options.load.c_str(), options.blocks, options.warmup, options.samples,
             static_cast<unsigned long long>(report.raw_sample_count),
             report.comparison.conclusion == BenchmarkConclusion::Pass ? "Pass" :
             report.comparison.conclusion == BenchmarkConclusion::Fail ? "Fail" : "Insufficient",
             report.baseline.median, report.candidate.median,
             report.comparison.median_improvement_percent,
             report.comparison.p95_improvement_percent,
             report.comparison.p99_regression_percent,
             report.comparison.ci_non_overlap ? "true" : "false",
             options.validation ? 1 : 0, validation_errors);

    bool equivalence_ok = true;
    if (options.channel == "equivalence")
    {
        equivalence_ok = driver.EquivalenceOk();
        AnsiString eq_path = options.output_dir;
        eq_path += "/f7_";
        eq_path += options.load;
        eq_path += "_equivalence.json";
        AnsiString eq_json("{\"schema_version\":1,\"protocol\":\"f7-approved-v2\",\"load\":\"");
        eq_json += options.load;
        eq_json += "\",\"match\":";
        eq_json += equivalence_ok ? "true" : "false";
        eq_json += ",\"segments\":[";
        const ValueArray<EquivalenceSegment> &eq_segments = driver.EquivalenceSegments();
        for (int i = 0; i < eq_segments.GetCount(); ++i)
        {
            const EquivalenceSegment &s = eq_segments[i];
            if (i != 0)
                eq_json += ",";
            eq_json += "{\"block\":" + AnsiString::numberOf(static_cast<uint32_t>(s.block));
            eq_json += ",\"ordinal\":" + AnsiString::numberOf(static_cast<uint32_t>(s.ordinal));
            eq_json += ",\"variant\":" + AnsiString::numberOf(static_cast<uint32_t>(s.variant));
            eq_json += ",\"sample_draw_records\":" + AnsiString::numberOf(s.sample_draw_records);
            eq_json += ",\"sample_draw_groups\":" + AnsiString::numberOf(s.sample_draw_groups);
            eq_json += ",\"sample_shared_use_requests\":" + AnsiString::numberOf(s.sample_shared_use_requests);
            eq_json += ",\"max_pending_retirement\":" + AnsiString::numberOf(static_cast<uint32_t>(s.max_pending_retirement));
            eq_json += ",\"color_hash\":" + AnsiString::numberOf(s.color_hash);
            eq_json += ",\"depth_hash\":" + AnsiString::numberOf(s.depth_hash);
            eq_json += ",\"color_bytes\":" + AnsiString::numberOf(s.color_bytes);
            eq_json += ",\"depth_bytes\":" + AnsiString::numberOf(s.depth_bytes);
            eq_json += "}";
        }
        eq_json += "]}\n";
        AutoDelete<hgl::io::FileOutputStream> eq_out(
            hgl::io::CreateFileOutputStream(hgl::ToOSString(eq_path.c_str())));
        if (!eq_out || eq_out->Write(eq_json.c_str(), eq_json.Length()) != eq_json.Length())
        {
            GLogError(u8"无法写入 F7 等价证据: %s", eq_path.c_str());
            equivalence_ok = false;
        }
        if (!equivalence_ok)
            GLogError(u8"F7 等价检查失败: load=%s", options.load.c_str());
    }
    const bool report_ok = write_status == BenchmarkReportWriteStatus::Ok && report_sink.IsOpen();
    const bool app_closed = close_app();
    const bool validation_ok = !options.validation ||
        (validation_callbacks > 0u && validation_errors == 0u);
    if (options.validation && validation_errors != 0u)
        GLogError(u8"F7 验证运行收到 %u 个 Vulkan 验证错误", validation_errors);
    return (report_ok && app_closed && driver.CleanupOk() && validation_ok && equivalence_ok) ? 0 : 2;
}

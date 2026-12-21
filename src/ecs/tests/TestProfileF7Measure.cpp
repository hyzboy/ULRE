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
#include <hgl/vk/DeviceRuntimeState.h>
#include <hgl/vk/ResourceUseIndex.h>
#include <hgl/vk/VKFrameSubmission.h>
#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraComponent.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include <hgl/scene/core/GraphicsContext.h>
#include <hgl/vk/VKRenderTarget.h>
#include <hgl/vk/Device.h>
#include <hgl/vk/PhysicalDevice.h>
#include <hgl/world/assembly/OffscreenWorld.h>
#include <hgl/math/Projection.h>
#include <hgl/time/Time.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/filesystem/FileSystem.h>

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
using namespace hgl::vk;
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
        uint32_t meshes[kMeshCount]{};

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
            vk::DeviceRuntimeState *attr = graphics->GetDevAttr();
            if (!attr)
                return out;
            vk::ResourceUseIndexAccess access = attr->AcquireUseIndexForRetirement();
            vk::ResourceUseIndex *index = access.Get();
            if (!index)
                return out;
            const vk::ResourceUseIndex::Stats stats = index->GetStats();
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

        bool ExecuteFlightFrame(const uint32_t frame_index, const uint32_t total_frames)
        {
            const uint32_t phase = frame_index % 3u;
            req.wait_for_fence = false;

            if (phase == 1u)
            {
                if (!pipeline->PublishMerged(meshes[0], &rebuilt_part, 1u))
                    return false;
            }
            else if (phase == 2u)
            {
                if (!pipeline->RemoveMesh(meshes[1]))
                    return false;
            }

            if (!world->RenderTo(req))
                return false;

            if (phase == 2u && frame_index + 1u < total_frames)
            {
                target->WaitFence();
                req.wait_for_fence = true;
                const uint32_t replacement = pipeline->CreateMesh("F7FlightMesh");
                if (replacement == 0u || !pipeline->PublishMerged(replacement, &stable_part, 1u))
                    return false;
                meshes[1] = replacement;
            }
            return true;
        }

        bool ExecuteFrame(const uint32_t frame_index, const uint32_t total_frames)
        {
            req.wait_for_fence = true;
            if (load == "rebuild")
            {
                const uint32_t index = frame_index % kMeshCount;
                if (!pipeline->PublishMerged(meshes[index], &rebuilt_part, 1u))
                    return false;
            }
            else if (load == "reuse")
            {
                // Warmup fills the retired-buffer pool by cycling through all fixed slots;
                // sample frames then repeatedly reuse the fixed-capacity slot 0.
                const uint32_t index = frame_index < kMeshCount ? frame_index % kMeshCount : 0u;
                if (!pipeline->PublishMerged(meshes[index], &rebuilt_part, 1u))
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
                        const uint32_t abba_blocks)
            : app(application), raw(raw_logger), load(load_name),
              run_id(run_id_value), width(env_width), height(env_height)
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
                Entity *camera_entity = world->CreateEntity<Entity>("F7Camera");
                camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
                pipeline = dynamic_cast<DynamicMeshRenderPipeline *>(
                    world->PipelineRegistry().Get(DynamicMeshRenderPipeline::kName));
                if (!camera || !pipeline)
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
                req.wait_for_fence = true;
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
                meshes[m] = pipeline->CreateMesh("F7Mesh");
                if (meshes[m] == 0u || !pipeline->PublishMerged(meshes[m], &stable_part, 1u))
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
                const IndexCounters index_before = frame >= warmup ? ReadIndexCounters() : IndexCounters{};
                const uint64_t start_us = GetMonotonicUs();
                const bool rendered = ExecuteFrame(frame, segment_total_frames);
                const uint64_t end_us = GetMonotonicUs();
                if (!rendered)
                {
                    segment_failed = true;
                    return BenchmarkSegmentStatus::Failed;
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
                if (!value.frame_key.IsValid())
                {
                    segment_failed = true;
                    return BenchmarkSegmentStatus::Failed;
                }
                if (!CaptureCpuTelemetry(snapshot, value))
                    telemetry_error = true;

                const DynamicMeshFrameTelemetry dm = pipeline->GetFrameTelemetry();
                value.use_active_slots = dm.use_active_slots;
                const int64_t tx_audit_refs = vk::TxAuditRefs();
                value.tx_refs_active = dm.tx_present
                    ? dm.tx_refs_active
                    : static_cast<uint64_t>(tx_audit_refs > 0 ? tx_audit_refs : 0);
                value.shared_use_requests = dm.shared_use_requests;
                if (dm.shared_use_requests == 0u || dm.draw_records == 0u)
                    telemetry_error = true;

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
                    value.memory_bytes = memory.private_bytes;
                    value.peak_memory_bytes = memory.peak_working_set_bytes;
                }
                value.telemetry_present = true;
                pending_samples.Add(pending);
                RefreshGpuSamples();

                rounds[static_cast<int>(round_index)]->frames.Add(static_cast<double>(value.wall_ns));
                ++out_frames;
            }

            RefreshGpuSamples();
            if (telemetry_error || pending_samples.GetCount() != static_cast<int>(sample))
            {
                segment_failed = true;
                return BenchmarkSegmentStatus::Failed;
            }
            return BenchmarkSegmentStatus::Complete;
        }

        void Drain(const BenchmarkEnvironment &, const BenchmarkVariant &) override
        {
            // Exercise the deferred-close retry while the final flight batch is still in flight.
            if (load == "flight" && pipeline && !cleanup_failed && segment_open)
                ShutdownPipelineAndPump();
            RefreshGpuSamples();
            if (segment_open && raw)
            {
                for (int i = 0; i < pending_samples.GetCount(); ++i)
                {
                    if (!pending_samples[i].gpu_complete)
                        telemetry_error = true;
                    const BenchmarkSample &sample = pending_samples[i].sample;
                    if (!raw->Append(sample))
                    {
                        segment_failed = true;
                        break;
                    }
                    const uint64_t telemetry[14] = {
                        sample.cpu_ns, sample.gpu_ns, sample.memory_bytes, sample.peak_memory_bytes,
                        sample.build_ns, sample.register_use_ns, sample.record_ns, sample.retire_ns,
                        sample.tx_refs_active, sample.use_active_slots, sample.index_registers,
                        sample.index_queries, sample.index_forgets, sample.shared_use_requests
                    };
                    hgl::profile::benchmark_raw_detail::AccumulateTelemetry(
                        raw_segment.variant.value == 0u ? baseline_telemetry : candidate_telemetry,
                        telemetry);
                    ++raw_written;
                }
                if (telemetry_error || raw_written != raw_segment.expected_frames)
                    segment_failed = true;
            }
            pending_samples.Clear();
        }

        void Teardown(const BenchmarkEnvironment &, const BenchmarkVariant &) override
        {
            if (segment_open && raw)
            {
                raw_segment.declared_frames = raw_written;
                raw_segment.failed = segment_failed || raw_written != raw_segment.expected_frames;
                if (!raw->EndSegment(raw_segment))
                    segment_failed = true;
                segment_open = false;
            }

            if (pipeline)
                ShutdownPipelineAndPump();
            for (uint32_t m = 0u; m < kMeshCount; ++m)
                meshes[m] = 0u;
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
    };

    bool ParseOptions(const int argc, char **argv, MeasureOptions &out)
    {
        for (int i = 1; i < argc; ++i)
        {
            const AnsiString option(argv[i]);
            if (option == "--load" && i + 1 < argc)
                out.load = argv[++i];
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
            else
                return false;
        }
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
                  u8"[--blocks 15] [--warmup 30] [--samples 300] [--width 1920 --height 1080] "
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
    env.profile.level = ProfileLevel::Benchmark;
    env.profile.budget.max_cpu_spans_per_frame = 256u;
    env.profile.budget.max_gpu_spans_per_frame = 64u;
    env.profile.budget.max_values_per_frame = 256u;
    env.profile.budget.max_pending_frames = 4u;
    env.profile.budget.max_history_frames = 8u;
    if (!ProfileControl::IsCompiled() || !ProfileControl::SetPolicy(env.profile))
    {
        GLogError(u8"F7 测量需要启用编译期性能剖析并成功安装 Benchmark 策略");
        return 1;
    }

    AppFramework app(OS_TEXT("TestProfileF7Measure"));
    if (!app.Init(128, 128))
        return app.IsInitEnvironmentUnavailable() ? 77 : 1;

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
    protocol.require_telemetry = true;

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
                           options.width, options.height, options.blocks);
    auto close_app = [&]() -> bool
    {
        const vk::DeviceCloseReport prepared = app.PrepareClose();
        driver.DestroyHostAfterAppPrepare();
        const vk::DeviceCloseReport closed = app.Close();
        return prepared.status == vk::DeviceCloseStatus::GatePrepared && closed.IsTerminalSuccess();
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
        raw_logger.Stats().gaps != 0u)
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
    GLogInfo(u8"ulre.f7-measure/1 {\"load\":\"%s\",\"blocks\":%u,\"warmup\":%u,"
             u8"\"samples\":%u,\"raw_written\":%llu,\"conclusion\":\"%s\","
             u8"\"baseline_median_ns\":%.2f,\"candidate_median_ns\":%.2f,"
             u8"\"median_improvement_percent\":%.3f,\"p95_improvement_percent\":%.3f,"
             u8"\"p99_regression_percent\":%.3f,\"ci_non_overlap\":%s}",
             options.load.c_str(), options.blocks, options.warmup, options.samples,
             static_cast<unsigned long long>(report.raw_sample_count),
             report.comparison.conclusion == BenchmarkConclusion::Pass ? "Pass" :
             report.comparison.conclusion == BenchmarkConclusion::Fail ? "Fail" : "Insufficient",
             report.baseline.median, report.candidate.median,
             report.comparison.median_improvement_percent,
             report.comparison.p95_improvement_percent,
             report.comparison.p99_regression_percent,
             report.comparison.ci_non_overlap ? "true" : "false");

    const bool report_ok = write_status == BenchmarkReportWriteStatus::Ok && report_sink.IsOpen();
    const bool app_closed = close_app();
    return (report_ok && app_closed && driver.CleanupOk()) ? 0 : 2;
}

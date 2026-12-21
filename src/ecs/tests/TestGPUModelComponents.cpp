#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/ecs/components/GPUInstancedModelBatchComponent.h>
#include <hgl/scene/impostor/ImpostorSourceRegistry.h>
#include <hgl/scene/impostor/ImpostorSourceInput.h>
#include <hgl/scene/impostor/ImpostorDirectionState.h>
#include <cmath>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/components/ShadowProxy.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/support/storage/EntityGPUTable.h>
#include <hgl/ecs/support/render/WorldEntityRenderState.h>
#include <hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include <hgl/render/vulkan/buffer/RingLayout.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/ValueArray.h>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



/**
 * 判据（落地计划 T2.1/T2.2/T2.3）：GPU 模型引用组件与动静 TRS 接入约定。
 *
 * 本文件刻意**不碰设备**：组件全部是 CPU-only 行（gpu_row_bytes = 0），
 * 覆盖的是——
 *   1) GPUModelRefComponent 默认值与部件可见掩码位语义；
 *   2) GPUInstancedModelBatchComponent 的 CPU/GPU 双权威实例计数与脏标记；
 *   3) 两组件可正常挂载/枚举（类型表登记生效）；
 *   4) 动静 TRS 规范：模型实体以 Mobility::Static/Movable 建行，
 *      SetMobility 在段名单之间换边（组件自身不存 TRS ⇒ 与 Transform
 *      管线解耦，L2W 由既有求值链负责）。
 */

static int g_fail = 0;

#define EXPECT(cond)                                                            \
    do                                                                          \
    {                                                                           \
        if (!(cond))                                                            \
        {                                                                       \
            GLogError(u8"判据失败：%s（%s:%d）", #cond, __FILE__, __LINE__);    \
            ++g_fail;                                                           \
        }                                                                       \
    } while (0)

namespace
{
    using namespace hgl;
    using namespace hgl::ecs;

    void TestGPUResourcesDirectDomainWiring()
    {
        WorldRenderEnvironment first_environment;
        WorldEntityRenderState first_entity_state;
        WorldRenderRunner first_runner;
        int first_world_identity = 0;
        WorldRenderData first_data(&first_environment, &first_runner,
                                   AnsiString("GPUResourcesTest"), &first_world_identity);
        WorldGPUResources resources(&first_environment, &first_entity_state, &first_data,
                                    AnsiString("GPUResourcesTest"));
        EXPECT(!resources.InitializeWorldAddressesTable());

        WorldRenderEnvironment second_environment;
        WorldEntityRenderState second_entity_state;
        WorldRenderRunner second_runner;
        int second_world_identity = 0;
        WorldRenderData second_data(&second_environment, &second_runner,
                                    AnsiString("GPUResourcesTest"), &second_world_identity);
        WorldGPUResources other_resources(&second_environment, &second_entity_state, &second_data,
                                          AnsiString("GPUResourcesTest"));
        EXPECT(!other_resources.InitializeWorldAddressesTable());
    }

    void TestRenderDataDirectDomainWiring()
    {
        WorldRenderEnvironment environment;
        WorldRenderRunner runner;
        int world_identity = 0;
        WorldRenderData data(&environment, &runner, AnsiString("RenderDataTest"), &world_identity);

        const uint64_t material_revision =
            runner.GetMainFrameTopology().Ledger().GetTopologyRevision(TopologyChange::MaterialBinding);
        data.InvalidateEntityRuntimePipeline(EntityID{});
        EXPECT(runner.GetMainFrameTopology().Ledger().GetTopologyRevision(TopologyChange::MaterialBinding)
               == material_revision + 1);

        const uint64_t template_revision =
            runner.GetMainFrameTopology().Ledger().GetTopologyRevision(TopologyChange::ModelTemplate);
        data.NotifyModelTemplateChanged();
        EXPECT(runner.GetMainFrameTopology().Ledger().GetTopologyRevision(TopologyChange::ModelTemplate)
               == template_revision + 1);
        EXPECT(data.IsGPUQuiescent());

        auto *camera = data.EnsureFallbackCamera();
        EXPECT(camera != nullptr);
        EXPECT(camera && camera->world_owner == &world_identity);
        EXPECT(data.GetDefaultCamera() == camera);
        EXPECT(data.EnsureFallbackCamera() == camera);
    }

    // ── 判据 1：GPUModelRefComponent 默认值与掩码位语义 ────────────────────

    void TestModelRefDefaultsAndMask()
    {
        GPUModelRefComponent ref;

        EXPECT(ref.GetTemplateID() == 0u);
        EXPECT(ref.part_visibility_mask == 0xFFFFFFFFFFFFFFFFull);
        EXPECT(ref.custom_data_index == 0u);
        EXPECT(ref.prev_transform_id == 0u);

        ref.HidePart(0u);
        ref.HidePart(63u);
        EXPECT((ref.part_visibility_mask & 1ull) == 0ull);
        EXPECT((ref.part_visibility_mask & (1ull << 63)) == 0ull);
        EXPECT(ref.IsPartVisible(1u));
        EXPECT(!ref.IsPartVisible(0u));

        // 越界 index：掩码不生效（前 64 之外的部件恒可见）
        ref.HidePart(64u);
        ref.HidePart(1000u);
        EXPECT(ref.IsPartVisible(64u));
        EXPECT(ref.IsPartVisible(1000u));

        ref.ShowPart(0u);
        EXPECT(ref.IsPartVisible(0u));
        EXPECT(!ref.IsPartVisible(63u));

        ref.ShowAllParts();
        EXPECT(ref.part_visibility_mask == 0xFFFFFFFFFFFFFFFFull);
    }

    // ── 判据 2：批次组件的实例计数（CPU 权威 + GPU 权威优先）与脏标记 ──────

    void TestBatchInstanceAccounting()
    {
        GPUInstancedModelBatchComponent batch;

        EXPECT(batch.template_id == 0u);
        EXPECT(batch.GetInstanceCount() == 0u);
        EXPECT(batch.cpu_dirty);

        batch.AddMatrix(math::Matrix4f(1.0f));
        batch.AddMatrix(math::Matrix4f(2.0f));
        EXPECT(batch.GetInstanceCount() == 2u);

        batch.cpu_dirty = false;
        batch.SetMatrixAt(0u, math::Matrix4f(3.0f));
        EXPECT(batch.cpu_dirty);
        EXPECT(batch.cpu_matrices.GetData()[1] == math::Matrix4f(2.0f));

        // 越界写：不生效、不置脏
        batch.cpu_dirty = false;
        batch.SetMatrixAt(99u, math::Matrix4f(4.0f));
        EXPECT(!batch.cpu_dirty);

        // GPU 权威缓冲存在时优先于 cpu_matrices 计数
        batch.device_matrices = reinterpret_cast<::hgl::render::vulkan::Buffer*>(1);
        batch.device_instance_count = 5u;
        EXPECT(batch.GetInstanceCount() == 5u);
        batch.device_matrices = nullptr;
        EXPECT(batch.GetInstanceCount() == 2u);

        batch.ClearMatrices();
        EXPECT(batch.GetInstanceCount() == 0u);
        EXPECT(batch.cpu_dirty);
    }

    void TestImpostorSourceResolutionContract()
    {
        using hgl::scene::impostor::ImpostorSnapshot;
        auto invalid_snapshot = SharedPtr<ImpostorSnapshot>(new ImpostorSnapshot());
        EXPECT(!invalid_snapshot->IsValid());

        GPUInstancedModelBatchComponent batch;
        EXPECT(batch.impostor_source_mode == ModelBatchImpostorSourceMode::Legacy);
        auto selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.reason == ModelBatchImpostorSourceReason::None);
        EXPECT(!selection.UsesSnapshot() && !selection.UsesBakedAssetUri()
            && !selection.IsAutoGenerate() && !selection.IsConflict());

        batch.impostor_asset_uri = "imp:pack(test):batch";
        selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.UsesBakedAssetUri());

        batch.impostor_snapshot = invalid_snapshot;
        selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.reason == ModelBatchImpostorSourceReason::BakedAssetUri);
        batch.impostor_asset_uri.Clear();
        selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.reason == ModelBatchImpostorSourceReason::InvalidSnapshot);

        batch.impostor_snapshot = nullptr;
        batch.impostor_source_mode = ModelBatchImpostorSourceMode::PreResolvedSnapshot;
        selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.reason == ModelBatchImpostorSourceReason::InvalidSnapshot);
        batch.impostor_snapshot = invalid_snapshot;
        batch.impostor_asset_uri = "imp:pack(test):batch";
        selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.IsConflict());
        batch.impostor_source_mode = ModelBatchImpostorSourceMode::BakedAssetUri;
        batch.impostor_snapshot = nullptr;
        batch.impostor_asset_uri.Clear();
        selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.reason == ModelBatchImpostorSourceReason::MissingAssetUri);
        batch.impostor_snapshot = invalid_snapshot;
        selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.IsConflict());

        batch.impostor_source_mode = ModelBatchImpostorSourceMode::AutoGenerate;
        batch.impostor_asset_uri.Clear();
        batch.impostor_snapshot = nullptr;
        selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.IsAutoGenerate());
        batch.impostor_asset_uri = "imp:pack(test):batch";
        selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.IsConflict());
        batch.impostor_asset_uri.Clear();
        batch.impostor_snapshot = invalid_snapshot;
        selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.IsConflict());

        batch.impostor_source_mode = static_cast<ModelBatchImpostorSourceMode>(255u);
        selection = ResolveModelBatchImpostorSource(batch);
        EXPECT(selection.reason == ModelBatchImpostorSourceReason::UnsupportedMode);
    }

    void TestImpostorSharedSourceIdentity()
    {
        using namespace hgl::scene::impostor;
        const scene::GraphicsContext *owner_a = reinterpret_cast<const scene::GraphicsContext *>(0x1000);
        const scene::GraphicsContext *owner_b = reinterpret_cast<const scene::GraphicsContext *>(0x2000);

        ImpostorSharedSourceReason reason = ImpostorSharedSourceReason::None;
        ImpostorSourceRegistry no_owner(nullptr);
        ImpostorSharedSourceRequest baked;
        baked.kind = ImpostorSharedSourceKind::BakedAssetUri;
        baked.asset_uri = "imp:pack(test):shared";
        EXPECT(no_owner.FindOrRegister(baked, &reason) == 0u);
        EXPECT(reason == ImpostorSharedSourceReason::InvalidOwner);

        ImpostorSourceRegistry registry_a(owner_a);
        ImpostorSourceRegistry registry_b(owner_b);
        const uint64_t baked_a1 = registry_a.FindOrRegister(baked, &reason);
        const uint64_t baked_a2 = registry_a.FindOrRegister(baked, &reason);
        EXPECT(baked_a1 != 0u && baked_a1 == baked_a2);
        EXPECT(registry_a.GetSourceCount() == 1u);
        ImpostorSharedSourceRequest other_baked = baked;
        other_baked.asset_uri = "imp:pack(test):other";
        const uint64_t baked_other = registry_a.FindOrRegister(other_baked, &reason);
        EXPECT(baked_other != 0u && baked_other != baked_a1);
        EXPECT(registry_a.GetSourceCount() == 2u);
        other_baked.asset_uri.Clear();
        EXPECT(registry_a.FindOrRegister(other_baked, &reason) == 0u);
        EXPECT(reason == ImpostorSharedSourceReason::MissingAssetUri);

        ImpostorSharedSourceRequest auto_a;
        auto_a.kind = ImpostorSharedSourceKind::AutoGenerate;
        auto_a.generate.model_uri = "model://forest";
        auto_a.generate.spec.name = "ForestAliasA";
        auto_a.generate.spec.strategy = ImpostorGenerationStrategy::Full;
        auto_a.generate.spec.source_version = 1u;
        const uint64_t auto_id_a = registry_a.FindOrRegister(auto_a, &reason);
        EXPECT(auto_id_a != 0u);
        const ImpostorSharedSourceRecord *auto_rec = registry_a.Find(auto_id_a);
        EXPECT(auto_rec && auto_rec->kind == ImpostorSharedSourceKind::AutoGenerate
            && auto_rec->generate.spec.strategy == ImpostorGenerationStrategy::OnDemand
            && auto_rec->owner == owner_a);

        ImpostorSharedSourceRequest auto_alias = auto_a;
        auto_alias.generate.spec.name = "ForestAliasB";
        auto_alias.generate.spec.strategy = ImpostorGenerationStrategy::OnDemand;
        EXPECT(registry_a.FindOrRegister(auto_alias, &reason) == auto_id_a);

        ImpostorSharedSourceRequest auto_diff = auto_a;
        auto_diff.generate.spec.name = "ForestAliasA";
        auto_diff.generate.spec.width += 16u;
        const uint64_t auto_diff_id = registry_a.FindOrRegister(auto_diff, &reason);
        EXPECT(auto_diff_id != 0u && auto_diff_id != auto_id_a);
        auto_diff = auto_a;
        auto_diff.generate.spec.name = "SameAlias";
        auto_diff.generate.model_uri = "model://other";
        const uint64_t auto_uri_id = registry_a.FindOrRegister(auto_diff, &reason);
        EXPECT(auto_uri_id != 0u && auto_uri_id != auto_id_a);
        auto_diff = auto_a;
        auto_diff.generate.model_uri.Clear();
        EXPECT(registry_a.FindOrRegister(auto_diff, &reason) == 0u);
        EXPECT(reason == ImpostorSharedSourceReason::InvalidGenerateRequest);

        ImpostorSharedSourceRequest snapshot_req;
        snapshot_req.kind = ImpostorSharedSourceKind::PreResolvedSnapshot;
        snapshot_req.snapshot = SharedPtr<ImpostorSnapshot>(new ImpostorSnapshot());
        snapshot_req.snapshot->snapshot_id = 7u;
        snapshot_req.snapshot->job_id = 11u;
        const uint64_t snap_id = registry_a.FindOrRegister(snapshot_req, &reason);
        EXPECT(snap_id != 0u);
        EXPECT(registry_a.FindOrRegister(snapshot_req, &reason) == snap_id);
        ImpostorSharedSourceRequest snap_twin = snapshot_req;
        snap_twin.snapshot = SharedPtr<ImpostorSnapshot>(new ImpostorSnapshot());
        snap_twin.snapshot->snapshot_id = 7u;
        snap_twin.snapshot->job_id = 11u;
        const uint64_t snap_twin_id = registry_a.FindOrRegister(snap_twin, &reason);
        EXPECT(snap_twin_id != 0u && snap_twin_id != snap_id);
        snap_twin.snapshot->snapshot_id = 0u;
        EXPECT(registry_a.FindOrRegister(snap_twin, &reason) == 0u);
        EXPECT(reason == ImpostorSharedSourceReason::InvalidSnapshot);

        ImpostorSharedSourceRequest bad_kind = baked;
        bad_kind.kind = static_cast<ImpostorSharedSourceKind>(250u);
        EXPECT(registry_a.FindOrRegister(bad_kind, &reason) == 0u);
        EXPECT(reason == ImpostorSharedSourceReason::UnsupportedKind);

        uint64_t acquired_gen = 999u;
        EXPECT(registry_a.AcquireSnapshot(auto_id_a, &acquired_gen) == nullptr);
        EXPECT(acquired_gen == 0u);
        SharedPtr<ImpostorSnapshot> snap_v1(new ImpostorSnapshot());
        snap_v1->snapshot_id = 21u;
        snap_v1->job_id = 21u;
        EXPECT(!registry_a.PublishSnapshot(0u, snap_v1));
        EXPECT(!registry_a.PublishSnapshot(baked_a1, nullptr));
        EXPECT(registry_a.PublishSnapshot(baked_a1, snap_v1));
        EXPECT(registry_a.PublishSnapshot(baked_a1, snap_v1));
        EXPECT(registry_a.AcquireSnapshot(baked_a1, &acquired_gen).get() == snap_v1.get());
        EXPECT(acquired_gen == 1u);
        const SharedPtr<ImpostorSnapshot> old_consumer =
            registry_a.AcquireSnapshot(baked_a1, &acquired_gen);
        const uint64_t old_generation = acquired_gen;
        EXPECT(old_consumer.get() == snap_v1.get());
        SharedPtr<ImpostorSnapshot> snap_v2(new ImpostorSnapshot());
        snap_v2->snapshot_id = 22u;
        snap_v2->job_id = 22u;
        EXPECT(registry_a.PublishSnapshot(baked_a1, snap_v2));
        EXPECT(registry_a.AcquireSnapshot(baked_a1, &acquired_gen).get() == snap_v2.get());
        EXPECT(acquired_gen == 2u);
        EXPECT(old_consumer.get() == snap_v1.get() && old_consumer->snapshot_id == 21u);
        EXPECT(!registry_a.IsSnapshotGenerationCurrent(baked_a1, old_generation));
        EXPECT(registry_a.IsSnapshotGenerationCurrent(baked_a1, acquired_gen));
        EXPECT(registry_a.GetSourceCount() == 7u);
        EXPECT(!registry_a.PublishSnapshot(snap_id, snap_v2));
        EXPECT(registry_a.PublishSnapshot(auto_id_a, snap_v2));
        uint64_t auto_gen = 0u;
        EXPECT(registry_a.AcquireSnapshot(auto_id_a, &auto_gen).get() == snap_v2.get());
        EXPECT(auto_gen == 1u);

        const uint64_t auto_id_b = registry_b.FindOrRegister(auto_a, &reason);
        EXPECT(auto_id_b != 0u);
        const ImpostorSharedSourceRecord *auto_rec_b = registry_b.Find(auto_id_b);
        EXPECT(auto_rec_b && auto_rec_b->owner == owner_b);
        EXPECT(registry_a.Find(auto_id_a) && registry_a.Find(auto_id_a)->owner == owner_a);
        EXPECT(registry_b.GetSourceCount() == 1u);
        EXPECT(registry_b.GetOwner() == owner_b);
        EXPECT(registry_a.GetOwner() == owner_a);
    }

    void TestImpostorAutoSourceInputResolution()
    {
        using namespace hgl::scene::impostor;
        ImpostorBounds bounds{};
        EXPECT(TryMakeTrustedImpostorBounds(0.0f, 0.0f, 0.0f, 1.7f,
                                            1.0f, 2.0f, 3.0f, bounds));
        EXPECT(bounds.min.x == -1.0f && bounds.max.y == 2.0f && bounds.max.z == 3.0f);
        EXPECT(!TryMakeTrustedImpostorBounds(0.0f, 0.0f, 0.0f, 1.0f,
                                             1.0f, 0.0f, 1.0f, bounds));
        EXPECT(!TryMakeTrustedImpostorBounds(0.0f, 0.0f, 0.0f, -1.0f,
                                             1.0f, 1.0f, 1.0f, bounds));
        EXPECT(!TryMakeTrustedImpostorBounds(std::nanf(""), 0.0f, 0.0f, 1.0f,
                                             1.0f, 1.0f, 1.0f, bounds));
        EXPECT(!TryMakeTrustedImpostorBounds(0.0f, 0.0f, 0.0f, 1.0f,
                                             INFINITY, 1.0f, 1.0f, bounds));

        ImpostorGenerateSpec spec;
        spec.name = "AutoForest";
        spec.strategy = ImpostorGenerationStrategy::Full;
        EXPECT(ValidateImpostorGenerateSpecInput(spec));
        ImpostorBounds trusted{};
        EXPECT(TryMakeTrustedImpostorBounds(0.0f, 0.0f, 0.0f, 1.7f,
                                            1.0f, 1.0f, 1.0f, trusted));

        ImpostorAutoSourceInput input = ResolveImpostorAutoSourceInput(
            "model://forest", spec, &trusted);
        EXPECT(input.status == ImpostorSourceInputStatus::Ok);
        EXPECT(input.source_prepared && input.spec_valid && input.bounds_trusted);
        EXPECT(input.IsReadyForClassification());
        EXPECT(input.spec.strategy == ImpostorGenerationStrategy::OnDemand);
        EXPECT(input.model_uri == "model://forest");

        input = ResolveImpostorAutoSourceInput("", spec, &trusted);
        EXPECT(input.status == ImpostorSourceInputStatus::SourceMissing);
        EXPECT(!input.source_prepared && !input.IsReadyForClassification());

        ImpostorGenerateSpec invalid = spec;
        invalid.name.Clear();
        input = ResolveImpostorAutoSourceInput("model://forest", invalid, &trusted);
        EXPECT(input.status == ImpostorSourceInputStatus::SpecInvalid);
        EXPECT(!input.spec_valid && !input.IsReadyForClassification());
        invalid = spec;
        invalid.SetChannelFormat(ImpostorChannel::ShadedColor, ImpostorOutputFormat::RGB5A1);
        invalid.width = 31u;
        EXPECT(!ValidateImpostorGenerateSpecInput(invalid));
        invalid = spec;
        invalid.views.distribution = ImpostorViewDistribution::UpperHemisphere;
        invalid.views.azimuth_count = 0u;
        EXPECT(!ValidateImpostorGenerateSpecInput(invalid));

        input = ResolveImpostorAutoSourceInput("model://forest", spec, nullptr);
        EXPECT(input.status == ImpostorSourceInputStatus::BoundsUnavailable);
        EXPECT(input.source_prepared && input.spec_valid && !input.bounds_trusted);
        EXPECT(!input.IsReadyForClassification());
    }

    void TestImpostorDirectionLayoutAndReadyBitmap()
    {
        using namespace hgl::scene::impostor;
        ImpostorReadyBitmap bitmap;
        EXPECT(bitmap.IsEmpty() && bitmap.Count() == 0u);
        bitmap.SetReady(0u);
        bitmap.SetReady(2047u);
        bitmap.SetReady(2048u);
        EXPECT(bitmap.IsReady(0u) && bitmap.IsReady(2047u) && !bitmap.IsReady(2048u));
        EXPECT(bitmap.Count() == 2u);
        bitmap.SetReady(0u, false);
        EXPECT(!bitmap.IsReady(0u) && bitmap.Count() == 1u);
        bitmap.Clear();
        EXPECT(bitmap.IsEmpty());

        ImpostorGenerateSpec spec;
        spec.name = "DirectionState";
        spec.views.distribution = ImpostorViewDistribution::UpperHemisphere;
        spec.views.azimuth_count = 8u;
        spec.views.elevation_count = 4u;
        ImpostorDirectionState state;
        EXPECT(!state.HasLayout());
        EXPECT(!state.PublishSnapshot(nullptr));
        EXPECT(state.GetLayoutVersion() == 0u && state.GetReadyVersion() == 0u);

        EXPECT(state.BuildCold(spec));
        const uint64_t layout_v1 = state.GetLayoutVersion();
        const uint64_t ready_v1 = state.GetReadyVersion();
        const uint32_t layer_count = state.GetLayerCount();
        EXPECT(state.HasLayout() && layout_v1 == 1u && ready_v1 == 1u);
        EXPECT(layer_count > 0u && layer_count <= kImpostorReadyBitmapBitCount);
        EXPECT(state.GetReadyCount() == 0u && state.GetReadyBitmap().IsEmpty());
        EXPECT(!state.IsReady(0u));

        ImpostorGenerateSpec invalid = spec;
        invalid.views.azimuth_count = 0u;
        EXPECT(!state.BuildCold(invalid));
        EXPECT(state.GetLayoutVersion() == layout_v1 && state.GetReadyVersion() == ready_v1);
        EXPECT(state.GetLayerCount() == layer_count);

        ImpostorViewLayout layout;
        EXPECT(BuildImpostorViewLayout(spec.views, layout));
        EXPECT(!state.PublishSnapshotViews(spec, layout, nullptr, 0u, false));
        EXPECT(state.GetLayoutVersion() == layout_v1 && state.GetReadyVersion() == ready_v1);

        ImpostorGenerateSpec wrong_spec = spec;
        wrong_spec.views.azimuth_count = 6u;
        ImpostorViewLayout wrong_layout;
        EXPECT(BuildImpostorViewLayout(wrong_spec.views, wrong_layout));
        EXPECT(!state.PublishSnapshotViews(spec, wrong_layout, nullptr, 0u, true));
        EXPECT(!state.PublishSnapshotViews(wrong_spec, layout, nullptr, 0u, true));
        EXPECT(state.GetLayoutVersion() == layout_v1 && state.GetReadyVersion() == ready_v1);

        ValueArray<ImpostorViewState> partial;
        for (uint32_t i = 0u; i < layer_count; ++i)
            partial.Add(i == 0u ? ImpostorViewState::Ready : ImpostorViewState::Missing);
        EXPECT(state.PublishSnapshotViews(spec, layout, partial.GetData(),
                                          static_cast<uint32_t>(partial.GetCount()), true));
        EXPECT(state.GetLayoutVersion() == layout_v1
            && state.GetReadyVersion() == ready_v1 + 1u);
        EXPECT(state.GetReadyCount() == 1u && state.IsReady(0u) && !state.IsReady(1u));

        EXPECT(state.PublishSnapshotViews(spec, layout, nullptr, 0u, true));
        EXPECT(state.GetLayoutVersion() == layout_v1
            && state.GetReadyVersion() == ready_v1 + 2u);
        EXPECT(state.GetReadyCount() == layer_count);
        for (uint32_t i = 0u; i < layer_count; ++i)
            EXPECT(state.IsReady(i));

        SharedPtr<ImpostorSnapshot> invalid_snapshot(new ImpostorSnapshot());
        EXPECT(!state.PublishSnapshot(invalid_snapshot));
        EXPECT(state.GetReadyVersion() == ready_v1 + 2u
            && state.GetReadyCount() == layer_count);

        ImpostorGenerateSpec next_spec = spec;
        next_spec.views.azimuth_count = 6u;
        EXPECT(state.BuildCold(next_spec));
        EXPECT(state.GetLayoutVersion() == layout_v1 + 1u
            && state.GetReadyVersion() == ready_v1 + 3u);
        EXPECT(state.GetLayerCount() > 0u && state.GetReadyCount() == 0u);
    }

    // ── 判据 3：组件挂载与枚举（类型表登记生效）────────────────────────────

    void TestComponentMountAndEnumeration()
    {
        ECSContext ctx;

        Entity *e1 = ctx.CreateEntity<Entity>("ModelA");
        EXPECT(e1->GetContextAs<ECSContext>() == &ctx);
        ECSCoreContext core("CoreOnly");
        Entity *core_entity = core.CreateEntity();
        EXPECT(core_entity && !core_entity->GetContextAs<ECSContext>());
        auto *geometry = ctx.GetOrCreateGeometryData(e1);
        auto *material = ctx.RenderData().GetOrCreateMaterialData(e1);
        EXPECT(geometry && material);
        const auto authored = material->GetAuthoredGeneration();
        geometry->SetPrimitiveVariantPurpose(scene::PrimitiveVariantPurpose::DepthOnly);
        EXPECT(material->GetAuthoredGeneration() == authored + 1);
        auto *shadow = e1->AddComponent<ShadowProxy>();
        EXPECT(shadow);
        const auto shadow_revision = ctx.Spatial().GetStaticSceneRevision();
        shadow->SetMaxDistance(25.0f);
        EXPECT(ctx.Spatial().GetStaticSceneRevision() == shadow_revision + 1);
        shadow->SetMaxDistance(25.0f);
        EXPECT(ctx.Spatial().GetStaticSceneRevision() == shadow_revision + 1);
        geometry->SetPrimitiveVariantPurpose(scene::PrimitiveVariantPurpose::DepthOnly);
        EXPECT(material->GetAuthoredGeneration() == authored + 1);
        GPUModelRefComponent *ref = e1->AddComponent<GPUModelRefComponent>();
        EXPECT(ref != nullptr);
        EXPECT(ref->GetTemplateID() == 0u);
        const auto initial_template_revision = ctx.Runner().GetMainFrameTopology().Ledger().GetTopologyRevision(TopologyChange::ModelTemplate);
        ref->SetTemplateBinding(7u);
        EXPECT(ctx.Runner().GetMainFrameTopology().Ledger().GetTopologyRevision(TopologyChange::ModelTemplate) == initial_template_revision + 1);
        ref->SetTemplateBinding(7u);
        EXPECT(ctx.Runner().GetMainFrameTopology().Ledger().GetTopologyRevision(TopologyChange::ModelTemplate) == initial_template_revision + 1);
        ref->SetTemplateBinding(7u, true);
        EXPECT(ref->IsAutomaticallyNormalized());
        EXPECT(ctx.Runner().GetMainFrameTopology().Ledger().GetTopologyRevision(TopologyChange::ModelTemplate) == initial_template_revision + 2);

        Entity *e2 = ctx.CreateEntity<Entity>("BatchB");
        GPUInstancedModelBatchComponent *batch = e2->AddComponent<GPUInstancedModelBatchComponent>();
        EXPECT(batch != nullptr);
        batch->template_id = 9u;
        batch->AddMatrix(math::Matrix4f(1.0f));

        ValueArray<GPUModelRefComponent *> refs;
        ctx.GetComponents<GPUModelRefComponent>(refs);
        EXPECT(refs.GetCount() == 1);
        EXPECT(refs.GetData()[0]->GetTemplateID() == 7u);

        ValueArray<GPUInstancedModelBatchComponent *> batches;
        ctx.GetComponents<GPUInstancedModelBatchComponent>(batches);
        EXPECT(batches.GetCount() == 1);
        EXPECT(batches.GetData()[0]->template_id == 9u);
    }

    // ── 判据 4：动静 TRS 规范（T2.3）───────────────────────────────────────
    //   · Mobility::Static 建行 ⇒ 行号进静态段名单；初始化写 TRS 后不再标脏
    //   · Mobility::Movable 建行 ⇒ 进可动段名单
    //   · SetMobility 换段：旧段名单移除、新段名单加入（渲染上传按段分流）
    //   · 组件侧不存 TRS ⇒ GPUModelRefComponent 与变换行互不复制数据

    void TestStaticDynamicTransformConvention()
    {
        ECSContext ctx;

        Entity *stat = ctx.CreateEntity<Entity>("StaticModel");
        GPUModelRefComponent *sref = stat->AddComponent<GPUModelRefComponent>();
        sref->SetTemplateBinding(3u);
        const TransformID sid = ctx.Spatial().CreateTransform(stat->GetEntityID(), Mobility::Static);
        TransformAccessor stf = ctx.Spatial().GetTransformByEntity(stat->GetEntityID());
        EXPECT(stf.IsStatic());
        stf.SetLocalPosition(glm::vec3(10.0f, 0.0f, 2.0f));

        Entity *dyn = ctx.CreateEntity<Entity>("MovableModel");
        GPUModelRefComponent *dref = dyn->AddComponent<GPUModelRefComponent>();
        dref->SetTemplateBinding(4u);
        const TransformID did = ctx.Spatial().CreateTransform(dyn->GetEntityID(), Mobility::Movable);
        TransformAccessor dtf = ctx.Spatial().GetTransformByEntity(dyn->GetEntityID());
        EXPECT(dtf.IsMovable());

        // 段名单归属
        auto inList = [](const ValueArray<TransformID> &list, TransformID id)
        {
            for (const TransformID t : list) if (t == id) return true;
            return false;
        };
        EXPECT(inList(ctx.Spatial().GetStaticTransforms(), sid));
        EXPECT(!inList(ctx.Spatial().GetMovableTransforms(), sid));
        EXPECT(inList(ctx.Spatial().GetMovableTransforms(), did));

        // 换段：静态 → 可动
        stf.SetMobility(Mobility::Movable);
        EXPECT(stf.IsMovable());
        EXPECT(!inList(ctx.Spatial().GetStaticTransforms(), sid));
        EXPECT(inList(ctx.Spatial().GetMovableTransforms(), sid));

        // 换段：可动 → 静态
        dtf.SetMobility(Mobility::Static);
        EXPECT(dtf.IsStatic());
        EXPECT(!inList(ctx.Spatial().GetMovableTransforms(), did));
        EXPECT(inList(ctx.Spatial().GetStaticTransforms(), did));

        // 世界矩阵求值不依赖组件字段（组件零 TRS 复制）
        const glm::mat4 m = stf.GetWorldMatrix();
        EXPECT(glm::distance(glm::vec3(m[3][0], m[3][1], m[3][2]),
                             glm::vec3(10.0f, 0.0f, 2.0f)) < 1e-4f);
    }

    // ── 判据 5：RingLayout 历史帧基址计算与循环回绕（T7.1）──────────────────

    void TestRingLayoutPrevBase()
    {
        ::hgl::render::vulkan::RingLayout ring(3);
        const uint32_t static_count = 100;
        const uint32_t dynamic_count = 50;

        ring.SetFrameIndex(0);
        EXPECT(ring.GetFrameIndex() == 0u);
        EXPECT(ring.GetPrevFrameIndex() == 2u);
        EXPECT(ring.GetBaseIndex(static_count, dynamic_count) == 100u);
        EXPECT(ring.GetPrevBaseIndex(static_count, dynamic_count) == 200u);

        ring.SetFrameIndex(1);
        EXPECT(ring.GetFrameIndex() == 1u);
        EXPECT(ring.GetPrevFrameIndex() == 0u);
        EXPECT(ring.GetBaseIndex(static_count, dynamic_count) == 150u);
        EXPECT(ring.GetPrevBaseIndex(static_count, dynamic_count) == 100u);

        ring.SetFrameIndex(2);
        EXPECT(ring.GetFrameIndex() == 2u);
        EXPECT(ring.GetPrevFrameIndex() == 1u);
        EXPECT(ring.GetBaseIndex(static_count, dynamic_count) == 200u);
        EXPECT(ring.GetPrevBaseIndex(static_count, dynamic_count) == 150u);
    }

    // ── 判据 6：EntityGPUTable 双帧变换行下发与事实保持（T7.1）──────────────

    void TestEntityGPUTablePrevTransform()
    {
        EntityGPUTable table;
        EntityID id{ 1, 1 };
        table.Activate(id);

        EntityGPU *row = table.Row(id);
        EXPECT(row != nullptr);
        EXPECT(row && row->entity_generation == id.generation);
        EXPECT(row->prev_transform_id == 0u);

        // 静态实体行号：前后帧恒等（row == prev_row）
        table.SetTransformRow(id, 10u, 10u);
        EXPECT(row->row[uint32_t(ComponentType::Transform)] == 10u);
        EXPECT(row->prev_transform_id == 10u);

        // 可动实体行号：随环帧槽分流（当前帧 512，前一帧 256）
        table.SetTransformRow(id, 512u, 256u);
        EXPECT(row->row[uint32_t(ComponentType::Transform)] == 512u);
        EXPECT(row->prev_transform_id == 256u);

        // SetModelFacts 默认 0 时不冲掉已算出的 prev_transform_id
        table.SetModelFacts(id, 42u, 0xFFFFFFFFull, 5u, 0u);
        EXPECT(row->model_template_id == 42u);
        EXPECT(row->custom_data_index == 5u);
        EXPECT(row->prev_transform_id == 256u);

        // 显式传入非零 override 时覆盖
        table.SetModelFacts(id, 42u, 0xFFFFFFFFull, 5u, 999u);
        EXPECT(row->prev_transform_id == 999u);

        table.Deactivate(id);
        const EntityID replacement{id.index, 3u};
        table.Activate(replacement);
        EXPECT(row->entity_generation == replacement.generation);
        EXPECT(EntityGPUTable::IsActive(*row));
    }

    void TestEntityGPUTableActiveHighWater()
    {
        EntityGPUTable table;
        EXPECT(table.GetActiveHighWater() == 0u);

        const EntityID low{10u, 1u};
        const EntityID sparse{40000u, 1u};
        const EntityID next_page{66u, 1u};

        table.Activate(low);
        EXPECT(table.GetActiveHighWater() == 11u);

        // Sparse high index must remain addressable and extend the dispatch bound.
        table.Activate(sparse);
        EXPECT(table.GetActiveHighWater() == 40001u);
        EXPECT(table.Row(sparse) != nullptr);
        EXPECT(table.Row(sparse) && EntityGPUTable::IsActive(*table.Row(sparse)));

        // Removing the tail lowers the active high-water to the previous active row.
        table.Deactivate(sparse);
        EXPECT(table.GetActiveHighWater() == 11u);

        table.Activate(next_page);
        EXPECT(table.GetActiveHighWater() == 67u);
        table.Deactivate(low);
        EXPECT(table.GetActiveHighWater() == 67u);
        table.Deactivate(next_page);
        EXPECT(table.GetActiveHighWater() == 0u);

        // Double deactivate must not underflow page counts or resurrect rows.
        const EntityID reuse{65u, 2u};
        table.Activate(low);
        table.Activate(reuse);
        EXPECT(table.GetActiveHighWater() == 66u);
        table.Deactivate(reuse);
        table.Deactivate(reuse);
        EXPECT(table.GetActiveHighWater() == 11u);
        table.Deactivate(low);
        EXPECT(table.GetActiveHighWater() == 0u);

        EXPECT(EntityGPUTable::ComputeWorkGroupCount(0u, 64u) == 0u);
        EXPECT(EntityGPUTable::ComputeWorkGroupCount(1u, 64u) == 1u);
        EXPECT(EntityGPUTable::ComputeWorkGroupCount(64u, 64u) == 1u);
        EXPECT(EntityGPUTable::ComputeWorkGroupCount(65u, 64u) == 2u);
        EXPECT(EntityGPUTable::ComputeWorkGroupCount(40001u, 64u) == 626u);
    }

    void TestEntityGPUTableZeroGenerationSentinel()
    {
        EntityGPUTable table;
        const EntityID id{ 2u, 0u };   // 历史缺陷形态：generation 为 0
        table.Activate(id);

        EntityGPU *row = table.Row(id);
        EXPECT(row != nullptr);
        EXPECT(row && row->entity_generation == 1u);   // 写入侧兜底到 1
        EXPECT(table.CountActiveZeroGeneration() == 0u);

        if (row)
        {
            row->entity_generation = 0u;               // 模拟未来回归
            EXPECT(table.CountActiveZeroGeneration() == 1u);
        }

        table.Deactivate(id);
        EXPECT(table.CountActiveZeroGeneration() == 0u);
    }

    void TestComponentRefreshPreservesTransformRow()
    {
        ECSContext ctx;
        Entity *entity = ctx.CreateEntity<Entity>("TransformRefresh");
        EXPECT(entity != nullptr);
        if (!entity)
            return;

        EntityGPUTable &table = ctx.EntityRenderState().EntityGPU();
        const EntityID id = entity->GetEntityID();
        table.SetTransformRow(id, 512u, 256u);

        EXPECT(entity->AddComponent<GeometryData>() != nullptr);
        const EntityGPU *row = table.Row(id);
        EXPECT(row->row[uint32_t(ComponentType::Transform)] == 512u);
        EXPECT(row->type[uint32_t(ComponentType::Transform)] == uint8_t(ComponentType::Transform));
        EXPECT(row->prev_transform_id == 256u);
        EXPECT(row->row[uint32_t(ComponentType::Geometry)] == entity->GetComponentRow(ComponentType::Geometry));
        EXPECT(row->type[uint32_t(ComponentType::Geometry)] == uint8_t(ComponentType::Geometry));

        entity->DetachAllComponents();
        EXPECT(row->row[uint32_t(ComponentType::Transform)] == 512u);
        EXPECT(row->type[uint32_t(ComponentType::Transform)] == uint8_t(ComponentType::Transform));
        EXPECT(row->prev_transform_id == 256u);
        EXPECT(row->row[uint32_t(ComponentType::Geometry)] == 0u);
        EXPECT(row->type[uint32_t(ComponentType::Geometry)] == 0u);
    }

    void TestWorldEntityRenderStateLifecycle()
    {
        WorldEntityRenderState state;
        const EntityID id{17u, 3u};

        state.ActivateEntityRow(id);
        const EntityGPU *row = state.EntityGPU().Row(id);
        EXPECT(row != nullptr);
        EXPECT(row && EntityGPUTable::IsActive(*row));

        const scene::RenderItemDescriptor ids{1u, 2u, 3u, 4u};
        state.EntityRenderIDs().SetRenderIDs(0, id, ids);
        const scene::RenderItemDescriptor *published = state.EntityRenderIDs().Row(0, id.index);
        EXPECT(published != nullptr);
        EXPECT(published && *published == ids);

        state.DeactivateEntityRow(id);
        EXPECT(row && !EntityGPUTable::IsActive(*row));
        const scene::RenderItemDescriptor *cleared = state.EntityRenderIDs().Row(0, id.index);
        EXPECT(cleared != nullptr);
        EXPECT(cleared && *cleared == scene::RenderItemDescriptor{});
    }

    void TestContextEntityRenderStateFacade()
    {
        ECSContext ctx;
        Entity *entity = ctx.CreateEntity<Entity>("EntityRenderStateFacade");
        EXPECT(entity != nullptr);
        if (!entity)
            return;

        const EntityID id = entity->GetEntityID();
        const EntityGPU *row = ctx.EntityRenderState().EntityGPU().Row(id);
        EXPECT(row && EntityGPUTable::IsActive(*row));
        const scene::RenderItemDescriptor ids{5u, 6u, 7u, 8u};
        ctx.EntityRenderState().EntityRenderIDs().SetRenderIDs(0, id, ids);
        ctx.DestroyEntity(id);

        EXPECT(row && !EntityGPUTable::IsActive(*row));
        const scene::RenderItemDescriptor *cleared = ctx.EntityRenderState().EntityRenderIDs().Row(0, id.index);
        EXPECT(cleared && *cleared == scene::RenderItemDescriptor{});
    }

    void TestEntityRenderDataCleanup()
    {
        ECSContext ctx;
        auto *first = ctx.CreateEntity("RenderDataWithSlot");
        auto *second = ctx.CreateEntity("RenderDataWithoutSlot");
        EXPECT(first && second);
        if (!first || !second)
            return;

        const EntityID first_id = first->GetEntityID();
        const EntityID second_id = second->GetEntityID();
        auto *first_material = ctx.RenderData().GetOrCreateMaterialData(first);
        EXPECT(first_material != nullptr);
        EXPECT(first_material && first_material->GetWorldRenderData() == &ctx.RenderData());
        EXPECT(ctx.RenderData().GetOrCreateMaterialData(second) != nullptr);
        ctx.RenderData().GetOrCreateMaterialRuntimeSlot(first_id);

        ::hgl::mtl::MaterialPipelineConfig config;
        config.wireframe = true;
        auto &pipelines = ctx.RenderData().GetMaterialRuntimePipelineTable();
        pipelines.Set(first_id, nullptr, nullptr, nullptr, config);
        pipelines.Set(second_id, nullptr, nullptr, nullptr, config);
        EXPECT(pipelines.GetConfig(first_id, nullptr).wireframe);
        EXPECT(pipelines.GetConfig(second_id, nullptr).wireframe);

        ctx.DestroyEntity(first_id);
        EXPECT(!ctx.RenderData().GetMaterialData(first_id));
        EXPECT(!ctx.RenderData().GetMaterialRuntimeSlot(first_id));
        EXPECT(!pipelines.GetConfig(first_id, nullptr).wireframe);

        ctx.Shutdown();
        EXPECT(!ctx.RenderData().GetMaterialData(second_id));
        EXPECT(!pipelines.GetConfig(second_id, nullptr).wireframe);
    }
}//namespace

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    logger::InitLogger(OS_TEXT("TestGPUModelComponents"));

    TestModelRefDefaultsAndMask();
    TestBatchInstanceAccounting();
    TestImpostorSourceResolutionContract();
    TestImpostorSharedSourceIdentity();
    TestImpostorAutoSourceInputResolution();
    TestImpostorDirectionLayoutAndReadyBitmap();
    TestComponentMountAndEnumeration();
    TestStaticDynamicTransformConvention();
    TestRingLayoutPrevBase();
    TestEntityGPUTablePrevTransform();
    TestEntityGPUTableActiveHighWater();
    TestEntityGPUTableZeroGenerationSentinel();
    TestComponentRefreshPreservesTransformRow();
    TestWorldEntityRenderStateLifecycle();
    TestContextEntityRenderStateFacade();
    TestEntityRenderDataCleanup();
    TestGPUResourcesDirectDomainWiring();
    TestRenderDataDirectDomainWiring();

    if (g_fail > 0)
    {
        GLogError(u8"=== TestGPUModelComponents: %d 项判据失败 ===", g_fail);
        return 1;
    }

    GLogInfo(u8"=== TestGPUModelComponents: 全部测试通过 ===");
    return 0;
}

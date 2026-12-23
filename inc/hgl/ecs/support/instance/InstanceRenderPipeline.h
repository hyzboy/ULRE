#pragma once

#include<hgl/type/ManagedArray.h>
#include<hgl/type/String.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/type/ValueArray.h>
#include<hgl/util/hash/FNV1a.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/core/ResourceHolderRights.h>
#include<hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/scene/render/InstanceStaticHierarchy.h>
#include<hgl/scene/render/CardShadowProxyContract.h>
#include<hgl/ecs/core/entity/EntityHandle.h>
#include<hgl/ecs/core/entity/ComponentRow.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/render/vulkan/VkContractAliases.h>
#include<hgl/render/vulkan/VkFwd.h>
#include<cstdint>

namespace hgl::ecs
{
    class ECSContext;
    class GPUCullSystem;
    class ImpostorBillboardBatch;
    class InstanceBatchInternalAccess;
    struct InstanceBatchComponent;

    /// Built-in 2D instance primitive shapes sharing the same transform/data path.
    enum class InstancePrimitiveType : uint8_t
    {
        Square = 0, ///< Local XZ unit quad [-1,1] x [-1,1], +Y front.
        Circle = 1, ///< Local XZ unit disc, radius 1, +Y front (64 segments).
        Cube = 2,   ///< Local cube [-1,1]^3, +Y front; 3D model shape validation primitive.
        Count
    };

    /// Generic GPU instance render pipeline.
    ///
    /// Batches are explicit compact records (InstanceBatch); no per-instance ECS
    /// entity/TransformAccessor is created. Orientation and size are independent;
    /// each supported combination is a separate shader/pipeline variant indexed by
    ///   mode = orientation_index * 2 + (FixedPixelSize ? 1 : 0)
    /// with orientation_index: World=0, FaceCameraLocalY=1, ScreenParallel=2,
    /// AxisLocked=3, VelocityAligned=4.
    class InstanceRenderPipeline;

    /// Owns persistent entity -> internal shadow-only card proxy batch bindings.
    /// Communicates with InstanceRenderPipeline only through its batch facades
    /// and internal proxy batch APIs.
    class EntityCardShadowProxySync final
    {
    public:
        void Sync(InstanceRenderPipeline *pipeline, ECSContext *context);

    private:
        struct Binding
        {
            hgl::ecs::EntityID entity_id{};
            uint32_t batch_index = UINT32_MAX;
            scene::ssbo::InstanceBatchMobility mobility = scene::ssbo::InstanceBatchMobility::Static;
            bool active = false;
            bool has_row = false;
            float last_position[3] = { 0.0f, 0.0f, 0.0f };
            uint32_t last_texture_layer = UINT32_MAX;
            uint64_t last_transform_version = 0u;
            scene::render::CardShadowProxyConfig config{};
        };
        ValueArray<Binding> bindings_;
    };

    class InstanceRenderPipeline final : public RenderPipelineBase
    {
        friend class ImpostorBillboardBatch;
        friend class InstanceBatchInternalAccess;
    public:

        static const AnsiString kName;
        static constexpr uint32_t kMaxInstanceBatches = 256u;
        static constexpr uint32_t kPassKindCount = 4u;

        /// Per-instance material rows are read only by the shadow-receive
        /// fragment path (shadow_pcf.glsl) and by card shadow owner layers
        /// (HGL_CARD_SHADOW_LAYER_WRITE). Other passes must neither generate
        /// nor register them.
        static constexpr bool PassRequiresMaterialRows(const bool card_layer_pass,
                                                       const bool shadow_pass,
                                                       const bool shadow_receive,
                                                       const bool impostor_pbr = false)
        {
            return card_layer_pass
                || (!shadow_pass && shadow_receive && !impostor_pbr);
        }

        enum class InstanceCoverageMode : uint8_t
        {
            Opaque = 0,
            AlphaTest = 1,
            Dither = 2,
            AlphaBlend = 3
        };

        struct SmallObjectCullingConfig
        {
            bool color_enabled = false;
            float color_min_projected_pixels = 0.0f;
            bool shadow_enabled = false;
            float shadow_min_shadow_pixels = 0.0f;
        };

        struct ShadowCasterSnapshot
        {
            bool initialized = false;
            bool relevant = false;
            bool enabled = false;
            uint64_t data_revision = 0u;
            uint64_t generation = 0u;
            InstanceCoverageMode coverage = InstanceCoverageMode::Opaque;
            hgl::TextureHandle texture{};
            bool texture_ready = false;
            uint64_t texture_unique_id = 0u;
            uint64_t texture_content_revision = 0u;
            uint32_t texture_layer_count = 0u;
            bool shadow_culling_enabled = false;
            float shadow_min_pixels = 0.0f;
            uint64_t reference_camera_signature = 0u;
        };

        struct BatchHierarchyState
        {
            BatchHierarchyState() {}
            ~BatchHierarchyState() {}
            scene::render::InstanceStaticHierarchy hierarchy{};
            uint64_t hierarchy_attempt_revision = 0u;
            uint64_t hierarchy_attempt_generation = 0u;
            uint32_t hierarchy_attempt_primitive = UINT32_MAX;
            bool hierarchy_attempted = false;
        };

        struct BatchAlphaSortState
        {
            BatchAlphaSortState() {}
            ~BatchAlphaSortState() {}
            BufferHandle alpha_sorted_slots[scene::InstanceBatch::kGPURingSlotCount]{};
            bool warned_alpha_sort = false;
        };

        struct BatchShadowState
        {
            BatchShadowState() {}
            ~BatchShadowState() {}
            bool cast_shadow = false;
            bool shadow_receive = false;
            bool shadow_exclude_self = false;
            bool shadow_only = false;
            /// 仅普通阴影 pass 绘制的投影批次（光源方向 Impostor 视图），颜色/卡片层跳过。
            bool shadow_projection_only = false;
            bool impostor_shadow = false;
            bool impostor_shadow_managed = false;
            ShadowCasterSnapshot shadow_snapshot{};
            scene::render::CardShadowProxyConfig card_shadow_proxy{};
            scene::render::ShadowOwnerId entity_card_owner = scene::render::kInvalidShadowOwnerId;
            BufferHandle card_shadow_slots[scene::InstanceBatch::kGPURingSlotCount]{};
            ValueArray<scene::ssbo::InstanceTransformRow> card_shadow_rows{};
        };

        struct BatchHandle
        {
            uint32_t index = UINT32_MAX;
            uint32_t generation = 0u;
            const ECSContext *world = nullptr;
            bool IsValid() const { return index != UINT32_MAX && generation != 0u && world != nullptr; }
            bool operator==(const BatchHandle &other) const
            {
                return index == other.index && generation == other.generation && world == other.world;
            }
        };

        struct GpuIndirectSourceBinding
        {
            GPUCullSystem *cull = nullptr;
            uint32_t cull_pass = 0u;
            uint32_t entity_index = 0u;
        };

        /// Sealed during build before model expansion consumes the drawable
        /// qualification. Any render-stage rejection of a valid preparation is
        /// a transitive failure, never an ordinary empty-batch skip.
        struct PreparedProxyDraw
        {
            bool valid = false;
            GPUCullSystem *cull = nullptr;
            uint32_t cull_pass = 0u;
            uint32_t entity_index = 0u;
            uint32_t command_slot = 0u;
            uint32_t command_count = 0u;
            uint32_t rows_per_segment = 0u;
            uint32_t draw_version = 0u;
            uint64_t source_generation = 0u;
            uint64_t topology_generation = 0u;
            uint64_t frame_serial = 0u;
        };

        enum class GpuIndirectRecordFault : uint8_t
        {
            None = 0,
            BeforeRenderingUse,
            PipelineBinding,
            SegmentCommandUse,
            ProxyRowUse,
            IndirectCommandUse,
        };

        struct BatchRecord
        {
            scene::InstanceBatch batch;
            bool active = true;
            uint32_t slot_generation = 1u;
            const ECSContext *owner_world = nullptr;
            ComponentRow::Identity source_identity{};
            uint8_t producer_kind = 0u;
            AnsiString name;
            uint32_t draw_param_row_id[kPassKindCount] = {}; // color / shadow / card layer 1 / card layer 2
            uint32_t frame_slot = 0u;
            InstancePrimitiveType primitive = InstancePrimitiveType::Square;
            hgl::TextureHandle texture_array{};
            hgl::ResourceHolderShare<TextureAssetTag> texture_array_share;
            hgl::ResourceHolderShare<TextureAssetTag> card_shadow_texture_share;
            bool impostor_pbr = false;
            hgl::TextureHandle impostor_channels[5]{};
            hgl::ResourceHolderShare<TextureAssetTag> impostor_channel_shares[5];
            uint64_t impostor_view_meta_addr = 0u;
            uint32_t bindless_texture_handle = 0u;
            uint32_t texture_layer_count = 0u;
            uint64_t texture_unique_id = 0u;
            bool warned_unavailable = false;
            bool warned_layer = false;
            bool warned_shadow_unsupported = false;
            bool warned_reference_camera = false;
            bool draw_ready = false;
            bool enabled = true;
            BufferHandle compact_slots[scene::InstanceBatch::kGPURingSlotCount]{};
            scene::InstanceDrawSourceView draw_source{};
            GpuIndirectSourceBinding gpu_indirect_binding{};
            PreparedProxyDraw prepared_proxy_draw[kPassKindCount]{};
            bool gpu_proxy_qualified[kPassKindCount]{};
            uint64_t gpu_fallback_hold_serial = 0u;
            uint32_t gpu_command_slot[kPassKindCount]{};
            uint32_t gpu_command_count[kPassKindCount]{};
            uint64_t gpu_source_generation[kPassKindCount]{};
            uint64_t gpu_source_topology_generation[kPassKindCount]{};
            uint64_t gpu_source_frame_serial[kPassKindCount]{};
            /// Per-instance MaterialInstanceAddresses rows carrying receiver ShadowOwnerId.
            BufferHandle material_rows_slots[kPassKindCount]{};
            uint64_t material_rows_addr[kPassKindCount]{};
            InstanceCoverageMode coverage_mode = InstanceCoverageMode::Opaque;
            BatchHierarchyState *hierarchy_state = nullptr;
            BatchAlphaSortState *alpha_sort_state = nullptr;
            BatchShadowState *shadow_state = nullptr;
        };

        struct CullingStats
        {
            uint64_t color_passes = 0u;
            uint64_t shadow_passes = 0u;
            uint64_t nodes_visited = 0u;
            uint64_t leaf_instance_tests = 0u;
            uint64_t linear_instance_tests = 0u;
            uint64_t instances_submitted = 0u;
            uint64_t instances_culled = 0u;
            uint64_t hierarchy_builds = 0u;
            uint64_t hierarchy_rebuilds = 0u;
            uint64_t hierarchy_fallbacks = 0u;
        };

    private:

        struct InstanceProgramKey
        {
            uint32_t pass_kind = 0u;
            uint32_t shader_mode = 0u;
            uint32_t coverage = 0u;
            uint32_t textured = 0u;
            uint32_t flags = 0u;
            uint32_t alpha_cutoff_bits = 0u;

            bool operator==(const InstanceProgramKey &other) const noexcept
            {
                return pass_kind == other.pass_kind
                    && shader_mode == other.shader_mode
                    && coverage == other.coverage
                    && textured == other.textured
                    && flags == other.flags
                    && alpha_cutoff_bits == other.alpha_cutoff_bits;
            }
        };

        struct InstanceProgramKeyHash
        {
            size_t operator()(const InstanceProgramKey &key) const noexcept
            {
                hgl::hash::FNV1aHasher64 h;
                h << key.pass_kind << key.shader_mode << key.coverage
                  << key.textured << key.flags << key.alpha_cutoff_bits;
                return static_cast<size_t>(h.Result());
            }
        };

        struct InstancePipelineKey
        {
            InstanceProgramKey program{};
            ::hgl::render::vulkan::RenderPass *render_pass = nullptr;

            bool operator==(const InstancePipelineKey &other) const noexcept
            {
                return program == other.program && render_pass == other.render_pass;
            }
        };

        struct InstancePipelineKeyHash
        {
            size_t operator()(const InstancePipelineKey &key) const noexcept
            {
                hgl::hash::FNV1aHasher64 h;
                h << key.program.pass_kind << key.program.shader_mode << key.program.coverage
                  << key.program.textured << key.program.flags << key.program.alpha_cutoff_bits
                  << reinterpret_cast<uintptr_t>(key.render_pass);
                return static_cast<size_t>(h.Result());
            }
        };

        struct ModeResources
        {
            ::hgl::render::vulkan::ShaderProgram *program = nullptr;
            ::hgl::mtl::ResolvedMaterialRenderState recipe_state{};
            bool recipe_state_valid = false;
            bool recipe_pipeline = false;
            bool program_attempted = false;
        };

        struct PipelineEntry
        {
            ::hgl::render::vulkan::Pipeline *pipeline = nullptr;
            PipelineHandle pipeline_handle{};
            ::hgl::mtl::MaterialPipelineConfig resolved_config{};
        };

        ECSContext *context_ = nullptr;
        ::hgl::render::vulkan::Device *device_ = nullptr;
        scene::BufferManager *buffer_manager_ = nullptr;
        scene::Geometry *geometries_[static_cast<uint32_t>(InstancePrimitiveType::Count)]{};
        ::hgl::render::vulkan::Buffer *mesh_draw_commands_ = nullptr;
        ::hgl::render::vulkan::Buffer *texture_bindings_ = nullptr;
        bool initialized_ = false;
        bool shutdown_deferred_ = false;

        ::hgl::mtl::MaterialPipelineConfig pipeline_config_{};
        static constexpr uint32_t kMaxGpuSegmentCommands = kMaxInstanceBatches;
        ::hgl::render::vulkan::Buffer *gpu_segment_commands_ = nullptr;
        GpuIndirectRecordFault diagnostic_gpu_record_fault_ = GpuIndirectRecordFault::None;
        bool FailProxyRecord(BatchRecord &record, uint32_t pass_kind,
                             uint64_t frame_serial, const char *reason);
        static constexpr uint32_t kTransformModeCount = 10u;
        UnorderedMap<InstanceProgramKey, ModeResources, InstanceProgramKeyHash> programs_;
        UnorderedMap<InstancePipelineKey, PipelineEntry, InstancePipelineKeyHash> pipelines_;
        uint32_t card_layer_input_owner_handle_ = 0u; // Layer1 owner bindless texture for Layer2 read
        ::hgl::render::vulkan::Texture2D *card_layer_input_owner_texture_ = nullptr; // read-use evidence for Layer2 sampling
        bool card_shadow_partition_enabled_ = false; // Internal CSM partition routing (legacy default false).
        ::hgl::mtl::MaterialPipelineConfig shadow_pipeline_config_{};
        SmallObjectCullingConfig small_object_culling_{};
        bool hism_enabled_ = true;
        CullingStats culling_stats_{};
        ValueArray<scene::ssbo::InstanceTransformRow> compact_rows_;
        ValueArray<scene::render::ShadowOwnerId> compact_owner_ids_;
        ValueArray<::hgl::mtl::MaterialInstanceAddresses> material_rows_;
        ValueArray<uint32_t> node_stack_;
        struct AlphaSortEntry
        {
            uint32_t source = 0u;
            float depth = 0.0f;
        };
        ValueArray<AlphaSortEntry> alpha_entries_;
        ValueArray<AlphaSortEntry> alpha_scratch_;
        ValueArray<scene::ssbo::InstanceTransformRow> alpha_rows_;
        uint64_t shadow_caster_revision_ = 1u;
        ManagedArray<BatchRecord> batches_;

        struct ComponentBatchRecord
        {
            ComponentRow::Identity identity;
            uint32_t batch_index = UINT32_MAX;
            uint32_t published_revision = 0u;
            uint32_t published_count = 0u;
            uint32_t published_capacity = 0u;
            uint64_t published_host_transform_version = 0ull;
            AnsiString resolved_texture_uri;
            hgl::TextureHandle resolved_texture{};
            hgl::TextureHandle published_texture{};
            uint32_t permanent_failed_revision = 0u;
            uint64_t host_transform_version = 0ull;
            bool host_transform_valid = false;
            bool permanent_failed = false;
            bool presented = false;
            bool cast_shadow_active = false;
            AnsiString last_status;
        };
        ManagedArray<ComponentBatchRecord> component_batches_;
        ValueArray<scene::ssbo::InstanceTransformRow> component_rows_scratch_;
        void SyncComponents();
        bool ApplyComponentBatch(const InstanceBatchComponent &component,
                                 ComponentBatchRecord &record,
                                 AnsiString &out_status,
                                 bool &out_retryable);
        void RevokeComponentBatch(ComponentBatchRecord &record);
        void DestroyComponentBatch(ComponentBatchRecord &record);
        ManagedArray<BatchHierarchyState> hierarchy_states_;
        ManagedArray<BatchAlphaSortState> alpha_sort_states_;
        ManagedArray<BatchShadowState> shadow_states_;
        ValueArray<uint32_t> free_batch_slots_;

        BatchHierarchyState &EnsureHierarchyState(BatchRecord &record);
        const BatchHierarchyState &ReadHierarchyState(const BatchRecord &record) const;
        BatchAlphaSortState &EnsureAlphaSortState(BatchRecord &record);
        const BatchAlphaSortState &ReadAlphaSortState(const BatchRecord &record) const;
        BatchShadowState &EnsureShadowState(BatchRecord &record);
        const BatchShadowState &ReadShadowState(const BatchRecord &record) const;

        EntityCardShadowProxySync entity_card_proxy_sync_;
        bool entity_card_capacity_warned_ = false;
        uint32_t CreateEntityCardProxyBatch(const scene::ssbo::InstanceTransformBatchConfig &config,
                                            const char *name, scene::render::ShadowOwnerId owner);
        void SetEntityCardProxyOwner(uint32_t index, scene::render::ShadowOwnerId owner);
        void ResetBatchProxyDiagnostics(uint32_t index);

        bool Initialize();
        ModeResources *FindOrCreateProgram(const InstanceProgramKey &key);
        PipelineEntry *GetOrCreatePipeline(const InstanceProgramKey &key, ModeResources &mode,
                                           ::hgl::render::vulkan::RenderPass *active_pass);
        void ReleaseModeResources();
        static uint32_t ResolveShaderMode(const scene::ssbo::InstanceTransformBatchConfig &config);
        bool AcquireBatchTextureShare(hgl::TextureHandle handle,
                                      hgl::ResourceHolderShare<TextureAssetTag> &out_share);
        void InvalidateBatchDerivedState(BatchRecord &record);



    public:

        friend struct InstanceRenderPipelineTestAccess;
        friend class EntityCardShadowProxySync;

        explicit InstanceRenderPipeline(ECSContext *context);
        ~InstanceRenderPipeline() override;

        const AnsiString &GetName() const override;
        ECSContext *GetWorld() const override;

        bool PrepareFrame() override;
        void RunCollect() override {}
        void RunCull() override {}
        void RunSort() override {}
        void RunBuild() override;
        void RunSync() override {}
        void Render(::hgl::render::vulkan::RenderCmdBuffer *cmd) override;
        void Shutdown() override;

        // Internal batch storage API. Public callers use InstanceBatchComponent;
        // internal systems authorize through InstanceBatchInternalAccess.
        uint32_t CreateBatch(const scene::ssbo::InstanceTransformBatchConfig &config,
                             uint32_t capacity,
                             const char *debug_name,
                             bool enabled,
                             InstancePrimitiveType primitive);

        const scene::InstanceBatch *GetBatch(uint32_t index) const;
        InstancePrimitiveType GetBatchPrimitive(uint32_t index) const;
        BatchHandle GetBatchHandle(uint32_t index) const;
        bool IsBatchHandleValid(const BatchHandle &handle) const;
        /// Destroy a public batch, release its owned GPU buffers and return the
        /// slot for reuse with a new generation. Internal shadow_only entity card
        /// proxy batches cannot be destroyed through this API.
        bool DestroyBatch(uint32_t index);

        /// Controlled batch mutation API. Successful mutations invalidate derived
        /// HISM/shadow snapshots and bump the shadow caster revision. Reconfiguring
        /// preserves the batch texture/coverage/proxy but clears instance rows, and
        /// rejects FixedPixelSize when a SunFacingCard proxy is configured.
        bool ConfigureBatch(uint32_t index,
                            const scene::ssbo::InstanceTransformBatchConfig &config,
                            uint32_t capacity);
        uint32_t AddBatchInstance(uint32_t index, const scene::ssbo::InstanceTransformRow &row);
        bool SetBatchInstance(uint32_t index, uint32_t instance_index,
                              const scene::ssbo::InstanceTransformRow &row);
        void ClearBatch(uint32_t index);
        bool ReleaseBatchGPU(uint32_t index, const char *reason);

        /// Bind one shared Texture2DArray to the batch. Per-instance rows carry
        /// only the layer index (`texture_layer`); layer/pipeline is not split.
        /// Replacing with a valid texture preserves coverage and shadow receive.
        /// Clearing (invalid handle) is rejected, leaving state unchanged, until
        /// coverage is Opaque and shadow receive is off. ClearBatchTextureArray
        /// uses the same rule and logs rejection; call this bool API to observe it.
        bool SetBatchTextureArray(uint32_t index, hgl::TextureHandle texture);
        void ClearBatchTextureArray(uint32_t index);

        /// Masked coverage is only valid for a bound Texture2DArray; AlphaTest uses
        /// the engine default cutoff 0.5. Returns false and leaves mode unchanged.
        bool SetBatchCoverage(uint32_t index, InstanceCoverageMode mode);
        InstanceCoverageMode GetBatchCoverage(uint32_t index) const;

        /// Impostor PBR multi-channel batch binding. `texture_array` remains the
        /// legacy ShadedColor array used for readiness/layer validation; the four
        /// required PBR arrays plus optional Depth array and per-view metadata
        /// buffer address feed the ImpostorPBR forward program.
        bool SetBatchImpostorPBR(uint32_t index,
                                 hgl::TextureHandle base_color,
                                 hgl::TextureHandle normal,
                                 hgl::TextureHandle material,
                                 hgl::TextureHandle emissive,
                                 hgl::TextureHandle depth,
                                 uint64_t view_meta_addr);
        void ClearBatchImpostorPBR(uint32_t index);
        /// Per-view capture metadata for unlit Impostor batches (multi-view UV
        /// reprojection). PBR binding sets the same address itself.
        bool SetBatchImpostorViewMeta(uint32_t index, uint64_t view_meta_addr);

        /// Explicit optional shadow-receiving variant for textured world-space
        /// billboards. Keeps unlit color/alpha semantics and multiplies only RGB
        /// by the production shadow factor. Requires a bound Texture2DArray.
        /// Receiving is independent from casting; exclude_self becomes active
        /// when the batch has a valid SunFacingCard proxy, receiving is on, and
        /// the card caster shares the instance's stable owner identity.
        bool SetBatchShadowReceive(uint32_t index, bool enabled);
        bool GetBatchShadowReceive(uint32_t index) const;

        /// Explicit opt-in for the body shadow of a World-size, view-dependent
        /// Billboard batch. FixedPixelSize, World+World, AlphaBlend, shadow-only
        /// and Disabled/SunFacingCard proxy batches reject enabling. Disabling is
        /// always accepted for a valid batch.
        bool SetBatchCastShadow(uint32_t index, bool enabled);
        bool GetBatchCastShadow(uint32_t index) const;

        /// Explicit opt-in for World-size textured Impostor batches to project
        /// their bound ShadedColor array through the ordinary shadow program.
        /// FixedPixelSize, untextured, AlphaBlend and Dither batches reject it;
        /// PBR Impostor batches cast from their ShadedColor coverage.
        bool SetBatchImpostorShadow(uint32_t index, bool enabled);
        bool GetBatchImpostorShadow(uint32_t index) const;
        /// 标记批次仅在普通阴影 pass 绘制（颜色 pass 与卡片层 pass 跳过）。
        bool SetBatchShadowProjectionOnly(uint32_t index, bool enabled);
        bool GetBatchShadowProjectionOnly(uint32_t index) const;

        /// Bind a frame/pass-scoped managed GPU indirect draw source. The source
        /// is resolved live during build/render; invalidation, frame mismatch,
        /// pass mismatch or a generation change makes the batch fail closed.
        bool BindBatchGpuIndirectSource(uint32_t index, GPUCullSystem *cull,
                                        uint32_t cull_pass, uint32_t entity_index);
        void ClearBatchGpuIndirectSource(uint32_t index);
        bool HasBatchGpuIndirectSource(uint32_t index) const;
        /// Records compute→indirect/shader-read barriers outside the dynamic
        /// rendering scope for live managed GPU indirect batches of the current pass.

        /// Diagnostic-only one-shot injection for late proxy record failures.
        /// Tests use it after qualification to verify the frame is not submitted.
        void InjectNextGpuIndirectRecordFault(GpuIndirectRecordFault fault)
        {
            diagnostic_gpu_record_fault_ = fault;
        }
        bool GetPreparedProxyDraw(uint32_t batch_index, PreparedProxyDraw &out) const;

        void SetBatchEnabled(uint32_t index, bool enabled);
        /// Configure the scene element's shadow representation. Invalid configs
        /// leave the previous state unchanged. World-size batches accept valid
        /// card configs; SunFacingCard is rejected for FixedPixelSize batches.
        /// Rendering support is tracked by the individual shadow implementation,
        /// not implied by accepting config.
        bool SetBatchCardShadowProxy(uint32_t index, const scene::render::CardShadowProxyConfig &config);
        bool GetBatchCardShadowProxy(uint32_t index, scene::render::CardShadowProxyConfig &out) const;


        bool RecordGpuIndirectBeforeRendering(::hgl::render::vulkan::RenderCmdBuffer *cmd);
        bool RenderChecked(::hgl::render::vulkan::RenderCmdBuffer *cmd) override;
        bool RenderManaged(::hgl::render::vulkan::RenderCmdBuffer *cmd);
        /// Dedicated card-layer pass input: bindless handle and texture of Layer1's
        /// rgba32f owner attachment, consumed by the Layer2 fragment shader.
        /// handle 0 / null texture disables Layer2 output.
        void SetCardShadowLayerInputOwner(uint32_t handle, ::hgl::render::vulkan::Texture2D *texture)
        {
            card_layer_input_owner_handle_ = handle;
            card_layer_input_owner_texture_ = (handle != 0u) ? texture : nullptr;
        }
        uint32_t GetCardShadowLayerInputOwnerHandle() const { return card_layer_input_owner_handle_; }

        /// Internal CSM partition switch: when enabled, ordinary ShadowMap
        /// passes skip SunFacingCard proxies (they render only to the dedicated
        /// card owner layers). Default false preserves legacy ordinary-depth
        /// card projection. External receiver policy is unchanged.
        void SetCardShadowPartitionEnabled(bool enabled) { card_shadow_partition_enabled_ = enabled; }
        bool IsCardShadowPartitionEnabled() const { return card_shadow_partition_enabled_; }

        /// True when any enabled public SunFacingCard caster requests
        /// exclude_self. CSM uses this to activate the production card-layer
        /// partition without an internal test switch while keeping legacy
        /// behavior for exclude_self=false and Inherit/Body/Disabled.
        bool HasPublicCardSelfExclusion() const;

        /// Inspect enabled SunFacingCard batches for a pass mobility filter.
        /// has_casters is true when any such batch has instances. resources_ready
        /// reports whether every card caster can be drawn (valid config, ready
        /// Texture2DArray, layer in range, bindless manager available).
        /// identities_valid reports whether every instance resolves to a non-zero
        /// ShadowOwnerId (entity owner for entity-owned shadow_only proxies,
        /// per-instance owner otherwise).
        void QueryCardShadowCasters(int mobility_filter,
                                    bool &has_casters,
                                    bool &resources_ready,
                                    bool &identities_valid) const;

        uint32_t GetBatchCount() const { return static_cast<uint32_t>(batches_.GetCount()); }

        /// Read-only diagnostic observation by entity: no batch index or write access.
        bool QueryPublishedInstanceShadowOwner(EntityID entity,
                                               uint32_t instance_index,
                                               scene::render::ShadowOwnerId &out_owner) const;

        /// Supported shadow-caster subset for the current opaque World baseline.
        static bool SupportsShadowCasting(const scene::ssbo::InstanceTransformBatchConfig &config) noexcept
        {
            return config.orientation == scene::ssbo::InstanceOrientationMode::World
                && config.size == scene::ssbo::InstanceSizeMode::World;
        }

        /// View-dependent, World-size body casters need explicit opt-in and a
        /// valid reference observation camera. FixedPixelSize never qualifies.
        static bool SupportsReferenceViewShadowCasting(const scene::ssbo::InstanceTransformBatchConfig &config) noexcept
        {
            return config.orientation != scene::ssbo::InstanceOrientationMode::World
                && config.size == scene::ssbo::InstanceSizeMode::World;
        }

        /// Publishes a revision when a Static shadow-capable batch's drawable state,
        /// effective shadow culling or resource content changes. Dynamic batch edits
        /// and color-only culling are intentionally excluded from CSM static reuse.
        /// Must be queried before CSM decides static cache reuse for the frame.
        uint64_t GetShadowCasterRevision();

        /// Color and shadow small-object thresholds are independent and disabled
        /// by default. Enabled thresholds must be finite and strictly positive.
        bool SetSmallObjectCulling(const SmallObjectCullingConfig &config);
        const SmallObjectCullingConfig &GetSmallObjectCulling() const { return small_object_culling_; }

        /// Static-batch acceleration toggle. Dynamic/stale/failed hierarchies
        /// always fall back to the linear reference path.
        void SetHISMEnabled(bool enabled) { hism_enabled_ = enabled; }
        bool IsHISMEnabled() const { return hism_enabled_; }
        const CullingStats &GetCullingStats() const { return culling_stats_; }
        void ResetCullingStats() { culling_stats_ = CullingStats{}; }
    };
}//namespace hgl::ecs


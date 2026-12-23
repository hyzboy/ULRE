// ImpostorShowcase —— FlightHelmet 实时 Impostor 生成、PBR/RGBA 对照、导出与预烘焙加载示例。
//
// 默认并排展示：左侧为真正的原始 FlightHelmet 模型（GPU 模型模板展开），右侧为 Impostor Billboard；
// 按住鼠标左键拖动可环绕旋转相机，滚轮缩放。
//
// 环境变量（均有界，非法值回落到默认值）：
//   IMP_MODE=compare|live|baked|forest
//                                compare=原模型+Impostor 并排（默认）；live=原模型/Impostor LOD 切换；
//                                baked=从受管发布资产加载预烘焙 Impostor（并排对照）；
//                                forest=同一 FlightHelmet 多实例的 GPU 批次森林（配合 IMP_FOREST）
//   IMP_FOREST=N                森林实例数量（1..64；>0 或 IMP_MODE=forest 启用共享源 GPU 批次）
//   IMP_FOREST_SOURCE=baked|ondemand
//                                森林表示来源：baked=批次级发布资产只读加载（CPU 矩阵）；ondemand（默认）=按需实时生成（受管 device_source + AutoGenerate）
//   IMP_CROSSFADE=1              森林批次启用 enter/exit 过渡带 dither crossfade（CPU 量化权重）
//   IMP_MAT=0|1                  0=FixedColor RGBA，1=PBRSurface 多通道（默认 1，与左侧原模型光照一致）
//   IMP_DEPTH=0|1                禁用/启用 8-bit Depth 通道（默认启用，PBR 混合视角重建需要深度）
//   IMP_FMT=rgba8|rgb5a1|mixed   实时 Impostor 在 GPU/VRAM 内转换的目标格式（默认 rgba8；RGB5A1 要求偶宽）
//   IMP_DIST=0..4                0=HorizontalRing，1=LimitedPitchBand，2=UpperHemisphere，3=FullSphere（默认），4=Octahedral
//   IMP_SIZE=16..256             捕获分辨率（默认 128）
//   IMP_AZ / IMP_EL              方位/俯仰采样数（默认 16 / 5，范围 1..16 / 1..8，总层数 <= 64）
//   IMP_VPS=1..8                 每帧生成的视角数（默认 4）
//   IMP_OUTSIDE=fallback|nearest 并排模式超出视角范围时的策略（默认 nearest 近似；fallback 回退隐藏）
//   IMP_CAM_DIST / IMP_CAM_YAW / IMP_CAM_PITCH  相机参数（并排默认 3.0 / -90 / 0，正对并排水平居中）
//   IMP_ANIM=1                   自动推拉相机展示 LOD 阈值迟滞（森林模式同时小幅环绕旋转）
//   IMP_ENTER / IMP_EXIT         LOD 进入/退出屏幕占比阈值（默认 0.18 / 0.24）
//   IMP_MODEL=<URI>              源模型，默认 FlightHelmet
//   IMP_BAKED_URI=<URI>          baked 模式的发布资产 URI（默认 imp:pack(res):impostor/FlightHelmet）
//   IMP_EXPORT=1 / IMP_EXPORT_DIR=dir  生成快照后显式导出 PNG/TGA 与元数据
//   IMP_FRAMES=N / IMP_SELFCHECK=1 / IMP_DUMP=tag / IMP_DUMP_FRAME=N  公共有界运行、自检与真实帧回读落盘钩子
//   IMP_READY_FRAMES=N          自检等待目标就绪的帧期限（默认 240；超时或部分完成失败）
//   IMP_SETTLE_FRAMES=N         目标就绪后继续稳定 N 帧再采样摘要（默认 2）
//   自检目标条件：原模型流送就绪；实时生成 Ready 且快照视图 50/50 就绪（或预烘焙加载 Ready）；
//   Billboard 批次/实例行已建立、当前方向实际绘制且选中/混合视图已就绪（Live 还要求 LOD 选中 Impostor）。

#include<hgl/app/WorkManager.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/GPUInstancedModelBatchComponent.h>
#include<hgl/ecs/components/GPUModelRefComponent.h>
#include<hgl/ecs/components/ModelRefComponent.h>
#include<hgl/ecs/components/ShadowProxy.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/instance/ModelBatchSystem.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/ecs/support/impostor/ImpostorLod.h>
#include<hgl/ecs/systems/render/streaming/ModelStreamingSystem.h>
#include<hgl/ecs/systems/render/streaming/TextureStreamingSystem.h>
#include<hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/vulkan/assets/ModelAsset.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/ssbo/ModelTemplateRows.h>
#include<hgl/scene/impostor/ImpostorAssetLoader.h>
#include<hgl/scene/impostor/ImpostorCapture.h>
#include<hgl/scene/impostor/ImpostorExport.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/scene/impostor/ImpostorDemandCoordinator.h>
#include<hgl/math/Projection.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/color/Color.h>
#include<hgl/log/Log.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>
#include "../Shared/ExampleAppBase.h"

#include<glm/glm.hpp>
#include<glm/gtc/matrix_transform.hpp>

#include<cmath>
#include<cstdlib>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;
using namespace hgl::scene;
using namespace hgl::scene::impostor;
using namespace hgl::ecs;

namespace
{
    constexpr float kViewportWidth = 1280.0f;
    constexpr float kViewportHeight = 720.0f;
    constexpr float kAspect = kViewportWidth / kViewportHeight;
    constexpr float kForestSpacingX = 1.35f;
    constexpr float kForestSpacingY = 1.8f;

    uint32_t ForestColumnCount(const uint32_t count)
    {
        if (count <= 2u) return count;
        if (count <= 4u) return 2u;
        if (count <= 16u) return 4u;
        return 8u;
    }

    uint32_t ForestRowCount(const uint32_t count)
    {
        const uint32_t cols = ForestColumnCount(count);
        return cols > 0u ? (count + cols - 1u) / cols : 1u;
    }
    constexpr const char *kDefaultModelURI = "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model";
    constexpr const char *kDefaultBakedURI = "imp:pack(res):impostor/FlightHelmet";
    constexpr const os_char *kEnvAssetDirectory = OS_TEXT("ShaderLibrary/asset/environment");
    constexpr const os_char *kSky34URI = OS_TEXT("env:@Sky34");

    int EnvInt(const char *name, const int fallback, const int min_value, const int max_value)
    {
        const char *v = getenv(name);
        if (!v || v[0] == '\0')
            return fallback;
        int value = atoi(v);
        if (value < min_value) value = min_value;
        if (value > max_value) value = max_value;
        return value;
    }

    float EnvFloat(const char *name, const float fallback, const float min_value, const float max_value)
    {
        const char *v = getenv(name);
        if (!v || v[0] == '\0')
            return fallback;
        float value = static_cast<float>(atof(v));
        if (!std::isfinite(value))
            return fallback;
        if (value < min_value) value = min_value;
        if (value > max_value) value = max_value;
        return value;
    }

    bool EnvFlag(const char *name)
    {
        const char *v = getenv(name);
        return v && v[0] != '\0' && strcmp(v, "0") != 0;
    }

    const char *ReasonName(const ImpostorStatusReason reason)
    {
        switch (reason)
        {
        case ImpostorStatusReason::None: return "None";
        case ImpostorStatusReason::InvalidSpec: return "InvalidSpec";
        case ImpostorStatusReason::UnsupportedMaterial: return "UnsupportedMaterial";
        case ImpostorStatusReason::ResourceNotReady: return "ResourceNotReady";
        case ImpostorStatusReason::GpuFailed: return "GpuFailed";
        case ImpostorStatusReason::Cancelled: return "Cancelled";
        case ImpostorStatusReason::DeviceLost: return "DeviceLost";
        case ImpostorStatusReason::IoFailed: return "IoFailed";
        case ImpostorStatusReason::OutOfMemory: return "OutOfMemory";
        default: return "Unknown";
        }
    }

    const char *DecisionStateName(const uint32_t state)
    {
        switch (static_cast<scene::ModelBatchDecisionState>(state))
        {
        case scene::ModelBatchDecisionState::Model: return "Model";
        case scene::ModelBatchDecisionState::Crossfade: return "Crossfade";
        case scene::ModelBatchDecisionState::Impostor: return "Impostor";
        case scene::ModelBatchDecisionState::Hidden: return "Hidden";
        case scene::ModelBatchDecisionState::Rejected: return "Rejected";
        default: return "Unknown";
        }
    }

    const char *DecisionReasonName(const uint32_t reason)
    {
        switch (reason)
        {
        case 0u: return "None";
        case 1u: return "Offscreen";
        case 2u: return "BoundsMissing";
        case 3u: return "NonFiniteTransform";
        case 4u: return "RatioInvalid";
        case 5u: return "LayerNotReady";
        case 6u: return "UnsupportedTransform";
        case 7u: return "OutsideDomain";
        case 8u: return "ProxyRowFailed";
        default: return "Other";
        }
    }

    const char *UploadStateName(const ModelBatchUploadState state)
    {
        switch (state)
        {
        case ModelBatchUploadState::NotBatch: return "NotBatch";
        case ModelBatchUploadState::Empty: return "Empty";
        case ModelBatchUploadState::StagedCpu: return "StagedCpu";
        case ModelBatchUploadState::BorrowedExternal: return "BorrowedExternal";
        case ModelBatchUploadState::AllImpostor: return "AllImpostor";
        case ModelBatchUploadState::InvalidTemplate: return "InvalidTemplate";
        case ModelBatchUploadState::InvalidDeviceBuffer: return "InvalidDeviceBuffer";
        case ModelBatchUploadState::CapacityExceeded: return "CapacityExceeded";
        case ModelBatchUploadState::ShadowUnsupported: return "ShadowUnsupported";
        case ModelBatchUploadState::ImpostorSourceConflict: return "ImpostorSourceConflict";
        case ModelBatchUploadState::ImpostorSourceUnavailable: return "ImpostorSourceUnavailable";
        case ModelBatchUploadState::ImpostorAutoGenerationPending: return "ImpostorAutoGenerationPending";
        case ModelBatchUploadState::ImpostorGenerateSourceMissing: return "ImpostorGenerateSourceMissing";
        case ModelBatchUploadState::ImpostorGenerateSpecInvalid: return "ImpostorGenerateSpecInvalid";
        case ModelBatchUploadState::ImpostorGenerateBoundsUnavailable: return "ImpostorGenerateBoundsUnavailable";
        default: return "Unknown";
        }
    }
}

class ImpostorShowcaseApp final : public ulre_example::ExampleAppBase
{
public:
    ImpostorShowcaseApp()
    {
        // 自检不使用固定第 8 帧：由 OnTick 等待生成/加载、视图与显示批次就绪，
        // 稳定后再安装帧摘要钩子（见 CheckSelfCheckReadiness / UpdateSelfCheck）。
        SetupExampleConfig({
            "IMP",
            "impdump",
            "IMPSELF",
            0xFFFFFFFFu,
            8,
            // Debug 像素锚：就绪(frame 13)后稳定 2 帧的 frame 15 实测，#1/#2 均为
            // 0x6434A2C2873366A6；Release 按统一配置口径只钉尺寸/distinct 下限。
            { 1280, 720, 0, 200, 0x6434A2C2873366A6ull }
        });
    }

    ~ImpostorShowcaseApp() override
    {
        ShutdownResources();
    }

private:
    enum class ShowMode : uint8_t
    {
        Live = 0,
        Compare = 1,
        Baked = 2,
        Forest = 3,
    };

    ECSContext *ecs_context_ = nullptr;
    GraphicsContext *graphics_ = nullptr;
    InstanceRenderPipeline *pipeline_ = nullptr;
    CameraComponent *camera_ = nullptr;
    EntityID model_entity_id_{};
    ModelRefComponent *model_ref_ = nullptr;
    bool model_offset_applied_ = false;
    bool model_ready_logged_ = false;
    bool model_failed_logged_ = false;

    ShowMode mode_ = ShowMode::Compare;
    ImpostorOutsidePolicy outside_policy_ = ImpostorOutsidePolicy::NearestEdge;
    AnsiString model_uri_;
    AnsiString baked_uri_;
    ImpostorGenerateSpec spec_;
    ImpostorLodConfig lod_config_;
    uint32_t views_per_step_ = 4u;
    uint32_t layer_count_ = 0u;

    AutoDelete<ImpostorJobManager> job_manager_;
    uint64_t live_job_id_ = 0u;
    ImpostorStatus last_job_status_ = ImpostorStatus::Idle;

    AutoDelete<ImpostorBillboardBatch> batch_;
    AutoDelete<ImpostorLodController> lod_;
    SharedPtr<ImpostorSnapshot> snapshot_;
    uint32_t batch_instance_ = UINT32_MAX;

    bool forest_mode_ = false;
    bool forest_baked_ = false;
    bool forest_batch_created_ = false;
    bool forest_batch_failed_ = false;
    uint32_t forest_count_ = 0u;
    uint32_t forest_ready_frame_ = 0u;
    EntityID forest_batch_entity_id_{};
    GPUInstancedModelBatchComponent *forest_batch_ = nullptr;
    BufferHandle forest_matrix_buffer_{};
    uint32_t forest_template_id_ = 0u;
    ModelBatchUploadState last_forest_upload_state_ = ModelBatchUploadState::NotBatch;
    uint32_t last_forest_model_count_ = 0u;
    uint32_t last_forest_impostor_count_ = 0u;
    uint32_t last_forest_fallback_count_ = 0u;
    uint32_t last_forest_hidden_count_ = 0u;
    uint32_t last_forest_demand_ = 0u;
    uint32_t last_forest_ready_ = 0u;
    uint32_t last_forest_inflight_ = 0u;
    uint32_t last_forest_missing_ = 0u;
    uint64_t last_forest_capture_ = 0u;
    uint64_t last_forest_attempts_ = 0u;
    bool forest_stats_seen_ = false;
    scene::ModelBatchDecision forest_decisions_[64]{};
    uint32_t forest_decision_count_ = 0u;

    AutoDelete<ECSContext> stream_context_;
    TextureStreamingSystem *texture_stream_ = nullptr;
    AutoDelete<ImpostorAssetLoader> loader_;
    ImpostorAssetLoadState last_load_state_ = ImpostorAssetLoadState::Idle;
    bool load_failed_logged_ = false;

    enum class SelfCheckReadiness : uint8_t
    {
        Waiting,
        Ready,
        Failed,
    };

    bool selfcheck_waiting_ = false;
    bool selfcheck_hook_installed_ = false;
    bool selfcheck_failed_ = false;
    uint32_t selfcheck_ready_frame_ = 0u;
    uint32_t selfcheck_ready_deadline_ = 240u;
    uint32_t selfcheck_settle_frames_ = 2u;
    uint32_t selfcheck_ready_views_ = 0u;
    uint32_t selfcheck_selected_layer_ = 0u;

    float cam_dist_ = 3.0f;
    float cam_yaw_ = -90.0f;
    float cam_pitch_ = 0.0f;
    bool animate_ = false;
    bool dragging_ = false;
    int last_mouse_x_ = 0;
    int last_mouse_y_ = 0;
    glm::vec3 target_{ 0.0f, 0.0f, 0.36f };
    glm::mat4 camera_view_{ 1.0f };
    glm::mat4 camera_projection_{ 1.0f };
    ImpostorBillboardCamera billboard_camera_;
    glm::mat4 billboard_model_{ 1.0f };

    ImpostorLodState last_lod_state_ = ImpostorLodState::Model;
    bool outside_logged_ = false;
    bool export_requested_ = false;
    bool export_done_ = false;

    void ReleaseDisplayObjects()
    {
        if (lod_)
            lod_ = nullptr;
        if (batch_)
            batch_ = nullptr;
        batch_instance_ = UINT32_MAX;
    }

    void ShutdownResources()
    {
        if (forest_mode_ && ecs_context_)
            ecs_context_->Runner().SetImpostorDemandLiveEnabled(false);
        if (forest_matrix_buffer_.IsValid())
        {
            if (graphics_)
                if (scene::BufferManager *buffer_manager = graphics_->GetBufferManager())
                    buffer_manager->ReleaseDeviceBuffer(forest_matrix_buffer_);
            forest_matrix_buffer_ = BufferHandle{};
        }
        ReleaseDisplayObjects();
        forest_batch_ = nullptr;
        forest_batch_entity_id_ = EntityID{};
        if (loader_)
        {
            loader_->Shutdown();
            loader_ = nullptr;
        }
        if (texture_stream_)
        {
            texture_stream_->Shutdown();
            texture_stream_ = nullptr;
        }
        if (stream_context_)
            stream_context_ = nullptr;
        if (job_manager_)
        {
            job_manager_->Shutdown();
            job_manager_ = nullptr;
        }
        snapshot_ = SharedPtr<ImpostorSnapshot>();
    }

    void EnsureEnvironment()
    {
        auto env_system = ecs_context_->GetSystem<EnvironmentSystem>();
        if (!env_system)
            env_system = ecs_context_->RegisterSystem<EnvironmentSystem>();
        auto light_system = ecs_context_->GetSystem<LightSystem>();
        if (!light_system)
            light_system = ecs_context_->RegisterSystem<LightSystem>();

        if (light_system)
            light_system->SetMainLightDirection(math::Vector3f(0.2f, 0.7f, 0.68f));

        if (env_system)
        {
            int files = 0, errors = 0;
            const bool env_ok = env_system->LoadEnvironmentDirectory(kEnvAssetDirectory, &files, &errors)
                && files > 0 && errors == 0
                && env_system->SetupSkyEnvironment(kSky34URI, SkyTechnique::CubeMap);
            if (env_ok)
            {
                GLogInfo(u8"[ImpostorShowcase] 环境 IBL 就绪 (%d files)", files);
            }
            else
            {
                GLogWarning(u8"[ImpostorShowcase] 环境 IBL 未加载，继续使用主光/默认环境");
            }
        }
    }

    bool InitModelStreaming()
    {
        auto model_system = ecs_context_->GetSystem<ModelStreamingSystem>();
        if (!model_system)
            model_system = ecs_context_->RegisterSystem<ModelStreamingSystem>();
        if (!model_system)
        {
            GLogError(u8"[ImpostorShowcase] ModelStreamingSystem 不可用");
            return false;
        }

        GeometryVertexFormat gvf{
            { VertexSemantic::Position, VF_V3F },
            { VertexSemantic::TexCoord, VF_V2HF },
            { VertexSemantic::Normal, VF_V2UN8 },
        };
        model_system->SetBuildSettings(gvf, nullptr, nullptr, 0u, OSString(), true);

        Entity *entity = ecs_context_->CreateEntity<Entity>("FlightHelmetOriginal");
        if (!entity)
            return false;
        model_entity_id_ = entity->GetEntityID();
        entity->AddComponent<ShadowProxy>();
        model_ref_ = entity->AddComponent<ModelRefComponent>();
        if (!model_ref_)
            return false;
        model_ref_->uri = model_uri_;
        model_ref_->skeleton_options.mobility = Mobility::Static;
        model_ref_->options.mobility = Mobility::Static;
        return true;
    }

    void InitCamera()
    {
        ecs_context_->EnsureCameraSystem();
        Entity *camera_entity = ecs_context_->CreateEntity<Entity>("ImpostorCamera");
        camera_ = camera_entity ? ecs_context_->GetOrCreateCamera(camera_entity) : nullptr;
        if (!camera_)
            return;
        camera_->control_mode = CameraControlMode::Free;
        camera_->is_main_camera = true;
        camera_->matrix_dirty = true;
        camera_->viewport_info = GetViewportInfo();
    }

    bool CreateForestBatch()
    {
        if (forest_batch_created_)
            return true;
        if (forest_batch_failed_ || !forest_mode_ || !ecs_context_ || !model_ref_)
            return false;

        Entity *carrier = ecs_context_->GetEntity(model_entity_id_);
        GPUModelRefComponent *gpu_ref = carrier ? carrier->GetComponent<GPUModelRefComponent>() : nullptr;
        const uint32_t template_id = gpu_ref ? gpu_ref->GetTemplateID() : 0u;
        if (template_id == 0u || template_id == scene::ssbo::kInvalidModelTemplateID)
            return false;

        if (!graphics_)
            return false;
        IRenderTarget *target = GetActiveRenderTarget();
        scene::BufferManager *buffer_manager = graphics_->GetBufferManager();
        if (!forest_baked_ && (!target || !target->HasValidQueueSubmission() || !buffer_manager))
            return false;

        hgl::ValueArray<math::Matrix4f> matrices;
        const uint32_t forest_cols = ForestColumnCount(forest_count_);
        const uint32_t forest_rows = ForestRowCount(forest_count_);
        for (uint32_t i = 0u; i < forest_count_; ++i)
        {
            const uint32_t row = i / forest_cols;
            const uint32_t col = i % forest_cols;
            const float x = (static_cast<float>(col)
                - static_cast<float>(forest_cols - 1u) * 0.5f) * kForestSpacingX;
            const float y = (static_cast<float>(row)
                - static_cast<float>(forest_rows - 1u) * 0.5f) * kForestSpacingY;
            const uint32_t phase = i % 3u;
            const float yaw = phase == 0u ? 0.0f : (phase == 1u ? 18.0f : -18.0f);
            math::Matrix4f matrix = glm::translate(math::Matrix4f(1.0f), glm::vec3(x, y, 0.0f));
            if (yaw != 0.0f)
                matrix = glm::rotate(matrix, glm::radians(yaw), glm::vec3(0.0f, 0.0f, 1.0f));
            matrices.Add(matrix);
        }

        BufferHandle matrix_buffer{};
        if (!forest_baked_ && buffer_manager)
        {
            matrix_buffer = buffer_manager->CreateDeviceBuffer(
                ::hgl::render::vulkan::ObjectNameBuilder("ImpostorShowcase.ForestMatrices"),
                ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress,
                VkDeviceSize(matrices.GetCount()) * sizeof(math::Matrix4f),
                matrices.GetData(), ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!matrix_buffer.IsValid())
            {
                forest_batch_failed_ = true;
                GLogError(u8"[ImpostorShowcase] 森林 GPU 矩阵缓冲创建失败，保留源模型显示");
                return false;
            }
        }

        Entity *batch_entity = ecs_context_->CreateEntity<Entity>("FlightHelmetForestBatch");
        if (!batch_entity)
        {
            if (matrix_buffer.IsValid())
                buffer_manager->ReleaseDeviceBuffer(matrix_buffer);
            forest_batch_failed_ = true;
            GLogError(u8"[ImpostorShowcase] 森林 GPU 批次实体创建失败，保留源模型显示");
            return false;
        }
        const EntityID batch_eid = batch_entity->GetEntityID();
        GPUInstancedModelBatchComponent *batch =
            batch_entity->AddComponent<GPUInstancedModelBatchComponent>();
        if (!batch
         || !IsValidTransformID(ecs_context_->Spatial().CreateTransform(batch_eid, Mobility::Static)))
        {
            ecs_context_->DestroyEntity(batch_eid);
            if (matrix_buffer.IsValid())
                buffer_manager->ReleaseDeviceBuffer(matrix_buffer);
            forest_batch_failed_ = true;
            GLogError(u8"[ImpostorShowcase] 森林 GPU 批次组件/变换创建失败，保留源模型显示");
            return false;
        }

        batch->template_id = template_id;
        // Multi-material model templates keep their per-group runtime rows; a
        // shared material_runtime_row is only for uses_instance_material templates.
        batch->material_runtime_row = 0xFFFFFFFFu;
        if (forest_baked_)
        {
            // Baked asset loading is driven on the CPU-authoritative batch path,
            // which owns the batch-level URI loader and shared snapshot.
            for (uint32_t i = 0u; i < forest_count_; ++i)
                batch->AddMatrix(matrices[static_cast<int>(i)], static_cast<uint64_t>(i) + 1ull);
            batch->impostor_source_mode = ModelBatchImpostorSourceMode::BakedAssetUri;
            batch->impostor_asset_uri = baked_uri_;
        }
        else
        {
            GPUModelBatchMatrixSource &source = batch->device_source;
            source.buffer = matrix_buffer;
            source.byte_offset = 0u;
            source.instance_count = forest_count_;
            source.layout_version = kGPUModelBatchMatrixLayoutRowMajor4x4;
            source.topology_generation = 1u;
            source.lease_id = 1u;
            source.lease_generation = 1u;
            source.producer_completion = target->GetLastQueueSubmission();
            batch->impostor_source_mode = ModelBatchImpostorSourceMode::AutoGenerate;
            batch->impostor_generate_model_uri = model_uri_;
            batch->impostor_generate_spec = spec_;
            batch->impostor_generate_spec.strategy = ImpostorGenerationStrategy::OnDemand;
        }
        batch->lod_enter_screen_ratio = lod_config_.enter_screen_ratio;
        batch->lod_exit_screen_ratio = lod_config_.exit_screen_ratio;
        batch->enable_dither_crossfade = EnvFlag("IMP_CROSSFADE");
        batch->impostor_allow_approximate_views = false;
        batch->impostor_cast_shadow = true;

        forest_batch_entity_id_ = batch_eid;
        forest_batch_ = batch;
        forest_matrix_buffer_ = matrix_buffer;
        forest_template_id_ = template_id;
        forest_batch_created_ = true;
        last_forest_model_count_ = forest_baked_ ? 0u : forest_count_;
        last_forest_impostor_count_ = 0u;
        last_forest_fallback_count_ = 0u;
        last_forest_hidden_count_ = 0u;
        last_forest_demand_ = 0u;
        last_forest_ready_ = 0u;
        last_forest_inflight_ = 0u;
        last_forest_missing_ = 0u;
        last_forest_capture_ = 0u;
        last_forest_attempts_ = 0u;
        forest_stats_seen_ = false;
        forest_decision_count_ = 0u;
        if (!forest_baked_)
            ecs_context_->Runner().SetImpostorDemandLiveEnabled(true);
        ecs_context_->Spatial().SetEntityVisible(model_entity_id_, false);
        GLogInfo(u8"[ImpostorShowcase] 森林 GPU 批次就绪 instances=%u template=%u source=%s enter=%.3f exit=%.4f crossfade=%d",
                 forest_count_, template_id,
                 forest_baked_ ? "baked" : "ondemand",
                 batch->lod_enter_screen_ratio, batch->lod_exit_screen_ratio,
                 batch->enable_dither_crossfade ? 1 : 0);
        return true;
    }

    void UpdateForestBatch()
    {
        if (!forest_mode_ || !forest_batch_created_ || !ecs_context_)
            return;
        const uint32_t forest_frame = example_frame_seen + 1u;
        ModelBatchBuildSystem *batch_system =
            ecs_context_->GetSystem<ModelBatchBuildSystem>().get();
        if (!batch_system)
            return;

        const ModelBatchUploadState upload_state =
            batch_system->GetUploadState(forest_batch_entity_id_);
        uint32_t model_count = last_forest_model_count_;
        uint32_t impostor_count = last_forest_impostor_count_;
        uint32_t fallback_count = last_forest_fallback_count_;
        uint32_t hidden_count = last_forest_hidden_count_;
        if (forest_baked_)
        {
            model_count = batch_system->GetModelInstanceCount(forest_batch_entity_id_);
            impostor_count = batch_system->GetImpostorInstanceCount(forest_batch_entity_id_);
            fallback_count = batch_system->GetFallbackInstanceCount(forest_batch_entity_id_);
            hidden_count = 0u;
        }
        uint32_t demand_views = 0u;
        uint32_t ready_views = 0u;
        uint32_t missing_views = 0u;
        uint32_t inflight_captures = 0u;
        uint64_t capture_invocations = 0u;
        uint64_t capture_attempts = 0u;

        if (!forest_baked_ && graphics_)
        {
            uint64_t domain = 0u, ticket = 0u, shared_id = 0u;
            if (batch_system->GetDemandSubscription(forest_batch_entity_id_,
                                                     domain, ticket, shared_id))
            {
                if (ImpostorDemandCoordinator *coord = graphics_->PeekImpostorDemandCoordinator())
                {
                    const uint64_t job_id = coord->FindSubscriptionJob(domain, ticket);
                    if (job_id != 0u)
                    {
                        ImpostorJobInfo job{};
                        if (coord->GetJobManager().GetJob(job_id, job))
                        {
                            demand_views = job.requested_views;
                            ready_views = job.ready_views;
                            capture_invocations = job.capture_invocations;
                            capture_attempts = job.capture_attempts;
                        }
                    }
                    missing_views = coord->GetLastUnionMissingCount();
                    inflight_captures = coord->GetJobManager().GetInFlightCaptureCount();
                }
            }

            if ((forest_frame % 10u) == 0u)
            {
                GPUCullSystem *cull = ecs_context_->GetSystem<GPUCullSystem>().get();
                ModelBatchOutputReservation reservation{};
                GPUCullSystem::ModelBatchResultInfo result_info{};
                const uint32_t entity_index = static_cast<uint32_t>(forest_batch_entity_id_.index);
                if (cull
                 && cull->GetModelBatchGpuReservation(0u, entity_index, reservation)
                 && reservation.result == ModelBatchReserveResult::Ok
                 && cull->GetModelBatchResultInfo(0u, 0u, result_info)
                 && result_info.Consumable()
                 && reservation.decision_offset < scene::kModelBatchGpuDecisionCapacity
                 && forest_count_ <= scene::kModelBatchGpuDecisionCapacity - reservation.decision_offset)
                {
                    scene::ModelBatchDecision decisions[64];
                    if (cull->ReadbackModelBatchDecisionRange(
                            0u, 0u, reservation.decision_offset, forest_count_, decisions))
                    {
                        std::memcpy(forest_decisions_, decisions,
                                    size_t(forest_count_) * sizeof(forest_decisions_[0]));
                        forest_decision_count_ = forest_count_;
                        model_count = 0u;
                        impostor_count = 0u;
                        fallback_count = 0u;
                        hidden_count = 0u;
                        for (uint32_t i = 0u; i < forest_count_; ++i)
                        {
                            const scene::ModelBatchDecision &d = decisions[i];
                            switch (d.state)
                            {
                            case static_cast<uint32_t>(scene::ModelBatchDecisionState::Model):
                                ++model_count;
                                if (d.reason != 0u)
                                    ++fallback_count;
                                break;
                            case static_cast<uint32_t>(scene::ModelBatchDecisionState::Crossfade):
                                ++model_count;
                                ++impostor_count;
                                break;
                            case static_cast<uint32_t>(scene::ModelBatchDecisionState::Impostor):
                                ++impostor_count;
                                break;
                            case static_cast<uint32_t>(scene::ModelBatchDecisionState::Hidden):
                            default:
                                ++hidden_count;
                                break;
                            }
                        }
                    }
                }
            }
        }

        const bool changed =
            !forest_stats_seen_
         || upload_state != last_forest_upload_state_
         || model_count != last_forest_model_count_
         || impostor_count != last_forest_impostor_count_
         || fallback_count != last_forest_fallback_count_
         || hidden_count != last_forest_hidden_count_
         || demand_views != last_forest_demand_
         || ready_views != last_forest_ready_
         || missing_views != last_forest_missing_
         || inflight_captures != last_forest_inflight_
         || capture_invocations != last_forest_capture_
         || capture_attempts != last_forest_attempts_;
        const bool periodic = (forest_frame % 30u) == 0u;
        if (!changed && !periodic)
            return;

        forest_stats_seen_ = true;
        last_forest_upload_state_ = upload_state;
        last_forest_model_count_ = model_count;
        last_forest_impostor_count_ = impostor_count;
        last_forest_fallback_count_ = fallback_count;
        last_forest_hidden_count_ = hidden_count;
        last_forest_demand_ = demand_views;
        last_forest_ready_ = ready_views;
        last_forest_missing_ = missing_views;
        last_forest_inflight_ = inflight_captures;
        last_forest_capture_ = capture_invocations;
        last_forest_attempts_ = capture_attempts;
        GLogInfo(u8"[ImpostorShowcase] 森林统计 frame=%u source=%s state=%s demand=%u ready=%u missing=%u capture=%llu attempts=%llu inflight=%u model=%u proxy=%u fallback=%u hidden=%u total=%u template=%u",
                 forest_frame, forest_baked_ ? "baked" : "ondemand",
                 UploadStateName(upload_state),
                 demand_views, ready_views, missing_views,
                 static_cast<unsigned long long>(capture_invocations),
                 static_cast<unsigned long long>(capture_attempts),
                 inflight_captures, model_count, impostor_count, fallback_count, hidden_count,
                 forest_count_, forest_template_id_);
        if (!forest_baked_ && forest_decision_count_ > 0u)
        {
            for (uint32_t i = 0u; i < forest_decision_count_; ++i)
            {
                const scene::ModelBatchDecision &d = forest_decisions_[i];
                GLogInfo(u8"[ImpostorShowcase] 森林可见列表 frame=%u index=%u state=%s reason=%s ratio=%.3f layer=%u ideal_layer=%u weight_q9=%u",
                         forest_frame, i,
                         DecisionStateName(d.state), DecisionReasonName(d.reason),
                         d.screen_ratio, d.primary_layer, d.reserved, d.weight_q9);
            }
        }
    }

    void BuildSpecFromEnv()
    {
        spec_ = ImpostorGenerateSpec();
        spec_.schema = kImpostorSpecSchema;
        spec_.name = forest_mode_ ? "ImpostorForest" : "ImpostorShowcase";
        spec_.model_uri = model_uri_;
        spec_.mode = EnvInt("IMP_MAT", 1, 0, 1) != 0
            ? ImpostorMaterialMode::PBRSurface : ImpostorMaterialMode::FixedColor;
        const char *depth_env = getenv("IMP_DEPTH");
        spec_.depth = (depth_env && strcmp(depth_env, "0") == 0)
            ? ImpostorDepthEncoding::None : ImpostorDepthEncoding::Unorm8;
        spec_.strategy = (forest_mode_ || EnvFlag("IMP_ONDEMAND"))
            ? ImpostorGenerationStrategy::OnDemand : ImpostorGenerationStrategy::Full;
        const char *fmt = getenv("IMP_FMT");
        uint32_t size = static_cast<uint32_t>(EnvInt("IMP_SIZE", 128, 16, 256));
        if (fmt && fmt[0] != '\0' && strcmp(fmt, "rgb5a1") == 0)
        {
            spec_.SetAllChannelFormats(ImpostorOutputFormat::RGB5A1);
            if ((size & 1u) != 0u)
                ++size;
        }
        else if (fmt && fmt[0] != '\0' && strcmp(fmt, "mixed") == 0)
        {
            spec_.SetAllChannelFormats(ImpostorOutputFormat::RGBA8UN);
            spec_.SetChannelFormat(ImpostorChannel::ShadedColor, ImpostorOutputFormat::RGB5A1);
            spec_.SetChannelFormat(ImpostorChannel::BaseColor, ImpostorOutputFormat::RGB5A1);
            if (spec_.depth == ImpostorDepthEncoding::Unorm8)
                spec_.SetChannelFormat(ImpostorChannel::Depth, ImpostorOutputFormat::R8UN);
            size = (size + 3u) & ~3u;
        }
        else
        {
            spec_.SetAllChannelFormats(ImpostorOutputFormat::RGBA8UN);
        }
        spec_.width = size;
        spec_.height = size;

        const int dist_index = EnvInt("IMP_DIST", 3, 0, 4);
        spec_.views.distribution = static_cast<ImpostorViewDistribution>(dist_index);
        uint32_t az = static_cast<uint32_t>(EnvInt("IMP_AZ", 16, 1, 16));
        uint32_t el = static_cast<uint32_t>(EnvInt("IMP_EL", 5, 1, 8));
        if (spec_.views.distribution == ImpostorViewDistribution::HorizontalRing)
            el = 1u;
        else if (spec_.views.distribution == ImpostorViewDistribution::Octahedral)
        {
            if (az < 2u) az = 2u;
            if (az > 8u) az = 8u;
            el = az;
        }
        else if (el < 2u)
            el = 2u;

        auto estimate_layer_count = [&](const uint32_t a, const uint32_t e) -> uint32_t
        {
            switch (spec_.views.distribution)
            {
            case ImpostorViewDistribution::HorizontalRing: return a;
            case ImpostorViewDistribution::LimitedPitchBand: return a * e;
            case ImpostorViewDistribution::UpperHemisphere: return a * (e - 1u) + 1u;
            case ImpostorViewDistribution::Octahedral: return a * a;
            default: return a * (e - 2u) + 2u;
            }
        };
        while (estimate_layer_count(az, el) > 64u && el > 2u)
            --el;
        while (estimate_layer_count(az, el) > 64u && az > 1u)
            --az;

        spec_.views.azimuth_count = az;
        spec_.views.elevation_count = el;
        spec_.views.base_elevation_deg = 0.0f;
        switch (spec_.views.distribution)
        {
        case ImpostorViewDistribution::HorizontalRing:
            spec_.views.min_elevation_deg = 0.0f;
            spec_.views.max_elevation_deg = 0.0f;
            break;
        case ImpostorViewDistribution::LimitedPitchBand:
            spec_.views.min_elevation_deg = -20.0f;
            spec_.views.max_elevation_deg = 20.0f;
            break;
        case ImpostorViewDistribution::UpperHemisphere:
            spec_.views.min_elevation_deg = 0.0f;
            spec_.views.max_elevation_deg = 90.0f;
            break;
        default:
            spec_.views.min_elevation_deg = -90.0f;
            spec_.views.max_elevation_deg = 90.0f;
            break;
        }
        ImpostorViewLayout layout;
        layer_count_ = BuildImpostorViewLayout(spec_.views, layout)
            ? static_cast<uint32_t>(layout.views.GetCount()) : 0u;
    }

    bool SubmitLiveJob()
    {
        job_manager_ = new ImpostorJobManager(graphics_);
        if (!job_manager_)
            return false;
        job_manager_->SetBudget(256ull * 1024ull * 1024ull, 1u);
        ImpostorJobRequest request;
        request.spec = spec_;
        request.model_uri = model_uri_;
        request.views_per_step = views_per_step_;
        request.max_bytes = 128ull * 1024ull * 1024ull;
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        live_job_id_ = (spec_.strategy == ImpostorGenerationStrategy::OnDemand)
            ? job_manager_->FindOrSubmitOnDemand(request, &reason)
            : job_manager_->Submit(request, &reason);
        if (live_job_id_ == 0u)
        {
            GLogError(u8"[ImpostorShowcase] 实时生成提交失败 reason=%s，保留原模型回退", ReasonName(reason));
            return false;
        }
        GLogInfo(u8"[ImpostorShowcase] 实时生成提交 job=%llu mode=%s depth=%s format=%s dist=%s size=%ux%u layers=%u vps=%u",
                 static_cast<unsigned long long>(live_job_id_),
                 GetImpostorMaterialModeName(spec_.mode),
                 spec_.depth == ImpostorDepthEncoding::Unorm8 ? "Unorm8" : "None",
                 GetImpostorOutputFormatName(spec_.GetChannelFormat(ImpostorChannel::ShadedColor)),
                 GetImpostorDistributionName(spec_.views.distribution),
                 spec_.width, spec_.height, layer_count_,
                 views_per_step_);
        return true;
    }

    bool StartBakedLoad()
    {
        stream_context_ = new ECSContext("ImpostorShowcaseTextureStream");
        if (!stream_context_)
            return false;
        stream_context_->Environment().SetGraphicsContext(graphics_);
        auto stream_owner = stream_context_->RegisterSystem<TextureStreamingSystem>();
        texture_stream_ = stream_owner.get();
        loader_ = new ImpostorAssetLoader(graphics_);
        if (!loader_ || !loader_->Start(baked_uri_))
        {
            GLogError(u8"[ImpostorShowcase] 预烘焙资产启动失败 uri=%s，保留原模型回退", baked_uri_.c_str());
            return false;
        }
        GLogInfo(u8"[ImpostorShowcase] 预烘焙加载启动 uri=%s", baked_uri_.c_str());
        return true;
    }

    bool CreateDisplay(const SharedPtr<ImpostorSnapshot> &snapshot)
    {
        ReleaseDisplayObjects();
        snapshot_ = snapshot;
        if (!snapshot_ || !snapshot_->IsValid())
        {
            GLogError(u8"[ImpostorShowcase] 快照无效，保留原模型回退");
            return false;
        }
        batch_ = new ImpostorBillboardBatch(graphics_, pipeline_, snapshot_, "ImpostorShowcase", 1u);
        if (!batch_ || !batch_->IsValid())
        {
            GLogError(u8"[ImpostorShowcase] Billboard 批次创建失败 reason=%s，保留原模型回退",
                      ReasonName(batch_ ? batch_->GetLastReason() : ImpostorStatusReason::GpuFailed));
            ReleaseDisplayObjects();
            return false;
        }
        const bool side_by_side = mode_ != ShowMode::Live;
        billboard_model_ = side_by_side
            ? glm::translate(glm::mat4(1.0f), glm::vec3(0.78f, 0.0f, 0.0f))
            : glm::mat4(1.0f);
        batch_instance_ = batch_->AddInstance(billboard_model_, outside_policy_);
        if (batch_instance_ == UINT32_MAX)
        {
            GLogError(u8"[ImpostorShowcase] Billboard 实例创建失败 reason=%s", ReasonName(batch_->GetLastReason()));
            ReleaseDisplayObjects();
            return false;
        }
        if (mode_ == ShowMode::Live)
        {
            lod_ = new ImpostorLodController(ecs_context_, batch_, batch_instance_, model_entity_id_, lod_config_);
            if (!lod_ || !lod_->IsValid())
                GLogWarning(u8"[ImpostorShowcase] LOD 控制器绑定无效，将保持原模型优先");
        }
        GLogInfo(u8"[ImpostorShowcase] Impostor 显示就绪 layers=%d bounds=(%.3f,%.3f,%.3f)-(%.3f,%.3f,%.3f)",
                 snapshot_->layout.views.GetCount(),
                 snapshot_->bounds.min.x, snapshot_->bounds.min.y, snapshot_->bounds.min.z,
                 snapshot_->bounds.max.x, snapshot_->bounds.max.y, snapshot_->bounds.max.z);
        return true;
    }

    void UpdateMouseOrbit()
    {
        auto input_holder = ecs_context_ ? ecs_context_->GetSystem<InputSystem>() : decltype(ecs_context_->GetSystem<InputSystem>())();
        InputSystem *input = input_holder.get();
        if (!input)
            return;

        const math::Vector2i &mouse = input->GetMouseCoord();
        const bool left_down = input->IsMouseButtonDown(io::MouseButton::Left);
        if (left_down)
        {
            if (dragging_)
            {
                const int dx = mouse.x - last_mouse_x_;
                const int dy = mouse.y - last_mouse_y_;
                if (dx != 0 || dy != 0)
                {
                    cam_yaw_ += static_cast<float>(dx) * 0.28f;
                    cam_pitch_ = glm::clamp(cam_pitch_ - static_cast<float>(dy) * 0.28f, -89.0f, 89.0f);
                }
            }
            dragging_ = true;
            last_mouse_x_ = mouse.x;
            last_mouse_y_ = mouse.y;
        }
        else
        {
            dragging_ = false;
        }

        const int wheel = input->GetWheelDelta();
        if (wheel != 0)
            cam_dist_ = glm::clamp(cam_dist_ * std::pow(0.9f, static_cast<float>(wheel)), 0.6f, 20.0f);
    }

    void UpdateCamera(const double delta_time, const float frame)
    {
        if (animate_)
        {
            if (forest_mode_)
            {
                cam_dist_ = 3.4f + 3.4f * (0.5f + 0.5f * std::sin(frame * 0.025f));
                cam_yaw_ = -90.0f + 35.0f * std::sin(frame * 0.02f);
                cam_pitch_ = spec_.views.distribution == ImpostorViewDistribution::HorizontalRing
                    ? 0.0f : 8.0f * std::sin(frame * 0.017f);
            }
            else
                cam_dist_ = 1.6f + 4.4f * (0.5f + 0.5f * std::sin(frame * 0.035f));
        }
        const float yaw = glm::radians(cam_yaw_);
        const float pitch = glm::radians(cam_pitch_);
        const glm::vec3 dir(std::cos(pitch) * std::cos(yaw),
                            std::cos(pitch) * std::sin(yaw),
                            std::sin(pitch));
        const glm::vec3 position = target_ + dir * cam_dist_;
        const glm::vec3 forward = glm::normalize(target_ - position);
        const glm::vec3 up(0.0f, 0.0f, 1.0f);
        const glm::vec3 right = glm::normalize(glm::cross(forward, up));

        camera_view_ = math::LookAtMatrix(
            math::Vector3f(position.x, position.y, position.z),
            math::Vector3f(target_.x, target_.y, target_.z),
            math::Vector3f(up.x, up.y, up.z));
        camera_projection_ = math::PerspectiveMatrixReversedZ(45.0f, kAspect, 0.05f, 200.0f);

        billboard_camera_.position = position;
        billboard_camera_.forward = forward;
        billboard_camera_.orthographic = false;

        if (camera_)
        {
            camera_->control_mode = CameraControlMode::Free;
            camera_->custom_matrices = true;
            camera_->position = math::Vector3f(position.x, position.y, position.z);
            camera_->forward = math::Vector3f(forward.x, forward.y, forward.z);
            camera_->right = math::Vector3f(right.x, right.y, right.z);
            camera_->world_up = math::Vector3f(up.x, up.y, up.z);
            camera_->yaw = glm::degrees(std::atan2(forward.y, forward.x));
            camera_->pitch = glm::degrees(std::asin(glm::clamp(forward.z, -1.0f, 1.0f)));
            camera_->is_main_camera = true;
            camera_->viewport_info = GetViewportInfo();
            camera_->custom_view = camera_view_;
            camera_->custom_projection = camera_projection_;
            camera_->matrix_dirty = true;
        }
        (void)delta_time;
    }

    void UpdateModelEntity()
    {
        if (!model_ref_ || !ecs_context_)
            return;

        if (!forest_mode_)
        {
            if (const TransformAccessor transform = ecs_context_->Spatial().GetTransformByEntity(model_entity_id_);
                transform.IsValid() && !model_offset_applied_)
            {
                transform.SetLocalPosition(
                    mode_ != ShowMode::Live ? glm::vec3(-0.78f, 0.0f, 0.0f) : glm::vec3(0.0f));
                model_offset_applied_ = true;
            }
        }

        if (!model_ready_logged_ && (model_ref_->ready_reported
             || (model_ref_->geometry_done && model_ref_->material_done)))
        {
            model_ready_logged_ = true;
            if (forest_mode_)
            {
                forest_ready_frame_ = example_frame_seen;
                GLogInfo(u8"[ImpostorShowcase] FlightHelmet 源模板流送就绪（几何+材质，共享给森林 GPU 批次）");
            }
            else
            {
                GLogInfo(u8"[ImpostorShowcase] 原模型 FlightHelmet 流送就绪（几何+材质，GPU 模板展开路径）");
            }
        }
        // 让模板载体先完成一次真实收集/材质行物化，再隐藏并交给 GPU 批次；
        // 否则多材质模板的纹理/材质运行期行尚未由 prescan 准备。
        if (forest_mode_ && model_ready_logged_ && !forest_batch_created_ && !forest_batch_failed_
         && example_frame_seen > forest_ready_frame_)
            CreateForestBatch();
        if (!model_failed_logged_ && model_ref_->failed_reported)
        {
            model_failed_logged_ = true;
            const char *fail_reason = "unknown";
            if (scene::ModelAssetRegistry *registry = scene::GetDefaultModelAssetRegistry())
            {
                if (model_ref_->asset_handle.IsValid())
                {
                    auto borrow = registry->BorrowModelAsset(model_ref_->asset_handle);
                    if (borrow && borrow.Get())
                        fail_reason = borrow.Get()->GetFailReason().c_str();
                }
            }
            GLogError(u8"[ImpostorShowcase] 原模型加载失败：%s", fail_reason);
        }
    }

    void UpdateLiveGeneration()
    {
        if (!job_manager_ || live_job_id_ == 0u)
            return;

        if (spec_.strategy == ImpostorGenerationStrategy::OnDemand)
        {
            job_manager_->RequestViewsForScene(
                live_job_id_, &billboard_camera_, 1u,
                &billboard_model_, nullptr, 1u, outside_policy_);
        }

        job_manager_->Step();
        ImpostorJobInfo info;
        if (!job_manager_->GetJob(live_job_id_, info))
            return;
        if (info.status != last_job_status_)
        {
            last_job_status_ = info.status;
            GLogInfo(u8"[ImpostorShowcase] 生成状态 %s req=%u ready=%u/%u captures=%llu reason=%s",
                     GetImpostorStatusName(info.status),
                     info.requested_views, info.ready_views, info.total_views,
                     static_cast<unsigned long long>(info.capture_invocations),
                     ReasonName(info.reason));
        }
        if (info.has_snapshot && (info.status == ImpostorStatus::Ready
                               || spec_.strategy == ImpostorGenerationStrategy::OnDemand))
        {
            const SharedPtr<ImpostorSnapshot> published = job_manager_->GetPublishedSnapshot(spec_.name);
            if (published && published != snapshot_)
                CreateDisplay(published);
        }
        else if (info.status == ImpostorStatus::Failed || info.status == ImpostorStatus::Cancelled)
        {
            GLogError(u8"[ImpostorShowcase] 生成未完成 status=%s reason=%s，继续显示原模型回退",
                      GetImpostorStatusName(info.status), ReasonName(info.reason));
        }
    }

    void UpdateBakedLoad(const double delta_time)
    {
        if (!loader_)
            return;
        if (texture_stream_)
            texture_stream_->Update(static_cast<float>(delta_time));
        const ImpostorAssetLoadState state = loader_->Update();
        if (state != last_load_state_)
        {
            last_load_state_ = state;
            GLogInfo(u8"[ImpostorShowcase] 预烘焙加载 %s channels=%u/%u reason=%s",
                     GetImpostorAssetLoadStateName(state),
                     loader_->GetReadyChannelCount(), loader_->GetRequiredChannelCount(),
                     ReasonName(loader_->GetReason()));
        }
        if (state == ImpostorAssetLoadState::Ready)
        {
            const SharedPtr<ImpostorSnapshot> loaded = loader_->GetSnapshot();
            if (loaded && loaded != snapshot_)
                CreateDisplay(loaded);
        }
        else if (state == ImpostorAssetLoadState::Failed && !load_failed_logged_)
        {
            load_failed_logged_ = true;
            GLogError(u8"[ImpostorShowcase] 预烘焙加载失败：%s，原模型回退",
                      loader_->GetError().IsEmpty() ? ReasonName(loader_->GetReason())
                                                   : loader_->GetError().c_str());
        }
    }

    void UpdateSideBySideBillboard()
    {
        if (!batch_ || !batch_->IsValid() || batch_instance_ == UINT32_MAX)
            return;
        if (!batch_->UpdateForCamera(billboard_camera_))
        {
            if (!outside_logged_)
            {
                outside_logged_ = true;
                GLogWarning(u8"[ImpostorShowcase] Impostor Billboard 相机更新失败 reason=%s，保持左/右对照布局",
                            ReasonName(batch_->GetLastReason()));
            }
            return;
        }
        const ImpostorBillboardBatch::InstanceState *state = batch_->GetInstanceState(batch_instance_);
        if (!state)
            return;
        if (state->quad.draw_billboard)
        {
            if (!state->quad.selection.in_domain && !outside_logged_)
            {
                outside_logged_ = true;
                GLogWarning(u8"[ImpostorShowcase] 观察方向超出采样范围：使用最近边缘视角近似（IMP_OUTSIDE=nearest）");
            }
            else if (state->quad.selection.in_domain)
            {
                outside_logged_ = false;
            }
        }
        else if (!outside_logged_)
        {
            outside_logged_ = true;
            GLogWarning(u8"[ImpostorShowcase] 观察方向超出采样范围且策略为 FallbackToModel，右侧 Billboard 暂时隐藏；"
                        u8"左侧原始模型保持显示");
        }
    }

    void UpdateLod()
    {
        if (mode_ != ShowMode::Live)
        {
            UpdateSideBySideBillboard();
            return;
        }
        if (!lod_ || !lod_->IsValid())
            return;
        lod_->Update(billboard_camera_, camera_projection_ * camera_view_, 1280u, 720u);
        const ImpostorLodDecision &decision = lod_->GetDecision();
        if (decision.state != last_lod_state_)
        {
            last_lod_state_ = decision.state;
            GLogInfo(u8"[ImpostorShowcase] LOD -> %s ratio=%.4f band=%d fallback=%s shadow=%d",
                     decision.use_impostor ? "Impostor" : "Model",
                     decision.screen_ratio, decision.in_hysteresis_band ? 1 : 0,
                     ReasonName(decision.fallback_reason), decision.model_shadow_visible ? 1 : 0);
        }
        if (decision.outside_domain && !outside_logged_)
        {
            outside_logged_ = true;
            GLogWarning(u8"[ImpostorShowcase] 观察方向超出采样范围：当前策略 FallbackToModel，使用原模型回退");
        }
        else if (!decision.outside_domain)
        {
            outside_logged_ = false;
        }
    }

    static void OnSelfCheckDigestComplete(void *user_data, bool passed)
    {
        static_cast<ImpostorShowcaseApp *>(user_data)->NotifyExampleSelfCheckResult(passed);
    }

    void FailSelfCheck(const AnsiString &reason)
    {
        if (selfcheck_failed_)
            return;

        selfcheck_failed_ = true;
        NotifyExampleSelfCheckResult(false);
        GLogError(u8"[%s] FAIL：%s", resolved_selfcheck_tag.c_str(), reason.c_str());
        RequestExit(1);
    }

    SelfCheckReadiness CheckSelfCheckReadiness(AnsiString &reason)
    {
        reason.Clear();

        if (forest_mode_)
        {
            reason = "森林模式自检尚未定义目标就绪判据";
            return SelfCheckReadiness::Failed;
        }

        if (!model_ready_logged_)
        {
            if (model_failed_logged_ || (model_ref_ && model_ref_->failed_reported))
            {
                reason = "原模型加载失败";
                return SelfCheckReadiness::Failed;
            }
            reason = "原模型尚未就绪（几何/材质流送未完成）";
            return SelfCheckReadiness::Waiting;
        }

        if (mode_ == ShowMode::Baked)
        {
            if (!loader_)
            {
                reason = "预烘焙加载器未启动";
                return SelfCheckReadiness::Failed;
            }
            if (last_load_state_ == ImpostorAssetLoadState::Failed)
            {
                reason = AnsiString("预烘焙加载失败 reason=") + ReasonName(loader_->GetReason());
                return SelfCheckReadiness::Failed;
            }
            if (last_load_state_ != ImpostorAssetLoadState::Ready)
            {
                reason = AnsiString("预烘焙加载未完成 state=")
                    + GetImpostorAssetLoadStateName(last_load_state_)
                    + " channels=" + AnsiString::numberOf(loader_->GetReadyChannelCount())
                    + "/" + AnsiString::numberOf(loader_->GetRequiredChannelCount());
                return SelfCheckReadiness::Waiting;
            }
        }
        else
        {
            if (!job_manager_ || live_job_id_ == 0u)
            {
                reason = "实时生成任务未提交";
                return SelfCheckReadiness::Failed;
            }

            ImpostorJobInfo info{};
            if (!job_manager_->GetJob(live_job_id_, info))
            {
                reason = "实时生成任务不可查询";
                return SelfCheckReadiness::Waiting;
            }
            if (info.status == ImpostorStatus::Failed || info.status == ImpostorStatus::Cancelled)
            {
                reason = AnsiString("实时生成任务结束 status=") + GetImpostorStatusName(info.status)
                    + " reason=" + ReasonName(info.reason);
                return SelfCheckReadiness::Failed;
            }
            if (info.total_views == 0u || info.total_views != layer_count_)
            {
                reason = AnsiString("生成视图数与目标布局不一致 total=")
                    + AnsiString::numberOf(info.total_views)
                    + " expected=" + AnsiString::numberOf(layer_count_);
                return SelfCheckReadiness::Failed;
            }
            if (info.status != ImpostorStatus::Ready
                && spec_.strategy != ImpostorGenerationStrategy::OnDemand)
            {
                reason = AnsiString("实时生成尚未完成 status=") + GetImpostorStatusName(info.status)
                    + " ready=" + AnsiString::numberOf(info.ready_views)
                    + "/" + AnsiString::numberOf(info.total_views);
                return SelfCheckReadiness::Waiting;
            }
            if (spec_.strategy != ImpostorGenerationStrategy::OnDemand
                && (info.completed_views != info.total_views || info.ready_views != info.total_views))
            {
                reason = AnsiString("实时生成仅部分完成 completed=")
                    + AnsiString::numberOf(info.completed_views)
                    + " ready=" + AnsiString::numberOf(info.ready_views)
                    + "/" + AnsiString::numberOf(info.total_views);
                return SelfCheckReadiness::Failed;
            }
            if (!info.has_snapshot)
            {
                reason = "生成任务尚未发布快照";
                return SelfCheckReadiness::Waiting;
            }
        }

        if (!snapshot_ || !snapshot_->IsValid())
        {
            reason = "快照尚不可用或无效";
            return SelfCheckReadiness::Waiting;
        }

        const uint32_t snapshot_layers = static_cast<uint32_t>(snapshot_->layout.views.GetCount());
        if (layer_count_ == 0u || snapshot_layers != layer_count_)
        {
            reason = AnsiString("快照层数与目标布局不一致 layers=")
                + AnsiString::numberOf(snapshot_layers)
                + " expected=" + AnsiString::numberOf(layer_count_);
            return SelfCheckReadiness::Failed;
        }

        const uint32_t ready_views = snapshot_->GetReadyViewCount();
        if (spec_.strategy != ImpostorGenerationStrategy::OnDemand && ready_views != layer_count_)
        {
            reason = AnsiString("快照视图仅部分就绪 ready=")
                + AnsiString::numberOf(ready_views)
                + "/" + AnsiString::numberOf(layer_count_);
            return SelfCheckReadiness::Failed;
        }
        if (ready_views == 0u)
        {
            reason = "快照无可用视图";
            return SelfCheckReadiness::Waiting;
        }

        if (!batch_ || !batch_->IsValid() || batch_instance_ == UINT32_MAX)
        {
            reason = "Impostor 显示批次尚未建立";
            return SelfCheckReadiness::Waiting;
        }
        if (static_cast<const ImpostorSnapshot *>(batch_->GetSnapshot())
            != static_cast<const ImpostorSnapshot *>(snapshot_))
        {
            reason = "显示批次快照与最新快照不一致";
            return SelfCheckReadiness::Waiting;
        }

        const ImpostorBillboardBatch::InstanceState *state = batch_->GetInstanceState(batch_instance_);
        if (!state)
        {
            reason = "Impostor 显示实例行尚未建立";
            return SelfCheckReadiness::Waiting;
        }
        if (!state->quad.draw_billboard)
        {
            reason = AnsiString("当前方向未绘制 Billboard fallback=")
                + (state->fallback_to_model ? "1" : "0")
                + " reason=" + ReasonName(state->reason);
            return SelfCheckReadiness::Waiting;
        }
        if (state->quad.layer >= snapshot_layers || !snapshot_->IsViewReady(state->quad.layer))
        {
            reason = AnsiString("选中视图尚未就绪 layer=") + AnsiString::numberOf(state->quad.layer)
                + "/" + AnsiString::numberOf(snapshot_layers);
            return SelfCheckReadiness::Waiting;
        }
        for (uint32_t i = 0u; i < state->quad.blend_count && i < 3u; ++i)
        {
            const uint32_t layer = state->quad.blend_layers[i];
            if (layer >= snapshot_layers || !snapshot_->IsViewReady(layer))
            {
                reason = AnsiString("混合视图尚未就绪 layer=") + AnsiString::numberOf(layer)
                    + "/" + AnsiString::numberOf(snapshot_layers);
                return SelfCheckReadiness::Waiting;
            }
        }

        if (mode_ == ShowMode::Live)
        {
            if (!lod_ || !lod_->IsValid())
            {
                reason = "LOD 控制器尚未建立";
                return SelfCheckReadiness::Waiting;
            }
            const ImpostorLodDecision &decision = lod_->GetDecision();
            if (!decision.use_impostor)
            {
                reason = "LOD 当前选择原模型，未进入 Impostor 显示路径";
                return SelfCheckReadiness::Waiting;
            }
        }

        selfcheck_ready_views_ = ready_views;
        selfcheck_selected_layer_ = state->quad.layer;
        return SelfCheckReadiness::Ready;
    }

    void UpdateSelfCheck()
    {
        if (!selfcheck_waiting_ || selfcheck_hook_installed_ || selfcheck_failed_)
            return;

        const uint32_t frame = example_frame_seen;
        AnsiString reason;
        const SelfCheckReadiness status = CheckSelfCheckReadiness(reason);

        if (status == SelfCheckReadiness::Failed)
        {
            FailSelfCheck(reason);
            return;
        }
        if (status != SelfCheckReadiness::Ready)
        {
            selfcheck_ready_frame_ = 0u;
            if (frame >= selfcheck_ready_deadline_)
            {
                AnsiString message = "就绪超时（期限 ";
                message += AnsiString::numberOf(selfcheck_ready_deadline_);
                message += " 帧）：";
                message += reason;
                FailSelfCheck(message);
            }
            return;
        }

        if (selfcheck_ready_frame_ == 0u)
        {
            selfcheck_ready_frame_ = frame;
            GLogInfo(u8"[IMPSELF] 目标就绪 frame=%u layers=%u ready_views=%u batch=%u instance=%u layer=%u draw_billboard=1",
                     frame, layer_count_, selfcheck_ready_views_,
                     batch_ ? batch_->GetBatchIndex() : UINT32_MAX,
                     batch_instance_, selfcheck_selected_layer_);
        }

        if (frame < selfcheck_ready_frame_ + selfcheck_settle_frames_)
            return;

        auto *srt = dynamic_cast<SwapchainRenderTarget *>(GetActiveRenderTarget());
        if (!srt)
        {
            FailSelfCheck("当前渲染目标不是交换链，无法执行帧摘要自检");
            return;
        }

        InstallFrameDigestHook(srt, example_config.expected_digest, resolved_selfcheck_tag.c_str(),
                               &ImpostorShowcaseApp::OnSelfCheckDigestComplete, this);
        selfcheck_hook_installed_ = true;
        GLogInfo(u8"[IMPSELF] 稳定采样 frame=%u ready_frame=%u settle=%u",
                 frame, selfcheck_ready_frame_, selfcheck_settle_frames_);
    }

    void PerformExport()
    {
        if (!export_requested_ || export_done_ || !snapshot_ || !snapshot_->IsValid())
            return;
        export_done_ = true;

        ImpostorCaptureRenderer renderer(graphics_);
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        if (!renderer.Initialize(spec_, model_uri_, &reason))
        {
            GLogError(u8"[ImpostorShowcase] 导出失败：捕获初始化失败 reason=%s", ReasonName(reason));
            return;
        }
        ImpostorCaptureData capture;
        if (!renderer.CaptureAll(capture, &reason))
        {
            GLogError(u8"[ImpostorShowcase] 导出失败：逐视角捕获失败 reason=%s", ReasonName(reason));
            return;
        }
        const char *env_dir = getenv("IMP_EXPORT_DIR");
        ImpostorExportOptions options;
        options.output_directory = (env_dir && env_dir[0] != '\0')
            ? ToOSString(env_dir) : OSString(OS_TEXT("build/impostor_export"));
        options.write_png = true;
        options.write_tga = true;
        options.overwrite_existing = false;
        ImpostorExportResult result;
        if (!ExportImpostorCapture(*snapshot_, capture, options, result))
        {
            GLogError(u8"[ImpostorShowcase] 导出失败 reason=%s message=%s",
                      GetImpostorExportReasonName(result.reason), result.message.c_str());
            return;
        }
        GLogInfo(u8"[ImpostorShowcase] 导出完成 images=%u png=%u tga=%u dir=%s meta=%s",
                 result.image_count, result.png_count, result.tga_count,
                 result.output_directory.c_str(), result.metadata_path.c_str());
        GLogInfo(u8"[ImpostorShowcase] 导出仅保存 PNG/TGA；运行时不做 Tex2D 转换，实时格式已在 GPU/VRAM 内完成。"
                 u8"离线转换请用外部 TexConv 将导出 PNG/TGA 转为 RGBA8/R8 Tex2D，按元数据组装各通道 TextureArray，"
                 u8"编写 .impostor.toml 后运行 AssetBakeTool --sync-texarray、--sync-impostor、--check-impostor、--only-impostor；"
                 u8"详见 example/Impostor/README.md");
    }

public:
    bool OnInit() override
    {
        SetClearColor(Color4f(0.06f, 0.07f, 0.09f, 1.0f));
        ecs_context_ = GetECSContext();
        graphics_ = GetGraphicsContext();
        if (!ecs_context_ || !graphics_)
        {
            GLogError(u8"[ImpostorShowcase] ECSContext/GraphicsContext 不可用");
            return false;
        }

        const char *mode_env = getenv("IMP_MODE");
        if (mode_env && strcmp(mode_env, "live") == 0)
            mode_ = ShowMode::Live;
        else if (mode_env && strcmp(mode_env, "baked") == 0)
            mode_ = ShowMode::Baked;
        else if (mode_env && strcmp(mode_env, "forest") == 0)
            mode_ = ShowMode::Forest;
        else
            mode_ = ShowMode::Compare;

        const char *model_env = getenv("IMP_MODEL");
        model_uri_ = (model_env && model_env[0] != '\0') ? AnsiString(model_env) : AnsiString(kDefaultModelURI);
        const char *baked_env = getenv("IMP_BAKED_URI");
        baked_uri_ = (baked_env && baked_env[0] != '\0') ? AnsiString(baked_env) : AnsiString(kDefaultBakedURI);

        views_per_step_ = static_cast<uint32_t>(EnvInt("IMP_VPS", 4, 1, 8));
        const char *forest_env = getenv("IMP_FOREST");
        const int forest_env_value = (forest_env && forest_env[0] != '\0') ? atoi(forest_env) : 0;
        forest_mode_ = (mode_ == ShowMode::Forest) || (forest_env_value > 0);
        if (forest_mode_)
        {
            forest_count_ = static_cast<uint32_t>(EnvInt("IMP_FOREST", 8, 0, 64));
            if (forest_count_ == 0u)
                forest_count_ = 8u;
            const char *source_env = getenv("IMP_FOREST_SOURCE");
            if (source_env && strcmp(source_env, "baked") == 0)
                forest_baked_ = true;
            else if (source_env && strcmp(source_env, "ondemand") == 0)
                forest_baked_ = false;
            else
                forest_baked_ = (mode_ == ShowMode::Baked);
            mode_ = ShowMode::Forest;
        }

        const bool side_by_side = !forest_mode_ && mode_ != ShowMode::Live;
        if (forest_mode_)
            target_ = glm::vec3(0.0f, 0.0f, 0.36f);
        const uint32_t forest_rows = forest_mode_ ? ForestRowCount(forest_count_) : 1u;
        const float forest_default_dist = 3.9f
            + static_cast<float>(forest_rows > 1u ? forest_rows - 1u : 0u)
                * (kForestSpacingY * 0.5f);
        cam_dist_ = EnvFloat("IMP_CAM_DIST",
            forest_mode_ ? forest_default_dist : (side_by_side ? 3.0f : 2.2f), 0.3f, 120.0f);
        cam_yaw_ = EnvFloat("IMP_CAM_YAW",
            forest_mode_ ? -90.0f : (side_by_side ? -90.0f : 45.0f), -360.0f, 360.0f);
        cam_pitch_ = EnvFloat("IMP_CAM_PITCH",
            forest_mode_ ? 0.0f : (side_by_side ? 0.0f : 15.0f), -89.0f, 89.0f);
        const char *outside_env = getenv("IMP_OUTSIDE");
        outside_policy_ = (outside_env && strcmp(outside_env, "fallback") == 0)
            ? ImpostorOutsidePolicy::FallbackToModel : ImpostorOutsidePolicy::NearestEdge;
        if (mode_ == ShowMode::Live || forest_mode_)
            outside_policy_ = ImpostorOutsidePolicy::FallbackToModel;
        animate_ = EnvFlag("IMP_ANIM");
        export_requested_ = EnvFlag("IMP_EXPORT") || (getenv("IMP_EXPORT_DIR") && getenv("IMP_EXPORT_DIR")[0] != '\0');

        lod_config_.enter_screen_ratio = EnvFloat("IMP_ENTER", 0.18f, 0.02f, 1.0f);
        lod_config_.exit_screen_ratio = EnvFloat("IMP_EXIT", 0.24f, 0.02f, 2.0f);
        if (lod_config_.exit_screen_ratio <= lod_config_.enter_screen_ratio)
        {
            GLogWarning(u8"[ImpostorShowcase] 无效 enter/exit 阈值，恢复默认 0.18/0.24");
            lod_config_.enter_screen_ratio = 0.18f;
            lod_config_.exit_screen_ratio = 0.24f;
        }

        BuildSpecFromEnv();
        if (IsSelfCheckEnabled())
        {
            selfcheck_waiting_       = true;
            selfcheck_ready_deadline_ = static_cast<uint32_t>(EnvInt("IMP_READY_FRAMES", 240, 1, 100000));
            selfcheck_settle_frames_  = static_cast<uint32_t>(EnvInt("IMP_SETTLE_FRAMES", 2, 0, 60));
        }
        EnsureEnvironment();
        if (!InitModelStreaming())
            return false;
        InitCamera();

        pipeline_ = dynamic_cast<InstanceRenderPipeline *>(
            ecs_context_->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        if (!pipeline_)
        {
            GLogError(u8"[ImpostorShowcase] InstanceRenderPipeline 未注册");
            return false;
        }
        if (!camera_)
        {
            GLogError(u8"[ImpostorShowcase] 主相机未创建");
            return false;
        }

        if (forest_mode_)
        {
            if (!forest_baked_)
                ecs_context_->Runner().SetImpostorDemandLiveEnabled(true);
        }
        else if (mode_ == ShowMode::Baked)
            StartBakedLoad();
        else
            SubmitLiveJob();

        const char *mode_name = forest_mode_
            ? (forest_baked_ ? "forest-baked" : "forest-ondemand")
            : (mode_ == ShowMode::Baked ? "baked"
                : (mode_ == ShowMode::Compare ? "compare" : "live"));
        const char *layout_name = forest_mode_
            ? "GPUInstancedModelBatch shared-source forest"
            : (side_by_side ? "left=OriginalModel right=Impostor" : "single=LOD");
        GLogInfo(u8"[ImpostorShowcase] mode=%s layout=%s mat=%s depth=%s dist=%s size=%u layers=%u animate=%d",
                 mode_name, layout_name,
                 GetImpostorMaterialModeName(spec_.mode),
                 spec_.depth == ImpostorDepthEncoding::Unorm8 ? "Unorm8" : "None",
                 GetImpostorDistributionName(spec_.views.distribution),
                 spec_.width, layer_count_,
                 animate_ ? 1 : 0);
        if (forest_mode_)
            GLogInfo(u8"[ImpostorShowcase] forest GPU batch instances=%u source=%s model=%s baked_uri=%s",
                     forest_count_, forest_baked_ ? "baked" : "ondemand",
                     model_uri_.c_str(), forest_baked_ ? baked_uri_.c_str() : "(auto-generate)");
        if (side_by_side)
            GLogInfo(u8"[ImpostorShowcase] 鼠标左键拖动旋转视角，滚轮缩放；IMP_OUTSIDE=%s",
                     outside_policy_ == ImpostorOutsidePolicy::FallbackToModel ? "fallback" : "nearest");
        return true;
    }

    void OnPreTick(double delta_time) override
    {
        UpdateModelEntity();
        UpdateMouseOrbit();
        UpdateCamera(delta_time, static_cast<float>(example_frame_seen));
        if (forest_mode_)
            UpdateForestBatch();
        else if (mode_ == ShowMode::Baked)
            UpdateBakedLoad(delta_time);
        else
            UpdateLiveGeneration();
        if (!forest_mode_)
            UpdateLod();
        if (export_requested_ && !export_done_ && snapshot_ && !forest_mode_)
            PerformExport();
    }

    void OnTick(double) override
    {
        if (IsSelfCheckEnabled())
            UpdateSelfCheck();
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<ImpostorShowcaseApp>(
        OS_TEXT("Impostor Showcase - FlightHelmet Live / Compare / Baked"), argc, argv, 1280, 720);
}

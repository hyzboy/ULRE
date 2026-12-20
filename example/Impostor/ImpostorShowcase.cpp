// ImpostorShowcase —— FlightHelmet 实时 Impostor 生成、PBR/RGBA 对照、导出与预烘焙加载示例。
//
// 默认并排展示：左侧为真正的原始 FlightHelmet 模型（GPU 模型模板展开），右侧为 Impostor Billboard；
// 按住鼠标左键拖动可环绕旋转相机，滚轮缩放。
//
// 环境变量（均有界，非法值回落到默认值）：
//   IMP_MODE=compare|live|baked   compare=原模型+Impostor 并排（默认）；live=原模型/Impostor LOD 切换；
//                                baked=从受管发布资产加载预烘焙 Impostor（并排对照）
//   IMP_MAT=0|1                  0=FixedColor RGBA，1=PBRSurface 多通道（默认 1，与左侧原模型光照一致）
//   IMP_DEPTH=0|1                禁用/启用 8-bit Depth 通道（默认启用，PBR 混合视角重建需要深度）
//   IMP_FMT=rgba8|rgb5a1         实时 Impostor 在 GPU/VRAM 内转换的目标格式（默认 rgba8；RGB5A1 要求偶宽）
//   IMP_DIST=0..3                0=HorizontalRing，1=LimitedPitchBand，2=UpperHemisphere，3=FullSphere（默认）
//   IMP_SIZE=16..256             捕获分辨率（默认 128）
//   IMP_AZ / IMP_EL              方位/俯仰采样数（默认 16 / 5，范围 1..16 / 1..8，总层数 <= 64）
//   IMP_VPS=1..8                 每帧生成的视角数（默认 4）
//   IMP_OUTSIDE=fallback|nearest 并排模式超出视角范围时的策略（默认 nearest 近似；fallback 回退隐藏）
//   IMP_CAM_DIST / IMP_CAM_YAW / IMP_CAM_PITCH  相机参数（并排默认 3.0 / -90 / 0，正对并排水平居中）
//   IMP_ANIM=1                   自动推拉相机展示 LOD 阈值迟滞
//   IMP_ENTER / IMP_EXIT         LOD 进入/退出屏幕占比阈值（默认 0.18 / 0.24）
//   IMP_MODEL=<URI>              源模型，默认 FlightHelmet
//   IMP_BAKED_URI=<URI>          baked 模式的发布资产 URI（默认 imp:pack(res):impostor/FlightHelmet）
//   IMP_EXPORT=1 / IMP_EXPORT_DIR=dir  生成快照后显式导出 PNG/TGA 与元数据
//   IMP_FRAMES=N / IMP_SELFCHECK=1 / IMP_DUMP=tag  公共有界运行与自检钩子

#include<hgl/app/WorkManager.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/ModelRefComponent.h>
#include<hgl/ecs/components/ShadowProxy.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/ecs/support/impostor/ImpostorLod.h>
#include<hgl/ecs/systems/render/streaming/ModelStreamingSystem.h>
#include<hgl/ecs/systems/render/streaming/TextureStreamingSystem.h>
#include<hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/asset/ModelAsset.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/scene/impostor/ImpostorAssetLoader.h>
#include<hgl/scene/impostor/ImpostorCapture.h>
#include<hgl/scene/impostor/ImpostorExport.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/math/Projection.h>
#include<hgl/vk/VKRenderTarget.h>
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
using namespace hgl::graph;
using namespace hgl::vk;
using namespace hgl::mtl;
using namespace hgl::scene;
using namespace hgl::scene::impostor;
using namespace hgl::ecs;

namespace
{
    constexpr float kViewportWidth = 1280.0f;
    constexpr float kViewportHeight = 720.0f;
    constexpr float kAspect = kViewportWidth / kViewportHeight;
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
}

class ImpostorShowcaseApp final : public ulre_example::ExampleAppBase
{
public:
    ImpostorShowcaseApp()
    {
        SetupExampleConfig({
            "IMP",
            "impdump",
            "IMPSELF",
            8,
            8,
            { 1280, 720, 0, 2, 0ull }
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
    uint32_t forest_count_ = 0u;
    ValueArray<glm::mat4> forest_transforms_;

    AutoDelete<ECSContext> stream_context_;
    TextureStreamingSystem *texture_stream_ = nullptr;
    AutoDelete<ImpostorAssetLoader> loader_;
    ImpostorAssetLoadState last_load_state_ = ImpostorAssetLoadState::Idle;
    bool load_failed_logged_ = false;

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
        ReleaseDisplayObjects();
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

    void BuildSpecFromEnv()
    {
        spec_ = ImpostorGenerateSpec();
        spec_.schema = kImpostorSpecSchema;
        spec_.name = "ImpostorShowcase";
        spec_.model_uri = model_uri_;
        spec_.mode = EnvInt("IMP_MAT", 1, 0, 1) != 0
            ? ImpostorMaterialMode::PBRSurface : ImpostorMaterialMode::FixedColor;
        const char *depth_env = getenv("IMP_DEPTH");
        spec_.depth = (depth_env && strcmp(depth_env, "0") == 0)
            ? ImpostorDepthEncoding::None : ImpostorDepthEncoding::Unorm8;
        spec_.strategy = EnvFlag("IMP_ONDEMAND")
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
        batch_ = new ImpostorBillboardBatch(graphics_, pipeline_, snapshot_, "ImpostorShowcase", 1u + forest_count_);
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
        forest_transforms_.Clear();
        forest_transforms_.Add(billboard_model_);
        for (uint32_t i = 1u; i <= forest_count_; ++i)
        {
            const glm::mat4 extra = glm::translate(glm::mat4(1.0f), glm::vec3(2.0f * static_cast<float>(i), 0.25f * static_cast<float>(i & 1u), 0.0f));
            if (batch_->AddInstance(extra, outside_policy_) == UINT32_MAX)
            {
                GLogError(u8"[ImpostorShowcase] Forest Billboard 实例 %u 创建失败", i);
                ReleaseDisplayObjects();
                return false;
            }
            forest_transforms_.Add(extra);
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
            cam_dist_ = 1.6f + 4.4f * (0.5f + 0.5f * std::sin(frame * 0.035f));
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

        if (const TransformAccessor transform = ecs_context_->Spatial().GetTransformByEntity(model_entity_id_);
            transform.IsValid() && !model_offset_applied_)
        {
            transform.SetLocalPosition(
                mode_ != ShowMode::Live ? glm::vec3(-0.78f, 0.0f, 0.0f) : glm::vec3(0.0f));
            model_offset_applied_ = true;
        }

        if (!model_ready_logged_ && (model_ref_->ready_reported
             || (model_ref_->geometry_done && model_ref_->material_done)))
        {
            model_ready_logged_ = true;
            GLogInfo(u8"[ImpostorShowcase] 原模型 FlightHelmet 流送就绪（几何+材质，GPU 模板展开路径）");
        }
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
                forest_transforms_.IsEmpty() ? &billboard_model_ : forest_transforms_.GetData(),
                nullptr, forest_transforms_.IsEmpty() ? 1u : static_cast<uint32_t>(forest_transforms_.GetCount()), outside_policy_);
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
        else
            mode_ = ShowMode::Compare;

        const char *model_env = getenv("IMP_MODEL");
        model_uri_ = (model_env && model_env[0] != '\0') ? AnsiString(model_env) : AnsiString(kDefaultModelURI);
        const char *baked_env = getenv("IMP_BAKED_URI");
        baked_uri_ = (baked_env && baked_env[0] != '\0') ? AnsiString(baked_env) : AnsiString(kDefaultBakedURI);

        views_per_step_ = static_cast<uint32_t>(EnvInt("IMP_VPS", 4, 1, 8));
        forest_count_ = static_cast<uint32_t>(EnvInt("IMP_FOREST", 0, 0, 15));
        const bool side_by_side = mode_ != ShowMode::Live;
        if (forest_count_ > 0u)
        {
            target_.x = static_cast<float>(forest_count_);
            target_.y = 0.0f;
        }
        cam_dist_ = EnvFloat("IMP_CAM_DIST",
            forest_count_ > 0u ? 4.0f + 2.2f * static_cast<float>(forest_count_)
                               : (side_by_side ? 3.0f : 2.2f), 0.5f, 80.0f);
        cam_yaw_ = EnvFloat("IMP_CAM_YAW", side_by_side ? -90.0f : 45.0f, -360.0f, 360.0f);
        cam_pitch_ = EnvFloat("IMP_CAM_PITCH", side_by_side ? 0.0f : 15.0f, -89.0f, 89.0f);
        const char *outside_env = getenv("IMP_OUTSIDE");
        outside_policy_ = (outside_env && strcmp(outside_env, "fallback") == 0)
            ? ImpostorOutsidePolicy::FallbackToModel : ImpostorOutsidePolicy::NearestEdge;
        if (mode_ == ShowMode::Live)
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

        if (mode_ == ShowMode::Baked)
            StartBakedLoad();
        else
            SubmitLiveJob();

        GLogInfo(u8"[ImpostorShowcase] mode=%s layout=%s mat=%s depth=%s dist=%s size=%u layers=%u animate=%d",
                 mode_ == ShowMode::Baked ? "baked" : (mode_ == ShowMode::Compare ? "compare" : "live"),
                 side_by_side ? "left=OriginalModel right=Impostor" : "single=LOD",
                 GetImpostorMaterialModeName(spec_.mode),
                 spec_.depth == ImpostorDepthEncoding::Unorm8 ? "Unorm8" : "None",
                 GetImpostorDistributionName(spec_.views.distribution),
                 spec_.width, layer_count_,
                 animate_ ? 1 : 0);
        if (forest_count_ > 0u)
            GLogInfo(u8"[ImpostorShowcase] forest batch instances=%u (1 original + %u impostor-only), shared snapshot",
                     forest_count_ + 1u, forest_count_);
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
        if (mode_ == ShowMode::Baked)
            UpdateBakedLoad(delta_time);
        else
            UpdateLiveGeneration();
        UpdateLod();
        if (export_requested_ && !export_done_ && snapshot_)
            PerformExport();
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<ImpostorShowcaseApp>(
        OS_TEXT("Impostor Showcase - FlightHelmet Live / Compare / Baked"), argc, argv, 1280, 720);
}

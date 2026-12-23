// GPUInstanceStaticParticles —— 批量粒子渲染基建展示（静态实例，无模拟）。
//
// 本示例只验证 GPU 批量实例管线的组合能力，不是粒子系统：
//   · 64 个实例由固定 seed 一次性生成随机位置/尺寸/纹理图层；
//   · 静态写入一个 GPUInstanceBatch（不逐粒子创建 Entity/Transform，不逐帧改位置）；
//   · 不包含速度、重力、碰撞、生命周期、spawn 或 CPU/GPU simulation；
//   · 使用异步加载的 50 层 Texture2DArray，逐实例 texture_layer 选择外观。
//
// 朝向与固定像素尺寸是独立开关，可分别启用，不可同时启用：
//   GSP_FACING=1        仅启用 FaceCameraLocalY + World（默认 1）
//   GSP_FIXED_PIXEL=1   仅启用 World + FixedPixelSize（默认 0）
//   GSP_TEXTURE=0       不使用纹理数组（纯白图元，默认 1）
//   GSP_ORTHO=0         透视相机；默认正交相机(1600x800, 20x10 世界单位)
//   GSP_SEED=N          随机种子（默认 20261216）
//   GSP_PRIMITIVE=1/2   1=圆形，2=立方体(3D 验证)；默认方形
//   GSP_SKIP_LAYER=K    模拟第 K 层提交失败（测试失败层跳过）
//   GSP_FRAMES=N        有界运行帧数（未设置时默认 60 帧自动退出）
//   GSP_DUMP=tag        导出指定帧原始图像（默认导出帧 40）

#include<hgl/app/WorkManager.h>
#include<hgl/asset/LoadedFileManager.h>
#include<hgl/filesystem/Filename.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/TextureLoadCommitter.h>
#include<hgl/scene/vulkan/assets/TextureAsset.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/scene/assets/TextureURI.h>
#include<hgl/io/LoadStringList.h>
#include<hgl/utf.h>
#include<hgl/log/Log.h>
#include<hgl/math/Random.h>

#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/scene/render/InstanceBatch.h>
#include "../Shared/ExampleAppBase.h"

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cstdlib>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::mtl;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    constexpr uint32_t kParticleCount = 64u;
    constexpr uint32_t kTextureLayerCount = 50u;
    constexpr uint32_t kIconSize = 512u;
    constexpr int kPumpPerFrame = 2;
    constexpr uint64_t kDefaultSeed = 20261216ull;
    constexpr const os_char *kIconDirName = OS_TEXT("pack(res):image/icon/freepik");
    constexpr const os_char *kIconListFile = OS_TEXT("pack(res):image/icon/freepik/list.txt");
}

class GPUInstanceStaticParticlesApp;

class ParticleIconHandler : public LoadedFileHandler
{
public:
    GPUInstanceStaticParticlesApp *app = nullptr;
    uint32 layer = 0u;
    FileLoadId request_id = 0;
    U8String icon_name;
    bool loaded = false;
    bool failed = false;

    void OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file) override;
    void OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error) override;
    void OnFileCancelled(const FileLoadTicket &ticket) override;
};

class GPUInstanceStaticParticlesApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_context = nullptr;
    InstanceRenderPipeline *pipeline = nullptr;
    uint32_t batch_index = UINT32_MAX;
    uint64_t seed = kDefaultSeed;
    bool use_texture = true;
    bool facing = true;
    bool fixed_pixel = false;

    Texture2DArray *icon_array = nullptr;
    TextureHandle icon_handle{};
    U8StringList icon_names;

    LoadedFileManager load_manager;
    TextureLoadCommitter committer;

    ParticleIconHandler handlers[kTextureLayerCount];
    bool request_sent[kTextureLayerCount]{};
    bool layer_loaded[kTextureLayerCount]{};
    uint32_t submitted_count = 0u;
    uint32_t loaded_count = 0u;
    uint32_t failed_count = 0u;
    uint32_t skip_layer = UINT32_MAX;

    bool shutting_down = false;
    bool static_built = false;
    bool reported = false;
    bool startup_failed = false;

    bool EnvFlag(const char *name, bool fallback) const
    {
        const char *v = getenv(name);
        if (!v || !v[0])
            return fallback;
        return strcmp(v, "0") != 0;
    }

    bool InitIconList()
    {
        OSString list_path = kIconListFile;
        OSString folded;
        if (ResolveAssetPhysicalPath(list_path, folded))
            list_path = folded;

        const int count = LoadStringListFromTextFile(icon_names, list_path);
        if (count < int(kTextureLayerCount))
        {
            GLogError(u8"[GSP] list.txt 读取失败或条目不足：count=%d need=%u", count, kTextureLayerCount);
            return false;
        }
        return true;
    }

    bool InitTextureArray()
    {
        auto *tex_manager = GetManager<TextureManager>();
        if (!tex_manager)
            return false;

        icon_array = tex_manager->CreateTexture2DArray("GSP.IconArray",
                                                       kIconSize, kIconSize, kTextureLayerCount,
                                                       PF_BC7UN, 1);
        if (!icon_array)
            return false;

        icon_handle = tex_manager->WrapTextureAsset(icon_array);
        return icon_handle.IsValid();
    }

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

        const bool use_ortho = EnvFlag("GSP_ORTHO", true);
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

        pipeline = dynamic_cast<InstanceRenderPipeline *>(
            ecs_context->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        if (!pipeline)
        {
            GLogError(u8"[GSP] InstanceRenderPipeline 未注册");
            return false;
        }

        if (facing && fixed_pixel)
        {
            GLogError(u8"[GSP] GSP_FACING 与 GSP_FIXED_PIXEL 是两个独立策略，本阶段不支持同时启用");
            return false;
        }

        ssbo::InstanceTransformBatchConfig config{};
        if (facing)
            config.orientation = ssbo::InstanceOrientationMode::FaceCameraLocalY;
        if (fixed_pixel)
            config.size = ssbo::InstanceSizeMode::FixedPixelSize;

        uint32_t primitive_env = 0u;
        if (const char *primitive = getenv("GSP_PRIMITIVE"))
            primitive_env = static_cast<uint32_t>(atoi(primitive));
        const InstancePrimitiveType primitive = primitive_env == 1u
            ? InstancePrimitiveType::Circle
            : (primitive_env == 2u ? InstancePrimitiveType::Cube : InstancePrimitiveType::Square);

        batch_index = pipeline->CreateBatch(config, kParticleCount, "GPUInstanceStaticParticles",
                                           true, primitive);
        if (batch_index == UINT32_MAX)
        {
            GLogError(u8"[GSP] 非法批次配置（朝向/尺寸组合不受支持）");
            return false;
        }

        if (use_texture && !pipeline->SetBatchTextureArray(batch_index, icon_handle))
            return false;

        GLogInfo(u8"[GSP] config facing=%d fixed_pixel=%d texture=%d seed=%llu",
                 facing ? 1 : 0, fixed_pixel ? 1 : 0, use_texture ? 1 : 0,
                 static_cast<unsigned long long>(seed));
        return true;
    }

    int SubmitMore(int budget)
    {
        int submitted_now = 0;
        while (submitted_count < kTextureLayerCount && (budget == 0 || submitted_now < budget))
        {
            const uint32_t index = submitted_count;
            if (request_sent[index])
            {
                ++submitted_count;
                continue;
            }

            const OSString filename = ProbeTextureURI(
                filesystem::JoinPathWithFilename(kIconDirName, ToOSString(icon_names[index])));
            OSString submit_path;
            if (!ResolveAssetPhysicalPath(filename, submit_path))
                submit_path = filename;

            ParticleIconHandler &handler = handlers[index];
            handler.app = this;
            handler.layer = index;
            handler.icon_name = icon_names[index];

            handler.request_id = load_manager.Submit(submit_path, &handler, io::AsyncFilePriority::Normal);
            if (handler.request_id == 0)
            {
                GLogError(u8"[GSP] 第 %u 个纹理提交失败，跳过该层", index);
                ++failed_count;
                request_sent[index] = true;
                ++submitted_count;
                continue;
            }

            request_sent[index] = true;
            ++submitted_count;
            ++submitted_now;
        }
        return submitted_now;
    }

    bool BuildStaticInstances()
    {
        const auto *batch = pipeline->GetBatch(batch_index);
        if (!batch)
            return false;

        ValueArray<uint32_t> valid_layers;
        if (use_texture)
        {
            for (uint32_t layer = 0u; layer < kTextureLayerCount; ++layer)
                if (layer_loaded[layer])
                    valid_layers.Add(layer);

            if (valid_layers.IsEmpty())
            {
                GLogError(u8"[GSP] 没有成功加载的纹理层，无法构建静态粒子展示");
                return false;
            }
        }

        math::RandomGenerator rng(seed);
        for (uint32_t i = 0u; i < kParticleCount; ++i)
        {
            ssbo::InstanceTransformRow instance{};

            // Deterministic x in [-7,7], z in [-2.7,2.7] in the orthographic view.
            instance.position[0] = rng.NextFloat(-7.0f, 7.0f);
            instance.position[1] = 0.0f;
            instance.position[2] = rng.NextFloat(-2.7f, 2.7f);

            const float world_scale = rng.NextFloat(0.24f, 0.56f);
            instance.scale[0] = world_scale;
            instance.scale[1] = world_scale;
            instance.scale[2] = world_scale;
            instance.rotation[0] = 0.0f;
            instance.rotation[1] = 0.0f;
            instance.rotation[2] = 0.0f;
            instance.rotation[3] = 1.0f;

            const float pixel_size = rng.NextFloat(48.0f, 116.0f);
            instance.pixel_size[0] = pixel_size;
            instance.pixel_size[1] = pixel_size;
            instance.texture_layer = use_texture
                ? valid_layers[rng.NextInt(0, valid_layers.GetCount() - 1)]
                : 0u;

            if (pipeline->AddBatchInstance(batch_index, instance) == scene::InstanceBatch::InvalidInstanceIndex)
            {
                GLogError(u8"[GSP] AddInstance 失败 index=%u", i);
                return false;
            }
        }

        static_built = true;
        GLogInfo(u8"[GSP] 已静态写入 %u 个实例（无逐帧更新/无模拟）valid_layers=%d",
                 kParticleCount, valid_layers.GetCount());
        return true;
    }

public:
    GPUInstanceStaticParticlesApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "GSP";
        cfg.selfcheck_frame = 40u;
        cfg.dump_frame = 40u;
        cfg.expected_digest = {1600, 800, 0, 50, 0x765F9A1624C04555ull};
        SetupExampleConfig(cfg);
        if (example_perf_frames == 0u)
            example_perf_frames = 60u;
    }

    bool ReleaseOwnedTrees(AnsiString &io_reason) override
    {
        io_reason.Clear();
        shutting_down = true;

        for (ParticleIconHandler &handler : handlers)
        {
            if (handler.request_id != 0 && !load_manager.Cancel(handler.request_id))
                GLogWarning(u8"[GSP] 关闭时请求已不再等待回调：id=%llu layer=%u",
                            static_cast<unsigned long long>(handler.request_id), handler.layer);
        }

        if (!load_manager.Stop(thread::ShutdownMode::CancelPending))
        {
            io_reason = "LoadedFileManager failed to stop while cancelling texture requests";
            return false;
        }

        while (load_manager.GetPendingJobCount() > 0)
        {
            if (load_manager.Pump() == 0)
            {
                io_reason = "LoadedFileManager stopped with undispatched texture requests";
                return false;
            }
        }

        load_manager.Collect();
        return true;
    }

    bool OnInit() override
    {
        if (const char *skip_env = getenv("GSP_SKIP_LAYER"))
        {
            const int v = atoi(skip_env);
            if (v >= 0 && v < int(kTextureLayerCount))
                skip_layer = static_cast<uint32_t>(v);
        }

        if (const char *seed_env = getenv("GSP_SEED"))
            seed = strtoull(seed_env, nullptr, 10);
        facing = EnvFlag("GSP_FACING", true);
        fixed_pixel = EnvFlag("GSP_FIXED_PIXEL", false);
        use_texture = EnvFlag("GSP_TEXTURE", true);

        if (!InitIconList())
            return false;

        if (use_texture && !InitTextureArray())
            return false;

        if (!InitBatch())
            return false;

        if (!use_texture)
            return BuildStaticInstances();

        auto *tex_manager = GetManager<TextureManager>();
        if (!tex_manager)
            return false;
        committer.SetTextureManager(tex_manager);

        if (!load_manager.Start())
        {
            GLogError(u8"[GSP] IO 线程池启动失败");
            return false;
        }

        SubmitMore(kPumpPerFrame * 4);
        return true;
    }

    bool OnLayerLoaded(LoadedFile *file, uint32_t layer, const U8String &icon_name)
    {
        if (shutting_down)
            return false;

        if (!file || !icon_array)
            return false;

        if (layer == skip_layer)
        {
            GLogWarning(u8"[GSP] 模拟第 %u 层提交失败（GSP_SKIP_LAYER），跳过该层：%s",
                        layer, icon_name.c_str());
            return false;
        }

        if (!committer.CommitTexture2DArrayLayer(file, icon_array, layer))
        {
            GLogError(u8"[GSP] 第 %u 层写入失败：%s", layer, icon_name.c_str());
            return false;
        }

        layer_loaded[layer] = true;
        ++loaded_count;
        return true;
    }

    bool IsShuttingDown() const
    {
        return shutting_down;
    }

    void OnLayerFailed(uint32_t layer, const U8String &icon_name, io::AsyncFileLoadError error)
    {
        ++failed_count;
        GLogError(u8"[GSP] 第 %u 层读取失败(err=%d)，跳过该层：%s",
                  layer, static_cast<int>(error), icon_name.c_str());
    }

    void OnLayerCancelled(uint32_t layer, const U8String &icon_name)
    {
        if (shutting_down)
        {
            GLogInfo(u8"[GSP] 关闭时取消未完成纹理请求：layer=%u name=%s", layer, icon_name.c_str());
            return;
        }

        OnLayerFailed(layer, icon_name, io::AsyncFileLoadError::None);
    }

    void OnTick(double /*delta_time*/) override
    {
        if (startup_failed)
            return;

        if (use_texture && !static_built)
        {
            SubmitMore(kPumpPerFrame);
            load_manager.Pump(kPumpPerFrame);
            load_manager.Collect();

            if (loaded_count + failed_count >= kTextureLayerCount)
            {
                if (!reported)
                {
                    reported = true;
                    GLogInfo(u8"[GSP] 纹理加载完成：成功 %u / 失败 %u", loaded_count, failed_count);
                }

                if (!BuildStaticInstances())
                {
                    startup_failed = true;
                    RequestExit(1);
                }
            }
        }
    }
};

void ParticleIconHandler::OnFileLoaded(const FileLoadTicket &, LoadedFile *file)
{
    request_id = 0;
    loaded = true;
    if (!app)
        return;

    if (app->IsShuttingDown())
    {
        app->OnLayerCancelled(layer, icon_name);
        return;
    }

    if (!app->OnLayerLoaded(file, layer, icon_name))
        app->OnLayerFailed(layer, icon_name, io::AsyncFileLoadError::None);
}

void ParticleIconHandler::OnFileFailed(const FileLoadTicket &, io::AsyncFileLoadError error)
{
    request_id = 0;
    failed = true;
    if (app)
        app->OnLayerFailed(layer, icon_name, error);
}

void ParticleIconHandler::OnFileCancelled(const FileLoadTicket &)
{
    request_id = 0;
    if (app)
        app->OnLayerCancelled(layer, icon_name);
}

int os_main(int argc, os_char **argv)
{
    return RunFramework<GPUInstanceStaticParticlesApp>(
        OS_TEXT("GPU Instance Static Particles (64 deterministic static instances)"),
        argc, argv, 1600, 800);
}

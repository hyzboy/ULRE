// LargeSceneBaselineExample —— 多实体 Meshlet+DGF / 蒙皮实例基准与 churn 台架
//
// 环境变量：
//   LSB_FRAMES=N      定帧退出帧数（0 = 不自动退出）
//   LSB_GRID=N        静态模型网格边长（总静态实例 = N*N，默认 10）
//   LSB_SKIN_COUNT=M  蒙皮 CesiumMan 实例数量（默认 8）
//   LSB_SYNC=1        同步初始化模式；未设置时分帧装载/分帧重建
//   LSB_CHURN=1       每隔固定帧数释放并重建一批实例
//
// 输出 [LSB] ready / [LSB] stats 日志：Ready 帧、活跃实例数、ModelTemplate/Part/
// BoneMatrixPool/Geometry/Texture 活跃计数与批次数。

#include<hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/app/WorkManager.h>
#include <hgl/scene/geo/GeometryBufferPool.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/ssbo/MaterialDataRows.h>
#include <hgl/scene/mesh/StaticMesh.h>
#include <hgl/scene/mesh/LoadStaticMesh.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/scene/assets/PackSummaryRegistry.h>
#include <hgl/asset/AssetURI.h>
#include <hgl/asset/AssetSource.h>
#include <hgl/asset/AssetIndex.h>
#include <hgl/asset/AssetID.h>
#include <hgl/ecs/support/assembly/StaticMeshModelInstance.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/support/cull/GPUCullSystem.h>
#include <hgl/ecs/support/camera/CameraFraming.h>
#include <hgl/ecs/components/SkeletonAnimationComponent.h>
#include <hgl/ecs/systems/tick/SkeletalAnimationSystem.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/color/Color.h>
#include <hgl/filesystem/Path.h>
#include <hgl/type/StdString.h>
#include <hgl/log/Log.h>
#include <hgl/render/vulkan/VKRenderTarget.h>

#include "../Shared/ExampleAppBase.h"

#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include <hgl/ecs/systems/render/light_shadow/LightSystem.h>

#include <glm/glm.hpp>
#include <cstdlib>
#include <cstring>

using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;
using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    constexpr os_char kEnvAssetDirectory[] = OS_TEXT("ShaderLibrary/asset/environment");
    constexpr os_char kSky34URI[] = OS_TEXT("env:@Sky34");

    // 重资产（ABeautifulGame/FlightHelmet 等）只作为有限 hero 实例，网格其余位置
    // 使用簇数更轻的 Meshlet 模型，避免超出 ClusterLOD 固定 1M word 选择缓冲。
    constexpr int kModelCount = 7;
    constexpr int kSkinModelIndex = 6;

    const char *const kModelURIs[kModelCount] =
    {
        "pack(res):ABeautifulGame.ModelAsset/ABeautifulGame.model",
        "pack(res):DamagedHelmet.ModelAsset/DamagedHelmet.model",
        "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model",
        "pack(res):model/akm.ModelAsset/akm.model",
        "pack(res):model/classic_m4.ModelAsset/classic_m4.model",
        "pack(res):model/BasicModel.ModelAsset/BasicModel.model",
        "pack(res):model/CesiumMan.ModelAsset/CesiumMan.model",
    };

    const char *const kModelNames[kModelCount] =
    {
        "ABeautifulGame",
        "DamagedHelmet",
        "FlightHelmet",
        "akm",
        "classic_m4",
        "BasicModel",
        "CesiumMan",
    };

    constexpr float kStaticSpacing = 3.0f;
    constexpr uint32_t kChurnInterval = 10;
    constexpr int kStagedResourcesPerFrame = 2;
    constexpr int kStagedInstancesPerFrame = 12;
    constexpr int kStagedRebuildsPerFrame = 6;

    int ReadEnvInt(const char *name, int fallback, int min_value, int max_value)
    {
        const char *v = getenv(name);
        if (!v || !v[0])
            return fallback;
        const int n = atoi(v);
        if (n < min_value) return min_value;
        if (n > max_value) return max_value;
        return n;
    }

    GeometryVertexFormat CreateGeometryVertexFormat()
    {
        return GeometryVertexFormat{
            { VertexSemantic::Position, VF_V3F },
            { VertexSemantic::TexCoord, VF_V2HF },
            { VertexSemantic::Normal,   VF_V2UN8 },
        };
    }
}

class LargeSceneBaselineApp : public ulre_example::ExampleAppBase
{
public:
    LargeSceneBaselineApp()
    {
        SetupExampleConfig({
            "LSB",
            "lsbdump",
            "LSBSELF",
            8,
            8,
            { 1280, 720, 0, 2, 0 },
        });
    }

private:
    struct ModelResource
    {
        const char *name = nullptr;
        const char *uri = nullptr;
        bool skinned = false;
        bool loaded = false;

        SelfContainedModelMaterials materials;
        std::vector<PrimitiveAsset> assets;
        std::vector<StaticMeshNode> nodes;
        std::vector<int32_t> root_nodes;
        ModelMeta meta;
        math::BoundingVolumes bounds;
        bool bounds_valid = false;

        OSString skeleton_uri;
        OSString anim_uri;
    };

    struct InstanceSlot
    {
        StaticMeshModelInstance instance;
        int model_index = -1;
        int grid_x = 0;
        int grid_y = 0;
        int skin_index = -1;
        float pos_x = 0.0f;
        float pos_y = 0.0f;
        bool active = false;
        bool created_once = false;
    };

    ECSContext *ecs_context = nullptr;
    Entity *camera_entity = nullptr;
    GeometryVertexFormat geometry_vertex_format;

    std::shared_ptr<EnvironmentSystem> environment_system;
    std::shared_ptr<LightSystem> light_system;

    ManagedArray<ModelResource> model_resources_;
    ManagedArray<InstanceSlot> instances_;
    ValueArray<int32_t> rebuild_queue_;
    int rebuild_head_ = 0;

    int grid_n_ = 10;
    int skin_count_ = 8;
    bool sync_mode_ = false;
    bool churn_enabled_ = false;
    bool failed_ = false;

    int load_cursor_ = 0;
    bool slots_prepared_ = false;
    bool ready_logged_ = false;
    uint32_t ready_frame_ = 0;
    uint32_t churn_events_ = 0;
    int churn_cursor_ = 0;
    int last_churn_frame_ = -1;

public:
    ~LargeSceneBaselineApp() override
    {
        for (int i = 0; i < instances_.GetCount(); ++i)
        {
            InstanceSlot *slot = instances_[i];
            if (slot && slot->active)
            {
                slot->instance.Release();
                slot->active = false;
            }
        }
        instances_.Clear();
        model_resources_.Clear();
        rebuild_queue_.Clear();
    }

private:
    void LogSummaryPrebudget()
    {
        int texture_hits = 0;
        uint64_t total_texture_payload = 0;
        if (asset::AssetSource *source = GetMountedAssetSource("res"))
        {
            ManagedArray<asset::AssetIndexEntry> texture_entries;
            source->GetEntriesByType(asset::AssetType::Texture, texture_entries);
            for (int i = 0; i < texture_entries.GetCount(); ++i)
            {
                const asset::AssetIndexEntry *entry = texture_entries[i];
                if (!entry)
                    continue;
                pack_summary::TextureSummaryEntry row;
                if (!TryGetTextureSummary(entry->id, row))
                    continue;
                ++texture_hits;
                total_texture_payload += row.payload_bytes;
            }
        }

        int model_hits = 0;
        float max_model_radius = 0.0f;
        for (int i = 0; i < model_resources_.GetCount(); ++i)
        {
            const ModelResource *res = model_resources_[i];
            if (!res)
                continue;
            pack_summary::ModelSummaryEntry row;
            if (!TryGetModelSummaryByURI(ToOSString(res->uri), row))
                continue;
            ++model_hits;
            if (row.flags & pack_summary::kModelSummaryFlagHasBounds)
            {
                if (row.sphere_radius > max_model_radius)
                    max_model_radius = row.sphere_radius;
                GLogInfo(u8"[LSB] summary model[%d]=%s radius=%.4f aabb_min=(%.3f,%.3f,%.3f) aabb_max=(%.3f,%.3f,%.3f)",
                         i, res->name, row.sphere_radius,
                         row.local_aabb_min[0], row.local_aabb_min[1], row.local_aabb_min[2],
                         row.local_aabb_max[0], row.local_aabb_max[1], row.local_aabb_max[2]);
            }
        }

        GLogInfo(u8"[LSB] summary prebudget textures=%d texture_payload_bytes=%llu models=%d/%d max_model_radius=%.4f",
                 texture_hits, static_cast<unsigned long long>(total_texture_payload),
                 model_hits, model_resources_.GetCount(), max_model_radius);
    }

    bool InitEnvironmentControl()
    {
        environment_system = ecs_context->GetSystem<hgl::ecs::EnvironmentSystem>();
        if (!environment_system)
            environment_system = ecs_context->RegisterSystem<hgl::ecs::EnvironmentSystem>();
        if (!environment_system)
            return false;

        light_system = ecs_context->GetSystem<hgl::ecs::LightSystem>();
        if (!light_system)
            light_system = ecs_context->RegisterSystem<hgl::ecs::LightSystem>();
        if (!light_system)
            return false;

        light_system->SetMainLightDirection(math::Vector3f(0.2f, 0.7f, 0.68f));

        static bool s_dir_loaded = false;
        if (!s_dir_loaded)
        {
            int loaded = 0;
            int errors = 0;
            if (!environment_system->LoadEnvironmentDirectory(kEnvAssetDirectory, &loaded, &errors)
                || loaded < 1 || errors > 0)
            {
                GLogError(u8"LargeSceneBaseline: 环境预设目录加载失败：%ls", kEnvAssetDirectory);
                return false;
            }
            s_dir_loaded = true;
        }
        return environment_system->SetupSkyEnvironment(kSky34URI, hgl::ecs::SkyTechnique::CubeMap);
    }

    bool InitCamera()
    {
        if (!ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<hgl::ecs::Entity>("MainCamera");
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);
        if (!camera)
            return false;

        camera->control_mode = hgl::ecs::CameraControlMode::ViewModel;
        camera->yaw = 45.0f;
        camera->pitch = -25.0f;
        camera->viewport_info = GetViewportInfo();
        camera->is_main_camera = true;

        const float grid_extent = static_cast<float>(grid_n_) * kStaticSpacing * 0.5f;
        const float radius = (grid_extent > 4.0f ? grid_extent : 4.0f) + 4.0f + static_cast<float>(skin_count_) * 0.25f;
        const math::Vector3f center(0.0f, -1.0f, 0.5f);
        if (!hgl::ecs::CameraFraming::FocusCameraOnSphere(camera, center, radius))
        {
            camera->target = center;
            camera->distance = radius * 2.0f;
        }
        camera->matrix_dirty = true;
        return true;
    }

    bool LoadModelResource(int index)
    {
        if (index < 0 || index >= model_resources_.GetCount())
            return false;

        ModelResource *res = model_resources_[index];
        if (!res || res->loaded)
            return true;

        auto *graphics = GetGraphicsContext();
        auto *device = GetDevice();
        auto *geo_registry = GetGeometryAssetRegistry();
        if (!graphics || !device || !geo_registry)
            return false;

        const OSString uri_os = hgl::ToOSString(res->uri);
        if (!BuildSelfContainedModelMaterials(*graphics, uri_os, res->materials))
        {
            GLogError(u8"LargeSceneBaseline: 材质装配失败 %s", res->uri);
            return false;
        }

        OSString physical;
        if (!hgl::scene::ResolveAssetPhysicalPath(uri_os, physical) || physical.IsEmpty())
        {
            GLogError(u8"LargeSceneBaseline: 模型资产不存在 %s", res->uri);
            return false;
        }
        const OSString base_dir = hgl::filesystem::Path(physical).GetParent().ToOSString();

        if (!LoadModelAsPrimitiveAssets(
                device,
                geo_registry,
                geometry_vertex_format,
                res->materials.fallback,
                physical,
                base_dir,
                res->assets,
                res->nodes,
                res->root_nodes,
                res->materials.table.data(),
                static_cast<uint32_t>(res->materials.table.size()),
                &res->meta))
        {
            GLogError(u8"LargeSceneBaseline: 模型装载失败 %s", res->uri);
            return false;
        }

        res->bounds_valid = res->meta.bounds.valid;
        if (res->bounds_valid)
            res->bounds.SetFromAABB(res->meta.bounds.aabb);

        if (res->skinned)
        {
            const auto &skeleton_refs = res->meta.GetSkeletonAssetRefs();
            const auto &anim_refs = res->meta.GetAnimAssetRefs();
            const hgl::asset::AssetURI model_uri =
                hgl::asset::AssetURI::Parse(uri_os, hgl::asset::AssetType::Model);
            if (!model_uri.IsMounted() || skeleton_refs.IsEmpty() || anim_refs.IsEmpty())
            {
                GLogError(u8"LargeSceneBaseline: 蒙皮模型缺少 GUID 骨架/动画引用 %s", res->uri);
                return false;
            }
            res->skeleton_uri = hgl::asset::AssetURI::MakePackURI(
                hgl::asset::AssetType::Skeleton, model_uri.pack_name,
                hgl::ToOSString(hgl::asset::MakeAssetIDTarget(skeleton_refs[0].skeleton_id)));
            res->anim_uri = hgl::asset::AssetURI::MakePackURI(
                hgl::asset::AssetType::Animation, model_uri.pack_name,
                hgl::ToOSString(hgl::asset::MakeAssetIDTarget(anim_refs[0].anim_id)));
        }

        res->loaded = true;
        GLogInfo(u8"[LSB] loaded model[%d]=%s primitives=%d bounds=%d skinned=%d",
                 index, res->name,
                 static_cast<int>(res->assets.size()),
                 res->bounds_valid ? 1 : 0,
                 res->skinned ? 1 : 0);
        return true;
    }

    void PrepareSlots()
    {
        if (slots_prepared_)
            return;

        const int grid_count = grid_n_ * grid_n_;
        const int total = grid_count + skin_count_;
        const float grid_center = static_cast<float>(grid_n_ - 1) * 0.5f;
        const float skin_row_y = -(static_cast<float>(grid_n_) * kStaticSpacing * 0.5f + 3.0f);

        for (int i = 0; i < total; ++i)
        {
            InstanceSlot *slot = instances_.Create();
            if (!slot)
                continue;

            if (i < grid_count)
            {
                if (i == 0)      slot->model_index = 0;
                else if (i == 1) slot->model_index = 1;
                else if (i == 2) slot->model_index = 2;
                else
                {
                    static const int kBulkModels[3] = { 3, 4, 5 };
                    slot->model_index = kBulkModels[(i - 3) % 3];
                }
                slot->grid_x = i % grid_n_;
                slot->grid_y = i / grid_n_;
                slot->pos_x = (static_cast<float>(slot->grid_x) - grid_center) * kStaticSpacing;
                slot->pos_y = (static_cast<float>(slot->grid_y) - grid_center) * kStaticSpacing;
            }
            else
            {
                slot->model_index = kSkinModelIndex;
                slot->skin_index = i - grid_count;
                slot->pos_x = (static_cast<float>(slot->skin_index)
                               - static_cast<float>(skin_count_ - 1) * 0.5f) * 1.6f;
                slot->pos_y = skin_count_ > 0 ? skin_row_y : 0.0f;
            }
        }
        slots_prepared_ = true;
    }

    bool ActivateSlot(int index)
    {
        if (index < 0 || index >= instances_.GetCount())
            return false;

        InstanceSlot *slot = instances_[index];
        if (!slot || slot->active)
            return true;
        if (slot->model_index < 0 || slot->model_index >= model_resources_.GetCount())
            return false;

        ModelResource *res = model_resources_[slot->model_index];
        if (!res || !res->loaded)
            return false;

        StaticMeshModelInstance::Options options;
        options.mobility = res->skinned ? hgl::ecs::Mobility::Movable : hgl::ecs::Mobility::Static;
        options.material_rows = res->materials.bindings.data();
        options.material_row_count = static_cast<uint32_t>(res->materials.bindings.size());
        options.rows_by_material_index = true;

        if (!slot->instance.Instantiate(ecs_context, res->assets, res->nodes,
                                        res->root_nodes, options))
        {
            GLogError(u8"LargeSceneBaseline: 实例 %d 模板构建失败（model=%s）", index, res->name);
            return false;
        }

        hgl::ecs::TransformAccessor xform =
            ecs_context->Spatial().GetTransform(slot->instance.GetRootTransform());
        if (!xform.IsValid())
        {
            GLogError(u8"LargeSceneBaseline: 实例 %d 根变换无效", index);
            slot->instance.Release();
            return false;
        }
        xform.SetLocalPosition(glm::vec3(slot->pos_x, slot->pos_y, 0.0f));

        if (res->skinned)
        {
            Entity *root = ecs_context->GetEntity(slot->instance.GetRootEntity());
            if (!root)
                return false;

            SkeletonAnimationComponent *anim = root->AddComponent<SkeletonAnimationComponent>();
            AnsiString err;
            if (!anim || !anim->InitializeFromAssetURIs(res->skeleton_uri, res->anim_uri, &err))
            {
                GLogError(u8"LargeSceneBaseline: 实例 %d 骨架/动画初始化失败: %s", index, err.c_str());
                slot->instance.Release();
                return false;
            }
            anim->playing = true;
            anim->current_time = static_cast<float>(slot->skin_index % 8) * 0.125f * anim->clip_duration;
        }

        slot->active = true;
        slot->created_once = true;
        return true;
    }

    bool AllSlotsReady() const
    {
        if (!slots_prepared_ || instances_.GetCount() != grid_n_ * grid_n_ + skin_count_)
            return false;
        if (rebuild_head_ < rebuild_queue_.GetCount())
            return false;
        for (int i = 0; i < instances_.GetCount(); ++i)
        {
            const InstanceSlot *slot = instances_[i];
            if (!slot || !slot->created_once || !slot->active)
                return false;
        }
        return true;
    }

    void LogStats(const char *tag)
    {
        auto *graphics = GetGraphicsContext();
        auto *registry = graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        auto *geo_registry = graphics ? graphics->GetGeometryAssetRegistry() : nullptr;
        auto *tex_manager = graphics ? graphics->GetTextureManager() : nullptr;
        const auto gpu_cull = ecs_context ? ecs_context->GetSystem<GPUCullSystem>() : nullptr;

        int active = 0;
        int created = 0;
        for (int i = 0; i < instances_.GetCount(); ++i)
        {
            const InstanceSlot *slot = instances_[i];
            if (!slot) continue;
            if (slot->created_once) ++created;
            if (slot->active) ++active;
        }

        const uint32_t templates = registry ? registry->GetActiveCount(GlobalSSBOType::ModelTemplatePool) : 0;
        const uint32_t parts = registry ? registry->GetActiveCount(GlobalSSBOType::ModelPartPool) : 0;
        const uint32_t bones = registry ? registry->GetActiveCount(GlobalSSBOType::BoneMatrixPool) : 0;
        const int geometry = geo_registry ? geo_registry->GetResidentCount() : 0;
        const int textures = tex_manager ? tex_manager->GetTextureAssetCount() : 0;
        const uint32_t batches = gpu_cull ? gpu_cull->GetBatchCount() : 0;
        const int pending = rebuild_queue_.GetCount() - rebuild_head_;

        GLogInfo(u8"[LSB] %s frame=%u ready_frame=%u active=%d/%d created=%d pending=%d templates=%u parts=%u bones=%u geometry=%d textures=%d batches=%u churn=%u",
                 tag, GetCurrentFrame(), ready_frame_, active,
                 grid_n_ * grid_n_ + skin_count_, created, pending,
                 templates, parts, bones, geometry, textures, batches, churn_events_);
    }

    void CheckReadyAndLog()
    {
        if (ready_logged_ || !AllSlotsReady())
            return;
        ready_logged_ = true;
        ready_frame_ = GetCurrentFrame();
        GLogInfo(u8"[LSB] ready frame=%u mode=%s grid=%d skin=%d",
                 ready_frame_, sync_mode_ ? "sync" : "staged", grid_n_, skin_count_);
        LogStats("ready");
    }

    void ProcessStagedWork()
    {
        if (sync_mode_ || failed_)
            return;

        for (int n = 0; n < kStagedResourcesPerFrame; ++n)
        {
            if (load_cursor_ >= model_resources_.GetCount())
                break;
            if (!LoadModelResource(load_cursor_))
            {
                failed_ = true;
                return;
            }
            ++load_cursor_;
        }
        if (load_cursor_ < model_resources_.GetCount())
            return;

        PrepareSlots();

        int created = 0;
        for (int i = 0; i < instances_.GetCount() && created < kStagedInstancesPerFrame; ++i)
        {
            InstanceSlot *slot = instances_[i];
            if (!slot || slot->created_once)
                continue;
            if (!ActivateSlot(i))
            {
                failed_ = true;
                return;
            }
            ++created;
        }

        int rebuilt = 0;
        while (rebuild_head_ < rebuild_queue_.GetCount() && rebuilt < kStagedRebuildsPerFrame)
        {
            const int32_t index = rebuild_queue_[rebuild_head_++];
            if (index >= 0 && index < instances_.GetCount() && !instances_[index]->active)
            {
                if (!ActivateSlot(index))
                {
                    failed_ = true;
                    return;
                }
                ++rebuilt;
            }
        }
        if (rebuild_head_ >= rebuild_queue_.GetCount())
        {
            rebuild_queue_.Clear();
            rebuild_head_ = 0;
        }
    }

    void RunChurnBatch()
    {
        const int total = instances_.GetCount();
        if (total <= 0)
            return;

        int batch = (total + 7) / 8;
        if (batch < 1) batch = 1;
        if (batch > total) batch = total;

        for (int k = 0; k < batch; ++k)
        {
            const int index = (churn_cursor_ + k) % total;
            InstanceSlot *slot = instances_[index];
            if (!slot)
                continue;
            if (slot->active)
            {
                if (!slot->instance.Release())
                {
                    GLogError(u8"LargeSceneBaseline: 实例 %d 释放失败", index);
                    failed_ = true;
                    return;
                }
                slot->active = false;
            }
            if (sync_mode_)
            {
                if (!ActivateSlot(index))
                {
                    failed_ = true;
                    return;
                }
            }
            else
            {
                rebuild_queue_.Add(static_cast<int32_t>(index));
            }
        }
        churn_cursor_ = (churn_cursor_ + batch) % total;
        last_churn_frame_ = static_cast<int>(GetCurrentFrame());
        ++churn_events_;
        GLogInfo(u8"[LSB] churn event=%u frame=%u batch=%d mode=%s pending=%d",
                 churn_events_, GetCurrentFrame(), batch,
                 sync_mode_ ? "sync" : "staged",
                 rebuild_queue_.GetCount() - rebuild_head_);
    }

public:
    bool OnInit() override
    {
        SetClearColor(Color4f(0.08f, 0.09f, 0.11f, 1.0f));

        grid_n_ = ReadEnvInt("LSB_GRID", 10, 1, 32);
        skin_count_ = ReadEnvInt("LSB_SKIN_COUNT", 8, 0, 64);
        sync_mode_ = ulre_example::ExampleEnvFlagIsOn("LSB_SYNC");
        churn_enabled_ = ulre_example::ExampleEnvFlagIsOn("LSB_CHURN");

        geometry_vertex_format = CreateGeometryVertexFormat();
        if (geometry_vertex_format.GetCount() == 0)
        {
            GLogError(u8"LargeSceneBaseline: 顶点格式创建失败");
            return false;
        }

        ecs_context = GetECSContext();
        if (!ecs_context)
        {
            GLogError(u8"LargeSceneBaseline: 无 ECSContext");
            return false;
        }

        for (int i = 0; i < kModelCount; ++i)
        {
            ModelResource *res = model_resources_.Create();
            if (!res)
                return false;
            res->name = kModelNames[i];
            res->uri = kModelURIs[i];
            res->skinned = (i == kSkinModelIndex);
        }

        if (skin_count_ > 0 && !ecs_context->RegisterSystem<SkeletalAnimationSystem>())
        {
            if (!ecs_context->GetSystem<SkeletalAnimationSystem>())
            {
                GLogError(u8"LargeSceneBaseline: SkeletalAnimationSystem 注册失败");
                return false;
            }
        }

        if (!InitCamera()) return false;
        if (!InitEnvironmentControl()) return false;

        const auto gpu_cull = ecs_context->GetSystem<GPUCullSystem>();
        if (!gpu_cull)
        {
            GLogError(u8"LargeSceneBaseline: GPUCullSystem 未注册");
            return false;
        }

        GLogInfo(u8"[LSB] init grid=%d skin=%d mode=%s churn=%d frames=%u",
                 grid_n_, skin_count_, sync_mode_ ? "sync" : "staged",
                 churn_enabled_ ? 1 : 0, example_perf_frames);

        LogSummaryPrebudget();

        if (sync_mode_)
        {
            for (int i = 0; i < model_resources_.GetCount(); ++i)
            {
                if (!LoadModelResource(i))
                    return false;
            }
            PrepareSlots();
            for (int i = 0; i < instances_.GetCount(); ++i)
            {
                if (!ActivateSlot(i))
                    return false;
            }
            ready_logged_ = true;
            ready_frame_ = 0;
            GLogInfo(u8"[LSB] ready frame=0 mode=sync grid=%d skin=%d", grid_n_, skin_count_);
            LogStats("ready");
        }
        return true;
    }

    void OnPreTick(double delta_time) override
    {
        (void)delta_time;
        if (failed_)
            return;

        if (!sync_mode_)
            ProcessStagedWork();

        if (churn_enabled_ && ready_logged_ && !failed_
            && GetCurrentFrame() > 0
            && (GetCurrentFrame() % kChurnInterval) == 0
            && last_churn_frame_ != static_cast<int>(GetCurrentFrame())
            && (sync_mode_ || rebuild_head_ >= rebuild_queue_.GetCount()))
        {
            RunChurnBatch();
        }
    }

    void OnTick(double delta_time) override
    {
        (void)delta_time;
        if (failed_)
        {
            RequestExit(-2);
            return;
        }
        CheckReadyAndLog();
        if (example_perf_frames > 0 && GetCurrentFrame() == example_perf_frames)
            LogStats("final");
    }

    bool ReleaseOwnedTrees(AnsiString &io_reason) override
    {
        (void)io_reason;
        LogStats("release");
        for (int i = 0; i < instances_.GetCount(); ++i)
        {
            InstanceSlot *slot = instances_[i];
            if (slot && slot->active)
            {
                slot->instance.Release();
                slot->active = false;
            }
        }
        rebuild_queue_.Clear();
        rebuild_head_ = 0;
        return true;
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<LargeSceneBaselineApp>(
        OS_TEXT("Large Scene Baseline - AssetPipeline"), argc, argv, 1280, 720);
}

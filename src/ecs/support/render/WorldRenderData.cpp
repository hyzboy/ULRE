#include <hgl/ecs/support/render/WorldRenderData.h>
#include <hgl/ecs/support/render/WorldRenderEnvironment.h>
#include <hgl/ecs/support/render/WorldRenderRunner.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/support/storage/InstanceCustomDataRowTable.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/ssbo/InstanceCustomData.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <stdlib.h>
#include <cmath>



namespace hgl::ecs
{
    WorldRenderData::WorldRenderData(WorldRenderEnvironment *env, WorldRenderRunner *runner,
                                     const AnsiString &name, const void *identity)
        : environment(env)
        , render_runner(runner)
        , world_name(name)
        , world_identity(identity)
        , material_variant_table(new MaterialVariantTable())
        , material_runtime_table(new MaterialRuntimeTable())
        , material_authoring_side_table(new MaterialAuthoringSideTable())
        , material_runtime_pipeline_table(new MaterialRuntimePipelineTable())
        , model_template_material_table(new ModelTemplateMaterialTable())
        , instance_custom_data_row_table(new InstanceCustomDataRowTable())
        , camera_info_storage(std::make_shared<CameraInfoStorage>())
    {
        material_runtime_table->SetWorldRenderData(this);
        material_authoring_side_table->SetWorldRenderData(this);
        model_template_material_table->SetWorldRenderData(this);
    }

    WorldRenderData::~WorldRenderData()
    {
        if (!Clear())
        {
            MLogFatalF(ECSRender,"WorldRenderData: destruction after unsuccessful clear");
            ::abort();
        }
    }

    bool WorldRenderData::InitializeDeviceResources(::hgl::render::vulkan::Device *device, const AnsiString &world_name)
    {
        if (camera_info_storage && !camera_info_storage->IsReady())
        {
            if (!camera_info_storage->Create(device, world_name.c_str()))
            {
                MLogErrorF(ECSRender,"[WorldRenderData] 世界相机行存储（CameraInfoStorage）创建失败");
                return false;
            }
        }
        return true;
    }

    bool WorldRenderData::Clear()
    {
        if (model_template_material_table && !model_template_material_table->Clear())
            return false;

        material_binding_adapter.ClearAll();

        if (material_runtime_pipeline_table)
            material_runtime_pipeline_table->ClearAll();

        if (material_variant_table)
        {
            auto *graphics = GetGraphicsContext();
            auto *material_manager = graphics ? graphics->GetMaterialManager() : nullptr;
            material_variant_table->ReleaseAllPrograms(material_manager);
            material_variant_table->Clear();
        }

        // 自定义数据行：逐条交回注册表域（带提交凭据 ⇒ 排有限阈值，等已证明完成水位放行；
        // 凭据为 0 ⇒ 退化成 `Release()` 的永久 pin，由关闭期静默收敛）。表本身不会失败，
        // 也不该让「行没还掉」把世界清理判成 Blocked——归还语义由租约自身兜底。
        if (instance_custom_data_row_table)
            instance_custom_data_row_table->ClearAll(EditGlobalSSBORegistry(), GetGraphicsSubmitSerial());

        if (camera_info_storage)
            camera_info_storage->Reset();

        fallback_camera = nullptr;
        return true;
    }

    void WorldRenderData::DestroyEntityData(EntityID id)
    {
        if (material_runtime_table)
            material_runtime_table->DestroySlot(id);

        if (material_runtime_pipeline_table)
            material_runtime_pipeline_table->Clear(id);
        material_binding_adapter.Clear(id);
        if (material_authoring_side_table)
            material_authoring_side_table->Remove(id);

        // 自定义数据行的唯一归还点（rh7-custom-retire）：退休阈值取主图形队列成功提交序号，
        // 不用帧计数。此刻在飞的帧仍可能读这一行，因此只排期不回收；无凭据（序号 0）时
        // 按 pin 交回，等关闭期已证明静默。实体没有行时是空操作。
        if (instance_custom_data_row_table)
            instance_custom_data_row_table->Retire(EditGlobalSSBORegistry(), id, GetGraphicsSubmitSerial());
    }

    scene::GlobalSSBOBufferRegistry *WorldRenderData::EditGlobalSSBORegistry()
    {
        auto *graphics = GetGraphicsContext();
        return graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
    }

    uint32_t WorldRenderData::AcquireEntityCustomDataRow(EntityID id)
    {
        return instance_custom_data_row_table
            ? instance_custom_data_row_table->Acquire(EditGlobalSSBORegistry(), id)
            : scene::ssbo::kInstanceCustomDataNone;
    }

    // 非 const：核心 HGLAutoDelete 只提供非 const 的 operator->/operator*，
    // 没有 const 访问器；不改公共智能指针，也不为此 const_cast。
    uint32_t WorldRenderData::EntityCustomDataRow(EntityID id)
    {
        return instance_custom_data_row_table
            ? instance_custom_data_row_table->PublishedRowOf(EditGlobalSSBORegistry(), id)
            : scene::ssbo::kInstanceCustomDataNone;
    }

    uint32_t WorldRenderData::SharedEntityCustomDataRow(EntityID id)
    {
        return instance_custom_data_row_table
            ? instance_custom_data_row_table->SharedRowOf(id)
            : scene::ssbo::kInstanceCustomDataNone;
    }

    uint32_t WorldRenderData::PrivateEntityCustomDataRow(EntityID id)
    {
        return instance_custom_data_row_table
            ? instance_custom_data_row_table->PrivateRowOf(id)
            : scene::ssbo::kInstanceCustomDataNone;
    }

    int WorldRenderData::GetCustomDataRowOwnedCount()
    {
        return instance_custom_data_row_table ? instance_custom_data_row_table->GetOwnedCount() : 0;
    }

    bool WorldRenderData::SetEntityCustomColor(EntityID id, const math::Vector4f &color)
    {
        return instance_custom_data_row_table
            && instance_custom_data_row_table->SetSharedColor(
                   EditGlobalSSBORegistry(), id, color, GetGraphicsSubmitSerial());
    }

    bool WorldRenderData::ClearEntityCustomColor(EntityID id)
    {
        return instance_custom_data_row_table
            && instance_custom_data_row_table->ClearSharedRow(
                   EditGlobalSSBORegistry(), id, GetGraphicsSubmitSerial());
    }

    bool WorldRenderData::SetEntityCrossfadeAlpha(const EntityID id,
                                                  const float model_coverage,
                                                  const uint32_t fallback_color_row)
    {
        if (!instance_custom_data_row_table || !id.IsValid())
            return false;

        const uint64_t submit_serial = GetGraphicsSubmitSerial();
        scene::GlobalSSBOBufferRegistry *registry = EditGlobalSSBORegistry();

        if (!std::isfinite(model_coverage))
        {
            (void)instance_custom_data_row_table->ClearPrivateRow(registry, id, submit_serial);
            return false;
        }

        const float clamped = model_coverage < 0.0f ? 0.0f
                            : (model_coverage > 1.0f ? 1.0f : model_coverage);

        if (clamped >= 0.9999f)
            return instance_custom_data_row_table->ClearPrivateRow(registry, id, submit_serial);

        if (!registry)
            return false;

        uint32_t base_row = instance_custom_data_row_table->SharedRowOf(id);
        if (base_row == scene::ssbo::kInstanceCustomDataNone)
            base_row = fallback_color_row;

        math::Vector4f base_color(1.0f, 1.0f, 1.0f, 1.0f);
        if (base_row != scene::ssbo::kInstanceCustomDataNone)
        {
            scene::ssbo::InstanceCustomData base_data;
            if (!registry->ReadCustomDataRow(base_row, base_data))
            {
                (void)instance_custom_data_row_table->ClearPrivateRow(registry, id, submit_serial);
                return false;
            }
            base_color = base_data.custom_color;
        }

        return instance_custom_data_row_table->SetPrivateCrossfade(
                   registry, id, base_color, clamped, submit_serial);
    }

    uint32_t WorldRenderData::AcquireSharedCustomColor(const math::Vector4f &color)
    {
        return instance_custom_data_row_table
            ? instance_custom_data_row_table->AcquireSharedColor(
                  EditGlobalSSBORegistry(), color, GetGraphicsSubmitSerial())
            : scene::ssbo::kInstanceCustomDataNone;
    }

    bool WorldRenderData::UpdateSharedCustomColor(const uint32_t row, const math::Vector4f &color)
    {
        return instance_custom_data_row_table
            && instance_custom_data_row_table->UpdateSharedColor(
                   EditGlobalSSBORegistry(), row, color);
    }

    bool WorldRenderData::ReleaseSharedCustomColor(const uint32_t row)
    {
        return instance_custom_data_row_table
            && instance_custom_data_row_table->ReleaseSharedColor(
                   EditGlobalSSBORegistry(), row, GetGraphicsSubmitSerial());
    }

    int WorldRenderData::GetSharedCustomColorCount()
    {
        return instance_custom_data_row_table ? instance_custom_data_row_table->GetSharedColorCount() : 0;
    }

    MaterialRuntimeSlot &WorldRenderData::GetOrCreateMaterialRuntimeSlot(EntityID owner)
    {
        return material_runtime_table->GetOrCreateSlot(owner);
    }

    MaterialRuntimeSlot *WorldRenderData::GetMaterialRuntimeSlot(EntityID owner)
    {
        return material_runtime_table ? material_runtime_table->GetSlot(owner) : nullptr;
    }

    MaterialData *WorldRenderData::GetMaterialData(EntityID owner)
    {
        return material_authoring_side_table ? material_authoring_side_table->Find(owner) : nullptr;
    }

    const MaterialData *WorldRenderData::GetMaterialData(EntityID owner) const
    {
        const MaterialAuthoringSideTable *table = material_authoring_side_table;
        return table ? table->Find(owner) : nullptr;
    }

    MaterialData *WorldRenderData::GetMaterialData(Entity *owner)
    {
        return owner ? GetMaterialData(owner->GetEntityID()) : nullptr;
    }

    const MaterialData *WorldRenderData::GetMaterialData(const Entity *owner) const
    {
        return owner ? GetMaterialData(owner->GetEntityID()) : nullptr;
    }

    MaterialData *WorldRenderData::GetOrCreateMaterialData(EntityID owner)
    {
        return material_authoring_side_table ? material_authoring_side_table->GetOrCreate(owner) : nullptr;
    }

    MaterialData *WorldRenderData::GetOrCreateMaterialData(Entity *owner)
    {
        return owner ? GetOrCreateMaterialData(owner->GetEntityID()) : nullptr;
    }

    void WorldRenderData::InvalidateEntityRuntimePipeline(EntityID owner)
    {
        if (material_runtime_pipeline_table)
            material_runtime_pipeline_table->Clear(owner);

        NotifyPipelineInvalidated();
    }

    void WorldRenderData::InvalidateMaterialAuthoring(EntityID owner)
    {
        if (material_runtime_pipeline_table && owner.IsValid())
            material_runtime_pipeline_table->Clear(owner);

        NotifyPipelineInvalidated();
    }

    void WorldRenderData::NotifyPipelineInvalidated() const
    {
        if (!render_runner)
            return;

        render_runner->GetMainFrameTopology().MarkTopology(TopologyChange::MaterialBinding);
        render_runner->MarkSceneStructureDirty();
    }

    void WorldRenderData::NotifyModelTemplateChanged() const
    {
        if (!render_runner)
            return;

        render_runner->InvalidateCullHistory();
        render_runner->GetMainFrameTopology().MarkTopology(TopologyChange::ModelTemplate);
        render_runner->MarkSceneStructureDirty();
    }

    scene::GraphicsContext *WorldRenderData::GetGraphicsContext()
    {
        return environment ? environment->GetGraphicsContext() : nullptr;
    }

    ::hgl::render::vulkan::IRenderTarget *WorldRenderData::GetRenderTarget()
    {
        return environment ? environment->GetRenderTarget() : nullptr;
    }

    scene::TextureManager *WorldRenderData::GetTextureManager()
    {
        auto *graphics = GetGraphicsContext();
        return graphics ? graphics->GetTextureManager() : nullptr;
    }

    uint64_t WorldRenderData::GetRenderSubmissionSerial() const
    {
        return render_runner ? render_runner->GetRenderSubmissionSerial() : 0;
    }

    bool WorldRenderData::IsGPUQuiescent() const
    {
        return !environment || environment->IsGPUQuiescent();
    }

    uint64_t WorldRenderData::GetGraphicsSubmitSerial() const
    {
        return environment ? environment->GetGraphicsSubmitSerial() : 0u;
    }

    uint64_t WorldRenderData::GetProvenCompletedSerial() const
    {
        return environment ? environment->GetProvenCompletedSerial() : 0u;
    }

    uint32_t WorldRenderData::CollectRetiredSSBORowPools(const uint32_t max_rows)
    {
        auto *graphics = GetGraphicsContext();
        if (!graphics)
            return 0u;

        // 注意取的是 GlobalSSBO 注册表（内容行池所在），不是纹理配置行池的 SSBOBufferRegistry。
        auto *registry = graphics->GetGlobalSSBOBufferRegistry();
        if (!registry)
            return 0u;

        // 只认已证明完成水位：0 ⇒ 没有凭据，一列都不收；有限水位 ⇒ 只放行阈值更小的行，
        // `Release()` 的永久 pin（UINT64_MAX）天然落选，仍由关闭期收敛路径处理。
        const uint64_t watermark = GetProvenCompletedSerial();
        if (0ull == watermark)
            return 0u;

        return registry->CollectRetiredRowPools(watermark, max_rows);
    }

    CameraComponent *WorldRenderData::GetCamera(const uint32_t slot) const
    {
        return camera_info_storage ? camera_info_storage->GetSlotOwner(slot) : nullptr;
    }

    CameraComponent *WorldRenderData::GetDefaultCamera() const
    {
        return GetCamera(CameraInfoStorage::kDefaultCameraSlot);
    }

    bool WorldRenderData::SetDefaultCamera(const std::shared_ptr<CameraComponent> &camera)
    {
        if (!camera_info_storage)
            return false;

        return camera_info_storage->BindCameraSlot(CameraInfoStorage::kDefaultCameraSlot, camera);
    }

    uint32_t WorldRenderData::GetCameraSlot(const CameraComponent *camera) const
    {
        if (!camera || !camera_info_storage)
            return CameraComponent::kInvalidSlot;

        return camera_info_storage->FindSlot(camera);
    }

    bool WorldRenderData::EnsureCameraSlot(CameraComponent *camera, const bool is_default)
    {
        if (!camera || !camera_info_storage)
            return false;

        auto owner = std::static_pointer_cast<CameraComponent>(camera->weak_from_this().lock());
        if (!owner)
        {
            MLogErrorF(ECSRender,"[WorldRenderData] 相机 \"{}\" 没有 shared_ptr 宿主，无法认领相机槽（槽账目按宿主弱引用计占用期）", camera->GetName().c_str());
            return false;
        }

        if (is_default)
        {
            const uint32_t old_slot = camera_info_storage->FindSlot(camera);
            if (old_slot != CameraInfoStorage::INVALID_SLOT
             && old_slot != CameraInfoStorage::kDefaultCameraSlot)
                camera_info_storage->ReleaseCameraSlot(old_slot);

            if (!SetDefaultCamera(owner))
                return false;

            camera->world_owner = world_identity;
            return true;
        }

        if (camera_info_storage->FindSlot(camera) != CameraInfoStorage::INVALID_SLOT)
            return true;

        if (!camera_info_storage->IsReady())
            return false;

        const uint32_t slot = camera_info_storage->AcquireCameraSlot(owner);

        if (slot == CameraInfoStorage::INVALID_SLOT)
        {
            MLogErrorF(ECSRender,"[WorldRenderData] 世界相机槽耗尽（上限 {}）：相机 \"{}\" 未拿到槽，本帧不会发布它的相机行——检查是否有相机未归还",
                      CameraInfoStorage::kSlotCapacity, camera->GetName().c_str());
            return false;
        }

        camera->world_owner = world_identity;
        return true;
    }

    bool WorldRenderData::ReleaseCameraSlot(const CameraComponent *camera)
    {
        if (!camera_info_storage || !camera)
            return false;

        return camera_info_storage->ReleaseCameraSlot(camera);
    }

    CameraComponent *WorldRenderData::EnsureFallbackCamera()
    {
        if (fallback_camera)
        {
            SetDefaultCamera(fallback_camera);
            return fallback_camera.get();
        }

        auto camera = std::make_shared<CameraComponent>("WorldFallbackCamera");
        camera->position       = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->target         = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->is_main_camera = false;
        camera->matrix_dirty   = true;
        camera->world_owner    = world_identity;

        fallback_camera = camera;
        SetDefaultCamera(camera);

        MLogInfoF(ECSRender,"[ECS] {}: 世界内没有相机 ⇒ 在 (0,0,0) 生成常驻 fallback 相机（占 0 号槽）",
                 world_name.c_str());

        return fallback_camera.get();
    }

    bool WorldRenderData::IsFallbackCamera(const CameraComponent *camera) const
    {
        return camera != nullptr && camera == fallback_camera.get();
    }
}

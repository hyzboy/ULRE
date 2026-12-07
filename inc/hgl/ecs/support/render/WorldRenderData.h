#pragma once

#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/ecs/support/storage/LightRowTable.h>
#include <hgl/graph/ubo/ShadowInfo.h>
#include <hgl/ecs/support/material/MaterialVariantTable.h>
#include <hgl/ecs/support/material/MaterialRuntimeTable.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include <hgl/ecs/support/storage/CameraInfoStorage.h>
#include <hgl/ecs/components/CameraComponent.h>

namespace hgl::graph
{
    class VulkanDevice;
    class GraphicsContext;
    class IRenderTarget;
    class TextureManager;
}

namespace hgl::ecs
{
    class WorldRenderEnvironment;
    class WorldRenderRunner;

    /**
     * WorldRenderData
     *
     * 聚合世界私有的 CPU 渲染数据表与元数据：
     * - 光源行表 (LightRowTable)
     * - 阴影参数 (ShadowInfo)
     * - 材质变体表 (MaterialVariantTable)
     * - 材质运行期表 (MaterialRuntimeTable)
     * - 材质重类型授权数据旁表 (MaterialAuthoringSideTable)
     * - 运行期管线缓存表 (MaterialRuntimePipelineTable)
     * - 模板材质表 (ModelTemplateMaterialTable)
     * - 世界相机行存储 (CameraInfoStorage) 与常驻 Fallback 相机
     */
    class WorldRenderData
    {
    private:
        WorldRenderEnvironment *environment = nullptr;
        WorldRenderRunner *render_runner = nullptr;
        AnsiString world_name;
        const void *world_identity = nullptr;

        /// 光源行表（LightRow，世界私有；行 0 = 主方向光）
        LightRowTable light_row_table;

        /// 影子数据的 CPU 权威（世界私有）
        graph::ShadowInfo shadow_info;

        /// 材质变体表
        AutoDelete<MaterialVariantTable> material_variant_table;

        /// 材质运行期表
        AutoDelete<MaterialRuntimeTable> material_runtime_table;

        /// 材质重类型授权数据旁表
        AutoDelete<MaterialAuthoringSideTable> material_authoring_side_table;

        /// 运行期管线缓存表
        AutoDelete<MaterialRuntimePipelineTable> material_runtime_pipeline_table;

        /// 模板材质表
        AutoDelete<ModelTemplateMaterialTable> model_template_material_table;

        /// 相机表（世界级资源）
        std::shared_ptr<CameraInfoStorage> camera_info_storage;

        /// 常驻 fallback 相机
        std::shared_ptr<CameraComponent> fallback_camera;

    public:
        explicit WorldRenderData(WorldRenderEnvironment *environment = nullptr,
                                 WorldRenderRunner *render_runner = nullptr,
                                 const AnsiString &world_name = "World",
                                 const void *world_identity = nullptr);
        ~WorldRenderData();

        WorldRenderData(const WorldRenderData &) = delete;
        WorldRenderData &operator=(const WorldRenderData &) = delete;

        bool InitializeDeviceResources(graph::VulkanDevice *device, const AnsiString &world_name);

        bool Clear();
        void DestroyEntityData(EntityID id);

        // ── 光源行表 ──
        LightRowTable &Lights() { return light_row_table; }
        const LightRowTable &Lights() const { return light_row_table; }

        // ── 阴影信息 ──
        graph::ShadowInfo *EditShadow() { return &shadow_info; }
        graph::ShadowInfo &Shadow() { return shadow_info; }
        const graph::ShadowInfo &Shadow() const { return shadow_info; }
        void SetShadow(const graph::ShadowInfo &info) { shadow_info = info; }

        // ── 材质表访问器 ──
        MaterialVariantTable *Variants() { return material_variant_table; }
        const MaterialVariantTable *Variants() const { return material_variant_table; }

        MaterialRuntimePipelineTable &GetMaterialRuntimePipelineTable() { return *material_runtime_pipeline_table; }
        const MaterialRuntimePipelineTable &GetMaterialRuntimePipelineTable() const { return *material_runtime_pipeline_table; }

        MaterialAuthoringSideTable *AuthoringMaterials() { return material_authoring_side_table; }
        const MaterialAuthoringSideTable *AuthoringMaterials() const { return material_authoring_side_table; }

        MaterialRuntimeTable *RuntimeMaterials() { return material_runtime_table; }
        const MaterialRuntimeTable *RuntimeMaterials() const { return material_runtime_table; }

        ModelTemplateMaterialTable *TemplateMaterials() { return model_template_material_table; }
        const ModelTemplateMaterialTable *TemplateMaterials() const { return model_template_material_table; }

        // ── 材质数据及运行期槽 ──
        MaterialRuntimeSlot &GetOrCreateMaterialRuntimeSlot(EntityID owner);
        MaterialRuntimeSlot *GetMaterialRuntimeSlot(EntityID owner);

        MaterialData *GetMaterialData(EntityID owner);
        const MaterialData *GetMaterialData(EntityID owner) const;
        MaterialData *GetMaterialData(Entity *owner);
        const MaterialData *GetMaterialData(const Entity *owner) const;
        MaterialData *GetOrCreateMaterialData(EntityID owner);
        MaterialData *GetOrCreateMaterialData(Entity *owner);

        void InvalidateEntityRuntimePipeline(EntityID owner);
        void NotifyPipelineInvalidated() const;
        void NotifyModelTemplateChanged() const;

        graph::GraphicsContext *GetGraphicsContext();
        graph::IRenderTarget *GetRenderTarget();
        graph::TextureManager *GetTextureManager();
        uint64_t GetRenderSubmissionSerial() const;
        bool IsGPUQuiescent() const;
        /// R3-G：行退休/回收完成凭据时钟（主图形队列成功提交数；见 WorldRenderEnvironment）。
        /// 与 GetRenderSubmissionSerial()（帧计数，未提交帧也推进）不同口径，禁止混用。
        uint64_t GetGraphicsSubmitSerial() const;
        /// R5-c：已证明完成水位线（口径同 `WorldRenderEnvironment::GetProvenCompletedSerial`）。
        /// 有界退休的回收泵只认它；0 = 没有凭据（此时不得回收任何延迟行）。
        uint64_t GetProvenCompletedSerial() const;
        const void *GetWorldIdentity() const { return world_identity; }

        /**
         * 每帧有界收割全局 SSBO 内容行池的延迟退休（rh7-material-data-retire）。
         *
         * 覆盖 `GlobalSSBOBufferRegistry` 域内的**全部**内容行池（材质数据块行，以及模板/几何
         * 走注册表域排期的有限 pin），不区分调用方；因此不只是材质数据的泵，命名按域取。
         *
         * 只认 `GetProvenCompletedSerial()`（已证明完成水位），不认帧计数、不认提交序号：
         * - 水位为 0 ⇒ 没有任何回收凭据，一列都不收（fail-closed）；
         * - 有限阈值永远 `< UINT64_MAX`，因此 `Release()` 留下的永久 pin 行**不会**被本泵回收
         *   （那是关闭期已证明静默 + 退休闸门的职责，见 `GraphicsContext` 的收敛路径）；
         * - 本泵与闸门是否开闸无关，这正是有界退休能在运行期真正回收的原因。
         *
         * 归属 ecs 层：退休时钟只在 `WorldRenderData` 可得；由 `RenderCollectSystem::Update`
         * 每帧驱动，口径同 `MaterialRuntimeTable::CollectRetiredTextureConfigurations`。
         * 不接进 `WorldRenderRunner`（该处有源码钉禁止收割行池）。
         *
         * @param max_rows 单帧回收行数上限，防一帧内大量归还造成抖动；默认不限。
         * @return 本帧实际回收（转为可复用）的行数；无注册表/无池时为 0。
         */
        uint32_t CollectRetiredSSBORowPools(uint32_t max_rows = UINT32_MAX);

        // owner 域限制：注册表域排期的行以 `retire_gate` 为 owner（见 `ActiveRowPool` 的
        // PendingRelease.owner），只有同 owner 的收割能放行。以世界身份为 owner 排期的行
        // （模板域 `RetireModelTemplate`）由 `ModelTemplateMaterialTable` 自己收，本泵不收。

        // ── 相机管理 ──
        CameraInfoStorage *CameraRows() { return camera_info_storage.get(); }
        const CameraInfoStorage *CameraRows() const { return camera_info_storage.get(); }
        std::weak_ptr<CameraInfoStorage> GetCameraInfoStorageWeak() const { return camera_info_storage; }

        CameraComponent *GetCamera(uint32_t slot) const;
        CameraComponent *GetDefaultCamera() const;
        bool SetDefaultCamera(const std::shared_ptr<CameraComponent> &camera);
        uint32_t GetCameraSlot(const CameraComponent *camera) const;

        bool EnsureCameraSlot(CameraComponent *camera, bool is_default = false);
        bool ReleaseCameraSlot(const CameraComponent *camera);

        CameraComponent *EnsureFallbackCamera();
        bool IsFallbackCamera(const CameraComponent *camera) const;
        CameraComponent *GetFallbackCamera() const { return fallback_camera.get(); }
    };
}

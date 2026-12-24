#pragma once

#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/ecs/support/storage/LightRowTable.h>
#include <hgl/scene/ubo/ShadowInfo.h>
#include <hgl/ecs/support/material/MaterialVariantTable.h>
#include <hgl/ecs/support/material/MaterialRuntimeTable.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include <hgl/ecs/support/render/MaterialBindingAdapter.h>
#include <hgl/ecs/support/storage/CameraInfoStorage.h>
#include <hgl/ecs/support/instance/InstanceWorldPolicy.h>
#include <hgl/ecs/components/CameraComponent.h>
#include <hgl/math/VectorTypes.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class GraphicsContext;
    class TextureManager;
    class GlobalSSBOBufferRegistry;
}


namespace hgl::ecs
{
    class WorldRenderEnvironment;
    class WorldRenderRunner;
    class InstanceCustomDataRowTable;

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
     * - 实体自定义数据行所有权表 (InstanceCustomDataRowTable)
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
        scene::ShadowInfo shadow_info;

        /// 材质变体表
        AutoDelete<MaterialVariantTable> material_variant_table;

        /// 材质运行期表
        AutoDelete<MaterialRuntimeTable> material_runtime_table;

        /// 材质重类型授权数据旁表
        AutoDelete<MaterialAuthoringSideTable> material_authoring_side_table;

        /// 运行期管线缓存表
        AutoDelete<MaterialRuntimePipelineTable> material_runtime_pipeline_table;

        /// 材质内容行 GPU 绑定（授权记录只存声明，绑定归世界执行侧）
        MaterialBindingAdapter material_binding_adapter;

        /// 模板材质表
        AutoDelete<ModelTemplateMaterialTable> model_template_material_table;

        /// 实体 → 全局 SSBO 自定义数据行的所有权表（rh7-custom-retire，世界私有）
        AutoDelete<InstanceCustomDataRowTable> instance_custom_data_row_table;

        /// 相机表（世界级资源）
        std::shared_ptr<CameraInfoStorage> camera_info_storage;

        /// 常驻 fallback 相机
        std::shared_ptr<CameraComponent> fallback_camera;

        /// 世界级实例 HISM / 小物体剔除策略与统计（跨实例管线替换保持）
        InstanceWorldPolicy instance_policy;

    public:
        explicit WorldRenderData(WorldRenderEnvironment *environment = nullptr,
                                 WorldRenderRunner *render_runner = nullptr,
                                 const AnsiString &world_name = "World",
                                 const void *world_identity = nullptr);
        ~WorldRenderData();

        WorldRenderData(const WorldRenderData &) = delete;
        WorldRenderData &operator=(const WorldRenderData &) = delete;

        bool InitializeDeviceResources(::hgl::render::vulkan::Device *device, const AnsiString &world_name);

        bool Clear();
        void DestroyEntityData(EntityID id);

        // ── 光源行表 ──
        LightRowTable &Lights() { return light_row_table; }
        const LightRowTable &Lights() const { return light_row_table; }

        // ── 阴影信息 ──
        scene::ShadowInfo *EditShadow() { return &shadow_info; }
        scene::ShadowInfo &Shadow() { return shadow_info; }
        const scene::ShadowInfo &Shadow() const { return shadow_info; }
        void SetShadow(const scene::ShadowInfo &info) { shadow_info = info; }

        // ── 材质表访问器 ──
        MaterialVariantTable *Variants() { return material_variant_table; }
        const MaterialVariantTable *Variants() const { return material_variant_table; }

        MaterialRuntimePipelineTable &GetMaterialRuntimePipelineTable() { return *material_runtime_pipeline_table; }
        const MaterialRuntimePipelineTable &GetMaterialRuntimePipelineTable() const { return *material_runtime_pipeline_table; }

        MaterialBindingAdapter &MaterialBindings() { return material_binding_adapter; }
        const MaterialBindingAdapter &MaterialBindings() const { return material_binding_adapter; }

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
        /// Invalidate only this entity's cached runtime pipeline, then mark topology.
        void InvalidateMaterialAuthoring(EntityID owner);
        void NotifyPipelineInvalidated() const;
        void NotifyModelTemplateChanged() const;

        scene::GraphicsContext *GetGraphicsContext();
        ::hgl::render::vulkan::IRenderTarget *GetRenderTarget();
        scene::TextureManager *GetTextureManager();
        uint64_t GetRenderSubmissionSerial() const;
        bool IsGPUQuiescent() const;
        /// R3-G：行退休/回收完成凭据时钟（主图形队列成功提交数；见 WorldRenderEnvironment）。
        /// 与 GetRenderSubmissionSerial()（帧计数，未提交帧也推进）不同口径，禁止混用。
        uint64_t GetGraphicsSubmitSerial() const;
        /// R5-c：已证明完成水位线（口径同 `WorldRenderEnvironment::GetProvenCompletedSerial`）。
        /// 有界退休的回收泵只认它；0 = 没有凭据（此时不得回收任何延迟行）。
        uint64_t GetProvenCompletedSerial() const;
        const void *GetWorldIdentity() const { return world_identity; }

        // ── 世界级实例策略 ──
        InstanceWorldPolicy &InstancePolicy() { return instance_policy; }
        const InstanceWorldPolicy &InstancePolicy() const { return instance_policy; }

        // ── 实体自定义数据行（InstanceCustomDataPool，rh7-custom-retire）──

        /**
         * 取得（或复用）实体的全局 SSBO 自定义数据行，行所有权记在本世界的
         * `InstanceCustomDataRowTable`，实体死亡时由 `DestroyEntityData` 退休。
         *
         * 与直接 `AcquireCustomDataRow()` 的区别：后者返回的租约若被丢弃，行就永久 pin 在池里
         * （`Release()` 语义），无人退休；本入口把租约存进表，归还点唯一且带提交凭据。
         *
         * @return 行号（>= 1）；无图形上下文 / 无注册表 / 池满 ⇒ `ssbo::kInstanceCustomDataNone`
         *         （= 0，即引擎缺省值，发布点照旧写 0，GPU 不读表）。
         */
        uint32_t AcquireEntityCustomDataRow(EntityID id);

        /// 实体当前对外发布的 custom data 行号：私有 LOD 组合行活跃时优先它，否则共享基础色行；
        /// 行号必须经注册表证明仍活跃且未挂起回收（陈旧行号返回 0）。发布 `custom_data_index`
        /// 前应以它为准，而不是回读组件里的裸字段。
        /// 注意：非 const —— `AutoDelete` 成员只有非 const 的 `operator->`（核心智能指针无 const 访问器）。
        uint32_t EntityCustomDataRow(EntityID id);

        /// 实体当前共享基础色行（诊断/解析用；未持有 ⇒ 0）。
        uint32_t SharedEntityCustomDataRow(EntityID id);

        /// 实体当前私有淡化组合行（诊断/解析用；未持有 ⇒ 0）。
        uint32_t PrivateEntityCustomDataRow(EntityID id);

        /// 已持有的自定义数据行条目数（诊断用；含共享/私有，未启用时恒 0）。
        int GetCustomDataRowOwnedCount();

        // ── 正式受管自定义色 / 私有淡化组合行（sc-color）──

        /// 写入实体共享基础色（自动取得/复用共享行）。失败保留旧状态（无效输入直接拒绝）。
        bool SetEntityCustomColor(EntityID id, const math::Vector4f &color);

        /// 释放实体共享基础色行；若存在私有淡化行则同步重算为缺省白色底。
        bool ClearEntityCustomColor(EntityID id);

        /**
         * 写入模型侧 LOD 淡化覆盖度（0..1）：私有组合行保留基础色 RGB，只合成
         * `alpha = 基础色.a × coverage`，共享行不被修改。覆盖度 >= 0.9999 时结束淡化并
         * 退休私有行。基础色优先取实体共享基础色行，否则取 fallback_color_row（如组件
         * 引用的共享色行）；陈旧引用校验失败时清除私有行并返回 false。
         */
        bool SetEntityCrossfadeAlpha(EntityID id, float model_coverage, uint32_t fallback_color_row = 0u);

        /// 取得一行世界级共享基础色（多个实体可共用，例如棋盘浅/深两色）。
        uint32_t AcquireSharedCustomColor(const math::Vector4f &color);

        /// 更新世界级共享基础色行内容。
        bool UpdateSharedCustomColor(uint32_t row, const math::Vector4f &color);

        /// 释放世界级共享基础色行（按提交凭据退休）。
        bool ReleaseSharedCustomColor(uint32_t row);

        /// 当前持有的世界级共享基础色行数（诊断用）。
        int GetSharedCustomColorCount();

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

        // owner 域限制：注册表域排期的行以 `retire_gate` 为 owner（见 `::hgl::render::vulkan::ActiveRowPool` 的
        // PendingRelease.owner），只有同 owner 的收割能放行。以世界身份为 owner 排期的行
        // （模板域 `RetireModelTemplate`）由 `ModelTemplateMaterialTable` 自己收，本泵不收。
        // 自定义数据行走注册表域排期（`RetireCustomDataRow` ⇒ owner = `retire_gate`），因此
        // **由本泵回收**：实体死亡只负责排阈值，真正转可复用仍等已证明完成水位（rh7-custom-retire）。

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

    private:
        /// 全局 SSBO 内容行池注册表（`GlobalSSBOBufferRegistry`，非纹理配置行池的那个）。
        /// 无上下文 / 未建注册表 ⇒ nullptr，自定义数据行的取得与退休一律 fail-closed。
        scene::GlobalSSBOBufferRegistry *EditGlobalSSBORegistry();
    };
}

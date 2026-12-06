#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include <hgl/ecs/support/render/WorldRenderData.h>
#include <hgl/graph/core/GraphicsContext.h>
#include <hgl/graph/module/GlobalSSBOBufferRegistry.h>
#include <hgl/graph/asset/ModelTemplateManager.h>
#include <hgl/log/Log.h>

namespace hgl::ecs
{
    namespace
    {
        /// 模板行号身份的来源：世界 → 图形上下文 → 全局 SSBO 注册表。
        /// 单点解析，避免每个消费点各自记一份注册表指针（多一份就多一处可能过期）。
        /// 取非 const 指针：`GetGraphicsContext` / `GetGlobalSSBOBufferRegistry` 都未声明
        /// const 版本，而这里只读它们的表 —— 不为一行查询去改那两个公共接口的签名。
        const graph::GlobalSSBOBufferRegistry *ResolveTemplateIdentitySourceOf(
            WorldRenderData *render_data)
        {
            if (!render_data)
                return nullptr;

            graph::GraphicsContext *gc = render_data->GetGraphicsContext();
            return gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        }
    }

    const graph::GlobalSSBOBufferRegistry *ModelTemplateMaterialTable::ResolveTemplateIdentitySource() const
    {
        return ResolveTemplateIdentitySourceOf(render_data);
    }

    ModelTemplateMaterialTable::~ModelTemplateMaterialTable()
    {
        Clear();
    }

    void ModelTemplateMaterialTable::ReleaseBindingRows(const TemplateRenderBinding &binding)
    {
        if (!render_data)
            return;

        MaterialRuntimeTable *runtime_table = render_data->RuntimeMaterials();
        if (!runtime_table)
            return;

        for (int i = 0; i < binding.owned_part_rows.GetCount(); ++i)
        {
            const MaterialRuntimeRowID row_id = binding.owned_part_rows[i];
            if (row_id != INVALID_MATERIAL_RUNTIME_ROW_ID)
            {
                runtime_table->Release(row_id);
            }
        }
    }

    bool ModelTemplateMaterialTable::RegisterBinding(const TemplateRenderBinding &binding)
    {        if (binding.template_id == 0)
        {
            GLogError(u8"[ModelTemplateMaterialTable] RegisterBinding failed: template_id is 0");
            return false;
        }

        MaterialRuntimeTable *runtime_table = render_data ? render_data->RuntimeMaterials() : nullptr;
        if (!runtime_table || binding.groups.IsEmpty())
        {
            GLogError(u8"[ModelTemplateMaterialTable] RegisterBinding rejected: missing runtime table or groups");
            return false;
        }

        if (binding.uses_instance_material
         && (binding.groups.GetCount() != 1 || !binding.owned_part_rows.IsEmpty()))
        {
            GLogError(u8"[ModelTemplateMaterialTable] RegisterBinding rejected: invalid instance-material binding");
            return false;
        }

        for (int i = 0; i < binding.owned_part_rows.GetCount(); ++i)
        {
            const auto row = binding.owned_part_rows[i];
            if (!runtime_table->Get(row))
            {
                GLogError(u8"[ModelTemplateMaterialTable] RegisterBinding rejected: dead owned row=%u", row);
                return false;
            }
            for (int j = 0; j < i; ++j)
            {
                if (binding.owned_part_rows[j] != row)
                    continue;
                GLogError(u8"[ModelTemplateMaterialTable] RegisterBinding rejected: duplicate owned row=%u", row);
                return false;
            }
        }
        for (int g = 0; g < binding.groups.GetCount(); ++g)
        {
            const auto &group = binding.groups[g];
            if ((!binding.uses_instance_material && !binding.owned_part_rows.Contains(group.runtime_row))
             || (binding.uses_instance_material && group.runtime_row != INVALID_MATERIAL_RUNTIME_ROW_ID)
             || group.slot_geometry.GetCount() != group.slot_count.GetCount())
            {
                GLogError(u8"[ModelTemplateMaterialTable] RegisterBinding rejected: invalid group=%d", g);
                return false;
            }
        }

        // The source may itself belong to this table; copy before releasing it.
        auto *copy = binding_storage.Create();
        copy->template_id = binding.template_id;

        // 记录模板行号的代际身份（rh5-template-owner）：行号会被归还并复用，
        // 有身份才能在命中时判断「这条绑定还是不是同一个模板」。
        copy->template_handle = binding.template_handle;
        if (!copy->template_handle.IsValid())
            if (const graph::GlobalSSBOBufferRegistry *identity = ResolveTemplateIdentitySource())
                copy->template_handle = identity->GetModelTemplateHandle(binding.template_id);

        const auto *previous = FindBindingRaw(binding.template_id);
        copy->owns_gpu_rows = binding.owns_gpu_rows || (previous && previous->owns_gpu_rows);
        copy->uses_instance_material = binding.uses_instance_material;
        copy->owned_part_rows = binding.owned_part_rows;
        for (int i = 0; i < binding.groups.GetCount(); ++i)
        {
            copy->groups.Add(binding.groups[i]);
        }

        for (int i = 0; i < copy->owned_part_rows.GetCount(); ++i)
            runtime_table->AddRef(copy->owned_part_rows[i]);

        const uint32_t template_id = copy->template_id;
        if (bindings.ContainsKey(template_id))
            UnregisterBinding(template_id);
        bindings.Add(template_id, copy);
        render_data->NotifyModelTemplateChanged();
        return true;
    }

    bool ModelTemplateMaterialTable::UnregisterBinding(uint32_t template_id)
    {
        TemplateRenderBinding **existing_ptr = bindings.GetValuePointer(template_id);
        if (!existing_ptr || !*existing_ptr)
            return false;

        TemplateRenderBinding *existing = *existing_ptr;
        if (IsGPUQuiescent())
        {
            ReleaseBindingRows(*existing);
            binding_storage.Remove(existing);
        }
        else
            retired_bindings.Add(existing);
        bindings.DeleteByKey(template_id);
        if (render_data)
            render_data->NotifyModelTemplateChanged();

        if (const SinglePrimitiveTemplateKey *k = template_to_single_key.GetValuePointer(template_id))
        {
            single_primitive_cache.DeleteByKey(*k);
            template_to_single_key.DeleteByKey(template_id);
        }

        return true;
    }

    const TemplateRenderBinding *ModelTemplateMaterialTable::FindBinding(uint32_t template_id) const
    {
        TemplateRenderBinding *const *ptr = bindings.GetValuePointer(template_id);
        if (!ptr || !*ptr)
            return nullptr;

        // 身份核对（rh5-template-owner）：行号会被归还并复用，裸 id 命中可能是
        // **别人的**模板。有身份就要求「身份仍解析到同一个行号」，否则按未命中处理
        // （宁可让调用方走「没有绑定」的既有降级路径，也不把别人的材质行画上去）。
        const graph::GlobalSSBOBufferRegistry *identity = ResolveTemplateIdentitySource();

        if (identity && (*ptr)->template_handle.IsValid())
        {
            if (!TemplateRenderBinding::IsCurrent(**ptr,
                    identity->ResolveModelTemplateID((*ptr)->template_handle)))
            {
                ++const_cast<ModelTemplateMaterialTable *>(this)->stale_binding_rejects;
                return nullptr;
            }
        }

        return *ptr;
    }

    TemplateRenderBinding *ModelTemplateMaterialTable::FindBinding(uint32_t template_id)
    {
        TemplateRenderBinding **ptr = bindings.GetValuePointer(template_id);
        if (!ptr || !*ptr)
            return nullptr;

        const graph::GlobalSSBOBufferRegistry *identity = ResolveTemplateIdentitySource();

        if (identity && (*ptr)->template_handle.IsValid())
        {
            if (!TemplateRenderBinding::IsCurrent(**ptr,
                    identity->ResolveModelTemplateID((*ptr)->template_handle)))
            {
                ++stale_binding_rejects;
                return nullptr;
            }
        }

        return *ptr;
    }

    TemplateRenderBinding *ModelTemplateMaterialTable::FindBindingRaw(uint32_t template_id) const
    {
        TemplateRenderBinding *const *ptr = bindings.GetValuePointer(template_id);
        return ptr ? *ptr : nullptr;
    }

    bool ModelTemplateMaterialTable::HasBinding(uint32_t template_id) const
    {
        return FindBinding(template_id) != nullptr;
    }

    bool ModelTemplateMaterialTable::IsGPUQuiescent() const
    {
        if (!render_data || !render_data->GetGraphicsContext())
            return true;
        return render_data->IsGPUQuiescent();
    }

    void ModelTemplateMaterialTable::CollectRetiredTemplates()
    {
        if (!IsGPUQuiescent())
            return;
        for (auto *binding : retired_bindings)
        {
            ReleaseBindingRows(*binding);
            binding_storage.Remove(binding);
        }
        retired_bindings.Clear();
        auto *graphics = render_data ? render_data->GetGraphicsContext() : nullptr;
        auto *registry = graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        if (!registry)
            return;
        // The graphics submission waits for culling; a completed fence also covers
        // those template reads. World-local frame counters are not completion epochs.
        if (auto *pool = registry->GetPool(graph::GlobalSSBOType::ModelTemplatePool))
            pool->CollectRecyclable(UINT64_MAX, nullptr, render_data->GetWorldIdentity());
        if (auto *pool = registry->GetPool(graph::GlobalSSBOType::ModelPartPool))
            pool->CollectRecyclable(UINT64_MAX, nullptr, render_data->GetWorldIdentity());
    }

    uint32_t ModelTemplateMaterialTable::FindSinglePrimitiveTemplate(const SinglePrimitiveTemplateKey &key) const
    {
        const uint32_t *id_ptr = single_primitive_cache.GetValuePointer(key);
        return id_ptr ? *id_ptr : 0u;
    }

    void ModelTemplateMaterialTable::RegisterSinglePrimitiveTemplate(const SinglePrimitiveTemplateKey &key, uint32_t template_id)
    {
        if (template_id == 0)
            return;

        single_primitive_cache.Add(key, template_id);
        template_to_single_key.Add(template_id, key);
    }

    void ModelTemplateMaterialTable::Clear()
    {
        if (bindings.IsEmpty() && retired_bindings.IsEmpty())
            return;
        if (!IsGPUQuiescent())
        {
            GLogError(u8"[ModelTemplateMaterialTable] Clear requires completed GPU submissions");
            return;
        }
        auto *graphics = render_data ? render_data->GetGraphicsContext() : nullptr;
        auto *registry = graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        for (auto &pair : bindings)
        {
            if (pair.second)
            {
                if (registry && pair.second->owns_gpu_rows)
                    graph::ModelTemplateManager::RetireModelTemplate(
                        registry, pair.first, render_data->GetGraphicsSubmitSerial()
                                            + graph::MaterialTextureConfigurationRetireEpochDelay,
                        render_data->GetWorldIdentity());
                ReleaseBindingRows(*pair.second);
            }
        }
        bindings.Clear();
        for (auto *binding : retired_bindings)
            ReleaseBindingRows(*binding);
        retired_bindings.Clear();
        binding_storage.Clear();
        single_primitive_cache.Clear();
        template_to_single_key.Clear();
        stale_binding_rejects = 0;
        CollectRetiredTemplates();
        if (render_data)
            render_data->NotifyModelTemplateChanged();
    }
}

#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include <hgl/ecs/support/render/WorldRenderData.h>
#include <hgl/scene/core/GraphicsContext.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/asset/ModelTemplateManager.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <stdlib.h>

namespace hgl::ecs
{
    namespace
    {
        /// 模板行号身份的来源：世界 → 图形上下文 → 全局 SSBO 注册表。
        /// 单点解析，避免每个消费点各自记一份注册表指针（多一份就多一处可能过期）。
        /// 取非 const 指针：`GetGraphicsContext` / `GetGlobalSSBOBufferRegistry` 都未声明
        /// const 版本，而这里只读它们的表 —— 不为一行查询去改那两个公共接口的签名。
        const scene::GlobalSSBOBufferRegistry *ResolveTemplateIdentitySourceOf(
            WorldRenderData *render_data)
        {
            if (!render_data)
                return nullptr;

            scene::GraphicsContext *gc = render_data->GetGraphicsContext();
            return gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        }
    }

    const scene::GlobalSSBOBufferRegistry *ModelTemplateMaterialTable::ResolveTemplateIdentitySource() const
    {
        return ResolveTemplateIdentitySourceOf(render_data);
    }

    scene::GlobalSSBOBufferRegistry *ModelTemplateMaterialTable::ResolveTemplateIdentityOwner()
    {
        // 与 const 版同源同址，只是要拿非 const 指针去发行份额（c44）。
        return const_cast<scene::GlobalSSBOBufferRegistry *>(ResolveTemplateIdentitySource());
    }

    ModelTemplateMaterialTable::~ModelTemplateMaterialTable()
    {
        if (!Clear())
        {
            MLogFatal(ECSMaterial, u8"ModelTemplateMaterialTable: destruction after unsuccessful clear");
            ::abort();
        }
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
            MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] RegisterBinding failed: template_id is 0");
            return false;
        }

        MaterialRuntimeTable *runtime_table = render_data ? render_data->RuntimeMaterials() : nullptr;
        if (!runtime_table || binding.groups.IsEmpty())
        {
            MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] RegisterBinding rejected: missing runtime table or groups");
            return false;
        }

        if (binding.uses_instance_material
         && (binding.groups.GetCount() != 1 || !binding.owned_part_rows.IsEmpty()))
        {
            MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] RegisterBinding rejected: invalid instance-material binding");
            return false;
        }

        for (int i = 0; i < binding.owned_part_rows.GetCount(); ++i)
        {
            const auto row = binding.owned_part_rows[i];
            if (!runtime_table->Get(row))
            {
                MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] RegisterBinding rejected: dead owned row=%u", row);
                return false;
            }
            for (int j = 0; j < i; ++j)
            {
                if (binding.owned_part_rows[j] != row)
                    continue;
                MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] RegisterBinding rejected: duplicate owned row=%u", row);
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
                MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] RegisterBinding rejected: invalid group=%d", g);
                return false;
            }
        }

        // The source may itself belong to this table; copy before releasing it.
        auto *copy = binding_storage.Create();
        copy->template_id = binding.template_id;

        // 身份必须由调用方在绑定时携带（模型模板身份 P0）：不得用「当前行号查当前句柄」
        // 补身份 —— 那只会拿到当前 occupant 的身份，行号被复用后会把别人的模板认作本绑定
        // （ABA）。身份源可用时缺身份 / 解析不到本行 ⇒ fail-closed 拒绝登记。
        copy->template_handle = binding.template_handle;
        if (const scene::GlobalSSBOBufferRegistry *identity = ResolveTemplateIdentitySource())
        {
            if (!copy->template_handle.IsValid()
             || identity->ResolveModelTemplateID(copy->template_handle) != binding.template_id)
            {
                MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] RegisterBinding rejected: missing/mismatched template identity for row=%u",
                          binding.template_id);
                binding_storage.Remove(copy);
                return false;
            }
        }

        // 消费者份额（c44）：身份源可用 ⇒ 必须取到份额，否则这份绑定挡不住任何人的
        // 退休，模板被另一位拥有者退休后本模型的部件会静默全部不画。
        if (scene::GlobalSSBOBufferRegistry *owner = ResolveTemplateIdentityOwner())
        {
            if (!owner->AcquireModelTemplateShare(copy->template_handle, copy->share))
            {
                MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] RegisterBinding rejected: "
                            u8"template share unavailable for row=%u", binding.template_id);
                binding_storage.Remove(copy);
                return false;
            }
        }

        // 所有权不得跨代际继承：仅当上一份绑定与本绑定是同一代际身份时才合并 owns_gpu_rows，        // 否则行号复用后会把上一个模板的 GPU 行退休责任错记到新模板头上。
        const auto *previous = FindBindingRaw(binding.template_id);
        const bool same_generation = previous
            && ((previous->template_handle.IsValid() && previous->template_handle == copy->template_handle)
             || (!previous->template_handle.IsValid() && !copy->template_handle.IsValid()));
        copy->owns_gpu_rows = binding.owns_gpu_rows || (same_generation && previous->owns_gpu_rows);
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
            const auto *entry = single_primitive_cache.GetValuePointer(*k);
            if (entry && entry->template_id == template_id)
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

        // 身份核对（模型模板身份 P0）：行号会被归还并复用，裸 id 命中可能是**别人的**模板。
        // 身份源可用时绑定必须携带有效身份且仍解析到本行，缺身份一律 fail-closed；
        // 宁可让调用方走「没有绑定」的既有降级路径，也不把别人的材质行画上去。
        // 无身份源（离屏 / 无图形上下文）才沿用直接命中语义。
        const scene::GlobalSSBOBufferRegistry *identity = ResolveTemplateIdentitySource();

        if (identity)
        {
            if (!(*ptr)->template_handle.IsValid()
             || !TemplateRenderBinding::IsCurrent(**ptr,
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

        const scene::GlobalSSBOBufferRegistry *identity = ResolveTemplateIdentitySource();

        if (identity)
        {
            if (!(*ptr)->template_handle.IsValid()
             || !TemplateRenderBinding::IsCurrent(**ptr,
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

    bool ModelTemplateMaterialTable::ReleaseTemplateShare(uint32_t template_id)
    {
        TemplateRenderBinding *binding = FindBindingRaw(template_id);
        if (!binding)
            return true;

        // 幂等：无份额时 `Release()` 报 AlreadyReleased 且不改任何计数。
        binding->share.Release();

        // 最后一份归还留下 `pending_return`（本域没装最后归还钩子：模板退休由
        // 调用方驱动，注册表不该替它做决定）。顺手把身份已死的陈旧记录收掉，
        // 否则反复「绑/解绑」会把 4096 的交接容量耗在历史记录上。
        if (auto *owner = ResolveTemplateIdentityOwner())
        {
            if (auto *holders = owner->GetModelTemplateHolders())
                holders->ReapStalePendingReturns();
        }

        return true;
    }

    bool ModelTemplateMaterialTable::AcquireTemplateShare(uint32_t template_id)
    {
        TemplateRenderBinding *binding = FindBindingRaw(template_id);
        if (!binding)
            return true;                    // 没有绑定就没有需要恢复的权益

        if (binding->share.IsValid())
            return true;                    // 已经持有：幂等

        auto *owner = ResolveTemplateIdentityOwner();
        if (!owner)
            return false;

        return owner->AcquireModelTemplateShare(binding->template_handle, binding->share);
    }

    void ModelTemplateMaterialTable::CollectRetiredTemplates()
    {
        auto *graphics = render_data ? render_data->GetGraphicsContext() : nullptr;
        auto *registry = graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        const bool quiescent = IsGPUQuiescent();
        // rh7-template-retire：有界退休泵。模板池/部件行的回收只认「已证明完成」水位线
        // （口径见 WorldRenderData.h 的 GetProvenCompletedSerial 契约：0 = 无凭据，
        // 此时一行都不许收）。退休阈值取「成功提交数 + 宽限」，水位线追平即回收，
        // 不必等 GPU 整体静默 —— 此前只在静默态用 UINT64_MAX 清场，长时间连续的
        // 渲染循环里退休行会一直被 pin 住。图形提交已等待剔除，完成的 fence 同时
        // 覆盖了这些模板读取；world 本地帧计数不是完成凭据。
        if (registry)
        {
            // c44b：先把「部分提交、已交给管理侧」的退休事务续做掉，再收割行。
            registry->PumpPendingModelTemplateRetires();

            const uint64_t completed = quiescent ? UINT64_MAX
                                                 : render_data->GetProvenCompletedSerial();
            if (completed != 0ull)
            {
                if (auto *pool = registry->GetPool(scene::GlobalSSBOType::ModelTemplatePool))
                    pool->CollectRecyclable(completed, nullptr, render_data->GetWorldIdentity());
                if (auto *pool = registry->GetPool(scene::GlobalSSBOType::ModelPartPool))
                    pool->CollectRecyclable(completed, nullptr, render_data->GetWorldIdentity());
            }
        }
        // 材质运行时行没有延迟回收入口（Release 立即生效），仍只在静默态归还。
        if (!quiescent)
            return;
        for (auto *binding : retired_bindings)
        {
            ReleaseBindingRows(*binding);
            binding_storage.Remove(binding);
        }
        retired_bindings.Clear();
    }

    uint32_t ModelTemplateMaterialTable::FindSinglePrimitiveTemplate(const SinglePrimitiveTemplateKey &key) const
    {
        const SinglePrimitiveCacheEntry *entry = single_primitive_cache.GetValuePointer(key);
        if (!entry || entry->template_id == 0u)
            return 0u;
        // 缓存命中必须核对身份（模型模板身份 P0）：行号被复用后旧缓存会指向别人的模板
        // （ABA）。身份源可用时缺身份 / 解析不到本行 ⇒ fail-closed 视为未命中。
        if (const scene::GlobalSSBOBufferRegistry *identity = ResolveTemplateIdentitySource())
        {
            if (!entry->template_handle.IsValid()
             || identity->ResolveModelTemplateID(entry->template_handle) != entry->template_id)
                return 0u;
        }
        return entry->template_id;
    }

    void ModelTemplateMaterialTable::RegisterSinglePrimitiveTemplate(const SinglePrimitiveTemplateKey &key, uint32_t template_id)
    {
        if (template_id == 0)
            return;

        // 缓存身份取自刚登记的绑定（创建时捕获的权威句柄），不是按行号事后猜测。
        SinglePrimitiveCacheEntry entry;
        entry.template_id = template_id;
        if (const auto *binding = FindBindingRaw(template_id))
            entry.template_handle = binding->template_handle;

        if (const auto *previous_key = template_to_single_key.GetValuePointer(template_id))
        {
            const auto *previous_entry = single_primitive_cache.GetValuePointer(*previous_key);
            if (previous_entry && previous_entry->template_id == template_id)
                single_primitive_cache.DeleteByKey(*previous_key);
            template_to_single_key.DeleteByKey(template_id);
        }

        if (const auto *previous_entry = single_primitive_cache.GetValuePointer(key))
        {
            const uint32_t previous_id = previous_entry->template_id;
            const auto *previous_key = template_to_single_key.GetValuePointer(previous_id);
            if (previous_key && *previous_key == key)
                template_to_single_key.DeleteByKey(previous_id);
        }
        single_primitive_cache[key] = entry;
        template_to_single_key[template_id] = key;
    }

    bool ModelTemplateMaterialTable::Clear()
    {
        auto *graphics = render_data ? render_data->GetGraphicsContext() : nullptr;
        return Clear(graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr);
    }

    bool ModelTemplateMaterialTable::Clear(scene::GlobalSSBOBufferRegistry *registry)
    {
        if (bindings.IsEmpty() && retired_bindings.IsEmpty())
            return true;
        if (!IsGPUQuiescent())
        {
            MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] Clear requires completed GPU submissions");
            return false;
        }

        ValueArray<uint32_t> ids;
        for (const auto &pair : bindings)
        {
            if (ids.Add(pair.first) < 0)
            {
                MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] Clear: cannot snapshot bindings");
                return false;
            }
        }

        bool complete = true;
        for (const uint32_t id : ids)
        {
            TemplateRenderBinding *binding = FindBindingRaw(id);
            if (!binding)
                continue;

            if (binding->owns_gpu_rows)
            {
                if (!registry || !binding->template_handle.IsValid())
                {
                    MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] Clear: missing registry or identity for row=%u", id);
                    complete = false;
                    continue;
                }
                if (binding->template_handle.Domain() != registry->GetModelTemplateDomain())
                {
                    MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] Clear: wrong registry domain for row=%u", id);
                    complete = false;
                    continue;
                }

                // fix-model-template-retire：顺序必须是
                //   预检（行/部件行都走得通）→ 确认没有别的消费者 → 才交本表份额 → 退休。
                // 先交份额再发现退不了，会留下「绑定仍在、却没有份额保护」的窗口。
                if (registry->ResolveModelTemplateID(binding->template_handle) == id)
                {
                    if (!scene::ModelTemplateManager::CanRetireModelTemplate(registry, id))
                    {
                        MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] Clear: preflight failed for row=%u "
                                  u8"(binding and share kept for retry)", id);
                        complete = false;
                        continue;
                    }

                    if (registry->ModelTemplateShareCount(binding->template_handle) > 1)
                    {
                        MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] Clear: row=%u still has other consumers "
                                  u8"(binding and share kept)", id);
                        complete = false;
                        continue;
                    }

                    // 本表自己的份额必须交出去，否则退休会被自己挡住。
                    if (!ReleaseTemplateShare(id))
                    {
                        MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] Clear: cannot release share for row=%u", id);
                        complete = false;
                        continue;
                    }

                    if (!scene::ModelTemplateManager::RetireModelTemplate(
                            registry, id,
                            scene::MaterialTextureConfigurationRetireEpoch(
                                render_data->GetGraphicsSubmitSerial()),
                            render_data->GetWorldIdentity()))
                    {
                        // 预检已过、份额已归零，失败只可能来自行状态的并发/时序变化：
                        // 就地恢复份额，绝不留一个没有保护的活绑定。
                        // 注意：日志宏内部含 if/else，不能把它当成 if 的单语句体。
                        if (!AcquireTemplateShare(id))
                        {
                            MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] Clear: row=%u retire failed AND "
                                      u8"share restore failed (binding is unprotected)", id);
                        }
                        else
                        {
                            MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] Clear: RetireModelTemplate failed for row=%u "
                                      u8"(share restored)", id);
                        }
                        complete = false;
                        continue;
                    }
                }
                else
                {
                    // 身份已失效：本表的份额已无意义（身份不可解析），先交掉再做账。
                    if (!ReleaseTemplateShare(id))
                        MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] Clear: cannot release stale share for row=%u", id);

                    auto *pool = registry->GetPool(scene::GlobalSSBOType::ModelTemplatePool);
                    const auto current = registry->GetModelTemplateHandle(id);
                    if (!pool || (!current.IsValid() && pool->IsActive(id) && !pool->IsPendingRelease(id)))
                    {
                        MLogError(ECSMaterial, u8"[ModelTemplateMaterialTable] Clear: cannot account for stale row=%u", id);
                        complete = false;
                        continue;
                    }
                }
            }

            if (!UnregisterBinding(id))
                complete = false;
        }
        for (auto *binding : retired_bindings)
        {
            ReleaseBindingRows(*binding);
            binding_storage.Remove(binding);
        }
        retired_bindings.Clear();
        if (complete)
        {
            single_primitive_cache.Clear();
            template_to_single_key.Clear();
            stale_binding_rejects = 0;
        }
        CollectRetiredTemplates();
        if (render_data)
            render_data->NotifyModelTemplateChanged();
        return complete;
    }
}

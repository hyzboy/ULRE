#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/graph/core/GraphicsContext.h>
#include <hgl/graph/module/GlobalSSBOBufferRegistry.h>
#include <hgl/graph/ssbo/ModelTemplateRows.h>
#include <hgl/log/Log.h>

namespace hgl::ecs
{
    namespace
    {
        /// 取本实体所在上下文的模板行注册表；不可用返回 nullptr（⇒ fail-closed）。
        hgl::graph::GlobalSSBOBufferRegistry *ResolveTemplateRegistry(const Entity *owner)
        {
            if (!owner)
                return nullptr;

            auto *context = owner->GetContextAs<ECSContext>();
            if (!context)
                return nullptr;

            auto *gc = context->Environment().GetGraphicsContext();
            return gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;
        }
    }//namespace

    uint32_t GPUModelRefComponent::GetTemplateID() const
    {
        auto *registry = ResolveTemplateRegistry(owner);

        if (!template_handle.IsValid())
        {
            // 旧语义行号（rh5-template-links）：注册表就绪后必须先升级为身份，
            // 绝不能继续把可能已被复用的裸行号当成有效模板。
            const ModelTemplateHandle upgraded =
                registry ? registry->GetModelTemplateHandle(legacy_template_id)
                         : ModelTemplateHandle();

            switch (DecideLegacyTemplate(legacy_template_id, registry != nullptr, upgraded))
            {
                case LegacyTemplateDecision::UseLegacyID:  return legacy_template_id;
                case LegacyTemplateDecision::UseResolvedID: return registry->ResolveModelTemplateID(upgraded);
                case LegacyTemplateDecision::NoTemplate:    break;
            }

            return graph::ssbo::kInvalidModelTemplateID;
        }

        // 句柄路径：每次解析。行号被归还/复用后解析返回 0 ⇒ 本实体不画，
        // 而不是拿旧行号去画成别人的模型（ABA）。
        if (!registry)
            return graph::ssbo::kInvalidModelTemplateID;

        return registry->ResolveModelTemplateID(template_handle);
    }

    void GPUModelRefComponent::SetTemplateBinding(const uint32_t id, const bool automatic)
    {
        // 能拿到注册表（且该行确实是当前存活模板）⇒ 升级为代际句柄。
        if (auto *registry = ResolveTemplateRegistry(owner))
        {
            const ModelTemplateHandle handle = registry->GetModelTemplateHandle(id);

            if (handle.IsValid())
            {
                SetTemplateBindingHandle(handle, automatic);
                return;
            }
        }

        // 无法升级：沿用旧语义行号（调用方保证有效性），行为与改造前一致。
        if (legacy_template_id == id && !template_handle.IsValid() && automatically_normalized == automatic)
            return;

        template_handle = ModelTemplateHandle();
        legacy_template_id = id;
        automatically_normalized = automatic;

        if (auto *context = owner ? owner->GetContextAs<ECSContext>() : nullptr)
        {
            context->RenderData().InvalidateEntityRuntimePipeline(owner->GetEntityID());
            context->MarkTopologyChanged(TopologyChange::ModelTemplate);
        }
    }

    void GPUModelRefComponent::SetTemplateBindingHandle(const ModelTemplateHandle handle, const bool automatic)
    {
        if (template_handle == handle && legacy_template_id == 0 && automatically_normalized == automatic)
            return;

        template_handle = handle;
        legacy_template_id = 0;
        automatically_normalized = automatic;

        if (auto *context = owner ? owner->GetContextAs<ECSContext>() : nullptr)
        {
            context->RenderData().InvalidateEntityRuntimePipeline(owner->GetEntityID());
            context->MarkTopologyChanged(TopologyChange::ModelTemplate);
        }
    }

    void GPUModelRefComponent::OnDetach()
    {
        // 不归还模板行：模板归模板管理器所有，实体只是引用者。
        template_handle = ModelTemplateHandle();
        legacy_template_id = 0;
    }
}

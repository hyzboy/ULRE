#pragma once

#include<hgl/ecs/core/entity/ComponentRow.h>
#include<hgl/scene/impostor/ImpostorTypes.h>
#include<hgl/scene/impostor/ImpostorAssetLoader.h>
#include<hgl/type/String.h>

namespace hgl::ecs
{
    enum class ImpostorSourceKind : uint8_t
    {
        Baked = 0,
        Generated = 1,
    };

    /// 实体上的 Impostor 来源声明。变换仍来自实体 Transform。
    /// Baked 使用 asset_uri；Generated 使用 model_uri/模型实体与 generate_spec，互斥生效。
    struct ImpostorComponent : public ComponentRow
    {
        ImpostorSourceKind source_kind = ImpostorSourceKind::Baked;

        // ── Baked 来源 ────────────────────────────────────────────────
        AnsiString asset_uri;

        // ── Generated 来源 ────────────────────────────────────────────
        AnsiString model_uri;
        EntityID generate_model_entity{};
        scene::impostor::ImpostorGenerateSpec generate_spec;
        uint32_t generate_views_per_step = 1u;

        scene::impostor::ImpostorOutsidePolicy outside_policy =
            scene::impostor::ImpostorOutsidePolicy::FallbackToModel;
        scene::impostor::ImpostorMissingViewPolicy missing_policy =
            scene::impostor::ImpostorMissingViewPolicy::FallbackToModel;
        float missing_max_angle_deg = 35.0f;
        bool enabled = true;

        // 系统写入的只读运行态。
        scene::impostor::ImpostorAssetLoadState load_state =
            scene::impostor::ImpostorAssetLoadState::Idle;
        scene::impostor::ImpostorStatusReason reason =
            scene::impostor::ImpostorStatusReason::ResourceNotReady;
        bool visible = false;
        uint32_t ready_view_count = 0u;
        uint32_t total_view_count = 0u;

        void ResetRuntime()
        {
            load_state = scene::impostor::ImpostorAssetLoadState::Idle;
            reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
            visible = false;
            ready_view_count = 0u;
            total_view_count = 0u;
        }

        void SetAsset(const AnsiString &uri)
        {
            if (source_kind != ImpostorSourceKind::Baked || asset_uri != uri)
            {
                source_kind = ImpostorSourceKind::Baked;
                asset_uri = uri;
                ResetRuntime();
            }
        }

        void SetGenerated(const AnsiString &model, const scene::impostor::ImpostorGenerateSpec &spec)
        {
            source_kind = ImpostorSourceKind::Generated;
            model_uri = model;
            generate_model_entity = EntityID{};
            generate_spec = spec;
            ResetRuntime();
        }

        void SetGeneratedFromEntity(const EntityID entity,
                                    const scene::impostor::ImpostorGenerateSpec &spec)
        {
            source_kind = ImpostorSourceKind::Generated;
            model_uri.Clear();
            generate_model_entity = entity;
            generate_spec = spec;
            ResetRuntime();
        }
    };

    template<> struct ComponentTypeOf<ImpostorComponent>
    { static constexpr ComponentType value = ComponentType::Impostor; };
}

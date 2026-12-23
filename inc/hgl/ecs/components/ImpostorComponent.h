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

        // ── 可选模型 LOD 关联 ─────────────────────────────────────────
        /// 为 true 时由系统按屏幕占比在关联模型与 Impostor 间切换。
        bool lod_enabled = false;
        /// 关联原模型实体；无效时使用组件宿主自身实体。
        EntityID lod_model_entity{};
        float lod_enter_screen_ratio = 0.10f;
        float lod_exit_screen_ratio = 0.14f;
        bool lod_enable_dither_crossfade = false;

        // 系统写入的只读运行态。
        scene::impostor::ImpostorAssetLoadState load_state =
            scene::impostor::ImpostorAssetLoadState::Idle;
        scene::impostor::ImpostorStatusReason reason =
            scene::impostor::ImpostorStatusReason::ResourceNotReady;
        bool visible = false;
        uint32_t ready_view_count = 0u;
        uint32_t total_view_count = 0u;
        uint32_t ready_channel_count = 0u;
        uint32_t required_channel_count = 0u;
        bool lod_impostor_selected = false;
        bool lod_model_color_visible = true;
        bool lod_model_shadow_visible = true;
        float lod_screen_ratio = 0.0f;
        float lod_crossfade_alpha = 0.0f;
        bool lod_in_hysteresis_band = false;
        bool lod_outside_domain = false;

        void ResetLodRuntime()
        {
            lod_impostor_selected = false;
            lod_model_color_visible = true;
            lod_model_shadow_visible = true;
            lod_screen_ratio = 0.0f;
            lod_crossfade_alpha = 0.0f;
            lod_in_hysteresis_band = false;
            lod_outside_domain = false;
        }

        void ResetRuntime()
        {
            load_state = scene::impostor::ImpostorAssetLoadState::Idle;
            reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
            visible = false;
            ready_view_count = 0u;
            total_view_count = 0u;
            ready_channel_count = 0u;
            required_channel_count = 0u;
            ResetLodRuntime();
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

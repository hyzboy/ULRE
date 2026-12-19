#pragma once

#include<hgl/ecs/core/entity/ComponentRow.h>
#include<hgl/scene/impostor/ImpostorTypes.h>
#include<hgl/scene/impostor/ImpostorAssetLoader.h>
#include<hgl/type/String.h>

namespace hgl::ecs
{
    /// 实体上的 Impostor 资产引用。变换仍来自实体 Transform；开发者只指定资产 URI。
    struct ImpostorComponent : public ComponentRow
    {
        AnsiString asset_uri;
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

        void SetAsset(const AnsiString &uri)
        {
            if (asset_uri != uri)
            {
                asset_uri = uri;
                load_state = scene::impostor::ImpostorAssetLoadState::Idle;
                reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
                visible = false;
            }
        }
    };

    template<> struct ComponentTypeOf<ImpostorComponent>
    { static constexpr ComponentType value = ComponentType::Impostor; };
}

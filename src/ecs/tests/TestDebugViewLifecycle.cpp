#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/debug/DebugViewController.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/debug/ViewModeSystem.h>
#include<hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/vk/DebugViewState.h>
#include<hgl/mtl/MaterialDomain.h>
#include<hgl/mtl/DebugViewMode.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/io/event/KeyboardEvent.h>

int main()
{
    using hgl::ecs::DebugViewController;
    using hgl::ecs::ECSContext;
    using hgl::ecs::ViewModeSystem;
    using hgl::graph::mtl::DebugViewMode;
    using hgl::graph::mtl::MaterialDomain;
    using hgl::graph::mtl::MaterialRecipe;
    using hgl::graph::mtl::ResolvedMaterial;
    using hgl::graph::mtl::ResolveMaterialFromRecipe;
    using hgl::graph::mtl::ResolveMaterialRenderState;
    using hgl::graph::mtl::BuildDebugViewRecipe;
    using hgl::graph::mtl::GetDebugViewCompileDefine;
    using hgl::graph::mtl::GetDebugViewModeName;
    using hgl::graph::mtl::ParseDebugViewMode;
    using hgl::graph::mtl::DebugViewModeCount;

    DebugViewMode parsed_mode=DebugViewMode::Off;
    if(hgl::strcmp(GetDebugViewModeName(DebugViewMode::MeshletID),"meshlet")!=0
       || hgl::strcmp(GetDebugViewCompileDefine(DebugViewMode::MeshletID),
                      "HGL_DEBUG_VIEW_MESHLET")!=0
       || !ParseDebugViewMode("meshlet",parsed_mode)
       || parsed_mode!=DebugViewMode::MeshletID)
        return 15;
    if(hgl::strcmp(GetDebugViewModeName(DebugViewMode::GeometryID),"geometry_id")!=0
       || hgl::strcmp(GetDebugViewCompileDefine(DebugViewMode::GeometryID),
                      "HGL_DEBUG_VIEW_GEOMETRY_ID")!=0
       || !ParseDebugViewMode("geometry_id",parsed_mode)
       || parsed_mode!=DebugViewMode::GeometryID)
        return 35;
    if(hgl::strcmp(GetDebugViewModeName(DebugViewMode::CullIdentity),"cull_identity")!=0
       || hgl::strcmp(GetDebugViewCompileDefine(DebugViewMode::CullIdentity),
                      "HGL_DEBUG_VIEW_CULL_IDENTITY")!=0
       || !ParseDebugViewMode("cull_identity",parsed_mode)
       || parsed_mode!=DebugViewMode::CullIdentity)
        return 24;

    int owner=0,other_owner=0;
    hgl::graph::DebugViewState::RequestMode(DebugViewMode::WorldPosition);
    hgl::graph::DebugViewState::SetStatus(&owner,DebugViewMode::WorldNormal,42,3,"test_error",5);
    hgl::graph::DebugViewState::ClearStatus(&other_owner,true);
    if(hgl::graph::DebugViewState::GetRequestedMode()!=DebugViewMode::WorldPosition
       || hgl::graph::DebugViewState::GetAppliedMode()!=DebugViewMode::WorldNormal
       || hgl::graph::DebugViewState::GetTargetID()!=42
       || hgl::graph::DebugViewState::GetTrackedCount()!=5)
        return 13;
    hgl::graph::DebugViewState::ClearStatus(&owner,true);
    if(hgl::graph::DebugViewState::GetRequestedMode()!=DebugViewMode::Off
       || hgl::graph::DebugViewState::GetAppliedMode()!=DebugViewMode::Off
       || hgl::graph::DebugViewState::GetTargetID()!=0
       || hgl::graph::DebugViewState::GetTrackedCount()!=0)
        return 14;

    // D1(U11)：`cull_identity` 首错发生在建目标/批次阶段时，`SetStatus(Off, error)`
    // 会把 requested 复位；下一帧 Off 路径的 ClearStatus 又抹掉 error 与 target_id，
    // 桥接侧只能看到 off/0 而丢失原因。last_error 必须活过逐帧清理，直到下次成功。
    hgl::graph::DebugViewState::RequestMode(DebugViewMode::CullIdentity);
    hgl::graph::DebugViewState::SetStatus(&owner,DebugViewMode::Off,0,0,"identity_format_unavailable");
    if(hgl::graph::DebugViewState::GetLastError()==nullptr
       || hgl::strcmp(hgl::graph::DebugViewState::GetLastError(),
                      "identity_format_unavailable")!=0)
        return 28;
    hgl::graph::DebugViewState::ClearStatus(&owner,false);
    if(hgl::graph::DebugViewState::GetTargetID()!=0
       || hgl::strcmp(hgl::graph::DebugViewState::GetLastError(),
                      "identity_format_unavailable")!=0)
        return 29;
    {
        const hgl::AnsiString json=hgl::graph::DebugViewState::GetStatusJSON();
        if(json.FindString(hgl::AnsiString("\"last_error\":\"identity_format_unavailable\""))<0)
            return 30;
    }
    hgl::graph::DebugViewState::SetStatus(&owner,DebugViewMode::CullIdentity,9,1,nullptr,3);
    if(hgl::graph::DebugViewState::GetLastError()!=nullptr
       || hgl::graph::DebugViewState::GetTargetID()!=9)
        return 31;
    hgl::graph::DebugViewState::ClearStatus(&owner,true);

    MaterialRecipe coverage;
    coverage.domain=MaterialDomain::StandardOpaque;
    coverage.render_state_overrides.has_alpha_test=true;
    coverage.render_state_overrides.alpha_test=true;
    coverage.render_state_overrides.has_alpha_cutoff=true;
    coverage.render_state_overrides.alpha_cutoff=0.37f;
    coverage.render_state_overrides.has_dither=true;
    coverage.render_state_overrides.dither=false;
    MaterialRecipe debug;
    if(!BuildDebugViewRecipe(DebugViewMode::ShadingNormal,&coverage,debug))
        return 7;
    ResolvedMaterial resolved{};
    if(!ResolveMaterialFromRecipe(debug,resolved))
        return 8;
    if(resolved.vertex_varying.emit_cull_identity)
        return 27;
    const auto state=ResolveMaterialRenderState(resolved,debug);
    if(!state.alpha_test || state.dither || state.alpha_cutoff!=0.37f
       || !coverage.render_state_overrides.alpha_test)
        return 9;
    coverage.render_state_overrides.dither=true;
    if(BuildDebugViewRecipe(DebugViewMode::ShadingNormal,&coverage,debug))
        return 11;
    coverage.render_state_overrides.dither=false;
    coverage.domain=MaterialDomain::StandardAdvanced;
    if(BuildDebugViewRecipe(DebugViewMode::ShadingNormal,&coverage,debug)
       || BuildDebugViewRecipe(DebugViewMode::ShadingNormal,nullptr,debug))
        return 10;
    coverage.domain=MaterialDomain::StandardOpaque;
    coverage.render_state_overrides.has_pipeline_config=true;
    coverage.render_state_overrides.pipeline_config.alpha_blend=true;
    if(BuildDebugViewRecipe(DebugViewMode::ShadingNormal,&coverage,debug))
        return 12;
    MaterialRecipe meshlet_base;
    meshlet_base.domain=MaterialDomain::StandardOpaque;
    if(!BuildDebugViewRecipe(DebugViewMode::MeshletID,&meshlet_base,debug))
        return 16;
    if(debug.domain!=MaterialDomain::DebugAttribute
       || debug.compile_defines.size()!=1
       || hgl::strcmp(debug.compile_defines[0].c_str(),"HGL_DEBUG_VIEW_MESHLET")!=0)
        return 23;
    if(!BuildDebugViewRecipe(DebugViewMode::GeometryID,&meshlet_base,debug)
       || debug.compile_defines.size()!=1
       || hgl::strcmp(debug.compile_defines[0].c_str(),
                      "HGL_DEBUG_VIEW_GEOMETRY_ID")!=0)
        return 36;
    if(!BuildDebugViewRecipe(DebugViewMode::CullIdentity,&meshlet_base,debug)
       || debug.compile_defines.size()!=1
       || hgl::strcmp(debug.compile_defines[0].c_str(),
                      "HGL_DEBUG_VIEW_CULL_IDENTITY")!=0)
        return 25;
    if(!ResolveMaterialFromRecipe(debug,resolved)
       || !resolved.vertex_varying.emit_cull_identity)
        return 26;

    {
        ECSContext input_world("ViewModeShortcuts");
        input_world.SetActive(true);
        auto input=input_world.RegisterSystem<hgl::ecs::InputSystem>();
        auto view_mode=input_world.RegisterSystem<hgl::ecs::ViewModeSystem>();
        if(!input || !view_mode)
            return 17;

        auto send_key=[&](hgl::io::KeyboardButton key,hgl::io::KeyboardEventID event_id)
        {
            hgl::io::EventHeader header{};
            header.type=hgl::io::InputEventSource::Keyboard;
            header.id=static_cast<uint16_t>(event_id);
            hgl::io::KeyboardEventData data{};
            data.key=static_cast<uint32_t>(key);
            input->GetEventDispatcher()->OnEvent(header,data.data);
        };

        send_key(hgl::io::KeyboardButton::LeftAlt,hgl::io::KeyboardEventID::Pressed);
        send_key(hgl::io::KeyboardButton::_1,hgl::io::KeyboardEventID::Pressed);
        send_key(hgl::io::KeyboardButton::_1,hgl::io::KeyboardEventID::Released);
        send_key(hgl::io::KeyboardButton::LeftAlt,hgl::io::KeyboardEventID::Released);
        input_world.Tick(0.0f);
        if(DebugViewController::GetRequestedMode()!=DebugViewMode::Off)
            return 18;

        DebugViewController::RequestMode(DebugViewMode::WorldPosition);
        input_world.Tick(0.0f);
        if(DebugViewController::GetRequestedMode()!=DebugViewMode::WorldPosition)
            return 19;

        send_key(hgl::io::KeyboardButton::LeftAlt,hgl::io::KeyboardEventID::Pressed);
        send_key(hgl::io::KeyboardButton::_2,hgl::io::KeyboardEventID::Pressed);
        send_key(hgl::io::KeyboardButton::_2,hgl::io::KeyboardEventID::Released);
        send_key(hgl::io::KeyboardButton::LeftAlt,hgl::io::KeyboardEventID::Released);
        input_world.Tick(0.0f);
        if(DebugViewController::GetRequestedMode()!=DebugViewMode::GeometryID)
            return 20;

        DebugViewController::RequestMode(DebugViewMode::WorldNormal);
        input_world.Tick(0.0f);
        if(DebugViewController::GetRequestedMode()!=DebugViewMode::WorldNormal)
            return 21;
        send_key(hgl::io::KeyboardButton::RightAlt,hgl::io::KeyboardEventID::Pressed);
        send_key(hgl::io::KeyboardButton::_2,hgl::io::KeyboardEventID::Pressed);
        send_key(hgl::io::KeyboardButton::_2,hgl::io::KeyboardEventID::Released);
        send_key(hgl::io::KeyboardButton::RightAlt,hgl::io::KeyboardEventID::Released);
        input_world.Tick(0.0f);
        if(DebugViewController::GetRequestedMode()!=DebugViewMode::GeometryID)
            return 22;

        send_key(hgl::io::KeyboardButton::LeftAlt,hgl::io::KeyboardEventID::Pressed);
        send_key(hgl::io::KeyboardButton::Num1,hgl::io::KeyboardEventID::Pressed);
        send_key(hgl::io::KeyboardButton::Num1,hgl::io::KeyboardEventID::Released);
        send_key(hgl::io::KeyboardButton::LeftAlt,hgl::io::KeyboardEventID::Released);
        input_world.Tick(0.0f);
        if(DebugViewController::GetRequestedMode()!=DebugViewMode::Off)
            return 24;

        send_key(hgl::io::KeyboardButton::LeftAlt,hgl::io::KeyboardEventID::Pressed);
        send_key(hgl::io::KeyboardButton::Num2,hgl::io::KeyboardEventID::Pressed);
        send_key(hgl::io::KeyboardButton::Num2,hgl::io::KeyboardEventID::Released);
        send_key(hgl::io::KeyboardButton::LeftAlt,hgl::io::KeyboardEventID::Released);
        input_world.Tick(0.0f);
        if(DebugViewController::GetRequestedMode()!=DebugViewMode::GeometryID)
            return 25;

        // 键位表必须覆盖除 kUnboundModeMask 之外的全部模式，且互不重复：新增模式
        // 既没绑热键也没登记为「有意不绑」、或两个键抢到同一个模式，都会在这里暴露。
        uint32_t bound_mask=0;
        for(uint32_t digit=0;digit<ViewModeSystem::kAltDigitCount;digit++)
        {
            const uint32_t bit=1u<<static_cast<uint32_t>(ViewModeSystem::ModeForAltDigit(digit));
            if(bound_mask&bit)
                return 32;
            bound_mask|=bit;
        }
        if(bound_mask&ViewModeSystem::kUnboundModeMask)
            return 33;
        if((bound_mask|ViewModeSystem::kUnboundModeMask)
           !=((1u<<static_cast<uint32_t>(DebugViewModeCount))-1u))
            return 38;

        // Alt+3..Alt+9 / Alt+0 逐个实测，确认按键真的切到表里绑定的模式。
        const hgl::io::KeyboardButton digit_keys[]=
        {
            hgl::io::KeyboardButton::_3,hgl::io::KeyboardButton::_4,
            hgl::io::KeyboardButton::_5,hgl::io::KeyboardButton::_6,
            hgl::io::KeyboardButton::_7,hgl::io::KeyboardButton::_8,
            hgl::io::KeyboardButton::_9,hgl::io::KeyboardButton::_0,
        };
        const uint32_t digit_ids[]={3u,4u,5u,6u,7u,8u,9u,0u};

        for(size_t i=0;i<sizeof(digit_keys)/sizeof(digit_keys[0]);i++)
        {
            DebugViewController::RequestMode(DebugViewMode::Off);
            input_world.Tick(0.0f);
            send_key(hgl::io::KeyboardButton::LeftAlt,hgl::io::KeyboardEventID::Pressed);
            send_key(digit_keys[i],hgl::io::KeyboardEventID::Pressed);
            send_key(digit_keys[i],hgl::io::KeyboardEventID::Released);
            send_key(hgl::io::KeyboardButton::LeftAlt,hgl::io::KeyboardEventID::Released);
            input_world.Tick(0.0f);
            if(DebugViewController::GetRequestedMode()!=ViewModeSystem::ModeForAltDigit(digit_ids[i]))
                return 34;
        }
    }

    ECSContext world("DebugViewOwner");
    auto *entity=world.CreateEntity<hgl::ecs::Entity>("original");
    if(!entity || !world.GetOrCreateGeometryData(entity)) return 1;
    auto *material=world.RenderData().GetOrCreateMaterialData(entity);
    if(!material) return 2;
    MaterialRecipe original;
    original.domain=MaterialDomain::StandardOpaque;
    original.recipe_name="original";
    material->SetRecipe(original);
    const uint32_t generation=material->GetAuthoredGeneration();
    if(!DebugViewController::RequestMode(DebugViewMode::WorldNormal)
       || DebugViewController::Apply(&world)
       || DebugViewController::GetRequestedMode()!=DebugViewMode::WorldNormal
       || material->GetAuthoredGeneration()!=generation
       || !material->GetRecipeOverride()
       || material->GetRecipeOverride()->recipe_name!="original")
        return 3;
    if(!DebugViewController::RequestMode(DebugViewMode::WorldPosition)
       || DebugViewController::GetRequestedMode()!=DebugViewMode::WorldPosition
       || material->GetAuthoredGeneration()!=generation)
        return 6;
    {
        ECSContext other("UnrelatedWorld");
        other.Shutdown();
        if(DebugViewController::GetRequestedMode()!=DebugViewMode::WorldPosition)
            return 4;
    }
    if(!DebugViewController::RequestMode(DebugViewMode::Off)
       || DebugViewController::GetRequestedMode()!=DebugViewMode::Off
       || material->GetAuthoredGeneration()!=generation)
        return 5;

    // P4-C：两阶段部件历史只由真正经过剔除链路的帧发布。CullIdentity 在 GPU gather
    // 阶段打开 `kModelExpansionFlagCullBypass`（全可见），发布它的部件集合会污染下一帧
    // 的历史门控与零世代/饥饿审计 ⇒ 它必须是唯一被排除在发布之外的视图模式。
    {
        using hgl::ecs::GPUCullSystem;

        if(GPUCullSystem::ShouldPublishPartHistory(DebugViewMode::CullIdentity))
            return 26;

        const DebugViewMode publishing_modes[]=
        {
            DebugViewMode::Off,
            DebugViewMode::WorldNormal,
            DebugViewMode::BaseColor,
            DebugViewMode::Surface,
            DebugViewMode::MeshletID,
            DebugViewMode::WorldPosition,
        };

        for(const DebugViewMode mode:publishing_modes)
            if(!GPUCullSystem::ShouldPublishPartHistory(mode))
                return 27;
    }

    return 0;
}

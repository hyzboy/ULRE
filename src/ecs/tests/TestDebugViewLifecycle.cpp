#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/debug/DebugViewController.h>
#include<hgl/ecs/support/debug/DebugViewPass.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/debug/ViewModeSystem.h>
#include<hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/render/vulkan/DebugViewState.h>
#include<hgl/mtl/DebugViewRecipe.h>
#include<hgl/mtl/MaterialDomain.h>
#include<hgl/render/contracts/DebugViewMode.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/io/event/KeyboardEvent.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/type/String.h>
#include<cstring>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

namespace
{
    bool ReadSourceFile(const hgl::OSString &path,hgl::AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);
        if(!fis || fis->GetSize()<=0) return false;
        char chunk[4096];
        hgl::int64 got=0;
        while((got=fis->Read(chunk,static_cast<hgl::int64>(sizeof(chunk))))>0)
            out_text.Strcat(chunk,static_cast<int>(got));
        return true;
    }

    bool SegmentContains(const hgl::AnsiString &src,const char *begin_needle,
                         const char *end_needle,const char *needle)
    {
        const char *begin=::strstr(src.c_str(),begin_needle);
        if(!begin) return false;
        const char *end=::strstr(begin,end_needle);
        if(!end) return false;
        const hgl::AnsiString segment(begin,static_cast<int>(end-begin));
        return ::strstr(segment.c_str(),needle)!=nullptr;
    }

    int CountOccurrences(const hgl::AnsiString &src,const char *needle)
    {
        int count=0;
        const char *at=src.c_str();
        const size_t len=::strlen(needle);
        while((at=::strstr(at,needle))!=nullptr)
        {
            ++count;
            at+=len;
        }
        return count;
    }
}

int main()
{
    using hgl::ecs::DebugViewController;
    using hgl::ecs::ECSContext;
    using hgl::ecs::ViewModeSystem;
    using hgl::render::DebugViewMode;
    using hgl::mtl::MaterialDomain;
    using hgl::mtl::MaterialRecipe;
    using hgl::mtl::ResolvedMaterial;
    using hgl::mtl::ResolveMaterialFromRecipe;
    using hgl::mtl::ResolveMaterialRenderState;
    using hgl::mtl::BuildDebugViewRecipe;
    using hgl::mtl::GetDebugViewCompileDefine;
    using hgl::render::GetDebugViewModeName;
    using hgl::render::ParseDebugViewMode;
    using hgl::render::DebugViewModeCount;

    const char *const protocol_names[] = {
        "off", "world_normal", "base_color", "surface", "emissive", "uv0",
        "world_position", "shading_normal", "meshlet", "cull_identity", "geometry_id", "wireframe"
    };
    if (DebugViewModeCount != sizeof(protocol_names) / sizeof(protocol_names[0]))
        return 63;
    for (uint32_t i = 0; i < DebugViewModeCount; ++i)
    {
        const auto mode = static_cast<DebugViewMode>(i);
        auto parsed = static_cast<DebugViewMode>(DebugViewModeCount);
        if (hgl::strcmp(GetDebugViewModeName(mode), protocol_names[i]) != 0
         || !ParseDebugViewMode(protocol_names[i], parsed) || parsed != mode)
            return 63;
    }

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
    if(hgl::strcmp(GetDebugViewModeName(DebugViewMode::Wireframe),"wireframe")!=0
       || hgl::strcmp(GetDebugViewCompileDefine(DebugViewMode::Wireframe),
                      "HGL_DEBUG_VIEW_WIREFRAME")!=0
       || !ParseDebugViewMode("wireframe",parsed_mode)
       || parsed_mode!=DebugViewMode::Wireframe
       || (ViewModeSystem::kUnboundModeMask
           & (1u << static_cast<uint32_t>(DebugViewMode::Wireframe)))==0u)
        return 48;
    if(hgl::strcmp(hgl::render::vulkan::DebugViewState::EvaluateWireframeRaster(false,true),
                   "fill_mode_non_solid_unavailable")!=0
       || hgl::strcmp(hgl::render::vulkan::DebugViewState::EvaluateWireframeRaster(true,false),
                      "polygon_mode_dynamic_unavailable")!=0
       || hgl::render::vulkan::DebugViewState::EvaluateWireframeRaster(false,false)==nullptr
       || hgl::render::vulkan::DebugViewState::EvaluateWireframeRaster(true,true)!=nullptr)
        return 49;
    hgl::render::vulkan::DebugViewState::SetWireRasterCapability(false,"fill_mode_non_solid_unavailable");
    {
        const hgl::AnsiString json=hgl::render::vulkan::DebugViewState::GetStatusJSON();
        if(json.FindString(hgl::AnsiString("\"wire_raster_available\":false"))<0
           || json.FindString(hgl::AnsiString(
                  "\"wire_raster_reason\":\"fill_mode_non_solid_unavailable\""))<0)
            return 50;
    }
    hgl::render::vulkan::DebugViewState::SetWireRasterCapability(true,nullptr);
    {
        const hgl::AnsiString json=hgl::render::vulkan::DebugViewState::GetStatusJSON();
        if(json.FindString(hgl::AnsiString("\"wire_raster_available\":true"))<0
           || json.FindString(hgl::AnsiString("\"wire_raster_reason\":\"\""))<0)
            return 51;
    }

    if(!hgl::render::vulkan::DebugViewState::SetPolicy(hgl::render::DebugViewPolicy::Partial)
       || hgl::render::vulkan::DebugViewState::GetPolicy()!=hgl::render::DebugViewPolicy::Partial)
        return 43;
    {
        hgl::render::DebugViewPolicy parsed_policy=hgl::render::DebugViewPolicy::Strict;
        if(!hgl::render::ParseDebugViewPolicy("strict",parsed_policy)
           || parsed_policy!=hgl::render::DebugViewPolicy::Strict
           || !hgl::render::ParseDebugViewPolicy("partial",parsed_policy)
           || parsed_policy!=hgl::render::DebugViewPolicy::Partial
           || hgl::render::ParseDebugViewPolicy("unknown",parsed_policy)
           || hgl::strcmp(hgl::render::GetDebugViewPolicyName(hgl::render::DebugViewPolicy::Partial),"partial")!=0)
            return 44;
    }

    int owner=0,other_owner=0;
    hgl::render::vulkan::DebugViewState::RequestMode(DebugViewMode::WorldPosition);
    {
        char error_text[32];
        char detail_text[32];
        ::strcpy(error_text,"test_error");
        ::strcpy(detail_text,"test_detail");
        hgl::render::vulkan::DebugViewReport report;
        report.complete=false;
        report.skipped_batches=1;
        report.skipped_items=2;
        report.skipped_reason_count=1;
        ::strcpy(report.skipped_reasons[0].reason,"domain_not_standard_opaque");
        report.skipped_reasons[0].batches=1;
        report.skipped_reasons[0].items=2;
        hgl::render::vulkan::DebugViewState::SetStatus(&owner,DebugViewMode::WorldNormal,42,3,error_text,5,
                                           detail_text,&report);
        ::strcpy(error_text,"overwritten");
        ::strcpy(detail_text,"overwritten");
    }
    hgl::render::vulkan::DebugViewState::ClearStatus(&other_owner,true);
    if(hgl::render::vulkan::DebugViewState::GetRequestedMode()!=DebugViewMode::WorldPosition
       || hgl::render::vulkan::DebugViewState::GetAppliedMode()!=DebugViewMode::WorldNormal
       || hgl::render::vulkan::DebugViewState::GetTargetID()!=42
       || hgl::render::vulkan::DebugViewState::GetTrackedCount()!=5)
        return 13;
    {
        const hgl::AnsiString json=hgl::render::vulkan::DebugViewState::GetStatusJSON();
        if(json.FindString(hgl::AnsiString("\"policy\":\"partial\""))<0
           || json.FindString(hgl::AnsiString("\"complete\":false"))<0
           || json.FindString(hgl::AnsiString("\"error\":\"test_error\""))<0
           || json.FindString(hgl::AnsiString("\"error_detail\":\"test_detail\""))<0
           || json.FindString(hgl::AnsiString("\"skipped_batches\":1"))<0
           || json.FindString(hgl::AnsiString("\"skipped_items\":2"))<0
           || json.FindString(hgl::AnsiString("domain_not_standard_opaque"))<0)
            return 45;
    }
    hgl::render::vulkan::DebugViewState::ClearStatus(&owner,true);
    if(hgl::render::vulkan::DebugViewState::GetRequestedMode()!=DebugViewMode::Off
       || hgl::render::vulkan::DebugViewState::GetAppliedMode()!=DebugViewMode::Off
       || hgl::render::vulkan::DebugViewState::GetTargetID()!=0
       || hgl::render::vulkan::DebugViewState::GetTrackedCount()!=0)
        return 14;

    if(hgl::ecs::DebugViewPass::ClassifyBatchReject("domain_not_standard_opaque")
           !=hgl::ecs::DebugViewPass::BatchRejectClass::Unsupported
       || hgl::ecs::DebugViewPass::ClassifyBatchReject("non_triangle_primitive")
           !=hgl::ecs::DebugViewPass::BatchRejectClass::Unsupported
       || hgl::ecs::DebugViewPass::ClassifyBatchReject("pipeline_creation_failed")
           !=hgl::ecs::DebugViewPass::BatchRejectClass::Failed
       || hgl::ecs::DebugViewPass::ClassifyBatchReject("debug_recipe_build_failed")
           !=hgl::ecs::DebugViewPass::BatchRejectClass::Failed)
        return 46;

    // D1(U11)：`cull_identity` 首错发生在建目标/批次阶段时，`SetStatus(Off, error)`
    // 会把 requested 复位；下一帧 Off 路径的 ClearStatus 又抹掉 error 与 target_id，
    // 桥接侧只能看到 off/0 而丢失原因。last_error 必须活过逐帧清理，直到下次成功。
    hgl::render::vulkan::DebugViewState::RequestMode(DebugViewMode::CullIdentity);
    hgl::render::vulkan::DebugViewState::SetStatus(&owner,DebugViewMode::Off,0,0,"identity_format_unavailable",
                                       0,"identity_format_unavailable_detail");
    if(::strcmp(hgl::render::vulkan::DebugViewState::GetLastError().c_str(),
                "identity_format_unavailable")!=0)
        return 28;
    hgl::render::vulkan::DebugViewState::ClearStatus(&owner,false);
    if(hgl::render::vulkan::DebugViewState::GetTargetID()!=0
       || ::strcmp(hgl::render::vulkan::DebugViewState::GetLastError().c_str(),
                   "identity_format_unavailable")!=0)
        return 29;
    {
        const hgl::AnsiString json=hgl::render::vulkan::DebugViewState::GetStatusJSON();
        if(json.FindString(hgl::AnsiString("\"last_error\":\"identity_format_unavailable\""))<0
           || json.FindString(hgl::AnsiString("\"last_error_detail\":\"identity_format_unavailable_detail\""))<0)
            return 30;
    }
    hgl::render::vulkan::DebugViewState::SetStatus(&owner,DebugViewMode::CullIdentity,9,1,nullptr,3);
    if(!hgl::render::vulkan::DebugViewState::GetLastError().IsEmpty()
       || hgl::render::vulkan::DebugViewState::GetTargetID()!=9)
        return 31;
    hgl::render::vulkan::DebugViewState::ClearStatus(&owner,true);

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
    if(!BuildDebugViewRecipe(DebugViewMode::Wireframe,&meshlet_base,debug)
       || debug.domain!=MaterialDomain::DebugAttribute
       || debug.compile_defines.size()!=1
       || hgl::strcmp(debug.compile_defines[0].c_str(),
                      "HGL_DEBUG_VIEW_WIREFRAME")!=0)
        return 52;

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

    // DebugView 离屏目标与主交换链共用同一次提交，自身没有队列提交凭据：
    // 关闭/重建目标时必须把主目标的真实提交凭据交给 RenderTargetManager::Destroy，
    // 否则退休队列永远等不到完成证明，切换回 Alt+1 会逐帧报销毁失败；
    // 全屏/窗口 resize 后也会因旧尺寸目标无法销毁而无法重建。
    {
        hgl::AnsiString debug_pass_src;
        hgl::AnsiString rtm_src;
        hgl::AnsiString rtm_hdr;
        if(!ReadSourceFile(OS_TEXT("src/ecs/support/debug/DebugViewPass.cpp"),debug_pass_src)
           || !ReadSourceFile(OS_TEXT("src/Scene/module/RenderTargetManager.cpp"),rtm_src)
           || !ReadSourceFile(OS_TEXT("inc/hgl/scene/module/RenderTargetManager.h"),rtm_hdr))
            return 39;
        if(!SegmentContains(debug_pass_src,"bool DropWorld(","bool CreateTarget(",
                            "manager->Destroy(state->target,usage_token)"))
            return 40;
        if(CountOccurrences(debug_pass_src,
                            "DropWorld(world,&main->GetLastQueueSubmission())")!=2)
            return 41;
        if(!::strstr(debug_pass_src.c_str(),"ReplayAuxiliaryLayers(world,cmd,swapchain")
           || !::strstr(debug_pass_src.c_str(),"RenderOverlayReplay(cmd)")
           || !::strstr(debug_pass_src.c_str(),"color_old_layout")
           || !::strstr(debug_pass_src.c_str(),"world->GetSystem<LineRenderSystem>()")
           || !::strstr(debug_pass_src.c_str(),"world->GetSystem<TextRenderSystem>()")
           || !::strstr(debug_pass_src.c_str(),"world->GetSystem<PrimitiveUI2DRenderSystem>()"))
            return 47;
        if(!SegmentContains(rtm_src,"bool RenderTargetManager::Destroy(","\n}",
                            "usage_token && usage_token->IsValid()")
           || !SegmentContains(rtm_src,"bool RenderTargetManager::Destroy(","\n}",
                               "retired_targets_.Enqueue(rt, this, ReleaseTargetNow, token")
           || !::strstr(rtm_hdr.c_str(),
                        "bool Destroy(::hgl::render::vulkan::IRenderTarget *rt, const ::hgl::render::vulkan::GpuSubmissionToken *usage_token = nullptr);"))
            return 42;
        if(!::strstr(debug_pass_src.c_str(),"debug_pipeline_config.wireframe=true;")
           || !::strstr(debug_pass_src.c_str(),"debug_pipeline_config.line_width=1.0f;")
           || !::strstr(debug_pass_src.c_str(),"&entry.pipeline_config")
           || !::strstr(debug_pass_src.c_str(),"wireframe_raster_unavailable")
           || !::strstr(debug_pass_src.c_str(),
                        "EvaluateWireframeRaster(wire_fill_mode,wire_polygon_dynamic)"))
            return 53;
        hgl::AnsiString wire_shader_src;
        if(!ReadSourceFile(OS_TEXT("ShaderLibrary/domain/debug_attribute/debug_attribute.frag"),
                           wire_shader_src)
           || !::strstr(wire_shader_src.c_str(),"defined(HGL_DEBUG_VIEW_WIREFRAME)")
           || !::strstr(wire_shader_src.c_str(),"WriteMaterialOutput(vec4(1.0, 1.0, 1.0, 1.0));")
           || !::strstr(wire_shader_src.c_str(),"HGLApplyAlpha(EvalAlpha(si, fragDataIndexID));"))
            return 54;
    }

    return 0;
}

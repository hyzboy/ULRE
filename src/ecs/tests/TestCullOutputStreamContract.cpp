#include<hgl/render/planning/RenderPassSlot.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/cull/ModelBatchOutputPlanner.h>
#include<hgl/ecs/support/pipeline/PipelineMaterialRenderer.h>
#include<hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/core/render/ShaderProgramPipelineKey.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/scene/ubo/ModelExpansionArena.h>
#include<hgl/scene/impostor/ImpostorDemandConsumer.h>
#include<hgl/shader/contract/GpuCullContract.h>
#include<hgl/log/Log.h>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    bool Check(const bool condition,const char *message)
    {
        if(condition)
            return true;

        GLogError("[TestCullOutputStreamContract] %s",message);
        return false;
    }
}

int main()
{
    using hgl::ecs::RenderPassSlot;
    using hgl::ecs::GPUCullSystem;
    using hgl::ecs::BatchLayoutStaging;
    using hgl::ecs::CullOutputStreamMask;
    using hgl::scene::kModelExpansionHeaderBytes;
    using hgl::scene::ModelExpansionArena;
    using hgl::mtl::RootAddresses;
    using hgl::shader::contract::CullOutputStream;
    using hgl::shader::contract::CullPhaseMode;
    using hgl::shader::contract::DrawPassFlag;
    using hgl::shader::contract::MaterialDepthPrepassRole;
    using hgl::shader::contract::ModelExpansionHistoryFlag;
    using hgl::shader::contract::BatchDispatchFlag;

    hgl::mtl::ResolvedMaterialRenderState depth_state{};
    bool depth_role_classification_ok =
        hgl::ecs::ClassifyMaterialDepthPrepassRole(depth_state,true)
            == MaterialDepthPrepassRole::OpaqueDepthOnly;
    depth_state.alpha_test = true;
    depth_role_classification_ok &=
        hgl::ecs::ClassifyMaterialDepthPrepassRole(depth_state,true)
            == MaterialDepthPrepassRole::AlphaTestDepth;
    depth_state.alpha_test = false;
    depth_state.dither = true;
    depth_role_classification_ok &=
        hgl::ecs::ClassifyMaterialDepthPrepassRole(depth_state,true)
            == MaterialDepthPrepassRole::AlphaTestDepth;
    depth_state.dither = false;
    depth_state.pipeline_config.alpha_blend = true;
    depth_role_classification_ok &=
        hgl::ecs::ClassifyMaterialDepthPrepassRole(depth_state,true)
            == MaterialDepthPrepassRole::None;
    depth_state.pipeline_config.alpha_blend = false;
    depth_state.pipeline_config.depth_write = false;
    depth_role_classification_ok &=
        hgl::ecs::ClassifyMaterialDepthPrepassRole(depth_state,true)
            == MaterialDepthPrepassRole::None;
    depth_state.pipeline_config.depth_write = true;
    depth_state.pipeline_config.render_layer = hgl::mtl::RenderLayer::UI2D;
    depth_role_classification_ok &=
        hgl::ecs::ClassifyMaterialDepthPrepassRole(depth_state,true)
            == MaterialDepthPrepassRole::None
        && hgl::ecs::ClassifyMaterialDepthPrepassRole(depth_state,false)
            == MaterialDepthPrepassRole::None;
    if(!Check(depth_role_classification_ok,
              "only scene depth-writing opaque or alpha-test triangle materials may enter prepass"))
        return 1;

    const hgl::ecs::ShaderProgramPipelineKey no_depth_role{};
    const hgl::ecs::ShaderProgramPipelineKey opaque_depth_role(
        nullptr,nullptr,{},nullptr,nullptr,
        MaterialDepthPrepassRole::OpaqueDepthOnly);
    if(!Check(!(no_depth_role==opaque_depth_role)
               && (no_depth_role<opaque_depth_role
                   || opaque_depth_role<no_depth_role),
              "batch keys must not merge different depth-prepass roles"))
        return 1;

    hgl::ecs::MaterialRuntimePipelineTable pipeline_table;
    const hgl::ecs::EntityID table_test_id(123u,1u);
    const hgl::mtl::MaterialPipelineConfig forward_config{};
    hgl::mtl::MaterialPipelineConfig depth_config{};
    depth_config.depth_write = true;
    pipeline_table.Set(table_test_id,nullptr,nullptr,nullptr,forward_config);
    pipeline_table.SetDepthPrepass(
        table_test_id,nullptr,nullptr,MaterialDepthPrepassRole::AlphaTestDepth,nullptr,hgl::RenderPassHandle(),
        nullptr,nullptr,depth_config);
    pipeline_table.Set(table_test_id,nullptr,nullptr,nullptr,forward_config);
    if(!Check(pipeline_table.GetDepthPrepassRole(table_test_id,nullptr)
                  ==MaterialDepthPrepassRole::AlphaTestDepth
               && pipeline_table.GetDepthPrepassConfig(table_test_id,nullptr)
                  ==depth_config,
              "resolving the forward pipeline must preserve its depth-prepass cache entry"))
        return 1;

    bool billboard_shadow_eligibility_ok = true;
    {
        using namespace hgl::scene::ssbo;
        for (uint32_t size_index = 0u; size_index < 2u; ++size_index)
        {
            const auto size_mode = size_index == 0u
                ? InstanceSizeMode::World : InstanceSizeMode::FixedPixelSize;
            for (uint32_t orientation_index = 0u; orientation_index < 5u; ++orientation_index)
            {
                InstanceTransformBatchConfig cfg;
                cfg.orientation = static_cast<InstanceOrientationMode>(orientation_index);
                cfg.size = size_mode;
                if (ValidateInstanceTransformBatch(cfg) != InstanceTransformModeStatus::Ok)
                {
                    billboard_shadow_eligibility_ok = false;
                    continue;
                }
                const bool view_world = orientation_index != 0u && size_mode == InstanceSizeMode::World;
                if (hgl::ecs::InstanceRenderPipeline::SupportsReferenceViewShadowCasting(cfg)
                    != view_world
                 || hgl::ecs::InstanceRenderPipeline::SupportsShadowCasting(cfg)
                    != (orientation_index == 0u && size_mode == InstanceSizeMode::World))
                    billboard_shadow_eligibility_ok = false;
            }
        }
    }
    if(!Check(billboard_shadow_eligibility_ok,
              "only World-size view-dependent billboards opt into reference-view shadow casting; FixedPixelSize never qualifies")
     || !Check(RenderPassSlot::Main==0u && RenderPassSlot::Shadow==1u
           && RenderPassSlot::Count==2u,
              "view/material pass slots must remain Main=0, Shadow=1")
     || !Check(static_cast<uint32_t>(CullOutputStream::MainEarly)==0u
            && static_cast<uint32_t>(CullOutputStream::Shadow)==1u
            && static_cast<uint32_t>(CullOutputStream::MainLate)==2u
            && static_cast<uint32_t>(CullOutputStream::Count)==3u,
               "physical cull output streams must be three independent values")
     || !Check(GPUCullSystem::kCullOutputRows
                    == GPUCullSystem::kCullOutputStreamCount * GPUCullSystem::kMaxVisibleEntities
            && GPUCullSystem::kCullOutputCommandCount
                    == GPUCullSystem::kCullOutputStreamCount * GPUCullSystem::kBatchBlockStride
            && GPUCullSystem::OutputStreamCommandBase(CullOutputStream::MainEarly,3u)==3u
            && GPUCullSystem::OutputStreamCommandBase(CullOutputStream::Shadow,3u)
                    == GPUCullSystem::kBatchBlockStride+3u
            && GPUCullSystem::OutputStreamCommandBase(CullOutputStream::MainLate,3u)
                    == 2u*GPUCullSystem::kBatchBlockStride+3u
            && GPUCullSystem::kLateInstanceSectorOffset
                    == 2u * GPUCullSystem::kMaxVisibleEntities
            && GPUCullSystem::kLateMeshletWorkItemCapacity
                    == GPUCullSystem::kMaxVisibleEntities,
               "three-stream instance, command, and late-work-item capacities must stay isolated")
     || !Check(static_cast<uint32_t>(CullOutputStreamMask::EarlyOnly)==1u
            && static_cast<uint32_t>(CullOutputStreamMask::LateOnly)==2u
            && static_cast<uint32_t>(CullOutputStreamMask::EarlyAndLate)==3u,
               "main draw stream masks must support early, late, and combined routing")
     || !Check(static_cast<uint32_t>(CullPhaseMode::SinglePhase)==0u
            && static_cast<uint32_t>(CullPhaseMode::TwoPhaseEarly)==1u
            && static_cast<uint32_t>(CullPhaseMode::TwoPhaseLate)==2u,
               "cull phase modes must have stable shader contract values")
     || !Check(static_cast<uint32_t>(DrawPassFlag::EnableMeshletHiz)==1u
            && static_cast<uint32_t>(DrawPassFlag::LateStream)==2u,
               "draw pass flags must remain independent bit values")
     || !Check(static_cast<uint32_t>(ModelExpansionHistoryFlag::Valid)==1u,
               "history validity must use the stable arena history_flags bit")
     || !Check(static_cast<uint32_t>(MaterialDepthPrepassRole::None)==0u
            && static_cast<uint32_t>(MaterialDepthPrepassRole::OpaqueDepthOnly)==1u
            && static_cast<uint32_t>(MaterialDepthPrepassRole::AlphaTestDepth)==2u
            && static_cast<uint32_t>(BatchDispatchFlag::DepthPrepassRoleShift)==8u
            && static_cast<uint32_t>(BatchDispatchFlag::DepthPrepassRoleMask)==0x300u
            && BatchLayoutStaging::kDispatchFlagDepthPrepassRoleShift==8u
            && BatchLayoutStaging::kDispatchFlagDepthPrepassRoleMask==0x300u,
               "depth-prepass role and BatchInfo flag encoding must remain stable")
     || !Check(sizeof(RootAddresses)==92u
            && offsetof(RootAddresses,camera_row)==80u
            && offsetof(RootAddresses,draw_pass_flags)==84u
            && offsetof(RootAddresses,reference_camera_row)==88u,
               "RootAddresses must preserve its 92-byte push-constant layout")
     || !Check(sizeof(ModelExpansionArena)==144u
            && alignof(ModelExpansionArena)==16u
            && kModelExpansionHeaderBytes==144u
            && hgl::scene::kModelBatchDescFlagPresent==1u && hgl::scene::kModelBatchDescFlagExternal==2u
            && hgl::scene::kModelBatchDescFlagHasExtension==4u
            && (hgl::scene::kModelBatchDescFlagPresent & hgl::scene::kModelBatchDescFlagExternal)==0u
            && hgl::scene::kModelExpansionBatchMatrixCapacity==65536u
            && sizeof(hgl::scene::ModelBatchEntityDesc)==32u
            && sizeof(hgl::scene::ModelBatchExtensionDesc)==32u
            && alignof(hgl::scene::ModelBatchExtensionDesc)==16u
            && hgl::scene::kModelBatchExtensionVersion==1u
            && hgl::scene::kModelBatchExtensionVersionMask==0xFFFFu
            && hgl::scene::kModelBatchExtensionFlagValid==0x10000u
            && GPUCullSystem::GetExpansionBatchExtensionOffsetValue()%16u==0u
            && GPUCullSystem::GetExpansionSlotBytesValue()
                == GPUCullSystem::GetExpansionBatchExtensionOffsetValue()
                 + VkDeviceSize(hgl::scene::kModelExpansionBatchDescCount)*sizeof(hgl::scene::ModelBatchExtensionDesc)
            && sizeof(hgl::scene::ModelBatchDecision)==32u
            && alignof(hgl::scene::ModelBatchDecision)==16u
            && hgl::scene::kModelBatchDecisionLayoutVersion==1u
            && static_cast<uint32_t>(hgl::scene::ModelBatchDecisionState::Model)==0u
            && static_cast<uint32_t>(hgl::scene::ModelBatchDecisionState::Impostor)==2u
            && hgl::scene::ModelBatchClassifyParams{}.layout_version==1u
            && sizeof(hgl::scene::ModelBatchClassifyParams)==320u
            && alignof(hgl::scene::ModelBatchClassifyParams)==16u
            && offsetof(hgl::scene::ModelBatchClassifyParams,view_position)==272u
            && offsetof(hgl::scene::ModelBatchClassifyParams,view_forward)==288u
            && offsetof(hgl::scene::ModelBatchClassifyParams,view_projection_type)==304u
            && offsetof(hgl::scene::ModelBatchClassifyParams,view_projection)==64u
            && offsetof(hgl::scene::ModelBatchClassifyParams,instance_count)==176u
            && offsetof(hgl::scene::ModelBatchClassifyParams,topology_generation)==216u
            && offsetof(hgl::scene::ModelBatchClassifyParams,history_key)==232u
            && offsetof(hgl::scene::ModelBatchClassifyParams,history_write_addr)==264u
            && offsetof(hgl::scene::ModelBatchClassifyParams,row_capacity)==240u
            && offsetof(hgl::scene::ModelBatchClassifyParams,command_groups_x)==256u
            && hgl::scene::ModelBatchClassifyParams{}.command_groups_x==1u
            && sizeof(hgl::scene::impostor::ImpostorDemandHeader)==64u
            && offsetof(hgl::scene::impostor::ImpostorDemandHeader,subscription_ticket)==0u
            && offsetof(hgl::scene::impostor::ImpostorDemandHeader,producer_domain)==8u
            && offsetof(hgl::scene::impostor::ImpostorDemandHeader,topology_generation)==16u
            && offsetof(hgl::scene::impostor::ImpostorDemandHeader,binding_generation)==24u
            && offsetof(hgl::scene::impostor::ImpostorDemandHeader,sequence_generation)==32u
            && offsetof(hgl::scene::impostor::ImpostorDemandHeader,view_identity)==40u
            && offsetof(hgl::scene::impostor::ImpostorDemandHeader,layer_count)==48u
            && offsetof(hgl::scene::impostor::ImpostorDemandHeader,flags)==56u
            && hgl::scene::impostor::kImpostorDemandWireVersion==2u
            && sizeof(hgl::scene::impostor::ImpostorDemandPacket)==320u
            && alignof(hgl::scene::impostor::ImpostorDemandPacket)==16u
            && offsetof(hgl::scene::impostor::ImpostorDemandPacket,words)==64u
            && hgl::scene::impostor::kImpostorDemandMaxPackets==16u
            && hgl::scene::impostor::kImpostorDemandMaxLayers==2048u
            && hgl::scene::impostor::kImpostorDemandFrameBytes==5120u
            && hgl::scene::impostor::PlanImpostorDemandSlots(0u,99u).count==0u
            && hgl::scene::impostor::PlanImpostorDemandSlots(3u,99u).count==3u
            && hgl::scene::impostor::PlanImpostorDemandSlots(3u,99u).next_rotation==0u
            && hgl::scene::impostor::PlanImpostorDemandSlots(20u,0u).count==16u
            && hgl::scene::impostor::PlanImpostorDemandSlots(20u,0u).start==0u
            && hgl::scene::impostor::PlanImpostorDemandSlots(20u,0u).next_rotation==16u
            && hgl::scene::impostor::PlanImpostorDemandSlots(20u,16u).start==16u
            && hgl::scene::impostor::PlanImpostorDemandSlots(20u,16u).next_rotation==12u
            && hgl::scene::impostor::PlanImpostorDemandSlots(20u,12u).count==16u
            && offsetof(hgl::scene::ModelBatchClassifyParams,submission_version)==308u
            && offsetof(hgl::scene::ModelBatchClassifyParams,observation_addr)==312u
            && sizeof(hgl::scene::ModelBatchObservationRecord)==16u
            && alignof(hgl::scene::ModelBatchObservationRecord)==16u
            && static_cast<uint32_t>(hgl::scene::ModelBatchObservationIntent::Invalid)==0u
            && static_cast<uint32_t>(hgl::scene::ModelBatchObservationIntent::Model)==1u
            && static_cast<uint32_t>(hgl::scene::ModelBatchObservationIntent::Transition)==2u
            && static_cast<uint32_t>(hgl::scene::ModelBatchObservationIntent::Far)==3u
            && hgl::scene::kModelBatchObservationFlagValid==1u
            && hgl::scene::kModelBatchObservationFlagVisible==2u
            && hgl::scene::kModelBatchExtensionTableOffsetFromDesc==7864320u
            && hgl::scene::kModelBatchExtensionFlagDrawable==(1u<<17)
            && hgl::scene::kModelBatchDecisionVersionShift==2u
            && hgl::scene::kModelBatchDecisionHistoryStateMask==3u
            && hgl::scene::kModelBatchGpuCounterCount
                == hgl::scene::kModelBatchGpuMaxClassifyBatches * hgl::scene::kModelBatchGpuCountersPerRequest
            && hgl::scene::kModelBatchGpuCountersPerRequest==2u
            && hgl::scene::kModelBatchProxyMeshGroupsX==1u
            && hgl::scene::kModelBatchReasonProxyRowFailed==8u
            && offsetof(hgl::scene::ModelBatchEntityDesc,matrix_count)==12u
            && offsetof(hgl::scene::ModelBatchEntityDesc,flags)==28u
            && offsetof(ModelExpansionArena,part_history_read_addr)==48u
            && offsetof(ModelExpansionArena,late_l2w_base_row)==80u
            && offsetof(ModelExpansionArena,late_instance_sector_offset)==88u
            && offsetof(ModelExpansionArena,shadow_l2w_base_row)==92u
            && offsetof(ModelExpansionArena,cluster_lod_early_addr)==96u
            && offsetof(ModelExpansionArena,cluster_lod_late_addr)==104u,
               "ModelExpansionArena extended fields must fit the aligned frame-slot header"))
        return 1;

    {
        GPUCullSystem cull;
        const uint32_t capacity = hgl::scene::kModelExpansionBatchMatrixCapacity;
        hgl::ValueArray<hgl::math::Matrix4f> mats;
        mats.Resize(static_cast<int>(capacity));
        const bool filled = mats.GetCount() == static_cast<int>(capacity) && mats.GetData() != nullptr;
        cull.ResetModelBatches();
        const bool reject_over = !cull.SetModelBatchMatrices(0u, 0u, mats.GetData(), capacity + 1u, nullptr);
        const bool accept_full = cull.SetModelBatchMatrices(0u, 0u, mats.GetData(), capacity, nullptr);
        const bool reject_second = !cull.SetModelBatchMatrices(0u, 1u, mats.GetData(), 1u, nullptr);
        const bool reject_null = !cull.SetModelBatchMatrices(0u, 2u, nullptr, 1u, nullptr);
        const bool reject_ext_over = !cull.SetModelBatchExternalMatrices(0u, 3u, 0x1000u, capacity + 1u, 0u);
        const bool accept_ext = cull.SetModelBatchExternalMatrices(0u, 3u, 0x1000u, 4u, 0u);
        hgl::scene::ModelBatchExtensionDesc extension{};
        extension.decision_addr = 0x2000u;
        extension.max_rows = 4u;
        extension.version_flags = hgl::scene::kModelBatchExtensionVersion
                                | hgl::scene::kModelBatchExtensionFlagValid;
        const bool reject_extension_before_batch = !cull.SetModelBatchExtension(0u, 4u, extension);
        const bool accept_extension = cull.SetModelBatchExtension(0u, 3u, extension);
        hgl::scene::ModelBatchExtensionDesc wrong_version = extension;
        wrong_version.version_flags = hgl::scene::kModelBatchExtensionVersion + 1u;
        const bool reject_extension_version = !cull.SetModelBatchExtension(0u, 3u, wrong_version);
        cull.ResetModelBatches();
        const auto reserve_first = cull.ReserveModelBatchOutput(0u, 2u, 2u);
        const auto reserve_second = cull.ReserveModelBatchOutput(0u, 2u, 2u);
        const bool usage_accumulated = cull.GetModelBatchOutputUsage().instance_rows == 8u
                                    && cull.GetModelBatchOutputUsage().segments == 2u;
        cull.ResetModelBatches();
        const bool usage_reset = cull.GetModelBatchOutputUsage().instance_rows == 0u
                              && cull.GetModelBatchOutputUsage().segments == 0u;
        if (!Check(filled && reject_over && accept_full && reject_second && reject_null
                   && reject_ext_over && accept_ext && reject_extension_before_batch
                   && accept_extension && reject_extension_version
                   && reserve_first.result == hgl::ecs::ModelBatchReserveResult::Ok
                   && reserve_second.result == hgl::ecs::ModelBatchReserveResult::Ok
                   && usage_accumulated && usage_reset,
                   "model batch capacity must reject per-batch overflow, aggregate overflow, null matrices and invalid extension rows"))
            return 1;
        GLogInfo("[TestCullOutputStreamContract] model batch capacity checks passed (capacity=%u)", capacity);
    }

    {
        GPUCullSystem cull;
        cull.ResetModelBatches();
        hgl::scene::ModelBatchExtensionDesc ext0{};
        ext0.decision_addr = 0x3000u;
        ext0.max_rows = 2u;
        ext0.version_flags = hgl::scene::kModelBatchExtensionVersion
                           | hgl::scene::kModelBatchExtensionFlagValid;
        hgl::scene::ModelBatchExtensionDesc ext1 = ext0;
        ext1.decision_addr = 0x4000u;
        ext1.max_rows = 3u;
        const bool sep0 = cull.SetModelBatchExternalMatrices(0u, 3u, 0x1000u, 2u, 0u)
                       && cull.SetModelBatchExtension(0u, 3u, ext0);
        const bool sep1 = cull.SetModelBatchExternalMatrices(1u, 3u, 0x2000u, 4u, 0u)
                       && cull.SetModelBatchExtension(1u, 3u, ext1);
        const auto reserve0 = cull.ReserveModelBatchOutput(0u, 2u, 2u);
        const auto reserve1 = cull.ReserveModelBatchOutput(1u, 1u, 2u);
        cull.ResetModelBatches(1u);
        hgl::scene::ModelBatchExtensionDesc got0{};
        hgl::scene::ModelBatchExtensionDesc got1{};
        const bool p0_preserved = cull.GetModelBatchExtension(0u, 3u, got0)
                               && got0.decision_addr == 0x3000u && got0.max_rows == 2u
                               && (got0.version_flags & hgl::scene::kModelBatchExtensionFlagValid) != 0u
                               && cull.GetModelBatchOutputUsage(0u).instance_rows == 4u;
        const bool p1_cleared = cull.GetModelBatchExtension(1u, 3u, got1)
                             && (got1.version_flags & hgl::scene::kModelBatchExtensionFlagValid) == 0u
                             && cull.GetModelBatchOutputUsage(1u).instance_rows == 0u;
        cull.ResetModelBatches();
        if (!Check(sep0 && sep1
                && reserve0.result == hgl::ecs::ModelBatchReserveResult::Ok
                && reserve1.result == hgl::ecs::ModelBatchReserveResult::Ok
                && p0_preserved && p1_cleared,
                   "per-pass model batch staging must isolate descriptors, extensions and usage"))
            return 1;
        GLogInfo("[TestCullOutputStreamContract] per-pass model batch staging checks passed");
    }

    {
        hgl::ecs::ModelBatchOutputEnvelope envelope{};
        hgl::ecs::ModelBatchOutputUsage usage{};
        const auto reject_zero = hgl::ecs::PlanModelBatchOutput(2u, 0u, envelope, usage);
        const auto reject_over = hgl::ecs::PlanModelBatchOutput(
            hgl::scene::kModelExpansionBatchMatrixCapacity + 1u, 1u, envelope, usage);
        const auto ok = hgl::ecs::PlanModelBatchOutput(2u, 3u, envelope, usage);
        hgl::ecs::ModelBatchOutputUsage snapshot = usage;
        envelope.max_indirect_rows_per_segment = 2u;
        const auto segmented = hgl::ecs::PlanModelBatchOutput(5u, 1u, envelope, usage);
        envelope.max_l2w_rows = 8u;
        const auto rejected = hgl::ecs::PlanModelBatchOutput(1u, 4u, envelope, usage);
        if (!Check(reject_zero.result == hgl::ecs::ModelBatchReserveResult::CapacityExceeded
                && reject_over.result == hgl::ecs::ModelBatchReserveResult::CapacityExceeded
                && ok.result == hgl::ecs::ModelBatchReserveResult::Ok
                && ok.model_row_count == 6u && ok.proxy_row_count == 2u && ok.segment_count == 1u
                && ok.model_drawable && ok.proxy_drawable
                && snapshot.instance_rows == 6u && snapshot.l2w_rows == 6u
                && segmented.result == hgl::ecs::ModelBatchReserveResult::Ok
                && segmented.segment_count == 3u && segmented.rows_per_segment == 2u
                && usage.instance_rows == 11u && usage.segments == 4u
                && rejected.result == hgl::ecs::ModelBatchReserveResult::CapacityExceeded
                && !rejected.model_drawable && usage.instance_rows == 11u && usage.segments == 4u,
                   "model batch output planning enforces 64-bit capacity, segment splitting and no truncation"))
            return 1;
        if (!Check(ok.decision_offset == 0u && ok.proxy_row_offset == 0u && ok.command_offset == 0u
                && segmented.decision_offset == 2u && segmented.proxy_row_offset == 2u
                && segmented.command_offset == 1u && usage.decision_rows == 7u
                && usage.proxy_rows == 7u,
                   "model batch reservations must expose non-overlapping decision/proxy/command offsets"))
            return 1;
        hgl::ecs::ModelBatchOutputEnvelope limited{};
        hgl::ecs::ModelBatchOutputUsage limited_usage{};
        limited.max_decision_rows = 3u;
        const auto fits = hgl::ecs::PlanModelBatchOutput(3u, 1u, limited, limited_usage);
        const auto decision_reject = hgl::ecs::PlanModelBatchOutput(1u, 1u, limited, limited_usage);
        limited.max_proxy_rows = 4u;
        limited.max_decision_rows = 8u;
        const auto proxy_reject = hgl::ecs::PlanModelBatchOutput(2u, 1u, limited, limited_usage);
        limited.max_proxy_rows = 8u;
        limited.max_segments = 1u;
        const auto segment_reject = hgl::ecs::PlanModelBatchOutput(1u, 1u, limited, limited_usage);
        if (!Check(fits.result == hgl::ecs::ModelBatchReserveResult::Ok
                && decision_reject.result == hgl::ecs::ModelBatchReserveResult::CapacityExceeded
                && proxy_reject.result == hgl::ecs::ModelBatchReserveResult::CapacityExceeded
                && segment_reject.result == hgl::ecs::ModelBatchReserveResult::CapacityExceeded
                && limited_usage.decision_rows == 3u && limited_usage.proxy_rows == 3u
                && limited_usage.segments == 1u,
                   "decision, proxy and segment regions must reject overflow without mutating usage"))
            return 1;
        // C6a: every bounded output stream rejects short buffers without
        // consuming budget or truncating the batch.
        const auto rejects_short = [](uint32_t instance_count, uint32_t parts,
                                      auto adjust) -> bool
        {
            hgl::ecs::ModelBatchOutputEnvelope env{};
            hgl::ecs::ModelBatchOutputUsage usage{};
            adjust(env);
            const auto result = hgl::ecs::PlanModelBatchOutput(instance_count, parts, env, usage);
            return result.result == hgl::ecs::ModelBatchReserveResult::CapacityExceeded
                && !result.model_drawable && !result.proxy_drawable
                && usage.instance_rows == 0u && usage.decision_rows == 0u
                && usage.proxy_rows == 0u && usage.segments == 0u;
        };
        const bool short_streams =
            rejects_short(2u, 3u, [](hgl::ecs::ModelBatchOutputEnvelope &e) { e.max_instance_rows = 5u; })
         && rejects_short(2u, 3u, [](hgl::ecs::ModelBatchOutputEnvelope &e) { e.max_l2w_rows = 5u; })
         && rejects_short(2u, 3u, [](hgl::ecs::ModelBatchOutputEnvelope &e) { e.max_material_rows = 5u; })
         && rejects_short(2u, 3u, [](hgl::ecs::ModelBatchOutputEnvelope &e) { e.max_custom_rows = 5u; })
         && rejects_short(2u, 3u, [](hgl::ecs::ModelBatchOutputEnvelope &e) { e.max_decision_rows = 1u; })
         && rejects_short(2u, 3u, [](hgl::ecs::ModelBatchOutputEnvelope &e) { e.max_proxy_rows = 1u; })
         && rejects_short(6u, 1u, [](hgl::ecs::ModelBatchOutputEnvelope &e)
                             { e.max_indirect_rows_per_segment = 2u; e.max_segments = 2u; })
         && rejects_short(2u, 1u, [](hgl::ecs::ModelBatchOutputEnvelope &e) { e.max_indirect_rows_per_segment = 0u; })
         && rejects_short(2u, 1u, [](hgl::ecs::ModelBatchOutputEnvelope &e) { e.max_proxy_rows = 0u; });
        if (!Check(short_streams,
                "model batch output planner rejects each short output stream without partial reservation"))
            return 1;
        // I42-H2: exact instance-count/command boundaries and cumulative batches.
        hgl::ecs::ModelBatchOutputEnvelope large{};
        large.max_instance_rows = 400000u;
        large.max_l2w_rows = 400000u;
        large.max_material_rows = 400000u;
        large.max_custom_rows = 400000u;
        large.max_decision_rows = 200000u;
        large.max_proxy_rows = 200000u;
        hgl::ecs::ModelBatchOutputUsage b65535{};
        hgl::ecs::ModelBatchOutputUsage b65536{};
        hgl::ecs::ModelBatchOutputUsage b65537{};
        hgl::ecs::ModelBatchOutputUsage forest_usage{};
        const auto r65535 = hgl::ecs::PlanModelBatchOutput(65535u, 1u, large, b65535);
        const auto r65536 = hgl::ecs::PlanModelBatchOutput(65536u, 1u, large, b65536);
        const auto r65537 = hgl::ecs::PlanModelBatchOutput(65537u, 1u, large, b65537);
        const auto rforest = hgl::ecs::PlanModelBatchOutput(1024u, 4u, large, forest_usage);
        const auto rone = hgl::ecs::PlanModelBatchOutput(1u, 1u, large, forest_usage);
        const auto rzero = hgl::ecs::PlanModelBatchOutput(0u, 1u, large, forest_usage);
        hgl::ecs::ModelBatchOutputEnvelope default_env{};
        hgl::ecs::ModelBatchOutputUsage parts_usage{};
        const auto rparts_exact = hgl::ecs::PlanModelBatchOutput(1024u, 40u, default_env, parts_usage);
        const auto rparts_over = hgl::ecs::PlanModelBatchOutput(1024u, 41u, default_env, parts_usage);
        const uint64_t parts_rows_after_exact = parts_usage.instance_rows;
        hgl::ecs::ModelBatchOutputEnvelope cumulative = large;
        cumulative.max_instance_rows = 50000u;
        cumulative.max_l2w_rows = 50000u;
        cumulative.max_material_rows = 50000u;
        cumulative.max_custom_rows = 50000u;
        cumulative.max_decision_rows = 50000u;
        cumulative.max_proxy_rows = 50000u;
        hgl::ecs::ModelBatchOutputUsage cum_usage{};
        const auto cum_a = hgl::ecs::PlanModelBatchOutput(40960u, 1u, cumulative, cum_usage);
        const auto cum_b = hgl::ecs::PlanModelBatchOutput(40960u, 1u, cumulative, cum_usage);
        const uint64_t cum_rows_before_reject = cum_usage.instance_rows;
        const auto cum_c = hgl::ecs::PlanModelBatchOutput(9040u, 1u, cumulative, cum_usage);
        if (!Check(r65535.result == hgl::ecs::ModelBatchReserveResult::Ok
                && r65535.segment_count == 1u && r65535.rows_per_segment == 65535u
                && r65536.result == hgl::ecs::ModelBatchReserveResult::Ok
                && r65536.segment_count == 2u && r65536.rows_per_segment == 65535u
                && r65537.result == hgl::ecs::ModelBatchReserveResult::CapacityExceeded
                && b65537.instance_rows == 0u
                && rforest.result == hgl::ecs::ModelBatchReserveResult::Ok
                && rforest.model_row_count == 4096u
                && rone.result == hgl::ecs::ModelBatchReserveResult::Ok
                && rzero.result == hgl::ecs::ModelBatchReserveResult::CapacityExceeded
                && rparts_exact.result == hgl::ecs::ModelBatchReserveResult::Ok
                && rparts_exact.model_row_count == 40960u
                && rparts_over.result == hgl::ecs::ModelBatchReserveResult::CapacityExceeded
                && parts_usage.instance_rows == parts_rows_after_exact
                && forest_usage.instance_rows == 4097u
                && cum_a.result == hgl::ecs::ModelBatchReserveResult::Ok
                && cum_b.result == hgl::ecs::ModelBatchReserveResult::CapacityExceeded
                && cum_usage.instance_rows == cum_rows_before_reject
                && cum_c.result == hgl::ecs::ModelBatchReserveResult::Ok
                && cum_usage.instance_rows == 50000u,
                   "I42-H2 covers zero/one/forest, 65535/65536/65537, multi-part and cumulative batch boundaries"))
        {
            GLogInfo("[TestCullOutputStreamContract] I42-H2 boundaries "
                     "65535(seg=%u,rows=%u) 65536(seg=%u,rows=%u) 65537=%u forest_rows=%llu "
                     "parts_over=%u cum_rows=%llu",
                     r65535.segment_count, r65535.rows_per_segment,
                     r65536.segment_count, r65536.rows_per_segment,
                     static_cast<uint32_t>(r65537.result),
                     (unsigned long long)rforest.model_row_count,
                     static_cast<uint32_t>(rparts_over.result),
                     (unsigned long long)cum_usage.instance_rows);
        }
        GLogInfo("[TestCullOutputStreamContract] model batch output planner checks passed");
    }

    {
        using namespace hgl::scene::impostor;
        bool demand_ok = true;
        auto make_packet = [](uint64_t ticket, uint64_t domain, uint64_t view,
                              uint64_t topology, uint64_t binding, uint64_t sequence,
                              uint32_t layer, bool requested) -> ImpostorDemandPacket
        {
            ImpostorDemandPacket packet{};
            packet.header.subscription_ticket = ticket;
            packet.header.producer_domain = domain;
            packet.header.view_identity = view;
            packet.header.topology_generation = topology;
            packet.header.binding_generation = binding;
            packet.header.sequence_generation = sequence;
            packet.header.layer_count = 64u;
            packet.header.flags =
                kImpostorDemandWireVersion << kImpostorDemandWireVersionShift;
            if (requested)
            {
                packet.words[layer >> 5u] |= 1u << (layer & 31u);
                packet.header.requested_count = 1u;
                packet.header.flags |= kImpostorDemandFlagRequested;
            }
            return packet;
        };
        auto make_subscription = [](uint64_t domain, uint64_t ticket, uint64_t source,
                                    uint64_t view, uint64_t topology, uint64_t binding)
            -> ImpostorDemandSubscription
        {
            ImpostorDemandSubscription sub{};
            sub.producer_domain = domain;
            sub.subscription_ticket = ticket;
            sub.source_id = source;
            sub.view_identity = view;
            sub.topology_generation = topology;
            sub.binding_generation = binding;
            sub.layer_count = 64u;
            return sub;
        };

        ImpostorDemandTicketRegistry registry_a;
        ImpostorDemandTicketRegistry registry_b;
        const uint64_t domain_a = registry_a.GetProducerDomain();
        const uint64_t domain_b = registry_b.GetProducerDomain();
        ImpostorDemandSubscriptionKey key_a{};
        key_a.source_id = 900u;
        key_a.world_identity = 1u;
        key_a.entity_identity = 10u;
        key_a.observer_identity = 101u;
        key_a.topology_generation = 1u;
        key_a.binding_generation = 1u;
        key_a.layout_identity = 1u;
        key_a.layer_count = 64u;
        ImpostorDemandSubscriptionKey key_b = key_a;
        key_b.entity_identity = 11u;
        key_b.binding_generation = 2u;
        const uint64_t ticket_a = registry_a.GetOrCreate(key_a);
        const uint64_t ticket_b = registry_a.GetOrCreate(key_b);
        const uint64_t ticket_a_again = registry_a.GetOrCreate(key_a);
        ImpostorDemandSubscriptionKey key_c = key_a;
        key_c.world_identity = 2u;
        const uint64_t ticket_c = registry_a.GetOrCreate(key_c);
        demand_ok = Check(domain_a != 0u && domain_b != 0u && domain_a != domain_b
                && ticket_a != 0u && ticket_b != 0u && ticket_c != 0u
                && ticket_a != ticket_b && ticket_a != ticket_c && ticket_b != ticket_c
                && ticket_a_again == ticket_a && registry_a.GetActiveCount() == 3u
                && registry_a.GetOrCreate(ImpostorDemandSubscriptionKey{}) == 0u,
                "ticket registry assigns unique stable tickets per full subscription key and producer domain") && demand_ok;
        uint64_t seq_a1 = 0u, seq_a2 = 0u, seq_b1 = 0u, seq_b2 = 0u;
        demand_ok = Check(registry_a.NextSequence(ticket_a, seq_a1) && seq_a1 == 1u
                && registry_a.NextSequence(ticket_a, seq_a2) && seq_a2 == 2u
                && registry_a.NextSequence(ticket_b, seq_b1) && seq_b1 == 1u
                && registry_a.NextSequence(ticket_b, seq_b2) && seq_b2 == 2u,
                "packet sequences advance independently per ticket") && demand_ok;
        ImpostorDemandSubscription ticket_b_sub{};
        demand_ok = Check(registry_a.MakeSubscription(ticket_b, ticket_b_sub)
                && ticket_b_sub.producer_domain == domain_a
                && ticket_b_sub.subscription_ticket == ticket_b
                && ticket_b_sub.source_id == key_b.source_id
                && ticket_b_sub.view_identity == key_b.observer_identity
                && ticket_b_sub.binding_generation == key_b.binding_generation,
                "producer ticket resolves to full subscription identity") && demand_ok;
        demand_ok = Check(registry_a.Release(ticket_a)
                && !registry_a.Release(ticket_a)
                && !registry_a.MakeSubscription(ticket_a, ticket_b_sub)
                && registry_a.MakeSubscription(ticket_b, ticket_b_sub)
                && registry_a.GetActiveCount() == 2u,
                "releasing one ticket leaves sibling subscriptions active") && demand_ok;
        const uint64_t ticket_a_reborn = registry_a.GetOrCreate(key_a);
        demand_ok = Check(ticket_a_reborn != 0u && ticket_a_reborn != ticket_a
                && ticket_a_reborn != ticket_b && ticket_a_reborn != ticket_c,
                "released subscription IDs are never reissued") && demand_ok;

        ImpostorDemandConsumer consumer;
        const uint64_t domain_d = domain_b + 1000u;
        demand_ok = Check(consumer.RegisterSubscription(make_subscription(
                        domain_a, ticket_b, 900u, 101u, 1u, 2u))
                && consumer.RegisterSubscription(make_subscription(
                        domain_a, ticket_c, 900u, 101u, 1u, 1u))
                && consumer.RegisterSubscription(make_subscription(
                        domain_d, ticket_b, 900u, 101u, 1u, 2u))
                && consumer.GetEntryCount() == 3u
                && !consumer.RegisterSubscription(make_subscription(
                        domain_a, ticket_b, 900u, 101u, 1u, 2u)),
                "consumer registers same source/view under distinct tickets and producer domains") && demand_ok;

        ImpostorDemandPacket first[3] = {
            make_packet(ticket_b, domain_a, 101u, 1u, 2u, 1u, 3u, true),
            make_packet(ticket_c, domain_a, 101u, 1u, 1u, 1u, 5u, true),
            make_packet(ticket_b, domain_d, 101u, 1u, 2u, 1u, 7u, true) };
        demand_ok = Check(consumer.ApplyRound(first, 3u)
                && consumer.Find(domain_a, ticket_b)->IsRequested(3u)
                && consumer.Find(domain_a, ticket_c)->IsRequested(5u)
                && consumer.Find(domain_d, ticket_b)->IsRequested(7u),
                "same-source/view batches and same numeric ticket in another domain update independently") && demand_ok;
        ImpostorDemandPacket update[1] = {
            make_packet(ticket_b, domain_a, 101u, 1u, 2u, 2u, 4u, true) };
        demand_ok = Check(consumer.ApplyRound(update, 1u)
                && consumer.Find(domain_a, ticket_b)->header.sequence_generation == 2u
                && consumer.Find(domain_a, ticket_b)->IsRequested(4u)
                && !consumer.Find(domain_a, ticket_b)->IsRequested(3u)
                && consumer.Find(domain_a, ticket_c)->IsRequested(5u)
                && consumer.Find(domain_d, ticket_b)->IsRequested(7u),
                "missing packets preserve older per-ticket demand") && demand_ok;
        ImpostorDemandPacket empty[1] = {
            make_packet(ticket_b, domain_a, 101u, 1u, 2u, 3u, 0u, false) };
        demand_ok = Check(consumer.ApplyRound(empty, 1u)
                && consumer.Find(domain_a, ticket_b)->header.sequence_generation == 3u
                && !consumer.Find(domain_a, ticket_b)->IsRequested(4u)
                && consumer.Find(domain_a, ticket_c)->IsRequested(5u)
                && consumer.Find(domain_d, ticket_b)->IsRequested(7u),
                "explicit empty packet clears only its own ticket demand") && demand_ok;
        ImpostorDemandPacket mixed_bad[2] = {
            make_packet(ticket_b, domain_a, 101u, 1u, 2u, 5u, 9u, true),
            make_packet(ticket_c, domain_a, 101u, 99u, 1u, 2u, 6u, true) };
        demand_ok = Check(!consumer.ApplyRound(mixed_bad, 2u)
                && consumer.Find(domain_a, ticket_b)->header.sequence_generation == 3u
                && consumer.Find(domain_a, ticket_c)->header.sequence_generation == 1u,
                "identity mismatch rejects the whole round without partial update") && demand_ok;
        ImpostorDemandPacket duplicate[2] = {
            make_packet(ticket_b, domain_a, 101u, 1u, 2u, 4u, 8u, true),
            make_packet(ticket_b, domain_a, 101u, 1u, 2u, 5u, 7u, true) };
        demand_ok = Check(!consumer.ApplyRound(duplicate, 2u)
                && consumer.Find(domain_a, ticket_b)->header.sequence_generation == 3u,
                "duplicate ticket packets reject the round") && demand_ok;
        ImpostorDemandPacket stale = make_packet(ticket_b, domain_a, 101u, 1u, 2u, 3u, 8u, true);
        demand_ok = Check(!consumer.ApplyRound(&stale, 1u),
                "duplicate/out-of-order sequence per ticket is rejected") && demand_ok;
        ImpostorDemandPacket old_wire = make_packet(ticket_b, domain_a, 101u, 1u, 2u, 7u, 8u, true);
        old_wire.header.flags = kImpostorDemandFlagRequested;
        ImpostorDemandPacket corrupt = make_packet(ticket_b, domain_a, 101u, 1u, 2u, 7u, 8u, true);
        corrupt.header.requested_count = 2u;
        ImpostorDemandPacket unknown_ticket = make_packet(ticket_a, domain_a, 101u, 1u, 1u, 1u, 8u, true);
        demand_ok = Check(!consumer.ApplyRound(&old_wire, 1u)
                && !consumer.ApplyRound(&corrupt, 1u)
                && !consumer.ApplyRound(&unknown_ticket, 1u)
                && consumer.Find(domain_a, ticket_b)->header.sequence_generation == 3u,
                "unversioned wire, corrupt bitmap and unknown tickets are rejected") && demand_ok;
        demand_ok = Check(consumer.UnregisterSubscription(domain_a, ticket_b)
                && consumer.Find(domain_a, ticket_b) == nullptr
                && consumer.Find(domain_a, ticket_c) != nullptr
                && consumer.Find(domain_d, ticket_b) != nullptr,
                "ticket cancellation removes only that subscription") && demand_ok;
        ImpostorDemandPacket late_canceled =
            make_packet(ticket_b, domain_a, 101u, 1u, 2u, 100u, 3u, true);
        demand_ok = Check(!consumer.ApplyRound(&late_canceled, 1u)
                && consumer.Find(domain_a, ticket_b) == nullptr
                && !consumer.RegisterSubscription(make_subscription(
                        domain_a, ticket_b, 900u, 101u, 1u, 2u)),
                "late higher-sequence packet or re-registration cannot resurrect a canceled ticket") && demand_ok;
        ImpostorDemandPacket fresh_ticket = make_packet(ticket_a_reborn, domain_a, 101u, 1u, 1u, 1u, 2u, true);
        demand_ok = Check(consumer.RegisterSubscription(make_subscription(
                        domain_a, ticket_a_reborn, 900u, 101u, 1u, 1u))
                && consumer.ApplyRound(&fresh_ticket, 1u)
                && consumer.Find(domain_a, ticket_a_reborn)->IsRequested(2u),
                "new ticket for the same source/view starts with its own sequence domain") && demand_ok;
        demand_ok = Check(consumer.UnregisterSource(domain_a, 900u) == 2u
                && consumer.Find(domain_a, ticket_c) == nullptr
                && consumer.Find(domain_a, ticket_a_reborn) == nullptr
                && consumer.Find(domain_d, ticket_b) != nullptr,
                "source cancellation removes only that domain/source tickets") && demand_ok;
        if (!Check(demand_ok, "demand consumer transaction contract"))
            return 1;
        GLogInfo("[TestCullOutputStreamContract] demand consumer round/invalidation checks passed");
    }

    {
        using namespace hgl::ecs;
        ObserverViewSnapshot snapshot{};
        snapshot.valid = true;
        snapshot.world_identity = 3u;
        snapshot.observer_identity = 41u;
        snapshot.logical_view_identity = 0x12345678ull;
        snapshot.outer_epoch = 9u;
        ShadowObservationOwner owner{};
        owner.explicit_owner = true;
        owner.valid = true;
        owner.owner_identity = 77u;
        owner.outer_epoch = 9u;
        owner.observer_view_identity = snapshot.logical_view_identity;
        owner.cascade_index = 2u;
        owner.cascade_count = 4u;
        owner.pass_kind = 0u;
        ShadowObservationOwner wrong_epoch = owner;
        wrong_epoch.outer_epoch = 8u;
        ShadowObservationOwner wrong_view = owner;
        wrong_view.observer_view_identity = 0x9999u;
        ShadowObservationOwner wrong_cascade = owner;
        wrong_cascade.cascade_index = 4u;
        ShadowObservationOwner no_owner = owner;
        no_owner.explicit_owner = false;
        RenderPassScopeState scope;
        scope.SetObserverViewSnapshot(snapshot);
        scope.BeginRoute(RenderPassRoute::ShadowMap);
        scope.SetShadowObservationOwner(owner);
        const bool owner_ok = IsShadowObservationOwnerCompatible(snapshot, owner)
            && !IsShadowObservationOwnerCompatible(snapshot, wrong_epoch)
            && !IsShadowObservationOwnerCompatible(snapshot, wrong_view)
            && !IsShadowObservationOwnerCompatible(snapshot, wrong_cascade)
            && !IsShadowObservationOwnerCompatible(snapshot, no_owner)
            && scope.HasShadowObservationOwner()
            && scope.GetShadowObservationOwner().cascade_index == 2u
            && scope.GetObserverViewSnapshot().outer_epoch == 9u;
        scope.BeginRoute(RenderPassRoute::CardShadowLayer1);
        const bool layer_reset_ok = !scope.HasShadowObservationOwner()
            && scope.GetObserverViewSnapshot().logical_view_identity
                == snapshot.logical_view_identity;
        if (!Check(owner_ok && layer_reset_ok,
                "shadow observation owner requires matching outer epoch/view/owner/cascade; nested route keeps inherited observer snapshot and clears owner"))
            return 1;
        const uint64_t owner_id = ComputeShadowObservationOwnerIdentity(snapshot.observer_identity);
        const uint64_t owner_id_repeat = ComputeShadowObservationOwnerIdentity(snapshot.observer_identity);
        const uint64_t owner_id_index = ComputeShadowObservationOwnerIdentity(41u + 1u);
        const uint64_t owner_id_generation = ComputeShadowObservationOwnerIdentity(
            (snapshot.observer_identity & 0xffffffffull) | (2ull << 32u));
        const bool stable_owner_id_ok = owner_id != 0u
            && owner_id == owner_id_repeat
            && owner_id != owner_id_index
            && owner_id != owner_id_generation
            && ComputeShadowObservationOwnerIdentity(0u) == 0u;
        if (!Check(stable_owner_id_ok,
                "shadow owner identity binds stable observer entity index and generation"))
            return 1;
        GLogInfo("[TestCullOutputStreamContract] F1 observer authority and shadow owner validation passed");
    }

    {
        using namespace hgl::ecs;
        GPUCullSystem::ShadowProxyEligibilityInputs base{};
        base.ordinary_shadow_pass = true;
        base.world_size = true;
        base.pure_far = true;
        base.observation_valid = true;
        base.ready_light_layer = true;
        base.light_direction_matches = true;
        base.transform_supported = true;
        base.original_caster_filter_passed = true;
        base.capacity_ok = true;
        base.proxy_row_committed = true;
        base.command_range_recorded = true;
        base.barrier_ready = true;
        const auto accepted = GPUCullSystem::EvaluateShadowProxyEligibility(base);
        auto rejects = [&](auto mutate)
        {
            auto input = base;
            mutate(input);
            return !GPUCullSystem::EvaluateShadowProxyEligibility(input).replace_model;
        };
        const bool eligibility_ok = accepted.replace_model && !accepted.diagnostic_only
            && accepted.reason == GPUCullSystem::ShadowProxyEligibilityReason::Ok
            && rejects([](auto &v) { v.ordinary_shadow_pass = false; })
            && rejects([](auto &v) { v.card_or_generic_route = true; })
            && rejects([](auto &v) { v.world_size = false; })
            && rejects([](auto &v) { v.fixed_pixel_size_proxy = true; })
            && rejects([](auto &v) { v.pure_far = false; })
            && rejects([](auto &v) { v.observation_valid = false; })
            && rejects([](auto &v) { v.ready_light_layer = false; })
            && rejects([](auto &v) { v.light_direction_matches = false; })
            && rejects([](auto &v) { v.transform_supported = false; })
            && rejects([](auto &v) { v.original_caster_filter_passed = false; })
            && rejects([](auto &v) { v.capacity_ok = false; })
            && rejects([](auto &v) { v.proxy_row_committed = false; })
            && rejects([](auto &v) { v.command_range_recorded = false; })
            && rejects([](auto &v) { v.barrier_ready = false; });
        if (!Check(eligibility_ok,
                "F2 shadow proxy eligibility requires ordinary shadow, World size, pure Far, ready light layer and complete recorded row/command/barrier closure"))
            return 1;
        GLogInfo("[TestCullOutputStreamContract] F2 fail-closed shadow proxy eligibility passed");

        auto evaluate_intent = [&](hgl::scene::ModelBatchObservationIntent intent,
                                   bool fixed_pixel_proxy,
                                   bool ordinary_shadow,
                                   bool ready_light_layer)
        {
            auto input = base;
            input.ordinary_shadow_pass = ordinary_shadow;
            input.fixed_pixel_size_proxy = fixed_pixel_proxy;
            input.pure_far = intent == hgl::scene::ModelBatchObservationIntent::Far;
            input.observation_valid = intent != hgl::scene::ModelBatchObservationIntent::Invalid;
            input.ready_light_layer = ready_light_layer;
            return GPUCullSystem::EvaluateShadowProxyEligibility(input);
        };
        const bool f3_matrix =
            !evaluate_intent(hgl::scene::ModelBatchObservationIntent::Model, false, true, true).replace_model
         && !evaluate_intent(hgl::scene::ModelBatchObservationIntent::Transition, false, true, true).replace_model
         && !evaluate_intent(hgl::scene::ModelBatchObservationIntent::Invalid, false, true, true).replace_model
         && !evaluate_intent(hgl::scene::ModelBatchObservationIntent::Far, true, true, true).replace_model
         && !evaluate_intent(hgl::scene::ModelBatchObservationIntent::Far, false, false, true).replace_model
         && !evaluate_intent(hgl::scene::ModelBatchObservationIntent::Far, false, true, false).replace_model
         && evaluate_intent(hgl::scene::ModelBatchObservationIntent::Far, false, true, true).replace_model;
        if (!Check(f3_matrix,
                "F3 near/transition/invalid/fixed-size/missing-light-layer/card cases retain model; only World pure-Far ordinary shadow may replace"))
            return 1;
        GLogInfo("[TestCullOutputStreamContract] F3 shadow acceptance matrix passed");
    }

    // R5: on-demand work contracts.
    {
        using hgl::ecs::ModelBatchResultState;
        ModelBatchResultState result;
        const bool initial_empty = !result.IsConsumable() && !result.IsVerifiableEmpty();
        result.Publish(1u, 2u);
        const bool have = result.IsConsumable() && !result.IsVerifiableEmpty()
            && result.generation == 1u && result.request_count == 2u;
        result.Publish(2u, 0u);
        const bool none = result.IsVerifiableEmpty() && !result.IsConsumable()
            && result.generation == 2u && result.request_count == 0u && result.empty;
        result.Publish(3u, 1u);
        const bool have_again = result.IsConsumable() && !result.IsVerifiableEmpty()
            && result.generation == 3u && result.request_count == 1u;
        result.Invalidate();
        const bool invalidated = !result.IsConsumable() && !result.IsVerifiableEmpty()
            && result.request_count == 0u;
        if (!Check(initial_empty && have && none && have_again && invalidated,
                   "model batch result must support have -> none -> have with advancing generation"))
            return 1;

        hgl::ecs::BatchLayoutStaging layout;
        layout.ResetPass(0u);
        layout.SetLayout(0u, 0u, 0u, 4u, hgl::ecs::BatchLayoutStaging::kTopologyTriangles,
                         192u, hgl::ecs::BatchLayoutStaging::kDispatchDirect);
        const bool direct_no_meshlet = layout.Commit(0u, 1u) && !layout.HasMeshletBatch(0u);
        layout.ResetPass(0u);
        layout.SetLayout(0u, 0u, 0u, 4u, hgl::ecs::BatchLayoutStaging::kTopologyTriangles,
                         32u, hgl::ecs::BatchLayoutStaging::kDispatchMeshlet);
        const bool meshlet_detected = layout.Commit(0u, 1u) && layout.HasMeshletBatch(0u);
        if (!Check(direct_no_meshlet && meshlet_detected,
                   "cluster LOD/Meshlet chain must be gated by meshlet batch layout"))
            return 1;

        const bool material_rows_matrix =
            !hgl::ecs::InstanceRenderPipeline::PassRequiresMaterialRows(false, false, false)
         && hgl::ecs::InstanceRenderPipeline::PassRequiresMaterialRows(false, false, true)
         && !hgl::ecs::InstanceRenderPipeline::PassRequiresMaterialRows(false, false, true, true)
         && !hgl::ecs::InstanceRenderPipeline::PassRequiresMaterialRows(false, true, true)
         && hgl::ecs::InstanceRenderPipeline::PassRequiresMaterialRows(true, false, false)
         && hgl::ecs::InstanceRenderPipeline::PassRequiresMaterialRows(true, true, false);
        if (!Check(material_rows_matrix,
                   "material rows are required only for shadow-receive color and card layer passes"))
            return 1;
    }

    GLogInfo("[TestCullOutputStreamContract] stream, phase, push-constant, and arena ABI contracts passed");
    return 0;
}


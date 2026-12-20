#include<hgl/ecs/support/pipeline/RenderPassSlot.h>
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
using namespace hgl::graph;
using namespace hgl::vk;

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
        hgl::ecs::InstanceRenderPipeline pipeline(nullptr);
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
                const uint32_t index = pipeline.CreateBatch(cfg, 1u, "shadow-eligibility-contract");
                if (index == UINT32_MAX)
                {
                    billboard_shadow_eligibility_ok = false;
                    continue;
                }
                const bool view_world = orientation_index != 0u && size_mode == InstanceSizeMode::World;
                if (pipeline.SetBatchCastShadow(index, true) != view_world
                 || pipeline.GetBatchCastShadow(index) != view_world)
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
        GLogInfo("[TestCullOutputStreamContract] model batch output planner checks passed");
    }

    {
        using namespace hgl::scene::impostor;
        auto make_packet = [](uint64_t source, uint64_t view, uint64_t topology,
                              uint64_t binding, uint64_t sequence, uint32_t layer,
                              bool requested) -> ImpostorDemandPacket
        {
            ImpostorDemandPacket packet{};
            packet.header.source_key = source;
            packet.header.view_identity = view;
            packet.header.topology_generation = topology;
            packet.header.binding_generation = binding;
            packet.header.sequence_generation = sequence;
            packet.header.layer_count = 64u;
            if (requested)
            {
                packet.words[layer >> 5u] |= 1u << (layer & 31u);
                packet.header.requested_count = 1u;
                packet.header.flags = kImpostorDemandFlagRequested;
            }
            return packet;
        };

        ImpostorDemandConsumer consumer;
        ImpostorDemandPacket first[2] = {
            make_packet(11u, 101u, 1u, 1u, 10u, 3u, true),
            make_packet(22u, 102u, 1u, 1u, 11u, 5u, true) };
        bool demand_ok = Check(consumer.ApplyRound(first, 2u)
                && consumer.GetEntryCount() == 2u
                && consumer.Find(11u, 101u) && consumer.Find(11u, 101u)->IsRequested(3u)
                && consumer.Find(22u, 102u) && consumer.Find(22u, 102u)->IsRequested(5u),
                "demand consumer commits a complete first round");
        ImpostorDemandPacket update[1] = {
            make_packet(11u, 101u, 1u, 1u, 12u, 4u, true) };
        demand_ok = Check(consumer.ApplyRound(update, 1u)
                && consumer.Find(11u, 101u)->header.sequence_generation == 12u
                && consumer.Find(11u, 101u)->IsRequested(4u)
                && !consumer.Find(11u, 101u)->IsRequested(3u)
                && consumer.Find(22u, 102u)->IsRequested(5u),
                "missing packets preserve older per-source/view demand") && demand_ok;
        ImpostorDemandPacket empty[1] = {
            make_packet(11u, 101u, 1u, 1u, 13u, 0u, false) };
        demand_ok = Check(consumer.ApplyRound(empty, 1u)
                && consumer.Find(11u, 101u)->header.sequence_generation == 13u
                && !consumer.Find(11u, 101u)->IsRequested(4u)
                && consumer.Find(22u, 102u)->IsRequested(5u),
                "explicit empty packet replaces only its own demand") && demand_ok;
        ImpostorDemandPacket mixed_bad[2] = {
            make_packet(11u, 101u, 1u, 1u, 14u, 7u, true),
            make_packet(22u, 102u, 1u, 1u, 9u, 6u, true) };
        demand_ok = Check(!consumer.ApplyRound(mixed_bad, 2u)
                && consumer.Find(11u, 101u)->header.sequence_generation == 13u
                && consumer.Find(22u, 102u)->header.sequence_generation == 11u,
                "stale packet rejects the whole round without partial update") && demand_ok;
        ImpostorDemandPacket duplicate = make_packet(11u, 101u, 1u, 1u, 13u, 8u, true);
        demand_ok = Check(!consumer.ApplyRound(&duplicate, 1u),
                "duplicate/out-of-order sequence is rejected") && demand_ok;
        ImpostorDemandPacket corrupt = make_packet(11u, 101u, 1u, 1u, 20u, 8u, true);
        corrupt.header.requested_count = 2u;
        demand_ok = Check(!consumer.ApplyRound(&corrupt, 1u)
                && consumer.Find(11u, 101u)->header.sequence_generation == 13u,
                "corrupt bitmap/header rejects the round") && demand_ok;
        demand_ok = Check(consumer.InvalidateSource(11u)
                && consumer.Find(11u, 101u) == nullptr
                && consumer.Find(22u, 102u) != nullptr,
                "source invalidation removes only that source") && demand_ok;
        ImpostorDemandPacket old_after_invalidate =
            make_packet(11u, 101u, 1u, 1u, 13u, 3u, true);
        demand_ok = Check(!consumer.ApplyRound(&old_after_invalidate, 1u)
                && consumer.Find(11u, 101u) == nullptr,
                "invalidated old sequence cannot resurrect demand") && demand_ok;
        ImpostorDemandPacket newer_after_invalidate =
            make_packet(11u, 101u, 1u, 1u, 14u, 3u, true);
        demand_ok = Check(consumer.ApplyRound(&newer_after_invalidate, 1u)
                && consumer.Find(11u, 101u) != nullptr,
                "new sequence after invalidation is accepted") && demand_ok;

        ImpostorDemandPacket multi_view[3] = {
            make_packet(11u, 101u, 1u, 1u, 20u, 1u, true),
            make_packet(11u, 201u, 1u, 1u, 21u, 2u, true),
            make_packet(22u, 102u, 1u, 1u, 22u, 5u, true) };
        ImpostorDemandPacket moved_source =
            make_packet(11u, 101u, 1u, 2u, 23u, 9u, true);
        demand_ok = Check(consumer.ApplyRound(multi_view, 3u)
                && consumer.ApplyRound(&moved_source, 1u)
                && consumer.Find(11u, 101u)->header.binding_generation == 2u
                && consumer.Find(11u, 101u)->IsRequested(9u)
                && consumer.Find(11u, 201u) == nullptr
                && consumer.Find(22u, 102u) != nullptr
                && consumer.Find(22u, 102u)->header.binding_generation == 1u,
                "content move invalidates only that source's old version") && demand_ok;
        if (!Check(demand_ok, "demand consumer transaction contract"))
            return 1;
        GLogInfo("[TestCullOutputStreamContract] demand consumer round/invalidation checks passed");
    }

    GLogInfo("[TestCullOutputStreamContract] stream, phase, push-constant, and arena ABI contracts passed");
    return 0;
}


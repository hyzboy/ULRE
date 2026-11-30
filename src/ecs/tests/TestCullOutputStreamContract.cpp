#include<hgl/ecs/support/pipeline/RenderPassSlot.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/pipeline/PipelineMaterialRenderer.h>
#include<hgl/graph/ShaderBufferSources.h>
#include<hgl/graph/ubo/ModelExpansionArena.h>
#include<hgl/shader/contract/GpuCullContract.h>
#include<hgl/log/Log.h>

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
    using hgl::ecs::CullOutputStreamMask;
    using hgl::graph::kModelExpansionHeaderBytes;
    using hgl::graph::ModelExpansionArena;
    using hgl::graph::mtl::RootAddresses;
    using hgl::shader::contract::CullOutputStream;
    using hgl::shader::contract::CullPhaseMode;
    using hgl::shader::contract::DrawPassFlag;
    using hgl::shader::contract::ModelExpansionHistoryFlag;

    if(!Check(RenderPassSlot::Main==0u && RenderPassSlot::Shadow==1u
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
     || !Check(sizeof(RootAddresses)==88u
            && offsetof(RootAddresses,camera_row)==80u
            && offsetof(RootAddresses,draw_pass_flags)==84u,
               "RootAddresses must preserve its 88-byte push-constant layout")
     || !Check(sizeof(ModelExpansionArena)==96u
            && alignof(ModelExpansionArena)==16u
            && kModelExpansionHeaderBytes==96u
            && offsetof(ModelExpansionArena,part_history_read_addr)==48u
            && offsetof(ModelExpansionArena,late_l2w_base_row)==80u
            && offsetof(ModelExpansionArena,late_instance_sector_offset)==88u,
               "ModelExpansionArena extended fields must fit the aligned frame-slot header"))
        return 1;

    GLogInfo("[TestCullOutputStreamContract] stream, phase, push-constant, and arena ABI contracts passed");
    return 0;
}

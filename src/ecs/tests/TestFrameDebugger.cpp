#include<hgl/render/vulkan/FrameDebugger.h>
#include<hgl/render/vulkan/DebugCaptureQueue.h>
#include<hgl/render/vulkan/RenderHealthLedger.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/graph/CameraInfo.h>
#include<hgl/log/Log.h>
#include<hgl/time/Time.h>
#include<cstring>
using namespace hgl::render;
using namespace hgl::render::vulkan;



namespace
{
    class EmptyTarget final : public hgl::render::vulkan::IRenderTarget
    {
    public:
        EmptyTarget():IRenderTarget(nullptr,VkExtent2D{1,1}){}
        uint32_t GetColorCount() override { return 1; }
        bool hasDepth() override { return false; }
        hgl::render::vulkan::Framebuffer *GetFramebuffer() override { return nullptr; }
        hgl::render::vulkan::RenderPass *GetRenderPass() override { return nullptr; }
        hgl::render::vulkan::Texture2D *GetColorTexture(int) override { return nullptr; }
        hgl::render::vulkan::Texture2D *GetDepthTexture() override { return nullptr; }
        hgl::render::vulkan::Queue *GetQueue() override { return nullptr; }
        hgl::render::vulkan::RenderCmdBuffer *GetRenderCmdBuffer() override { return nullptr; }
        bool Submit(const hgl::render::vulkan::SemaphoreSubmit *,uint32_t) override { return false; }
        bool WaitQueue() override { return false; }
        bool WaitFence() override { return false; }
        hgl::render::vulkan::RenderCmdBuffer *BeginRender() override { return nullptr; }
        void EndRender() override {}
    };
}

int main()
{
    using hgl::render::vulkan::FrameDebugger;
    using hgl::render::vulkan::RenderHealthLedger;

    RenderHealthLedger::Clear();
    const hgl::AnsiString health_unavailable=RenderHealthLedger::GetStatusJSON();
    if(!::strstr(health_unavailable.c_str(),"\"coverage\":\"unavailable\"")
       || !::strstr(health_unavailable.c_str(),"no_registered_production_alert_producer"))
        return 9;
    RenderHealthLedger::Add(hgl::render::vulkan::RenderHealthSeverity::Warning,
                            "Texture\"Manager","missing\\texture");
    const hgl::AnsiString escaped=RenderHealthLedger::GetStatusJSON();
    if(!::strstr(escaped.c_str(),"Texture\\\"Manager")
       || !::strstr(escaped.c_str(),"missing\\\\texture"))
        return 9;
    RenderHealthLedger::Clear();

    EmptyTarget target;
    if(FrameDebugger::RequestColor(&target,"../unsafe")!=UINT32_MAX)
    {
        GLogError(u8"Unsafe capture name was accepted");
        return 1;
    }
    if(FrameDebugger::RequestColor(&target,"missing") == UINT32_MAX)
    {
        GLogError(u8"Valid capture request was rejected");
        return 1;
    }
    if(FrameDebugger::CollectPending()!=0)
    {
        GLogError(u8"Empty target was reported as a successful capture");
        return 1;
    }
    const FrameDebugger::CaptureResult *first=FrameDebugger::GetResult(0);
    if(!first || first->valid || !first->error
       || ::strcmp(first->error,"readback_failed")!=0)
    {
        GLogError(u8"Readback failure was not recorded");
        return 1;
    }
    const uint64_t first_id=first->capture_id;
    if(FrameDebugger::RequestColor(&target,"missing2")==UINT32_MAX
       || FrameDebugger::CollectPending()!=0)
        return 1;
    const FrameDebugger::CaptureResult *second=FrameDebugger::GetResult(1);
    if(!second || second->capture_id<=first_id
       || !::strstr(FrameDebugger::GetLatestResultJSON().c_str(),"readback_failed"))
    {
        GLogError(u8"Latest failure did not identify the new capture");
        return 1;
    }
    using hgl::render::vulkan::DebugCaptureQueue;
    if(!DebugCaptureQueue::SupportsFormat(VK_FORMAT_R8G8B8A8_UNORM,DebugCaptureQueue::Attachment::Color)
       || !DebugCaptureQueue::SupportsFormat(VK_FORMAT_R32G32B32A32_UINT,DebugCaptureQueue::Attachment::Color)
       || !DebugCaptureQueue::SupportsFormat(VK_FORMAT_D32_SFLOAT,DebugCaptureQueue::Attachment::Depth)
       || DebugCaptureQueue::SupportsFormat(VK_FORMAT_S8_UINT,DebugCaptureQueue::Attachment::Depth)
       || DebugCaptureQueue::SupportsFormat(VK_FORMAT_UNDEFINED,DebugCaptureQueue::Attachment::Color))
        return 2;
    EmptyTarget other_target;
    const uint64_t unavailable=DebugCaptureQueue::RegisterTarget(
        false,false,DebugCaptureQueue::Source::Offscreen,&other_target,"unavailable");
    const char *unavailable_error=nullptr;
    if(!::strstr(DebugCaptureQueue::GetTargetsJSON().c_str(),"\"availability\":\"unavailable\"")
       || DebugCaptureQueue::Request(unavailable,DebugCaptureQueue::Attachment::Color,&unavailable_error)
       || !unavailable_error || ::strcmp(unavailable_error,"attachment_unavailable")!=0)
        return 2;
    DebugCaptureQueue::UnregisterTarget(unavailable);
    const uint64_t offscreen=DebugCaptureQueue::RegisterTarget(
        true,false,DebugCaptureQueue::Source::Offscreen,&target);
    if(!::strstr(DebugCaptureQueue::GetTargetsJSON().c_str(),"\"source\":\"offscreen\""))
        return 2;
    const uint64_t wrong_target=DebugCaptureQueue::Request(offscreen,DebugCaptureQueue::Attachment::Color);
    if(!DebugCaptureQueue::HasQueued(offscreen)) return 2;
    DebugCaptureQueue::Process(&other_target,offscreen,1);
    DebugCaptureQueue::Result result;
    if(!DebugCaptureQueue::GetResult(wrong_target,result)
       || result.state!=DebugCaptureQueue::State::Failed || !result.error
       || ::strcmp(result.error,"target_mismatch")!=0
       || !DebugCaptureQueue::Release(wrong_target)
       || DebugCaptureQueue::HasQueued(offscreen))
        return 2;
    const uint64_t rebuilt=DebugCaptureQueue::Request(offscreen,DebugCaptureQueue::Attachment::Color);
    const VkFormat formats[]={VK_FORMAT_R8G8B8A8_UNORM};
    DebugCaptureQueue::SetOffscreenDetails(offscreen,formats,1,VK_FORMAT_D32_SFLOAT,false,true);
    if(!DebugCaptureQueue::GetResult(rebuilt,result) || result.state!=DebugCaptureQueue::State::Failed
       || !result.error || ::strcmp(result.error,"target_rebuilt")!=0
       || !DebugCaptureQueue::Release(rebuilt)
       || DebugCaptureQueue::Request(offscreen,DebugCaptureQueue::Attachment::Color))
        return 2;
    if(!::strstr(DebugCaptureQueue::GetTargetsJSON().c_str(),"\"color_attachment_count\":1")
       || !::strstr(DebugCaptureQueue::GetTargetsJSON().c_str(),"\"attachment\":\"depth\""))
        return 2;
    DebugCaptureQueue::UnregisterTarget(offscreen);
    const uint64_t no_depth=DebugCaptureQueue::RegisterTarget(true,false);
    const char *error=nullptr;
    if(!no_depth || DebugCaptureQueue::Request(no_depth,DebugCaptureQueue::Attachment::Depth,&error)
       || !error || ::strcmp(error,"attachment_unavailable")!=0)
        return 2;
    if(DebugCaptureQueue::Request(no_depth,DebugCaptureQueue::Attachment::ColorDepth,&error)
       || !error || ::strcmp(error,"attachment_unavailable")!=0)
        return 2;
    DebugCaptureQueue::UnregisterTarget(no_depth);
    const uint64_t target_id=DebugCaptureQueue::RegisterTarget();
    ::hgl::graph::CameraInfo camera{};
    for(int column=0;column<4;++column)
        for(int row=0;row<4;++row)
            camera.vp[column][row]=camera.inverse_vp[column][row]=(column==row)?1.0f:0.0f;
    camera.use_reversed_z=1;
    DebugCaptureQueue::BeginFrame(target_id,77);
    DebugCaptureQueue::RecordCamera(target_id,&camera);
    DebugCaptureQueue::RecordDepthClear(target_id,true,0.25f);
    if(!target_id || DebugCaptureQueue::Request(0,DebugCaptureQueue::Attachment::Color,&error)
       || !error || ::strcmp(error,"unknown_target")!=0)
        return 2;
    const uint64_t request_id=DebugCaptureQueue::Request(target_id,DebugCaptureQueue::Attachment::Color);
    if(!request_id || !DebugCaptureQueue::GetResult(request_id,result)
       || result.state!=DebugCaptureQueue::State::Queued || DebugCaptureQueue::Release(request_id))
        return 3;
    const uint64_t cancelled=DebugCaptureQueue::Request(target_id,DebugCaptureQueue::Attachment::Depth);
    if(!cancelled || !DebugCaptureQueue::Cancel(cancelled)
       || !DebugCaptureQueue::GetResult(cancelled,result)
       || result.state!=DebugCaptureQueue::State::Cancelled
       || !DebugCaptureQueue::Release(cancelled))
        return 3;
    const uint64_t expiring=DebugCaptureQueue::Request(target_id,DebugCaptureQueue::Attachment::Depth,nullptr,1);
    hgl::SleepSecond(0.01);
    if(!expiring || !DebugCaptureQueue::GetResult(expiring,result)
       || result.state!=DebugCaptureQueue::State::Failed
       || !result.error || ::strcmp(result.error,"queue_timeout")!=0
       || !DebugCaptureQueue::Release(expiring))
        return 3;
    DebugCaptureQueue::Process(&target,target_id,77);
    if(!DebugCaptureQueue::GetResult(request_id,result)
       || result.state!=DebugCaptureQueue::State::Failed || result.frame_id!=77
       || !result.camera.valid || result.camera.vp[0]!=1.0f || result.camera.reversed_z!=1
       || !result.clear_depth_valid || result.clear_depth!=0.25f
       || !result.error || ::strcmp(result.error,"readback_failed")!=0
       || !DebugCaptureQueue::Release(request_id)
       || DebugCaptureQueue::GetResult(request_id,result))
        return 4;

    const uint64_t debug_target=DebugCaptureQueue::RegisterTarget(
        true,true,DebugCaptureQueue::Source::DebugView);
    DebugCaptureQueue::BeginFrame(debug_target,77,1);
    if(!DebugCaptureQueue::CopyCamera(target_id,debug_target,77)
       || DebugCaptureQueue::CopyCamera(target_id,debug_target,76))
        return 4;
    const uint64_t copied=DebugCaptureQueue::Request(debug_target,DebugCaptureQueue::Attachment::Color);
    DebugCaptureQueue::Process(&target,debug_target,77);
    if(!DebugCaptureQueue::GetResult(copied,result) || !result.camera.valid
       || result.source!=DebugCaptureQueue::Source::DebugView || result.debug_mode!=1
       || !DebugCaptureQueue::Release(copied))
        return 4;

    DebugCaptureQueue::BeginFrame(target_id,78);
    DebugCaptureQueue::RecordDepthClear(target_id,true,0.75f);
    DebugCaptureQueue::RecordDepthClear(target_id,false,0.0f);
    DebugCaptureQueue::RecordCamera(target_id,&camera);
    camera.vp[0][0]=2.0f;
    DebugCaptureQueue::RecordCamera(target_id,&camera);
    DebugCaptureQueue::BeginFrame(debug_target,78,1);
    if(DebugCaptureQueue::CopyCamera(target_id,debug_target,78))
        return 4;
    const uint64_t failed=DebugCaptureQueue::Request(debug_target,DebugCaptureQueue::Attachment::Color);
    DebugCaptureQueue::FailQueued(debug_target,"unsupported_scene_batch");
    if(!DebugCaptureQueue::GetResult(failed,result) || result.state!=DebugCaptureQueue::State::Failed
       || !result.error || ::strcmp(result.error,"unsupported_scene_batch")!=0
       || !DebugCaptureQueue::Release(failed))
        return 4;

    const uint64_t detailed_failed=DebugCaptureQueue::Request(debug_target,DebugCaptureQueue::Attachment::Color);
    {
        char error_code[32];
        char error_detail[64];
        ::strcpy(error_code,"unsupported_scene_batch");
        ::strcpy(error_detail,"domain_not_standard_opaque");
        DebugCaptureQueue::FailQueued(debug_target,error_code,error_detail);
        ::strcpy(error_code,"overwritten");
        ::strcpy(error_detail,"overwritten");
    }
    if(!DebugCaptureQueue::GetResult(detailed_failed,result)
       || result.state!=DebugCaptureQueue::State::Failed
       || !result.error
       || ::strcmp(result.error,"unsupported_scene_batch:domain_not_standard_opaque")!=0
       || !DebugCaptureQueue::Release(detailed_failed))
        return 4;
    DebugCaptureQueue::UnregisterTarget(debug_target);
    const uint64_t ambiguous=DebugCaptureQueue::Request(target_id,DebugCaptureQueue::Attachment::Color);
    DebugCaptureQueue::Process(&target,target_id,78);
    if(!DebugCaptureQueue::GetResult(ambiguous,result) || result.camera.valid
       || !result.camera.ambiguous || result.clear_depth_valid || !DebugCaptureQueue::Release(ambiguous))
        return 4;
    const uint64_t group=DebugCaptureQueue::Request(target_id,DebugCaptureQueue::Attachment::ColorDepth);
    DebugCaptureQueue::Process(&target,target_id,78);
    if(!DebugCaptureQueue::GetResult(group,result) || result.state!=DebugCaptureQueue::State::Failed
       || result.path[0] || result.depth.path[0] || !DebugCaptureQueue::Release(group))
        return 4;

    uint64_t pending[16]{};
    for(uint64_t &id:pending)
        if(!(id=DebugCaptureQueue::Request(target_id,DebugCaptureQueue::Attachment::Depth)))
            return 5;
    if(DebugCaptureQueue::Request(target_id,DebugCaptureQueue::Attachment::Color,&error)
       || !error || ::strcmp(error,"queue_full")!=0)
        return 6;
    DebugCaptureQueue::UnregisterTarget(target_id);
    for(uint64_t id:pending)
        if(!DebugCaptureQueue::GetResult(id,result)
           || result.state!=DebugCaptureQueue::State::Cancelled
           || !DebugCaptureQueue::Release(id))
            return 7;

    // 结构化 JSON 输出与转义回归（旧手工拼接实现不转义实体名/详情）
    FrameDebugger::PipelineInspectionSnapshot snap{};
    snap.valid=true;
    snap.frame_serial=5;
    snap.scene_primitives=10;
    snap.collected_items=8;
    snap.fast_path_engaged=true;
    snap.world_id=42;
    snap.drop_sample_count=1;
    snap.trace_sample_count=2;
    snap.trace_samples[0].entity_id=9;
    snap.trace_samples[0].generation=3;
    ::strcpy(snap.trace_samples[0].entity_name,"batch_entity");
    ::strcpy(snap.trace_samples[0].collect_status,"collected");
    ::strcpy(snap.trace_samples[0].batch_status,"batched");
    snap.trace_samples[0].batch_index=1;
    snap.trace_samples[1].entity_id=10;
    snap.trace_samples[1].generation=1;
    ::strcpy(snap.trace_samples[1].entity_name,"batch_entity");
    ::strcpy(snap.trace_samples[1].collect_status,"collected");
    ::strcpy(snap.drop_samples[0].entity_name,"ch\"ess");
    snap.drop_samples[0].entity_id=7;
    ::strcpy(snap.drop_samples[0].stage,"Collect");
    ::strcpy(snap.drop_samples[0].reason,"invisible");
    ::strcpy(snap.drop_samples[0].detail,"a\\b");
    FrameDebugger::SetPipelineInspection(snap);
    FrameDebugger::PipelineInspectionSnapshot selected{};
    if(!FrameDebugger::GetPipelineInspection(42,5,selected)
       || selected.world_id!=42 || selected.frame_serial!=5
       || selected.snapshot_sequence==0)
        return 8;

    FrameDebugger::CullDiagnosticsUpdate cull_diag{};
    cull_diag.available=true;
    cull_diag.counts_available=true;
    cull_diag.early_draw_count=0;
    cull_diag.late_draw_count=100;
    cull_diag.shadow_draw_count=7;
    cull_diag.hzb_mode=2;
    cull_diag.history_valid=true;
    cull_diag.history_read_index=0;
    cull_diag.history_write_index=1;
    cull_diag.zero_gen_active_count=5;
    cull_diag.hzb_width=1280;
    cull_diag.hzb_height=720;
    cull_diag.hzb_mip_count=11;
    cull_diag.hzb_reversed_z=true;
    cull_diag.hzb_build_mask=3;
    cull_diag.hzb_reduce_count=2;
    FrameDebugger::UpdatePipelineInspectionCullDiagnostics(42,5,cull_diag);
    if(!FrameDebugger::GetPipelineInspection(42,5,selected)
       || !selected.cull_diagnostics_available
       || !selected.cull_streams_available
       || selected.early_draw_count!=0
       || selected.late_draw_count!=100
       || selected.shadow_draw_count!=7
       || selected.hzb_mode!=2
       || !selected.history_valid
       || selected.history_read_index!=0
       || selected.history_write_index!=1
       || selected.zero_gen_active_count!=5
       || selected.hzb_width!=1280
       || selected.hzb_height!=720
       || selected.hzb_mip_count!=11
       || !selected.hzb_reversed_z
       || selected.hzb_build_mask!=3
       || selected.hzb_reduce_count!=2)
        return 9;

    FrameDebugger::PipelineInspectionSnapshot other=snap;
    other.world_id=84;
    other.frame_serial=6;
    FrameDebugger::SetPipelineInspection(other);
    if(!FrameDebugger::GetPipelineInspection(42,5,selected)
       || selected.world_id!=42 || selected.frame_serial!=5
       || FrameDebugger::GetPipelineInspection(84,5,selected))
        return 8;
    if(!FrameDebugger::GetPipelineInspection(84,6,selected)
       || selected.cull_diagnostics_available)
        return 9;

    FrameDebugger::UpdatePipelineInspectionCullDiagnostics(84,6,cull_diag);
    if(!FrameDebugger::GetPipelineInspection(42,5,selected)
       || selected.world_id!=42 || selected.late_draw_count!=100)
        return 9;

    const hgl::AnsiString inspection=FrameDebugger::GetPipelineInspectionJSON();
    if(!::strstr(inspection.c_str(),"\"funnel\":{")
       || !::strstr(inspection.c_str(),"\"cache_state\":{")
       || !::strstr(inspection.c_str(),"ch\\\"ess")
       || !::strstr(inspection.c_str(),"a\\\\b")
       || !::strstr(inspection.c_str(),"\"gpu_draw_count_available\":false")
       || !::strstr(inspection.c_str(),"\"gpu_draw_count\":null")
       || !::strstr(inspection.c_str(),"\"schema_version\":2")
       || !::strstr(inspection.c_str(),"\"world_id\":84")
       || !::strstr(inspection.c_str(),"\"snapshot_sequence\":")
       || !::strstr(inspection.c_str(),"\"collect_candidates\":0")
       || !::strstr(inspection.c_str(),"\"batch_status\":\"batched\"")
       || !::strstr(inspection.c_str(),"\"frame_id_domain\":\"gpu_cull_dispatch_sequence\"")
       || !::strstr(inspection.c_str(),"\"included_in_pipeline_snapshot\":false")
       || !::strstr(inspection.c_str(),
                    "\"cull_streams\":{\"available\":true,\"early_draw_count\":0,"
                    "\"late_draw_count\":100,\"reason\":null,\"shadow_draw_count\":7}")
       || !::strstr(inspection.c_str(),
                    "\"part_history\":{\"available\":true,")
       || !::strstr(inspection.c_str(),
                    "\"hzb_build\":{\"available\":true,\"build_mask\":3,"
                    "\"early_built\":true,\"final_built\":true,\"height\":720,"
                    "\"mip_count\":11,\"reduce_count\":2,\"reversed_z\":true,"
                    "\"single_built\":false,\"width\":1280}")
       || !::strstr(inspection.c_str(),"\"hzb_mode\":\"TwoPhase\"")
       || !::strstr(inspection.c_str(),"\"zero_generation_entities\":5"))
    {
        GLogError(u8"Pipeline inspection JSON lost structure or escaping");
        return 8;
    }

    FrameDebugger::CullDiagnosticsUpdate unavailable_diag{};
    unavailable_diag.available=true;
    unavailable_diag.counts_available=false;
    unavailable_diag.hzb_mode=2;
    unavailable_diag.history_valid=true;
    FrameDebugger::UpdatePipelineInspectionCullDiagnostics(84,6,unavailable_diag);
    const hgl::AnsiString unavailable_json=FrameDebugger::GetPipelineInspectionJSON();
    if(!::strstr(unavailable_json.c_str(),
                 "\"cull_streams\":{\"available\":false,\"early_draw_count\":null,"
                 "\"late_draw_count\":null,\"reason\":\"counts_not_synchronized\","
                 "\"shadow_draw_count\":null}")
       || !::strstr(unavailable_json.c_str(),
                    "\"hzb_build\":{\"available\":true,\"build_mask\":0,"
                    "\"early_built\":false,"))
        return 9;

    FrameDebugger::PipelineInspectionSnapshot held{};
    held.valid=true;
    held.world_id=90;
    held.frame_serial=7;
    FrameDebugger::HoldPipelineInspection(held);
    if(FrameDebugger::GetPipelineInspection(90,7,selected))
        return 9;   // 暂存期间不得对外可见
    FrameDebugger::CommitHeldPipelineInspection(90,7,cull_diag);
    if(!FrameDebugger::GetPipelineInspection(90,7,selected)
       || !selected.cull_diagnostics_available
       || !selected.cull_streams_available
       || selected.late_draw_count!=100
       || selected.hzb_mode!=2)
        return 9;

    const hgl::AnsiString dropped=FrameDebugger::TraceEntityPipelineJSON("ch\"ess",84,6);
    if(!::strstr(dropped.c_str(),"\"status\":\"Dropped\"")
       || !::strstr(dropped.c_str(),"ch\\\"ess"))
        return 8;
    if(!::strstr(FrameDebugger::TraceEntityPipelineJSON("7",84,6).c_str(),"\"status\":\"Dropped\""))
        return 8;
    if(!::strstr(FrameDebugger::TraceEntityPipelineJSON("absent",84,6).c_str(),"\"status\":\"Unknown\""))
        return 8;
    if(!::strstr(FrameDebugger::TraceEntityPipelineJSON("7x",84,6).c_str(),"\"status\":\"Unknown\""))
        return 8;
    const hgl::AnsiString batched=FrameDebugger::TraceEntityPipelineJSON("9",84,6);
    if(!::strstr(batched.c_str(),"\"status\":\"Batched\"")
       || !::strstr(batched.c_str(),"\"generation\":3")
       || !::strstr(batched.c_str(),"\"index\":1"))
        return 8;
    if(!::strstr(FrameDebugger::TraceEntityPipelineJSON("batch_entity",84,6).c_str(),
                 "\"status\":\"Ambiguous\"")
       || !::strstr(FrameDebugger::TraceEntityPipelineJSON("0",84,6).c_str(),
                    "invalid_entity_id"))
        return 8;
    FrameDebugger::SetCameraSnapshot(&camera);
    const hgl::AnsiString camera_json=FrameDebugger::GetCameraSnapshotJSON();
    if(!::strstr(camera_json.c_str(),"\"vp\":[")
       || !::strstr(camera_json.c_str(),"\"use_reversed_z\":1"))
        return 8;
    return 0;
}

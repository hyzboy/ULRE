#include<hgl/vk/DebugBridgeServer.h>
#include<hgl/vk/RenderHealthLedger.h>
#include<hgl/vk/FrameDebugger.h>
#include<hgl/vk/DebugCaptureQueue.h>
#include<hgl/vk/VKQueryProfiler.h>
#include<hgl/vk/DebugViewState.h>
#include<hgl/mtl/DebugViewMode.h>
#include<hgl/ecs/support/cull/CullDiagnosticController.h>
#include<hgl/ecs/support/cull/CullDiagnosticComparator.h>
#include<hgl/ecs/support/cull/CullAcceptanceRunner.h>
#include<hgl/common/DebugChannel.h>
#include<hgl/time/Time.h>
#include<hgl/log/Log.h>
#include<hgl/type/ValueArray.h>
#include "DebugBridgeProtocol.h"
#include "DebugBridgeJson.h"

namespace hgl::graph
{
#ifdef _WIN32
static nlohmann::json MakeMetricsJSON()
{
    GpuQueryProfiler *profiler=GpuQueryProfiler::GetActive();
    if(!profiler) return nlohmann::json{{"valid",false}};
    GpuQueryProfiler::FrameMetric frame;
    if(!profiler->GetLatestFrameSnapshot(frame))
        return nlohmann::json{{"valid",false}};

    nlohmann::json passes=nlohmann::json::array();
    for(uint32_t i=0;i<frame.pass_count;i++)
    {
        const GpuQueryProfiler::PassMetric &pass=frame.passes[i];
        passes.push_back({{"name",pass.name.c_str()},{"gpu_time_ms",pass.gpu_ms}});
    }

    const FrameDebugger::CpuProfileSnapshot cpu=FrameDebugger::GetCpuProfile();
    nlohmann::json cpu_profile=nlohmann::json{{"valid",false}};
    if(cpu.valid)
    {
        cpu_profile={
            {"valid",true},
            {"frame_time_ms",static_cast<double>(cpu.frame_time_us)*1e-3},
            {"collect_phase_ms",static_cast<double>(cpu.collect_phase_us)*1e-3},
            {"collect_cache_replay_ms",static_cast<double>(cpu.collect_cache_replay_us)*1e-3},
            {"collect_main_loop_ms",static_cast<double>(cpu.collect_main_loop_us)*1e-3},
            {"pre_begin_frame_ms",static_cast<double>(cpu.pre_begin_frame_us)*1e-3},
            {"batch_phase_ms",static_cast<double>(cpu.batch_phase_us)*1e-3},
            {"collect_items",cpu.collect_items},
            {"vram_readback_count",cpu.vram_readback_count}};
    }

    return nlohmann::json{
        {"valid",true},
        {"frame_id",frame.frame_id},
        {"gpu_total_time_ms",frame.total_gpu_ms},
        {"passes",passes},
        {"cpu_profile",cpu_profile}};
}

static nlohmann::json MakeDebugViewJSON()
{
    return debug_bridge::DebugJsonFromText(DebugViewState::GetStatusJSON());
}

static nlohmann::json MakeCameraViewportJSON()
{
    return nlohmann::json{
        {"valid",false},
        {"status","unavailable"},
        {"error","camera_viewport_contract_not_sampled"}};
}

static nlohmann::json SetDebugViewFromRequest(const char *mode_name)
{
    hgl::graph::mtl::DebugViewMode mode;

    if(!hgl::graph::mtl::ParseDebugViewMode(mode_name,mode))
        return nlohmann::json{{"valid",false},{"error","unknown_debug_view_mode"}};

    DebugViewState::RequestMode(mode);
    return MakeDebugViewJSON();
}

static hgl::ecs::CullDiagnosticController &GetCullDiagnosticController()
{
    return hgl::ecs::CullDiagnosticController::GetActive();
}

static const char *CullDiagnosticStatusName(hgl::ecs::CullDiagnosticStatus status)
{
    switch(status)
    {
        case hgl::ecs::CullDiagnosticStatus::Queued: return "queued";
        case hgl::ecs::CullDiagnosticStatus::Waiting: return "waiting";
        case hgl::ecs::CullDiagnosticStatus::Running: return "running";
        case hgl::ecs::CullDiagnosticStatus::Ready: return "ready";
        case hgl::ecs::CullDiagnosticStatus::Failed: return "failed";
        case hgl::ecs::CullDiagnosticStatus::Cancelled: return "cancelled";
        default: return "unknown";
    }
}

static const char *CullDiagnosticErrorName(hgl::ecs::CullDiagnosticError error)
{
    switch(error)
    {
        case hgl::ecs::CullDiagnosticError::InvalidStage: return "invalid_stage";
        case hgl::ecs::CullDiagnosticError::InvalidSnapshot: return "invalid_snapshot";
        case hgl::ecs::CullDiagnosticError::UnsupportedFormat: return "unsupported_format";
        case hgl::ecs::CullDiagnosticError::Overflow: return "overflow";
        case hgl::ecs::CullDiagnosticError::HistoryInvalid: return "history_invalid";
        case hgl::ecs::CullDiagnosticError::GPUIncomplete: return "gpu_incomplete";
        case hgl::ecs::CullDiagnosticError::Cancelled: return "cancelled";
        default: return "none";
    }
}

static bool ReadUInt32Member(const nlohmann::json &object,
                             const char *name,
                             uint32_t &out_value)
{
    const auto it=object.find(name);
    if(it==object.end() || !it->is_number_unsigned())
        return false;
    const uint64_t value=it->get<uint64_t>();
    if(value>UINT32_MAX)
        return false;
    out_value=static_cast<uint32_t>(value);
    return true;
}


static bool ReadUInt32Param(const debug_bridge::Request &request,
                           const char *name,
                           uint32_t &out_value)
{
    if(!request.HasParam(name))
        return true;

    uint64_t value=0u;
    if(!request.GetParamUInt64(name,value) || value>UINT32_MAX)
        return false;
    out_value=static_cast<uint32_t>(value);
    return true;
}

static bool ParseCullDiagnosticIdentities(
    const nlohmann::json &params,
    const char *name,
    hgl::ValueArray<hgl::ecs::CullDiagnosticIdentity> &out_identities,
    bool rejection_selectors)
{
    constexpr size_t kMaxIdentities=8192u;
    const auto it=params.find(name);
    if(it==params.end() || !it->is_array() || it->size()>kMaxIdentities)
        return false;

    out_identities.Clear();
    for(const nlohmann::json &value:*it)
    {
        if(!value.is_object())
            return false;

        hgl::ecs::CullDiagnosticIdentity identity;
        if(!ReadUInt32Member(value,"entity_index",identity.entity_index)
           || !ReadUInt32Member(value,"entity_generation",identity.entity_generation)
           || !ReadUInt32Member(value,"template_id",identity.template_id)
           || !ReadUInt32Member(value,"part_row",identity.part_row)
           || !ReadUInt32Member(value,"meshlet_row",identity.meshlet_row)
           || !ReadUInt32Member(value,"geometry_id",identity.geometry_id))
            return false;

        if(rejection_selectors
               ? !identity.IsRejectionSelectorValid()
               : !identity.IsValid())
            return false;
        out_identities.Add(identity);
    }

    return true;
}

/// 解析 MCP `run_cull_acceptance` 的相位化决策数组：
/// `{entity_*, template_id, part_row, meshlet_row, geometry_id,
///   cull_phase: single|early|late|final|reference, rejected: bool}`。
static bool ParseCullDiagnosticDecisions(
    const nlohmann::json &params,
    hgl::ValueArray<hgl::ecs::CullDiagnosticDecision> &out_decisions)
{
    constexpr size_t kMaxDecisions=65536u;
    const auto it=params.find("decisions");
    if(it==params.end() || !it->is_array() || it->size()>kMaxDecisions)
        return false;

    out_decisions.Clear();
    for(const nlohmann::json &value:*it)
    {
        if(!value.is_object())
            return false;

        hgl::ecs::CullDiagnosticDecision decision;
        if(!ReadUInt32Member(value,"entity_index",decision.identity.entity_index)
           || !ReadUInt32Member(value,"entity_generation",decision.identity.entity_generation)
           || !ReadUInt32Member(value,"template_id",decision.identity.template_id)
           || !ReadUInt32Member(value,"part_row",decision.identity.part_row)
           || !ReadUInt32Member(value,"meshlet_row",decision.identity.meshlet_row)
           || !ReadUInt32Member(value,"geometry_id",decision.identity.geometry_id)
           || !decision.identity.IsRejectionSelectorValid())
            return false;

        const auto phase_it=value.find("cull_phase");
        if(phase_it==value.end() || !phase_it->is_string())
            return false;
        const std::string phase=phase_it->get<std::string>();
        if(phase=="early")
            decision.temporal_phase=hgl::ecs::CullDiagnosticTemporalPhase::Early;
        else if(phase=="late")
            decision.temporal_phase=hgl::ecs::CullDiagnosticTemporalPhase::Late;
        else if(phase=="final")
            decision.temporal_phase=hgl::ecs::CullDiagnosticTemporalPhase::Final;
        else if(phase=="single" || phase=="reference")
            decision.temporal_phase=hgl::ecs::CullDiagnosticTemporalPhase::Reference;
        else
            return false;

        const auto rejected_it=value.find("rejected");
        if(rejected_it==value.end() || !rejected_it->is_boolean())
            return false;
        decision.outcome=rejected_it->get<bool>()
            ? hgl::ecs::CullDiagnosticOutcome::Rejected
            : hgl::ecs::CullDiagnosticOutcome::Passed;

        out_decisions.Add(decision);
    }

    return true;
}

static nlohmann::json MakeCullDiagnosticSnapshotJSON(uint64_t run_id)
{
    hgl::ecs::CullDiagnosticSnapshot snapshot;
    hgl::ecs::CullDiagnosticController &controller=GetCullDiagnosticController();
    controller.TickTimeout(hgl::GetUptimeUs());
    if(!controller.GetSnapshot(run_id,snapshot))
        return nlohmann::json{{"valid",false},{"error","unknown_run"}};

    nlohmann::json result={
        {"valid",true},
        {"available",snapshot.status==hgl::ecs::CullDiagnosticStatus::Ready},
        {"run_id",snapshot.run_id},
        {"snapshot_id",snapshot.snapshot_id},
        {"status",CullDiagnosticStatusName(snapshot.status)},
        {"error",CullDiagnosticErrorName(snapshot.error)},
        {"source_world_id",snapshot.source_world_id},
        {"source_frame_serial",snapshot.source_frame_serial},
        {"history_frame_serial",snapshot.history_frame_serial},
        {"candidate_count",snapshot.candidate_count},
        {"early_count",snapshot.early_count},
        {"residual_count",snapshot.residual_count},
        {"late_count",snapshot.late_count},
        {"rejected_count",snapshot.rejected_count},
        {"final_count",snapshot.final_count},
        {"diagnostic_record_count",snapshot.diagnostic_record_count},
        {"diagnostic_overflow_count",snapshot.diagnostic_overflow_count}
    };

    hgl::ecs::CullDiagnosticCaptureInfo capture;
    if(controller.GetCaptureInfo(run_id,capture))
    {
        result["capture_buffer"]={
            {"resource_id",capture.resource_id},
            {"request_id",capture.request_id},
            {"buffer_offset",capture.buffer_offset},
            {"byte_count",capture.byte_count},
            {"frame_serial",capture.frame_serial},
            {"record_capacity",capture.record_capacity},
            {"header_bytes",sizeof(hgl::ecs::CullDiagnosticGPUBufferHeader)},
            {"record_bytes",sizeof(hgl::ecs::CullDiagnosticGPURecord)}
        };
    }
    return result;
}

static bool WaitPipeOperation(HANDLE pipe,HANDLE stop_event,OVERLAPPED &operation,
                              DWORD &transferred,DWORD timeout=INFINITE)
{
    HANDLE events[]={stop_event,operation.hEvent};
    const DWORD status=WaitForMultipleObjects(2,events,FALSE,timeout);
    if(status==WAIT_OBJECT_0+1)
        return GetOverlappedResult(pipe,&operation,&transferred,FALSE)!=FALSE;

    CancelIoEx(pipe,&operation);
    GetOverlappedResult(pipe,&operation,&transferred,TRUE);
    return false;
}

static bool ConnectPipe(HANDLE pipe,HANDLE stop_event)
{
    OVERLAPPED operation{};
    operation.hEvent=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    if(!operation.hEvent)
        return false;

    bool connected=ConnectNamedPipe(pipe,&operation)!=FALSE;
    if(!connected)
    {
        const DWORD error=GetLastError();
        if(error==ERROR_PIPE_CONNECTED)
            connected=true;
        else if(error==ERROR_IO_PENDING)
        {
            DWORD ignored=0;
            connected=WaitPipeOperation(pipe,stop_event,operation,ignored);
        }
    }
    CloseHandle(operation.hEvent);
    return connected;
}

static bool TransferPipe(HANDLE pipe,HANDLE stop_event,void *read_buffer,const void *write_buffer,
                         DWORD size,DWORD &transferred,DWORD timeout,DWORD *failure=nullptr)
{
    OVERLAPPED operation{};
    operation.hEvent=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    if(!operation.hEvent)
        return false;

    transferred=0;
    const BOOL done=write_buffer?WriteFile(pipe,write_buffer,size,&transferred,&operation)
                                :ReadFile(pipe,read_buffer,size,&transferred,&operation);
    bool success=done!=FALSE;
    if(!success && GetLastError()==ERROR_IO_PENDING)
        success=WaitPipeOperation(pipe,stop_event,operation,transferred,timeout);
    if(!success && failure)
        *failure=GetLastError();
    CloseHandle(operation.hEvent);
    return success;
}

static bool SendPipeResponse(HANDLE pipe,HANDLE stop_event,const nlohmann::json &id,
                             const nlohmann::json &body,bool error=false)
{
    nlohmann::json response={{"jsonrpc","2.0"},{"id",id}};
    response[error?"error":"result"]=body;

    const AnsiString text=debug_bridge::DebugJsonToText(response);
    if(text.IsEmpty())
        return false;

    DWORD offset=0;
    const DWORD length=static_cast<DWORD>(text.Length());
    while(offset<length)
    {
        DWORD written=0;
        if(!TransferPipe(pipe,stop_event,nullptr,text.c_str()+offset,
                         length-offset,written,5000) || written==0)
            return false;
        offset+=written;
    }
    return true;
}

static void WaitForClientClose(HANDLE pipe,HANDLE stop_event)
{
    const uint64_t deadline=hgl::GetUptimeMs()+5000;
    char ignored[256];
    for(;;)
    {
        const uint64_t now=hgl::GetUptimeMs();
        if(now>=deadline) return;
        DWORD received=0;
        DWORD error=0;
        if(!TransferPipe(pipe,stop_event,ignored,nullptr,sizeof(ignored),received,
                         static_cast<DWORD>(deadline-now),&error))
        {
            if(error==ERROR_MORE_DATA) continue;
            return;
        }
        if(received==0) return;
    }
}

#endif

static DebugBridgeServer &ActiveBridge()
{
    static DebugBridgeServer server;
    return server;
}

DebugBridgeServer::DebugBridgeServer(const char *name):pipe_name(name)
{
}

bool DebugBridgeServer::ProcStartThread()
{
#ifdef _WIN32
    return true;
#else
    return false;
#endif
}

void DebugBridgeServer::ProcEndThread()
{
#ifdef _WIN32
    if(pipe_handle!=INVALID_HANDLE_VALUE)
    {
        CloseHandle(pipe_handle);
        pipe_handle=INVALID_HANDLE_VALUE;
    }
#endif
}

void DebugBridgeServer::OnStopRequested()
{
#ifdef _WIN32
    if(stop_event)
        SetEvent(stop_event);
#endif
}

DebugBridgeServer::~DebugBridgeServer()
{
    StopServer();
}

bool DebugBridgeServer::StartServer()
{
#ifdef _WIN32
    if(!ULRE_DEBUG_ON(DebugBridge))
        return false;
    if(IsRunning()) return false;
    if(stop_event)
    {
        if(!Join()) return false;
        CloseHandle(stop_event);
        stop_event=nullptr;
    }
    stop_event=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    if(!stop_event)
    {
        GLogError(u8"[DebugBridge] CreateEvent failed: %u",static_cast<unsigned>(GetLastError()));
        return false;
    }
    if(Start()) return true;
    CloseHandle(stop_event);
    stop_event=nullptr;
    return false;
#else
    return false;
#endif
}

void DebugBridgeServer::StopServer()
{
#ifdef _WIN32
    if(stop_event)
    {
        if(!StopAndJoin())
        {
            GLogError(u8"[DebugBridge] Failed to stop server thread");
            return;
        }
        CloseHandle(stop_event);
        stop_event=nullptr;
    }
#endif
}

bool DebugBridgeServer::StartActive()
{
    return ActiveBridge().StartServer();
}

void DebugBridgeServer::StopActive()
{
    ActiveBridge().StopServer();
}

bool DebugBridgeServer::Execute()
{
#ifdef _WIN32
    constexpr DWORD kMaxRequestBytes=1024u*1024u;
    for(uint32_t attempt=0u;attempt<40u;++attempt)
    {
        pipe_handle=CreateNamedPipeA(
            pipe_name.c_str(),
            PIPE_ACCESS_DUPLEX|FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE|PIPE_READMODE_MESSAGE|PIPE_WAIT,
            1,kMaxRequestBytes,kMaxRequestBytes,0,nullptr);
        if(pipe_handle!=INVALID_HANDLE_VALUE)
            break;

        const DWORD error=GetLastError();
        if(error!=ERROR_PIPE_BUSY)
        {
            GLogError(u8"[DebugBridge] CreateNamedPipe failed: %u",static_cast<unsigned>(error));
            return false;
        }
        hgl::SleepSecond(0.025);
    }

    if(pipe_handle==INVALID_HANDLE_VALUE)
    {
        GLogError(u8"[DebugBridge] CreateNamedPipe failed: %u",static_cast<unsigned>(GetLastError()));
        return false;
    }

    if(IsStopRequested())
        return false;

    if(!ConnectPipe(pipe_handle,stop_event))
    {
        CloseHandle(pipe_handle);
        pipe_handle=INVALID_HANDLE_VALUE;
        return !IsStopRequested();
    }

    hgl::ValueArray<char> request_buffer;
    if(!request_buffer.Resize(static_cast<int>(kMaxRequestBytes)))
    {
        GLogError(u8"[DebugBridge] Request buffer allocation failed");
        DisconnectNamedPipe(pipe_handle);
        CloseHandle(pipe_handle);
        pipe_handle=INVALID_HANDLE_VALUE;
        return false;
    }
    char *request=request_buffer.GetData();
    DWORD bytes_read=0;
    DWORD read_error=0;
    if(!TransferPipe(pipe_handle,stop_event,request,nullptr,kMaxRequestBytes-1,
                     bytes_read,5000,&read_error) || bytes_read==0)
    {
        if(read_error==ERROR_MORE_DATA)
        {
            if(SendPipeResponse(pipe_handle,stop_event,nlohmann::json(),
                                nlohmann::json{{"code",-32600},{"message","Request too large"}},true))
                WaitForClientClose(pipe_handle,stop_event);
        }
        DisconnectNamedPipe(pipe_handle);
        CloseHandle(pipe_handle);
        pipe_handle=INVALID_HANDLE_VALUE;
        return !IsStopRequested();
    }
    request[bytes_read]=0;

    debug_bridge::Request parsed;
    const bool valid=parsed.Parse(request,bytes_read);
    bool protocol_error=!valid;
    nlohmann::json result;
    if(!valid)
        result=nlohmann::json{{"code",-32600},{"message","Invalid request"}};
    else
    {
        const AnsiString &method=parsed.GetMethod();
        const AnsiString mode=parsed.GetParamString("mode");
        const AnsiString attachment=parsed.GetParamString("attachment");
        uint64_t target_id=0,request_id=0,resource_id=0,offset=0,size=0;
        uint64_t cull_run_id=0;
        uint64_t query_world_id=0,query_frame_serial=0;
        const bool has_target_id=parsed.GetParamUInt64("target_id",target_id);
        const bool has_request_id=parsed.GetParamUInt64("request_id",request_id);
        const bool has_cull_run_id=parsed.GetParamUInt64("run_id",cull_run_id);
        const bool has_resource_id=parsed.GetParamUInt64("resource_id",resource_id);
        const bool has_offset=parsed.GetParamUInt64("offset",offset);
        const bool has_size=parsed.GetParamUInt64("size",size);
        const bool has_query_world_id=parsed.GetParamUInt64("world_id",query_world_id);
        const bool has_query_frame_serial=parsed.GetParamUInt64("frame_serial",query_frame_serial);
        const bool invalid_query_selector=
            (parsed.HasParam("world_id")&&!has_query_world_id)
            ||(parsed.HasParam("frame_serial")
               &&(!has_query_frame_serial||query_frame_serial>UINT32_MAX));

        if(method=="get_render_health")
            result=debug_bridge::DebugJsonFromText(RenderHealthLedger::GetStatusJSON());
        else if(method=="get_pass_metrics")
            result=MakeMetricsJSON();
        else if(method=="get_cpu_metrics")
            result=debug_bridge::DebugJsonFromText(FrameDebugger::GetCpuProfileJSON());
        else if(method=="get_camera_matrices")
            result=debug_bridge::DebugJsonFromText(FrameDebugger::GetCameraSnapshotJSON());
        else if(method=="inspect_render_pipeline" || method=="get_pipeline_inspection")
            result=invalid_query_selector
                ?nlohmann::json{{"valid",false},{"error","invalid_pipeline_snapshot_selector"}}
                :debug_bridge::DebugJsonFromText(FrameDebugger::GetPipelineInspectionJSON(
                    has_query_world_id?query_world_id:0,
                    has_query_frame_serial?static_cast<uint32_t>(query_frame_serial):0));
        else if(method=="trace_entity_pipeline" || method=="trace_entity_render_state")
            result=invalid_query_selector
                ?nlohmann::json{{"valid",false},{"error","invalid_pipeline_snapshot_selector"}}
                :debug_bridge::DebugJsonFromText(FrameDebugger::TraceEntityPipelineJSON(
                    parsed.GetEntity().c_str(),has_query_world_id?query_world_id:0,
                    has_query_frame_serial?static_cast<uint32_t>(query_frame_serial):0));
        else if(method=="set_debug_view")
            result=SetDebugViewFromRequest(mode.c_str());
        else if(method=="get_debug_view")
            result=MakeDebugViewJSON();
        else if(method=="set_offscreen_debug_view")
        {
            hgl::graph::mtl::DebugViewMode view_mode;
            if(!hgl::graph::mtl::ParseDebugViewMode(mode.c_str(),view_mode))
                result=nlohmann::json{{"valid",false},{"error","unknown_debug_view_mode"}};
            else
            {
                DebugViewState::RequestMode(view_mode);
                result=MakeDebugViewJSON();
            }
        }
        else if(method=="get_offscreen_debug_view")
            result=MakeDebugViewJSON();
        else if(method=="list_capture_targets")
            result=debug_bridge::DebugJsonFromText(DebugCaptureQueue::GetTargetsJSON());
        else if(method=="list_capture_buffers")
            result=debug_bridge::DebugJsonFromText(DebugCaptureQueue::GetBuffersJSON());
        else if(method=="capture_buffer")
        {
            if(!has_resource_id || !has_offset || !has_size)
                result=nlohmann::json{{"valid",false},{"error","missing_buffer_range"}};
            else
            {
                const char *error=nullptr;
                const uint64_t capture_request_id=DebugCaptureQueue::RequestBuffer(
                    resource_id,offset,size,&error);
                if(capture_request_id)
                    result=debug_bridge::DebugJsonFromText(DebugCaptureQueue::GetResultJSON(capture_request_id));
                else
                    result=nlohmann::json{{"valid",false},{"error",error}};
            }
        }
        else if(method=="capture_frame")
        {
            if(!has_target_id)
                result=nlohmann::json{{"valid",false},{"error","missing_target_id"}};
            else if(attachment!="color" && attachment!="depth" && attachment!="color_depth")
                result=nlohmann::json{{"valid",false},{"error","unsupported_attachment"}};
            else
            {
                const auto attachment_type=attachment=="color"
                    ?DebugCaptureQueue::Attachment::Color
                    :(attachment=="depth"
                        ?DebugCaptureQueue::Attachment::Depth:DebugCaptureQueue::Attachment::ColorDepth);
                const char *error=nullptr;
                const uint64_t capture_request_id=DebugCaptureQueue::Request(target_id,attachment_type,&error);
                if(capture_request_id)
                    result=debug_bridge::DebugJsonFromText(DebugCaptureQueue::GetResultJSON(capture_request_id));
                else
                    result=nlohmann::json{{"valid",false},{"error",error}};
            }
        }
        else if(method=="get_capture_status")
            result=has_request_id?debug_bridge::DebugJsonFromText(DebugCaptureQueue::GetResultJSON(request_id))
                                 :nlohmann::json{{"valid",false},{"error","missing_request_id"}};
        else if(method=="release_capture")
            result=has_request_id && DebugCaptureQueue::Release(request_id)
                  ?nlohmann::json{{"valid",true}}
                  :nlohmann::json{{"valid",false},{"error","request_not_terminal_or_unknown"}};
        else if(method=="start_cull_diagnostic")
        {
            hgl::ecs::CullDiagnosticRequest request;
            const hgl::AnsiString execution=parsed.GetParamString("execution","cumulative");
            if(execution=="baseline")
                request.execution=hgl::ecs::CullDiagnosticExecution::Baseline;
            else if(execution=="isolated")
                request.execution=hgl::ecs::CullDiagnosticExecution::Isolated;
            else if(execution=="cumulative")
                request.execution=hgl::ecs::CullDiagnosticExecution::Cumulative;
            else
                result=nlohmann::json{{"valid",false},{"error","invalid_execution"}};

            const hgl::AnsiString cull_mode=parsed.GetParamString("cull_mode","reference");
            if(cull_mode=="two_phase")
                request.mode=hgl::ecs::CullDiagnosticMode::TwoPhase;
            else if(cull_mode=="reference")
                request.mode=hgl::ecs::CullDiagnosticMode::Reference;
            else
                result=nlohmann::json{{"valid",false},{"error","invalid_cull_mode"}};

            const hgl::AnsiString fault_name=
                parsed.GetParamString("fault","none");
            uint32_t fault_name_mask=0u;
            const bool valid_fault_name=
                hgl::ecs::CullDiagnosticComparator::ParseFaultName(
                    fault_name,fault_name_mask);

            const bool valid_numeric_params=
                ReadUInt32Param(parsed,"world_id",request.snapshot_world_id)
                && ReadUInt32Param(parsed,"frame_serial",request.snapshot_frame_serial)
                && ReadUInt32Param(parsed,"history_frame_serial",request.history_frame_serial)
                && ReadUInt32Param(parsed,"stage_mask",request.stage_mask)
                && ReadUInt32Param(parsed,"capture_point_mask",request.capture_point_mask)
                && ReadUInt32Param(parsed,"fault_mask",request.fault_mask)
                && ReadUInt32Param(parsed,"frame_limit",request.frame_limit)
                && ReadUInt32Param(parsed,"max_records",request.max_records);

            if(!valid_numeric_params)
                result=nlohmann::json{{"valid",false},{"error","diagnostic_parameter_out_of_range"}};
            else if(!valid_fault_name)
                result=nlohmann::json{{"valid",false},{"error","invalid_fault"}};
            else if(request.snapshot_world_id==0u)
                result=nlohmann::json{{"valid",false},{"error","missing_world_id"}};
            else if(execution!="baseline" && execution!="cumulative" && execution!="isolated")
                result=nlohmann::json{{"valid",false},{"error","invalid_execution"}};
            else if(cull_mode!="reference" && cull_mode!="two_phase")
                result=nlohmann::json{{"valid",false},{"error","invalid_cull_mode"}};
            else
            {
                request.fault_mask |= fault_name_mask;
                if(!hgl::ecs::CullDiagnosticComparator::ValidateFaultMask(
                    request.fault_mask))
                {
                    result=nlohmann::json{{"valid",false},{"error","invalid_fault_mask"}};
                }
                else
                {
                    hgl::ecs::CullDiagnosticController &controller=GetCullDiagnosticController();
                    const uint64_t run_id=controller.Start(request);
                    if(run_id==0u)
                        result=nlohmann::json{{"valid",false},{"error","invalid_diagnostic_request"}};
                    else
                    {
                        controller.MarkWaiting(run_id);
                        result=MakeCullDiagnosticSnapshotJSON(run_id);
                    }
                }
            }
        }
        else if(method=="get_cull_diagnostic")
        {
            if(!has_cull_run_id)
                result=nlohmann::json{{"valid",false},{"error","missing_run_id"}};
            else
                result=MakeCullDiagnosticSnapshotJSON(cull_run_id);
        }
        else if(method=="capture_cull_diagnostic")
        {
            hgl::ecs::CullDiagnosticController &controller=
                GetCullDiagnosticController();
            hgl::ecs::CullDiagnosticSnapshot snapshot;
            hgl::ecs::CullDiagnosticCaptureInfo capture;
            if(!has_cull_run_id
               || !controller.GetSnapshot(cull_run_id,snapshot))
                result=nlohmann::json{{"valid",false},{"error","unknown_run"}};
            else if(!controller.GetCaptureInfo(cull_run_id,capture))
                result=nlohmann::json{{"valid",false},{"error","capture_buffer_not_ready"}};
            else
            {
                uint64_t capture_request_id=capture.request_id;
                const char *error=nullptr;
                if(capture_request_id==0u)
                {
                    capture_request_id=DebugCaptureQueue::RequestBuffer(
                        capture.resource_id,
                        capture.buffer_offset,
                        capture.byte_count,
                        &error);
                    if(!capture_request_id)
                        result=nlohmann::json{{"valid",false},{"error",error}};
                    else if(!controller.SetCaptureRequestId(
                                cull_run_id,capture_request_id))
                    {
                        DebugCaptureQueue::Cancel(capture_request_id);
                        result=nlohmann::json{
                            {"valid",false},
                            {"error","capture_request_state_changed"}};
                    }
                }

                if(result.is_null())
                {
                    DebugCaptureQueue::Result capture_result;
                    const bool capture_ready=
                        DebugCaptureQueue::GetResult(
                            capture_request_id,capture_result)
                        && capture_result.state
                            == DebugCaptureQueue::State::Succeeded;
                    result={
                        {"valid",true},
                        {"available",capture_ready},
                        {"run_id",cull_run_id},
                        {"capture_request_id",capture_request_id},
                        {"resource_id",capture.resource_id},
                        {"buffer_offset",capture.buffer_offset},
                        {"byte_count",capture.byte_count},
                        {"frame_serial",capture.frame_serial},
                        {"record_capacity",capture.record_capacity},
                        {"header_bytes",sizeof(hgl::ecs::CullDiagnosticGPUBufferHeader)},
                        {"record_bytes",sizeof(hgl::ecs::CullDiagnosticGPURecord)},
                        {"capture",debug_bridge::DebugJsonFromText(
                            DebugCaptureQueue::GetResultJSON(capture_request_id))}
                    };
                }
            }
        }
        else if(method=="compare_cull_diagnostic")
        {
            const nlohmann::json &params=parsed.GetParams();
            uint64_t snapshot_id=0u;
            const auto snapshot_it=params.find("snapshot_id");
            const bool has_snapshot_id=snapshot_it!=params.end();
            bool valid_snapshot_id=true;
            if(has_snapshot_id)
            {
                if(!snapshot_it->is_number_unsigned())
                    valid_snapshot_id=false;
                else
                {
                    snapshot_id=snapshot_it->get<uint64_t>();
                    valid_snapshot_id=snapshot_id!=0u;
                }
            }
            hgl::ValueArray<hgl::ecs::CullDiagnosticIdentity> baseline_visible;
            hgl::ValueArray<hgl::ecs::CullDiagnosticIdentity> rejected;
            uint32_t candidate_count=0u;
            uint32_t passed_count=0u;
            uint32_t rejected_count=0u;
            uint32_t not_evaluated_count=0u;
            uint32_t overflow_count=0u;
            uint32_t baseline_world_id=0u;
            uint32_t rejected_world_id=0u;
            uint32_t baseline_frame_serial=0u;
            uint32_t rejected_frame_serial=0u;
            const auto coverage_it=params.find("identity_coverage_complete");
            const bool coverage_complete=coverage_it!=params.end()
                && coverage_it->is_boolean()
                && coverage_it->get<bool>();
            const bool valid_inputs=
                ReadUInt32Member(params,"candidate_count",candidate_count)
                && ReadUInt32Member(params,"passed_count",passed_count)
                && ReadUInt32Member(params,"rejected_count",rejected_count)
                && ReadUInt32Member(params,"not_evaluated_count",not_evaluated_count)
                && ReadUInt32Member(params,"overflow_count",overflow_count)
                && ReadUInt32Member(params,"baseline_world_id",baseline_world_id)
                && ReadUInt32Member(params,"rejected_world_id",rejected_world_id)
                && ReadUInt32Member(params,"baseline_frame_serial",baseline_frame_serial)
                && ReadUInt32Member(params,"rejected_frame_serial",rejected_frame_serial)
                && coverage_it!=params.end()
                && coverage_it->is_boolean()
                && ParseCullDiagnosticIdentities(
                    params,"baseline_visible",baseline_visible,false)
                && ParseCullDiagnosticIdentities(
                    params,"rejected",rejected,true);

            hgl::ecs::CullDiagnosticSnapshot snapshot;
            const bool has_run=has_cull_run_id
                && GetCullDiagnosticController().GetSnapshot(
                    cull_run_id,snapshot);
            if(!has_run)
                result=nlohmann::json{{"valid",false},{"error","unknown_run"}};
            else if(!valid_snapshot_id
                    || (has_snapshot_id
                        && snapshot.snapshot_id!=snapshot_id))
                result=nlohmann::json{{"valid",false},{"error","invalid_snapshot"}};
            else if(!valid_inputs)
                result=nlohmann::json{{"valid",false},{"error","invalid_comparison_evidence"}};
            else
            {
                hgl::ValueArray<hgl::ecs::CullDiagnosticIdentity> misculled;
                const bool no_misculled=
                    hgl::ecs::CullDiagnosticComparator::CompareVisibleToRejected(
                        baseline_visible,rejected,misculled);
                const bool same_snapshot=
                    baseline_world_id!=0u
                    && baseline_world_id==rejected_world_id
                    && baseline_frame_serial==rejected_frame_serial
                    && snapshot.source_world_id==rejected_world_id
                    && snapshot.source_frame_serial!=0u
                    && snapshot.source_frame_serial==rejected_frame_serial;
                const bool pass=
                    no_misculled
                    && candidate_count
                        == static_cast<uint32_t>(baseline_visible.GetCount())
                    && rejected_count
                        == static_cast<uint32_t>(rejected.GetCount())
                    && hgl::ecs::CullDiagnosticComparator::CanReportPass(
                        candidate_count,passed_count,rejected_count,
                        not_evaluated_count,overflow_count,
                        static_cast<uint32_t>(misculled.GetCount()),
                        same_snapshot,coverage_complete);

                nlohmann::json misculled_ids=nlohmann::json::array();
                const int report_count=misculled.GetCount()<256
                    ?misculled.GetCount():256;
                for(int i=0;i<report_count;++i)
                {
                    const auto &identity=misculled[i];
                    misculled_ids.push_back({
                        {"entity_index",identity.entity_index},
                        {"entity_generation",identity.entity_generation},
                        {"template_id",identity.template_id},
                        {"part_row",identity.part_row},
                        {"meshlet_row",identity.meshlet_row},
                        {"geometry_id",identity.geometry_id}});
                }

                result={
                    {"valid",true},
                    {"pass",pass},
                    {"status",pass?"pass":(misculled.GetCount()?"mis_cull":"incomplete")},
                    {"same_snapshot",same_snapshot},
                    {"identity_coverage_complete",coverage_complete},
                    {"overflow_count",overflow_count},
                    {"candidate_count",candidate_count},
                    {"passed_count",passed_count},
                    {"rejected_count",rejected_count},
                    {"not_evaluated_count",not_evaluated_count},
                    {"misculled_count",misculled.GetCount()},
                    {"misculled_ids",misculled_ids},
                    {"misculled_ids_truncated",misculled.GetCount()>report_count}
                };
            }
        }
        else if(method=="run_cull_acceptance")
        {
            const nlohmann::json &params=parsed.GetParams();
            hgl::ecs::CullAcceptanceInput input;
            const auto coverage_it=params.find("identity_coverage_complete");
            const bool valid_inputs=
                ReadUInt32Member(params,"candidate_count",input.candidate_count)
                && ReadUInt32Member(params,"passed_count",input.passed_count)
                && ReadUInt32Member(params,"rejected_count",input.rejected_count)
                && ReadUInt32Member(params,"not_evaluated_count",
                                    input.not_evaluated_count)
                && ReadUInt32Member(params,"overflow_count",input.overflow_count)
                && ReadUInt32Member(params,"baseline_frame_serial",
                                    input.baseline_frame_serial)
                && ReadUInt32Member(params,"rejected_frame_serial",
                                    input.rejected_frame_serial)
                && coverage_it!=params.end()
                && coverage_it->is_boolean()
                && ParseCullDiagnosticIdentities(
                    params,"baseline_visible",input.baseline_visible,false)
                && ParseCullDiagnosticDecisions(params,input.decisions);

            if(!valid_inputs)
                result=nlohmann::json{
                    {"valid",false},{"error","invalid_acceptance_evidence"}};
            else
            {
                input.identity_coverage_complete=coverage_it->get<bool>();

                const hgl::ecs::CullAcceptanceResult acceptance=
                    hgl::ecs::CullAcceptanceRunner::Evaluate(input);

                nlohmann::json samples=nlohmann::json::array();
                for(int i=0;i<acceptance.samples.GetCount();++i)
                {
                    const hgl::ecs::CullDiagnosticIdentity &identity=
                        acceptance.samples[i];
                    samples.push_back({
                        {"entity_index",identity.entity_index},
                        {"entity_generation",identity.entity_generation},
                        {"template_id",identity.template_id},
                        {"part_row",identity.part_row},
                        {"meshlet_row",identity.meshlet_row},
                        {"geometry_id",identity.geometry_id}});
                }

                result={
                    {"valid",true},
                    {"pass",acceptance.status
                        ==hgl::ecs::CullAcceptanceStatus::Pass},
                    {"status",hgl::ecs::CullAcceptanceRunner::StatusName(
                        acceptance.status)},
                    {"reason",acceptance.reason},
                    {"frame_serial",acceptance.frame_serial},
                    {"candidate_count",acceptance.candidate_count},
                    {"early_rejected_count",acceptance.early_rejected_count},
                    {"late_rejected_count",acceptance.late_rejected_count},
                    {"misculled_count",acceptance.misculled_count},
                    {"overflow_count",acceptance.overflow_count},
                    {"samples",samples},
                    {"samples_truncated",
                        acceptance.misculled_count>acceptance.samples.GetCount()}
                };
            }
        }
        else if(method=="cancel_cull_diagnostic")
        {
            hgl::ecs::CullDiagnosticController &controller=GetCullDiagnosticController();
            hgl::ecs::CullDiagnosticCaptureInfo capture;
            const bool has_capture=has_cull_run_id
                && controller.GetCaptureInfo(cull_run_id,capture);
            if(!has_cull_run_id
               || !controller.Cancel(cull_run_id))
                result=nlohmann::json{{"valid",false},{"error","unknown_or_terminal_run"}};
            else
            {
                if(has_capture && capture.request_id)
                    DebugCaptureQueue::Cancel(capture.request_id);
                result=MakeCullDiagnosticSnapshotJSON(cull_run_id);
            }
        }
        else if(method=="release_cull_diagnostic")
        {
            hgl::ecs::CullDiagnosticController &controller=GetCullDiagnosticController();
            hgl::ecs::CullDiagnosticSnapshot snapshot;
            if(!has_cull_run_id
               || !controller.GetSnapshot(cull_run_id,snapshot))
                result=nlohmann::json{{"valid",false},{"error","unknown_run"}};
            else
            {
                hgl::ecs::CullDiagnosticCaptureInfo capture;
                bool released=true;
                if(controller.GetCaptureInfo(cull_run_id,capture)
                   && capture.request_id)
                {
                    DebugCaptureQueue::Result capture_result;
                    if(!DebugCaptureQueue::GetResult(
                            capture.request_id,capture_result)
                       || capture_result.state==DebugCaptureQueue::State::Queued
                       || capture_result.state==DebugCaptureQueue::State::Capturing)
                        released=false;
                    else
                        released=DebugCaptureQueue::Release(capture.request_id);
                }

                if(!released)
                    result=nlohmann::json{
                        {"valid",false},
                        {"error","capture_not_terminal_or_release_failed"}};
                else
                {
                    controller.Reset();
                    result=nlohmann::json{
                        {"valid",true},
                        {"released",true},
                        {"run_id",cull_run_id}};
                }
            }
        }
        else if(method=="cancel_capture")
            result=has_request_id && DebugCaptureQueue::Cancel(request_id)
                  ?nlohmann::json{{"valid",true}}
                  :nlohmann::json{{"valid",false},{"error","request_not_queued_or_unknown"}};
        else if(method=="dump_buffer" || method=="dump_render_target")
            result=nlohmann::json{
                {"valid",false},
                {"error","deprecated_dump_api"},
                {"reason","Use list_capture_targets/list_capture_buffers plus capture_frame/capture_buffer"}};
        else if(method=="inspect_camera_viewport")
            result=MakeCameraViewportJSON();
        else
        {
            protocol_error=true;
            result=nlohmann::json{{"code",-32601},{"message","Method not found"}};
        }
    }

    if(SendPipeResponse(pipe_handle,stop_event,valid?parsed.GetId():nlohmann::json(),result,protocol_error))
        WaitForClientClose(pipe_handle,stop_event);
    else if(!IsStopRequested())
        GLogError(u8"[DebugBridge] Failed to send pipe response");
    DisconnectNamedPipe(pipe_handle);
    CloseHandle(pipe_handle);
    pipe_handle=INVALID_HANDLE_VALUE;
    return !IsStopRequested();
#else
    return false;
#endif
}
}//namespace hgl::graph

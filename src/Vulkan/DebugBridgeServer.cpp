#include<hgl/vk/DebugBridgeServer.h>
#include<hgl/vk/RenderHealthLedger.h>
#include<hgl/vk/FrameDebugger.h>
#include<hgl/vk/DebugCaptureQueue.h>
#include<hgl/vk/DebugSnapshotQueue.h>
#include<hgl/vk/ResourceTelemetryJson.h>
#if ULRE_ENABLE_PROFILING
#include<hgl/vk/VKQueryProfiler.h>
#endif
#include<hgl/vk/VKSyncTrace.h>
#if ULRE_ENABLE_DEBUG_VIEW
#include<hgl/vk/DebugViewState.h>
#include<hgl/mtl/DebugViewMode.h>
#endif
#include<hgl/ecs/support/cull/CullDiagnosticController.h>
#include<hgl/ecs/support/cull/CullDiagnosticComparator.h>
#include<hgl/ecs/support/cull/CullAcceptanceRunner.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/core/ResourceTelemetryLedger.h>
#include<hgl/time/Time.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/log/LogMessage.h>
#include<hgl/log/RingBufferLogger.h>
#include<hgl/ecs/support/storage/FrameProfiler.h>
#include<hgl/core/ProfileFrameStore.h>
#include<hgl/ecs/support/render/RenderProfileRuntime.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/sync/Mutex.h>
#include "DebugBridgeProtocol.h"
#include "DebugBridgeJson.h"
#include<hgl/vk/VkContractAliases.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::vk
{
#ifdef _WIN32
static nlohmann::json MakeMetricsJSON()
{
#if ULRE_ENABLE_PROFILING
    GpuQueryProfiler *profiler=GpuQueryProfiler::GetActive();
    if(!profiler) return nlohmann::json{{"valid",false}};
    GpuQueryProfiler::FrameMetric frame;
    if(!profiler->GetLatestFrameSnapshot(frame))
        return nlohmann::json{{"valid",false}};

    nlohmann::json passes=nlohmann::json::array();
    for(uint32_t i=0;i<frame.pass_count;i++)
    {
        const GpuQueryProfiler::PassMetric &pass=frame.passes[i];
        passes.push_back({{"name",pass.name.c_str()},{"gpu_time_ms",pass.gpu_ms},
            {"has_stats",pass.has_stats}});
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
        {"partial",frame.partial},
        {"dropped_pass_count",frame.dropped_pass_count},
        {"timestamp_period_ns",profiler->GetTimestampPeriodNs()},
        {"stats_supported",profiler->IsStatsSupported()},
        {"passes",passes},
        {"cpu_profile",cpu_profile}};
#else
    return nlohmann::json{{"valid",false},{"error","profiling_disabled"}};
#endif
}

static bool ParseLogLevelName(const AnsiString &text,hgl::LogLevel &out)
{
    if(text=="verbose"){ out=hgl::LogLevel::Verbose; return true; }
    if(text=="debug")  { out=hgl::LogLevel::Debug;   return true; }
    if(text=="info")   { out=hgl::LogLevel::Info;    return true; }
    if(text=="notice") { out=hgl::LogLevel::Notice;  return true; }
    if(text=="warning"){ out=hgl::LogLevel::Warning; return true; }
    if(text=="error")  { out=hgl::LogLevel::Error;   return true; }
    if(text=="fatal")  { out=hgl::LogLevel::Fatal;   return true; }
    return false;
}

static const char *LogLevelName(const hgl::LogLevel level)
{
    switch(level)
    {
        case hgl::LogLevel::Verbose: return "verbose";
        case hgl::LogLevel::Debug:   return "debug";
        case hgl::LogLevel::Info:    return "info";
        case hgl::LogLevel::Notice:  return "notice";
        case hgl::LogLevel::Warning: return "warning";
        case hgl::LogLevel::Error:   return "error";
        case hgl::LogLevel::Fatal:   return "fatal";
        default:                     return "unknown";
    }
}

struct LogDictionaryState
{
    hgl::Mutex lock;
    uint64_t seq=0;
    uint64_t boot_wall_time_us=0;
    hgl::UnorderedMap<uint64_t,uint8_t> seen_files;
    hgl::UnorderedMap<uint64_t,uint8_t> seen_categories;
    hgl::UnorderedMap<uint64_t,OSString> seen_threads;
    nlohmann::json history=nlohmann::json::array();
};

static LogDictionaryState &GetLogDictionaryState()
{
    static LogDictionaryState state;
    return state;
}

static AnsiString OsToUtf8Ansi(const OSString &text)
{
    const U8String u8=ToU8String(text);
    return AnsiString(reinterpret_cast<const char*>(u8.c_str()),static_cast<int>(u8.Length()));
}

static void AppendLogDictEntry(LogDictionaryState &state,const char *kind,const uint64_t id,const AnsiString &name)
{
    ++state.seq;
    state.history.push_back({
        {"seq",state.seq},
        {"kind",kind},
        {"id",id},
        {"name",name.c_str()}});
}

static void SyncLogDictionaryLocked(LogDictionaryState &state)
{
    using namespace hgl::logger;

    if(state.boot_wall_time_us==0)
        state.boot_wall_time_us=GetLogBootWallTimeUs();

    const int file_count=GetLogFileNameCount();
    for(int i=0;i<file_count;++i)
    {
        uint32_t id=0;
        AnsiString name;
        if(!GetLogFileNameByIndex(i,id,name))
            continue;
        if(state.seen_files.ContainsKey(id))
            continue;

        state.seen_files.Add(id,1);
        AppendLogDictEntry(state,"file",id,name);
    }

    const int category_count=GetLogCategoryCount();
    for(int i=0;i<category_count;++i)
    {
        LogCategoryId id=0;
        OSString name;
        if(!GetLogCategoryByIndex(i,id,name))
            continue;
        if(state.seen_categories.ContainsKey(id))
            continue;

        state.seen_categories.Add(id,1);
        const AnsiString utf8=OsToUtf8Ansi(name);
        AppendLogDictEntry(state,"category",id,utf8);
    }

    const int thread_count=GetLogThreadCount();
    for(int i=0;i<thread_count;++i)
    {
        uint64_t id=0;
        OSString name;
        if(!GetLogThreadByIndex(i,id,name))
            continue;

        const OSString *seen=state.seen_threads.GetValuePointer(id);
        if(seen&&*seen==name)
            continue;

        if(!state.seen_threads.Update(id,name))
            state.seen_threads.Add(id,name);

        const AnsiString utf8=OsToUtf8Ansi(name);
        AppendLogDictEntry(state,"thread",id,utf8);
    }
}

static nlohmann::json MakeLogDictDelta(const uint64_t known_dict_seq)
{
    LogDictionaryState &state=GetLogDictionaryState();
    hgl::MutexLock lock(&state.lock);
    SyncLogDictionaryLocked(state);

    nlohmann::json files=nlohmann::json::array();
    nlohmann::json categories=nlohmann::json::array();
    nlohmann::json threads=nlohmann::json::array();

    for(const auto &entry:state.history)
    {
        const uint64_t entry_seq=entry["seq"].get<uint64_t>();
        if(entry_seq<=known_dict_seq)
            continue;

        nlohmann::json item={{"id",entry["id"]},{"name",entry["name"]}};

        if(entry["kind"]=="file")
            files.push_back(item);
        else if(entry["kind"]=="category")
            categories.push_back(item);
        else if(entry["kind"]=="thread")
            threads.push_back(item);
    }

    return nlohmann::json{
        {"seq",state.seq},
        {"full",known_dict_seq==0},
        {"boot_wall_time_us",state.boot_wall_time_us},
        {"files",files},
        {"categories",categories},
        {"threads",threads}};
}

static nlohmann::json MakeLogsJSON(const debug_bridge::Request &request,const bool force_frame_filter=false,const uint64_t forced_frame=0)
{
    using namespace hgl::logger;

    RingBufferLogger *ring=GetActiveLogRingBuffer();
    if(!ring)
        return nlohmann::json{{"valid",false},{"error","ring_unavailable"}};

    uint64_t after_sequence=0;
    uint64_t max_count=256;
    request.GetParamUInt64("after_sequence",after_sequence);
    if(!request.GetParamUInt64("max_count",max_count)||max_count==0)
        max_count=256;
    if(max_count>ring->GetCapacity())
        max_count=ring->GetCapacity();
    if(max_count>1024)
        max_count=1024;

    hgl::LogLevel min_level=hgl::LogLevel::Verbose;
    AnsiString level_text=request.GetParamString("min_level");
    if(level_text.IsEmpty())
        level_text=request.GetParamString("level");
    if(!level_text.IsEmpty()&&!ParseLogLevelName(level_text,min_level))
        return nlohmann::json{{"valid",false},{"error","unknown_log_level"}};

    uint64_t category_id=0;
    uint64_t thread_id=0;
    request.GetParamUInt64("category_id",category_id);
    request.GetParamUInt64("thread_id",thread_id);

    const AnsiString category_text=request.GetParamString("category");
    if(category_id==0&&!category_text.IsEmpty())
    {
        const LogCategoryId found=FindLogCategory(ToOSString(category_text.c_str()));
        if(found==InvalidLogCategoryId)
            return nlohmann::json{{"valid",false},{"error","unknown_log_category"}};
        category_id=found;
    }

    uint64_t frame_serial=0;
    bool filter_frame=force_frame_filter;
    if(force_frame_filter)
        frame_serial=forced_frame;
    else if(request.GetParamUInt64("frame_serial",frame_serial))
        filter_frame=true;

    hgl::ValueArray<RingBufferLogger::Record> records;
    records.Resize(static_cast<int>(max_count));
    const uint32_t count=ring->ReadAfter(after_sequence,records.GetData(),
                                         static_cast<uint32_t>(max_count),
                                         min_level,
                                         static_cast<LogCategoryId>(category_id),
                                         thread_id,filter_frame,frame_serial);

    uint64_t known_dict_seq=0;
    if(!request.HasParam("known_dict_seq")||!request.GetParamUInt64("known_dict_seq",known_dict_seq))
        known_dict_seq=0;

    nlohmann::json logs=nlohmann::json::array();
    uint64_t next_sequence=after_sequence;
    for(uint32_t i=0;i<count;++i)
    {
        const RingBufferLogger::Record &rec=records[i];
        logs.push_back({
            {"sequence_id",rec.sequence_id},
            {"timestamp_us",rec.timestamp_us},
            {"thread_id",rec.thread_id},
            {"frame_serial",rec.frame_serial},
            {"object_logger_id",rec.object_logger_id},
            {"object_id",rec.object_id},
            {"object_type_id",rec.object_type_id},
            {"category_id",rec.category_id},
            {"file_id",rec.file_id},
            {"line",rec.line},
            {"level",static_cast<int>(rec.level)},
            {"text",rec.text},
            {"text_length",rec.text_length},
            {"text_truncated",rec.text_truncated!=0}});
        next_sequence=rec.sequence_id;
    }

    return nlohmann::json{
        {"valid",true},
        {"logs",logs},
        {"count",count},
        {"next_sequence",next_sequence},
        {"latest_sequence",ring->GetLatestSequence()},
        {"dropped_count",ring->GetDroppedCount()},
        {"ring_capacity",ring->GetCapacity()},
        {"dict_delta",MakeLogDictDelta(known_dict_seq)}};
}

static nlohmann::json SetLogFilterJSON(const debug_bridge::Request &request)
{
    using namespace hgl::logger;

    const AnsiString level_text=request.GetParamString("level");
    hgl::LogLevel level=hgl::LogLevel::Verbose;
    if(level_text.IsEmpty()||!ParseLogLevelName(level_text,level))
        return nlohmann::json{{"valid",false},{"error","invalid_log_level"}};

    uint64_t category_id=0;
    uint64_t outputter_id=0;
    request.GetParamUInt64("category_id",category_id);
    request.GetParamUInt64("outputter_id",outputter_id);

    const AnsiString category_text=request.GetParamString("category");
    if(category_id==0&&!category_text.IsEmpty())
    {
        category_id=FindLogCategory(ToOSString(category_text.c_str()));
        if(category_id==InvalidLogCategoryId)
            return nlohmann::json{{"valid",false},{"error","unknown_log_category"}};
    }

    const AnsiString outputter_text=request.GetParamString("outputter");
    if(outputter_id==0&&!outputter_text.IsEmpty())
    {
        outputter_id=FindLogOutputter(ToOSString(outputter_text.c_str()));
        if(outputter_id==InvalidLogOutputterId)
            return nlohmann::json{{"valid",false},{"error","unknown_log_outputter"}};
    }

    bool ok=false;
    if(category_id!=0&&outputter_id!=0)
        ok=SetLogCategoryOutputterLevel(static_cast<LogCategoryId>(category_id),
                                        static_cast<LogOutputterId>(outputter_id),level);
    else if(category_id!=0)
        ok=SetLogCategoryLevel(static_cast<LogCategoryId>(category_id),level);
    else if(outputter_id!=0)
        ok=SetLogOutputterLevel(static_cast<LogOutputterId>(outputter_id),level);
    else
        return nlohmann::json{{"valid",false},{"error","missing_filter_target"}};

    if(!ok)
        return nlohmann::json{{"valid",false},{"error","filter_update_failed"}};

    return nlohmann::json{
        {"valid",true},
        {"category_id",category_id},
        {"outputter_id",outputter_id},
        {"level",LogLevelName(level)}};
}

static Mutex g_profile_frame_store_mutex;
static ValueArray<const profile::ProfileFrameStore *> g_profile_frame_stores;

void SetDebugBridgeProfileFrameStore(const profile::ProfileFrameStore *store)
{
    MutexLock lock(&g_profile_frame_store_mutex);
    g_profile_frame_stores.Clear();
    if(store)
        g_profile_frame_stores.Add(store);
}

void RegisterDebugBridgeProfileFrameStore(const profile::ProfileFrameStore *store)
{
    if(!store)
        return;
    MutexLock lock(&g_profile_frame_store_mutex);
    for(int i=0;i<g_profile_frame_stores.GetCount();++i)
    {
        if(g_profile_frame_stores[i]==store)
            return;
    }
    g_profile_frame_stores.Add(store);
}

void UnregisterDebugBridgeProfileFrameStore(const profile::ProfileFrameStore *store)
{
    if(!store)
        return;
    MutexLock lock(&g_profile_frame_store_mutex);
    for(int i=g_profile_frame_stores.GetCount()-1;i>=0;--i)
    {
        if(g_profile_frame_stores[i]==store)
            g_profile_frame_stores.DeleteSwap(i);
    }
}

static const char *ProfileSampleStateName(const profile::SampleState state)
{
    switch(state)
    {
        case profile::SampleState::Pending: return "pending";
        case profile::SampleState::Complete: return "complete";
        case profile::SampleState::Partial: return "partial";
        case profile::SampleState::Unsupported: return "unsupported";
        case profile::SampleState::Dropped: return "dropped";
        case profile::SampleState::Error: return "error";
        case profile::SampleState::NotExecuted: return "not_executed";
        default: return "unknown";
    }
}

static nlohmann::json MakeProfileStatusJSON(const profile::SampleStatus &status)
{
    return nlohmann::json{{"state",ProfileSampleStateName(status.state)},
                          {"reason",static_cast<uint32_t>(status.reason)}};
}

static nlohmann::json MakeProfileMergedFrameJSON(const profile::ProfileMergedFrame &frame)
{
    nlohmann::json spans=nlohmann::json::array();
    for(int i=0;i<frame.spans.GetCount();++i)
    {
        const profile::ProfileSpan &span=frame.spans[i];
        spans.push_back({{"span",span.context.span},{"parent",span.context.parent},
                         {"metric",span.metric},{"begin_ns",span.begin_ns},
                         {"end_ns",span.end_ns},{"open",span.open},
                         {"domain",span.context.domain==profile::SpanDomain::GPU?"gpu":"cpu"},
                         {"module_id",span.context.module_id},{"stage_id",span.context.stage_id},
                         {"system",span.context.system},{"view",span.context.view},
                         {"pass_instance",span.context.pass_instance},
                         {"element_type",span.context.element_type},
                         {"element_instance",span.context.element_instance},
                         {"correlation",span.context.correlation},
                         {"lane",span.context.lane},
                         {"status",MakeProfileStatusJSON(span.status)}});
    }

    nlohmann::json values=nlohmann::json::array();
    for(int i=0;i<frame.values.GetCount();++i)
    {
        const profile::ProfileValue &value=frame.values[i];
        values.push_back({{"metric",value.metric},{"value",value.value},
                          {"sequence",value.sequence},
                          {"module_id",value.context.module_id},
                          {"stage_id",value.context.stage_id},
                          {"system",value.context.system},{"view",value.context.view},
                          {"pass_instance",value.context.pass_instance},
                          {"element_type",value.context.element_type},
                          {"element_instance",value.context.element_instance},
                          {"correlation",value.context.correlation},
                          {"lane",value.context.lane},
                          {"status",MakeProfileStatusJSON(value.status)}});
    }

    nlohmann::json aggregates=nlohmann::json::array();
    for(int i=0;i<frame.aggregates.GetCount();++i)
    {
        const profile::ProfileAggregate &aggregate=frame.aggregates[i];
        aggregates.push_back({{"metric",aggregate.metric},{"value",aggregate.value},
                              {"contributors",aggregate.contributors},
                              {"status",MakeProfileStatusJSON(aggregate.status)}});
    }

    return nlohmann::json{{"status",MakeProfileStatusJSON(frame.status)},
                          {"spans",spans},{"values",values},{"aggregates",aggregates}};
}

static nlohmann::json MakeProfileFrameJSON(const debug_bridge::Request &request)
{
    uint64 session=0,frame=0,revision=0;
    if(!request.GetParamUInt64("session",session)
     ||!request.GetParamUInt64("frame",frame))
        return nlohmann::json{{"valid",false},{"error","missing_frame_key_selector"}};
    const profile::FrameKey key{session,frame};
    if(!key.IsValid())
        return nlohmann::json{{"valid",false},{"error","invalid_frame_key_selector"}};

    const bool has_revision=request.HasParam("revision");
    if(has_revision&&(!request.GetParamUInt64("revision",revision)||revision==0))
        return nlohmann::json{{"valid",false},{"error","invalid_revision_selector"}};

    ValueArray<const profile::ProfileFrameStore *> stores;
    {
        MutexLock lock(&g_profile_frame_store_mutex);
        stores=g_profile_frame_stores;
    }
    if(stores.IsEmpty())
        return nlohmann::json{{"valid",false},{"error","profile_store_unavailable"}};

    profile::FrameSnapshot snapshot;
    bool found=false;
    for(int i=0;i<stores.GetCount()&&!found;++i)
    {
        const profile::ProfileFrameStore *store=stores[i];
        if(!store)
            continue;
        found=has_revision
            ?store->ReadByKeyAndRevision(key,revision,snapshot)
            :store->GetSnapshot(key,snapshot);
    }
    if(!found)
        return nlohmann::json{{"valid",false},{"error","frame_or_revision_not_found"},
                              {"session",session},{"frame",frame},
                              {"requested_revision",revision}};

    nlohmann::json sources=nlohmann::json::array();
    for(uint32_t i=0;i<profile::kProfileSourceCount;++i)
    {
        sources.push_back({{"status",MakeProfileStatusJSON(snapshot.source_status[i])},
                           {"data",MakeProfileMergedFrameJSON(snapshot.source_data[i])}});
    }

    nlohmann::json dictionary_metrics=nlohmann::json::array();
    const profile::ProfileRegistry &registry=ecs::profile::Builtin().registry;
    for(profile::MetricID id=1;;++id)
    {
        profile::MetricDefinition definition;
        if(!registry.Describe(id,definition))
            break;
        dictionary_metrics.push_back({{"id",id},{"name",definition.name.c_str()},
                                      {"kind",static_cast<uint32_t>(definition.kind)},
                                      {"unit",static_cast<uint32_t>(definition.unit)},
                                      {"aggregate",static_cast<uint32_t>(definition.aggregate)}});
    }

    return nlohmann::json{{"schema","ulre.profile.frame"},{"schema_version",1},
                          {"valid",true},
                          {"dictionary",{{"version",snapshot.policy.dictionary_version},{"metrics",dictionary_metrics}}},
                          {"key",{{"session",snapshot.key.session},{"frame",snapshot.key.frame}}},
                          {"source",{{"world",snapshot.source.world},
                                     {"world_frame",snapshot.source.world_frame},
                                     {"device_generation",snapshot.source.device_generation}}},
                          {"serial",snapshot.serial},{"revision",snapshot.revision},
                          {"requested_revision",has_revision?revision:snapshot.revision},
                          {"overall",MakeProfileStatusJSON(snapshot.overall)},
                          {"sources",sources}};
}

static nlohmann::json MakeTelemetryFrameJSON(const debug_bridge::Request &request)
{
    uint64_t frame_serial=0;
    const bool has_frame=request.GetParamUInt64("frame_serial",frame_serial);
    if(!has_frame)
        frame_serial=hgl::logger::GetLogFrameSerial();

    nlohmann::json cpu_profile=nlohmann::json{{"valid",false}};
    hgl::ecs::FrameProfiler::Snapshot snapshot;
    if(hgl::ecs::FrameProfiler::GetSnapshot(snapshot)&&snapshot.valid)
    {
        nlohmann::json slots=nlohmann::json::array();
        for(uint32_t i=0;i<hgl::ecs::kFrameProfileSlotCount;++i)
            slots.push_back({{"name",hgl::ecs::GetFrameProfileSlotName(static_cast<hgl::ecs::FrameProfileSlot>(i))},
                             {"us",snapshot.us[i]}});

        nlohmann::json counts=nlohmann::json::array();
        for(uint32_t i=0;i<hgl::ecs::kFrameProfileCountCount;++i)
            counts.push_back({{"name",hgl::ecs::GetFrameProfileCountName(static_cast<hgl::ecs::FrameProfileCount>(i))},
                              {"value",snapshot.count[i]}});

        cpu_profile={
            {"valid",true},
            {"slots",slots},
            {"counts",counts},
            {"total_us",snapshot.total_us},
            {"samples",snapshot.samples},
            {"dropped",snapshot.dropped}};
    }

    return nlohmann::json{
        {"valid",true},
        {"frame_serial",frame_serial},
        {"cpu_profile",cpu_profile},
        {"gpu_profile",MakeMetricsJSON()},
        {"render_health",debug_bridge::DebugJsonFromText(RenderHealthLedger::GetStatusJSON())},
        {"logs",MakeLogsJSON(request,has_frame,frame_serial)}};
}

static nlohmann::json MakeDebugViewJSON()
{
#if ULRE_ENABLE_DEBUG_VIEW
    return debug_bridge::DebugJsonFromText(DebugViewState::GetStatusJSON());
#else
    return nlohmann::json{{"valid",false},{"error","debug_view_disabled"}};
#endif
}

static nlohmann::json MakeCameraViewportJSON()
{
    return nlohmann::json{
        {"valid",false},
        {"status","unavailable"},
        {"error","camera_viewport_contract_not_sampled"}};
}

static nlohmann::json SetDebugViewFromRequest(const char *mode_name,const char *policy_name=nullptr)
{
#if ULRE_ENABLE_DEBUG_VIEW
    ::hgl::mtl::DebugViewMode mode;

    if(!::hgl::mtl::ParseDebugViewMode(mode_name,mode))
        return nlohmann::json{{"valid",false},{"error","unknown_debug_view_mode"}};

    if(policy_name && policy_name[0])
    {
        ::hgl::mtl::DebugViewPolicy policy;
        if(!::hgl::mtl::ParseDebugViewPolicy(policy_name,policy))
            return nlohmann::json{{"valid",false},{"error","unknown_debug_view_policy"}};
        DebugViewState::SetPolicy(policy);
    }

    DebugViewState::RequestMode(mode);
    return MakeDebugViewJSON();
#else
    (void)mode_name;
    (void)policy_name;
    return nlohmann::json{{"valid",false},{"error","debug_view_disabled"}};
#endif
}

static hgl::ecs::CullDiagnosticController &GetCullDiagnosticController()
{
    return hgl::ecs::CullDiagnosticController::GetActive();
}

// ── get_sync_trace：序列化与分页 ─────────────────────────────────────────
//
// 三条硬约束（§4.2）：
//  - stage/access 用十六进制字符串 + 名称数组，绝不用 JSON number（64 位精度）；
//  - 一页按**实际编码字节**截断，不超 256 KiB；单条放不下就明确报错；
//  - 分页只对不可变 capture 有效，被淘汰返回 capture_expired，不静默换帧；
//  - capture_id 单独可请求该 capture 首页；cursor 内嵌 ID 必须与请求 ID 一致。

static constexpr uint32_t kSyncTracePageDefaultLimit = 128;
static constexpr uint32_t kSyncTracePageMaxLimit     = 256;
static constexpr size_t   kSyncTracePageMaxBytes     = 256u*1024u;

static const char *SyncStageBitName(const uint32_t bit)
{
    switch(static_cast<VkPipelineStageFlagBits2>(1ull<<bit))
    {
        case VK_PIPELINE_STAGE_2_NONE:                        return "NONE";
        case VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT:             return "TOP_OF_PIPE";
        case VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT:           return "DRAW_INDIRECT";
        case VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT:            return "VERTEX_INPUT";
        case VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT:           return "VERTEX_SHADER";
        case VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT:    return "EARLY_FRAGMENT_TESTS";
        case VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT:     return "LATE_FRAGMENT_TESTS";
        case VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT:         return "FRAGMENT_SHADER";
        case VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT: return "COLOR_ATTACHMENT_OUTPUT";
        case VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT:          return "COMPUTE_SHADER";
        case VK_PIPELINE_STAGE_2_TRANSFER_BIT:                return "TRANSFER";
        case VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT:            return "ALL_GRAPHICS";
        case VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT:            return "ALL_COMMANDS";
        case VK_PIPELINE_STAGE_2_HOST_BIT:                    return "HOST";
        case VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT:         return "TASK_SHADER";
        case VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT:         return "MESH_SHADER";
        default:                                              return nullptr;
    }
}

static const char *SyncAccessBitName(const uint32_t bit)
{
    switch(static_cast<VkAccessFlagBits2>(1ull<<bit))
    {
        case VK_ACCESS_2_NONE:                          return "NONE";
        case VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT:     return "INDIRECT_COMMAND_READ";
        case VK_ACCESS_2_SHADER_SAMPLED_READ_BIT:       return "SHADER_SAMPLED_READ";
        case VK_ACCESS_2_SHADER_READ_BIT:               return "SHADER_READ";
        case VK_ACCESS_2_SHADER_WRITE_BIT:              return "SHADER_WRITE";
        case VK_ACCESS_2_SHADER_STORAGE_READ_BIT:       return "SHADER_STORAGE_READ";
        case VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT:      return "SHADER_STORAGE_WRITE";
        case VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT:     return "COLOR_ATTACHMENT_READ";
        case VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT:    return "COLOR_ATTACHMENT_WRITE";
        case VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT:  return "DEPTH_STENCIL_ATTACHMENT_READ";
        case VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT: return "DEPTH_STENCIL_ATTACHMENT_WRITE";
        case VK_ACCESS_2_TRANSFER_READ_BIT:             return "TRANSFER_READ";
        case VK_ACCESS_2_TRANSFER_WRITE_BIT:            return "TRANSFER_WRITE";
        case VK_ACCESS_2_HOST_READ_BIT:                 return "HOST_READ";
        case VK_ACCESS_2_HOST_WRITE_BIT:                return "HOST_WRITE";
        case VK_ACCESS_2_MEMORY_READ_BIT:               return "MEMORY_READ";
        case VK_ACCESS_2_MEMORY_WRITE_BIT:              return "MEMORY_WRITE";
        default:                                        return nullptr;
    }
}

/// `{"hex":"0x0000...","names":[...]}`。名称未知的位用 `"0x<bit>"` 保留，绝不丢位。
static nlohmann::json SyncMaskJSON(const uint64_t mask,
                                   const char *(*name_of)(uint32_t))
{
    char hex[19];
    std::snprintf(hex,sizeof(hex),"0x%016llx",static_cast<unsigned long long>(mask));

    nlohmann::json names=nlohmann::json::array();
    for(uint32_t bit=0;bit<64;++bit)
    {
        if((mask&(1ull<<bit))==0u)
            continue;

        const char *name=name_of(bit);
        if(name)
            names.push_back(name);
        else
        {
            char raw[16];
            std::snprintf(raw,sizeof(raw),"0x%x",bit);
            names.push_back(raw);
        }
    }

    return nlohmann::json{{"hex",hex},{"names",names}};
}

static const char *SyncRecordStatusName(const uint32_t status)
{
    switch(static_cast<SyncRecordStatus>(status))
    {
        case SyncRecordStatus::None:      return "none";
        case SyncRecordStatus::Recording: return "recording";
        case SyncRecordStatus::Recorded:  return "recorded";
        case SyncRecordStatus::Aborted:   return "aborted";
    }
    return "unknown";
}

static const char *SyncSubmitStatusName(const uint32_t status)
{
    switch(static_cast<SyncSubmitStatus>(status))
    {
        case SyncSubmitStatus::NotSubmitted: return "not_submitted";
        case SyncSubmitStatus::Submitted:    return "submitted";
        case SyncSubmitStatus::Failed:       return "failed";
        case SyncSubmitStatus::Unknown:      return "unknown";
    }
    return "unknown";
}

static nlohmann::json SyncCoverageJSON(const uint32_t coverage)
{
    nlohmann::json names=nlohmann::json::array();
    if(coverage&kSyncCoverageWrapper)     names.push_back("wrapper");
    if(coverage&kSyncCoverageManual)      names.push_back("manual");
    if(coverage&kSyncCoverageBoundary)    names.push_back("boundary");
    if(coverage&kSyncCoveragePartial)     names.push_back("partial");
    if(coverage&kSyncCoverageExternal)    names.push_back("external");
    if(coverage&kSyncCoverageDeclaredUse) names.push_back("declared_use");

    // 未声明的区域在这里显式列出，避免把"零丢失"读成"全覆盖"。
    nlohmann::json missing=nlohmann::json::array();
    if((coverage&kSyncCoverageDeclaredUse)==0u)
        missing.push_back("no_declared_use");
    if((coverage&kSyncCoverageBoundary)==0u)
        missing.push_back("no_boundary_observed");

    return nlohmann::json{{"names",names},{"missing",missing}};
}

static nlohmann::json SyncPassNameJSON(const SyncTraceFrame &frame,const uint32_t name_index)
{
    if(name_index>=frame.name_count || name_index>=kMaxSyncPassNames)
        return nlohmann::json(nullptr);
    return nlohmann::json(frame.names[name_index]);
}

static nlohmann::json SyncUseEntryJSON(const SyncTraceFrame &frame,const SyncTraceUse &use)
{
    const SyncUseRecord &r=use.use;

    nlohmann::json entry{
        {"entry","use"},
        {"event_id",std::to_string(use.event_id)},
        {"order",std::to_string(use.order)},
        {"pass_id",use.pass_index},
        {"pass_name",SyncPassNameJSON(frame,use.name_index)},
        {"resource_id",std::to_string(r.resource_id)},
        {"generation",std::to_string(r.generation)},
        {"resource_kind",static_cast<uint32_t>(r.resource_kind)},
        {"stage",SyncMaskJSON(r.stage_mask,SyncStageBitName)},
        {"access",SyncMaskJSON(r.access_mask,SyncAccessBitName)},
        {"read_write",r.read_write==static_cast<uint32_t>(SyncUseAccess::Unknown)?"unknown"
                     :r.read_write==static_cast<uint32_t>(SyncUseAccess::Write)?"write"
                     :r.read_write==static_cast<uint32_t>(SyncUseAccess::ReadWrite)?"read_write"
                     :"read"},
        {"declaration_source",r.declaration_source==static_cast<uint32_t>(SyncDeclarationSource::Declared)?"declared"
                             :r.declaration_source==static_cast<uint32_t>(SyncDeclarationSource::External)?"external"
                             :"unknown"},
        {"identity_unknown",(r.flags&kSyncEventIdentityUnknown)!=0u},
    };

    if(r.resource_kind==static_cast<uint32_t>(SyncResourceKind::Buffer))
    {
        entry["offset"]=std::to_string(r.offset);
        entry["size"]=std::to_string(r.size);
        entry["whole_size"]=(r.flags&kSyncEventWholeSize)!=0u;
        entry["layout"]=nullptr;
    }
    else
    {
        entry["aspect_mask"]=r.aspect_mask;
        entry["base_mip"]=r.base_mip;
        entry["level_count"]=r.level_count;
        entry["base_layer"]=r.base_layer;
        entry["layer_count"]=r.layer_count;
        entry["layout"]=r.layout;
    }

    return entry;
}

static nlohmann::json SyncBarrierEntryJSON(const SyncTraceFrame &frame,const SyncTraceEvent &event)
{
    nlohmann::json entry{
        {"entry","barrier"},
        {"event_id",std::to_string(event.event_id)},
        {"pass_id",event.pass_index},
        {"pass_name",SyncPassNameJSON(frame,event.name_index)},
        {"resource_kind",event.resource_kind},
        {"native_handle",std::to_string(event.resource_handle)},
        {"src_stage",SyncMaskJSON(event.src_stage,SyncStageBitName)},
        {"dst_stage",SyncMaskJSON(event.dst_stage,SyncStageBitName)},
        {"src_access",SyncMaskJSON(event.src_access,SyncAccessBitName)},
        {"dst_access",SyncMaskJSON(event.dst_access,SyncAccessBitName)},
        {"origin",event.origin==static_cast<uint32_t>(SyncBarrierOrigin::Automatic)?"automatic"
                 :event.origin==static_cast<uint32_t>(SyncBarrierOrigin::Manual)?"manual"
                 :"external"},
        {"identity_unknown",(event.flags&kSyncEventIdentityUnknown)!=0u},
        {"pnext_unsupported",(event.flags&kSyncEventPnextUnsupported)!=0u},
        {"truncated",(event.flags&kSyncEventTruncated)!=0u},
        // R7：barrier 的稳定身份（登记成功时）；审计端据此与 use 声明如实关联
        {"resource_id",std::to_string(event.resource_id)},
        {"generation",std::to_string(event.generation)},
        {"src_queue_family",event.src_queue_family},
        {"dst_queue_family",event.dst_queue_family},
        // 手工屏障没有因果数据：只能是 unknown，禁止编造依赖原因。
        {"dependency_reasons",(event.origin==static_cast<uint32_t>(SyncBarrierOrigin::Manual))
                              ?nlohmann::json::array({"reason_unknown"})
                              :nlohmann::json::array()},
    };

    if(event.resource_kind==static_cast<uint32_t>(SyncResourceKind::Buffer))
    {
        entry["offset"]=std::to_string(event.offset);
        entry["size"]=std::to_string(event.size);
        entry["whole_size"]=(event.flags&kSyncEventWholeSize)!=0u;
        entry["old_layout"]=nullptr;
        entry["new_layout"]=nullptr;
    }
    else
    {
        entry["offset"]=nullptr;
        entry["size"]=nullptr;
        entry["old_layout"]=event.old_layout;
        entry["new_layout"]=event.new_layout;
        entry["aspect_mask"]=event.aspect_mask;
        entry["base_mip"]=event.base_mip;
        entry["level_count"]=event.level_count;
        entry["base_layer"]=event.base_layer;
        entry["layer_count"]=event.layer_count;
    }

    return entry;
}

static nlohmann::json SyncBoundaryEntryJSON(const SyncTraceBoundary &boundary)
{
    const char *kind="unknown";
    switch(static_cast<SyncBoundaryKind>(boundary.kind))
    {
        case SyncBoundaryKind::Acquire:      kind="acquire"; break;
        case SyncBoundaryKind::Submit:       kind="submit"; break;
        case SyncBoundaryKind::Present:      kind="present"; break;
        case SyncBoundaryKind::CommandReset: kind="command_reset"; break;
        case SyncBoundaryKind::DeviceLost:   kind="device_lost"; break;
    }

    return nlohmann::json{
        {"kind",kind},
        {"success",boundary.success!=0u},
        {"sequence",std::to_string(boundary.sequence)}};
}

/**
 * 一页的游标（不透明字符串）：`<capture_id>:<offset>`。
 *
 * `offset` 走的是"use 在前、barrier 在后"的合并序号——两类事件字段不同，
 * 但对外必须是**一条有序序列**，否则客户端无法判断自己读到哪了。
 */
static bool ParseSyncTraceCursor(const AnsiString &text,uint64_t &capture_id,uint64_t &offset)
{
    const char *raw=text.c_str();
    if(!raw || !raw[0])
        return false;

    uint64_t values[2]={0,0};
    uint32_t field=0;
    bool has_digit=false;

    for(const char *p=raw;;++p)
    {
        if(*p>='0' && *p<='9')
        {
            if(field>=2)
                return false;
            if(values[field]>UINT64_MAX/10u)
                return false;
            values[field]=values[field]*10u+static_cast<uint64_t>(*p-'0');
            has_digit=true;
            continue;
        }

        if(*p==':')
        {
            if(!has_digit || field!=0)
                return false;
            ++field;
            has_digit=false;
            continue;
        }

        if(*p==0)
            break;

        return false;
    }

    if(field!=1 || !has_digit)
        return false;

    capture_id=values[0];
    offset=values[1];
    return true;
}

static AnsiString MakeSyncTraceCursor(const uint64_t capture_id,const uint64_t offset)
{
    AnsiString text=AnsiString::numberOf(capture_id);
    text+=":";
    text+=AnsiString::numberOf(offset);
    return text;
}

static nlohmann::json MakeSyncTraceJSON(const debug_bridge::Request &request)
{
    constexpr const char *kUnavailable="sync_trace_unavailable";

    if(!SyncTrace::IsEnabled())
        return nlohmann::json{{"valid",false},{"status","disabled"},{"reason",kUnavailable}};

    uint64_t world_id=0;
    uint64_t frame_serial=0;
    uint64_t capture_id=0;
    uint64_t limit=kSyncTracePageDefaultLimit;

    const bool has_world    =request.GetParamUInt64("world_id",world_id);
    const bool has_serial   =request.GetParamUInt64("frame_serial",frame_serial);
    const bool has_capture  =request.GetParamUInt64("capture_id",capture_id);
    const bool has_cursor   =request.HasParam("cursor");
    const bool has_limit    =request.GetParamUInt64("limit",limit);

    if(has_limit)
    {
        if(limit==0u || limit>kSyncTracePageMaxLimit)
            return nlohmann::json{{"valid",false},{"status","invalid_argument"},
                                  {"reason","invalid_limit"}};
    }

    // 分页与按 capture 精确选择（§4.2 / R6）：
    //  - cursor 只能与 capture_id 搭配，且不得再带 world/frame 选择器；
    //  - cursor 内嵌 ID 与请求 capture_id 分别解析后比对，不一致立即报错，
    //    绝不静默切换到另一个 capture；
    //  - capture_id 单独出现（无 cursor）＝请求该 capture 的第一页；
    //    与 world/frame 选择器同现属于歧义组合，明确拒绝。
    uint64_t cursor_offset=0;
    if(has_cursor)
    {
        if(!has_capture || has_world || has_serial)
            return nlohmann::json{{"valid",false},{"status","invalid_argument"},
                                  {"reason","cursor_requires_capture_id_only"}};

        uint64_t cursor_capture_id=0;
        if(!ParseSyncTraceCursor(request.GetParamString("cursor"),cursor_capture_id,cursor_offset))
            return nlohmann::json{{"valid",false},{"status","invalid_argument"},
                                  {"reason","invalid_cursor"}};
        if(cursor_capture_id!=capture_id)
            return nlohmann::json{{"valid",false},{"status","invalid_argument"},
                                  {"reason","cursor_capture_id_mismatch"},
                                  {"requested_capture_id",std::to_string(capture_id)},
                                  {"cursor_capture_id",std::to_string(cursor_capture_id)}};
    }
    else if(has_capture && (has_world || has_serial))
    {
        return nlohmann::json{{"valid",false},{"status","invalid_argument"},
                              {"reason","capture_id_conflicts_with_selectors"}};
    }

    SyncTraceReadLease lease;

    if(has_capture)
    {
        // 分页/首页必须按 capture_id 精确定位；被淘汰则明确报错，绝不静默换帧。
        if(!SyncTrace::AcquireCapture(capture_id,lease))
            return nlohmann::json{{"valid",false},{"status","capture_expired"},
                                  {"reason","capture_expired"},
                                  {"requested_capture_id",std::to_string(capture_id)}};
    }
    else if(!SyncTrace::AcquireFrame(world_id,frame_serial,lease))
        return nlohmann::json{{"valid",false},{"status","unavailable"},
                              {"reason","no_published_capture"}};

    const SyncTraceFrame *frame=lease.Get();
    if(!frame)
        return nlohmann::json{{"valid",false},{"status","unavailable"},
                              {"reason","no_published_capture"}};

    const uint64_t total=static_cast<uint64_t>(frame->use_count)+frame->event_count;
    if(cursor_offset>total)
        return nlohmann::json{{"valid",false},{"status","invalid_argument"},
                              {"reason","cursor_out_of_range"}};

    nlohmann::json entries=nlohmann::json::array();
    uint64_t emitted=0;
    uint64_t index=cursor_offset;

    auto push_bounded=[&](nlohmann::json &&entry)->bool
    {
        entries.push_back(std::move(entry));

        if(entries.dump().size()>kSyncTracePageMaxBytes)
        {
            entries.erase(entries.size()-1u);
            return false;
        }
        return true;
    };

    bool overflow_single=false;
    while(index<total && emitted<limit)
    {
        nlohmann::json entry;
        if(index<frame->use_count)
            entry=SyncUseEntryJSON(*frame,frame->uses[index]);
        else
            entry=SyncBarrierEntryJSON(*frame,frame->events[index-frame->use_count]);

        const size_t before=entries.size();
        if(!push_bounded(std::move(entry)))
        {
            // 数组已空 ⇒ 单条本身就超限：明确报错，不静默丢掉。
            if(entries.size()==before && entries.empty())
                overflow_single=true;
            break;
        }

        ++index;
        ++emitted;
    }

    if(overflow_single)
        return nlohmann::json{{"valid",false},{"status","invalid_argument"},
                              {"reason","entry_exceeds_page_byte_limit"},
                              {"limit_bytes",kSyncTracePageMaxBytes}};

    nlohmann::json boundaries=nlohmann::json::array();
    for(uint32_t i=0;i<frame->boundary_count;++i)
        boundaries.push_back(SyncBoundaryEntryJSON(frame->boundaries[i]));

    nlohmann::json result{
        {"valid",true},
        {"schema_version",frame->schema_version},
        {"capture_id",std::to_string(frame->capture_id)},
        {"world_id",std::to_string(frame->world_id)},
        {"frame_serial",frame->frame_serial},
        {"device_generation",std::to_string(frame->device_generation)},
        {"submission_id",std::to_string(frame->submission_id)},
        {"record_status",SyncRecordStatusName(frame->record_status)},
        {"submit_status",SyncSubmitStatusName(frame->submit_status)},
        {"gpu_completion","unknown"},    // 不引入 fence/读回，永远只能报 unknown
        {"coverage",SyncCoverageJSON(frame->coverage)},
        {"dropped_event_count",frame->dropped_event_count},
        {"dropped_use_count",frame->dropped_use_count},
        {"pnext_unsupported_count",frame->pnext_unsupported_count},
        {"truncated_barrier_count",frame->truncated_barrier_count},
        {"use_count",frame->use_count},
        {"event_count",frame->event_count},
        {"boundary_count",frame->boundary_count},
        {"boundaries",boundaries},
        {"events",entries},
    };

    if(index<total)
        result["next_cursor"]=MakeSyncTraceCursor(frame->capture_id,index).c_str();
    else
        result["next_cursor"]=nullptr;

    return result;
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

/// 组选择器的单项语法：`"color"`/`"color3"`/`"depth"` 字符串，或
/// `{"attachment":"color","index":3}`/`{"attachment":"depth"}` 对象。
/// 这里只管语法与数量上限；越界、重复、能力、预算等语义判定仍由捕获队列给出，
/// 保证同一原因串在 Bridge 内外只有一个出处。
/// 解析 `"color"` / `"color3"` 形态的颜色选择器；返回 false 表示语法错误。
/// 越界不在这里判定，交给捕获队列给出 `attachment_out_of_range`。
static bool ParseColorSelectorText(const std::string &text,uint32_t &out_index)
{
    if(text.size()<5 || text.compare(0,5,"color")!=0)
        return false;
    if(text.size()==5)
    {
        out_index=0;
        return true;
    }
    uint64_t value=0;
    for(size_t i=5;i<text.size();++i)
    {
        const char ch=text[i];
        if(ch<'0'||ch>'9')
            return false;
        value=value*10+static_cast<uint64_t>(ch-'0');
        if(value>UINT32_MAX)
            return false;
    }
    out_index=static_cast<uint32_t>(value);
    return true;
}

static bool ParseCaptureAttachmentSelector(const nlohmann::json &value,
                                           uint32_t *&color_slots,uint32_t &color_count,
                                           bool &want_depth,
                                           const char *&error)
{
    if(value.is_string())
    {
        const std::string text=value.get<std::string>();
        if(text=="depth")
        {
            if(want_depth)
            {
                error="duplicate_attachment";
                return false;
            }
            want_depth=true;
            return true;
        }
        uint32_t index=0;
        if(!ParseColorSelectorText(text,index))
        {
            error="invalid_attachment_selector";
            return false;
        }
        *color_slots++=index;
        ++color_count;
        return true;
    }
    if(value.is_object())
    {
        const auto kind=value.find("attachment");
        if(kind==value.end() || !kind->is_string())
        {
            error="invalid_attachment_selector";
            return false;
        }
        const std::string name=kind->get<std::string>();
        uint64_t index=0;
        bool has_index=false;
        const auto pos=value.find("index");
        if(pos!=value.end())
        {
            if(!pos->is_number_unsigned()||pos->get<uint64_t>()>UINT32_MAX)
            {
                error="invalid_attachment_selector";
                return false;
            }
            index=pos->get<uint64_t>();
            has_index=true;
        }
        if(name=="depth")
        {
            if(has_index)
            {
                error="invalid_attachment_selector";
                return false;
            }
            if(want_depth)
            {
                error="duplicate_attachment";
                return false;
            }
            want_depth=true;
            return true;
        }
        if(name!="color")
        {
            error="invalid_attachment_selector";
            return false;
        }
        *color_slots++=static_cast<uint32_t>(index);
        ++color_count;
        return true;
    }
    error="invalid_attachment_selector";
    return false;
}

static bool ParseCaptureAttachments(const nlohmann::json &params,
                                    uint32_t *color_slots,uint32_t &color_count,
                                    bool &want_depth,
                                    const char *&error)
{
    color_count=0;
    want_depth=false;
    const auto it=params.find("attachments");
    if(it==params.end() || !it->is_array())
    {
        error="invalid_attachment_list";
        return false;
    }
    // 数量上限与捕获队列一致：超出即 too_many_attachments，不做静默截断
    if(it->size()>DebugCaptureQueue::kMaxGroupMembers)
    {
        error="too_many_attachments";
        return false;
    }
    for(const nlohmann::json &value:*it)
    {
        if(!ParseCaptureAttachmentSelector(value,color_slots,color_count,want_depth,error))
            return false;
        if(color_count+(want_depth?1u:0u)>DebugCaptureQueue::kMaxGroupMembers)
        {
            error="too_many_attachments";
            return false;
        }
    }
    return true;
}

/// 新快照协议：64 位标识统一十进制字符串（§4），拒绝溢出/非数字。
static bool ParseSnapshotDecimalU64(const nlohmann::json &value,uint64_t &out)
{
    if(!value.is_string())
        return false;
    const auto &text=value.get_ref<const nlohmann::json::string_t&>();
    if(text.empty() || text.size()>20)
        return false;
    uint64_t result=0;
    for(const char c:text)
    {
        if(c<'0' || c>'9')
            return false;
        const uint64_t digit=static_cast<uint64_t>(c-'0');
        if(result>(UINT64_MAX-digit)/10)
            return false;
        result=result*10+digit;
    }
    out=result;
    return true;
}

/// occurrence/cascade/camera_row：十进制字符串或安全无符号整数；
/// UINT32_MAX 为 all/不限定保留值，显式给出即非法。
static bool ParseSnapshotOrdinal(const nlohmann::json &value,uint32_t &out)
{
    uint64_t parsed=0;
    if(value.is_number_unsigned())
        parsed=value.get<uint64_t>();
    else if(!ParseSnapshotDecimalU64(value,parsed))
        return false;
    if(parsed>=UINT32_MAX)
        return false;
    out=static_cast<uint32_t>(parsed);
    return true;
}

/// offset/size：受限安全整数（无符号数）或十进制字符串。
static bool ParseSnapshotByteValue(const nlohmann::json &value,uint64_t &out)
{
    if(value.is_number_unsigned())
    {
        out=value.get<uint64_t>();
        return true;
    }
    return ParseSnapshotDecimalU64(value,out);
}

static bool ParseSnapshotRequestInput(const debug_bridge::Request &parsed,
                                      DebugSnapshotQueue::RequestInput &input,
                                      const char *&error)
{
    const nlohmann::json &params=parsed.GetParams();

    const auto schema_it=params.find("schema");
    if(schema_it!=params.end())
    {
        if(!schema_it->is_string()
           || schema_it->get_ref<const nlohmann::json::string_t&>()!=DebugSnapshotQueue::kSchema)
        {
            error="unsupported_schema";
            return false;
        }
    }

    const auto world_it=params.find("world_id");
    if(world_it==params.end())
    {
        error="missing_world_id";
        return false;
    }
    if(!ParseSnapshotDecimalU64(*world_it,input.world_id) || input.world_id==0)
    {
        error="invalid_world_id";
        return false;
    }

    const auto frames_it=params.find("frames");
    if(frames_it!=params.end())
    {
        if(!frames_it->is_object())
        {
            error="invalid_frame_selector";
            return false;
        }
        const auto selector_it=frames_it->find("selector");
        if(selector_it!=frames_it->end()
           && (!selector_it->is_string()
               || selector_it->get_ref<const nlohmann::json::string_t&>()!="next"))
        {
            error="invalid_frame_selector";
            return false;
        }
        const auto count_it=frames_it->find("count");
        if(count_it!=frames_it->end())
        {
            uint64_t count=0;
            if(!ParseSnapshotByteValue(*count_it,count)
               || count==0 || count>DebugSnapshotQueue::kMaxFrames)
            {
                error=count>DebugSnapshotQueue::kMaxFrames?"budget_exceeded":"invalid_frame_selector";
                return false;
            }
            input.frame_count=static_cast<uint32_t>(count);
        }
    }

    if(parsed.HasParam("timeout_ms"))
    {
        uint64_t timeout=0;
        if(!parsed.GetParamUInt64("timeout_ms",timeout) || timeout>UINT32_MAX)
        {
            error="invalid_timeout";
            return false;
        }
        input.timeout_ms=static_cast<uint32_t>(timeout);
    }

    const auto points_it=params.find("points");
    if(points_it==params.end() || !points_it->is_array() || points_it->empty())
    {
        error="invalid_point_selector";
        return false;
    }
    if(points_it->size()>DebugSnapshotQueue::kMaxPoints)
    {
        error="budget_exceeded";
        return false;
    }
    for(const nlohmann::json &value:*points_it)
    {
        if(!value.is_object())
        {
            error="invalid_point_selector";
            return false;
        }
        DebugSnapshotQueue::PointSelection &point=input.points[input.point_count];
        const auto pass_it=value.find("pass");
        if(pass_it==value.end() || !pass_it->is_string())
        {
            error="invalid_point_selector";
            return false;
        }
        const auto &pass_text=pass_it->get_ref<const nlohmann::json::string_t&>();
        if(pass_text.empty() || pass_text.size()>=sizeof(point.pass)
           || ::strlen(pass_text.c_str())!=pass_text.size())
        {
            error="invalid_point_selector";
            return false;
        }
        ::memcpy(point.pass,pass_text.c_str(),pass_text.size()+1);

        const auto boundary_it=value.find("boundary");
        if(boundary_it!=value.end())
        {
            if(!boundary_it->is_string())
            {
                error="invalid_point_selector";
                return false;
            }
            const auto &boundary_text=boundary_it->get_ref<const nlohmann::json::string_t&>();
            if(boundary_text=="after")       point.boundary=DebugSnapshotQueue::Boundary::After;
            else if(boundary_text=="before") point.boundary=DebugSnapshotQueue::Boundary::Before;
            else
            {
                error="invalid_point_selector";
                return false;
            }
        }

        const auto occurrence_it=value.find("occurrence");
        if(occurrence_it!=value.end())
        {
            if(occurrence_it->is_string()
               && occurrence_it->get_ref<const nlohmann::json::string_t&>()=="all")
                point.occurrence=DebugSnapshotQueue::kOccurrenceAll;
            else if(!ParseSnapshotOrdinal(*occurrence_it,point.occurrence))
            {
                error="invalid_point_selector";
                return false;
            }
        }
        const auto cascade_it=value.find("cascade");
        if(cascade_it!=value.end() && !ParseSnapshotOrdinal(*cascade_it,point.cascade))
        {
            error="invalid_point_selector";
            return false;
        }
        const auto camera_it=value.find("camera_row");
        if(camera_it!=value.end() && !ParseSnapshotOrdinal(*camera_it,point.camera_row))
        {
            error="invalid_point_selector";
            return false;
        }
        ++input.point_count;
    }

    const auto buffers_it=params.find("buffers");
    if(buffers_it==params.end() || !buffers_it->is_array() || buffers_it->empty())
    {
        error="invalid_buffer_selector";
        return false;
    }
    if(buffers_it->size()>DebugSnapshotQueue::kMaxResources)
    {
        error="budget_exceeded";
        return false;
    }
    for(const nlohmann::json &value:*buffers_it)
    {
        if(!value.is_object())
        {
            error="invalid_buffer_selector";
            return false;
        }
        DebugSnapshotQueue::BufferSelection &buffer=input.buffers[input.buffer_count];
        const auto resource_it=value.find("resource_id");
        const auto generation_it=value.find("generation");
        const auto offset_it=value.find("offset");
        const auto size_it=value.find("size");
        if(resource_it==value.end() || generation_it==value.end()
           || offset_it==value.end() || size_it==value.end()
           || !ParseSnapshotDecimalU64(*resource_it,buffer.resource_id)
           || !ParseSnapshotDecimalU64(*generation_it,buffer.generation)
           || !ParseSnapshotByteValue(*offset_it,buffer.offset)
           || !ParseSnapshotByteValue(*size_it,buffer.size))
        {
            error="invalid_buffer_selector";
            return false;
        }
        ++input.buffer_count;
    }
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
        MLogErrorF(Vulkan,"[DebugBridge] CreateEvent failed: {}",static_cast<unsigned>(GetLastError()));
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
            MLogErrorF(Vulkan,"[DebugBridge] Failed to stop server thread");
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
            MLogErrorF(Vulkan,"[DebugBridge] CreateNamedPipe failed: {}",static_cast<unsigned>(error));
            return false;
        }
        hgl::SleepSecond(0.025);
    }

    if(pipe_handle==INVALID_HANDLE_VALUE)
    {
        MLogErrorF(Vulkan,"[DebugBridge] CreateNamedPipe failed: {}",static_cast<unsigned>(GetLastError()));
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
        MLogErrorF(Vulkan,"[DebugBridge] Request buffer allocation failed");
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
        const AnsiString policy=parsed.GetParamString("policy");
        const bool has_policy=parsed.HasParam("policy");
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
        else if(method=="get_logs")
            result=MakeLogsJSON(parsed);
        else if(method=="set_log_filter")
            result=SetLogFilterJSON(parsed);
        else if(method=="get_telemetry_frame")
            result=MakeTelemetryFrameJSON(parsed);
        else if(method=="get_profile_frame" || method=="profile.get_frame")
            result=MakeProfileFrameJSON(parsed);
        else if(method=="get_pass_metrics")
            result=MakeMetricsJSON();
        else if(method=="get_cpu_metrics")
            result=debug_bridge::DebugJsonFromText(FrameDebugger::GetCpuProfileJSON());
        else if(method=="get_camera_matrices")
            result=debug_bridge::DebugJsonFromText(FrameDebugger::GetCameraSnapshotJSON());
        else if(method=="resource.get_metrics" || method=="get_resource_metrics")
            result=debug_bridge::DebugJsonFromText(BuildResourceMetricsJSON());
        else if(method=="resource.audit_dangling" || method=="audit_resource_dangling")
            result=debug_bridge::DebugJsonFromText(BuildResourceDanglingAuditJSON());
        else if(method=="resource.get_profile" || method=="get_resource_profile")
            result=debug_bridge::DebugJsonFromText(BuildResourceProfileJSON());
        else if(method=="resource.get_snapshot" || method=="get_resource_snapshot")
            result=debug_bridge::DebugJsonFromText(BuildResourceSnapshotJSON());
        else if(method=="resource.get_sources" || method=="get_resource_sources")
            result=debug_bridge::DebugJsonFromText(BuildResourceSourcesJSON());
        else if(method=="resource.save_baseline" || method=="save_resource_baseline")
            result=debug_bridge::DebugJsonFromText(SaveResourceTelemetryBaselineJSON());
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
            result=SetDebugViewFromRequest(mode.c_str(),has_policy?policy.c_str():nullptr);
        else if(method=="get_debug_view")
            result=MakeDebugViewJSON();
        else if(method=="set_offscreen_debug_view")
        {
#if ULRE_ENABLE_DEBUG_VIEW
            ::hgl::mtl::DebugViewMode view_mode;
            if(!::hgl::mtl::ParseDebugViewMode(mode.c_str(),view_mode))
                result=nlohmann::json{{"valid",false},{"error","unknown_debug_view_mode"}};
            else
            {
                bool policy_ok=true;
                if(has_policy)
                {
                    ::hgl::mtl::DebugViewPolicy view_policy;
                    if(!::hgl::mtl::ParseDebugViewPolicy(policy.c_str(),view_policy))
                    {
                        policy_ok=false;
                        result=nlohmann::json{{"valid",false},{"error","unknown_debug_view_policy"}};
                    }
                    else
                        DebugViewState::SetPolicy(view_policy);
                }
                if(policy_ok)
                {
                    DebugViewState::RequestMode(view_mode);
                    result=MakeDebugViewJSON();
                }
            }
#else
            result=nlohmann::json{{"valid",false},{"error","debug_view_disabled"}};
#endif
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
            const bool group_selector=parsed.HasParam("attachments");
            if(!has_target_id)
                result=nlohmann::json{{"valid",false},{"error","missing_target_id"}};
            else if(group_selector && parsed.HasParam("attachment"))
                // 新旧选择器同时出现时不猜意图
                result=nlohmann::json{{"valid",false},{"error","ambiguous_attachment_selector"}};
            else if(group_selector)
            {
                uint32_t slots[DebugCaptureQueue::kMaxGroupMembers];
                uint32_t color_count=0;
                bool want_depth=false;
                const char *selector_error=nullptr;
                if(!ParseCaptureAttachments(parsed.GetParams(),slots,color_count,want_depth,selector_error))
                    result=nlohmann::json{{"valid",false},{"error",selector_error?selector_error:"invalid_attachment_selector"}};
                else
                {
                    const char *error=nullptr;
                    const uint64_t group_id=DebugCaptureQueue::RequestGroup(
                        target_id,slots,color_count,want_depth,&error);
                    if(group_id)
                        result=debug_bridge::DebugJsonFromText(DebugCaptureQueue::GetResultJSON(group_id));
                    else
                        result=nlohmann::json{{"valid",false},{"error",error?error:"readback_unavailable"}};
                }
            }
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
                                 :nlohmann::json{{"valid",false},
                                   {"error",parsed.HasParam("request_id")?"invalid_request_id":"missing_request_id"}};
        else if(method=="get_capture_group")
            result=has_request_id?debug_bridge::DebugJsonFromText(DebugCaptureQueue::GetGroupJSON(request_id))
                                 :nlohmann::json{{"valid",false},
                                   {"error",parsed.HasParam("request_id")?"invalid_request_id":"missing_request_id"}};
        else if(method=="release_capture")
            result=!has_request_id
                  ?nlohmann::json{{"valid",false},
                    {"error",parsed.HasParam("request_id")?"invalid_request_id":"missing_request_id"}}
                  :(DebugCaptureQueue::Release(request_id)
                    ?nlohmann::json{{"valid",true}}
                    :nlohmann::json{{"valid",false},{"error","request_not_terminal_or_unknown"}});
        else if(method=="list_snapshot_points")
        {
            uint64_t world=0;
            const auto world_it=parsed.GetParams().find("world_id");
            if(world_it==parsed.GetParams().end())
                result=nlohmann::json{{"valid",false},{"error","missing_world_id"}};
            else if(!ParseSnapshotDecimalU64(*world_it,world))
                result=nlohmann::json{{"valid",false},{"error","invalid_world_id"}};
            else
                result=debug_bridge::DebugJsonFromText(DebugSnapshotQueue::GetPointsJSON(world));
        }
        else if(method=="request_buffer_snapshots")
        {
            DebugSnapshotQueue::RequestInput input;
            const char *parse_error=nullptr;
            if(!ParseSnapshotRequestInput(parsed,input,parse_error))
                result=nlohmann::json{{"valid",false},{"error",parse_error}};
            else
            {
                const char *error=nullptr;
                const uint64_t snapshot_request_id=DebugSnapshotQueue::Request(input,&error);
                if(snapshot_request_id)
                    result=debug_bridge::DebugJsonFromText(
                        DebugSnapshotQueue::GetStatusJSON(snapshot_request_id));
                else
                    result=nlohmann::json{{"valid",false},{"error",error?error:"unknown_request"}};
            }
        }
        else if(method=="get_snapshot_status")
        {
            uint64_t snapshot_id=0;
            if(!parsed.HasParam("snapshot_id"))
                result=nlohmann::json{{"valid",false},{"error","missing_snapshot_id"}};
            else
            {
                const AnsiString snapshot_id_text=parsed.GetParamString("snapshot_id");
                // AnsiString 空串 c_str() 为 nullptr；非字符串参数也落到这里按 invalid 处理
                const nlohmann::json id_json=snapshot_id_text.c_str()?snapshot_id_text.c_str():"";
                if(!ParseSnapshotDecimalU64(id_json,snapshot_id))
                    result=nlohmann::json{{"valid",false},{"error","invalid_snapshot_id"}};
                else
                    result=debug_bridge::DebugJsonFromText(
                        DebugSnapshotQueue::GetStatusJSON(snapshot_id));
            }
        }
        else if(method=="release_snapshot")
        {
            uint64_t snapshot_id=0;
            if(!parsed.HasParam("snapshot_id"))
                result=nlohmann::json{{"valid",false},{"error","missing_snapshot_id"}};
            else
            {
                const AnsiString snapshot_id_text=parsed.GetParamString("snapshot_id");
                const nlohmann::json id_json=snapshot_id_text.c_str()?snapshot_id_text.c_str():"";
                if(!ParseSnapshotDecimalU64(id_json,snapshot_id))
                    result=nlohmann::json{{"valid",false},{"error","invalid_snapshot_id"}};
                else if(DebugSnapshotQueue::Release(snapshot_id))
                    result=nlohmann::json{{"valid",true}};
                else if(DebugSnapshotQueue::Cancel(snapshot_id))
                    // 在途请求：release 语义即取消（§6），GPU 退休仍由引擎完成
                    result=nlohmann::json{{"valid",true},{"cancelled",true}};
                else
                    result=nlohmann::json{{"valid",false},{"error","request_not_terminal_or_unknown"}};
            }
        }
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
                && ReadUInt32Member(params,"baseline_world_id",
                                    input.baseline_world_id)
                && ReadUInt32Member(params,"rejected_world_id",
                                    input.rejected_world_id)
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
                    {"missing_observation_count",acceptance.missing_observation_count},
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
            result=!has_request_id
                  ?nlohmann::json{{"valid",false},
                    {"error",parsed.HasParam("request_id")?"invalid_request_id":"missing_request_id"}}
                  :(DebugCaptureQueue::Cancel(request_id)
                    ?nlohmann::json{{"valid",true}}
                    :nlohmann::json{{"valid",false},{"error","request_not_queued_or_unknown"}});
        else if(method=="dump_buffer" || method=="dump_render_target")
            result=nlohmann::json{
                {"valid",false},
                {"error","deprecated_dump_api"},
                {"reason","Use list_capture_targets/list_capture_buffers plus capture_frame/capture_buffer"}};
        else if(method=="inspect_camera_viewport")
            result=MakeCameraViewportJSON();
        else if(method=="get_sync_trace")
            result=MakeSyncTraceJSON(parsed);
        else
        {
            protocol_error=true;
            result=nlohmann::json{{"code",-32601},{"message","Method not found"}};
        }
    }

    // 协议错误时同样回显 id：Parse 已把「可判定的 id」记进 request_id，判不出来时仍是 null，
    // 这正是 JSON-RPC 要求的口径，也让 -32600 对 MCP 客户端可见。
    if(SendPipeResponse(pipe_handle,stop_event,parsed.GetId(),result,protocol_error))
        WaitForClientClose(pipe_handle,stop_event);
    else if(!IsStopRequested())
        MLogErrorF(Vulkan,"[DebugBridge] Failed to send pipe response");
    DisconnectNamedPipe(pipe_handle);
    CloseHandle(pipe_handle);
    pipe_handle=INVALID_HANDLE_VALUE;
    return !IsStopRequested();
#else
    return false;
#endif
}
}//namespace hgl::vk

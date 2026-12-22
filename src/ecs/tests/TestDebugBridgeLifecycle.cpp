#include<hgl/render/diagnostics/DebugBridgeServer.h>
#include<hgl/render/vulkan/DebugCaptureQueue.h>
#include<hgl/render/vulkan/DebugSnapshotQueue.h>
#include<cstdint>
#if ULRE_ENABLE_DEBUG_VIEW
#include<hgl/ecs/support/debug/DebugViewController.h>
#endif
#include<hgl/debug/DebugChannel.h>
#include<hgl/time/Time.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/log/LogModules.h>
#include<hgl/log/LogMessage.h>
#include<hgl/log/RingBufferLogger.h>
#include<hgl/type/ValueArray.h>
#include<cstring>
#include<cstdlib>
#include "../../Render/Vulkan/DebugBridgeProtocol.h"
#include<hgl/render/vulkan/VKSyncTrace.h>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

#ifdef _WIN32
namespace
{
    HANDLE Connect(const hgl::AnsiString &name)
    {
        for(int i=0;i<200;++i)
        {
            HANDLE pipe=CreateFileA(name.c_str(),GENERIC_READ|GENERIC_WRITE,0,nullptr,
                                    OPEN_EXISTING,0,nullptr);
            if(pipe!=INVALID_HANDLE_VALUE)
                return pipe;
            hgl::SleepSecond(0.01);
        }
        return INVALID_HANDLE_VALUE;
    }

    bool AskBridge(const hgl::AnsiString &name,const char *text,char *out,const size_t out_size)
    {
        HANDLE pipe=Connect(name);
        if(pipe==INVALID_HANDLE_VALUE)
            return false;
        const DWORD length=static_cast<DWORD>(::strlen(text));
        DWORD written=0,received=0;
        bool ok=WriteFile(pipe,text,length,&written,nullptr) && written==length;
        if(ok)
        {
            ::memset(out,0,out_size);
            ok=ReadFile(pipe,out,static_cast<DWORD>(out_size)-1,&received,nullptr)&&received>0;
        }
        CloseHandle(pipe);
        return ok;
    }
}
#endif

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestDebugBridgeLifecycle"));
    using hgl::render::vulkan::debug_bridge::Request;
    const char valid[]="{\"jsonrpc\":\"2.0\",\"id\":\"a\\\"b\",\"method\":\"set_debug_view\","
                       "\"params\":{\"irrelevant\":\"world_normal\",\"mode\":\"\\u006fff\"}}";
    Request parsed;
    if(!parsed.Parse(valid,sizeof(valid)-1)
       || parsed.GetMethod()!="set_debug_view"
       || parsed.GetParamString("mode")!="off"
       || parsed.GetId()!=nlohmann::json("a\"b"))
        return 10;

    const char buffer_request[]="{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"capture_buffer\","
                                "\"params\":{\"resource_id\":12,\"offset\":0,\"size\":16}}";
    Request buffer;
    uint64_t resource_id=0,offset=0,size=0;
    if(!buffer.Parse(buffer_request,sizeof(buffer_request)-1)
       || !buffer.GetParamUInt64("resource_id",resource_id) || resource_id!=12
       || !buffer.GetParamUInt64("offset",offset) || offset!=0
       || !buffer.GetParamUInt64("size",size) || size!=16)
        return 10;

    // 回归：顶层 id 与 params 内实体参数共存（旧解析器共享 has_id，此请求必然失败）
    const char trace_request[]="{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"trace_entity_pipeline\","
                               "\"params\":{\"name\":\"chess\"}}";
    Request trace;
    if(!trace.Parse(trace_request,sizeof(trace_request)-1)
       || trace.GetId()!=nlohmann::json(7)
       || trace.GetEntity()!="chess")
        return 18;

    // 回归：\uXXXX 正确解码为 UTF-8（旧实现将非 ASCII 截断为 0xFF）；id:null 合法
    const char unicode_request[]="{\"jsonrpc\":\"2.0\",\"id\":null,\"method\":\"trace_entity_render_state\","
                                 "\"params\":{\"entity\":\"\\u68cb\\u76d8\"}}";
    Request unicode;
    if(!unicode.Parse(unicode_request,sizeof(unicode_request)-1)
       || !unicode.GetId().is_null())
        return 18;
    const hgl::AnsiString entity=unicode.GetEntity();
    if(entity.Length()!=6 || ::memcmp(entity.c_str(),"\xe6\xa3\x8b\xe7\x9b\x98",6)!=0)
        return 18;

    const char *invalid[]={
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"off\",\"method\":\"get_debug_view\"}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"get_debug_view\",\"params\":{\"mode\":\"off\",\"mode\":\"uv0\"}}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"get_debug_view\"} trailing",
        "{\"jsonrpc\":\"2.0\",\"id\":01,\"method\":\"get_debug_view\"}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"\\uD800\"}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"get_debug_view\",\"params\":{\"x\":[1,]}}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"capture_buffer\",\"params\":{\"offset\":-1}}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"capture_buffer\",\"params\":{\"size\":1,\"size\":4}}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"capture_buffer\",\"params\":{\"size\":18446744073709551616}}",
        "{\"jsonrpc\":\"2.0\",\"id\":true,\"method\":\"get_debug_view\"}",
        "{\"jsonrpc\":\"2.0\",\"method\":\"get_debug_view\"}",
        "{\"jsonrpc\":\"1.0\",\"id\":1,\"method\":\"get_debug_view\"}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"get_debug_view\",\"params\":[]}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"get_debug_view\",\"params\":{\"x\":1,\"x\":2}}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"trace_entity_pipeline\",\"params\":{\"name\":\"a\",\"entity\":\"b\"}}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"capture_buffer\",\"params\":{\"offset\":1.5}}",
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"capture_buffer\",\"params\":{\"offset\":\"1\"}}"
    };
    for(const char *text:invalid)
    {
        Request rejected;
        if(rejected.Parse(text,::strlen(text)))
            return 11;
    }

#ifdef _WIN32
    hgl::debug::SetEnabled(hgl::debug::Channel::DebugBridge,true);
    hgl::AnsiString name="\\\\.\\pipe\\ulre-debug-test-";
    name+=hgl::AnsiString::numberOf(static_cast<uint32_t>(GetCurrentProcessId()));
    hgl::render::diagnostics::DebugBridgeServer server(name.c_str());

    if(!server.StartServer())
        return 1;
    HANDLE pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 2;
    const char request[]="{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"capture_frame\"}";
    DWORD written=0;
    if(!WriteFile(pipe,request,sizeof(request)-1,&written,nullptr)
       || written!=sizeof(request)-1)
        return 3;
    char response[512]={};
    DWORD received=0;
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"missing_target_id"))
        return 4;
    CloseHandle(pipe);
#if ULRE_ENABLE_DEBUG_VIEW
    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 20;
    const char set_view[]="{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"set_debug_view\","
                          "\"params\":{\"mode\":\"world_normal\"}}";
    if(!WriteFile(pipe,set_view,sizeof(set_view)-1,&written,nullptr)
       || written!=sizeof(set_view)-1)
        return 21;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"\"requested_mode\":\"world_normal\"")
       || hgl::ecs::DebugViewController::GetRequestedMode()!=hgl::render::DebugViewMode::WorldNormal)
        return 22;
    CloseHandle(pipe);
    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 23;
    const char invalid_view[]="{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"set_offscreen_debug_view\","
                              "\"params\":{\"mode\":\"unknown\"}}";
    if(!WriteFile(pipe,invalid_view,sizeof(invalid_view)-1,&written,nullptr)
       || written!=sizeof(invalid_view)-1)
        return 24;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"unknown_debug_view_mode")
       || hgl::ecs::DebugViewController::GetRequestedMode()!=hgl::render::DebugViewMode::WorldNormal)
        return 25;
    CloseHandle(pipe);
    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 30;
    const char cull_identity_view[]="{\"jsonrpc\":\"2.0\",\"id\":26,\"method\":\"set_debug_view\","
                                   "\"params\":{\"mode\":\"cull_identity\"}}";
    if(!WriteFile(pipe,cull_identity_view,sizeof(cull_identity_view)-1,&written,nullptr)
       || written!=sizeof(cull_identity_view)-1)
        return 31;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"\"requested_mode\":\"cull_identity\"")
       || hgl::ecs::DebugViewController::GetRequestedMode()!=hgl::render::DebugViewMode::CullIdentity)
        return 32;
    CloseHandle(pipe);
#endif
    const char cull_diagnostic_start[]=
        "{\"jsonrpc\":\"2.0\",\"id\":29,\"method\":\"start_cull_diagnostic\","
        "\"params\":{\"world_id\":1,\"frame_serial\":42,\"history_frame_serial\":41,"
        "\"execution\":\"cumulative\",\"cull_mode\":\"reference\","
        "\"stage_mask\":992,\"capture_point_mask\":3,\"frame_limit\":60,\"max_records\":4096}}";
    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 33;
    const DWORD start_size=static_cast<DWORD>(::strlen(cull_diagnostic_start));
    if(!WriteFile(pipe,cull_diagnostic_start,start_size,&written,nullptr)
       || written!=start_size)
        return 34;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"\"valid\":true")
       || !::strstr(response,"\"status\":\"waiting\"")
       || !::strstr(response,"\"run_id\":1"))
        return 35;
    CloseHandle(pipe);
    const char cull_diagnostic_get[]=
        "{\"jsonrpc\":\"2.0\",\"id\":30,\"method\":\"get_cull_diagnostic\","
        "\"params\":{\"run_id\":1}}";
    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 36;
    const DWORD get_size=static_cast<DWORD>(::strlen(cull_diagnostic_get));
    if(!WriteFile(pipe,cull_diagnostic_get,get_size,&written,nullptr)
       || written!=get_size)
        return 37;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"\"valid\":true")
       || !::strstr(response,"\"status\":\"waiting\""))
        return 38;
    CloseHandle(pipe);
    const char cull_diagnostic_capture_early[]=
        "{\"jsonrpc\":\"2.0\",\"id\":30,\"method\":\"capture_cull_diagnostic\","
        "\"params\":{\"run_id\":1}}";
    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 45;
    const DWORD capture_early_size=
        static_cast<DWORD>(::strlen(cull_diagnostic_capture_early));
    if(!WriteFile(pipe,cull_diagnostic_capture_early,capture_early_size,
                  &written,nullptr)
       || written!=capture_early_size)
        return 46;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"capture_buffer_not_ready"))
        return 47;
    CloseHandle(pipe);
    const char cull_diagnostic_compare[]=
        "{\"jsonrpc\":\"2.0\",\"id\":30,\"method\":\"compare_cull_diagnostic\","
        "\"params\":{\"run_id\":1,\"baseline_world_id\":1,\"rejected_world_id\":1,"
        "\"snapshot_id\":1,"
        "\"baseline_frame_serial\":42,\"rejected_frame_serial\":42,"
        "\"candidate_count\":1,\"passed_count\":0,\"rejected_count\":1,"
        "\"not_evaluated_count\":0,\"overflow_count\":0,"
        "\"identity_coverage_complete\":true,"
        "\"baseline_visible\":[{\"entity_index\":3,\"entity_generation\":1,"
        "\"template_id\":2,\"part_row\":4,\"meshlet_row\":9,\"geometry_id\":7}],"
        "\"rejected\":[{\"entity_index\":3,\"entity_generation\":1,"
        "\"template_id\":2,\"part_row\":4,\"meshlet_row\":9,\"geometry_id\":7}]}}";
    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 42;
    const DWORD compare_size=static_cast<DWORD>(::strlen(cull_diagnostic_compare));
    if(!WriteFile(pipe,cull_diagnostic_compare,compare_size,&written,nullptr)
       || written!=compare_size)
        return 43;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"\"status\":\"mis_cull\"")
       || !::strstr(response,"\"misculled_count\":1"))
        return 44;
    CloseHandle(pipe);
    const char cull_diagnostic_release[]=
        "{\"jsonrpc\":\"2.0\",\"id\":31,\"method\":\"release_cull_diagnostic\","
        "\"params\":{\"run_id\":1}}";
    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 39;
    const DWORD release_size=static_cast<DWORD>(::strlen(cull_diagnostic_release));
    if(!WriteFile(pipe,cull_diagnostic_release,release_size,&written,nullptr)
       || written!=release_size)
        return 40;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"\"valid\":true")
       || !::strstr(response,"\"released\":true"))
        return 41;
    CloseHandle(pipe);
    struct DiagnosticRequestExpectation
    {
        const char *request;
        const char *error;
    };
    const DiagnosticRequestExpectation cull_diagnostic_requests[]={
        {"{\"jsonrpc\":\"2.0\",\"id\":30,\"method\":\"start_cull_diagnostic\"}","missing_world_id"},
        {"{\"jsonrpc\":\"2.0\",\"id\":31,\"method\":\"get_cull_diagnostic\",\"params\":{\"run_id\":1}}","unknown_run"},
        {"{\"jsonrpc\":\"2.0\",\"id\":32,\"method\":\"capture_cull_diagnostic\",\"params\":{\"run_id\":1,\"capture_point\":\"t0\"}}","unknown_run"},
        {"{\"jsonrpc\":\"2.0\",\"id\":33,\"method\":\"compare_cull_diagnostic\",\"params\":{\"run_id\":1}}","unknown_run"},
        {"{\"jsonrpc\":\"2.0\",\"id\":34,\"method\":\"cancel_cull_diagnostic\",\"params\":{\"run_id\":1}}","unknown_or_terminal_run"},
        {"{\"jsonrpc\":\"2.0\",\"id\":35,\"method\":\"release_cull_diagnostic\",\"params\":{\"run_id\":1}}","unknown_run"}
    };
    for(const DiagnosticRequestExpectation &expectation:cull_diagnostic_requests)
    {
        pipe=Connect(name);
        if(pipe==INVALID_HANDLE_VALUE)
            return 27;
        const char *diagnostic_request=expectation.request;
        const DWORD request_size=static_cast<DWORD>(::strlen(diagnostic_request));
        if(!WriteFile(pipe,diagnostic_request,request_size,&written,nullptr)
           || written!=request_size)
            return 28;
        ::memset(response,0,sizeof(response));
        if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
           || !::strstr(response,"\"valid\":false")
           || !::strstr(response,expectation.error)
           || ::strstr(response,"\"status\":\"running\"")
           || ::strstr(response,"\"status\":\"ready\""))
            return 29;
        CloseHandle(pipe);
    }
#if ULRE_ENABLE_DEBUG_VIEW
    if(!hgl::ecs::DebugViewController::RequestMode(hgl::render::DebugViewMode::Off))
        return 26;
#endif

    // ── get_sync_trace：关闭态 / 参数校验 / 分页 / 过期 ────────────────
    {
        using hgl::render::vulkan::SyncTrace;
        using hgl::render::vulkan::SyncUseAccess;
        using hgl::render::vulkan::SyncUseRecord;
        using hgl::render::vulkan::SyncResourceKind;
        using hgl::render::vulkan::SyncDeclarationSource;
        using hgl::render::vulkan::SyncSubmitStatus;

        auto ask = [&](const char *text, char *out, size_t out_size) -> bool
        {
            HANDLE p=Connect(name);
            if(p==INVALID_HANDLE_VALUE)
                return false;

            DWORD w=0,r=0;
            const DWORD n=static_cast<DWORD>(::strlen(text));
            bool ok=WriteFile(p,text,n,&w,nullptr) && w==n;
            if(ok)
            {
                ::memset(out,0,out_size);
                ok=ReadFile(p,out,static_cast<DWORD>(out_size)-1,&r,nullptr);
            }
            CloseHandle(p);
            return ok;
        };

        // 1) 关闭态必须报 disabled，不能用空数组冒充完整捕获。
        SyncTrace::SetEnabled(false);
        if(!ask("{\"jsonrpc\":\"2.0\",\"id\":50,\"method\":\"get_sync_trace\"}",
                response,sizeof(response))
           || !::strstr(response,"\"status\":\"disabled\"")
           || ::strstr(response,"\"valid\":true"))
            return 50;

        // 2) 打开但还没有帧：unavailable，不是 valid。
        SyncTrace::SetEnabled(true);
        if(!ask("{\"jsonrpc\":\"2.0\",\"id\":51,\"method\":\"get_sync_trace\"}",
                response,sizeof(response))
           || !::strstr(response,"no_published_capture"))
            return 51;

        // 3) 参数校验：limit 越界、cursor 配对、非法 cursor。
        if(!ask("{\"jsonrpc\":\"2.0\",\"id\":52,\"method\":\"get_sync_trace\","
                "\"params\":{\"limit\":0}}",response,sizeof(response))
           || !::strstr(response,"invalid_limit"))
            return 52;
        if(!ask("{\"jsonrpc\":\"2.0\",\"id\":53,\"method\":\"get_sync_trace\","
                "\"params\":{\"limit\":999}}",response,sizeof(response))
           || !::strstr(response,"invalid_limit"))
            return 53;
        if(!ask("{\"jsonrpc\":\"2.0\",\"id\":54,\"method\":\"get_sync_trace\","
                "\"params\":{\"cursor\":\"1:0\"}}",response,sizeof(response))
           || !::strstr(response,"cursor_requires_capture_id_only"))
            return 54;
        if(!ask("{\"jsonrpc\":\"2.0\",\"id\":55,\"method\":\"get_sync_trace\","
                "\"params\":{\"capture_id\":1,\"world_id\":5}}",response,sizeof(response))
           || !::strstr(response,"capture_id_conflicts_with_selectors"))
            return 55;
        if(!ask("{\"jsonrpc\":\"2.0\",\"id\":56,\"method\":\"get_sync_trace\","
                "\"params\":{\"capture_id\":1,\"cursor\":\"abc\"}}",response,sizeof(response))
           || !::strstr(response,"invalid_cursor"))
            return 56;
        // cursor 内嵌 ID 与请求 ID 不一致：明确报错，绝不静默切换到另一个 capture。
        if(!ask("{\"jsonrpc\":\"2.0\",\"id\":60,\"method\":\"get_sync_trace\","
                "\"params\":{\"capture_id\":2,\"cursor\":\"3:0\"}}",response,sizeof(response))
           || !::strstr(response,"cursor_capture_id_mismatch"))
            return 70;
        // capture_id 单独 = 该 capture 首页；无历史时同样是明确的 capture_expired。
        if(!ask("{\"jsonrpc\":\"2.0\",\"id\":61,\"method\":\"get_sync_trace\","
                "\"params\":{\"capture_id\":1}}",response,sizeof(response))
           || !::strstr(response,"capture_expired")
           || ::strstr(response,"\"valid\":true"))
            return 71;

        // 4) 发布一帧：1 条 use + 1 条 barrier。
        const uint64_t trace_world=5u;
        SyncTrace::SetDeviceGeneration(1u);
        SyncTrace::BeginFrame(trace_world,1u);
        SyncTrace::SetPassIdentity(1,"SyncBridgePass");
        {
            SyncUseRecord use;
            use.resource_id        = 41u;
            use.generation         = 2u;
            use.resource_kind      = static_cast<uint32_t>(SyncResourceKind::Buffer);
            use.offset             = 0u;
            use.size               = 256u;
            use.stage_mask         = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            use.access_mask        = VK_ACCESS_2_SHADER_WRITE_BIT;
            use.read_write         = static_cast<uint32_t>(SyncUseAccess::Write);
            use.declaration_source = static_cast<uint32_t>(SyncDeclarationSource::Declared);
            SyncTrace::RecordUse(use);
        }
        SyncTrace::ClearPassIdentity();
        {
            VkMemoryBarrier2 barrier{};
            barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
            barrier.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
            barrier.dstStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;

            VkDependencyInfo dependency{};
            dependency.sType              = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            dependency.memoryBarrierCount = 1;
            dependency.pMemoryBarriers    = &barrier;
            SyncTrace::RecordDependency(dependency);
        }
        SyncTrace::EndFrame(SyncSubmitStatus::Submitted);

        char first_page[16384]{};
        if(!ask("{\"jsonrpc\":\"2.0\",\"id\":57,\"method\":\"get_sync_trace\","
                "\"params\":{\"limit\":256}}",first_page,sizeof(first_page)))
            return 57;
        if(!::strstr(first_page,"\"valid\":true")
           || !::strstr(first_page,"\"schema_version\":")
           || !::strstr(first_page,"\"submit_status\":\"submitted\"")
           || !::strstr(first_page,"\"gpu_completion\":\"unknown\"")
           || !::strstr(first_page,"\"entry\":\"use\"")
           || !::strstr(first_page,"\"entry\":\"barrier\"")
           || !::strstr(first_page,"\"declaration_source\":\"declared\"")
           || !::strstr(first_page,"\"read_write\":\"write\"")
           || !::strstr(first_page,"SyncBridgePass"))
            return 58;

        // 十六进制 mask 与名称数组必须同时出现，且不接受 JSON number 形式。
        if(!::strstr(first_page,"\"hex\":\"0x")
           || !::strstr(first_page,"COMPUTE_SHADER")
           || !::strstr(first_page,"SHADER_WRITE"))
            return 59;

        // 5) 分页：limit=1 必须给出 next_cursor，且第二页能接着读。
        char page1[8192]{};
        if(!ask("{\"jsonrpc\":\"2.0\",\"id\":58,\"method\":\"get_sync_trace\","
                "\"params\":{\"limit\":1}}",page1,sizeof(page1)))
            return 60;
        if(!::strstr(page1,"\"next_cursor\":\""))
            return 61;

        char capture_text[32]{};
        {
            const char *key="\"capture_id\":\"";
            const char *found=::strstr(page1,key);
            if(!found)
                return 62;
            found+=::strlen(key);
            size_t n=0;
            while(found[n]>='0' && found[n]<='9' && n<sizeof(capture_text)-1)
            {
                capture_text[n]=found[n];
                ++n;
            }
            capture_text[n]=0;
            if(n==0)
                return 62;
        }

        char cursor_text[64]{};
        {
            const char *key="\"next_cursor\":\"";
            const char *found=::strstr(page1,key);
            if(!found)
                return 63;
            found+=::strlen(key);
            size_t n=0;
            while(found[n] && found[n]!='\"' && n<sizeof(cursor_text)-1)
            {
                cursor_text[n]=found[n];
                ++n;
            }
            cursor_text[n]=0;
            if(n==0)
                return 63;
        }

        char page2_request[512];
        ::snprintf(page2_request,sizeof(page2_request),
                   "{\"jsonrpc\":\"2.0\",\"id\":59,\"method\":\"get_sync_trace\","
                   "\"params\":{\"capture_id\":%s,\"cursor\":\"%s\",\"limit\":1}}",
                   capture_text,cursor_text);
        char page2[8192]{};
        if(!ask(page2_request,page2,sizeof(page2)))
            return 64;
        if(!::strstr(page2,"\"valid\":true")
           || ::strstr(page2,"\"entry\":\"use\""))     // 第二页不该重复第一条
            return 65;

        // 6) 共两条事件：第二页读完后 next_cursor 必须为 null（历史结束）。
        if(!::strstr(page2,"\"next_cursor\":null"))
            return 66;

        // 7) 过期：翻过 8 帧历史后按旧 capture 分页必须报 capture_expired。
        for(uint32_t i=0;i<=hgl::render::vulkan::kMaxSyncFrames;++i)
        {
            SyncTrace::BeginFrame(trace_world,100u+i);
            SyncTrace::EndFrame(SyncSubmitStatus::Submitted);
        }

        // 7a) capture_id 单独（不带 cursor）可打开历史中非最新 capture 的首部：
        //     环内 8 帧 = capture base+2..base+9，base+2 对应 frame_serial 101。
        char older_request[512];
        char expected_capture[64];
        const unsigned long long older_id=::strtoull(capture_text,nullptr,10)+2ull;
        ::snprintf(older_request,sizeof(older_request),
                   "{\"jsonrpc\":\"2.0\",\"id\":62,\"method\":\"get_sync_trace\","
                   "\"params\":{\"capture_id\":%llu,\"limit\":8}}",older_id);
        ::snprintf(expected_capture,sizeof(expected_capture),
                   "\"capture_id\":\"%llu\"",older_id);
        if(!ask(older_request,response,sizeof(response))
           || !::strstr(response,"\"valid\":true")
           || !::strstr(response,expected_capture)
           || !::strstr(response,"\"frame_serial\":101,"))
            return 72;

        char expired_request[512];
        ::snprintf(expired_request,sizeof(expired_request),
                   "{\"jsonrpc\":\"2.0\",\"id\":61,\"method\":\"get_sync_trace\","
                   "\"params\":{\"capture_id\":%s,\"cursor\":\"%s:0\",\"limit\":8}}",
                   capture_text,capture_text);
        if(!ask(expired_request,response,sizeof(response))
           || !::strstr(response,"capture_expired")
           || ::strstr(response,"\"valid\":true"))
            return 69;

        SyncTrace::SetEnabled(false);
    }
        pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 12;
    const char deceptive[]="{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"unknown\","
                            "\"params\":{\"text\":\"get_render_health\"}}";
    if(!WriteFile(pipe,deceptive,sizeof(deceptive)-1,&written,nullptr)
       || written!=sizeof(deceptive)-1)
        return 13;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"\"id\":42")
       || !::strstr(response,"-32601"))
        return 14;
    CloseHandle(pipe);
    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 19;
    const char trace_live[]="{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"trace_entity_pipeline\","
                            "\"params\":{\"name\":\"chess\"}}";
    if(!WriteFile(pipe,trace_live,sizeof(trace_live)-1,&written,nullptr)
       || written!=sizeof(trace_live)-1)
        return 19;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"\"id\":9")
       || !::strstr(response,"no pipeline inspection data available")
       || ::strstr(response,"-32600"))
        return 19;
    CloseHandle(pipe);
    // P1 反例：无 GPU 活跃 profiler 时 get_pass_metrics 必须显式 valid:false，
    // 不得伪造 passes/partial 等字段（历史上队头阻塞会让历史看似冻结）。
    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 80;
    const char metrics_req[]="{\"jsonrpc\":\"2.0\",\"id\":43,\"method\":\"get_pass_metrics\"}";
    if(!WriteFile(pipe,metrics_req,sizeof(metrics_req)-1,&written,nullptr)
       || written!=sizeof(metrics_req)-1)
        return 81;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"\"valid\":false")
       || ::strstr(response,"gpu_total_time_ms")
       || ::strstr(response,"dropped_pass_count"))
        return 82;
    CloseHandle(pipe);
    // ── 批次 E：多附件捕获组的桥接协议（组路由、选择器互斥、submitted/completed 区分）──
    {
        using Queue=hgl::render::vulkan::DebugCaptureQueue;
        using Attachment=Queue::Attachment;
        char group_response[4096]={};
        auto ask_group=[&](const char *text)->bool
        {
            HANDLE p=Connect(name);
            if(p==INVALID_HANDLE_VALUE)
                return false;
            DWORD w=0,r=0;
            const DWORD n=static_cast<DWORD>(::strlen(text));
            bool ok=WriteFile(p,text,n,&w,nullptr)&&w==n;
            if(ok)
            {
                ::memset(group_response,0,sizeof(group_response));
                ok=ReadFile(p,group_response,static_cast<DWORD>(sizeof(group_response))-1,&r,nullptr);
            }
            CloseHandle(p);
            return ok;
        };
        auto read_uint64=[&](const char *key)->uint64_t
        {
            const char *found=::strstr(group_response,key);
            if(!found)
                return 0;
            return ::strtoull(found+::strlen(key),nullptr,10);
        };
        auto attachment_info=[](uintptr_t identity,VkFormat format,uint32_t w,uint32_t h,
                                bool depth)
        {
            Queue::AttachmentInfo info{};
            info.declared=true;
            info.registered=true;
            info.transfer_src=true;
            info.format_supported=Queue::SupportsFormat(format,
                depth?Attachment::Depth:Attachment::Color);
            info.image=reinterpret_cast<VkImage>(identity);
            info.format=format;
            info.width=w;
            info.height=h;
            info.row_pitch=static_cast<uint64_t>(w)*Queue::FormatPixelSize(format,!depth);
            info.aspect=depth?VK_IMAGE_ASPECT_DEPTH_BIT:VK_IMAGE_ASPECT_COLOR_BIT;
            info.unavailable_reason=info.format_supported?nullptr:"readback_unsupported";
            return info;
        };

        Queue::ResetAllTargets();
        const uint64_t mrt=Queue::RegisterTarget(false,false,Queue::Source::Offscreen,
                                                nullptr,"bridge_mrt");
        Queue::AttachmentInfo colors[Queue::kMaxColorAttachments]{};
        colors[0]=attachment_info(0x1000,VK_FORMAT_R8G8B8A8_UNORM,64,64,false);
        colors[1]=attachment_info(0x2000,VK_FORMAT_B8G8R8A8_UNORM,64,64,false);
        colors[2]=attachment_info(0x3000,VK_FORMAT_R32G32B32A32_SFLOAT,32,16,false);
        const Queue::AttachmentInfo depth=attachment_info(0x4000,VK_FORMAT_D32_SFLOAT,64,64,true);
        Queue::SetAttachments(mrt,colors,3,&depth);
        char request[512]={};
        ::snprintf(request,sizeof(request),
                  "{\"jsonrpc\":\"2.0\",\"id\":60,\"method\":\"capture_frame\","
                  "\"params\":{\"target_id\":%llu,"
                  "\"attachments\":[\"color0\",\"color1\",\"depth\"]}}",
                  static_cast<unsigned long long>(mrt));
        if(!ask_group(request)
          || !::strstr(group_response,"\"valid\":true")
          || !::strstr(group_response,"\"state\":\"queued\"")
          || !::strstr(group_response,"\"completed\":false")
          || !::strstr(group_response,"ulre.capture_group.v1")
          || !::strstr(group_response,"\"member_count\":3"))
            return 90;
        const uint64_t group_id=read_uint64("\"request_id\":");
        if(!group_id)
            return 91;
        auto count_needle=[&](const char *needle)->uint32_t
        {
            uint32_t n=0;
            const char *p=group_response;
            const size_t len=::strlen(needle);
            while((p=::strstr(p,needle))!=nullptr)
            {
                ++n;
                p+=len;
            }
            return n;
        };
        // 组清单成员与选择器逐项对应；未完成的事务不得声称已发布
        if(count_needle("\"attachment\":\"color\"")!=2
          || count_needle("\"attachment\":\"depth\"")!=1
          || !::strstr(group_response,"\"index\":1")
          || count_needle("\"published\":false")!=3
          || ::strstr(group_response,"\"published\":true"))
            return 107;
        ::snprintf(request,sizeof(request),
                  "{\"jsonrpc\":\"2.0\",\"id\":61,\"method\":\"get_capture_group\","
                  "\"params\":{\"request_id\":%llu}}",
                  static_cast<unsigned long long>(group_id));
        if(!ask_group(request)
          || !::strstr(group_response,"\"valid\":true")
          || !::strstr(group_response,"\"schema\":\"ulre.capture_group.v1\"")
          || !::strstr(group_response,"\"completed\":false")
          || !::strstr(group_response,"\"member_count\":3"))
            return 93;
        if(!::strstr(group_response,"\"state\":\"queued\""))
            return 94;
        ::snprintf(request,sizeof(request),
                  "{\"jsonrpc\":\"2.0\",\"id\":62,\"method\":\"get_capture_group\","
                  "\"params\":{\"request_id\":999999}}");
        if(!ask_group(request)|| !::strstr(group_response,"unknown_group"))
            return 95;
        // 取消并释放后事务槽位可复用
        ::snprintf(request,sizeof(request),
                  "{\"jsonrpc\":\"2.0\",\"id\":63,\"method\":\"cancel_capture\","
                  "\"params\":{\"request_id\":%llu}}",
                  static_cast<unsigned long long>(group_id));
        if(!ask_group(request)|| !::strstr(group_response,"\"valid\":true"))
            return 96;
        ::snprintf(request,sizeof(request),
                  "{\"jsonrpc\":\"2.0\",\"id\":64,\"method\":\"release_capture\","
                  "\"params\":{\"request_id\":%llu}}",
                  static_cast<unsigned long long>(group_id));
        if(!ask_group(request)|| !::strstr(group_response,"\"valid\":true"))
            return 97;
        // 旧单附件路径逐字节保持兼容，只是新增了 completed 口径
        ::snprintf(request,sizeof(request),
                  "{\"jsonrpc\":\"2.0\",\"id\":65,\"method\":\"capture_frame\","
                  "\"params\":{\"target_id\":%llu,\"attachment\":\"color\"}}",
                  static_cast<unsigned long long>(mrt));
        if(!ask_group(request)
          || !::strstr(group_response,"\"valid\":true")
          || !::strstr(group_response,"\"attachment\":\"color\"")
          || !::strstr(group_response,"\"completed\":false")
          || ::strstr(group_response,"ulre.capture_group.v1"))
            return 98;
        const uint64_t single_id=read_uint64("\"request_id\":");
        ::snprintf(request,sizeof(request),
                  "{\"jsonrpc\":\"2.0\",\"id\":66,\"method\":\"cancel_capture\","
                  "\"params\":{\"request_id\":%llu}}",
                  static_cast<unsigned long long>(single_id));
        if(!ask_group(request)|| !::strstr(group_response,"\"valid\":true"))
            return 108;
        ::snprintf(request,sizeof(request),
                  "{\"jsonrpc\":\"2.0\",\"id\":66,\"method\":\"release_capture\","
                  "\"params\":{\"request_id\":%llu}}",
                  static_cast<unsigned long long>(single_id));
        if(!ask_group(request)|| !::strstr(group_response,"\"valid\":true"))
            return 99;

        struct GroupCase
        {
            const char *suffix;
            const char *error;
        };
        const GroupCase cases[]={
            {"\"attachment\":\"color\",\"attachments\":[\"depth\"]",
            "ambiguous_attachment_selector"},
            {"\"attachments\":\"depth\"","invalid_attachment_list"},
            {"\"attachments\":[]","empty_group"},
            {"\"attachments\":[\"bogus\"]","invalid_attachment_selector"},
            {"\"attachments\":[\"color0\",\"color0\"]","duplicate_attachment"},
            {"\"attachments\":[\"color\",\"color0\"]","duplicate_attachment"},
            {"\"attachments\":[\"depth\",\"depth\"]","duplicate_attachment"},
            {"\"attachments\":[\"color8\"]","attachment_out_of_range"},
            {"\"attachments\":[{\"attachment\":\"depth\",\"index\":2}]",
            "invalid_attachment_selector"},
            {"\"attachments\":[\"depth\",\"color0\",\"color1\",\"color2\",\"color3\","
            "\"color4\",\"color5\",\"color6\",\"color7\",\"depth\"]","too_many_attachments"}
        };
        for(size_t ci=0;ci<sizeof(cases)/sizeof(cases[0]);++ci)
        {
            ::snprintf(request,sizeof(request),
                      "{\"jsonrpc\":\"2.0\",\"id\":67,\"method\":\"capture_frame\","
                      "\"params\":{\"target_id\":%llu,%s}}",
                      static_cast<unsigned long long>(mrt),cases[ci].suffix);
            if(!ask_group(request)
              || !::strstr(group_response,"\"valid\":false")
              || !::strstr(group_response,cases[ci].error))
                return static_cast<int>(120+ci);
        }
        // 未登记的附件仍然由队列裁定，而不是被选择器语法放过
        ::snprintf(request,sizeof(request),
                  "{\"jsonrpc\":\"2.0\",\"id\":68,\"method\":\"capture_frame\","
                  "\"params\":{\"target_id\":%llu,\"attachments\":[\"color7\"]}}",
                  static_cast<unsigned long long>(mrt));
        if(!ask_group(request)|| !::strstr(group_response,"attachment_out_of_range"))
            return 101;
        // request_id 参数存在但类型不对，必须与「缺失」区分开
        // request_id 的类型不合法在协议校验层即被拒绝（-32600），
        // 「参数缺失」才由处理器回报 missing_request_id；两者口径必须可区分。
        // -32600 还必须回显请求 id，否则客户端无法关联错误（批次 F 真实 GPU 上发现的互操作缺陷）。
        if(!ask_group("{\"jsonrpc\":\"2.0\",\"id\":69,\"method\":\"get_capture_status\","
                     "\"params\":{\"request_id\":\"7\"}}")
          || !::strstr(group_response,"-32600")
          || !::strstr(group_response,"\"id\":69"))
            return 102;
        if(!ask_group("{\"jsonrpc\":\"2.0\",\"id\":70,\"method\":\"get_capture_status\"}")
          || !::strstr(group_response,"missing_request_id"))
            return 103;
        if(!ask_group("{\"jsonrpc\":\"2.0\",\"id\":71,\"method\":\"get_capture_group\","
                    "\"params\":{\"request_id\":true}}")
          || !::strstr(group_response,"-32600")
          || !::strstr(group_response,"\"id\":71"))
            return 104;
        if(!ask_group("{\"jsonrpc\":\"2.0\",\"id\":72,\"method\":\"get_capture_group\"}")
          || !::strstr(group_response,"missing_request_id"))
            return 105;
        if(!ask_group("{\"jsonrpc\":\"2.0\",\"id\":73,\"method\":\"release_capture\"}")
          || !::strstr(group_response,"missing_request_id"))
            return 106;
        Queue::ResetAllTargets();
    }
    // ── 批次 G：Pass 边界缓冲快照的桥接协议（十进制字符串 ID、选择器解析、稳定错误）──
    {
        using SnapQueue=hgl::render::vulkan::DebugSnapshotQueue;
        using Queue=hgl::render::vulkan::DebugCaptureQueue;
        char snap_response[4096]={};
        auto ask_snap=[&](const char *text)->bool
        {
            HANDLE p=Connect(name);
            if(p==INVALID_HANDLE_VALUE)
                return false;
            DWORD w=0,r=0;
            const DWORD n=static_cast<DWORD>(::strlen(text));
            bool ok=WriteFile(p,text,n,&w,nullptr)&&w==n;
            if(ok)
            {
                ::memset(snap_response,0,sizeof(snap_response));
                ok=ReadFile(p,snap_response,static_cast<DWORD>(sizeof(snap_response))-1,&r,nullptr);
            }
            CloseHandle(p);
            return ok;
        };

        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":80,\"method\":\"list_snapshot_points\"}")
          || !::strstr(snap_response,"missing_world_id"))
            return 110;
        // 新协议 world_id 必须是十进制字符串；数字在协议校验层即拒绝（-32600）
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":81,\"method\":\"list_snapshot_points\","
                     "\"params\":{\"world_id\":7}}")
          || !::strstr(snap_response,"-32600"))
            return 111;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":82,\"method\":\"list_snapshot_points\","
                     "\"params\":{\"world_id\":\"abc\"}}")
          || !::strstr(snap_response,"invalid_world_id"))
            return 112;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":83,\"method\":\"list_snapshot_points\","
                     "\"params\":{\"world_id\":\"999999\"}}")
          || !::strstr(snap_response,"unknown_world"))
            return 113;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":84,\"method\":\"request_buffer_snapshots\"}")
          || !::strstr(snap_response,"missing_world_id"))
            return 114;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":85,\"method\":\"request_buffer_snapshots\","
                     "\"params\":{\"world_id\":\"999999\","
                     "\"points\":[{\"pass\":\"ShadowCull\"}],"
                     "\"buffers\":[{\"resource_id\":\"1\",\"generation\":\"1\",\"offset\":0,\"size\":16}]}}")
          || !::strstr(snap_response,"unknown_world"))
            return 115;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":86,\"method\":\"request_buffer_snapshots\","
                     "\"params\":{\"schema\":\"ulre.buffer_snapshot_group.v2\",\"world_id\":\"7\"}}")
          || !::strstr(snap_response,"unsupported_schema"))
            return 116;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":87,\"method\":\"request_buffer_snapshots\","
                     "\"params\":{\"world_id\":\"7\",\"frames\":{\"selector\":\"last\"}}}")
          || !::strstr(snap_response,"invalid_frame_selector"))
            return 117;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":88,\"method\":\"request_buffer_snapshots\","
                     "\"params\":{\"world_id\":\"7\",\"frames\":{\"count\":5}}}")
          || !::strstr(snap_response,"budget_exceeded"))
            return 118;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":89,\"method\":\"request_buffer_snapshots\","
                     "\"params\":{\"world_id\":\"7\",\"points\":\"ShadowCull\"}}")
          || !::strstr(snap_response,"invalid_point_selector"))
            return 119;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":90,\"method\":\"request_buffer_snapshots\","
                     "\"params\":{\"world_id\":\"7\",\"points\":[{\"pass\":\"P\"}],"
                     "\"buffers\":[{\"resource_id\":\"1\",\"offset\":0,\"size\":16}]}}")
          || !::strstr(snap_response,"invalid_buffer_selector"))
            return 120;
        // timeout_ms 属无符号键：字符串在协议层拒绝，与「缺失/越界」口径区分
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":91,\"method\":\"request_buffer_snapshots\","
                     "\"params\":{\"world_id\":\"7\",\"timeout_ms\":\"30000\"}}")
          || !::strstr(snap_response,"-32600"))
            return 121;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":92,\"method\":\"get_snapshot_status\"}")
          || !::strstr(snap_response,"missing_snapshot_id"))
            return 122;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":93,\"method\":\"get_snapshot_status\","
                     "\"params\":{\"snapshot_id\":5}}")
          || !::strstr(snap_response,"invalid_snapshot_id"))
            return 122;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":94,\"method\":\"get_snapshot_status\","
                     "\"params\":{\"snapshot_id\":\"999999\"}}")
          || !::strstr(snap_response,"unknown_request"))
            return 122;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":95,\"method\":\"release_snapshot\","
                     "\"params\":{\"snapshot_id\":\"999999\"}}")
          || !::strstr(snap_response,"request_not_terminal_or_unknown"))
            return 123;
        // release 缺失/数字 snapshot_id：空串 c_str() 为 nullptr，不得崩溃
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":105,\"method\":\"release_snapshot\"}")
          || !::strstr(snap_response,"missing_snapshot_id"))
            return 123;
        if(!ask_snap("{\"jsonrpc\":\"2.0\",\"id\":106,\"method\":\"release_snapshot\","
                     "\"params\":{\"snapshot_id\":5}}")
          || !::strstr(snap_response,"invalid_snapshot_id"))
            return 123;

        // 无 GPU 的正向闭环：注册合成能力点/缓冲元数据 → 桥接排队 → 状态查询 →
        // release 对在途请求即取消 → 终态释放 → unknown_request。
        SnapQueue::RegisterWorld(4242);
        SnapQueue::PointCapability cap;
        ::memcpy(cap.pass,"ShadowCull",11);
        cap.after_supported=true;
        cap.pass_type=SnapQueue::PassType::Compute;
        if(!SnapQueue::RegisterPoint(cap))
            return 124;
        const uint64_t buf=Queue::RegisterBufferMeta(
            "bridge_snap_buf",4096,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,4242);
        if(!buf)
            return 124;
        hgl::render::vulkan::CaptureBufferInfo buf_info;
        if(!Queue::GetBufferInfo(buf,buf_info))
            return 124;
        char request[512];
        ::snprintf(request,sizeof(request),
                   "{\"jsonrpc\":\"2.0\",\"id\":96,\"method\":\"request_buffer_snapshots\","
                   "\"params\":{\"world_id\":\"4242\",\"points\":[{\"pass\":\"ShadowCull\"}],"
                   "\"buffers\":[{\"resource_id\":\"%llu\",\"generation\":\"%llu\",\"offset\":0,\"size\":16}]}}",
                   static_cast<unsigned long long>(buf),
                   static_cast<unsigned long long>(buf_info.generation));
        if(!ask_snap(request)
          || !::strstr(snap_response,"\"valid\":true")
          || !::strstr(snap_response,"\"state\":\"queued\""))
            return 124;
        const char *id_field=::strstr(snap_response,"\"request_id\":\"");
        if(!id_field)
            return 124;
        char snapshot_id[32]={};
        const char *id_begin=id_field+14;
        const char *id_end=::strchr(id_begin,'"');
        if(!id_end || id_end-id_begin>=static_cast<int>(sizeof(snapshot_id)))
            return 124;
        ::memcpy(snapshot_id,id_begin,static_cast<size_t>(id_end-id_begin));

        ::snprintf(request,sizeof(request),
                   "{\"jsonrpc\":\"2.0\",\"id\":97,\"method\":\"get_snapshot_status\","
                   "\"params\":{\"snapshot_id\":\"%s\"}}",snapshot_id);
        if(!ask_snap(request) || !::strstr(snap_response,"\"state\":\"queued\""))
            return 125;
        ::snprintf(request,sizeof(request),
                   "{\"jsonrpc\":\"2.0\",\"id\":98,\"method\":\"release_snapshot\","
                   "\"params\":{\"snapshot_id\":\"%s\"}}",snapshot_id);
        if(!ask_snap(request)
          || !::strstr(snap_response,"\"valid\":true")
          || !::strstr(snap_response,"\"cancelled\":true"))
            return 126;
        ::snprintf(request,sizeof(request),
                   "{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"get_snapshot_status\","
                   "\"params\":{\"snapshot_id\":\"%s\"}}",snapshot_id);
        if(!ask_snap(request) || !::strstr(snap_response,"\"state\":\"cancelled\""))
            return 127;
        ::snprintf(request,sizeof(request),
                   "{\"jsonrpc\":\"2.0\",\"id\":100,\"method\":\"release_snapshot\","
                   "\"params\":{\"snapshot_id\":\"%s\"}}",snapshot_id);
        if(!ask_snap(request) || !::strstr(snap_response,"\"valid\":true"))
            return 128;
        ::snprintf(request,sizeof(request),
                   "{\"jsonrpc\":\"2.0\",\"id\":101,\"method\":\"get_snapshot_status\","
                   "\"params\":{\"snapshot_id\":\"%s\"}}",snapshot_id);
        if(!ask_snap(request) || !::strstr(snap_response,"unknown_request"))
            return 129;

        Queue::UnregisterTarget(buf);
        SnapQueue::UnregisterPoints(4242);
        SnapQueue::UnregisterWorld(4242);
        SnapQueue::Reset();
    }
    // ── P4-09：DebugBridge 遥测读取/过滤/字典增量/重连恢复 ─────────────
    uint64_t telemetry_resume_sequence=0;
    uint64_t telemetry_resume_dict_seq=0;
    {
        using namespace hgl::logger;

        char telemetry_response[65536]{};
        const auto ask_json=[&](const char *request_text,nlohmann::json &out)->bool
        {
            if(!AskBridge(name,request_text,telemetry_response,sizeof(telemetry_response)))
                return false;
            try
            {
                const nlohmann::json envelope=nlohmann::json::parse(telemetry_response);
                if(!envelope.contains("result")||!envelope["result"].is_object())
                    return false;
                out=envelope["result"];
            }
            catch(...)
            {
                return false;
            }
            return true;
        };

        SetLogTimestampEnabled(true);
        SetLogFrameSerial(0);
        SetCurrentLogThreadName(OS_TEXT("BridgeTestThreadA"));
        MLogInfoF(DebugChannel,"bridge-marker-warmup");

        // 首次读取：字典全量下发，记录游标作为后续增量/分页基线。
        nlohmann::json first;
        if(!ask_json("{\"jsonrpc\":\"2.0\",\"id\":200,\"method\":\"get_logs\","
                     "\"params\":{\"after_sequence\":0,\"max_count\":1,\"known_dict_seq\":0}}",
                     first))
            return 140;
        if(!first.value("valid",false)||first.value("count",0u)<1||
           !first.contains("next_sequence")||!first.contains("latest_sequence")||
           !first.contains("dict_delta"))
            return 140;

        const nlohmann::json &first_dict=first["dict_delta"];
        if(!first_dict.value("full",false)||first_dict.value("boot_wall_time_us",0ull)==0||
           first_dict["files"].empty()||first_dict["categories"].empty()||
           first_dict["threads"].empty())
            return 141;

        const nlohmann::json &first_log=first["logs"][0];
        for(const char *key:{"sequence_id","timestamp_us","thread_id","frame_serial",
                             "object_logger_id","object_id","object_type_id",
                             "category_id","file_id","line","level","text",
                             "text_length","text_truncated"})
            if(!first_log.contains(key))
                return 142;
        if(first_log.contains("category_name")||first_log.contains("thread_name")||
           first_log.contains("file_name")||first_log.contains("instance_name"))
            return 142;

        telemetry_resume_sequence=first["latest_sequence"].get<uint64_t>();
        telemetry_resume_dict_seq=first_dict["seq"].get<uint64_t>();
        const LogCategoryId debug_category_id=FindLogCategory(OS_TEXT("DebugChannel"));
        if(debug_category_id==InvalidLogCategoryId)
            return 142;
        const uint64_t category_id=debug_category_id;

        // 切换线程名+关闭时间采样：新日志只存 0 时间戳，字典增量仅包含新线程名。
        SetCurrentLogThreadName(OS_TEXT("BridgeTestThreadB"));
        SetLogTimestampEnabled(true);
        MLogInfoF(DebugChannel,"bridge-marker-pagination-one");
        SetLogTimestampEnabled(false);
        MLogInfoF(DebugChannel,"bridge-marker-timestamp-off");
        SetLogTimestampEnabled(true);

        char telemetry_request[512]{};
        nlohmann::json page1;
        ::snprintf(telemetry_request,sizeof(telemetry_request),
                   "{\"jsonrpc\":\"2.0\",\"id\":201,\"method\":\"get_logs\","
                   "\"params\":{\"after_sequence\":%llu,\"max_count\":1,\"known_dict_seq\":%llu}}",
                   static_cast<unsigned long long>(telemetry_resume_sequence),
                   static_cast<unsigned long long>(telemetry_resume_dict_seq));
        if(!ask_json(telemetry_request,page1)||!page1.value("valid",false)||
           page1.value("count",0u)!=1)
            return 143;

        const nlohmann::json &one=page1["logs"][0];
        if(one.value("text","")!="bridge-marker-pagination-one"||
           one.value("timestamp_us",0ull)==0)
            return 144;
        if(page1.value("next_sequence",0ull)!=one["sequence_id"].get<uint64_t>()||
           page1.value("next_sequence",0ull)<=telemetry_resume_sequence)
            return 145;

        const nlohmann::json &delta1=page1["dict_delta"];
        if(delta1.value("full",false)||delta1.value("seq",0ull)<=telemetry_resume_dict_seq||
           !delta1["files"].empty()||!delta1["categories"].empty()||
           delta1["threads"].empty()||delta1["threads"][0].value("name","")!="BridgeTestThreadB")
            return 146;
        telemetry_resume_dict_seq=delta1["seq"].get<uint64_t>();

        const uint64_t second_cursor=page1["next_sequence"].get<uint64_t>();
        nlohmann::json page2;
        ::snprintf(telemetry_request,sizeof(telemetry_request),
                   "{\"jsonrpc\":\"2.0\",\"id\":202,\"method\":\"get_logs\","
                   "\"params\":{\"after_sequence\":%llu,\"max_count\":1,\"known_dict_seq\":%llu}}",
                   static_cast<unsigned long long>(second_cursor),
                   static_cast<unsigned long long>(telemetry_resume_dict_seq));
        if(!ask_json(telemetry_request,page2)||!page2.value("valid",false)||
           page2.value("count",0u)!=1)
            return 147;
        const nlohmann::json &two=page2["logs"][0];
        if(two.value("text","")!="bridge-marker-timestamp-off"||
           two.value("timestamp_us",0ull)!=0)
            return 148;
        if(page2.value("next_sequence",0ull)!=two["sequence_id"].get<uint64_t>()||
           page2["dict_delta"].value("seq",0ull)!=telemetry_resume_dict_seq||
           !page2["dict_delta"]["files"].empty()||
           !page2["dict_delta"]["categories"].empty()||
           !page2["dict_delta"]["threads"].empty())
            return 149;
        telemetry_resume_sequence=page2["next_sequence"].get<uint64_t>();

        // set_log_filter：错误参数校验 + 类别阈值生效（Info 被拦，Error 通过）。
        nlohmann::json filter_result;
        if(!ask_json("{\"jsonrpc\":\"2.0\",\"id\":203,\"method\":\"set_log_filter\","
                     "\"params\":{\"level\":\"bogus\",\"category_id\":1}}",
                     filter_result)||filter_result.value("error","")!="invalid_log_level")
            return 150;
        if(!ask_json("{\"jsonrpc\":\"2.0\",\"id\":204,\"method\":\"set_log_filter\","
                     "\"params\":{\"level\":\"info\"}}",
                     filter_result)||filter_result.value("error","")!="missing_filter_target")
            return 151;
        if(!ask_json("{\"jsonrpc\":\"2.0\",\"id\":205,\"method\":\"set_log_filter\","
                     "\"params\":{\"level\":\"info\",\"category_id\":999999}}",
                     filter_result)||filter_result.value("error","")!="filter_update_failed")
            return 151;

        ::snprintf(telemetry_request,sizeof(telemetry_request),
                   "{\"jsonrpc\":\"2.0\",\"id\":206,\"method\":\"set_log_filter\","
                   "\"params\":{\"level\":\"error\",\"category_id\":%llu}}",
                   static_cast<unsigned long long>(category_id));
        if(!ask_json(telemetry_request,filter_result)||!filter_result.value("valid",false)||
           filter_result.value("level","")!="error"||
           filter_result.value("category_id",0ull)!=category_id)
            return 152;

        MLogInfoF(DebugChannel,"bridge-marker-filtered-info");
        MLogErrorF(DebugChannel,"bridge-marker-filtered-error");

        ::snprintf(telemetry_request,sizeof(telemetry_request),
                   "{\"jsonrpc\":\"2.0\",\"id\":207,\"method\":\"set_log_filter\","
                   "\"params\":{\"level\":\"verbose\",\"category_id\":%llu}}",
                   static_cast<unsigned long long>(category_id));
        if(!ask_json(telemetry_request,filter_result)||!filter_result.value("valid",false))
            return 153;

        nlohmann::json filtered;
        ::snprintf(telemetry_request,sizeof(telemetry_request),
                   "{\"jsonrpc\":\"2.0\",\"id\":208,\"method\":\"get_logs\","
                   "\"params\":{\"after_sequence\":%llu,\"max_count\":8,\"known_dict_seq\":%llu}}",
                   static_cast<unsigned long long>(telemetry_resume_sequence),
                   static_cast<unsigned long long>(telemetry_resume_dict_seq));
        if(!ask_json(telemetry_request,filtered)||!filtered.value("valid",false)||
           filtered.value("count",0u)==0)
            return 154;

        bool saw_filtered_error=false;
        for(const auto &item:filtered["logs"])
        {
            if(item.value("text","")=="bridge-marker-filtered-info")
                return 155;
            if(item.value("text","")=="bridge-marker-filtered-error")
                saw_filtered_error=true;
        }
        if(!saw_filtered_error)
            return 155;
        telemetry_resume_sequence=filtered["next_sequence"].get<uint64_t>();

        // get_telemetry_frame：帧过滤 + CPU/GPU/健康聚合，无帧参数时仍返回结构。
        SetLogFrameSerial(77);
        MLogInfoF(DebugChannel,"bridge-marker-frame77");
        SetLogFrameSerial(0);

        nlohmann::json telemetry;
        if(!ask_json("{\"jsonrpc\":\"2.0\",\"id\":209,\"method\":\"get_telemetry_frame\","
                     "\"params\":{\"frame_serial\":77,\"max_count\":16}}",
                     telemetry))
            return 156;
        if(!telemetry.value("valid",false)||telemetry.value("frame_serial",0ull)!=77||
           !telemetry.contains("cpu_profile")||!telemetry["cpu_profile"].is_object()||
           !telemetry.contains("gpu_profile")||!telemetry["gpu_profile"].is_object()||
           !telemetry.contains("render_health")||!telemetry["render_health"].is_object()||
           !telemetry.contains("logs")||!telemetry["logs"].value("valid",false))
            return 157;

        bool saw_frame77=false;
        for(const auto &item:telemetry["logs"]["logs"])
        {
            if(item.value("frame_serial",0ull)!=77)
                return 158;
            if(item.value("text","")=="bridge-marker-frame77")
                saw_frame77=true;
        }
        if(!saw_frame77)
            return 158;

        nlohmann::json telemetry_plain;
        if(!ask_json("{\"jsonrpc\":\"2.0\",\"id\":210,\"method\":\"get_telemetry_frame\"}",
                     telemetry_plain)||!telemetry_plain.value("valid",false)||
           telemetry_plain.value("frame_serial",1ull)!=0||
           !telemetry_plain["logs"].value("valid",false))
            return 159;

        SetCurrentLogThreadName(OS_TEXT(""));
        // 模拟查看器断开后重连：用先前游标继续拉取不丢数据（下一段重启后再验证）。
        telemetry_resume_sequence=PeekActiveLogRingBuffer()->GetLatestSequence();
    }

    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 15;
    constexpr uint32_t oversized_request_bytes=1024u*1024u+1u;
    hgl::ValueArray<char> large;
    if(!large.Resize(static_cast<int>(oversized_request_bytes)))
        return 16;
    ::memset(large.GetData(),' ',oversized_request_bytes);
    if(!WriteFile(pipe,large.GetData(),oversized_request_bytes,&written,nullptr)
       || written!=oversized_request_bytes)
        return 16;
    ::memset(response,0,sizeof(response));
    if(!ReadFile(pipe,response,sizeof(response)-1,&received,nullptr)
       || !::strstr(response,"Request too large"))
        return 17;
    CloseHandle(pipe);
    server.StopServer();
    if(server.IsRunning())
        return 5;

    if(!server.StartServer())
        return 6;
    pipe=Connect(name);
    if(pipe==INVALID_HANDLE_VALUE)
        return 7;
    hgl::SleepSecond(0.05);
    server.StopServer();
    CloseHandle(pipe);
    if(server.IsRunning())
        return 8;

    if(!server.StartServer())
        return 9;
    {
        char restart_response[4096]{};
        char restart_request[512]{};
        ::snprintf(restart_request,sizeof(restart_request),
                   "{\"jsonrpc\":\"2.0\",\"id\":211,\"method\":\"get_logs\","
                   "\"params\":{\"after_sequence\":%llu,\"max_count\":1,\"known_dict_seq\":%llu}}",
                   static_cast<unsigned long long>(telemetry_resume_sequence),
                   static_cast<unsigned long long>(telemetry_resume_dict_seq));
        if(!AskBridge(name,restart_request,restart_response,sizeof(restart_response)))
            return 160;
        try
        {
            const nlohmann::json envelope=nlohmann::json::parse(restart_response);
            if(!envelope.contains("result")||!envelope["result"].is_object())
                return 160;
            const nlohmann::json &recovered=envelope["result"];
            if(!recovered.value("valid",false)||
               recovered.value("next_sequence",0ull)<telemetry_resume_sequence||
               recovered["dict_delta"].value("seq",0ull)!=telemetry_resume_dict_seq)
                return 161;
        }
        catch(...)
        {
            return 160;
        }
    }
    server.StopServer();

    // ── P4 能力表不可用原因：缺 TRANSFER_SRC 的已注册缓冲在能力表标记
    //    transfer_src_missing（与快照拒绝原因一致）；所有者显式原因优先；
    //    含 SRC 的缓冲不带该原因。逐对象判据，避免跨对象误匹配。──
    {
        using Queue=hgl::render::vulkan::DebugCaptureQueue;
        const uint64_t no_src=Queue::RegisterBufferMeta(
            "cap_no_src",4096,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT
                |VK_BUFFER_USAGE_TRANSFER_DST_BIT,0);
        const uint64_t with_src=Queue::RegisterBufferMeta(
            "cap_with_src",4096,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,0);
        const uint64_t blocked=Queue::RegisterBufferMeta(
            "cap_blocked",4096,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,0,
            "boundary_unsupported");
        if(!no_src || !with_src || !blocked)
            return 130;
        const hgl::AnsiString json=Queue::GetBuffersJSON();
        const char *j=json.c_str();
        // 缓冲对象内无嵌套对象 ⇒ 名字之后第一个 '}' 即该对象结尾。
        auto obj_has=[&](const char *name,const char *needle)->bool{
            const char *p=::strstr(j,name);
            if(!p) return false;
            const char *end=::strchr(p,'}');
            if(!end) return false;
            const char *q=::strstr(p,needle);
            return q && q<end;
        };
        if(!obj_has("\"name\":\"cap_no_src\"","\"transfer_src\":false")
          || !obj_has("\"name\":\"cap_no_src\"","\"unavailable_reason\":\"transfer_src_missing\"")
          || !obj_has("\"name\":\"cap_no_src\"","\"available\":false"))
            return 131;
        if(!obj_has("\"name\":\"cap_with_src\"","\"transfer_src\":true")
          || obj_has("\"name\":\"cap_with_src\"","transfer_src_missing")
          || !obj_has("\"name\":\"cap_with_src\"","\"available\":true"))
            return 132;
        if(!obj_has("\"name\":\"cap_blocked\"","\"unavailable_reason\":\"boundary_unsupported\"")
          || obj_has("\"name\":\"cap_blocked\"","transfer_src_missing"))
            return 133;
        Queue::UnregisterTarget(no_src);
        Queue::UnregisterTarget(with_src);
        Queue::UnregisterTarget(blocked);
    }

    hgl::debug::ClearOverrides();
#endif
    return 0;
}

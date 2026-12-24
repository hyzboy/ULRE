#include<hgl/render/vulkan/DebugViewState.h>
#include<hgl/sync/Mutex.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/debug/DebugChannel.h>
#include<cstdio>
#include<cstring>
namespace hgl::vulkan
{
    namespace
    {
        struct Status
        {
            hgl::Mutex lock;
            ::hgl::render::DebugViewMode requested=::hgl::render::DebugViewMode::Off;
            ::hgl::render::DebugViewMode applied=::hgl::render::DebugViewMode::Off;
            ::hgl::render::DebugViewPolicy policy=::hgl::render::DebugViewPolicy::Partial;
            bool complete=true;
            const void *owner=nullptr;
            uint64_t target_id=0;
            uint32_t batches=0;
            uint32_t entities=0;
            uint32_t skipped_batches=0;
            uint32_t skipped_items=0;
            uint32_t skipped_reason_count=0;
            DebugViewSkipReason skipped_reasons[DebugViewReport::kMaxSkipReasons]{};
            bool wire_raster_available=false;
            char wire_raster_reason[96]{};
            char error[192]{};
            char error_detail[256]{};
            char last_error[192]{};
            char last_error_detail[256]{};
        };

        void CopyText(char *dst,const size_t size,const char *src)
        {
            if(!dst || !size) return;
            if(!src) src="";
            ::snprintf(dst,size,"%s",src);
        }

        Status &SharedStatus()
        {
            static Status status;
            static const bool initialized=[]()
            {
                const AnsiString name=::hgl::debug::ConfigString("debug_view","mode","ULRE_DEBUG_VIEW","");
                if(!name.IsEmpty())
                {
                    if(!::hgl::render::ParseDebugViewMode(name.c_str(),status.requested))
                        MLogWarningF(Vulkan,"[DebugView] Invalid debug_view.mode/ULRE_DEBUG_VIEW: {}",name.c_str());
                }
                const AnsiString policy=::hgl::debug::ConfigString("debug_view","policy","ULRE_DEBUG_VIEW_POLICY","");
                if(!policy.IsEmpty())
                {
                    if(!::hgl::render::ParseDebugViewPolicy(policy.c_str(),status.policy))
                    {
                        MLogWarningF(Vulkan,"[DebugView] Invalid debug_view.policy/ULRE_DEBUG_VIEW_POLICY: {}",policy.c_str());
                        status.policy=::hgl::render::DebugViewPolicy::Partial;
                    }
                }
                return true;
            }();
            (void)initialized;
            return status;
        }
    }

    bool DebugViewState::RequestMode(::hgl::render::DebugViewMode mode)
    {
        if(static_cast<uint32_t>(mode)>=::hgl::render::DebugViewModeCount) return false;
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        status.requested=mode;
        return true;
    }

    ::hgl::render::DebugViewMode DebugViewState::GetRequestedMode()
    {
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        return status.requested;
    }

    ::hgl::render::DebugViewMode DebugViewState::GetAppliedMode()
    {
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        return status.applied;
    }

    uint64_t DebugViewState::GetTargetID()
    {
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        return status.target_id;
    }

    uint32_t DebugViewState::GetTrackedCount()
    {
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        return status.entities;
    }

    bool DebugViewState::SetPolicy(::hgl::render::DebugViewPolicy policy)
    {
        if(static_cast<uint32_t>(policy)>=::hgl::render::DebugViewPolicyCount) return false;
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        status.policy=policy;
        return true;
    }

    ::hgl::render::DebugViewPolicy DebugViewState::GetPolicy()
    {
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        return status.policy;
    }

    const char *DebugViewState::EvaluateWireframeRaster(const bool fill_mode_non_solid,
                                                         const bool polygon_mode_dynamic) noexcept
    {
        if(!fill_mode_non_solid)
            return "fill_mode_non_solid_unavailable";
        if(!polygon_mode_dynamic)
            return "polygon_mode_dynamic_unavailable";
        return nullptr;
    }

    void DebugViewState::SetWireRasterCapability(const bool available,const char *reason)
    {
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        status.wire_raster_available=available;
        CopyText(status.wire_raster_reason,sizeof(status.wire_raster_reason),
                 available?nullptr:reason);
    }

    AnsiString DebugViewState::GetLastError()
    {
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        return AnsiString(status.last_error);
    }

    AnsiString DebugViewState::GetStatusJSON()
    {
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        AnsiString json="{\"valid\":true,\"mode\":\"";
        json+=::hgl::render::GetDebugViewModeName(status.applied);
        json+="\",\"requested_mode\":\"";
        json+=::hgl::render::GetDebugViewModeName(status.requested);
        json+="\",\"policy\":\"";
        json+=::hgl::render::GetDebugViewPolicyName(status.policy);
        json+="\",\"wire_raster_available\":";
        json+=status.wire_raster_available?"true":"false";
        json+=",\"wire_raster_reason\":\"";
        json+=status.wire_raster_reason;
        json+="\",\"complete\":";
        json+=status.complete?"true":"false";
        json+=",\"target_id\":";
        json+=AnsiString::numberOf(status.target_id);
        json+=",\"batches\":";
        json+=AnsiString::numberOf(status.batches);
        json+=",\"tracked_entities\":";
        json+=AnsiString::numberOf(status.entities);
        json+=",\"skipped_batches\":";
        json+=AnsiString::numberOf(status.skipped_batches);
        json+=",\"skipped_items\":";
        json+=AnsiString::numberOf(status.skipped_items);
        json+=",\"skipped_reasons\":[";
        for(uint32_t i=0;i<status.skipped_reason_count;++i)
        {
            if(i) json+=",";
            json+="{\"reason\":\"";
            json+=status.skipped_reasons[i].reason;
            json+="\",\"batches\":";
            json+=AnsiString::numberOf(status.skipped_reasons[i].batches);
            json+=",\"items\":";
            json+=AnsiString::numberOf(status.skipped_reasons[i].items);
            json+="}";
        }
        json+="]";
        if(status.error[0])
        {
            json+=",\"error\":\"";
            json+=status.error;
            json+="\"";
            if(status.error_detail[0])
            {
                json+=",\"error_detail\":\"";
                json+=status.error_detail;
                json+="\"";
            }
        }
        if(status.last_error[0]
           && (::strcmp(status.last_error,status.error)!=0
               || ::strcmp(status.last_error_detail,status.error_detail)!=0))
        {
            json+=",\"last_error\":\"";
            json+=status.last_error;
            json+="\"";
            if(status.last_error_detail[0])
            {
                json+=",\"last_error_detail\":\"";
                json+=status.last_error_detail;
                json+="\"";
            }
        }
        json+="}";
        return json;
    }

    void DebugViewState::SetStatus(const void *owner,::hgl::render::DebugViewMode mode,uint64_t target_id,
                                   uint32_t batches,const char *error,uint32_t entities,
                                   const char *error_detail,const DebugViewReport *report)
    {
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        status.owner=owner;
        status.applied=mode;
        status.target_id=target_id;
        status.batches=batches;
        status.entities=entities;
        CopyText(status.error,sizeof(status.error),error);
        CopyText(status.error_detail,sizeof(status.error_detail),error_detail);
        CopyText(status.last_error,sizeof(status.last_error),error);
        CopyText(status.last_error_detail,sizeof(status.last_error_detail),error_detail);
        status.complete=error && error[0] ? false : (report?report->complete:true);
        status.skipped_batches=report?report->skipped_batches:0;
        status.skipped_items=report?report->skipped_items:0;
        status.skipped_reason_count=0;
        if(report)
        {
            uint32_t count=report->skipped_reason_count;
            if(count>DebugViewReport::kMaxSkipReasons) count=DebugViewReport::kMaxSkipReasons;
            for(uint32_t i=0;i<count;++i)
            {
                status.skipped_reasons[i]=report->skipped_reasons[i];
                status.skipped_reasons[i].reason[sizeof(status.skipped_reasons[i].reason)-1]=0;
            }
            status.skipped_reason_count=count;
        }
    }

    void DebugViewState::ClearStatus(const void *owner,bool reset_requested)
    {
        Status &status=SharedStatus();
        hgl::MutexLock lock(&status.lock);
        if(status.owner!=owner) return;
        if(reset_requested) status.requested=::hgl::render::DebugViewMode::Off;
        status.applied=::hgl::render::DebugViewMode::Off;
        status.owner=nullptr;
        status.target_id=0;
        status.batches=0;
        status.entities=0;
        status.complete=true;
        status.skipped_batches=0;
        status.skipped_items=0;
        status.skipped_reason_count=0;
        status.error[0]=0;
        status.error_detail[0]=0;
    }
}

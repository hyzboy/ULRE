#include<hgl/render/vulkan/DebugSnapshotQueue.h>
#include<hgl/render/vulkan/DebugCaptureQueue.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/io/FileOutputStream.h>
#include<hgl/sync/Mutex.h>
#include<hgl/time/Time.h>
#include<hgl/utf.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<cstdio>
#include<cstring>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    namespace
    {
        using DSQ=DebugSnapshotQueue;

        constexpr uint32_t kMaxPointCapabilities=32;
        constexpr size_t kFileNameCap=192;
        constexpr size_t kPathCap=1024;

        struct Member
        {
            DSQ::MemberIdentity id;
            DSQ::MemberState state=DSQ::MemberState::Pending;
            const char *error=nullptr;
            /// 引擎生成的相对文件名（.ulre-captures 内）；仅本模块写出的文件可被清理
            char file_name[kFileNameCap]{};
            uint64_t byte_count=0;
            uint32_t point_index=0;
            uint32_t buffer_index=0;
        };

        struct FrameScope
        {
            bool armed=false;
            bool closed=false;
            DSQ::FrameIdentity identity;
        };

        struct SnapshotRequest
        {
            uint64_t request_id=0;
            DSQ::RequestState state=DSQ::RequestState::Empty;
            const char *error=nullptr;
            DSQ::RequestInput input;
            /// 请求时冻结的资源身份：重建/销毁后仍按旧代次报告，绝不静默换绑
            CaptureBufferInfo frozen_buffers[DSQ::kMaxResources];
            uint32_t chunk_counts[DSQ::kMaxResources]{};
            uint64_t staging_bytes=0;
            /// 请求创建时刻（微秒）：成员文件名带此戳，进程重启后 request_id 复用也不与残留文件冲突
            uint64_t created_us=0;
            uint64_t expires_at_ms=0;
            bool client_timed_out=false;
            bool expired=false;
            bool cancel_requested=false;
            bool manifest_published=false;
            char manifest_name[kFileNameCap]{};
            char manifest_path[kPathCap]{};
            uint32_t member_count=0;
            Member members[DSQ::kMaxMembers];
            FrameScope frames[DSQ::kMaxFrames];
        };

        struct WorldEntry
        {
            uint64_t id=0;
        };

        struct PointEntry
        {
            bool used=false;
            DSQ::PointCapability cap;
        };

        struct SnapshotState
        {
            hgl::Mutex lock;
            SnapshotRequest requests[DSQ::kMaxRetained];
            uint64_t next_request=1;
            WorldEntry worlds[DSQ::kMaxWorlds];
            PointEntry points[kMaxPointCapabilities];
        };

        SnapshotState &State()
        {
            static SnapshotState state;
            return state;
        }

        bool IsTerminal(DSQ::RequestState s)
        {
            return s==DSQ::RequestState::Succeeded || s==DSQ::RequestState::Partial
                || s==DSQ::RequestState::Failed || s==DSQ::RequestState::Cancelled;
        }

        bool IsMemberTerminal(DSQ::MemberState s)
        {
            return s==DSQ::MemberState::Published || s==DSQ::MemberState::Failed
                || s==DSQ::MemberState::Cancelled || s==DSQ::MemberState::Missing;
        }

        SnapshotRequest *FindRequest(SnapshotState &state,uint64_t request_id)
        {
            if(!request_id) return nullptr;
            for(SnapshotRequest &req:state.requests)
                if(req.request_id==request_id)
                    return &req;
            return nullptr;
        }

        const DSQ::PointCapability *FindCapabilityLocked(SnapshotState &state,const char *pass,uint64_t world_id)
        {
            for(const PointEntry &entry:state.points)
                if(entry.used && ::strcmp(entry.cap.pass,pass)==0
                   && (entry.cap.owner_world==0 || entry.cap.owner_world==world_id))
                    return &entry.cap;
            return nullptr;
        }

        bool WorldRegisteredLocked(SnapshotState &state,uint64_t world_id)
        {
            for(const WorldEntry &entry:state.worlds)
                if(entry.id==world_id)
                    return true;
            return false;
        }

        void AppendJSONString(AnsiString &json,const char *value)
        {
            json+="\"";
            if(value)
                for(const unsigned char *p=reinterpret_cast<const unsigned char *>(value);*p;++p)
                {
                    if(*p=='"' || *p=='\\')
                    {
                        char escaped[3]={'\\',static_cast<char>(*p),0};
                        json+=escaped;
                    }
                    else if(*p<0x20)
                    {
                        char escaped[7];
                        ::snprintf(escaped,sizeof(escaped),"\\u%04x",static_cast<unsigned>(*p));
                        json+=escaped;
                    }
                    else
                    {
                        char text[2]={static_cast<char>(*p),0};
                        json+=text;
                    }
                }
            json+="\"";
        }

        /// 64 位 ID/序列号一律十进制字符串（§4），避免 JSON 双精度截断
        void AppendU64(AnsiString &json,uint64_t value)
        {
            json+="\"";
            json+=AnsiString::numberOf(value);
            json+="\"";
        }

        void AppendU32(AnsiString &json,uint32_t value)
        {
            json+=AnsiString::numberOf(value);
        }

        const char *RequestStateName(DSQ::RequestState s)
        {
            switch(s)
            {
                case DSQ::RequestState::Queued:      return "queued";
                case DSQ::RequestState::Armed:       return "armed";
                case DSQ::RequestState::Recorded:    return "recorded";
                case DSQ::RequestState::Submitted:   return "submitted";
                case DSQ::RequestState::GpuComplete: return "gpu_complete";
                case DSQ::RequestState::Publishing:  return "publishing";
                case DSQ::RequestState::Succeeded:   return "succeeded";
                case DSQ::RequestState::Partial:     return "partial";
                case DSQ::RequestState::Failed:      return "failed";
                case DSQ::RequestState::Cancelled:   return "cancelled";
                default:                             return "empty";
            }
        }

        const char *MemberStateName(DSQ::MemberState s)
        {
            switch(s)
            {
                case DSQ::MemberState::Pending:     return "pending";
                case DSQ::MemberState::Armed:       return "armed";
                case DSQ::MemberState::Recorded:    return "recorded";
                case DSQ::MemberState::Submitted:   return "submitted";
                case DSQ::MemberState::GpuComplete: return "gpu_complete";
                case DSQ::MemberState::Published:   return "published";
                case DSQ::MemberState::Failed:      return "failed";
                case DSQ::MemberState::Cancelled:   return "cancelled";
                case DSQ::MemberState::Missing:     return "missing";
                default:                            return "unknown";
            }
        }

        void AppendMemberJSON(AnsiString &json,const Member &member,uint32_t index)
        {
            const DSQ::MemberIdentity &id=member.id;
            json+="{\"index\":";
            AppendU32(json,index);
            json+=",\"state\":";
            AppendJSONString(json,MemberStateName(member.state));
            if(member.error)
            {
                json+=",\"error\":";
                AppendJSONString(json,member.error);
            }
            if(member.file_name[0])
            {
                json+=",\"file_name\":";
                AppendJSONString(json,member.file_name);
                json+=",\"byte_count\":";
                AppendU64(json,member.byte_count);
            }
            json+=",\"identity\":{";
            json+="\"capture_epoch_id\":";       AppendU64(json,id.capture_epoch_id);
            json+=",\"world_id\":";              AppendU64(json,id.world_id);
            json+=",\"world_frame_serial\":";    AppendU64(json,id.world_frame_serial);
            json+=",\"frame_slot\":";            AppendU32(json,id.frame_slot);
            json+=",\"frame_index\":";           AppendU32(json,id.frame_index);
            json+=",\"pass\":";                  AppendJSONString(json,id.pass);
            json+=",\"pass_ordinal\":";          AppendU32(json,id.pass_ordinal);
            json+=",\"pass_type\":";
            AppendJSONString(json,id.pass_type==DSQ::PassType::Compute?"compute":"graphics");
            json+=",\"pass_source\":";
            AppendJSONString(json,id.pass_source==DSQ::PassSource::Scheduler?"scheduler":"independent");
            json+=",\"boundary\":";
            AppendJSONString(json,id.boundary==DSQ::Boundary::Before?"before":"after");
            json+=",\"boundary_detail\":";       AppendJSONString(json,id.boundary_detail);
            json+=",\"occurrence_index\":";      AppendU32(json,id.occurrence_index);
            json+=",\"render_target_id\":";      AppendU64(json,id.render_target_id);
            json+=",\"cascade\":";
            if(id.cascade==DSQ::kNoFilter) json+="null"; else AppendU32(json,id.cascade);
            json+=",\"camera_row\":";
            if(id.camera_row==DSQ::kNoFilter) json+="null"; else AppendU32(json,id.camera_row);
            json+=",\"resource_id\":";           AppendU64(json,id.resource_id);
            json+=",\"resource_generation\":";   AppendU64(json,id.resource_generation);
            json+=",\"resource_size\":";         AppendU64(json,id.resource_size);
            json+=",\"resource_usage\":";        AppendU64(json,id.resource_usage.ToMask());
            json+=",\"offset\":";                AppendU64(json,id.offset);
            json+=",\"size\":";                  AppendU64(json,id.size);
            json+=",\"chunk_index\":";           AppendU32(json,id.chunk_index);
            json+=",\"chunk_count\":";           AppendU32(json,id.chunk_count);
            json+=",\"cmd_token\":";             AppendU64(json,id.cmd_token);
            json+=",\"queue_token\":";           AppendU64(json,id.queue_token);
            json+=",\"submission_serial\":";     AppendU64(json,id.submission_serial);
            json+=",\"completion_serial\":";     AppendU64(json,id.completion_serial);
            json+="}}";
        }

        void AppendSelectionsJSON(AnsiString &json,const SnapshotRequest &req)
        {
            json+=",\"points\":[";
            for(uint32_t i=0;i<req.input.point_count;++i)
            {
                const DSQ::PointSelection &sel=req.input.points[i];
                if(i) json+=",";
                json+="{\"pass\":";
                AppendJSONString(json,sel.pass);
                json+=",\"boundary\":";
                AppendJSONString(json,sel.boundary==DSQ::Boundary::Before?"before":"after");
                json+=",\"occurrence\":";
                if(sel.occurrence==DSQ::kOccurrenceAll) AppendJSONString(json,"all");
                else AppendU32(json,sel.occurrence);
                json+=",\"cascade\":";
                if(sel.cascade==DSQ::kNoFilter) json+="null"; else AppendU32(json,sel.cascade);
                json+=",\"camera_row\":";
                if(sel.camera_row==DSQ::kNoFilter) json+="null"; else AppendU32(json,sel.camera_row);
                json+="}";
            }
            json+="],\"buffers\":[";
            for(uint32_t i=0;i<req.input.buffer_count;++i)
            {
                const DSQ::BufferSelection &sel=req.input.buffers[i];
                const CaptureBufferInfo &info=req.frozen_buffers[i];
                if(i) json+=",";
                json+="{\"resource_id\":";       AppendU64(json,sel.resource_id);
                json+=",\"resource_generation\":"; AppendU64(json,sel.generation);
                json+=",\"resource_name\":";     AppendJSONString(json,info.name.c_str());
                json+=",\"resource_size\":";     AppendU64(json,info.size);
                json+=",\"resource_usage\":";    AppendU64(json,info.usage.ToMask());
                json+=",\"offset\":";            AppendU64(json,sel.offset);
                json+=",\"size\":";              AppendU64(json,sel.size);
                json+=",\"chunk_count\":";       AppendU32(json,req.chunk_counts[i]);
                json+="}";
            }
            json+="]";
        }

        bool WriteNewFile(const char *path,const void *data,uint64_t length,bool &created)
        {
            created=false;
            io::OpenFileOutputStream stream(ToOSString(path),io::FileOpenMode::Create);
            if(!stream) return false;
            created=true;
            return stream->Write(data,static_cast<int64_t>(length))==static_cast<int64_t>(length);
        }

        void DeleteRequestFiles(SnapshotRequest &req)
        {
            char path[kPathCap];
            for(uint32_t i=0;i<req.member_count;++i)
                if(req.members[i].file_name[0])
                {
                    ::snprintf(path,sizeof(path),".ulre-captures%c%s",
                               HGL_DIRECTORY_SEPARATOR,req.members[i].file_name);
                    filesystem::FileDelete(ToOSString(path));
                    req.members[i].file_name[0]=0;
                }
            if(req.manifest_name[0])
            {
                ::snprintf(path,sizeof(path),".ulre-captures%c%s",
                           HGL_DIRECTORY_SEPARATOR,req.manifest_name);
                filesystem::FileDelete(ToOSString(path));
                req.manifest_name[0]=0;
            }
            req.manifest_published=false;
        }

        /// 请求级失败：关闭全部帧作用域，未终态成员按同一错误失败，进入终态。
        void FailRequestLocked(SnapshotRequest &req,const char *error)
        {
            for(uint32_t i=0;i<req.input.frame_count && i<DSQ::kMaxFrames;++i)
                req.frames[i].closed=true;
            for(uint32_t i=0;i<req.member_count;++i)
                if(!IsMemberTerminal(req.members[i].state))
                {
                    req.members[i].state=DSQ::MemberState::Failed;
                    req.members[i].error=error;
                }
            req.state=DSQ::RequestState::Failed;
            req.error=error;
            req.expires_at_ms=GetUptimeMs()+DSQ::kResultTTLMs;
        }

        /// 请求里程碑 = 成员阶段最大值（单调不回退）；终态由 FinalizeIfDoneLocked 决定。
        void AdvanceMilestoneLocked(SnapshotRequest &req)
        {
            if(IsTerminal(req.state)) return;
            DSQ::RequestState best=DSQ::RequestState::Queued;
            for(uint32_t i=0;i<req.member_count;++i)
            {
                DSQ::RequestState mapped=DSQ::RequestState::Queued;
                switch(req.members[i].state)
                {
                    case DSQ::MemberState::Armed:       mapped=DSQ::RequestState::Armed; break;
                    case DSQ::MemberState::Recorded:    mapped=DSQ::RequestState::Recorded; break;
                    case DSQ::MemberState::Submitted:   mapped=DSQ::RequestState::Submitted; break;
                    case DSQ::MemberState::GpuComplete: mapped=DSQ::RequestState::GpuComplete; break;
                    case DSQ::MemberState::Published:   mapped=DSQ::RequestState::Publishing; break;
                    default: break;
                }
                if(mapped>best) best=mapped;
            }
            if(best>req.state) req.state=best;
        }

        /// manifest 最后发布（§6）：全部成员文件就位后才写组清单，temp→原子重命名。
        void PublishManifestLocked(SnapshotRequest &req,const char *state_name)
        {
            AnsiString json="{\"schema\":";
            AppendJSONString(json,DSQ::kSchema);
            json+=",\"request_id\":";            AppendU64(json,req.request_id);
            json+=",\"world_id\":";              AppendU64(json,req.input.world_id);
            json+=",\"state\":";
            AppendJSONString(json,state_name);
            json+=",\"frame_count\":";           AppendU32(json,req.input.frame_count);
            json+=",\"staging_bytes\":";         AppendU64(json,req.staging_bytes);
            AppendSelectionsJSON(json,req);
            json+=",\"members\":[";
            for(uint32_t i=0;i<req.member_count;++i)
            {
                if(i) json+=",";
                AppendMemberJSON(json,req.members[i],i);
            }
            json+="]}";

            if(!filesystem::MakePath(OS_TEXT(".ulre-captures")))
                return;
            char name[kFileNameCap],tmp[kPathCap],final_path[kPathCap];
            ::snprintf(name,sizeof(name),"snapshot_%llu_%llu.json",
                       static_cast<unsigned long long>(req.request_id),
                       static_cast<unsigned long long>(GetTimeUs()));
            ::snprintf(tmp,sizeof(tmp),".ulre-captures%c%s_tmp",HGL_DIRECTORY_SEPARATOR,name);
            ::snprintf(final_path,sizeof(final_path),".ulre-captures%c%s",HGL_DIRECTORY_SEPARATOR,name);
            if(filesystem::FileExist(ToOSString(final_path)) || filesystem::FileExist(ToOSString(tmp)))
                return;
            bool created=false;
            if(!WriteNewFile(tmp,json.c_str(),static_cast<uint64_t>(json.Length()),created))
            {
                if(created) filesystem::FileDelete(ToOSString(tmp));
                return;
            }
            if(!filesystem::FileRename(ToOSString(final_path),ToOSString(tmp)))
            {
                filesystem::FileDelete(ToOSString(tmp));
                return;
            }
            ::memcpy(req.manifest_name,name,sizeof(name));
            OSString cwd;
            if(filesystem::GetCurrentPath(cwd))
            {
                const U8String absolute=ToU8String(filesystem::JoinPathWithFilename(cwd,ToOSString(final_path)));
                if(absolute.Length()<static_cast<int>(sizeof(req.manifest_path)))
                    ::memcpy(req.manifest_path,absolute.c_str(),absolute.Length()+1);
            }
            req.manifest_published=true;
        }

        /// 终态判定：全部帧关闭且全部成员终态后才结算（§5.3）。
        void FinalizeIfDoneLocked(SnapshotRequest &req)
        {
            if(IsTerminal(req.state) || req.expired) return;
            for(uint32_t i=0;i<req.input.frame_count && i<DSQ::kMaxFrames;++i)
                if(!req.frames[i].closed) return;
            uint32_t published=0;
            const char *first_error=nullptr;
            for(uint32_t i=0;i<req.member_count;++i)
            {
                if(!IsMemberTerminal(req.members[i].state)) return;
                if(req.members[i].state==DSQ::MemberState::Published) ++published;
                else if(!first_error) first_error=req.members[i].error;
            }
            if(req.cancel_requested)
            {
                req.state=DSQ::RequestState::Cancelled;
            }
            else if(req.member_count>0 && published==req.member_count)
            {
                PublishManifestLocked(req,"succeeded");
                if(req.manifest_published) req.state=DSQ::RequestState::Succeeded;
                else { req.state=DSQ::RequestState::Failed; req.error="write_failed"; }
            }
            else if(published>0)
            {
                PublishManifestLocked(req,"partial");
                req.state=DSQ::RequestState::Partial;
                if(!req.manifest_published) req.error="write_failed";
            }
            else
            {
                req.state=DSQ::RequestState::Failed;
                req.error=first_error?first_error:"no_members";
            }
            req.expires_at_ms=GetUptimeMs()+DSQ::kResultTTLMs;
        }

        void SweepExpiredLocked(SnapshotState &state)
        {
            const uint64_t now=GetUptimeMs();
            for(SnapshotRequest &req:state.requests)
            {
                if(!req.request_id || req.expired) continue;
                if(req.state==DSQ::RequestState::Queued && now>=req.expires_at_ms)
                {
                    // 从未起帧：排队超时直接失败
                    FailRequestLocked(req,"queue_timeout");
                }
                else if(!IsTerminal(req.state) && now>=req.expires_at_ms)
                {
                    // 在途超时仅对客户端可见；GPU 引用继续退休，不提前释放
                    req.client_timed_out=true;
                    if(req.cancel_requested)
                    {
                        // 取消后引擎不再关闭剩余帧时的有界兜底
                        for(uint32_t i=0;i<req.input.frame_count && i<DSQ::kMaxFrames;++i)
                            req.frames[i].closed=true;
                        for(uint32_t i=0;i<req.member_count;++i)
                            if(!IsMemberTerminal(req.members[i].state))
                                req.members[i].state=DSQ::MemberState::Cancelled;
                        FinalizeIfDoneLocked(req);
                    }
                }
                else if(IsTerminal(req.state) && now>=req.expires_at_ms)
                {
                    DeleteRequestFiles(req);
                    req.expired=true;
                    req.error="capture_expired";
                }
            }
        }

        uint32_t InFlightCountLocked(SnapshotState &state)
        {
            uint32_t count=0;
            for(const SnapshotRequest &req:state.requests)
                if(req.request_id && !req.expired && !IsTerminal(req.state))
                    ++count;
            return count;
        }

        void FillMemberIdentity(SnapshotRequest &req,Member &member,uint32_t frame_index,
                                uint32_t point_index,uint32_t occurrence_index,
                                uint32_t buffer_index,uint32_t chunk_index,
                                const DSQ::MemberRuntime *runtime)
        {
            const DSQ::PointSelection &point=req.input.points[point_index];
            const DSQ::BufferSelection &buffer=req.input.buffers[buffer_index];
            const CaptureBufferInfo &info=req.frozen_buffers[buffer_index];
            const FrameScope &frame=req.frames[frame_index];
            DSQ::MemberIdentity &id=member.id;
            id.capture_epoch_id=frame.identity.capture_epoch_id;
            id.world_id=req.input.world_id;
            id.world_frame_serial=frame.identity.world_frame_serial;
            id.frame_slot=frame.identity.frame_slot;
            id.frame_index=frame_index;
            ::memcpy(id.pass,point.pass,sizeof(id.pass));
            id.pass_ordinal=runtime?runtime->pass_ordinal:0;
            const DSQ::PointCapability *cap=FindCapabilityLocked(State(),point.pass,req.input.world_id);
            if(cap)
            {
                id.pass_type=cap->pass_type;
                id.pass_source=cap->pass_source;
            }
            id.boundary=point.boundary;
            if(runtime) ::memcpy(id.boundary_detail,runtime->boundary_detail,sizeof(id.boundary_detail));
            id.occurrence_index=occurrence_index;
            id.render_target_id=runtime?runtime->render_target_id:0;
            id.cascade=runtime?runtime->cascade:point.cascade;
            id.camera_row=runtime?runtime->camera_row:point.camera_row;
            id.resource_id=buffer.resource_id;
            id.resource_generation=buffer.generation;
            id.resource_size=info.size;
            id.resource_usage=info.usage;
            const uint64_t chunk_offset=static_cast<uint64_t>(chunk_index)*DSQ::kMaxChunkBytes;
            id.offset=buffer.offset+chunk_offset;
            const uint64_t remaining=buffer.size-chunk_offset;
            id.size=remaining<DSQ::kMaxChunkBytes?remaining:DSQ::kMaxChunkBytes;
            id.chunk_index=chunk_index;
            id.chunk_count=req.chunk_counts[buffer_index];
            member.point_index=point_index;
            member.buffer_index=buffer_index;
        }

        /// 帧关闭时为未执行的 pass 合成 Missing 成员（pass_not_executed），不静默丢弃选择。
        void SynthesizeMissingLocked(SnapshotRequest &req,uint32_t frame_index,uint32_t point_index)
        {
            const DSQ::PointSelection &point=req.input.points[point_index];
            const uint32_t occurrence=point.occurrence==DSQ::kOccurrenceAll?0:point.occurrence;
            uint32_t needed=0;
            for(uint32_t b=0;b<req.input.buffer_count;++b)
                needed+=req.chunk_counts[b];
            if(req.member_count+needed>DSQ::kMaxMembers)
            {
                FailRequestLocked(req,"budget_exceeded");
                return;
            }
            for(uint32_t b=0;b<req.input.buffer_count;++b)
                for(uint32_t c=0;c<req.chunk_counts[b];++c)
                {
                    Member &member=req.members[req.member_count];
                    member=Member{};
                    FillMemberIdentity(req,member,frame_index,point_index,occurrence,b,c,nullptr);
                    member.state=DSQ::MemberState::Missing;
                    member.error="pass_not_executed";
                    ++req.member_count;
                }
        }
    }//anonymous namespace

    // ── 公共入口（Bridge 线程）──────────────────────────────────────────────

    uint64_t DebugSnapshotQueue::Request(const RequestInput &input,const char **error)
    {
        if(error) *error=nullptr;
        if(!ULRE_DEBUG_ON(DebugBridge))
        {
            if(error) *error="debug_disabled";
            return 0;
        }

        // 锁序：先在 DebugCaptureQueue 侧取资源身份快照，再进入本模块锁；
        // 持本模块锁期间绝不调用 DebugCaptureQueue 接口。
        CaptureBufferInfo infos[kMaxResources];
        const uint32_t buffer_count=input.buffer_count<kMaxResources?input.buffer_count:kMaxResources;
        for(uint32_t i=0;i<buffer_count;++i)
            DebugCaptureQueue::GetBufferInfo(input.buffers[i].resource_id,infos[i]);

        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SweepExpiredLocked(state);

        const char *fail=nullptr;
        do
        {
            if(input.timeout_ms==0 || input.timeout_ms>kMaxQueueTimeoutMs)
            { fail="invalid_timeout"; break; }
            if(input.frame_count==0)
            { fail="invalid_frame_selector"; break; }
            if(input.frame_count>kMaxFrames || input.point_count>kMaxPoints || input.buffer_count>kMaxResources)
            { fail="budget_exceeded"; break; }
            if(input.point_count==0)
            { fail="invalid_point_selector"; break; }
            if(input.buffer_count==0)
            { fail="invalid_buffer_selector"; break; }
            if(!WorldRegisteredLocked(state,input.world_id))
            { fail="unknown_world"; break; }

            bool point_ok=true;
            for(uint32_t i=0;i<input.point_count && point_ok;++i)
            {
                const PointSelection &sel=input.points[i];
                if(!sel.pass[0] || !::memchr(sel.pass,0,sizeof(sel.pass)))
                { fail="invalid_point_selector"; point_ok=false; break; }
                const PointCapability *cap=FindCapabilityLocked(state,sel.pass,input.world_id);
                const bool supported=cap && (sel.boundary==Boundary::Before
                                             ?cap->before_supported:cap->after_supported);
                if(!supported)
                { fail="boundary_unsupported"; point_ok=false; break; }
                for(uint32_t j=0;j<i;++j)
                {
                    const PointSelection &other=input.points[j];
                    if(::strcmp(sel.pass,other.pass)==0 && sel.boundary==other.boundary
                       && sel.occurrence==other.occurrence && sel.cascade==other.cascade
                       && sel.camera_row==other.camera_row)
                    { fail="duplicate_point"; point_ok=false; break; }
                }
            }
            if(!point_ok) break;

            uint64_t total_bytes=0;
            uint64_t expanded=0;
            bool buffer_ok=true;
            for(uint32_t i=0;i<input.buffer_count && buffer_ok;++i)
            {
                const BufferSelection &sel=input.buffers[i];
                const CaptureBufferInfo &info=infos[i];
                if(!info.registered)
                { fail="unknown_resource"; buffer_ok=false; break; }
                if(sel.generation!=info.generation)
                { fail="resource_generation_changed"; buffer_ok=false; break; }
                if(!info.transfer_src)
                { fail="transfer_src_missing"; buffer_ok=false; break; }
                if(info.unavailable_reason)
                { fail="buffer_unavailable"; buffer_ok=false; break; }
                if(sel.size==0 || (sel.offset&3) || (sel.size&3)
                   || sel.offset>info.size || sel.size>info.size-sel.offset)
                { fail="range_invalid"; buffer_ok=false; break; }
                if(sel.size>kMaxRequestBytes)
                { fail="budget_exceeded"; buffer_ok=false; break; }
                for(uint32_t j=0;j<i;++j)
                {
                    const BufferSelection &other=input.buffers[j];
                    if(sel.resource_id==other.resource_id && sel.generation==other.generation
                       && sel.offset==other.offset && sel.size==other.size)
                    { fail="duplicate_buffer_selection"; buffer_ok=false; break; }
                }
                if(!buffer_ok) break;
                total_bytes+=sel.size;
                expanded+=(sel.size+kMaxChunkBytes-1)/kMaxChunkBytes;
            }
            if(!buffer_ok) break;

            // occurrence=all 在展开预检中按 1 计；帧关闭时按实际执行数冻结
            expanded*=static_cast<uint64_t>(input.frame_count)*input.point_count;
            if(expanded>kMaxMembers)
            { fail="budget_exceeded"; break; }
            const uint64_t staging=total_bytes*input.point_count*input.frame_count;
            if(staging>kMaxRequestBytes)
            { fail="budget_exceeded"; break; }
            if(InFlightCountLocked(state)>=kMaxInFlight)
            { fail="budget_exceeded"; break; }
            if(!state.next_request)
            { fail="request_id_exhausted"; break; }

            SnapshotRequest *slot=nullptr;
            for(SnapshotRequest &req:state.requests)
                if(!req.request_id) { slot=&req; break; }
            if(!slot)
            {
                // 过期槽有界回收（§6）：TTL 清扫已删文件、仅保留 capture_expired 可查询性；
                // 无空槽时复用过期槽，避免过期请求永久占满配额导致后续请求恒 queue_full。
                for(SnapshotRequest &req:state.requests)
                    if(req.expired) { slot=&req; break; }
            }
            if(!slot)
            { fail="queue_full"; break; }

            *slot=SnapshotRequest{};
            slot->request_id=state.next_request++;
            slot->input=input;
            for(uint32_t i=0;i<input.buffer_count;++i)
            {
                slot->frozen_buffers[i]=infos[i];
                slot->chunk_counts[i]=static_cast<uint32_t>(
                    (input.buffers[i].size+kMaxChunkBytes-1)/kMaxChunkBytes);
            }
            slot->staging_bytes=staging;
            slot->created_us=GetTimeUs();
            slot->expires_at_ms=GetUptimeMs()+input.timeout_ms;
            slot->state=RequestState::Queued;
            MLogDebugF(Vulkan,"[Snapshot] request {} queued: world={} frames={} points={} buffers={} staging={}",
                      static_cast<unsigned long long>(slot->request_id),
                      static_cast<unsigned long long>(input.world_id),
                      input.frame_count,input.point_count,input.buffer_count,
                      static_cast<unsigned long long>(staging));
            return slot->request_id;
        }while(false);

        if(error) *error=fail;
        return 0;
    }

    bool DebugSnapshotQueue::Cancel(uint64_t request_id)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SweepExpiredLocked(state);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || IsTerminal(req->state))
            return false;
        req->cancel_requested=true;
        if(req->state==RequestState::Queued)
        {
            // 尚未起帧：立即终态
            for(uint32_t i=0;i<req->input.frame_count && i<kMaxFrames;++i)
                req->frames[i].closed=true;
            req->state=RequestState::Cancelled;
            req->expires_at_ms=GetUptimeMs()+kResultTTLMs;
            return true;
        }
        // 在途取消：未录制的成员立即取消；已录制/已提交的继续退休，
        // PublishMember 见到 cancel_requested 后不再发布成功。
        for(uint32_t i=0;i<req->member_count;++i)
        {
            Member &member=req->members[i];
            if(member.state==MemberState::Pending || member.state==MemberState::Armed)
                member.state=MemberState::Cancelled;
        }
        FinalizeIfDoneLocked(*req);
        return true;
    }

    bool DebugSnapshotQueue::Release(uint64_t request_id)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || !IsTerminal(req->state))
            return false;
        DeleteRequestFiles(*req);
        *req=SnapshotRequest{};
        return true;
    }

    bool DebugSnapshotQueue::GetState(uint64_t request_id,RequestState &out_state,const char **error)
    {
        if(error) *error=nullptr;
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SweepExpiredLocked(state);
        const SnapshotRequest *req=FindRequest(state,request_id);
        if(!req)
        {
            if(error) *error="unknown_request";
            return false;
        }
        out_state=req->state;
        if(error) *error=req->error;
        return true;
    }

    AnsiString DebugSnapshotQueue::GetStatusJSON(uint64_t request_id)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SweepExpiredLocked(state);
        const SnapshotRequest *req=FindRequest(state,request_id);
        if(!req)
            return "{\"valid\":false,\"error\":\"unknown_request\"}";
        if(req->expired)
        {
            AnsiString json="{\"valid\":false,\"error\":\"capture_expired\",\"request_id\":";
            AppendU64(json,req->request_id);
            json+="}";
            return json;
        }
        AnsiString json="{\"valid\":true,\"schema\":";
        AppendJSONString(json,kSchema);
        json+=",\"request_id\":";                AppendU64(json,req->request_id);
        json+=",\"state\":";                     AppendJSONString(json,RequestStateName(req->state));
        json+=",\"error\":";
        if(req->error) AppendJSONString(json,req->error); else json+="null";
        json+=",\"world_id\":";                  AppendU64(json,req->input.world_id);
        json+=",\"frame_count\":";               AppendU32(json,req->input.frame_count);
        json+=",\"staging_bytes\":";             AppendU64(json,req->staging_bytes);
        json+=",\"client_timed_out\":";          json+=req->client_timed_out?"true":"false";
        json+=",\"cancel_requested\":";          json+=req->cancel_requested?"true":"false";
        json+=",\"expires_at_ms\":";             AppendU64(json,req->expires_at_ms);
        json+=",\"manifest_published\":";        json+=req->manifest_published?"true":"false";
        if(req->manifest_published)
        {
            json+=",\"manifest_path\":";
            AppendJSONString(json,req->manifest_path);
        }
        AppendSelectionsJSON(json,*req);
        json+=",\"member_count\":";              AppendU32(json,req->member_count);
        json+=",\"members\":[";
        for(uint32_t i=0;i<req->member_count;++i)
        {
            if(i) json+=",";
            AppendMemberJSON(json,req->members[i],i);
        }
        json+="]}";
        return json;
    }

    AnsiString DebugSnapshotQueue::GetPointsJSON(uint64_t world_id)
    {
        if(!ULRE_DEBUG_ON(DebugBridge))
            return "{\"valid\":false,\"error\":\"debug_disabled\"}";
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        if(world_id && !WorldRegisteredLocked(state,world_id))
            return "{\"valid\":false,\"error\":\"unknown_world\"}";
        AnsiString json="{\"valid\":true,\"schema\":";
        AppendJSONString(json,kSchema);
        json+=",\"worlds\":[";
        bool first=true;
        for(const WorldEntry &entry:state.worlds)
            if(entry.id)
            {
                if(!first) json+=",";
                first=false;
                AppendU64(json,entry.id);
            }
        json+="],\"points\":[";
        first=true;
        for(const PointEntry &entry:state.points)
        {
            if(!entry.used) continue;
            if(world_id && entry.cap.owner_world && entry.cap.owner_world!=world_id) continue;
            if(!first) json+=",";
            first=false;
            json+="{\"pass\":";
            AppendJSONString(json,entry.cap.pass);
            json+=",\"before_supported\":";
            json+=entry.cap.before_supported?"true":"false";
            json+=",\"after_supported\":";
            json+=entry.cap.after_supported?"true":"false";
            json+=",\"pass_type\":";
            AppendJSONString(json,entry.cap.pass_type==PassType::Compute?"compute":"graphics");
            json+=",\"pass_source\":";
            AppendJSONString(json,entry.cap.pass_source==PassSource::Scheduler?"scheduler":"independent");
            json+=",\"owner_world\":";
            AppendU64(json,entry.cap.owner_world);
            json+="}";
        }
        json+="],\"budgets\":{";
        json+="\"max_frames\":";                 AppendU32(json,kMaxFrames);
        json+=",\"max_points\":";                AppendU32(json,kMaxPoints);
        json+=",\"max_resources\":";             AppendU32(json,kMaxResources);
        json+=",\"max_members\":";               AppendU32(json,kMaxMembers);
        json+=",\"max_in_flight\":";             AppendU32(json,kMaxInFlight);
        json+=",\"max_chunk_bytes\":";           AppendU64(json,kMaxChunkBytes);
        json+=",\"max_request_bytes\":";         AppendU64(json,kMaxRequestBytes);
        json+=",\"max_queue_timeout_ms\":";      AppendU32(json,kMaxQueueTimeoutMs);
        json+=",\"result_ttl_ms\":";             AppendU32(json,kResultTTLMs);
        json+="}}";
        return json;
    }

    // ── 所有者注册 ──────────────────────────────────────────────────────────

    bool DebugSnapshotQueue::RegisterWorld(uint64_t world_id)
    {
        if(!world_id || !ULRE_DEBUG_ON(DebugBridge))
            return false;
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        for(const WorldEntry &entry:state.worlds)
            if(entry.id==world_id)
                return true;
        for(WorldEntry &entry:state.worlds)
            if(!entry.id)
            {
                entry.id=world_id;
                return true;
            }
        MLogWarningF(Vulkan,"[Snapshot] world registry full ({})",kMaxWorlds);
        return false;
    }

    void DebugSnapshotQueue::UnregisterWorld(uint64_t world_id)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        for(WorldEntry &entry:state.worlds)
            if(entry.id==world_id)
                entry.id=0;
        for(PointEntry &entry:state.points)
            if(entry.used && entry.cap.owner_world==world_id)
                entry=PointEntry{};
        for(SnapshotRequest &req:state.requests)
            if(req.request_id && !req.expired && !IsTerminal(req.state)
               && req.input.world_id==world_id)
                FailRequestLocked(req,"unknown_world");
    }

    bool DebugSnapshotQueue::RegisterPoint(const PointCapability &capability)
    {
        if(!ULRE_DEBUG_ON(DebugBridge))
            return false;
        if(!capability.pass[0] || !::memchr(capability.pass,0,sizeof(capability.pass)))
            return false;
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        for(PointEntry &entry:state.points)
            if(entry.used && ::strcmp(entry.cap.pass,capability.pass)==0
               && entry.cap.owner_world==capability.owner_world)
            {
                entry.cap=capability;
                return true;
            }
        for(PointEntry &entry:state.points)
            if(!entry.used)
            {
                entry.used=true;
                entry.cap=capability;
                return true;
            }
        MLogWarningF(Vulkan,"[Snapshot] point capability registry full ({})",kMaxPointCapabilities);
        return false;
    }

    void DebugSnapshotQueue::UnregisterPoints(uint64_t owner_world)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        for(PointEntry &entry:state.points)
            if(entry.used && entry.cap.owner_world==owner_world)
                entry=PointEntry{};
    }

    void DebugSnapshotQueue::OnResourceChanged(uint64_t resource_id)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SweepExpiredLocked(state);
        for(SnapshotRequest &req:state.requests)
        {
            if(!req.request_id || req.expired || IsTerminal(req.state)) continue;
            bool affects=false;
            for(uint32_t i=0;i<req.input.buffer_count;++i)
                if(req.input.buffers[i].resource_id==resource_id)
                { affects=true; break; }
            if(!affects) continue;
            if(req.state==RequestState::Queued)
            {
                FailRequestLocked(req,"resource_generation_changed");
                continue;
            }
            // 已录制的成员保留冻结字节与旧代次身份；未录制的立即失败
            for(uint32_t i=0;i<req.member_count;++i)
            {
                Member &member=req.members[i];
                if(member.id.resource_id==resource_id
                   && (member.state==MemberState::Pending || member.state==MemberState::Armed))
                {
                    member.state=MemberState::Failed;
                    member.error="resource_generation_changed";
                }
            }
            FinalizeIfDoneLocked(req);
        }
    }

    // ── 内部转移入口（渲染线程）─────────────────────────────────────────────

    bool DebugSnapshotQueue::ArmFrame(uint64_t request_id,uint32_t frame_index,const FrameIdentity &identity)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SweepExpiredLocked(state);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || IsTerminal(req->state) || req->cancel_requested)
            return false;
        if(frame_index>=req->input.frame_count)
            return false;
        FrameScope &frame=req->frames[frame_index];
        if(frame.armed || frame.closed)
            return false;
        if(!identity.capture_epoch_id || !identity.world_frame_serial)
        {
            FailRequestLocked(*req,"frame_correlation_unavailable");
            return false;
        }
        frame.armed=true;
        frame.identity=identity;
        AdvanceMilestoneLocked(*req);
        return true;
    }

    bool DebugSnapshotQueue::UpdateFrameIdentity(uint64_t request_id,uint32_t frame_index,const FrameIdentity &identity)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || IsTerminal(req->state) || req->cancel_requested)
            return false;
        if(frame_index>=req->input.frame_count)
            return false;
        FrameScope &frame=req->frames[frame_index];
        if(!frame.armed || frame.closed)
            return false;
        if(!identity.capture_epoch_id || !identity.world_frame_serial)
            return false;
        frame.identity=identity;
        return true;
    }

    int DebugSnapshotQueue::OpenMember(uint64_t request_id,uint32_t frame_index,uint32_t point_index,
                                       uint32_t occurrence_index,uint32_t buffer_index,uint32_t chunk_index,
                                       const MemberRuntime &runtime)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SweepExpiredLocked(state);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || IsTerminal(req->state) || req->cancel_requested)
            return -1;
        if(frame_index>=req->input.frame_count || point_index>=req->input.point_count
           || buffer_index>=req->input.buffer_count)
            return -1;
        const FrameScope &frame=req->frames[frame_index];
        if(!frame.armed || frame.closed)
            return -1;
        if(chunk_index>=req->chunk_counts[buffer_index])
            return -1;
        const PointSelection &point=req->input.points[point_index];
        if(point.occurrence!=kOccurrenceAll && occurrence_index!=point.occurrence)
            return -1;
        if(point.cascade!=kNoFilter && runtime.cascade!=point.cascade)
            return -1;
        if(point.camera_row!=kNoFilter && runtime.camera_row!=point.camera_row)
            return -1;
        for(uint32_t i=0;i<req->member_count;++i)
        {
            const MemberIdentity &id=req->members[i].id;
            if(id.frame_index==frame_index && req->members[i].point_index==point_index
               && id.occurrence_index==occurrence_index && req->members[i].buffer_index==buffer_index
               && id.chunk_index==chunk_index)
                return -1;
        }
        if(req->member_count>=kMaxMembers)
        {
            FailRequestLocked(*req,"budget_exceeded");
            return -1;
        }
        Member &member=req->members[req->member_count];
        member=Member{};
        FillMemberIdentity(*req,member,frame_index,point_index,occurrence_index,
                           buffer_index,chunk_index,&runtime);
        member.state=MemberState::Armed;
        const int index=static_cast<int>(req->member_count);
        ++req->member_count;
        AdvanceMilestoneLocked(*req);
        return index;
    }

    bool DebugSnapshotQueue::RecordMember(uint64_t request_id,uint32_t member_index)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || IsTerminal(req->state) || member_index>=req->member_count)
            return false;
        Member &member=req->members[member_index];
        if(member.state!=MemberState::Armed)
            return false;
        member.state=MemberState::Recorded;
        AdvanceMilestoneLocked(*req);
        return true;
    }

    bool DebugSnapshotQueue::SubmitMember(uint64_t request_id,uint32_t member_index,const SubmitEvidence &evidence)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || IsTerminal(req->state) || member_index>=req->member_count)
            return false;
        Member &member=req->members[member_index];
        if(member.state!=MemberState::Recorded)
            return false;
        // 提交成功后才绑定真实提交证据；completion_serial 允许 0（fence 环形下标）
        if(!evidence.cmd_token || !evidence.queue_token || !evidence.submission_serial)
            return false;
        member.id.cmd_token=evidence.cmd_token;
        member.id.queue_token=evidence.queue_token;
        member.id.submission_serial=evidence.submission_serial;
        member.id.completion_serial=evidence.completion_serial;
        member.state=MemberState::Submitted;
        AdvanceMilestoneLocked(*req);
        return true;
    }

    bool DebugSnapshotQueue::CompleteMember(uint64_t request_id,uint32_t member_index)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || IsTerminal(req->state) || member_index>=req->member_count)
            return false;
        Member &member=req->members[member_index];
        if(member.state!=MemberState::Submitted)
            return false;
        member.state=MemberState::GpuComplete;
        AdvanceMilestoneLocked(*req);
        return true;
    }

    bool DebugSnapshotQueue::PublishMember(uint64_t request_id,uint32_t member_index,
                                           const void *data,uint64_t bytes,bool *out_file_published)
    {
        if(out_file_published) *out_file_published=false;
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SweepExpiredLocked(state);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || IsTerminal(req->state) || member_index>=req->member_count)
            return false;
        Member &member=req->members[member_index];
        if(member.state!=MemberState::GpuComplete)
            return false;
        if(req->cancel_requested)
        {
            // 取消后不再发布成功；GPU 引用已在此刻真实退休
            member.state=MemberState::Cancelled;
            FinalizeIfDoneLocked(*req);
            return true;
        }
        const char *write_error=nullptr;
        do
        {
            if(!data || bytes!=member.id.size)
            { write_error="write_failed"; break; }
            if(!filesystem::MakePath(OS_TEXT(".ulre-captures")))
            { write_error="write_failed"; break; }
            char name[kFileNameCap],tmp[kPathCap],final_path[kPathCap];
            ::snprintf(name,sizeof(name),"snapshot_%llu_%llu_m%u.raw",
                       static_cast<unsigned long long>(req->request_id),
                       static_cast<unsigned long long>(req->created_us),member_index);
            ::snprintf(tmp,sizeof(tmp),".ulre-captures%c%s_tmp",HGL_DIRECTORY_SEPARATOR,name);
            ::snprintf(final_path,sizeof(final_path),".ulre-captures%c%s",HGL_DIRECTORY_SEPARATOR,name);
            if(filesystem::FileExist(ToOSString(final_path)) || filesystem::FileExist(ToOSString(tmp)))
            { write_error="write_failed"; break; }
            bool created=false;
            if(!WriteNewFile(tmp,data,bytes,created))
            {
                if(created) filesystem::FileDelete(ToOSString(tmp));
                write_error="write_failed";
                break;
            }
            if(!filesystem::FileRename(ToOSString(final_path),ToOSString(tmp)))
            {
                filesystem::FileDelete(ToOSString(tmp));
                write_error="write_failed";
                break;
            }
            ::memcpy(member.file_name,name,sizeof(name));
            member.byte_count=bytes;
            member.state=MemberState::Published;
            AdvanceMilestoneLocked(*req);
            FinalizeIfDoneLocked(*req);
            if(out_file_published) *out_file_published=true;
            return true;
        }while(false);

        member.state=MemberState::Failed;
        member.error=write_error;
        FinalizeIfDoneLocked(*req);
        return false;
    }

    bool DebugSnapshotQueue::FailMember(uint64_t request_id,uint32_t member_index,const char *error)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || IsTerminal(req->state) || member_index>=req->member_count)
            return false;
        Member &member=req->members[member_index];
        if(IsMemberTerminal(member.state))
            return false;
        member.state=MemberState::Failed;
        member.error=error?error:"unknown";
        FinalizeIfDoneLocked(*req);
        return true;
    }

    bool DebugSnapshotQueue::CloseFrame(uint64_t request_id,uint32_t frame_index)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SweepExpiredLocked(state);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || IsTerminal(req->state) || frame_index>=req->input.frame_count)
            return false;
        FrameScope &frame=req->frames[frame_index];
        if(frame.closed)
            return false;
        if(!frame.armed)
        {
            // 取消后允许直接关闭未起帧的剩余作用域
            if(!req->cancel_requested)
                return false;
            frame.closed=true;
            FinalizeIfDoneLocked(*req);
            return true;
        }
        for(uint32_t p=0;p<req->input.point_count;++p)
        {
            bool any=false;
            for(uint32_t i=0;i<req->member_count;++i)
                if(req->members[i].id.frame_index==frame_index && req->members[i].point_index==p)
                { any=true; break; }
            if(!any)
                SynthesizeMissingLocked(*req,frame_index,p);
            if(IsTerminal(req->state))
                return false;
        }
        frame.closed=true;
        FinalizeIfDoneLocked(*req);
        return true;
    }

    bool DebugSnapshotQueue::AbortFrame(uint64_t request_id,uint32_t frame_index,const char *error)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || IsTerminal(req->state) || frame_index>=req->input.frame_count)
            return false;
        FrameScope &frame=req->frames[frame_index];
        if(frame.closed)
            return false;
        if(!frame.armed)
        {
            // 未起帧的帧没有可冻结身份：与 CloseFrame 一致，仅取消路径允许直接关闭，
            // 否则拒绝，避免零成员帧被静默关闭后误结算。
            if(!req->cancel_requested)
                return false;
            frame.closed=true;
            FinalizeIfDoneLocked(*req);
            return true;
        }
        for(uint32_t i=0;i<req->member_count;++i)
        {
            Member &member=req->members[i];
            if(member.id.frame_index==frame_index && !IsMemberTerminal(member.state))
            {
                // 已提交/已完成的成员按自身完成事实处理（继续走完成→发布/退休），
                // 帧中止不得冒充其失败；只作废尚未提交的成员。
                if(member.state==MemberState::Submitted || member.state==MemberState::GpuComplete)
                    continue;
                member.state=MemberState::Failed;
                member.error=error?error:"record_aborted";
            }
        }
        // 与 CloseFrame 同一合同：中止前未开任何成员的点必须合成显式 Missing（pass_not_executed），
        // 否则零成员帧静默消失，多帧请求可能被误判 Succeeded。
        for(uint32_t p=0;p<req->input.point_count;++p)
        {
            bool any=false;
            for(uint32_t i=0;i<req->member_count;++i)
                if(req->members[i].id.frame_index==frame_index && req->members[i].point_index==p)
                { any=true; break; }
            if(!any)
                SynthesizeMissingLocked(*req,frame_index,p);
            if(IsTerminal(req->state))
                return false;
        }
        frame.closed=true;
        FinalizeIfDoneLocked(*req);
        return true;
    }

    // ── 执行器查询入口（渲染线程）──────────────────────────────────────────

    uint32_t DebugSnapshotQueue::CollectActiveRequests(ActiveRequest *out,uint32_t max_count)
    {
        if(!out || !max_count)
            return 0;
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SweepExpiredLocked(state);
        uint32_t count=0;
        for(const SnapshotRequest &req:state.requests)
        {
            if(!req.request_id || req.expired || IsTerminal(req.state) || req.cancel_requested)
                continue;
            uint32_t frame_index=UINT32_MAX;
            for(uint32_t f=0;f<req.input.frame_count;++f)
                if(!req.frames[f].armed && !req.frames[f].closed)
                { frame_index=f; break; }
            if(frame_index==UINT32_MAX)
                continue;
            out[count].request_id=req.request_id;
            out[count].world_id=req.input.world_id;
            out[count].frame_index=frame_index;
            out[count].point_count=req.input.point_count;
            out[count].buffer_count=req.input.buffer_count;
            if(++count>=max_count)
                break;
        }
        return count;
    }

    bool DebugSnapshotQueue::GetPointSelection(uint64_t request_id,uint32_t point_index,PointSelection &out)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        const SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || point_index>=req->input.point_count)
            return false;
        out=req->input.points[point_index];
        return true;
    }

    bool DebugSnapshotQueue::GetFrozenBuffer(uint64_t request_id,uint32_t buffer_index,
                                             uint64_t &resource_id,uint64_t &generation,
                                             uint64_t &offset,uint64_t &size,uint32_t &chunk_count)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        const SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || buffer_index>=req->input.buffer_count)
            return false;
        const BufferSelection &sel=req->input.buffers[buffer_index];
        resource_id=sel.resource_id;
        generation=sel.generation;
        offset=sel.offset;
        size=sel.size;
        chunk_count=req->chunk_counts[buffer_index];
        return true;
    }

    void DebugSnapshotQueue::ForceExpireForTest(uint64_t request_id)
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        SnapshotRequest *req=FindRequest(state,request_id);
        if(!req || req->expired || !IsTerminal(req->state))
            return;
        DeleteRequestFiles(*req);
        req->expired=true;
        req->error="capture_expired";
    }

    void DebugSnapshotQueue::Reset()
    {
        SnapshotState &state=State();
        hgl::MutexLock lock(&state.lock);
        for(SnapshotRequest &req:state.requests)
        {
            if(req.request_id)
                DeleteRequestFiles(req);
            req=SnapshotRequest{};
        }
        for(WorldEntry &entry:state.worlds)
            entry=WorldEntry{};
        for(PointEntry &entry:state.points)
            entry=PointEntry{};
        state.next_request=1;
    }
}//namespace hgl::render::vulkan
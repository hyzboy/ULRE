// 批次 D 单测：多附件（MRT）同帧捕获组的合同。
//
// 只覆盖 CPU 侧逻辑：逐附件能力登记、目标代次、请求校验矩阵、字节预算、在途组背压、
// 重建失效、帧身份冻结、取消/释放与 JSON 契约。
// 任何进入 Process()/读回的路径都需要真实设备，本测试刻意不触碰（见 plan 的设备无关约束）。
#include<hgl/vk/DebugCaptureQueue.h>
#include<hgl/log/Log.h>
#include<cstring>
#include<cstdint>
using namespace hgl::graph;
using namespace hgl::vk;

namespace
{
    using Queue=hgl::vk::DebugCaptureQueue;
    using Attachment=Queue::Attachment;
    using State=Queue::State;
    using Source=Queue::Source;

    // 附件身份只需要「可比较的句柄值」，测试里不对它做任何 GPU 解引用。
    VkImage FakeImage(uintptr_t id)
    {
        return reinterpret_cast<VkImage>(id?id:1);
    }

    Queue::AttachmentInfo ColorAttachment(uintptr_t identity,VkFormat format,
                                          uint32_t width,uint32_t height,
                                          bool transfer_src=true)
    {
        Queue::AttachmentInfo info{};
        info.declared=true;
        info.registered=true;
        info.transfer_src=transfer_src;
        info.format_supported=Queue::SupportsFormat(format,Attachment::Color);
        info.image=FakeImage(identity);
        info.image_serial=0;
        info.format=format;
        info.width=width;
        info.height=height;
        info.row_pitch=uint64_t(width)*Queue::FormatPixelSize(format,true);
        info.aspect=VK_IMAGE_ASPECT_COLOR_BIT;
        info.unavailable_reason=nullptr;
        if(!info.transfer_src) info.unavailable_reason="transfer_src_unavailable";
        else if(!info.format_supported) info.unavailable_reason="readback_unsupported";
        return info;
    }

    Queue::AttachmentInfo DepthAttachment(uintptr_t identity,VkFormat format,
                                          uint32_t width,uint32_t height)
    {
        Queue::AttachmentInfo info{};
        info.declared=true;
        info.registered=true;
        info.transfer_src=true;
        info.format_supported=Queue::SupportsFormat(format,Attachment::Depth);
        info.image=FakeImage(identity);
        info.format=format;
        info.width=width;
        info.height=height;
        info.row_pitch=uint64_t(width)*Queue::FormatPixelSize(format,false);
        info.aspect=VK_IMAGE_ASPECT_DEPTH_BIT;
        info.unavailable_reason=info.format_supported?nullptr:"readback_unsupported";
        return info;
    }

    // 一个 3 颜色 + 深度的常规 MRT 目标
    uint64_t MakeMRTTarget(const char *name,Queue::AttachmentInfo *colors_out=nullptr,
                           Queue::AttachmentInfo *depth_out=nullptr)
    {
        const uint64_t id=Queue::RegisterTarget(false,false,Source::Offscreen,nullptr,name);
        Queue::AttachmentInfo colors[Queue::kMaxColorAttachments]{};
        colors[0]=ColorAttachment(0x1000,VK_FORMAT_R8G8B8A8_UNORM,64,64);
        colors[1]=ColorAttachment(0x2000,VK_FORMAT_B8G8R8A8_UNORM,64,64);
        colors[2]=ColorAttachment(0x3000,VK_FORMAT_R32G32B32A32_SFLOAT,32,16);
        const Queue::AttachmentInfo depth=DepthAttachment(0x4000,VK_FORMAT_D32_SFLOAT,64,64);
        Queue::SetAttachments(id,colors,3,&depth);
        if(colors_out) for(uint32_t i=0;i<Queue::kMaxColorAttachments;++i) colors_out[i]=colors[i];
        if(depth_out) *depth_out=depth;
        return id;
    }

    bool Has(const hgl::AnsiString &json,const char *needle)
    {
        return ::strstr(json.c_str(),needle)!=nullptr;
    }

    /// 结束一个仍在排队的事务：先取消再释放，槽位才可复用
    void Finish(uint64_t request_id)
    {
        if(!request_id) return;
        Queue::Cancel(request_id);
        Queue::Release(request_id);
    }

    void ReleaseAll()
    {
        // 队列是进程级单例：每个场景结束后把已结束的事务清干净，避免相互污染预算。
        Queue::ResetAllTargets();
    }
}

int main()
{
    ReleaseAll();

    // ── 1. 逐附件能力登记：事实来自附件本身，数量不再是判据 ──────────────────
    Queue::AttachmentInfo colors[Queue::kMaxColorAttachments]{};
    Queue::AttachmentInfo depth{};
    const uint64_t mrt=MakeMRTTarget("mrt",colors,&depth);
    if(!mrt)
    {
        GLogError(u8"RegisterTarget/SetAttachments failed");
        return 1;
    }
    if(Queue::GetTargetGeneration(mrt)==0)
    {
        GLogError(u8"target generation missing");
        return 1;
    }
    {
        Queue::AttachmentInfo probe{};
        if(!Queue::GetAttachmentInfo(mrt,0,probe) || !probe.registered || !probe.transfer_src
           || !probe.format_supported || probe.width!=64 || probe.height!=64 || probe.row_pitch!=256)
        {
            GLogError(u8"color attachment 0 capability mismatch");
            return 2;
        }
        if(!Queue::GetAttachmentInfo(mrt,2,probe) || probe.width!=32 || probe.height!=16
           || probe.format!=VK_FORMAT_R32G32B32A32_SFLOAT || probe.row_pitch!=32*16
           || !probe.registered || !probe.transfer_src || !probe.format_supported
           || probe.aspect!=VK_IMAGE_ASPECT_COLOR_BIT)
        {
            GLogError(u8"color attachment 2 capability mismatch");
            return 2;
        }
        // 深度固定在下标 kMaxColorAttachments
        if(!Queue::GetAttachmentInfo(mrt,Queue::kMaxColorAttachments,probe)
           || probe.format!=VK_FORMAT_D32_SFLOAT || probe.width!=64 || probe.height!=64
           || probe.aspect!=VK_IMAGE_ASPECT_DEPTH_BIT || !probe.format_supported)
        {
            GLogError(u8"depth attachment capability mismatch");
            return 2;
        }
        // 未声明的槽位必须报「未注册」，且不得越界
        Queue::AttachmentInfo empty{};
        if(Queue::GetAttachmentInfo(mrt,5,empty) || empty.registered)
        {
            GLogError(u8"undeclared slot reported as registered");
            return 2;
        }
        if(Queue::GetAttachmentInfo(mrt,Queue::kMaxColorAttachments+1,empty))
        {
            GLogError(u8"out of range slot accepted");
            return 2;
        }
    }

    // ── 2. GetTargetsJSON 的逐附件字段（Bridge/MCP 的可见面）─────────────────
    {
        const hgl::AnsiString json=Queue::GetTargetsJSON();
        if(!Has(json,"\"generation\":") || !Has(json,"attachment_details")
           || !Has(json,"\"color_attachment_count\":3"))
        {
            GLogError(u8"targets json lacks per-attachment audit fields");
            return 3;
        }
    }

    // ── 3. 捕获组请求：成员清单与身份 ───────────────────────────────────────
    {
        const uint32_t indices[3]={2,0,1};
        const char *error=nullptr;
        const uint64_t id=Queue::RequestGroup(mrt,indices,3,true,&error);
        if(!id || error)
        {
            GLogError(u8"group request rejected: %s",error?error:"?");
            return 4;
        }
        Queue::GroupResult group{};
        if(!Queue::GetGroupResult(id,group))
        {
            GLogError(u8"group result missing");
            return 4;
        }
        if(group.state!=State::Queued || group.member_count!=4 || group.request_id!=id
           || group.target_id!=mrt)
        {
            GLogError(u8"group result identity mismatch");
            return 4;
        }
        // 成员顺序 = 请求顺序（2,0,1）+ 深度收尾，不重排
        if(group.members[0].index!=2 || group.members[0].attachment!=Attachment::Color
           || group.members[1].index!=0 || group.members[2].index!=1
           || group.members[3].attachment!=Attachment::Depth || group.members[3].index!=0)
        {
            GLogError(u8"group member list mismatch");
            return 4;
        }
        if(!Queue::Cancel(id))
        {
            GLogError(u8"group cancel failed");
            return 4;
        }
        if(!Queue::GetGroupResult(id,group) || group.state!=State::Cancelled
           || !group.error || ::strcmp(group.error,"cancelled_by_client")!=0)
        {
            GLogError(u8"group cancel state mismatch");
            return 4;
        }
        const hgl::AnsiString json=Queue::GetGroupJSON(id);
        if(!Has(json,Queue::kGroupSchema) || !Has(json,"\"state\":\"cancelled\"")
           || !Has(json,"\"member_count\":4"))
        {
            GLogError(u8"group json contract mismatch");
            return 4;
        }
        // 非组请求不应被当作组
        if(Queue::GetGroupResult(0xFFFFFFFFu,group))
        {
            GLogError(u8"unknown request reported as group");
            return 4;
        }
        if(!Has(Queue::GetGroupJSON(0xFFFFFFFFu),"unknown_group"))
        {
            GLogError(u8"unknown group json mismatch");
            return 4;
        }
        if(!Queue::Release(id))
        {
            GLogError(u8"group release failed");
            return 4;
        }
        if(Queue::GetGroupResult(id,group))
        {
            GLogError(u8"released group still visible");
            return 4;
        }
    }

    // ── 4. 请求期校验矩阵：每种拒绝都给稳定原因串，且不留半成品事务 ──────────
    {
        struct Case
        {
            const char *name;
            uint32_t count;
            uint32_t indices[Queue::kMaxGroupMembers];
            bool depth;
            const char *expect;
        };
        const Case cases[]=
        {
            {"empty",0,{0,0,0,0,0,0,0,0,0},false,"empty_group"},
            {"duplicate",2,{1,1,0,0,0,0,0,0,0},false,"duplicate_attachment"},
            {"out_of_range",1,{3,0,0,0,0,0,0,0,0},false,"attachment_out_of_range"},
            {"null_list_with_count",0,{0,0,0,0,0,0,0,0,0},false,"invalid_attachment_list"},
        };
        for(const Case &entry:cases)
        {
            const char *error=nullptr;
            uint64_t id=0;
            if(::strcmp(entry.name,"null_list_with_count")==0)
                id=Queue::RequestGroup(mrt,nullptr,1,true,&error);
            else
                id=Queue::RequestGroup(mrt,entry.indices,entry.count,entry.depth,&error);
            if(id || !error || ::strcmp(error,entry.expect)!=0)
            {
                GLogError(u8"group validation case %s: id=%llu error=%s",
                          entry.name,static_cast<unsigned long long>(id),error?error:"(null)");
                return 5;
            }
        }
        {
            // 颜色槽数量本身越界（>kMaxColorAttachments）
            uint32_t indices[Queue::kMaxColorAttachments+1]={0,1,2,3,4,5,6,7,8};
            const char *error=nullptr;
            if(Queue::RequestGroup(mrt,indices,Queue::kMaxColorAttachments+1,false,&error)
               || !error || ::strcmp(error,"too_many_attachments")!=0)
            {
                GLogError(u8"too_many_attachments not reported");
                return 5;
            }
        }
        {
            // 未声明逐附件能力的目标：不能推断出任何可用性
            const uint64_t bare=Queue::RegisterTarget(false,false,Source::Offscreen,nullptr,"bare");
            const uint32_t indices[1]={0};
            const char *error=nullptr;
            if(Queue::RequestGroup(bare,indices,1,true,&error)
               || !error || ::strcmp(error,"attachment_capability_undeclared")!=0)
            {
                GLogError(u8"undeclared capability not reported");
                return 5;
            }
            // 未知目标
            error=nullptr;
            if(Queue::RequestGroup(0xFFFFu,indices,1,false,&error)
               || !error || ::strcmp(error,"unknown_target")!=0)
            {
                GLogError(u8"unknown_target not reported");
                return 5;
            }
            // 非法超时
            error=nullptr;
            if(Queue::RequestGroup(mrt,indices,1,false,&error,0)
               || !error || ::strcmp(error,"invalid_timeout")!=0)
            {
                GLogError(u8"invalid_timeout not reported");
                return 5;
            }
            Queue::UnregisterTarget(bare);
        }
        {
            // 单附件请求沿用同一套逐附件真值：槽 0 不可搬运即拒绝
            Queue::AttachmentInfo list[Queue::kMaxColorAttachments]{};
            list[0]=ColorAttachment(0x5000,VK_FORMAT_R8G8B8A8_UNORM,32,32,false);
            list[1]=ColorAttachment(0x6000,VK_FORMAT_R8G8B8A8_UNORM,32,32);
            const uint64_t partial=Queue::RegisterTarget(false,false,Source::Offscreen,nullptr,"partial");
            Queue::SetAttachments(partial,list,2,nullptr);
            const char *error=nullptr;
            if(Queue::Request(partial,Attachment::Color,&error)
               || !error || ::strcmp(error,"transfer_src_unavailable")!=0)
            {
                GLogError(u8"legacy single request ignored per-attachment truth: %s",
                          error?error:"(null)");
                return 5;
            }
            // 但组请求可以只抓槽 1
            const uint32_t index=1;
            error=nullptr;
            const uint64_t id=Queue::RequestGroup(partial,&index,1,false,&error);
            if(!id || error)
            {
                GLogError(u8"group request on non-zero slot rejected: %s",error?error:"(null)");
                return 5;
            }
            Finish(id);
            Queue::UnregisterTarget(partial);
        }
    }

    // ── 5. 字节预算：单项与累计都要在请求期拒绝，不能把风险留到 GPU 侧 ────────
    {
        Queue::AttachmentInfo list[Queue::kMaxColorAttachments]{};
        list[0]=ColorAttachment(0x7000,VK_FORMAT_R8G8B8A8_UNORM,32768,32768);
        const uint64_t huge=Queue::RegisterTarget(false,false,Source::Offscreen,nullptr,"huge");
        Queue::SetAttachments(huge,list,1,nullptr);
        const uint32_t index=0;
        const char *error=nullptr;
        if(Queue::RequestGroup(huge,&index,1,false,&error)
           || !error || ::strcmp(error,"capture_size_limit")!=0)
        {
            GLogError(u8"single attachment size budget not enforced: %s",error?error:"(null)");
            return 6;
        }
        // 每项 144MiB：单项合法，两项累计超 256MiB 预算
        Queue::AttachmentInfo pair[Queue::kMaxColorAttachments]{};
        pair[0]=ColorAttachment(0x8000,VK_FORMAT_R32G32B32A32_SFLOAT,4096,2304);
        pair[1]=ColorAttachment(0x9000,VK_FORMAT_R32G32B32A32_SFLOAT,4096,2304);
        const uint64_t wide=Queue::RegisterTarget(false,false,Source::Offscreen,nullptr,"wide");
        Queue::SetAttachments(wide,pair,2,nullptr);
        const uint32_t both[2]={0,1};
        error=nullptr;
        if(Queue::RequestGroup(wide,both,2,false,&error)
           || !error || ::strcmp(error,"capture_size_limit")!=0)
        {
            GLogError(u8"cumulative group budget not enforced: %s",error?error:"(null)");
            return 6;
        }
        uint32_t one[1]={0};
        error=nullptr;
        const uint64_t id=Queue::RequestGroup(wide,one,1,false,&error);
        if(!id || error)
        {
            GLogError(u8"single 144MiB attachment should pass budget");
            return 6;
        }
        Finish(id);
        Queue::UnregisterTarget(huge);
        Queue::UnregisterTarget(wide);
    }

    // ── 6. 在途组背压：同时排队的组数有上限 ─────────────────────────────────
    {
        const uint64_t id=MakeMRTTarget("budget");
        uint64_t held[Queue::kMaxQueuedGroups]={};
        for(uint32_t i=0;i<Queue::kMaxQueuedGroups;++i)
        {
            const uint32_t indices[1]={0};
            const char *error=nullptr;
            held[i]=Queue::RequestGroup(id,indices,1,false,&error);
            if(!held[i] || error)
            {
                GLogError(u8"group %u should be accepted: %s",i,error?error:"(null)");
                return 7;
            }
        }
        const uint32_t indices[1]={0};
        const char *error=nullptr;
        const uint64_t extra=Queue::RequestGroup(id,indices,1,false,&error);
        if(extra || !error || ::strcmp(error,"group_budget_exceeded")!=0)
        {
            GLogError(u8"group in-flight budget not enforced (extra=%llu,error=%s)",
                      static_cast<unsigned long long>(extra),error?error:"(null)");
            return 7;
        }
        if(!Queue::Cancel(held[0]) || !Queue::Release(held[0]))
        {
            GLogError(u8"freeing a group slot failed");
            return 7;
        }
        error=nullptr;
        const uint64_t after=Queue::RequestGroup(id,indices,1,false,&error);
        if(!after || error)
        {
            GLogError(u8"released group slot not reusable: %s",error?error:"(null)");
            return 7;
        }
        for(uint64_t rid:held) if(rid) { Queue::Cancel(rid); Queue::Release(rid); }
        Queue::Cancel(after);
        Queue::Release(after);
        Queue::UnregisterTarget(id);
    }

    // ── 7. 请求槽位耗尽 ─────────────────────────────────────────────────────
    {
        ReleaseAll();
        const uint64_t id=MakeMRTTarget("full");
        uint64_t held[64]={};
        uint32_t count=0;
        const char *error=nullptr;
        while(count<64)
        {
            error=nullptr;
            held[count]=Queue::Request(id,Attachment::Color,&error);
            if(!held[count]) break;
            ++count;
        }
        // 队列容量是硬上限：填满后必须给出稳定原因，而不是静默失败或无界增长
        if(!count || count>=64 || !error || ::strcmp(error,"queue_full")!=0)
        {
            GLogError(u8"queue exhaustion not reported as queue_full (count=%u,error=%s)",
                      count,error?error:"(null)");
            return 8;
        }
        const uint32_t indices[1]={0};
        error=nullptr;
        if(Queue::RequestGroup(id,indices,1,false,&error) || !error
           || ::strcmp(error,"queue_full")!=0)
        {
            GLogError(u8"group request ignored a full queue: %s",error?error:"(null)");
            return 81;
        }
        for(uint64_t rid:held) if(rid) { Queue::Cancel(rid); Queue::Release(rid); }
        error=nullptr;
        if(!Queue::RequestGroup(id,indices,1,false,&error) || error)
        {
            GLogError(u8"released slots not reusable: %s",error?error:"(null)");
            return 8;
        }
        Queue::UnregisterTarget(id);
        ReleaseAll();
    }

    // ── 8. 附件重建：代次自增 + 排队中的组以 target_rebuilt 失败 ─────────────
    {
        ReleaseAll();
        const uint64_t id=MakeMRTTarget("rebuild");
        const uint64_t before=Queue::GetTargetGeneration(id);
        const uint32_t indices[2]={1,2};
        const char *error=nullptr;
        const uint64_t group_id=Queue::RequestGroup(id,indices,2,true,&error);
        if(!group_id || error)
        {
            GLogError(u8"pre-rebuild group request failed");
            return 9;
        }
        // 仅改格式/尺寸之外的镜像身份：等价于 RT 重建
        Queue::AttachmentInfo colors[Queue::kMaxColorAttachments]{};
        colors[0]=ColorAttachment(0x1000,VK_FORMAT_R8G8B8A8_UNORM,64,64);
        colors[1]=ColorAttachment(0x2222,VK_FORMAT_B8G8R8A8_UNORM,64,64);
        colors[2]=ColorAttachment(0x3000,VK_FORMAT_R32G32B32A32_SFLOAT,32,16);
        const Queue::AttachmentInfo depth=DepthAttachment(0x4000,VK_FORMAT_D32_SFLOAT,64,64);
        Queue::SetAttachments(id,colors,3,&depth);
        const uint64_t after=Queue::GetTargetGeneration(id);
        if(after==before)
        {
            GLogError(u8"target generation did not advance on rebuild");
            return 9;
        }
        Queue::Result result{};
        if(!Queue::GetResult(group_id,result) || result.state!=State::Failed
           || !result.error || ::strcmp(result.error,"target_rebuilt")!=0)
        {
            GLogError(u8"queued group not failed on rebuild");
            return 9;
        }
        Queue::GroupResult group{};
        if(!Queue::GetGroupResult(group_id,group) || group.state!=State::Failed
           || !group.error || ::strcmp(group.error,"target_rebuilt")!=0)
        {
            GLogError(u8"group result not failed on rebuild");
            return 9;
        }
        // 相同身份重复登记不应误报重建
        const uint64_t steady=Queue::GetTargetGeneration(id);
        Queue::SetAttachments(id,colors,3,&depth);
        if(Queue::GetTargetGeneration(id)!=steady)
        {
            GLogError(u8"generation bumped without any identity change");
            return 9;
        }
        // 附件被移除同样算重建
        Queue::SetAttachments(id,colors,2,&depth);
        if(Queue::GetTargetGeneration(id)==steady)
        {
            GLogError(u8"dropping an attachment did not count as rebuild");
            return 9;
        }
        Queue::Release(group_id);
        Queue::UnregisterTarget(id);
    }

    // ── 8b. 多帧槽轮转：附件身份变化但目标未重建，不得失败排队请求或推进代次 ──
    {
        ReleaseAll();
        const uint64_t id=MakeMRTTarget("frame_slots");
        const uint64_t before=Queue::GetTargetGeneration(id);
        const uint32_t indices[2]={0,1};
        const char *error=nullptr;
        const uint64_t group_id=Queue::RequestGroup(id,indices,2,false,&error);
        if(!group_id || error)
        {
            GLogError(u8"pre-frame-update group request failed");
            return 9;
        }
        Queue::AttachmentInfo colors[Queue::kMaxColorAttachments]{};
        colors[0]=ColorAttachment(0x1000,VK_FORMAT_R8G8B8A8_UNORM,64,64);
        colors[1]=ColorAttachment(0x2222,VK_FORMAT_B8G8R8A8_UNORM,64,64);
        colors[2]=ColorAttachment(0x3000,VK_FORMAT_R32G32B32A32_SFLOAT,32,16);
        const Queue::AttachmentInfo depth=DepthAttachment(0x4000,VK_FORMAT_D32_SFLOAT,64,64);
        Queue::UpdateFrameAttachments(id,colors,3,&depth);
        if(Queue::GetTargetGeneration(id)!=before)
        {
            GLogError(u8"frame slot rotation must not advance target generation");
            return 9;
        }
        Queue::AttachmentInfo probe{};
        if(!Queue::GetAttachmentInfo(id,1,probe) || probe.image!=FakeImage(0x2222))
        {
            GLogError(u8"frame slot rotation did not refresh current attachment identity");
            return 9;
        }
        Queue::Result result{};
        if(!Queue::GetResult(group_id,result) || result.state!=State::Queued
           || (result.error && ::strcmp(result.error,"target_rebuilt")==0))
        {
            GLogError(u8"frame slot rotation must keep queued capture request alive");
            return 9;
        }
        Finish(group_id);
        Queue::UnregisterTarget(id);
    }

    // ── 9. 帧身份冻结与提交序号（两世界交错不串帧）──────────────────────────
    {
        ReleaseAll();
        const uint64_t id=MakeMRTTarget("source");
        Queue::SetFrameSource(7777,4242);
        Queue::BeginFrame(id,100);
        Queue::SetFrameSource(8888,9999);       // 另一世界的帧边界不得改写已冻结的身份
        const uint32_t indices[1]={0};
        const char *error=nullptr;
        const uint64_t group_id=Queue::RequestGroup(id,indices,1,true,&error);
        if(!group_id || error)
        {
            GLogError(u8"group request during frame failed: %s",error?error:"(null)");
            return 10;
        }
        Queue::Result result{};
        if(!Queue::GetResult(group_id,result) || result.source_world_id!=7777
           || result.source_frame_serial!=4242)
        {
            GLogError(u8"frame source leaked across worlds: world=%llu serial=%llu",
                      static_cast<unsigned long long>(result.source_world_id),
                      static_cast<unsigned long long>(result.source_frame_serial));
            return 10;
        }
        const uint64_t first_submit=result.submission_serial;
        Queue::BeginFrame(id,101);
        Queue::BeginFrame(id,102);
        error=nullptr;
        const uint64_t next=Queue::RequestGroup(id,indices,1,false,&error);
        Queue::Result later{};
        if(!next || !Queue::GetResult(next,later) || later.submission_serial!=first_submit+2)
        {
            GLogError(u8"submission serial did not follow frame commits");
            return 10;
        }
        Queue::GroupResult group{};
        if(!Queue::GetGroupResult(next,group) || group.source_world_id!=later.source_world_id
           || group.source_frame_serial!=later.source_frame_serial
           || group.submission_serial!=first_submit+2)
        {
            GLogError(u8"group identity does not mirror the request identity");
            return 10;
        }
        // 下一次帧边界才重新取章：组身份跟着新的帧事务走，不会回退到旧世界
        if(later.source_world_id!=8888 || later.source_frame_serial!=9999)
        {
            GLogError(u8"frame source not re-stamped at the next commit");
            return 10;
        }
        const hgl::AnsiString result_json=Queue::GetResultJSON(next);
        if(!::strstr(result_json.c_str(),"\"submission_serial\":")
           || !::strstr(result_json.c_str(),"\"group\":{\"schema\":\"ulre.capture_group.v1\""))
        {
            GLogError(u8"result json lacks group linkage");
            return 10;
        }
        Queue::Release(group_id);
        Queue::Release(next);
        Queue::UnregisterTarget(id);
    }

    // ── 10. 目标注销：排队中的组以 target_destroyed 结束，槽位可回收 ─────────
    {
        ReleaseAll();
        const uint64_t id=MakeMRTTarget("destroy");
        const uint32_t indices[2]={0,2};
        const char *error=nullptr;
        const uint64_t group_id=Queue::RequestGroup(id,indices,2,false,&error);
        if(!group_id || error)
        {
            GLogError(u8"group request before unregister failed");
            return 11;
        }
        Queue::UnregisterTarget(id);
        Queue::Result result{};
        Queue::GroupResult group{};
        if(!Queue::GetResult(group_id,result) || result.state!=State::Cancelled
           || !result.error || ::strcmp(result.error,"target_destroyed")!=0)
        {
            GLogError(u8"queued group not cancelled on unregister");
            return 11;
        }
        if(!Queue::GetGroupResult(group_id,group) || group.state!=State::Cancelled)
        {
            GLogError(u8"group state not cancelled on unregister");
            return 11;
        }
        if(!Queue::Release(group_id))
        {
            GLogError(u8"cannot release group after unregister");
            return 11;
        }
        if(Queue::GetTargetGeneration(id)!=0)
        {
            GLogError(u8"unregistered target still has a generation");
            return 11;
        }
    }

    // ── 11. 注册表容量：耗尽时优雅降级，释放槽位后立即可复用 ───────────────
    // 渲染目标与 Buffer 共用同一张注册表；容量必须容纳示例的真实调试面
    // （离屏目标 + swapchain + 十来个 cull/HZB/诊断缓冲），否则启动阶段就会耗尽，
    // 缓冲捕获整体不可用，且逐次注册失败会把日志刷屏。
    {
        ReleaseAll();
        uint64_t ids[256]{};
        uint32_t filled=0;
        for(;filled<256;++filled)
        {
            const uint64_t id=Queue::RegisterTarget(false,false,Source::Buffer,nullptr,"capacity_probe");
            if(!id) break;
            ids[filled]=id;
        }
        if(filled<32)
        {
            GLogError(u8"capture registry only offers %u free slots (need >=32 for a real example)",filled);
            return 12;
        }
        if(filled>=256)
        {
            GLogError(u8"capture registry never filled after 256 registrations");
            return 12;
        }
        Queue::UnregisterTarget(ids[0]);
        const uint64_t reused=Queue::RegisterTarget(false,false,Source::Buffer,nullptr,"capacity_reused");
        if(!reused)
        {
            GLogError(u8"released registry slot cannot be reused");
            return 12;
        }
        Queue::UnregisterTarget(reused);
        for(uint32_t i=1;i<filled;++i) Queue::UnregisterTarget(ids[i]);
    }

    ReleaseAll();
    GLogInfo(u8"TestCaptureGroup: all group-capture contracts hold");
    return 0;
}

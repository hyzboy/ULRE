// P1 单测：按 Pass 边界的 GPU Buffer 快照——CPU 侧状态机合同。
//
// 只覆盖设备无关逻辑：能力登记、同步校验矩阵、预算、帧/成员生命周期、
// occurrence 冻结、代次失效、取消退休、排队超时、部分成功、manifest 原子发布与释放清理。
// GPU 拷贝/围栏退休路径需要真实设备，由 P2 的 GPU 测试覆盖，本测试刻意不触碰。
#include<hgl/render/vulkan/DebugSnapshotQueue.h>
#include<hgl/render/vulkan/DebugCaptureQueue.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/time/Time.h>
#include<hgl/utf.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<cstring>
#include<cstdint>
#include<cstdio>
using namespace hgl::render;
using namespace hgl::render::vulkan;

namespace
{
    using DSQ=hgl::render::vulkan::DebugSnapshotQueue;
    using DCQ=hgl::render::vulkan::DebugCaptureQueue;

#define CHECK(cond,code) \
    do{ if(!(cond)){ GLogError(u8"TestBufferSnapshotQueue: line %d failed: %s",__LINE__,#cond); return code; } }while(false)

    bool Has(const hgl::AnsiString &json,const char *needle)
    {
        return ::strstr(json.c_str(),needle)!=nullptr;
    }

    void SetPass(char *dst,const char *name)
    {
        ::strncpy(dst,name,63);
        dst[63]=0;
    }

    DSQ::PointSelection Point(const char *pass,DSQ::Boundary boundary,
                              uint32_t occurrence=DSQ::kOccurrenceAll)
    {
        DSQ::PointSelection p{};
        SetPass(p.pass,pass);
        p.boundary=boundary;
        p.occurrence=occurrence;
        return p;
    }

    DSQ::BufferSelection MakeBufferSelection(uint64_t resource_id,uint64_t generation,
                                             uint64_t offset,uint64_t size)
    {
        DSQ::BufferSelection b{};
        b.resource_id=resource_id;
        b.generation=generation;
        b.offset=offset;
        b.size=size;
        return b;
    }

    DSQ::RequestInput MakeInput(uint64_t world,const char *pass,DSQ::Boundary boundary,
                                uint64_t resource_id,uint64_t generation,
                                uint64_t offset,uint64_t size)
    {
        DSQ::RequestInput in{};
        in.world_id=world;
        in.frame_count=1;
        in.point_count=1;
        in.points[0]=Point(pass,boundary);
        in.buffer_count=1;
        in.buffers[0]=MakeBufferSelection(resource_id,generation,offset,size);
        return in;
    }

    DSQ::FrameIdentity Frame(uint64_t epoch,uint64_t serial,uint32_t slot)
    {
        DSQ::FrameIdentity f{};
        f.capture_epoch_id=epoch;
        f.world_frame_serial=serial;
        f.frame_slot=slot;
        return f;
    }

    DSQ::SubmitEvidence Evidence()
    {
        DSQ::SubmitEvidence ev{};
        ev.cmd_token=0xC0FFEE;
        ev.queue_token=0x5151;
        ev.submission_serial=9;
        ev.completion_serial=4;
        return ev;
    }

    /// 走完 录制→提交→GPU 完成→发布 的完整成员生命周期
    bool DriveMember(uint64_t id,uint32_t member,const void *data,uint64_t bytes)
    {
        if(!DSQ::RecordMember(id,member)) return false;
        if(!DSQ::SubmitMember(id,member,Evidence())) return false;
        if(!DSQ::CompleteMember(id,member)) return false;
        return DSQ::PublishMember(id,member,data,bytes);
    }

    bool ExpectReject(const DSQ::RequestInput &in,const char *want)
    {
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        if(id)
        {
            DSQ::Cancel(id);
            DSQ::Release(id);
            return false;
        }
        return err && ::strcmp(err,want)==0;
    }

    bool FileExists(const char *rel)
    {
        return hgl::filesystem::FileExist(hgl::ToOSString(rel));
    }

    int ReadFileBytes(const char *rel,void *buf,int cap)
    {
        hgl::io::OpenFileInputStream in(hgl::ToOSString(rel));
        if(!in) return -1;
        return static_cast<int>(in->Read(buf,cap));
    }

    /// 从 JSON 提取字符串字段并还原 \\ 与 \" 转义（manifest_path 含平台分隔符）
    bool ExtractStringField(const hgl::AnsiString &json,const char *key,char *out,int cap)
    {
        char needle[96];
        ::snprintf(needle,sizeof(needle),"\"%s\":\"",key);
        const char *start=::strstr(json.c_str(),needle);
        if(!start) return false;
        start+=::strlen(needle);
        int n=0;
        while(*start && *start!='"')
        {
            char c=*start++;
            if(c=='\\' && (*start=='\\' || *start=='"')) c=*start++;
            if(n>=cap-1) return false;
            out[n++]=c;
        }
        out[n]=0;
        return *start=='"';
    }

    /// 测试夹具：一个 world + 三个能力点 + 四个元数据缓冲（含两种不可捕获形态）
    struct Fixture
    {
        static constexpr uint64_t kWorld=7;
        uint64_t cmds=0,visible=0,draw=0,blocked=0;
        uint64_t cmds_gen=0,visible_gen=0,draw_gen=0;

        bool Setup()
        {
            if(!DSQ::RegisterWorld(kWorld)) return false;

            DSQ::PointCapability cap{};
            SetPass(cap.pass,"ShadowCull");
            cap.after_supported=true;
            cap.pass_type=DSQ::PassType::Compute;
            cap.pass_source=DSQ::PassSource::Scheduler;
            cap.owner_world=kWorld;
            if(!DSQ::RegisterPoint(cap)) return false;

            SetPass(cap.pass,"MainEarlyCull");
            cap.before_supported=true;
            cap.after_supported=true;
            cap.pass_type=DSQ::PassType::Graphics;
            if(!DSQ::RegisterPoint(cap)) return false;

            SetPass(cap.pass,"HZBRebuild");
            cap.before_supported=false;
            cap.after_supported=true;
            cap.pass_type=DSQ::PassType::Compute;
            if(!DSQ::RegisterPoint(cap)) return false;

            cmds=DCQ::RegisterBufferMeta("ShadowCull.CmdsOut",4096,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,kWorld);
            visible=DCQ::RegisterBufferMeta("ShadowCull.VisibleEntities",8192,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,kWorld);
            draw=DCQ::RegisterBufferMeta("ShadowCull.DrawCount",1024,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,kWorld);
            blocked=DCQ::RegisterBufferMeta("Blocked.DeviceLocal",1024,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                kWorld,"device_local_only");
            if(!cmds || !visible || !draw || !blocked) return false;

            hgl::render::vulkan::CaptureBufferInfo info{};
            if(!DCQ::GetBufferInfo(cmds,info)) return false;   cmds_gen=info.generation;
            if(!DCQ::GetBufferInfo(visible,info)) return false; visible_gen=info.generation;
            if(!DCQ::GetBufferInfo(draw,info)) return false;   draw_gen=info.generation;
            return true;
        }

        void Teardown()
        {
            DSQ::Reset();
            if(cmds) DCQ::UnregisterTarget(cmds);
            if(visible) DCQ::UnregisterTarget(visible);
            if(draw) DCQ::UnregisterTarget(draw);
            if(blocked) DCQ::UnregisterTarget(blocked);
            DSQ::UnregisterWorld(kWorld);
            cmds=visible=draw=blocked=0;
        }
    };

    uint8_t g_pattern[64];
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferSnapshotQueue"));
    for(int i=0;i<64;++i) g_pattern[i]=static_cast<uint8_t>(i*3+1);

    // ── 1. 调试通道门控：关闭时一切入口诚实拒绝 ─────────────────────────────
    {
        hgl::debug::ClearOverrides();
        hgl::debug::SetEnabled(hgl::debug::Channel::DebugBridge,false);
        DSQ::RequestInput in{};
        const char *err=nullptr;
        CHECK(DSQ::Request(in,&err)==0 && err && ::strcmp(err,"debug_disabled")==0,1);
        CHECK(Has(DSQ::GetPointsJSON(0),"debug_disabled"),1);
        CHECK(!DSQ::RegisterWorld(7),1);
        CHECK(DCQ::RegisterBufferMeta("gate",64,VK_BUFFER_USAGE_TRANSFER_SRC_BIT)==0,1);
        hgl::debug::SetEnabled(hgl::debug::Channel::DebugBridge,true);
    }

    // ── 2. 能力列表：点/预算/schema；未知 world 拒绝 ────────────────────────
    {
        Fixture f;
        CHECK(f.Setup(),2);
        const hgl::AnsiString points=DSQ::GetPointsJSON(Fixture::kWorld);
        CHECK(Has(points,"\"valid\":true"),2);
        CHECK(Has(points,"\"ShadowCull\""),2);
        CHECK(Has(points,"\"MainEarlyCull\""),2);
        CHECK(Has(points,"\"before_supported\":true"),2);
        CHECK(Has(points,"\"max_frames\":4"),2);
        CHECK(Has(points,"\"max_chunk_bytes\":\"4194304\""),2);
        CHECK(Has(points,"\"max_request_bytes\":\"67108864\""),2);
        CHECK(Has(DSQ::GetPointsJSON(999),"unknown_world"),2);
        CHECK(Has(DSQ::GetPointsJSON(0),"\"valid\":true"),2);
        f.Teardown();
    }

    // ── 3. 同步校验矩阵：稳定错误名，整单拒绝 ───────────────────────────────
    {
        Fixture f;
        CHECK(f.Setup(),3);
        using B=DSQ::Boundary;
        auto base=[&](uint64_t size){
            return MakeInput(Fixture::kWorld,"ShadowCull",B::After,f.cmds,f.cmds_gen,0,size);
        };

        DSQ::RequestInput in=base(64);
        in.timeout_ms=0;        CHECK(ExpectReject(in,"invalid_timeout"),3);
        in=base(64); in.timeout_ms=DSQ::kMaxQueueTimeoutMs+1;
                                CHECK(ExpectReject(in,"invalid_timeout"),3);
        in=base(64); in.frame_count=0;
                                CHECK(ExpectReject(in,"invalid_frame_selector"),3);
        in=base(64); in.frame_count=DSQ::kMaxFrames+1;
                                CHECK(ExpectReject(in,"budget_exceeded"),3);
        in=base(64); in.point_count=0;
                                CHECK(ExpectReject(in,"invalid_point_selector"),3);
        in=base(64); in.buffer_count=0;
                                CHECK(ExpectReject(in,"invalid_buffer_selector"),3);
        in=base(64); in.world_id=999;
                                CHECK(ExpectReject(in,"unknown_world"),3);
        in=MakeInput(Fixture::kWorld,"NoSuchPass",B::After,f.cmds,f.cmds_gen,0,64);
                                CHECK(ExpectReject(in,"boundary_unsupported"),3);
        in=MakeInput(Fixture::kWorld,"ShadowCull",B::Before,f.cmds,f.cmds_gen,0,64);
                                CHECK(ExpectReject(in,"boundary_unsupported"),3);
        in=base(64); in.point_count=2; in.points[1]=in.points[0];
                                CHECK(ExpectReject(in,"duplicate_point"),3);
        in=MakeInput(Fixture::kWorld,"ShadowCull",B::After,999999,1,0,64);
                                CHECK(ExpectReject(in,"unknown_resource"),3);
        in=MakeInput(Fixture::kWorld,"ShadowCull",B::After,f.cmds,f.cmds_gen+1,0,64);
                                CHECK(ExpectReject(in,"resource_generation_changed"),3);
        in=MakeInput(Fixture::kWorld,"ShadowCull",B::After,f.draw,f.draw_gen,0,64);
                                CHECK(ExpectReject(in,"transfer_src_missing"),3);
        hgl::render::vulkan::CaptureBufferInfo info{};
        CHECK(DCQ::GetBufferInfo(f.blocked,info),3);
        in=MakeInput(Fixture::kWorld,"ShadowCull",B::After,f.blocked,info.generation,0,64);
                                CHECK(ExpectReject(in,"buffer_unavailable"),3);
        in=base(64); in.buffers[0].offset=2;
                                CHECK(ExpectReject(in,"range_invalid"),3);
        in=base(64); in.buffers[0].size=2;
                                CHECK(ExpectReject(in,"range_invalid"),3);
        in=base(64); in.buffers[0].size=0;
                                CHECK(ExpectReject(in,"range_invalid"),3);
        in=base(64); in.buffers[0].offset=4096; in.buffers[0].size=4;
                                CHECK(ExpectReject(in,"range_invalid"),3);
        in=base(64); in.buffer_count=2; in.buffers[1]=in.buffers[0];
                                CHECK(ExpectReject(in,"duplicate_buffer_selection"),3);
        f.Teardown();
    }

    // ── 4. 预算：单缓冲上限、staging 总量、展开成员数、在途背压 ─────────────
    {
        Fixture f;
        CHECK(f.Setup(),4);
        using B=DSQ::Boundary;

        // 单缓冲选择 > 64MiB
        const uint64_t huge=DCQ::RegisterBufferMeta("Huge",128ull*1024*1024,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,Fixture::kWorld);
        CHECK(huge!=0,4);
        hgl::render::vulkan::CaptureBufferInfo info{};
        CHECK(DCQ::GetBufferInfo(huge,info),4);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",B::After,
                                       huge,info.generation,0,80ull*1024*1024);
        CHECK(ExpectReject(in,"budget_exceeded"),4);

        // staging 总量：40MiB × 2 点 × 1 帧 = 80MiB > 64MiB
        const uint64_t big=DCQ::RegisterBufferMeta("Big",40ull*1024*1024,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,Fixture::kWorld);
        CHECK(big!=0,4);
        CHECK(DCQ::GetBufferInfo(big,info),4);
        in=MakeInput(Fixture::kWorld,"ShadowCull",B::After,big,info.generation,0,40ull*1024*1024);
        in.point_count=2;
        in.points[1]=Point("HZBRebuild",B::After);
        CHECK(ExpectReject(in,"budget_exceeded"),4);

        // 展开成员数：16 缓冲 × 16 点 × 2 帧 = 512 > 256
        uint64_t many_res[16]{};
        uint64_t many_gen[16]{};
        for(int i=0;i<16;++i)
        {
            char name[32];
            ::snprintf(name,sizeof(name),"Many%d",i);
            many_res[i]=DCQ::RegisterBufferMeta(name,64,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,Fixture::kWorld);
            CHECK(many_res[i]!=0,4);
            CHECK(DCQ::GetBufferInfo(many_res[i],info),4);
            many_gen[i]=info.generation;

            DSQ::PointCapability cap{};
            ::snprintf(cap.pass,sizeof(cap.pass),"ManyPass%d",i);
            cap.after_supported=true;
            cap.owner_world=Fixture::kWorld;
            CHECK(DSQ::RegisterPoint(cap),4);
        }
        in=DSQ::RequestInput{};
        in.world_id=Fixture::kWorld;
        in.frame_count=2;
        in.point_count=16;
        in.buffer_count=16;
        for(int i=0;i<16;++i)
        {
            char pass[64];
            ::snprintf(pass,sizeof(pass),"ManyPass%d",i);
            in.points[i]=Point(pass,B::After);
            in.buffers[i]=MakeBufferSelection(many_res[i],many_gen[i],0,64);
        }
        CHECK(ExpectReject(in,"budget_exceeded"),4);
        // 同样选择降到 1 帧 = 256 成员，恰好合法
        in.frame_count=1;
        const char *err=nullptr;
        uint64_t ok_id=DSQ::Request(in,&err);
        CHECK(ok_id!=0,4);
        DSQ::Cancel(ok_id);
        DSQ::Release(ok_id);

        // 在途背压：4 单后第 5 单拒绝；释放后可再入队
        uint64_t flight[4]{};
        for(int i=0;i<4;++i)
        {
            in=MakeInput(Fixture::kWorld,"ShadowCull",B::After,f.cmds,f.cmds_gen,0,64);
            flight[i]=DSQ::Request(in,&err);
            CHECK(flight[i]!=0,4);
        }
        in=MakeInput(Fixture::kWorld,"ShadowCull",B::After,f.cmds,f.cmds_gen,0,64);
        CHECK(ExpectReject(in,"budget_exceeded"),4);
        for(int i=0;i<4;++i)
        {
            CHECK(DSQ::Cancel(flight[i]),4);
            CHECK(DSQ::Release(flight[i]),4);
        }
        in=MakeInput(Fixture::kWorld,"ShadowCull",B::After,f.cmds,f.cmds_gen,0,64);
        ok_id=DSQ::Request(in,&err);
        CHECK(ok_id!=0,4);
        DSQ::Cancel(ok_id);
        DSQ::Release(ok_id);

        for(int i=0;i<16;++i) DCQ::UnregisterTarget(many_res[i]);
        DCQ::UnregisterTarget(huge);
        DCQ::UnregisterTarget(big);
        f.Teardown();
    }

    // ── 5. 完整生命周期 + manifest 原子发布 + 释放清理 ──────────────────────
    {
        Fixture f;
        CHECK(f.Setup(),5);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,5);

        DSQ::RequestState st{};
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Queued,5);
        hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"state\":\"queued\""),5);
        CHECK(Has(status,"\"staging_bytes\":\"64\""),5);
        CHECK(Has(status,"\"member_count\":0"),5);
        CHECK(Has(status,"\"manifest_published\":false"),5);

        CHECK(DSQ::ArmFrame(id,0,Frame(11,22,3)),5);
        DSQ::MemberRuntime rt{};
        rt.pass_ordinal=4;
        SetPass(rt.boundary_detail,"compute_after");
        const int m=DSQ::OpenMember(id,0,0,0,0,0,rt);
        CHECK(m==0,5);
        // 同一 (帧,点,occurrence,缓冲,分块) 不允许重复开成员
        CHECK(DSQ::OpenMember(id,0,0,0,0,0,rt)==-1,5);

        CHECK(DriveMember(id,0,g_pattern,64),5);
        // 成员已发布但帧未关闭：仍在 Publishing，manifest 未写
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Publishing,5);
        status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"manifest_published\":false"),5);
        CHECK(Has(status,"\"state\":\"published\""),5);
        CHECK(Has(status,"\"boundary_detail\":\"compute_after\""),5);
        CHECK(Has(status,"\"cmd_token\":\"49151\"") || Has(status,"\"cmd_token\":"),5);

        char raw_rel[96]{};
        CHECK(ExtractStringField(status,"file_name",raw_rel,sizeof(raw_rel)),5);
        char raw_name[128];
        ::snprintf(raw_name,sizeof(raw_name),".ulre-captures/%s",raw_rel);
        CHECK(FileExists(raw_name),5);
        uint8_t readback[64]{};
        CHECK(ReadFileBytes(raw_name,readback,64)==64,5);
        CHECK(::memcmp(readback,g_pattern,64)==0,5);

        CHECK(DSQ::CloseFrame(id,0),5);
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Succeeded,5);
        status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"manifest_published\":true"),5);
        char manifest_path[512]{};
        CHECK(ExtractStringField(status,"manifest_path",manifest_path,sizeof(manifest_path)),5);
        CHECK(hgl::filesystem::FileExist(hgl::ToOSString(manifest_path)),5);
        char manifest[8192]{};
        const int manifest_len=ReadFileBytes(manifest_path,manifest,sizeof(manifest)-1);
        CHECK(manifest_len>0,5);
        manifest[manifest_len]=0;
        CHECK(::strstr(manifest,"\"state\":\"succeeded\"")!=nullptr,5);
        CHECK(::strstr(manifest,"ulre.buffer_snapshot_group.v1")!=nullptr,5);
        CHECK(::strstr(manifest,"\"pass\":\"ShadowCull\"")!=nullptr,5);

        // 释放：只清理本请求文件；状态回到 unknown_request
        CHECK(DSQ::Release(id),5);
        CHECK(!FileExists(raw_name),5);
        CHECK(!hgl::filesystem::FileExist(hgl::ToOSString(manifest_path)),5);
        CHECK(Has(DSQ::GetStatusJSON(id),"unknown_request"),5);
        CHECK(!DSQ::Release(id),5);
        f.Teardown();
    }

    // ── 6. 分块：>4MiB 缓冲拆成多块，逐块发布 ───────────────────────────────
    {
        Fixture f;
        CHECK(f.Setup(),6);
        const uint64_t size=5ull*1024*1024;
        const uint64_t res=DCQ::RegisterBufferMeta("Chunked",size,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,Fixture::kWorld);
        CHECK(res!=0,6);
        hgl::render::vulkan::CaptureBufferInfo info{};
        CHECK(DCQ::GetBufferInfo(res,info),6);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       res,info.generation,0,size);
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,6);
        CHECK(DSQ::ArmFrame(id,0,Frame(11,22,3)),6);
        DSQ::MemberRuntime rt{};
        const int m0=DSQ::OpenMember(id,0,0,0,0,0,rt);
        const int m1=DSQ::OpenMember(id,0,0,0,0,1,rt);
        CHECK(m0==0 && m1==1,6);
        CHECK(DSQ::OpenMember(id,0,0,0,0,2,rt)==-1,6);   // 只有 2 块

        static uint8_t chunk0[4*1024*1024];
        static uint8_t chunk1[1024*1024];
        ::memset(chunk0,0xA5,sizeof(chunk0));
        ::memset(chunk1,0x5A,sizeof(chunk1));
        CHECK(DriveMember(id,0,chunk0,sizeof(chunk0)),6);
        CHECK(DriveMember(id,1,chunk1,sizeof(chunk1)),6);
        CHECK(DSQ::CloseFrame(id,0),6);
        DSQ::RequestState st{};
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Succeeded,6);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"chunk_count\":2"),6);
        CHECK(Has(status,"\"chunk_index\":1"),6);
        CHECK(DSQ::Release(id),6);
        DCQ::UnregisterTarget(res);
        f.Teardown();
    }

    // ── 7. pass 未执行：帧关闭时合成 Missing，整单 failed ───────────────────
    {
        Fixture f;
        CHECK(f.Setup(),7);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,7);
        CHECK(DSQ::ArmFrame(id,0,Frame(11,22,3)),7);
        CHECK(DSQ::CloseFrame(id,0),7);
        DSQ::RequestState st{};
        const char *state_err=nullptr;
        CHECK(DSQ::GetState(id,st,&state_err) && st==DSQ::RequestState::Failed,7);
        CHECK(state_err && ::strcmp(state_err,"pass_not_executed")==0,7);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"state\":\"missing\""),7);
        CHECK(Has(status,"\"error\":\"pass_not_executed\""),7);
        CHECK(Has(status,"\"manifest_published\":false"),7);
        CHECK(DSQ::Release(id),7);
        f.Teardown();
    }

    // ── 8. 部分成功：≥1 成功且 ≥1 失败 ⇒ partial + manifest；全失败 ⇒ failed ─
    {
        Fixture f;
        CHECK(f.Setup(),8);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        in.buffer_count=2;
        in.buffers[1]=MakeBufferSelection(f.visible,f.visible_gen,0,64);
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,8);
        CHECK(DSQ::ArmFrame(id,0,Frame(11,22,3)),8);
        DSQ::MemberRuntime rt{};
        CHECK(DSQ::OpenMember(id,0,0,0,0,0,rt)==0,8);
        CHECK(DSQ::OpenMember(id,0,0,0,1,0,rt)==1,8);
        CHECK(DriveMember(id,0,g_pattern,64),8);
        CHECK(DSQ::FailMember(id,1,"readback_failed"),8);
        CHECK(DSQ::CloseFrame(id,0),8);
        DSQ::RequestState st{};
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Partial,8);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"manifest_published\":true"),8);
        CHECK(Has(status,"\"error\":\"readback_failed\""),8);
        char manifest_path[512]{};
        CHECK(ExtractStringField(status,"manifest_path",manifest_path,sizeof(manifest_path)),8);
        char manifest[8192]{};
        const int len=ReadFileBytes(manifest_path,manifest,sizeof(manifest)-1);
        CHECK(len>0,8);
        manifest[len]=0;
        CHECK(::strstr(manifest,"\"state\":\"partial\"")!=nullptr,8);
        CHECK(DSQ::Release(id),8);

        // 零成功：failed，不写 manifest
        const uint64_t id2=DSQ::Request(in,&err);
        CHECK(id2!=0,8);
        CHECK(DSQ::ArmFrame(id2,0,Frame(11,23,4)),8);
        CHECK(DSQ::OpenMember(id2,0,0,0,0,0,rt)==0,8);
        CHECK(DSQ::OpenMember(id2,0,0,0,1,0,rt)==1,8);
        CHECK(DSQ::FailMember(id2,0,"readback_failed"),8);
        CHECK(DSQ::FailMember(id2,1,"device_lost"),8);
        CHECK(DSQ::CloseFrame(id2,0),8);
        CHECK(DSQ::GetState(id2,st,nullptr) && st==DSQ::RequestState::Failed,8);
        CHECK(Has(DSQ::GetStatusJSON(id2),"\"manifest_published\":false"),8);
        CHECK(DSQ::Release(id2),8);
        f.Teardown();
    }

    // ── 9. 取消：排队中立即终态；在途录制后退休且不再发布成功 ───────────────
    {
        Fixture f;
        CHECK(f.Setup(),9);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        const char *err=nullptr;
        const uint64_t queued_id=DSQ::Request(in,&err);
        CHECK(queued_id!=0,9);
        CHECK(DSQ::Cancel(queued_id),9);
        DSQ::RequestState st{};
        CHECK(DSQ::GetState(queued_id,st,nullptr) && st==DSQ::RequestState::Cancelled,9);
        CHECK(DSQ::Release(queued_id),9);

        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,9);
        CHECK(DSQ::ArmFrame(id,0,Frame(11,22,3)),9);
        DSQ::MemberRuntime rt{};
        CHECK(DSQ::OpenMember(id,0,0,0,0,0,rt)==0,9);
        CHECK(DSQ::RecordMember(id,0),9);
        CHECK(DSQ::SubmitMember(id,0,Evidence()),9);
        CHECK(DSQ::Cancel(id),9);
        // 已提交成员继续走 GPU 退休；发布被取消拦截，不落盘
        CHECK(DSQ::CompleteMember(id,0),9);
        CHECK(DSQ::PublishMember(id,0,g_pattern,64),9);
        CHECK(DSQ::CloseFrame(id,0),9);
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Cancelled,9);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"state\":\"cancelled\""),9);
        CHECK(Has(status,"\"manifest_published\":false"),9);
        CHECK(!Has(status,"\"file_name\""),9);   // 取消后没有任何成员文件落盘
        CHECK(DSQ::Release(id),9);
        f.Teardown();
    }

    // ── 10. 代次失效：排队/未录制立即失败；已录制字节冻结可完成 ─────────────
    {
        Fixture f;
        CHECK(f.Setup(),10);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        const char *err=nullptr;
        const uint64_t queued_id=DSQ::Request(in,&err);
        CHECK(queued_id!=0,10);
        DCQ::BumpBufferGeneration(f.cmds);
        DSQ::RequestState st{};
        const char *state_err=nullptr;
        CHECK(DSQ::GetState(queued_id,st,&state_err) && st==DSQ::RequestState::Failed,10);
        CHECK(state_err && ::strcmp(state_err,"resource_generation_changed")==0,10);
        CHECK(DSQ::Release(queued_id),10);

        // 已录制的成员属于冻结旧代次：重建后仍可完成并发布
        hgl::render::vulkan::CaptureBufferInfo info{};
        CHECK(DCQ::GetBufferInfo(f.cmds,info),10);
        in.buffers[0].generation=info.generation;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,10);
        CHECK(DSQ::ArmFrame(id,0,Frame(11,22,3)),10);
        DSQ::MemberRuntime rt{};
        CHECK(DSQ::OpenMember(id,0,0,0,0,0,rt)==0,10);
        CHECK(DSQ::RecordMember(id,0),10);
        DCQ::BumpBufferGeneration(f.cmds);
        CHECK(DSQ::SubmitMember(id,0,Evidence()),10);
        CHECK(DSQ::CompleteMember(id,0),10);
        CHECK(DSQ::PublishMember(id,0,g_pattern,64),10);
        CHECK(DSQ::CloseFrame(id,0),10);
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Succeeded,10);
        CHECK(DSQ::Release(id),10);
        f.Teardown();
    }

    // ── 11. 排队超时：从未起帧 ⇒ queue_timeout ──────────────────────────────
    {
        Fixture f;
        CHECK(f.Setup(),11);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        in.timeout_ms=1;
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,11);
        hgl::SleepSecond(0.03);
        DSQ::RequestState st{};
        const char *state_err=nullptr;
        CHECK(DSQ::GetState(id,st,&state_err) && st==DSQ::RequestState::Failed,11);
        CHECK(state_err && ::strcmp(state_err,"queue_timeout")==0,11);
        CHECK(DSQ::Release(id),11);
        f.Teardown();
    }

    // ── 12. 帧关联缺失 / 录制中止 ───────────────────────────────────────────
    {
        Fixture f;
        CHECK(f.Setup(),12);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,12);
        CHECK(!DSQ::ArmFrame(id,0,Frame(0,0,0)),12);
        DSQ::RequestState st{};
        const char *state_err=nullptr;
        CHECK(DSQ::GetState(id,st,&state_err) && st==DSQ::RequestState::Failed,12);
        CHECK(state_err && ::strcmp(state_err,"frame_correlation_unavailable")==0,12);
        CHECK(DSQ::Release(id),12);

        const uint64_t id2=DSQ::Request(in,&err);
        CHECK(id2!=0,12);
        CHECK(DSQ::ArmFrame(id2,0,Frame(11,22,3)),12);
        DSQ::MemberRuntime rt{};
        CHECK(DSQ::OpenMember(id2,0,0,0,0,0,rt)==0,12);
        CHECK(DSQ::RecordMember(id2,0),12);
        CHECK(DSQ::AbortFrame(id2,0,"record_aborted"),12);
        CHECK(DSQ::GetState(id2,st,&state_err) && st==DSQ::RequestState::Failed,12);
        CHECK(state_err && ::strcmp(state_err,"record_aborted")==0,12);
        CHECK(DSQ::Release(id2),12);

        // 帧中止不得冒充已提交成员失败：成员 0 已提交保留，按自身事实完成→发布；
        // 未提交的成员 1 作废，最终组为 partial 而非整单 failed。
        DSQ::RequestInput in3=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                        f.cmds,f.cmds_gen,0,64);
        in3.buffer_count=2;
        in3.buffers[1]=MakeBufferSelection(f.visible,f.visible_gen,0,64);
        const uint64_t id3=DSQ::Request(in3,&err);
        CHECK(id3!=0,12);
        CHECK(DSQ::ArmFrame(id3,0,Frame(11,22,3)),12);
        DSQ::MemberRuntime rt3{};
        CHECK(DSQ::OpenMember(id3,0,0,0,0,0,rt3)==0,12);
        CHECK(DSQ::OpenMember(id3,0,0,0,1,0,rt3)==1,12);
        CHECK(DSQ::RecordMember(id3,0),12);
        CHECK(DSQ::SubmitMember(id3,0,Evidence()),12);
        CHECK(DSQ::RecordMember(id3,1),12);
        CHECK(DSQ::AbortFrame(id3,0,"record_aborted"),12);
        CHECK(DSQ::GetState(id3,st,&state_err) && st==DSQ::RequestState::Submitted,12);
        CHECK(DSQ::CompleteMember(id3,0),12);
        CHECK(DSQ::PublishMember(id3,0,g_pattern,64),12);
        CHECK(DSQ::GetState(id3,st,nullptr) && st==DSQ::RequestState::Partial,12);
        CHECK(DSQ::Release(id3),12);
        f.Teardown();
    }

    // ── 13. occurrence / cascade 过滤与 all 冻结 ────────────────────────────
    {
        Fixture f;
        CHECK(f.Setup(),13);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        in.points[0].occurrence=1;
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,13);
        CHECK(DSQ::ArmFrame(id,0,Frame(11,22,3)),13);
        DSQ::MemberRuntime rt{};
        CHECK(DSQ::OpenMember(id,0,0,0,0,0,rt)==-1,13);  // occurrence 0 ≠ 选择 1
        CHECK(DSQ::OpenMember(id,0,0,1,0,0,rt)==0,13);
        CHECK(DriveMember(id,0,g_pattern,64),13);
        CHECK(DSQ::CloseFrame(id,0),13);
        DSQ::RequestState st{};
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Succeeded,13);
        CHECK(Has(DSQ::GetStatusJSON(id),"\"occurrence_index\":1"),13);
        CHECK(DSQ::Release(id),13);

        // cascade 过滤
        in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,f.cmds,f.cmds_gen,0,64);
        in.points[0].cascade=2;
        const uint64_t id2=DSQ::Request(in,&err);
        CHECK(id2!=0,13);
        CHECK(DSQ::ArmFrame(id2,0,Frame(11,23,4)),13);
        rt.cascade=1;
        CHECK(DSQ::OpenMember(id2,0,0,0,0,0,rt)==-1,13);
        rt.cascade=2;
        CHECK(DSQ::OpenMember(id2,0,0,0,0,0,rt)==0,13);
        CHECK(DriveMember(id2,0,g_pattern,64),13);
        CHECK(DSQ::CloseFrame(id2,0),13);
        CHECK(DSQ::GetState(id2,st,nullptr) && st==DSQ::RequestState::Succeeded,13);
        CHECK(DSQ::Release(id2),13);

        // occurrence=all：同帧两次执行都开成员，帧关闭冻结计数
        in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,f.cmds,f.cmds_gen,0,64);
        const uint64_t id3=DSQ::Request(in,&err);
        CHECK(id3!=0,13);
        CHECK(DSQ::ArmFrame(id3,0,Frame(11,24,5)),13);
        rt.cascade=DSQ::kNoFilter;
        CHECK(DSQ::OpenMember(id3,0,0,0,0,0,rt)==0,13);
        CHECK(DSQ::OpenMember(id3,0,0,1,0,0,rt)==1,13);
        CHECK(DriveMember(id3,0,g_pattern,64),13);
        CHECK(DriveMember(id3,1,g_pattern,64),13);
        CHECK(DSQ::CloseFrame(id3,0),13);
        CHECK(DSQ::GetState(id3,st,nullptr) && st==DSQ::RequestState::Succeeded,13);
        CHECK(Has(DSQ::GetStatusJSON(id3),"\"member_count\":2"),13);
        CHECK(DSQ::Release(id3),13);
        f.Teardown();
    }

    // ── 14. 多帧：逐帧身份冻结，全部帧关闭才结算 ────────────────────────────
    {
        Fixture f;
        CHECK(f.Setup(),14);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        in.frame_count=2;
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,14);
        CHECK(DSQ::ArmFrame(id,0,Frame(11,22,3)),14);
        CHECK(DSQ::ArmFrame(id,1,Frame(11,23,4)),14);
        CHECK(!DSQ::ArmFrame(id,0,Frame(11,24,5)),14);  // 同帧不可重复 arm
        DSQ::MemberRuntime rt{};
        CHECK(DSQ::OpenMember(id,0,0,0,0,0,rt)==0,14);
        CHECK(DSQ::OpenMember(id,1,0,0,0,0,rt)==1,14);
        CHECK(DriveMember(id,0,g_pattern,64),14);
        CHECK(DSQ::CloseFrame(id,0),14);
        DSQ::RequestState st{};
        // 帧 1 未关闭：不得结算
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Publishing,14);
        CHECK(DriveMember(id,1,g_pattern,64),14);
        CHECK(DSQ::CloseFrame(id,1),14);
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Succeeded,14);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"world_frame_serial\":\"22\""),14);
        CHECK(Has(status,"\"world_frame_serial\":\"23\""),14);
        CHECK(Has(status,"\"frame_index\":1"),14);
        CHECK(DSQ::Release(id),14);
        f.Teardown();
    }

    // ── 15. 释放语义：未知/非终态拒绝；Reset 清理全部 ───────────────────────
    {
        Fixture f;
        CHECK(f.Setup(),15);
        CHECK(!DSQ::Release(999999),15);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,15);
        CHECK(!DSQ::Release(id),15);                    // 非终态不可释放
        CHECK(DSQ::ArmFrame(id,0,Frame(11,22,3)),15);
        DSQ::MemberRuntime rt{};
        CHECK(DSQ::OpenMember(id,0,0,0,0,0,rt)==0,15);
        CHECK(DriveMember(id,0,g_pattern,64),15);
        CHECK(DSQ::CloseFrame(id,0),15);
        char raw_rel[96]{};
        CHECK(ExtractStringField(DSQ::GetStatusJSON(id),"file_name",raw_rel,sizeof(raw_rel)),15);
        char raw_name[128];
        ::snprintf(raw_name,sizeof(raw_name),".ulre-captures/%s",raw_rel);
        CHECK(FileExists(raw_name),15);
        DSQ::Reset();                                   // 测试兜底清理
        CHECK(!FileExists(raw_name),15);
        CHECK(Has(DSQ::GetStatusJSON(id),"unknown_request"),15);
        f.Teardown();
    }

    // ── 16. UpdateFrameIdentity：逐作用域校正关联身份（P3-2 嵌套帧）─────────
    //    PrepareFrame 以占位 serial 起帧；每个嵌套作用域在 OpenMember 之前以真实 serial
    //    校正帧身份。已开成员保留其冻结身份；同 epoch 下不同作用域成员携带各自 serial。
    {
        Fixture f;
        CHECK(f.Setup(),16);
        DSQ::RequestInput in{};
        in.world_id=Fixture::kWorld;
        in.frame_count=1;
        in.point_count=2;
        in.points[0]=Point("ShadowCull",DSQ::Boundary::After,0);
        in.points[1]=Point("HZBRebuild",DSQ::Boundary::After,0);
        in.buffer_count=1;
        in.buffers[0]=MakeBufferSelection(f.cmds,f.cmds_gen,0,64);
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,16);

        // 未起帧不可校正
        CHECK(!DSQ::UpdateFrameIdentity(id,0,Frame(11,22,3)),16);
        // PrepareFrame 占位起帧（serial=1）
        CHECK(DSQ::ArmFrame(id,0,Frame(11,1,0)),16);
        // 拒绝：未知请求 / 越界帧 / 零 epoch / 零 serial
        CHECK(!DSQ::UpdateFrameIdentity(999999,0,Frame(11,22,3)),16);
        CHECK(!DSQ::UpdateFrameIdentity(id,1,Frame(11,22,3)),16);
        CHECK(!DSQ::UpdateFrameIdentity(id,0,Frame(0,22,3)),16);
        CHECK(!DSQ::UpdateFrameIdentity(id,0,Frame(11,0,3)),16);

        // 作用域 1：真实 serial=22（早于成员 OpenMember）
        CHECK(DSQ::UpdateFrameIdentity(id,0,Frame(11,22,3)),16);
        DSQ::MemberRuntime rt{};
        CHECK(DSQ::OpenMember(id,0,0,0,0,0,rt)==0,16);
        // 作用域 2：再次校正为 serial=33；已开成员 0 保留 serial=22
        CHECK(DSQ::UpdateFrameIdentity(id,0,Frame(11,33,4)),16);
        CHECK(DSQ::OpenMember(id,0,1,0,0,0,rt)==1,16);

        CHECK(DriveMember(id,0,g_pattern,64),16);
        CHECK(DriveMember(id,1,g_pattern,64),16);
        CHECK(DSQ::CloseFrame(id,0),16);
        DSQ::RequestState st{};
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Succeeded,16);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"capture_epoch_id\":\"11\""),16);
        CHECK(Has(status,"\"world_frame_serial\":\"22\""),16);
        CHECK(Has(status,"\"world_frame_serial\":\"33\""),16);
        CHECK(!Has(status,"\"world_frame_serial\":\"1\","),16);   // 占位 serial 绝不出现

        // 帧关闭后不可再校正
        CHECK(!DSQ::UpdateFrameIdentity(id,0,Frame(11,44,5)),16);
        CHECK(DSQ::Release(id),16);
        f.Teardown();
    }

    // ── 17. 图形/独立来源身份派生（P3-3）：pass_type/pass_source 由注册能力决定；
    //    图形 before+after 均支持；after-only 能力拒绝 before；独立来源标记 independent。
    {
        Fixture f;
        CHECK(f.Setup(),17);

        DSQ::PointCapability cap{};
        SetPass(cap.pass,"IndepShadow");
        cap.before_supported=true;
        cap.after_supported=true;
        cap.pass_type=DSQ::PassType::Compute;
        cap.pass_source=DSQ::PassSource::Independent;
        cap.owner_world=0;
        CHECK(DSQ::RegisterPoint(cap),17);

        SetPass(cap.pass,"GfxAfterOnly");
        cap.before_supported=false;
        cap.after_supported=true;
        cap.pass_type=DSQ::PassType::Graphics;
        cap.pass_source=DSQ::PassSource::Scheduler;
        cap.owner_world=Fixture::kWorld;
        CHECK(DSQ::RegisterPoint(cap),17);

        // after-only 图形能力拒绝 before；未知边界不得映射到邻近 Pass
        CHECK(ExpectReject(MakeInput(Fixture::kWorld,"GfxAfterOnly",DSQ::Boundary::Before,
                                     f.cmds,f.cmds_gen,0,64),"boundary_unsupported"),17);

        DSQ::RequestInput in{};
        in.world_id=Fixture::kWorld;
        in.frame_count=1;
        in.point_count=3;
        in.points[0]=Point("MainEarlyCull",DSQ::Boundary::Before,0);
        in.points[1]=Point("MainEarlyCull",DSQ::Boundary::After,0);
        in.points[2]=Point("IndepShadow",DSQ::Boundary::Before,0);
        in.buffer_count=1;
        in.buffers[0]=MakeBufferSelection(f.cmds,f.cmds_gen,0,64);
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,17);
        CHECK(DSQ::ArmFrame(id,0,Frame(21,31,1)),17);

        DSQ::MemberRuntime rt{};
        ::memcpy(rt.boundary_detail,"scheduler.graphics.before_rendering",
                 sizeof("scheduler.graphics.before_rendering"));
        CHECK(DSQ::OpenMember(id,0,0,0,0,0,rt)==0,17);
        ::memcpy(rt.boundary_detail,"scheduler.graphics.after_rendering",
                 sizeof("scheduler.graphics.after_rendering"));
        CHECK(DSQ::OpenMember(id,0,1,0,0,0,rt)==1,17);
        ::memcpy(rt.boundary_detail,"independent.compute.before_dispatch",
                 sizeof("independent.compute.before_dispatch"));
        CHECK(DSQ::OpenMember(id,0,2,0,0,0,rt)==2,17);

        CHECK(DriveMember(id,0,g_pattern,64),17);
        CHECK(DriveMember(id,1,g_pattern,64),17);
        CHECK(DriveMember(id,2,g_pattern,64),17);
        CHECK(DSQ::CloseFrame(id,0),17);
        DSQ::RequestState st{};
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Succeeded,17);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"pass_type\":\"graphics\""),17);
        CHECK(Has(status,"\"pass_source\":\"independent\""),17);
        CHECK(Has(status,"\"pass_source\":\"scheduler\""),17);
        CHECK(Has(status,"scheduler.graphics.before_rendering"),17);
        CHECK(Has(status,"scheduler.graphics.after_rendering"),17);
        CHECK(Has(status,"independent.compute.before_dispatch"),17);
        CHECK(DSQ::Release(id),17);
        f.Teardown();
    }

    // ── 18. 两 world 同序号（P3-5）：相同 world_frame_serial 不得跨 world 串扰；
    //    各请求独立起帧/结算，成员携带自身 world_id。
    {
        Fixture f;
        CHECK(f.Setup(),18);
        const uint64_t kWorld2=8;
        CHECK(DSQ::RegisterWorld(kWorld2),18);

        DSQ::PointCapability cap{};
        SetPass(cap.pass,"TwoWorldPass");
        cap.after_supported=true;
        cap.pass_type=DSQ::PassType::Compute;
        cap.pass_source=DSQ::PassSource::Scheduler;
        cap.owner_world=0;                           // 全局能力：两 world 均可请求
        CHECK(DSQ::RegisterPoint(cap),18);

        const uint64_t buf2=DCQ::RegisterBufferMeta("TwoWorld.Buf",4096,
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT,kWorld2);
        CHECK(buf2!=0,18);
        hgl::render::vulkan::CaptureBufferInfo info2{};
        CHECK(DCQ::GetBufferInfo(buf2,info2),18);

        // 两请求使用完全相同的 epoch/serial/slot，仅 world 不同
        const char *errA=nullptr,*errB=nullptr;
        const uint64_t idA=DSQ::Request(MakeInput(Fixture::kWorld,"TwoWorldPass",
            DSQ::Boundary::After,f.cmds,f.cmds_gen,0,64),&errA);
        const uint64_t idB=DSQ::Request(MakeInput(kWorld2,"TwoWorldPass",
            DSQ::Boundary::After,buf2,info2.generation,0,64),&errB);
        CHECK(idA!=0,18);
        CHECK(idB!=0,18);
        CHECK(DSQ::ArmFrame(idA,0,Frame(71,501,1)),18);
        CHECK(DSQ::ArmFrame(idB,0,Frame(71,501,1)),18);

        DSQ::MemberRuntime rt{};
        CHECK(DSQ::OpenMember(idA,0,0,0,0,0,rt)==0,18);
        CHECK(DSQ::OpenMember(idB,0,0,0,0,0,rt)==0,18);
        CHECK(DriveMember(idA,0,g_pattern,64),18);
        CHECK(DriveMember(idB,0,g_pattern,64),18);
        CHECK(DSQ::CloseFrame(idA,0),18);
        CHECK(DSQ::CloseFrame(idB,0),18);
        DSQ::RequestState stA{},stB{};
        CHECK(DSQ::GetState(idA,stA,nullptr) && stA==DSQ::RequestState::Succeeded,18);
        CHECK(DSQ::GetState(idB,stB,nullptr) && stB==DSQ::RequestState::Succeeded,18);
        const hgl::AnsiString sa=DSQ::GetStatusJSON(idA);
        const hgl::AnsiString sb=DSQ::GetStatusJSON(idB);
        CHECK(Has(sa,"\"world_id\":\"7\""),18);
        CHECK(Has(sb,"\"world_id\":\"8\""),18);
        CHECK(!Has(sa,"\"world_id\":\"8\""),18);     // 无跨 world 串扰
        CHECK(!Has(sb,"\"world_id\":\"7\""),18);
        CHECK(Has(sa,"\"world_frame_serial\":\"501\""),18);
        CHECK(Has(sb,"\"world_frame_serial\":\"501\""),18);
        CHECK(DSQ::Release(idA),18);
        CHECK(DSQ::Release(idB),18);
        DCQ::UnregisterTarget(buf2);
        DSQ::UnregisterWorld(kWorld2);
        f.Teardown();
    }

    // ── 19. 过期槽回收：capture_expired 可查询；无空槽时复用过期槽 ─────────
    {
        Fixture f;
        CHECK(f.Setup(),19);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        uint64_t ids[DSQ::kMaxRetained];
        for(uint32_t i=0;i<DSQ::kMaxRetained;++i)
        {
            const char *err=nullptr;
            ids[i]=DSQ::Request(in,&err);
            CHECK(ids[i]!=0,19);
            CHECK(DSQ::ArmFrame(ids[i],0,Frame(11,100+i,3)),19);
            DSQ::MemberRuntime rt{};
            CHECK(DSQ::OpenMember(ids[i],0,0,0,0,0,rt)==0,19);
            CHECK(DriveMember(ids[i],0,g_pattern,64),19);
            CHECK(DSQ::CloseFrame(ids[i],0),19);
            DSQ::RequestState st{};
            CHECK(DSQ::GetState(ids[i],st,nullptr) && st==DSQ::RequestState::Succeeded,19);
        }
        // 8 槽全部终态但未过期、未释放：配额诚实耗尽
        CHECK(ExpectReject(in,"queue_full"),19);
        // TTL 过期：文件删除、capture_expired 仍可查询
        for(uint32_t i=0;i<DSQ::kMaxRetained;++i)
        {
            DSQ::ForceExpireForTest(ids[i]);
            CHECK(Has(DSQ::GetStatusJSON(ids[i]),"capture_expired"),19);
        }
        // 无空槽但有过期槽：新请求必须复用过期槽而非永久 queue_full
        const char *err=nullptr;
        const uint64_t fresh=DSQ::Request(in,&err);
        CHECK(fresh!=0,19);
        CHECK(Has(DSQ::GetStatusJSON(ids[0]),"unknown_request"),19);  // 首个过期槽被复用
        CHECK(DSQ::Cancel(fresh),19);
        CHECK(DSQ::Release(fresh),19);
        f.Teardown();
    }

    // ── 20. 中止合成：零成员帧不得静默消失 ─────────────────────────────────
    {
        Fixture f;
        CHECK(f.Setup(),20);
        DSQ::RequestInput in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,
                                       f.cmds,f.cmds_gen,0,64);
        in.frame_count=2;
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id!=0,20);
        CHECK(DSQ::ArmFrame(id,0,Frame(11,22,3)),20);
        CHECK(DSQ::ArmFrame(id,1,Frame(11,23,4)),20);
        DSQ::MemberRuntime rt{};
        CHECK(DSQ::OpenMember(id,0,0,0,0,0,rt)==0,20);
        CHECK(DriveMember(id,0,g_pattern,64),20);
        CHECK(DSQ::CloseFrame(id,0),20);
        // 帧 1 未开任何成员即中止：必须合成显式 Missing，整单不得误判 Succeeded
        CHECK(DSQ::AbortFrame(id,1,"record_aborted"),20);
        DSQ::RequestState st{};
        CHECK(DSQ::GetState(id,st,nullptr) && st==DSQ::RequestState::Partial,20);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"pass_not_executed"),20);
        CHECK(Has(status,"\"member_count\":2"),20);
        CHECK(DSQ::Release(id),20);

        // 单帧零成员中止：显式失败并给出 pass_not_executed，而非 no_members
        in=MakeInput(Fixture::kWorld,"ShadowCull",DSQ::Boundary::After,f.cmds,f.cmds_gen,0,64);
        const uint64_t id2=DSQ::Request(in,&err);
        CHECK(id2!=0,20);
        CHECK(DSQ::ArmFrame(id2,0,Frame(11,24,5)),20);
        CHECK(DSQ::AbortFrame(id2,0,"record_aborted"),20);
        const char *state_err=nullptr;
        CHECK(DSQ::GetState(id2,st,&state_err) && st==DSQ::RequestState::Failed,20);
        CHECK(state_err && ::strcmp(state_err,"pass_not_executed")==0,20);
        CHECK(DSQ::Release(id2),20);

        // 未武装帧无可冻结身份：中止拒绝关闭（与 CloseFrame 一致），仅取消路径可收口
        in.frame_count=2;
        const uint64_t id3=DSQ::Request(in,&err);
        CHECK(id3!=0,20);
        CHECK(DSQ::ArmFrame(id3,0,Frame(11,25,6)),20);
        DSQ::MemberRuntime rt3{};
        CHECK(DSQ::OpenMember(id3,0,0,0,0,0,rt3)==0,20);   // 有成员⇒非 Queued，取消走在途分支
        CHECK(!DSQ::AbortFrame(id3,1,"record_aborted"),20);
        CHECK(DSQ::Cancel(id3),20);
        CHECK(DSQ::AbortFrame(id3,1,"record_aborted"),20); // 取消后允许关闭未武装作用域
        CHECK(DSQ::CloseFrame(id3,0),20);
        CHECK(DSQ::GetState(id3,st,nullptr) && st==DSQ::RequestState::Cancelled,20);
        CHECK(DSQ::Release(id3),20);
        f.Teardown();
    }

    hgl::debug::ClearOverrides();
    GLogInfo(u8"TestBufferSnapshotQueue: all buffer-snapshot CPU contracts hold");
    return 0;
}
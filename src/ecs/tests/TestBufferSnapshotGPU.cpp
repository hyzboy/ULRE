// P2 GPU 验收：按 Pass 边界的 Buffer 快照——真实设备上的拷贝/完成证明/退休。
//
// 与 TestBufferSnapshotQueue（CPU 状态机合同）互补：本测试创建真实窗口/Vulkan 设备，
// 用 FramePassScheduler 驱动两个 compute pass（vkCmdUpdateBuffer 写 A / 覆写 B），
// 验证 DebugSnapshotGPU 在真实 Pass 边界录制的 vkCmdCopyBuffer 随提交完成后
// 回读到的字节确实是**该边界时刻**的内容，并覆盖：
//   1. A 正确性（Producer.after_record 快照 == A）
//   2. 边界顺序（Overwrite.after_record 快照 == B，证明不是提交后整段回读）
//   3. 零开销（无请求帧：令牌 0，全部统计计数不变）
//   4. 栅栏环复用（提交次数 > fence_count，完成证明仍正确）
//   5. 在途取消（提交后取消：退休而非发布，无文件）
//   6. 录制中止（未提交即中止：record_aborted 显式失败）
//   7. Shutdown 排空（queue-wait 完成证明路径）
// 无 GPU/窗口环境时记录日志并跳过（返回 0）。
#include<hgl/ecs/support/render/FramePassScheduler.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/DebugSnapshotGPU.h>
#include<hgl/render/vulkan/DebugSnapshotQueue.h>
#include<hgl/render/vulkan/DebugCaptureQueue.h>
#include<hgl/render/vulkan/Instance.h>
#include<hgl/render/vulkan/DeviceCreator.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>   // R3-D: RunRawQueueOp（未追踪队列操作统一入口）
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/platform/Window.h>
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
    using DSGPU=hgl::render::vulkan::DebugSnapshotGPU;

#define CHECK(cond,code) \
    do{ if(!(cond)){ GLogError(u8"TestBufferSnapshotGPU: line %d failed: %s",__LINE__,#cond); return code; } }while(false)

    constexpr uint64_t kWorld=7;
    constexpr uint32_t kBytes=256;
    constexpr uint8_t kPatternA=0xAA;
    constexpr uint8_t kPatternB=0xBB;

    bool Has(const hgl::AnsiString &json,const char *needle)
    {
        return ::strstr(json.c_str(),needle)!=nullptr;
    }

    void SetPass(char *dst,const char *name)
    {
        ::strncpy(dst,name,63);
        dst[63]=0;
    }

    DSQ::RequestInput MakeInput(const char *pass,uint64_t resource_id,uint64_t generation)
    {
        DSQ::RequestInput in{};
        in.world_id=kWorld;
        in.timeout_ms=10000;
        in.frame_count=1;
        in.point_count=1;
        SetPass(in.points[0].pass,pass);
        in.points[0].boundary=DSQ::Boundary::After;
        in.points[0].occurrence=0;
        in.buffer_count=1;
        in.buffers[0].resource_id=resource_id;
        in.buffers[0].generation=generation;
        in.buffers[0].offset=0;
        in.buffers[0].size=kBytes;
        return in;
    }

    int ReadFileBytes(const char *rel,void *buf,int cap)
    {
        hgl::io::OpenFileInputStream in(hgl::ToOSString(rel));
        if(!in) return -1;
        return static_cast<int>(in->Read(buf,cap));
    }

    /// 从 JSON 提取字符串字段并还原 \\ 与 \" 转义（与 P1 测试同款）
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

    bool IsTerminal(DSQ::RequestState s)
    {
        return s==DSQ::RequestState::Succeeded || s==DSQ::RequestState::Partial ||
               s==DSQ::RequestState::Failed || s==DSQ::RequestState::Cancelled;
    }

    /// compute 录制上下文：目标缓冲 + 填充模式
    struct RecordContext
    {
        VkBuffer buffer=VK_NULL_HANDLE;
        uint32_t pattern[64]{};
    };

    bool RecordUpdate(hgl::render::vulkan::RenderCmdBuffer *cmd,void *user_data)
    {
        RecordContext *ctx=static_cast<RecordContext *>(user_data);
        if(!cmd || !ctx || ctx->buffer==VK_NULL_HANDLE) return false;
        VkCommandBuffer vk=*cmd;
        vkCmdUpdateBuffer(vk,ctx->buffer,0,kBytes,ctx->pattern);
        return true;
    }

    /// 测试夹具：真实设备 + 队列 + 命令缓冲 + 调度器 + 一个 GPU-only 源缓冲
    struct Fixture
    {
        hgl::Window *win=nullptr;
        hgl::render::vulkan::Instance *inst=nullptr;
        hgl::render::vulkan::Device *device=nullptr;
        hgl::render::vulkan::Queue *queue=nullptr;
        hgl::render::vulkan::RenderCmdBuffer *cmd=nullptr;
        hgl::render::vulkan::Buffer *src=nullptr;
        hgl::ecs::FramePassScheduler scheduler;
        RecordContext ctx_a{},ctx_b{};
        uint64_t resource_id=0;
        uint64_t generation=0;
        uint64_t epoch=0;
        uint64_t serial=100;
        // R2-F：自建宿主（不走 AppFramework）也必须经同一仲裁入口收尾，这几个字段
        // 就是把「设备自己说它关到哪一步」带回 main() 供断言的证据。
        hgl::render::vulkan::DeviceCloseReport close_report{};
        bool closed_terminal=false;
        uint32_t live_before_close=0;
        uint32_t unclosed_before_close=0;
        uint32_t live_after_delete=0;

        bool Setup()
        {
            hgl::InitNativeWindowSystem();
            win=hgl::CreateRenderWindow(OS_TEXT("TestBufferSnapshotGPU"));
            if(!win) return false;
            if(!win->Create(64,64)) return false;

            // Debug 构建的设备扩展表无条件包含 VK_EXT_debug_marker，
            // 该扩展由验证层提供，故必须与 AppFramework 一样启用验证层。
            hgl::render::vulkan::CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation=true;
            cili.khronos.validation=true;
            hgl::render::vulkan::InitVulkanInstanceProperties();
            inst=hgl::render::vulkan::CreateInstance(U8_TEXT("TestBufferSnapshotGPU"),nullptr,&cili);
            if(!inst) return false;

            device=hgl::render::vulkan::CreateRenderDevice(inst,win,nullptr);
            if(!device) return false;

            queue=device->CreateQueue(hgl::render::vulkan::ObjectNameBuilder("SnapshotTestQueue"),4);
            cmd=device->CreateRenderCommandBuffer(hgl::render::vulkan::ObjectNameBuilder("SnapshotTestCmd"));
            if(!queue || !cmd) return false;

            // GPU-only：没有主机镜像，快照必须走真实 vkCmdCopyBuffer + staging 回读
            src=device->CreateBuffer(hgl::render::vulkan::ObjectNameBuilder("SnapshotTestSrc"),
                                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                     kBytes,kBytes,nullptr,
                                     hgl::render::vulkan::BufferAllocPolicy::GPUOnly,
                                     hgl::render::vulkan::SharingMode::Exclusive);
            if(!src) return false;

            resource_id=DCQ::RegisterBuffer(src,"SnapshotTest.Src",0,0,0,false,kWorld);
            if(!resource_id) return false;
            hgl::render::vulkan::CaptureBufferInfo info{};
            if(!DCQ::GetBufferInfo(resource_id,info)) return false;
            generation=info.generation;
            if(!info.transfer_src) return false;

            for(uint32_t i=0;i<64;++i)
            {
                ctx_a.pattern[i]=0xAAAAAAAAu;
                ctx_b.pattern[i]=0xBBBBBBBBu;
            }
            ctx_a.buffer=src->GetBuffer();
            ctx_b.buffer=src->GetBuffer();

            if(!DSQ::RegisterWorld(kWorld)) return false;
            // 预注册边界能力（RegisterPoint 幂等）：Request 校验依赖能力表。
            // pass 列表本身每帧被 ResetFrame 清空，RunFrame 会重新登记。
            if(!scheduler.AddComputePass("SnapshotProducer",nullptr,RecordUpdate,&ctx_a)) return false;
            if(!scheduler.AddComputePass("SnapshotOverwrite",nullptr,RecordUpdate,&ctx_b)) return false;
            return true;
        }

        /// 完整驱动一帧：Begin→ResetFrame→BeginFrame→Execute→End→Submit→OnSubmit→EndFrame。
        /// submit=false 时只录制不提交（录制中止场景）。返回帧令牌。
        uint64_t RunFrame(bool submit=true)
        {
            ++epoch;
            ++serial;
            cmd->Begin();
            scheduler.ResetFrame();
            // ResetFrame 清空 pass 列表：与生产路径一致，每帧重新登记 compute pass
            if(!scheduler.AddComputePass("SnapshotProducer",nullptr,RecordUpdate,&ctx_a) ||
               !scheduler.AddComputePass("SnapshotOverwrite",nullptr,RecordUpdate,&ctx_b))
            {
                GLogError(u8"TestBufferSnapshotGPU: AddComputePass 失败");
                cmd->End();
                return 0;
            }
            const uint64_t token=DSGPU::BeginFrame(kWorld,epoch,serial,
                                                   static_cast<uint32_t>(serial%4),cmd);
            if(!scheduler.Execute(cmd))
                GLogError(u8"TestBufferSnapshotGPU: scheduler.Execute 失败（epoch=%llu）",
                          static_cast<unsigned long long>(epoch));
            cmd->End();
            if(submit)
            {
                const bool ok=queue->Submit(cmd,nullptr,0,nullptr,0);
                DSGPU::OnSubmit(cmd,queue,ok);
                scheduler.PublishCommittedState(ok);
                DSGPU::EndFrame(token);
            }
            return token;
        }

        /// 轮询至请求终态；超时返回 false
        bool WaitTerminal(uint64_t id,DSQ::RequestState &out)
        {
            for(int i=0;i<1000;++i)
            {
                DSGPU::Poll();
                const char *err=nullptr;
                if(DSQ::GetState(id,out,&err) && IsTerminal(out))
                    return true;
                hgl::SleepSecond(0.01);
            }
            return false;
        }

        /// 轮询至终态并期望 Succeeded；否则打印状态 JSON 便于定位
        DSQ::RequestState WaitSucceeded(uint64_t id)
        {
            DSQ::RequestState state=DSQ::RequestState::Empty;
            if(!WaitTerminal(id,state))
                GLogError(u8"TestBufferSnapshotGPU: 等待终态超时 id=%llu",
                          static_cast<unsigned long long>(id));
            if(state!=DSQ::RequestState::Succeeded)
                GLogError(u8"TestBufferSnapshotGPU: state=%d json=%s",
                          static_cast<int>(state),DSQ::GetStatusJSON(id).c_str());
            return state;
        }

        /// 校验已发布文件的全部字节等于期望模式
        bool CheckPublishedBytes(uint64_t id,uint8_t expect)
        {
            const hgl::AnsiString status=DSQ::GetStatusJSON(id);
            char rel[512]{};
            if(!ExtractStringField(status,"file_name",rel,sizeof(rel))) return false;
            // file_name 仅为基名，实际文件位于 .ulre-captures/ 内
            char path[768];
            ::snprintf(path,sizeof(path),".ulre-captures/%s",rel);
            uint8_t data[kBytes+16]{};
            const int len=ReadFileBytes(path,data,sizeof(data));
            if(len!=static_cast<int>(kBytes)) return false;
            for(uint32_t i=0;i<kBytes;++i)
                if(data[i]!=expect) return false;
            return true;
        }

        void Teardown()
        {
            DSGPU::Shutdown();
            DSGPU::Reset();
            DSQ::Reset();
            if(resource_id) DCQ::UnregisterTarget(resource_id);
            // wrapper 必须晚于「在飞提交结束」才会被安全释放：先静默，否则 Close() 的
            // Vk 调用会踩到仍被命令缓冲引用的已释放 wrapper（R2-F 发现）。
            // R3-D（§4.6）：统一走 RunRawQueueOp，让这次未经 tracker 的队列级等待出现在
            // 关闭报告的 untracked_ops 里；DEVICE_LOST 与旧 bool 语义一致地容忍。
            if(device)
            {
                const VkResult idle = hgl::render::vulkan::RunRawQueueOp(
                    device->GetSubmissionTracker(),device->GetGraphicsQueue(),
                    [this](){ return device->WaitIdleResult(); });
                if(idle!=VK_SUCCESS && idle!=VK_ERROR_DEVICE_LOST)
                    GLogWarning("[TestBufferSnapshotGPU] Teardown WaitIdle result=%d",(int)idle);
            }
            if(src) BufferLifecycleAccess::Destroy(src);
            if(cmd) delete cmd;
            if(queue) delete queue;
            if(device)
            {
                // R2-F：与宿主同一入口。先让设备自己走完阶段仲裁（唯一静默点在设备内），
                // 再析构；Blocked/Error 时仲裁器不会销毁任何 Vk 句柄，析构仍作兜底。
                live_before_close=hgl::render::vulkan::Device::GetLiveDeviceCount();
                // B-2 正向证据：设备存活且尚未 Close ⇒ 漏网宿主可被数出来
                unclosed_before_close=hgl::render::vulkan::Device::CountUnclosedLiveDevices();
                close_report=device->Close(hgl::render::vulkan::DeviceClosePolicy::Default());
                closed_terminal=close_report.IsTerminalSuccess();
                if(!closed_terminal)
                    GLogError(u8"TestBufferSnapshotGPU: 设备关闭未达终态：%s",
                              close_report.ToString().c_str());
            }
            if(device) delete device;   // 已达终态 ⇒ ~Device 只剩纯内存释放（幂等）
            live_after_delete=hgl::render::vulkan::Device::GetLiveDeviceCount();
            if(inst) delete inst;
            if(win) delete win;
        }
    };
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferSnapshotGPU"));
    hgl::debug::SetEnabled(hgl::debug::Channel::DebugBridge,true);

    Fixture f;
    if(!f.Setup())
    {
        GLogWarning(u8"TestBufferSnapshotGPU: 无可用窗口/Vulkan 设备，跳过 GPU 验收");
        f.Teardown();
        hgl::debug::ClearOverrides();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    // ── 1. A 正确性：Producer.after_record 快照必须是 A ─────────────────────
    {
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(MakeInput("SnapshotProducer",f.resource_id,f.generation),&err);
        CHECK(id,1);
        CHECK(f.RunFrame()!=0,1);
        CHECK(f.WaitSucceeded(id)==DSQ::RequestState::Succeeded,1);
        DSGPU::Stats stats{};
        DSGPU::GetStats(stats);
        CHECK(stats.copies_recorded>=1,1);
        CHECK(stats.staging_created>=1,1);
        CHECK(stats.members_published>=1,1);
        CHECK(f.CheckPublishedBytes(id,kPatternA),1);
        CHECK(DSQ::Release(id),1);
    }

    // ── 2. 边界顺序：Overwrite.after_record 快照必须是 B（不是提交后的最终值）──
    {
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(MakeInput("SnapshotOverwrite",f.resource_id,f.generation),&err);
        CHECK(id,2);
        CHECK(f.RunFrame()!=0,2);
        CHECK(f.WaitSucceeded(id)==DSQ::RequestState::Succeeded,2);
        CHECK(f.CheckPublishedBytes(id,kPatternB),2);
        CHECK(DSQ::Release(id),2);
    }

    // ── 3. 零开销：无活跃请求的帧不产生任何快照工作 ─────────────────────────
    {
        DSGPU::Stats before{};
        DSGPU::GetStats(before);
        CHECK(f.RunFrame()==0,3);
        DSGPU::Stats after{};
        DSGPU::GetStats(after);
        CHECK(after.copies_recorded==before.copies_recorded,3);
        CHECK(after.staging_created==before.staging_created,3);
        CHECK(after.members_published==before.members_published,3);
        CHECK(after.members_failed==before.members_failed,3);
        CHECK(after.members_retired==before.members_retired,3);
    }

    // ── 4. 栅栏环复用：累计提交数远超 fence_count=4，完成证明仍正确 ─────────
    for(int i=0;i<5;++i)
    {
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(MakeInput("SnapshotProducer",f.resource_id,f.generation),&err);
        CHECK(id,4);
        CHECK(f.RunFrame()!=0,4);
        CHECK(f.WaitSucceeded(id)==DSQ::RequestState::Succeeded,4);
        CHECK(f.CheckPublishedBytes(id,kPatternA),4);
        CHECK(DSQ::Release(id),4);
    }

    // ── 5. 在途取消：提交成功后取消 → 退休而非发布，不产生文件 ──────────────
    {
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(MakeInput("SnapshotProducer",f.resource_id,f.generation),&err);
        CHECK(id,5);
        DSGPU::Stats before{};
        DSGPU::GetStats(before);

        ++f.epoch;
        ++f.serial;
        f.cmd->Begin();
        f.scheduler.ResetFrame();
        CHECK(f.scheduler.AddComputePass("SnapshotProducer",nullptr,RecordUpdate,&f.ctx_a),5);
        CHECK(f.scheduler.AddComputePass("SnapshotOverwrite",nullptr,RecordUpdate,&f.ctx_b),5);
        const uint64_t token=DSGPU::BeginFrame(kWorld,f.epoch,f.serial,0,f.cmd);
        CHECK(token!=0,5);
        f.scheduler.Execute(f.cmd);
        f.cmd->End();
        const bool ok=f.queue->Submit(f.cmd,nullptr,0,nullptr,0);
        CHECK(ok,5);
        DSGPU::OnSubmit(f.cmd,f.queue,true);
        CHECK(DSQ::Cancel(id),5);
        DSGPU::EndFrame(token);   // 内部 Poll：已取消成员走退休路径

        DSQ::RequestState state=DSQ::RequestState::Empty;
        CHECK(f.WaitTerminal(id,state),5);
        CHECK(state==DSQ::RequestState::Cancelled,5);
        DSGPU::Stats after{};
        DSGPU::GetStats(after);
        CHECK(after.members_retired>before.members_retired,5);
        CHECK(after.members_published==before.members_published,5);
        CHECK(!Has(DSQ::GetStatusJSON(id),"\"file_name\""),5);
        CHECK(DSQ::Release(id),5);
    }

    // ── 6. 录制中止：已录制未提交即中止 → record_aborted 显式失败 ───────────
    {
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(MakeInput("SnapshotProducer",f.resource_id,f.generation),&err);
        CHECK(id,6);
        DSGPU::Stats before{};
        DSGPU::GetStats(before);

        const uint64_t token=f.RunFrame(false);   // 只录制，不提交
        CHECK(token!=0,6);
        DSGPU::OnRecordAborted(token);

        DSQ::RequestState state=DSQ::RequestState::Empty;
        CHECK(f.WaitTerminal(id,state),6);
        CHECK(state==DSQ::RequestState::Failed,6);
        CHECK(Has(DSQ::GetStatusJSON(id),"record_aborted"),6);
        DSGPU::Stats after{};
        DSGPU::GetStats(after);
        CHECK(after.members_failed>before.members_failed,6);
        CHECK(DSQ::Release(id),6);
    }

    // ── 7. Shutdown 排空：提交后不再 Poll，直接 Shutdown（queue-wait 证明）──
    {
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(MakeInput("SnapshotProducer",f.resource_id,f.generation),&err);
        CHECK(id,7);
        CHECK(f.RunFrame()!=0,7);
        DSGPU::Shutdown();
        DSQ::RequestState state=DSQ::RequestState::Empty;
        const char *state_err=nullptr;
        CHECK(DSQ::GetState(id,state,&state_err),7);
        if(state!=DSQ::RequestState::Succeeded)
            GLogError(u8"TestBufferSnapshotGPU: state=%d json=%s",
                      static_cast<int>(state),DSQ::GetStatusJSON(id).c_str());
        CHECK(state==DSQ::RequestState::Succeeded,7);
        CHECK(f.CheckPublishedBytes(id,kPatternA),7);
        CHECK(DSQ::Release(id),7);
    }

    // ── 8. 嵌套帧作用域：PrepareFrame→两个嵌套 BeginFrame/EndFrame→EndOuterFrame ──
    //    同 epoch；frame_count=1 不被内层 EndFrame 提前结算；各作用域成员保留自身 serial；
    //    占位 serial 绝不发布（每个作用域 BeginFrame 在录制前以真实 serial 校正帧身份）。
    {
        DSQ::RequestInput in{};
        in.world_id=kWorld;
        in.timeout_ms=10000;
        in.frame_count=1;
        in.point_count=2;
        SetPass(in.points[0].pass,"SnapshotProducer");
        in.points[0].boundary=DSQ::Boundary::After;
        in.points[0].occurrence=0;
        SetPass(in.points[1].pass,"SnapshotOverwrite");
        in.points[1].boundary=DSQ::Boundary::After;
        in.points[1].occurrence=0;
        in.buffer_count=1;
        in.buffers[0].resource_id=f.resource_id;
        in.buffers[0].generation=f.generation;
        in.buffers[0].offset=0;
        in.buffers[0].size=kBytes;
        const char *err=nullptr;
        const uint64_t id=DSQ::Request(in,&err);
        CHECK(id,8);

        const uint64_t nep=++f.epoch;
        DSGPU::Stats before{};
        DSGPU::GetStats(before);

        // 最外层入口：真实 serial 尚未确定（占位），仅建立外层帧上下文
        DSGPU::PrepareFrame(kWorld,nep,0,0);

        // 作用域 1（模拟 CSM 级联）：真实 serial=501
        f.cmd->Begin();
        f.scheduler.ResetFrame();
        CHECK(f.scheduler.AddComputePass("SnapshotProducer",nullptr,RecordUpdate,&f.ctx_a),8);
        const uint64_t t1=DSGPU::BeginFrame(kWorld,nep,501,1,f.cmd);
        CHECK(t1!=0,8);
        CHECK(f.scheduler.Execute(f.cmd),8);
        f.cmd->End();
        CHECK(f.queue->Submit(f.cmd,nullptr,0,nullptr,0),8);
        DSGPU::OnSubmit(f.cmd,f.queue,true);
        DSGPU::EndFrame(t1);   // 内层收口：弹出作用域，不关闭请求帧
        CHECK(f.queue->WaitQueue(),8);   // 等作用域 1 提交完成后再复用 cmd
        DSQ::RequestState mid{};
        CHECK(DSQ::GetState(id,mid,nullptr) && !IsTerminal(mid),8);   // frame_count=1 未提前结算

        // 作用域 2（模拟主帧）：真实 serial=502
        f.cmd->Begin();
        f.scheduler.ResetFrame();
        CHECK(f.scheduler.AddComputePass("SnapshotOverwrite",nullptr,RecordUpdate,&f.ctx_b),8);
        const uint64_t t2=DSGPU::BeginFrame(kWorld,nep,502,2,f.cmd);
        CHECK(t2!=0,8);
        CHECK(f.scheduler.Execute(f.cmd),8);
        f.cmd->End();
        CHECK(f.queue->Submit(f.cmd,nullptr,0,nullptr,0),8);
        DSGPU::OnSubmit(f.cmd,f.queue,true);
        DSGPU::EndFrame(t2);

        // 最外层收口：关闭请求帧并结算
        DSGPU::EndOuterFrame();
        CHECK(f.WaitSucceeded(id)==DSQ::RequestState::Succeeded,8);
        DSGPU::Stats after{};
        DSGPU::GetStats(after);
        CHECK(after.members_published>=before.members_published+2,8);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"world_frame_serial\":\"501\""),8);
        CHECK(Has(status,"\"world_frame_serial\":\"502\""),8);
        CHECK(!Has(status,"\"world_frame_serial\":\"1\","),8);   // 占位 serial 绝不发布
        CHECK(f.CheckPublishedBytes(id,kPatternA),8);        // 作用域 1 边界字节 = A
        CHECK(DSQ::Release(id),8);
    }

    {
        // 10. compute before 边界捕获回调前值：SnapshotOverwrite.before 应为 A
        //     （Producer 已写 A，Overwrite 回调尚未写 B），证明 before 先于回调。
        DSQ::RequestInput in{};
        in.world_id=kWorld;
        in.timeout_ms=10000;
        in.frame_count=1;
        in.point_count=1;
        SetPass(in.points[0].pass,"SnapshotOverwrite");
        in.points[0].boundary=DSQ::Boundary::Before;
        in.points[0].occurrence=0;
        in.buffer_count=1;
        in.buffers[0].resource_id=f.resource_id;
        in.buffers[0].generation=f.generation;
        in.buffers[0].offset=0;
        in.buffers[0].size=kBytes;
        const char *error=nullptr;
        const uint64_t id=DSQ::Request(in,&error);
        CHECK(id,10);
        CHECK(f.RunFrame()!=0,10);
        CHECK(f.WaitSucceeded(id)==DSQ::RequestState::Succeeded,10);
        CHECK(f.CheckPublishedBytes(id,kPatternA),10);
        CHECK(Has(DSQ::GetStatusJSON(id),"scheduler.compute.before_record"),10);
        CHECK(DSQ::Release(id),10);
    }

    {
        // 11. before/after 同次执行共享 occurrence：单请求双边界成员都落 occ0，
        //     序号不因双边界重复递增（否则 after 的 occ0 过滤落空 → Partial）。
        DSQ::RequestInput in{};
        in.world_id=kWorld;
        in.timeout_ms=10000;
        in.frame_count=1;
        in.point_count=2;
        SetPass(in.points[0].pass,"SnapshotOverwrite");
        in.points[0].boundary=DSQ::Boundary::Before;
        in.points[0].occurrence=0;
        SetPass(in.points[1].pass,"SnapshotOverwrite");
        in.points[1].boundary=DSQ::Boundary::After;
        in.points[1].occurrence=0;
        in.buffer_count=1;
        in.buffers[0].resource_id=f.resource_id;
        in.buffers[0].generation=f.generation;
        in.buffers[0].offset=0;
        in.buffers[0].size=kBytes;
        const char *error=nullptr;
        const uint64_t id=DSQ::Request(in,&error);
        CHECK(id,11);
        CHECK(f.RunFrame()!=0,11);
        CHECK(f.WaitSucceeded(id)==DSQ::RequestState::Succeeded,11);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"boundary\":\"before\""),11);
        CHECK(Has(status,"\"boundary\":\"after\""),11);
        CHECK(Has(status,"scheduler.compute.before_record"),11);
        CHECK(Has(status,"scheduler.compute.after_record"),11);
        CHECK(!Has(status,"\"occurrence_index\":1"),11);
        CHECK(DSQ::Release(id),11);
    }

    {
        // 12. 独立 compute 来源（ShadowCull 类）：手动驱动 RecordIndependentBefore/After，
        //     before 捕获 dispatch 前值(B)、after 捕获 dispatch 后值(A)；
        //     清单 pass_source=independent，边界明细 independent.compute.*_dispatch。
        DSQ::PointCapability cap{};
        SetPass(cap.pass,"IndepCull");
        cap.before_supported=true;
        cap.after_supported=true;
        cap.pass_type=DSQ::PassType::Compute;
        cap.pass_source=DSQ::PassSource::Independent;
        cap.owner_world=0;
        CHECK(DSQ::RegisterPoint(cap),12);

        DSQ::RequestInput in{};
        in.world_id=kWorld;
        in.timeout_ms=10000;
        in.frame_count=1;
        in.point_count=2;
        SetPass(in.points[0].pass,"IndepCull");
        in.points[0].boundary=DSQ::Boundary::Before;
        in.points[0].occurrence=0;
        SetPass(in.points[1].pass,"IndepCull");
        in.points[1].boundary=DSQ::Boundary::After;
        in.points[1].occurrence=0;
        in.buffer_count=1;
        in.buffers[0].resource_id=f.resource_id;
        in.buffers[0].generation=f.generation;
        in.buffers[0].offset=0;
        in.buffers[0].size=kBytes;
        const char *error=nullptr;
        const uint64_t id=DSQ::Request(in,&error);
        CHECK(id,12);

        ++f.epoch;
        ++f.serial;
        CHECK(f.cmd->Begin(),12);
        const uint64_t token=DSGPU::BeginFrame(kWorld,f.epoch,f.serial,f.serial%4,f.cmd);
        CHECK(token!=0,12);
        RecordUpdate(f.cmd,&f.ctx_b);                        // dispatch 前内容 = B
        DSGPU::RecordIndependentBefore(f.cmd,"IndepCull",0);
        RecordUpdate(f.cmd,&f.ctx_a);                        // dispatch 写入 A
        DSGPU::RecordIndependentAfter(f.cmd,"IndepCull",0);
        CHECK(f.cmd->End(),12);
        const bool ok=f.queue->Submit(f.cmd,nullptr,0,nullptr,0);
        DSGPU::OnSubmit(f.cmd,f.queue,ok);
        CHECK(ok,12);
        DSGPU::EndFrame(token);
        CHECK(f.WaitSucceeded(id)==DSQ::RequestState::Succeeded,12);
        CHECK(f.CheckPublishedBytes(id,kPatternB),12);    // 首成员为 before=B
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"pass_source\":\"independent\""),12);
        CHECK(Has(status,"independent.compute.before_dispatch"),12);
        CHECK(Has(status,"independent.compute.after_dispatch"),12);
        CHECK(!Has(status,"\"occurrence_index\":1"),12);
        CHECK(DSQ::Release(id),12);
    }

    {
        // 13. 多 occurrence（级联）：同一 pass 一帧内执行两次，kOccurrenceAll 展开为
        //     occ0/occ1 两个成员，分别捕获两次执行后的值(A/B)，同边界不同执行序号。
        DSQ::PointCapability cap{};
        SetPass(cap.pass,"Cascade");
        cap.after_supported=true;
        cap.pass_type=DSQ::PassType::Compute;
        cap.pass_source=DSQ::PassSource::Scheduler;
        cap.owner_world=kWorld;
        CHECK(DSQ::RegisterPoint(cap),13);

        DSQ::RequestInput in{};
        in.world_id=kWorld;
        in.timeout_ms=10000;
        in.frame_count=1;
        in.point_count=1;
        SetPass(in.points[0].pass,"Cascade");
        in.points[0].boundary=DSQ::Boundary::After;
        in.points[0].occurrence=DSQ::kOccurrenceAll;
        in.buffer_count=1;
        in.buffers[0].resource_id=f.resource_id;
        in.buffers[0].generation=f.generation;
        in.buffers[0].size=kBytes;
        const char *error=nullptr;
        const uint64_t id=DSQ::Request(in,&error);
        CHECK(id,13);

        ++f.epoch;
        ++f.serial;
        CHECK(f.cmd->Begin(),13);
        const uint64_t token=DSGPU::BeginFrame(kWorld,f.epoch,f.serial,f.serial%4,f.cmd);
        CHECK(token!=0,13);
        RecordUpdate(f.cmd,&f.ctx_a);
        DSGPU::RecordComputeAfter(f.cmd,"Cascade",0);        // occ0 = A
        RecordUpdate(f.cmd,&f.ctx_b);
        DSGPU::RecordComputeAfter(f.cmd,"Cascade",0);        // occ1 = B
        CHECK(f.cmd->End(),13);
        const bool ok=f.queue->Submit(f.cmd,nullptr,0,nullptr,0);
        DSGPU::OnSubmit(f.cmd,f.queue,ok);
        CHECK(ok,13);
        DSGPU::EndFrame(token);
        CHECK(f.WaitSucceeded(id)==DSQ::RequestState::Succeeded,13);
        CHECK(f.CheckPublishedBytes(id,kPatternA),13);       // 首成员 occ0=A
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"occurrence_index\":0"),13);
        CHECK(Has(status,"\"occurrence_index\":1"),13);
        CHECK(DSQ::Release(id),13);
    }

    {
        // 14. 多资源：单请求两个缓冲，同一点同一边界展开为每缓冲一个成员，各自独立回读。
        hgl::render::vulkan::Buffer *src2=f.device->CreateBuffer(
            hgl::render::vulkan::ObjectNameBuilder("SnapshotTestSrc2"),
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes,kBytes,nullptr,hgl::render::vulkan::BufferAllocPolicy::GPUOnly,
            hgl::render::vulkan::SharingMode::Exclusive);
        CHECK(src2!=nullptr,14);
        const uint64_t rid2=DCQ::RegisterBuffer(src2,"SnapshotTest.Src2",0,0,0,false,kWorld);
        CHECK(rid2!=0,14);
        hgl::render::vulkan::CaptureBufferInfo info2{};
        CHECK(DCQ::GetBufferInfo(rid2,info2),14);

        DSQ::RequestInput in{};
        in.world_id=kWorld;
        in.timeout_ms=10000;
        in.frame_count=1;
        in.point_count=1;
        SetPass(in.points[0].pass,"SnapshotProducer");
        in.points[0].boundary=DSQ::Boundary::After;
        in.points[0].occurrence=0;
        in.buffer_count=2;
        in.buffers[0].resource_id=f.resource_id;
        in.buffers[0].generation=f.generation;
        in.buffers[0].size=kBytes;
        in.buffers[1].resource_id=rid2;
        in.buffers[1].generation=info2.generation;
        in.buffers[1].size=kBytes;
        const char *error=nullptr;
        const uint64_t id=DSQ::Request(in,&error);
        CHECK(id,14);

        ++f.epoch;
        ++f.serial;
        CHECK(f.cmd->Begin(),14);
        const uint64_t token=DSGPU::BeginFrame(kWorld,f.epoch,f.serial,f.serial%4,f.cmd);
        CHECK(token!=0,14);
        VkCommandBuffer vk=*f.cmd;
        vkCmdUpdateBuffer(vk,src2->GetBuffer(),0,kBytes,f.ctx_b.pattern);   // src2 = B
        f.scheduler.ResetFrame();
        CHECK(f.scheduler.AddComputePass("SnapshotProducer",nullptr,RecordUpdate,&f.ctx_a),14);
        CHECK(f.scheduler.Execute(f.cmd),14);              // src=A，after 钩子录制两缓冲
        CHECK(f.cmd->End(),14);
        const bool ok=f.queue->Submit(f.cmd,nullptr,0,nullptr,0);
        DSGPU::OnSubmit(f.cmd,f.queue,ok);
        CHECK(ok,14);
        DSGPU::EndFrame(token);
        CHECK(f.WaitSucceeded(id)==DSQ::RequestState::Succeeded,14);
        CHECK(f.CheckPublishedBytes(id,kPatternA),14);       // 首成员 src=A
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        char needle[64];
        ::snprintf(needle,sizeof(needle),"\"resource_id\":\"%llu\"",
                   static_cast<unsigned long long>(rid2));
        CHECK(Has(status,needle),14);                        // 第二成员 src2 也在清单
        CHECK(DSQ::Release(id),14);
        DCQ::UnregisterTarget(rid2);
        BufferLifecycleAccess::Destroy(src2);
    }

    {
        // 15. 有限连续帧：frame_count=2，跨两次真实提交逐帧起帧/关闭，
        //     两帧成员都发布后才结算 Succeeded；成员携带各自 frame_index。
        DSQ::RequestInput in{};
        in.world_id=kWorld;
        in.timeout_ms=10000;
        in.frame_count=2;
        in.point_count=1;
        SetPass(in.points[0].pass,"SnapshotProducer");
        in.points[0].boundary=DSQ::Boundary::After;
        in.points[0].occurrence=0;
        in.buffer_count=1;
        in.buffers[0].resource_id=f.resource_id;
        in.buffers[0].generation=f.generation;
        in.buffers[0].size=kBytes;
        const char *error=nullptr;
        const uint64_t id=DSQ::Request(in,&error);
        CHECK(id,15);

        CHECK(f.RunFrame()!=0,15);                           // frame0
        CHECK(f.queue->WaitQueue(),15);                      // 复用 cmd 前等待上一提交完成
        DSQ::RequestState mid=DSQ::RequestState::Empty;
        DSQ::GetState(id,mid,nullptr);
        CHECK(!IsTerminal(mid),15);                          // 仅一帧关闭，尚未结算
        CHECK(f.RunFrame()!=0,15);                           // frame1
        CHECK(f.WaitSucceeded(id)==DSQ::RequestState::Succeeded,15);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"frame_index\":0"),15);
        CHECK(Has(status,"\"frame_index\":1"),15);
        CHECK(DSQ::Release(id),15);
    }

    {
        // 16. 同边界分块：>4MiB 缓冲在单一 after 边界拆成 2 块（4MiB + 256B），
        //     两块同 occurrence/边界、各自独立 vkCmdCopyBuffer 与回读，chunk_count=2。
        const uint64_t big_bytes=DSQ::kMaxChunkBytes+256;
        hgl::render::vulkan::Buffer *big=f.device->CreateBuffer(
            hgl::render::vulkan::ObjectNameBuilder("SnapshotTestBig"),
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            big_bytes,big_bytes,nullptr,hgl::render::vulkan::BufferAllocPolicy::GPUOnly,
            hgl::render::vulkan::SharingMode::Exclusive);
        CHECK(big!=nullptr,16);
        const uint64_t ridb=DCQ::RegisterBuffer(big,"SnapshotTest.Big",0,0,0,false,kWorld);
        CHECK(ridb!=0,16);
        hgl::render::vulkan::CaptureBufferInfo infob{};
        CHECK(DCQ::GetBufferInfo(ridb,infob),16);

        DSQ::PointCapability cap{};
        SetPass(cap.pass,"BigBuf");
        cap.after_supported=true;
        cap.pass_type=DSQ::PassType::Compute;
        cap.pass_source=DSQ::PassSource::Scheduler;
        cap.owner_world=kWorld;
        CHECK(DSQ::RegisterPoint(cap),16);

        DSQ::RequestInput in{};
        in.world_id=kWorld;
        in.timeout_ms=20000;
        in.frame_count=1;
        in.point_count=1;
        SetPass(in.points[0].pass,"BigBuf");
        in.points[0].boundary=DSQ::Boundary::After;
        in.points[0].occurrence=0;
        in.buffer_count=1;
        in.buffers[0].resource_id=ridb;
        in.buffers[0].generation=infob.generation;
        in.buffers[0].size=big_bytes;
        const char *error=nullptr;
        const uint64_t id=DSQ::Request(in,&error);
        CHECK(id,16);

        // vkCmdUpdateBuffer 单次上限 65536，循环写满 0xCC
        static uint8_t fill[65536];
        for(uint32_t i=0;i<sizeof(fill);++i) fill[i]=0xCC;
        ++f.epoch;
        ++f.serial;
        CHECK(f.cmd->Begin(),16);
        const uint64_t token=DSGPU::BeginFrame(kWorld,f.epoch,f.serial,f.serial%4,f.cmd);
        CHECK(token!=0,16);
        VkCommandBuffer vk=*f.cmd;
        uint64_t off=0;
        while(off<big_bytes)
        {
            const uint64_t n=(big_bytes-off)<sizeof(fill)?(big_bytes-off):sizeof(fill);
            vkCmdUpdateBuffer(vk,big->GetBuffer(),off,n,fill);
            off+=n;
        }
        DSGPU::RecordComputeAfter(f.cmd,"BigBuf",0);
        CHECK(f.cmd->End(),16);
        const bool ok=f.queue->Submit(f.cmd,nullptr,0,nullptr,0);
        DSGPU::OnSubmit(f.cmd,f.queue,ok);
        CHECK(ok,16);
        DSGPU::EndFrame(token);
        CHECK(f.WaitSucceeded(id)==DSQ::RequestState::Succeeded,16);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"\"chunk_count\":2"),16);
        CHECK(Has(status,"\"chunk_index\":0"),16);
        CHECK(Has(status,"\"chunk_index\":1"),16);
        char rel[512]{};
        CHECK(ExtractStringField(status,"file_name",rel,sizeof(rel)),16);
        char path[768];
        ::snprintf(path,sizeof(path),".ulre-captures/%s",rel);
        uint8_t head[256]{};
        CHECK(ReadFileBytes(path,head,sizeof(head))==256,16);
        bool cc=true;
        for(uint32_t i=0;i<256;++i) if(head[i]!=0xCC) cc=false;
        CHECK(cc,16);                                        // 首块前 256 字节 = 0xCC
        CHECK(DSQ::Release(id),16);
        DCQ::UnregisterTarget(ridb);
        BufferLifecycleAccess::Destroy(big);
    }

    {
        // 17. 多队列包装（P3-5）：不同 Queue 提交产生不同 queue_token，
        //     成员清单按提交队列区分；fence ring slot 复用已由段 4 覆盖。
        hgl::render::vulkan::Queue *q2=f.device->CreateQueue(
            hgl::render::vulkan::ObjectNameBuilder("SnapshotTestQueue2"),4);
        CHECK(q2!=nullptr,17);

        DSQ::RequestInput in{};
        in.world_id=kWorld;
        in.timeout_ms=10000;
        in.frame_count=1;
        in.point_count=1;
        SetPass(in.points[0].pass,"SnapshotProducer");
        in.points[0].boundary=DSQ::Boundary::After;
        in.points[0].occurrence=0;
        in.buffer_count=1;
        in.buffers[0].resource_id=f.resource_id;
        in.buffers[0].generation=f.generation;
        in.buffers[0].size=kBytes;
        const char *error=nullptr;
        const uint64_t id1=DSQ::Request(in,&error);
        CHECK(id1,17);
        CHECK(f.RunFrame()!=0,17);                           // q1 提交
        CHECK(f.WaitSucceeded(id1)==DSQ::RequestState::Succeeded,17);
        char tok1[64]{};
        CHECK(ExtractStringField(DSQ::GetStatusJSON(id1),"queue_token",tok1,sizeof(tok1)),17);
        CHECK(DSQ::Release(id1),17);

        const uint64_t id2=DSQ::Request(in,&error);
        CHECK(id2,17);
        ++f.epoch;
        ++f.serial;
        CHECK(f.cmd->Begin(),17);
        const uint64_t token=DSGPU::BeginFrame(kWorld,f.epoch,f.serial,f.serial%4,f.cmd);
        CHECK(token!=0,17);
        f.scheduler.ResetFrame();
        CHECK(f.scheduler.AddComputePass("SnapshotProducer",nullptr,RecordUpdate,&f.ctx_a),17);
        CHECK(f.scheduler.Execute(f.cmd),17);
        CHECK(f.cmd->End(),17);
        const bool ok=q2->Submit(f.cmd,nullptr,0,nullptr,0);  // q2 提交
        DSGPU::OnSubmit(f.cmd,q2,ok);
        CHECK(ok,17);
        DSGPU::EndFrame(token);
        CHECK(f.WaitSucceeded(id2)==DSQ::RequestState::Succeeded,17);
        char tok2[64]{};
        CHECK(ExtractStringField(DSQ::GetStatusJSON(id2),"queue_token",tok2,sizeof(tok2)),17);
        CHECK(::strcmp(tok1,tok2)!=0,17);                    // 不同队列 ⇒ 不同 token
        CHECK(DSQ::Release(id2),17);
        delete q2;
    }

    {
        // 18. 资源代次改变（P3-5）：请求冻结后代次被 Bump，录制时重校验失败，
        //     成员 resource_generation_changed，整单 Failed（绝不拷贝过期资源）。
        DSQ::RequestInput in{};
        in.world_id=kWorld;
        in.timeout_ms=10000;
        in.frame_count=1;
        in.point_count=1;
        SetPass(in.points[0].pass,"SnapshotProducer");
        in.points[0].boundary=DSQ::Boundary::After;
        in.points[0].occurrence=0;
        in.buffer_count=1;
        in.buffers[0].resource_id=f.resource_id;
        in.buffers[0].generation=f.generation;
        in.buffers[0].size=kBytes;
        const char *error=nullptr;
        const uint64_t id=DSQ::Request(in,&error);
        CHECK(id,18);
        DCQ::BumpBufferGeneration(f.resource_id);            // 冻结代次失效
        // Queued 请求在资源代次变更时立即失败；无活动请求 ⇒ 起帧零快照 GPU 工作
        CHECK(f.RunFrame()==0,18);
        DSQ::RequestState st=DSQ::RequestState::Empty;
        CHECK(f.WaitTerminal(id,st),18);
        CHECK(st==DSQ::RequestState::Failed,18);
        const hgl::AnsiString status=DSQ::GetStatusJSON(id);
        CHECK(Has(status,"resource_generation_changed"),18);
        CHECK(DSQ::Release(id),18);
    }

    CHECK(!f.queue->IsDeviceLost(),9);

    f.Teardown();

    // 19. 自建宿主的关闭仲裁（R2-F，§5「多上下文/多宿主」与「正常关闭」行的第二宿主）：
    //     本夹具不经 AppFramework，必须与宿主走同一 Device::Close() 入口并收敛到
    //     终态；活动设备表随析构回落，且进程内不再留下未仲裁的设备（B-2 可发现化）。
    CHECK(f.closed_terminal,19);
    CHECK(f.close_report.status==hgl::render::vulkan::DeviceCloseStatus::Closed,19);
    CHECK(f.close_report.stage==hgl::render::vulkan::DeviceCloseStage::DestroyDevice,19);
    CHECK(f.live_before_close>=1,19);
    CHECK(f.unclosed_before_close>=1,19);
    CHECK(f.live_after_delete+1==f.live_before_close,19);
    CHECK(hgl::render::vulkan::Device::CountUnclosedLiveDevices()==0,19);

    hgl::debug::ClearOverrides();
    GLogInfo(u8"TestBufferSnapshotGPU: 全部 GPU 验收通过");
    return 0;
}
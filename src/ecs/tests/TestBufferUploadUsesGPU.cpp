// TestBufferUploadUsesGPU.cpp —— rhp-buffer-uses：生产上传队列的真机证据交接
//
// 判据不是「掩码/字段存在」，而是**生产 GpuUploadQueue 真的把命令提交出去、
// 真的读写了目标缓冲，并且把源/目标的用途证据准确交接**：
//   1) 走 EnqueueBufferCopy → Update 的真实生产路径（不是自建提交器）；
//   2) 完成回调里核对真实 token、用途登记、依赖闭包、提交证明；
//   3) 映射目标逐 uint32 比对内容 —— 命令确实写进了目标；
//   4) 连续多轮（> kResourceUseSetMaxSubmits）复用同一命令缓冲仍收敛；
//   5) Immediate 同步路径同样交接证据；
//   6) 用生产故障注入点确定性触发「确定未提交」与「结果不可判定」，
//      核对 discard 协议、lane 信号不落地、staging 保守保活。
//
// 为什么必须有真机这一段：用途登记/三态交接在纯 CPU 侧只能钉源码契约，
// 「命令是否真的执行、staging 是否真的还被 GPU 读」只有真实设备能证。
// VKBufferReadback 自带 fence + vkQueueWaitIdle，用它做上传会绕过凭据链，
// 所以这里只用生产上传队列；读回仅在核对 IBO 内容时作为观测手段。
//
// 全程开标准 validation（lunarg + khronos）：日志出现 Validation Error 即不通过。
//
// 运行：`TestBufferUploadUsesGPU`，退出码 0 = 全部通过；无设备环境时自行跳过。

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/render/vulkan/buffer/IndexBuffer.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/DeviceMemory.h>
#include <hgl/scene/module/GpuUploadQueue.h>
#include <hgl/scene/module/GpuUploadTask.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstdint>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }

    constexpr uint32_t   kIndexCount = 256;
    constexpr VkDeviceSize kBytes    = VkDeviceSize(kIndexCount) * sizeof(uint32_t);

    /// 完成回调里抓下来的证据快照（任务随后会被上层销毁，必须当场取走）。
    struct Completion
    {
        int                  calls              = 0;
        UploadTaskState      state              = UploadTaskState::Queued;
        GpuSubmissionToken   token;
        bool                 uses_recorded      = false;
        bool                 completion_reported = false;
        bool                 settled            = false;
        bool                 submit_unknown     = false;
        ResourceIdentity    src_key;
        ResourceIdentity    dst_key;
        ResourceUseSetReport report;
        bool                 report_valid       = false;
        // 依赖闭包必须按「目标用途的 deps 里真的有源」来证明：
        // report.deps_recorded 只统计「因依赖而自动补登记」的用途，
        // 源已被显式登记时它恒为 0，不能拿来当依赖边是否存在的判据。
        uint32_t             dst_dep_count      = 0;
        bool                 dst_dep_has_src    = false;
        ResourceUsage        src_usage          = ResourceUsage::Write;
        ResourceUsage        dst_usage          = ResourceUsage::Read;
        uint32_t             dst_closure        = 0;
        bool                 usage_query_ok     = false;
    };

    void OnComplete(GpuUploadTask *task, void *user)
    {
        Completion *c = static_cast<Completion *>(user);
        if (!c || !task)
            return;

        ++c->calls;
        c->state               = task->state;
        c->token               = task->submission_token;
        c->uses_recorded       = task->uses_recorded;
        c->completion_reported = task->completion_reported;
        c->settled             = task->settled;
        c->submit_unknown      = task->submit_unknown;
        c->src_key             = task->src_key;
        c->dst_key             = task->dst_key;

        if (task->submit_cmd_buf)
        {
            ResourceUseSet &us = task->submit_cmd_buf->GetUseSet();
            us.GetReport(c->report);
            c->report_valid = true;

            uint32_t src_closure = 0;
            uint32_t dst_closure = 0;
            const bool src_ok = us.QueryUse(c->src_key, c->src_usage, src_closure);
            const bool dst_ok = us.QueryUse(c->dst_key, c->dst_usage, dst_closure);
            c->usage_query_ok = src_ok && dst_ok;
            c->dst_closure    = dst_closure;

            for (uint32_t i = 0; i < us.GetUseSlotCount(); ++i)
            {
                ResourceUseSet::Use u{};
                if (!us.GetUseSnapshot(static_cast<int>(i),u) || !u.active || !SameResourceIdentity(u.key,c->dst_key))
                    continue;

                c->dst_dep_count = u.dep_count;
                for (uint32_t d = 0; d < u.dep_count; ++d)
                {
                    if (SameResourceIdentity(u.deps[d],c->src_key))
                        c->dst_dep_has_src = true;
                }
                break;
            }
        }
    }

    struct Fixture
    {
        Window         *win    = nullptr;
        Instance *inst   = nullptr;
        Device   *device = nullptr;

        // 仅用于「把 IBO 内容搬出来核对」的观测通道，不参与被测上传路径。
        Queue     *obs_queue = nullptr;
        RenderCmdBuffer *obs_cmd   = nullptr;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestBufferUploadUsesGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            inst = CreateInstance(U8_TEXT("TestBufferUploadUsesGPU"), nullptr, &cili);
            if (!inst)
                return false;

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            obs_queue = device->CreateQueue(ObjectNameBuilder("UploadUsesObsQueue"), 4);
            obs_cmd   = device->CreateRenderCommandBuffer(ObjectNameBuilder("UploadUsesObsCmd"));

            return obs_queue != nullptr && obs_cmd != nullptr;
        }

        void Teardown()
        {
            SubmissionFaults::Clear();

            if (device)
            {
                RunRawQueueOp(device->GetSubmissionTracker(), device->GetGraphicsQueue(),
                              [this] { return device->WaitIdleResult(); });
            }

            if (obs_cmd)   { delete obs_cmd;   obs_cmd   = nullptr; }
            if (obs_queue) { delete obs_queue; obs_queue = nullptr; }

            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功（缓冲已全部归还）");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }

            if (inst) { delete inst; inst = nullptr; }
            if (win)  { delete win;  win  = nullptr; }
        }
    };

    void FillPattern(uint32_t *out, const uint32_t seed)
    {
        for (uint32_t i = 0; i < kIndexCount; ++i)
            out[i] = (0xA5000000u ^ (i * 2654435761u)) + seed;
    }

    /// 反复驱动生产 Update，直到谓词成立或超时。返回实际迭代次数（-1 = 超时）。
    template<typename Pred>
    int Drive(GpuUploadQueue &upload, Pred pred, const int max_iters = 2000)
    {
        for (int i = 0; i < max_iters; ++i)
        {
            upload.Update();
            if (pred())
                return i;
            SleepSecond(0.001);
        }
        return -1;
    }

    /// 失败路径的资源回收槽。
    ///
    /// 仍在飞的任务持有源/目标的裸指针，队列析构期还会回调调用方上下文；
    /// 因此这些资源只能在**队列析构之后**销毁。本槽由 main 在队列作用域之前声明，
    /// 因而比队列活得久。
    struct DeferredBuffers
    {
        ValueArray<BufferOwner *> buffers;

        void Add(BufferOwner *b) { if (b) buffers.Add(b); }
        int  GetCount()    const { return buffers.GetCount(); }

        void ReleaseAll()
        {
            for (int i = 0; i < buffers.GetCount(); ++i)
                BufferLifecycleAccess::Destroy(buffers[i]);

            buffers.Clear();
        }

        ~DeferredBuffers() { ReleaseAll(); }
    };

    /**
     * 一轮上传的资源作用域。
     *
     * 判据成立时 `Release()` 立即归还；任何提前返回、超时或未证明路径都由析构
     * 把资源转交 `DeferredBuffers`，等到队列析构之后才销毁。这样既不会让在飞任务
     * 看到已释放的源/目标，也不会让队列析构期的回调写进已返回的栈帧。
     *
     * 入队成功后 staging 归队列所有（`owns_staging=true`），必须 `Disown` 后再退出，
     * 否则会和 `~GpuUploadTask` 双重释放。
     */
    class RoundBuffers
    {
        DeferredBuffers          *sink = nullptr;
        ValueArray<BufferOwner *> owned;
        bool                      released = false;

        void HandOff()
        {
            if (sink)
            {
                for (int i = 0; i < owned.GetCount(); ++i)
                    sink->Add(owned[i]);
            }

            owned.Clear();
            sink     = nullptr;
            released = true;
        }

    public:

        explicit RoundBuffers(DeferredBuffers &s) : sink(&s) {}
        ~RoundBuffers() { if (!released) HandOff(); }

        BufferOwner *Own(BufferOwner *b)
        {
            if (b)
                owned.Add(b);

            return b;
        }

        /// 所有权已转交队列：本作用域不再负责销毁，也不再交给回收槽。
        void Disown(BufferOwner *b)
        {
            for (int i = 0; i < owned.GetCount(); ++i)
            {
                if (owned[i] == b)
                {
                    owned[i] = nullptr;
                    return;
                }
            }
        }

        /// 证据已闭合：立即归还调用方持有的资源。
        void Release()
        {
            for (int i = 0; i < owned.GetCount(); ++i)
                BufferLifecycleAccess::Destroy(owned[i]);

            owned.Clear();
            released = true;
        }
    };

    bool WaitProven(Queue &queue, const GpuSubmissionToken &token)
    {
        if (!token.IsValid())
            return false;

        for (int i = 0; i < 500; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.01);
        }
        return false;
    }

    /// 把 host-visible 目标映射出来逐字比对。
    bool VerifyContents(Buffer &dst, const uint32_t *expect, const char *tag)
    {
        DeviceMemory *mem    = dst.GetMemory();
        uint32_t     *mapped = mem ? static_cast<uint32_t *>(mem->Map(0, kBytes)) : nullptr;

        if (!Check(mapped != nullptr, "读回目标必须可映射"))
            return false;

        mem->InvalidateMapped();

        bool ok = true;
        for (uint32_t i = 0; i < kIndexCount; ++i)
        {
            if (mapped[i] != expect[i])
            {
                ok = false;
                GLogError(u8"[FAIL] %s 第 %u 个字读回 %u，期望 %u", tag, i, mapped[i], expect[i]);
                break;
            }
        }
        mem->Unmap();

        return Check(ok, "生产上传必须把内容原样写进目标缓冲");
    }

    /**
     * 一轮「正常优先级 + Update 驱动」的完整闭环。
     * 目标用 host-visible 缓冲，便于直接证明「命令真的写了目标」。
     */
    bool RunUpdateRound(Fixture &f, GpuUploadQueue &upload, DeferredBuffers &deferred,
                        Completion &c, const uint32_t seed, const char *tag)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, seed);

        RoundBuffers res(deferred);

        Buffer *staging = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder(tag), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        if (!Check(staging != nullptr, "staging 源缓冲必须创建成功"))
            return false;

        Buffer *target = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadUsesTarget"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, nullptr, BufferAllocPolicy::Readback)));
        if (!Check(target != nullptr, "目标缓冲必须创建成功"))
            return false;

        // 身份必须在登记之前就确定，且两块缓冲互不相同。
        const ResourceIdentity expect_src = staging->GetResourceIdentity();
        const ResourceIdentity expect_dst = target->GetResourceIdentity();
        Check(IsUsableResourceIdentity(expect_src) && IsUsableResourceIdentity(expect_dst), "BufferOwner 身份必须结构有效");
        Check(!SameResourceIdentity(expect_src,expect_dst), "不同缓冲的身份必须互不相同");

        const uint64_t lane_before = upload.GetUploadLaneValue();

        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, target, 0, kBytes,
                                                     UploadPriority::Normal, OnComplete, &c, true);
        if (!Check(id != 0, "生产入队必须返回有效任务号"))
            return false;

        // 入队成功 ⇒ staging 归队列所有：调用方既不销毁也不再转交回收槽。
        res.Disown(staging);

        if (!Check(Drive(upload, [&c] { return c.calls > 0; }) >= 0,
                   "生产 Update 必须在有限步内收敛出完成回调"))
            return false;   // 超时：任务仍可能在飞，源/目标交给 deferred，队列析构后才回收

        Check(c.calls == 1, "完成回调必须恰好一次");
        Check(c.state == UploadTaskState::Completed, "成功上传的终态必须是 Completed");

        // ── 成功证据交接 ──
        Check(c.uses_recorded, "源/目标用途必须已登记");
        Check(c.completion_reported, "完成必须已按真实凭据回报给用途集合");
        Check(!c.submit_unknown, "成功提交不得被标成不可判定");
        Check(c.token.IsValid(), "成功提交必须交出有效 token（不是试点专用假 token）");
        Check(SameResourceIdentity(c.src_key,expect_src), "登记的源身份必须就是 staging");
        Check(SameResourceIdentity(c.dst_key,expect_dst), "登记的目标身份必须就是目标缓冲");

        if (Check(c.report_valid, "必须能取到命令单元的用途集合报告"))
        {
            Check(c.report.uses_acquired == 2u, "源 Read + 目标 Write 共两个用途槽");
            Check(c.report.uses_active == 2u, "可重提交命令单元在证明完成后仍保活到所有者重置");
            Check(c.usage_query_ok, "源与目标都必须能按身份查回用途");
            Check(c.src_usage == ResourceUsage::Read, "源必须登记为 Read");
            Check(c.dst_usage == ResourceUsage::Write, "目标必须登记为 Write（独占）");
            Check(c.dst_dep_count >= 1u, "目标用途必须带依赖边");
            Check(c.dst_dep_has_src, "目标的依赖边必须指向源缓冲");
            Check(c.dst_closure >= 2u, "目标用途的闭包必须覆盖源与自身");
            Check(c.report.closure_max >= 2u, "目标用途的闭包必须覆盖源与自身");
            Check(c.report.submits_bound == 1u, "必须绑定恰好一次真实提交");
            Check(c.report.submits_proven == 1u, "该次提交必须已证明完成");
            Check(c.report.submits_live == 0u, "证明完成后不得再算在飞");
            Check(c.report.uses_rejected == 0u, "正常路径不得有用途被拒");
            Check(c.report.uses_unproven == 0u, "正常路径不得有不可证明用途");
            Check(c.report.state == ResourceUseSetState::Submitted,
                  "回报完成后集合应停在 Submitted，等待下一次 Begin 的所有者重置");
        }

        Check(upload.GetUploadLaneValue() == lane_before + 1,
              "成功提交必须把 lane 信号值推进恰好一格");

        const bool contents_ok = VerifyContents(*target, pattern, tag);

        res.Release();      // 证据闭合：立即归还调用方持有的目标缓冲
        return contents_ok;
    }

    /// Immediate 优先级：Enqueue 内部同步完成，证据同样必须交接。
    bool RunImmediateRound(Fixture &f, GpuUploadQueue &upload, DeferredBuffers &deferred,
                           Completion &c)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 77u);

        RoundBuffers res(deferred);

        Buffer *staging = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadUsesImmSrc"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        Buffer *target = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadUsesImmDst"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, nullptr, BufferAllocPolicy::Readback)));
        if (!Check(staging != nullptr && target != nullptr, "Immediate 轮两块缓冲必须创建成功"))
            return false;

        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, target, 0, kBytes,
                                                     UploadPriority::Immediate, OnComplete, &c, true);
        if (!Check(id != 0, "Immediate 入队必须返回有效任务号"))
            return false;

        res.Disown(staging);

        if (!Check(c.calls == 1, "Immediate 必须在 Enqueue 内同步回调恰好一次"))
            return false;   // 没有拿到终态：任务可能仍在飞，资源交给回收槽

        Check(c.state == UploadTaskState::Completed, "Immediate 终态必须是 Completed");
        Check(c.token.IsValid(), "Immediate 同样必须交出真实 token");
        Check(c.completion_reported, "Immediate 同步路径必须回报完成（否则 CB 重用会被拒）");
        Check(c.report_valid && c.report.submits_proven == 1u,
              "Immediate 的提交必须已证明完成");

        const bool ok = VerifyContents(*target, pattern, "Immediate");

        res.Release();
        return ok;
    }

    /// 真实几何 IBO 作为目标：生产上传写入后，用观测通道把内容搬出来核对。
    bool RunIboRound(Fixture &f, GpuUploadQueue &upload, DeferredBuffers &deferred, Completion &c)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 4242u);

        RoundBuffers res(deferred);

        IndexBuffer *ibo = static_cast<IndexBuffer *>(res.Own(f.device->CreateIndexBuffer(
            ObjectNameBuilder("UploadUsesIBO"), IndexType::U32, kIndexCount, pattern,
            BufferAllocPolicy::GPUDeviceLocal)));
        if (!Check(ibo != nullptr, "GPUDeviceLocal IBO 必须创建成功"))
            return false;

        // 内容镜像只允许在「整条分配」上声明：偏移 0 且范围恰为 count*stride。
        Check(ibo->IsWholeAllocation(),
              "独占 IBO 必须报告整条分配（否则捕获的局部字节会被当成全量）");
        Check(ibo->GetContentSource().NextVersion() == 1,
              "尚无内容时下一个版本必须是 1（0 永远不是合法版本）");

        Buffer *staging = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadUsesIboSrc"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        if (!Check(staging != nullptr, "IBO 轮的 staging 必须创建成功"))
            return false;

        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, ibo, 0, kBytes,
                                                     UploadPriority::Normal, OnComplete, &c, true);
        if (!Check(id != 0, "IBO 入队必须返回有效任务号"))
            return false;

        res.Disown(staging);

        if (!Check(Drive(upload, [&c] { return c.calls > 0; }) >= 0, "IBO 上传必须收敛"))
            return false;

        Check(c.state == UploadTaskState::Completed, "IBO 上传终态必须是 Completed");
        Check(SameResourceIdentity(c.dst_key,ibo->GetResourceIdentity()),
              "登记的目标身份必须就是这块 IBO");
        Check(c.completion_reported, "IBO 上传必须回报完成");

        // 观测通道：IBO → host-visible，走生产 Queue 提交并证明完成。
        Buffer *readback = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadUsesIboRead"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, nullptr, BufferAllocPolicy::Readback)));
        if (!Check(readback != nullptr, "IBO 读回缓冲必须创建成功"))
            return false;

        bool contents_ok = false;
        const VkCommandBuffer cb = VkCommandBuffer(*f.obs_cmd);
        if (Check(f.obs_cmd->Begin(), "观测命令缓冲必须可开始录制"))
        {
            VkBufferCopy region{};
            region.size = kBytes;
            vkCmdCopyBuffer(cb, ibo->GetBuffer(), readback->GetBuffer(), 1, &region);

            if (Check(f.obs_cmd->End(), "观测命令缓冲必须可结束录制"))
            {
                const SubmitResult res = f.obs_queue->SubmitDetailed(f.obs_cmd, nullptr, 0, nullptr, 0);
                if (Check(res.IsSubmitted(), "观测 copy 提交必须成功")
                    && Check(WaitProven(*f.obs_queue, res.token), "观测 token 必须可证明完成"))
                {
                    contents_ok = VerifyContents(*readback, pattern, "IBO");
                }
            }
        }

        Check(contents_ok, "生产上传必须把索引数据真的写进设备侧 IBO");

        res.Release();
        return contents_ok;
    }

    /**
     * 「确定未提交」分支：用生产注入点让提交预留在驱动之前失败。
     * 必须走 discard 协议、lane 信号不落地、staging 被安全销毁，
     * 且同一命令缓冲随后仍能正常上传（证明丢弃确实收口了）。
     */
    bool RunNotSubmittedRound(Fixture &f, GpuUploadQueue &upload, DeferredBuffers &deferred,
                              Completion &c, Completion &after_discard)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 9u);

        RoundBuffers res(deferred);

        Buffer *staging = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadUsesNsSrc"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        Buffer *target = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadUsesNsDst"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, nullptr, BufferAllocPolicy::Readback)));
        if (!Check(staging != nullptr && target != nullptr, "未提交轮两块缓冲必须创建成功"))
            return false;

        const uint64_t lane_before = upload.GetUploadLaneValue();

        SubmissionFaults::Arm(kSubmissionFaultReserveOOM, 1);

        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, target, 0, kBytes,
                                                     UploadPriority::Normal, OnComplete, &c, true);
        if (!Check(id != 0, "未提交轮入队必须返回有效任务号"))
            return false;

        res.Disown(staging);

        if (!Check(Drive(upload, [&c] { return c.calls > 0; }) >= 0,
                   "未提交任务必须收敛出终态回调"))
            return false;

        Check(SubmissionFaults::Hits(kSubmissionFaultReserveOOM) == 1u,
              "注入必须真的命中生产预留失败分支（命中 0 不得据此宣称通过）");
        Check(c.calls == 1, "未提交任务的终态回调必须恰好一次");
        Check(c.state == UploadTaskState::Cancelled, "确定未提交必须终态失败");
        Check(!c.token.IsValid(), "确定未提交不得交出任何 token");
        Check(!c.uses_recorded, "确定未提交必须已丢弃用途登记");
        Check(upload.GetUploadLaneValue() == lane_before,
              "确定未提交绝不推进 lane 信号值（没有批次会 signal 它）");
        Check(upload.FindTask(id) == nullptr, "终态失败的任务必须已注销");

        SubmissionFaults::Clear();

        // 丢弃必须真的收口：同一命令缓冲紧接着还能成功上传。
        const bool recovered = RunUpdateRound(f, upload, deferred, after_discard,
                                              10u, "UploadUsesAfterDiscard");
        Check(recovered, "未提交 discard 之后同一命令缓冲必须仍能正常上传");

        res.Release();
        return recovered;
    }

    /**
     * 「结果不可判定」分支：驱动可能已发出。
     * 用途集合被冻结为 Quarantined，staging 可能仍被 GPU 读取 ⇒ 绝不提前销毁；
     * 设备静默前任务留在在飞表保守保活，静默后从活动表注销、进入完成表，并发出
     * 唯一 Cancelled 终态（上层不能永久停在 Loading）；
     * 此后该命令单元拒绝「无证据上传」，诚实终态失败而不是静默无限重试。
     */
    bool RunUnknownRound(Fixture &f, GpuUploadQueue &upload, DeferredBuffers &deferred,
                         Completion &c, Completion &c2)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 5u);

        RoundBuffers res(deferred);

        Buffer *staging = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadUsesUnkSrc"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        Buffer *target = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadUsesUnkDst"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, nullptr, BufferAllocPolicy::Readback)));
        if (!Check(staging != nullptr && target != nullptr, "不可判定轮两块缓冲必须创建成功"))
            return false;

        const uint64_t lane_before = upload.GetUploadLaneValue();
        const VkDeviceSize baseline = upload.GetCurrentStagingMemory();

        SubmissionFaults::Arm(kSubmissionFaultSubmitDriverFail, 1);

        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, target, 0, kBytes,
                                                     UploadPriority::Normal, OnComplete, &c, true);
        if (!Check(id != 0, "不可判定轮入队必须返回有效任务号"))
            return false;

        res.Disown(staging);

        // R1：不可判定提交不得在 Update 里提前发业务终态。调用方收到终态就会回收
        // 共享 staging / 目标载荷，而此时 GPU 可能仍在读写它们。
        for (int i = 0; i < 5; ++i)
            upload.Update();

        Check(c.calls == 0, "不可判定提交不得在 Update 里提前发终态（GPU 可能仍在使用）");

        Check(SubmissionFaults::Hits(kSubmissionFaultSubmitDriverFail) == 1u,
              "注入必须真的命中生产驱动失败分支");
        Check(upload.GetUploadLaneValue() == lane_before,
              "不可判定绝不推进 lane 信号值");
        Check(upload.GetCurrentStagingMemory() == baseline + kBytes,
              "不可判定任务的 staging 预算必须继续占用到设备空闲证明");

        // 保守保活：任务仍在在飞表，staging 未被销毁，预算仍被占用。
        GpuUploadTask *kept = upload.FindTask(id);
        Check(kept != nullptr, "不可判定任务必须仍被跟踪（不得当成完成提取走）");
        if (kept)
        {
            Check(kept->staging_buffer != nullptr,
                  "不可判定任务的 staging 必须保活到设备空闲证明之后");
            Check(kept->submit_unknown, "保活任务必须带着不可判定标记");
        }

        for (int i = 0; i < 20; ++i)
            upload.Update();
        Check(c.calls == 0, "不可判定任务不得被后续 Update 悄悄完成或通知");
        Check(upload.FindTask(id) != nullptr, "不可判定任务在静默前必须继续留在活动任务表");

        // 设备级完成证明（WaitIdle）之后，队列才给出唯一业务终态。
        const auto outcome = upload.Quiesce();
        Check(outcome == GpuUploadQueue::QuiesceOutcome::Quiesced,
              "不可判定任务在设备空闲证明后静默必须返回 Quiesced");

        Check(c.calls == 1, "Quiesce 后不可判定任务的终态回调必须恰好一次");
        Check(c.submit_unknown, "驱动可能已发出必须标成不可判定");
        Check(c.state == UploadTaskState::Cancelled, "不可判定必须给上层一个终态");
        Check(c.settled, "不可判定任务的终态回调必须看到已结算");
        Check(!c.token.IsValid(), "不可判定不得交出有效 token");
        Check(c.report_valid && c.report.state == ResourceUseSetState::Quarantined,
              "不可判定必须把用途集合冻结为 Quarantined，绝不回滚成未提交");
        Check(upload.GetTaskState(id) == UploadTaskState::Cancelled,
              "静默后的不可判定任务不得凭成功历史误报 Completed");
        Check(upload.FindTask(id) == nullptr,
              "静默结算后任务必须从活动任务表注销");
        Check(upload.GetCurrentStagingMemory() == baseline,
              "静默结算必须退还不可判定任务的 staging 预算且只退一次");

        for (int i = 0; i < 5; ++i)
            upload.Update();
        Check(c.calls == 1, "不可判定任务的终态回调不得重复");
        Check(upload.GetCurrentStagingMemory() == baseline,
              "后续 Update 不得再次退还不可判定任务的 staging 预算");

        SubmissionFaults::Clear();

        // 证据链已断 ⇒ 后续上传必须诚实终态失败，而不是无证据继续或无限重试。
        Buffer *staging2 = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadUsesUnkSrc2"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        if (Check(staging2 != nullptr, "隔离后的第二个 staging 必须创建成功"))
        {
            const uint64_t id2 = upload.EnqueueBufferCopy(staging2, 0, target, 0, kBytes,
                                                          UploadPriority::Normal, OnComplete, &c2, true);
            Check(id2 != 0, "隔离后入队必须返回有效任务号");
            if (id2 != 0)
                res.Disown(staging2);

            Check(Drive(upload, [&c2] { return c2.calls > 0; }) >= 0,
                  "隔离后的上传必须终态失败而不是静默无限重试");
            Check(c2.state == UploadTaskState::Cancelled, "隔离后上传必须终态失败");
            Check(!c2.token.IsValid(), "隔离后不得交出任何 token");
        }

        // 静默后的不可判定任务留在完成表，直到队列析构才随任务销毁 staging。
        // 它引用的目标缓冲只能交给回收槽，等队列析构之后再销毁，避免任务存活
        // 期间 task->target_buffer 悬空。
        return true;
    }
    /**
     * 直接注册为托管载荷的 Buffer：它自己的 Write/Map/Flush 就是写入权威。
     * 写入成功之后镜像必须失效，否则无损卸载会恢复旧字节。
     *
     * 缓冲刻意不含 `STORAGE_BUFFER` 能力位：带该位的载荷可能被着色器写，
     * 那属于「未知写入」，能力门禁会拒绝它的无损声明（见下面的 gate 轮）。
     */
    bool RunDeviceBufferWriteAuthority(Fixture &f)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 1234u);

        Buffer *buf = f.device->CreateBuffer(
            ObjectNameBuilder("ContentAuthority"),
            VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible);

        if (!Check(buf != nullptr, "内容权威轮缓冲必须创建成功"))
            return false;

        const uint64 v1 = buf->GetContentSource().NextVersion();
        Check(v1 == 1, "尚无内容时首个版本必须是 1");
        Check(buf->CaptureContent(pattern, kBytes, v1), "必须能捕获初始内容");
        Check(buf->GetContentSource().HasLatestContent(), "捕获后必须报告有最新内容");

        Check(buf->Write(pattern, kBytes), "Buffer::Write 必须经真实写入路径成功");
        Check(!buf->GetContentSource().HasLatestContent(),
              "写入成功后镜像必须失效（不得恢复旧字节）");

        const uint64 v2 = buf->GetContentSource().NextVersion();
        Check(v2 == v1 + 1, "作废后下一个版本必须前移");
        Check(buf->CaptureContent(pattern, kBytes, v2), "按新版本重新捕获必须成功");

        void *mapped = buf->Map(0, kBytes);
        Check(mapped != nullptr, "CPUVisible 缓冲必须可映射");

        if (mapped)
        {
            Check(!buf->GetContentSource().HasLatestContent(),
                  "映射成功即视为可能写入，镜像必须失效");
            buf->Unmap();
        }

        // ReBar 持久映射路径：指针由**先前**一次 Map 取得，之后反复经该指针写入，
        // 只有 MarkDirty/Flush 能表达「这段字节变了」。MarkDirty 若为空实现，
        // 镜像会静默保留旧字节并继续宣称可无损恢复 —— 那是最典型的假无损。
        const uint64 v3 = buf->GetContentSource().NextVersion();
        if (Check(buf->CaptureContent(pattern, kBytes, v3), "前置：MarkDirty 前必须能重新捕获"))
        {
            Check(buf->GetContentSource().HasLatestContent(), "前置：重捕获后镜像必须有效");

            buf->Flush(0, kBytes);

            Check(!buf->GetContentSource().HasLatestContent(),
                  "MarkDirty/Flush 之后镜像必须失效（持久映射写入不得被忽略）");
        }

        BufferLifecycleAccess::Destroy(buf);
        return true;
    }

    /**
     * 能力门禁：可能被**着色器写**的缓冲（`STORAGE_BUFFER` 能力位）没有可观测的
     * 写入回调，因此不得声明「无损/可恢复」；任何捕获都必须被自动拒绝，而不是
     * 靠调用方记得手工 `InvalidateContent()`。
     */
    bool RunShaderWritableContentGate(Fixture &f)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 777u);

        Buffer *ssbo = f.device->CreateBuffer(
            ObjectNameBuilder("ContentGateShaderWritable"),
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible);

        if (!Check(ssbo != nullptr, "能力门禁轮 SSBO 缓冲必须创建成功"))
            return false;

        Check(!ssbo->CaptureContent(pattern, kBytes, ssbo->GetContentSource().NextVersion()),
              "着色器可写缓冲必须被能力门禁拒绝无损声明");
        Check(!ssbo->GetContentSource().HasLatestContent(),
              "被拒的捕获不得建立内容来源");

        BufferLifecycleAccess::Destroy(ssbo);
        return true;
    }

    /**
     * 绕过 IndexBuffer 包装层、直接写它的 staged source，也必须让所有者镜像失效。
     * 这是 `GetGPUBuffer()->Write(...)` 这条真实调用路径的权威来源。
     */
    bool RunStagedSourceWriteAuthority(Fixture &f)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 4321u);

        IndexBuffer *ibo = f.device->CreateIndexBuffer(ObjectNameBuilder("ContentBypass"),
                                               IndexType::U32, kIndexCount, pattern,
                                               BufferAllocPolicy::CPUVisible);

        if (!Check(ibo != nullptr, "绕过包装层轮 IBO 必须创建成功"))
            return false;

        if (!Check(ibo->GetGPUBuffer() != nullptr,
                   "前置：CPUVisible IBO 必须带 staged source"))
        {
            BufferLifecycleAccess::Destroy(ibo);
            return false;
        }

        Check(ibo->CaptureContent(pattern, kBytes, ibo->GetContentSource().NextVersion()),
              "前置：必须能捕获镜像");
        Check(ibo->GetContentSource().HasLatestContent(), "前置：镜像必须有效");

        Check(ibo->GetGPUBuffer()->Write(pattern, 0, kBytes),
              "直接写 staged source 必须成功");
        Check(!ibo->GetContentSource().HasLatestContent(),
              "直接写 staged source 后所有者镜像必须失效");

        BufferLifecycleAccess::Destroy(ibo);
        return true;
    }

    /**
     * 上传失败必须是内容权威的一部分：调用方在**发出上传前**就已经为新字节
     * 捕获了镜像（生产装载器就是在 `Write` 成功后按 `NextVersion()` 捕获的）。
     * 若这次上传最终没有落定（预留失败 / 录制失败 / 不可判定），目标上的字节
     * 仍是旧的，而镜像却声称「最新内容 = 新字节」—— 此时任何无损卸载/恢复都会
     * 把错误的字节写回去。因此**任何非成功终态都必须撤销镜像**。
     */
    bool RunFailedUploadContentAuthority(Fixture &f, GpuUploadQueue &upload,
                                         DeferredBuffers &deferred)
    {
        uint32_t old_pattern[kIndexCount];
        uint32_t new_pattern[kIndexCount];
        FillPattern(old_pattern, 909u);
        FillPattern(new_pattern, 910u);

        RoundBuffers res(deferred);

        Buffer *staging = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("ContentFailSrc"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, new_pattern, BufferAllocPolicy::CPUVisible)));
        Buffer *target = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("ContentFailDst"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, old_pattern, BufferAllocPolicy::CPUVisible)));

        if (!Check(staging != nullptr && target != nullptr,
                   "失败内容权威轮两块缓冲必须创建成功"))
            return false;

        const uint64 v1 = target->GetContentSource().NextVersion();
        if (!Check(target->CaptureContent(old_pattern, kBytes, v1),
                   "失败内容权威轮必须能捕获初始内容"))
            return false;

        // 调用方发出上传前先按新字节捕获镜像（生产同一口径）。
        const uint64 v2 = target->GetContentSource().NextVersion();
        if (!Check(target->CaptureContent(new_pattern, kBytes, v2),
                   "失败内容权威轮必须能捕获待上传内容"))
            return false;

        SubmissionFaults::Arm(kSubmissionFaultReserveOOM, 1);

        Completion c;
        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, target, 0, kBytes,
                                                     UploadPriority::Normal, OnComplete, &c, true);
        if (!Check(id != 0, "失败内容权威轮入队必须返回有效任务号"))
            return false;

        res.Disown(staging);

        if (!Check(Drive(upload, [&c] { return c.calls > 0; }) >= 0,
                   "失败内容权威轮必须收敛出终态"))
            return false;

        Check(SubmissionFaults::Hits(kSubmissionFaultReserveOOM) == 1u,
              "失败内容权威轮注入必须真的命中预留失败分支");
        SubmissionFaults::Clear();

        Check(c.state != UploadTaskState::Completed, "失败内容权威轮终态必须不是 Completed");
        Check(!target->GetContentSource().HasLatestContent(),
              "上传未落定时不得继续声称镜像是最新内容（否则恢复会写回错误字节）");
        Check(target->GetContentSource().GetVersion() == v2,
              "撤销镜像必须保留版本水位（防止旧版本重新入册）");

        res.Release();
        return true;
    }

    /**
     * 真实最新内容的完整证据链（c04-versions 聚合验收）：
     *   ① 写入权威：GPU copy 真的写进目标 ⇒ 旧镜像**必须**被撤销（不得凭旧镜像声称无损）；
     *   ② 在途输入版本：撤销保留水位，重捕获必须严格前移，且字节与上传输入逐字节一致；
     *   ③ 范围证据：只有整条独占分配 + 受管写入的载荷才允许捕获（此处即目标本身）。
     */
    bool RunSuccessfulUploadContentAuthority(Fixture &f, GpuUploadQueue &upload,
                                             DeferredBuffers &deferred)
    {
        uint32_t old_pattern[kIndexCount];
        uint32_t new_pattern[kIndexCount];
        FillPattern(old_pattern, 1901u);
        FillPattern(new_pattern, 1902u);

        RoundBuffers res(deferred);

        Buffer *staging = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("ContentOkSrc"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, new_pattern, BufferAllocPolicy::CPUVisible)));
        Buffer *target = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("ContentOkDst"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, old_pattern, BufferAllocPolicy::CPUVisible)));

        if (!Check(staging != nullptr && target != nullptr,
                   "成功内容权威轮两块缓冲必须创建成功"))
            return false;

        const uint64 v1 = target->GetContentSource().NextVersion();
        if (!Check(target->CaptureContent(old_pattern, kBytes, v1),
                   "成功内容权威轮必须能捕获初始内容"))
            return false;

        Completion c;

        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, target, 0, kBytes,
                                                     UploadPriority::Normal, OnComplete, &c, true);
        if (!Check(id != 0, "成功内容权威轮入队必须返回有效任务号"))
            return false;

        res.Disown(staging);

        if (!Check(Drive(upload, [&c] { return c.calls > 0; }) >= 0,
                   "成功内容权威轮必须收敛"))
            return false;

        Check(c.state == UploadTaskState::Completed, "成功内容权威轮终态必须是 Completed");
        Check(!target->GetContentSource().HasLatestContent(),
              "GPU 已改写目标后旧镜像必须撤销（不得凭旧镜像声称无损）");
        Check(target->GetContentSource().GetVersion() == v1,
              "撤销不得推进版本水位（否则会凭空多出一个从未发布的内容版本）");

        const uint64 v2 = target->GetContentSource().NextVersion();
        Check(v2 == v1 + 1, "撤销后下一个版本必须严格前移一位");
        Check(target->CaptureContent(new_pattern, kBytes, v2),
              "上传成功且输入已知时必须能重新捕获（这才是可无损恢复的依据）");

        uint8 out[kBytes] = {};
        uint64 seen = 0;
        Check(target->GetContentSource().CopyLatest(out, kBytes, v2, seen) &&
              seen == v2 && memcmp(out, new_pattern, kBytes) == 0,
              "重捕获的镜像必须是本次上传输入的原样字节");

        Check(!target->GetContentSource().CopyLatest(out, kBytes, v1, seen),
              "旧版本在重捕获后必须不再可取（镜像不是历史集合）");

        res.Release();
        return true;
    }

    /**
     * 一条 staging 被多个上传任务共享：每个子任务各有真实凭据、各自恰好一次回调，
     * staging 预算要等**全部**子任务完成才归零。任何一个子任务被当成“整体完成”
     * 都会让调用方提前回收源（或让另外两个任务写到已释放的目标）。
     */
    struct SharedStagingCtx
    {
        int               calls     = 0;
        int               completed = 0;
        int               unknown   = 0;
        GpuSubmissionToken tokens[3];
        UploadTaskState   states[3] = {
            UploadTaskState::Queued, UploadTaskState::Queued, UploadTaskState::Queued };
    };

    void OnSharedStagingTask(GpuUploadTask *task, void *user)
    {
        SharedStagingCtx *ctx = static_cast<SharedStagingCtx *>(user);

        if (!task || !ctx)
            return;

        if (ctx->calls < 3)
        {
            ctx->tokens[ctx->calls] = task->submission_token;
            ctx->states[ctx->calls] = task->state;
        }

        ++ctx->calls;

        if (task->state == UploadTaskState::Completed)
            ++ctx->completed;

        if (task->submit_unknown)
            ++ctx->unknown;
    }

    bool RunSharedStagingRound(Fixture &f, GpuUploadQueue &upload, DeferredBuffers &deferred,
                               SharedStagingCtx &ctx)
    {
        const VkDeviceSize baseline = upload.GetCurrentStagingMemory();

        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 99u);

        RoundBuffers res(deferred);

        Buffer *staging = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadSharedSrc"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        if (!Check(staging != nullptr, "共享 staging 必须创建成功"))
            return false;

        constexpr int kN = 3;
        // vkCmdCopyBuffer 的偏移/长度必须 4 字节对齐，不能简单三等分。
        const VkDeviceSize part = kBytes / 4u;

        Buffer *targets[kN] = {};

        bool created = true;

        for (int i = 0; i < kN; ++i)
        {
            targets[i] = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
                ObjectNameBuilder("UploadSharedDst"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                part, part, nullptr, BufferAllocPolicy::Readback)));

            if (!Check(targets[i] != nullptr, "共享 staging 的目标缓冲必须创建成功"))
                created = false;
        }

        if (!created)
            return false;   // 未入队：源/目标仍归调用方，交给回收槽统一销毁

        // 先给每个目标造一份“看起来可恢复”的镜像；GPU copy 之后它必须失效。
        for (int i = 0; i < kN; ++i)
            Check(targets[i]->CaptureContent(pattern, part,
                    targets[i]->GetContentSource().NextVersion()),
                  "前置：目标缓冲必须能捕获初始镜像");

        for (int i = 0; i < kN; ++i)
        {
            const uint64_t id = upload.EnqueueBufferCopy(
                staging, part * static_cast<VkDeviceSize>(i),
                targets[i], 0, part, UploadPriority::Normal,
                OnSharedStagingTask, &ctx, false);

            if (!Check(id != 0, "共享 staging 的每个子任务都必须入队成功"))
                return false;   // 部分已入队：源/目标仍在飞，只能延后回收
        }

        if (!Check(Drive(upload, [&ctx] { return ctx.calls >= kN; }) >= 0,
                   "共享 staging 的子任务必须全部收敛"))
            return false;

        Check(ctx.calls == kN, "每个子任务必须恰好一次回调（不得合并或重复）");
        Check(ctx.completed == kN, "共享 staging 的子任务必须全部 Completed");
        Check(ctx.unknown == 0, "正常路径不得出现不可判定提交");
        Check(ctx.tokens[0].IsValid() && ctx.tokens[1].IsValid() && ctx.tokens[2].IsValid(),
              "每个子任务必须交出各自的真实凭据");
        Check(ctx.tokens[0].submit_serial != ctx.tokens[1].submit_serial &&
              ctx.tokens[1].submit_serial != ctx.tokens[2].submit_serial &&
              ctx.tokens[0].submit_serial != ctx.tokens[2].submit_serial,
              "同一 staging 的子任务凭据必须两两互不相同");
        Check(ctx.states[0] == UploadTaskState::Completed &&
              ctx.states[1] == UploadTaskState::Completed &&
              ctx.states[2] == UploadTaskState::Completed,
              "每个子任务终态都必须是 Completed");
        Check(upload.GetCurrentStagingMemory() == baseline,
              "全部子任务完成后 staging 预算才归零（不得提前释放）");

        for (int i = 0; i < kN; ++i)
            Check(!targets[i]->GetContentSource().HasLatestContent(),
                  "GPU 写入后目标镜像必须失效（不得恢复旧字节）");

        for (int i = 0; i < kN; ++i)
        {
            void *mapped = targets[i]->Map(0, part);
            Check(mapped != nullptr, "共享 staging 目标缓冲必须可映射读回");
            if (mapped)
            {
                const uint8_t *expected = reinterpret_cast<const uint8_t *>(pattern) + (part * i);
                Check(memcmp(mapped, expected, part) == 0,
                      "目标缓冲读回内容必须与源 staging 对应分段完全一致");
                targets[i]->Unmap();
            }
        }

        // 调用方持有 staging（owns_staging=false）与目标：证据闭合后立即归还。
        res.Release();
        return true;
    }
    /**
     * 未终结任务的资源寿命门禁。
     *
     * 不可判定任务会一直留在在飞表，直到队列析构才被释放；调用方既等不到完成
     * 证明，也不能就地销毁它引用的目标。这里故意不调 `Quiesce`、不释放目标，
     * 而是把它交给**先于队列声明、因而晚于队列销毁**的回收槽，随后验证：
     *   - 队列析构期的回调仍落在有效上下文上，且恰好一次；
     *   - 目标缓冲在队列析构之后才被回收，不会出现「任务还活着、资源已没了」。
     *
     * 旧实现把回调上下文与目标都放在本函数栈上，队列析构期的回调会写进已返回的
     * 栈帧 —— 这个门禁正是为那条路径设的。
     */
    bool RunAbandonedLifetimeRound(Fixture &f, Completion &c)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 31u);

        DeferredBuffers deferred;      // 比队列活得久：队列析构后才回收

        {
            GpuUploadQueue upload(f.device);

            RoundBuffers res(deferred);

            Buffer *staging = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
                ObjectNameBuilder("UploadAbandonSrc"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
            Buffer *target = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
                ObjectNameBuilder("UploadAbandonDst"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                kBytes, kBytes, nullptr, BufferAllocPolicy::Readback)));

            if (!Check(staging != nullptr && target != nullptr, "放弃轮两块缓冲必须创建成功"))
                return false;

            SubmissionFaults::Arm(kSubmissionFaultSubmitDriverFail, 1);

            const uint64_t id = upload.EnqueueBufferCopy(staging, 0, target, 0, kBytes,
                                                         UploadPriority::Normal, OnComplete, &c, true);
            if (!Check(id != 0, "放弃轮入队必须返回有效任务号"))
                return false;

            res.Disown(staging);   // 随队列析构期的任务销毁一起释放

            for (int i = 0; i < 5; ++i)
                upload.Update();

            Check(c.calls == 0, "放弃轮不得在 Update 里提前发终态");
        }
        // ↑ 队列在此析构：WaitIdle 之后对未终结任务恰好通知一次。

        SubmissionFaults::Clear();

        Check(c.calls == 1, "队列析构必须对未终结任务恰好通知一次");
        Check(c.state == UploadTaskState::Cancelled, "未终结任务在队列析构期必须如实取消");
        Check(deferred.GetCount() == 1,
              "未终结任务引用的目标必须在队列析构之后才回收");

        return c.calls == 1 && c.state == UploadTaskState::Cancelled;
    }

    /**
     * 迟到回报门禁。
     *
     * `Begin` 先 Poll 证明完成、再 reset 换代并清空提交记账；上传支路偏偏是在
     * **下一次派发之后**才回报的。若清账即遗忘，迟到回报会被判成「未知提交」，
     * 任务永远无法终结（共享 staging 的典型死锁）。
     *
     * 这里真实提交、等其证明完成、再 Begin 换代，最后才回报旧 token：必须得到
     * 幂等 `already-settled`，且重复回报仍然幂等 —— 同时不能把未结算的 token
     * 也当成已完成。
     */
    bool RunLateCompletionReport(Fixture &f)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 51u);

        DeferredBuffers deferred;
        RoundBuffers    res(deferred);

        Buffer *src = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadLateSrc"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        Buffer *dst = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadLateDst"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, nullptr, BufferAllocPolicy::Readback)));
        if (!Check(src != nullptr && dst != nullptr, "迟到回报轮两块缓冲必须创建成功"))
            return false;

        if (!Check(f.obs_cmd->Begin(), "迟到回报轮命令缓冲必须可开始录制"))
            return false;

        ResourceUseSet &us = f.obs_cmd->GetUseSet();

        ResourceLease src_lease;
        ResourceLease dst_lease;
        const ResourceIdentity dep[1] = { src->GetResourceIdentity() };

        if (!Check(f.obs_cmd->RecordResourceUse(src->GetResourceIdentity(), ResourceUsage::Read, src_lease).Ok(),
                   "迟到回报轮源用途必须可登记"))
            return false;

        if (!Check(f.obs_cmd->RecordResourceUseWithDeps(dst->GetResourceIdentity(), ResourceUsage::Write,
                                                        dep, 1u, dst_lease).Ok(),
                   "迟到回报轮目标用途必须可登记"))
            return false;

        VkBufferCopy region{};
        region.size = kBytes;
        vkCmdCopyBuffer(VkCommandBuffer(*f.obs_cmd), src->GetBuffer(), dst->GetBuffer(), 1, &region);

        if (!Check(f.obs_cmd->End(), "迟到回报轮命令缓冲必须可结束录制"))
            return false;

        const SubmitResult submit = f.obs_queue->SubmitDetailed(f.obs_cmd, nullptr, 0, nullptr, 0);
        if (!Check(submit.IsSubmitted(), "迟到回报轮提交必须成功"))
            return false;

        if (!Check(WaitProven(*f.obs_queue, submit.token), "迟到回报轮提交必须可证明完成"))
            return false;

        // 下一代开始：Poll 证明完成后 reset 换代，提交记账在这一步被清空。
        if (!Check(f.obs_cmd->Begin(), "证明完成后下一代录制必须可开始"))
            return false;

        const FrameDiag late = us.ReportCompletion(submit.token.queue_instance,
                                                   submit.token.submit_serial,
                                                   DependencyCompletion::Complete);

        Check(late.status == FrameSubmitStatus::Already &&
              AnsiString(late.reason) == "already-settled",
              "换代后的迟到回报必须是幂等 already-settled，而不是 unknown-submission");

        const FrameDiag again = us.ReportCompletion(submit.token.queue_instance,
                                                    submit.token.submit_serial,
                                                    DependencyCompletion::Complete);
        Check(again.status == FrameSubmitStatus::Already, "重复的迟到回报必须继续幂等");

        const FrameDiag foreign = us.ReportCompletion(submit.token.queue_instance,
                                                      submit.token.submit_serial + 1000u,
                                                      DependencyCompletion::Complete);
        Check(foreign.status == FrameSubmitStatus::Invalid,
              "从未结算过的凭据不得被当成已完成（收据环不是万能放行）");

        f.obs_cmd->End();
        res.Release();
        return true;
    }

    /**
     * 同步等待必须能推进它等待的前置条件。
     *
     * 场景：A 已提交但尚未回报证据；B 与 A 共用同一命令单元，于是派发 B 会先被
     * 「上一条提交未回报」挡住。旧实现只在原地空转 5000 次然后退回队列 —— B
     * 永远等不到，调用方拿到的是"同步失败"。正确行为是同步推进 A 的回报，再让
     * B 真正提交并结算；同时 A/B 的预算与终态都只能结算一次。
     */
    bool RunSyncWaitAdvancesEvidence(Fixture &f, GpuUploadQueue &upload,
                                     DeferredBuffers &deferred,
                                     Completion &a, Completion &b)
    {
        const VkDeviceSize baseline = upload.GetCurrentStagingMemory();

        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 71u);

        RoundBuffers res(deferred);

        Buffer *staging_a = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadSyncSrcA"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        Buffer *target_a = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadSyncDstA"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, nullptr, BufferAllocPolicy::Readback)));
        Buffer *staging_b = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadSyncSrcB"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        Buffer *target_b = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadSyncDstB"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, nullptr, BufferAllocPolicy::Readback)));

        if (!Check(staging_a && target_a && staging_b && target_b,
                   "同步等待轮四块缓冲必须创建成功"))
            return false;

        const uint64_t id_a = upload.EnqueueBufferCopy(staging_a, 0, target_a, 0, kBytes,
                                                       UploadPriority::Normal, OnComplete, &a, true);
        if (!Check(id_a != 0, "同步等待轮 A 必须入队成功"))
            return false;

        res.Disown(staging_a);

        // 一次 Update：A 已提交进入在飞表，但证据还没回报。
        upload.Update();
        Check(a.calls == 0, "A 在第一次 Update 后必须仍未被结算");
        Check(upload.FindTask(id_a) != nullptr, "A 必须仍在在飞表");

        const uint64_t id_b = upload.EnqueueBufferCopy(staging_b, 0, target_b, 0, kBytes,
                                                       UploadPriority::Normal, OnComplete, &b, true);
        if (!Check(id_b != 0, "同步等待轮 B 必须入队成功"))
            return false;

        res.Disown(staging_b);

        upload.WaitTask(id_b);

        Check(b.calls == 1, "WaitTask 必须让 B 真的完成，而不是超时退回队列");
        Check(b.state == UploadTaskState::Completed, "B 的终态必须是 Completed");
        Check(b.token.IsValid(), "B 的完成回调必须携带真实提交凭据");
        Check(b.completion_reported, "B 的完成证据必须已回报");
        Check(b.settled, "B 的完成回调必须看到已结算");

        // A 的证据被同步推进过，但终态由下一次 Update 结算。
        upload.Update();

        Check(a.calls == 1, "被推进的 A 必须恰好结算一次");
        Check(a.state == UploadTaskState::Completed, "A 的终态必须是 Completed");
        Check(a.token.IsValid(), "A 的完成回调必须携带真实提交凭据");
        Check(a.completion_reported, "A 的完成证据必须已回报");
        Check(a.settled, "A 的完成回调必须看到已结算");
        Check(upload.GetTaskState(id_a) == UploadTaskState::Completed &&
              upload.GetTaskState(id_b) == UploadTaskState::Completed,
              "A/B 结算后的公开状态必须是 Completed");
        Check(upload.FindTask(id_a) == nullptr && upload.FindTask(id_b) == nullptr,
              "A/B 结算后必须从活动任务表注销");

        // 再次 Update 不得重复结算：预算与终态各只结算一次。
        upload.Update();
        Check(a.calls == 1 && b.calls == 1, "再次 Update 不得重复结算 A/B");

        Check(upload.GetCurrentStagingMemory() == baseline,
              "A/B 的 staging 预算必须各退一次并回到基线");

        res.Release();
        return true;
    }

    /**
     * 关闭边界必须按 owner 收敛。
     *
     * 一个流送系统关闭时，队列上可能还有别的 owner 的上传。过去的 `Quiesce()`
     * 会把整队列的在飞任务都标成 Cancelled —— 别人的加载凭空失败。这里用两条
     * 已登记在飞的任务验证：按 owner 静默只结算自己那条，另一条保持原状。
     */
    bool RunQuiesceOwnerScope(Fixture &f, GpuUploadQueue &upload,
                              DeferredBuffers &deferred,
                              Completion &a, Completion &b)
    {
        const VkDeviceSize baseline = upload.GetCurrentStagingMemory();

        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 81u);

        RoundBuffers res(deferred);

        Buffer *staging_a = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadScopeSrcA"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        Buffer *target_a = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadScopeDstA"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, nullptr, BufferAllocPolicy::Readback)));
        Buffer *staging_b = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadScopeSrcB"), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible)));
        Buffer *target_b = static_cast<Buffer *>(res.Own(f.device->CreateBuffer(
            ObjectNameBuilder("UploadScopeDstB"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            kBytes, kBytes, nullptr, BufferAllocPolicy::Readback)));

        if (!Check(staging_a && target_a && staging_b && target_b,
                   "归属轮四块缓冲必须创建成功"))
            return false;

        constexpr uint32_t kOwnerA = 101u;
        constexpr uint32_t kOwnerB = 202u;

        const uint64_t id_a = upload.EnqueueBufferCopy(staging_a, 0, target_a, 0, kBytes,
                                                       UploadPriority::Normal, OnComplete, &a, true, kOwnerA);
        const uint64_t id_b = upload.EnqueueBufferCopy(staging_b, 0, target_b, 0, kBytes,
                                                       UploadPriority::Normal, OnComplete, &b, true, kOwnerB);

        if (!Check(id_a != 0 && id_b != 0, "归属轮两条任务必须入队成功"))
            return false;

        res.Disown(staging_a);
        res.Disown(staging_b);

        // 不派发，直接置为在飞：这里验证的是关闭边界，不是提交路径。
        if (!Check(upload.MarkTaskInFlightForTesting(id_a) &&
                   upload.MarkTaskInFlightForTesting(id_b), "归属轮任务必须可置为在飞"))
            return false;

        const auto scoped = upload.QuiesceOwner(kOwnerA);
        Check(scoped == GpuUploadQueue::QuiesceOutcome::Quiesced,
              "按 owner 静默必须给出 Quiesced");
        Check(a.calls == 1 && a.state == UploadTaskState::Cancelled,
              "本 owner 的任务必须恰好取消一次");
        Check(b.calls == 0, "别的 owner 的任务不得被取消");
        Check(upload.FindTask(id_b) != nullptr, "别的 owner 的任务必须仍被跟踪");

        const auto rest = upload.QuiesceOwner(kOwnerB);
        Check(rest == GpuUploadQueue::QuiesceOutcome::Quiesced,
              "其余 owner 的静默同样必须给出 Quiesced");
        Check(b.calls == 1 && b.state == UploadTaskState::Cancelled,
              "其余 owner 的任务必须恰好取消一次");

        const auto again = upload.Quiesce();
        Check(again == GpuUploadQueue::QuiesceOutcome::Empty,
              "重复静默必须幂等并报告无可结算任务");
        Check(a.calls == 1 && b.calls == 1, "重复静默不得重复回调");

        Check(upload.GetCurrentStagingMemory() == baseline,
              "静默结算不得破坏 staging 预算");

        res.Release();
        return true;
    }

    /// 所有回调上下文都放在主作用域：队列析构时仍可能回调，
    /// 若落在已返回的栈帧上就是 UAF。
    struct UploadProbes
    {
        Completion       update[6];
        Completion       immediate;
        Completion       ibo;
        Completion       not_submitted;
        Completion       after_discard;
        Completion       unknown;
        Completion       unknown_after_quarantine;
        Completion       abandoned;
        Completion       sync_a;
        Completion       sync_b;
        Completion       quiesce_a;
        Completion       quiesce_b;
        SharedStagingCtx shared;
    };
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferUploadUsesGPU"));

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        f.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    // 失败保留资源与回调上下文都必须活过队列析构：未静默的不可判定任务会留在
    // 在飞表里，直到 GpuUploadQueue 析构才回调一次。放在队列作用域之前声明即可保证这一点。
    DeferredBuffers deferred;
    UploadProbes    probes;

    {
        GpuUploadQueue upload(f.device);

        // 连续 6 轮 > kResourceUseSetMaxSubmits(4)：证明「重用 CB 前确认完成/reset」
        // 真的收敛。任何一条同步路径漏报完成，这里都会在第 5 轮卡死。
        bool reuse_ok = true;
        for (uint32_t round = 0; round < 6u; ++round)
        {
            const AnsiString tag = AnsiString("UploadUsesRound") + AnsiString::numberOf(round);
            if (!RunUpdateRound(f, upload, deferred, probes.update[round],
                                round * 13u + 1u, tag.c_str()))
                reuse_ok = false;
        }
        Check(reuse_ok, "同一命令缓冲连续 6 轮上传必须全部闭环（超过提交槽上限）");

        Check(RunDeviceBufferWriteAuthority(f),
              "Buffer 写入/映射/MarkDirty 必须让内容镜像失效");
        Check(RunShaderWritableContentGate(f),
              "着色器可写缓冲必须被能力门禁拒绝无损声明");
        Check(RunFailedUploadContentAuthority(f, upload, deferred),
              "上传未落定时必须撤销内容镜像并保留版本水位");
        Check(RunSuccessfulUploadContentAuthority(f, upload, deferred),
              "上传成功后旧镜像必须撤销且重捕获必须是本次输入字节");
        Check(RunStagedSourceWriteAuthority(f),
              "直接写 staged source 必须让所有者镜像失效");
        Check(RunImmediateRound(f, upload, deferred, probes.immediate),
              "Immediate 同步路径必须闭环并交接证据");
        Check(RunIboRound(f, upload, deferred, probes.ibo),
              "真实几何 IBO 目标必须被生产上传真的写入");
        Check(RunSyncWaitAdvancesEvidence(f, upload, deferred, probes.sync_a, probes.sync_b),
              "同步等待必须推进前置证据并各结算一次");
        Check(RunQuiesceOwnerScope(f, upload, deferred, probes.quiesce_a, probes.quiesce_b),
              "关闭边界必须按 owner 收敛，不得取消别的 owner");
        Check(RunSharedStagingRound(f, upload, deferred, probes.shared),
              "共享 staging 的多个子任务必须各自闭环且预算最后归零");
        Check(RunNotSubmittedRound(f, upload, deferred, probes.not_submitted,
                                   probes.after_discard),
              "确定未提交必须走 discard 且可恢复");
        Check(RunUnknownRound(f, upload, deferred, probes.unknown,
                              probes.unknown_after_quarantine),
              "结果不可判定必须保守保活并诚实失败");
        Check(RunLateCompletionReport(f),
              "换代后的迟到回报必须幂等，不得丢证据或误判完成");
    }

    // 队列已析构：到这里才允许回收为失败路径保留下来的源/目标。
    deferred.ReleaseAll();

    Check(RunAbandonedLifetimeRound(f, probes.abandoned),
          "未终结任务引用的资源必须在队列析构之后才回收");

    f.Teardown();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestBufferUploadUsesGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestBufferUploadUsesGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}


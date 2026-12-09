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

#include <hgl/vk/VKInstance.h>
#include <hgl/vk/VKDeviceCreater.h>
#include <hgl/vk/VKDevice.h>
#include <hgl/vk/VKQueue.h>
#include <hgl/vk/VKSubmitResult.h>
#include <hgl/vk/VKSubmissionFaults.h>
#include <hgl/vk/VKSubmissionTracker.h>
#include <hgl/vk/VKCommandBuffer.h>
#include <hgl/vk/VKResourceUseSet.h>
#include <hgl/vk/buffer/IndexBuffer.h>
#include <hgl/vk/buffer/DeviceBuffer.h>
#include <hgl/vk/buffer/BufferMemory.h>
#include <hgl/graph/module/GpuUploadQueue.h>
#include <hgl/graph/module/GpuUploadTask.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstdint>

using namespace hgl;
using namespace hgl::graph;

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
        bool                 submit_unknown     = false;
        ResourceKey          src_key;
        ResourceKey          dst_key;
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

            for (int i = 0; i < static_cast<int>(kResourceUseSetMaxUses); ++i)
            {
                const ResourceUseSet::Use *u = us.PeekUse(i);
                if (!u || !u->active || u->key.owner_id != c->dst_key.owner_id)
                    continue;

                c->dst_dep_count = u->dep_count;
                for (uint32_t d = 0; d < u->dep_count; ++d)
                {
                    if (u->deps[d].owner_id == c->src_key.owner_id)
                        c->dst_dep_has_src = true;
                }
                break;
            }
        }
    }

    struct Fixture
    {
        Window         *win    = nullptr;
        VulkanInstance *inst   = nullptr;
        VulkanDevice   *device = nullptr;

        // 仅用于「把 IBO 内容搬出来核对」的观测通道，不参与被测上传路径。
        DeviceQueue     *obs_queue = nullptr;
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

    bool WaitProven(DeviceQueue &queue, const GpuSubmissionToken &token)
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
    bool VerifyContents(DeviceBuffer &dst, const uint32_t *expect, const char *tag)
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
    bool RunUpdateRound(Fixture &f, GpuUploadQueue &upload, const uint32_t seed, const char *tag)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, seed);

        DeviceBuffer *staging = f.device->CreateBuffer(ObjectNameBuilder(tag),
                                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                       kBytes, kBytes, pattern,
                                                       BufferAllocPolicy::CPUVisible);
        if (!Check(staging != nullptr, "staging 源缓冲必须创建成功"))
            return false;

        DeviceBuffer *target = f.device->CreateBuffer(ObjectNameBuilder("UploadUsesTarget"),
                                                      VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                      kBytes, kBytes, nullptr,
                                                      BufferAllocPolicy::Readback);
        if (!Check(target != nullptr, "目标缓冲必须创建成功"))
        {
            delete staging;
            return false;
        }

        // 身份必须在登记之前就确定，且两块缓冲互不相同。
        const ResourceKey expect_src = staging->GetResourceKey();
        const ResourceKey expect_dst = target->GetResourceKey();
        Check(expect_src.owner_id != 0 && expect_dst.owner_id != 0, "BufferOwner 身份必须非零");
        Check(expect_src.owner_id != expect_dst.owner_id, "不同缓冲的身份必须互不相同");

        const uint64_t lane_before = upload.GetUploadLaneValue();

        Completion c;
        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, target, 0, kBytes,
                                                     UploadPriority::Normal, OnComplete, &c, true);
        if (!Check(id != 0, "生产入队必须返回有效任务号"))
        {
            delete target;
            return false;
        }

        const int iters = Drive(upload, [&c] { return c.calls > 0; });
        Check(iters >= 0, "生产 Update 必须在有限步内收敛出完成回调");
        Check(c.calls == 1, "完成回调必须恰好一次");
        Check(c.state == UploadTaskState::Completed, "成功上传的终态必须是 Completed");

        // ── 成功证据交接 ──
        Check(c.uses_recorded, "源/目标用途必须已登记");
        Check(c.completion_reported, "完成必须已按真实凭据回报给用途集合");
        Check(!c.submit_unknown, "成功提交不得被标成不可判定");
        Check(c.token.IsValid(), "成功提交必须交出有效 token（不是试点专用假 token）");
        Check(c.src_key.owner_id == expect_src.owner_id, "登记的源身份必须就是 staging");
        Check(c.dst_key.owner_id == expect_dst.owner_id, "登记的目标身份必须就是目标缓冲");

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

        delete target;
        return contents_ok;
    }

    /// Immediate 优先级：Enqueue 内部同步完成，证据同样必须交接。
    bool RunImmediateRound(Fixture &f, GpuUploadQueue &upload)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 77u);

        DeviceBuffer *staging = f.device->CreateBuffer(ObjectNameBuilder("UploadUsesImmSrc"),
                                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                       kBytes, kBytes, pattern,
                                                       BufferAllocPolicy::CPUVisible);
        DeviceBuffer *target  = f.device->CreateBuffer(ObjectNameBuilder("UploadUsesImmDst"),
                                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                       kBytes, kBytes, nullptr,
                                                       BufferAllocPolicy::Readback);
        if (!Check(staging != nullptr && target != nullptr, "Immediate 轮两块缓冲必须创建成功"))
        {
            if (staging) delete staging;
            if (target)  delete target;
            return false;
        }

        Completion c;
        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, target, 0, kBytes,
                                                     UploadPriority::Immediate, OnComplete, &c, true);
        Check(id != 0, "Immediate 入队必须返回有效任务号");
        Check(c.calls == 1, "Immediate 必须在 Enqueue 内同步回调恰好一次");
        Check(c.state == UploadTaskState::Completed, "Immediate 终态必须是 Completed");
        Check(c.token.IsValid(), "Immediate 同样必须交出真实 token");
        Check(c.completion_reported, "Immediate 同步路径必须回报完成（否则 CB 重用会被拒）");
        Check(c.report_valid && c.report.submits_proven == 1u,
              "Immediate 的提交必须已证明完成");

        const bool ok = VerifyContents(*target, pattern, "Immediate");
        delete target;
        return ok;
    }

    /// 真实几何 IBO 作为目标：生产上传写入后，用观测通道把内容搬出来核对。
    bool RunIboRound(Fixture &f, GpuUploadQueue &upload)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 4242u);

        IndexBuffer *ibo = f.device->CreateIBO(ObjectNameBuilder("UploadUsesIBO"),
                                               IndexType::U32, kIndexCount, pattern,
                                               BufferAllocPolicy::GPUDeviceLocal);
        if (!Check(ibo != nullptr, "GPUDeviceLocal IBO 必须创建成功"))
            return false;

        // 内容镜像只允许在「整条分配」上声明：偏移 0 且范围恰为 count*stride。
        Check(ibo->IsWholeAllocation(),
              "独占 IBO 必须报告整条分配（否则捕获的局部字节会被当成全量）");
        Check(ibo->GetContentSource().NextVersion() == 1,
              "尚无内容时下一个版本必须是 1（0 永远不是合法版本）");

        DeviceBuffer *staging = f.device->CreateBuffer(ObjectNameBuilder("UploadUsesIboSrc"),
                                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                       kBytes, kBytes, pattern,
                                                       BufferAllocPolicy::CPUVisible);
        if (!Check(staging != nullptr, "IBO 轮的 staging 必须创建成功"))
        {
            delete ibo;
            return false;
        }

        Completion c;
        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, ibo, 0, kBytes,
                                                     UploadPriority::Normal, OnComplete, &c, true);
        Check(id != 0, "IBO 入队必须返回有效任务号");
        Check(Drive(upload, [&c] { return c.calls > 0; }) >= 0, "IBO 上传必须收敛");
        Check(c.state == UploadTaskState::Completed, "IBO 上传终态必须是 Completed");
        Check(c.dst_key.owner_id == ibo->GetResourceKey().owner_id,
              "登记的目标身份必须就是这块 IBO");
        Check(c.completion_reported, "IBO 上传必须回报完成");

        // 观测通道：IBO → host-visible，走生产 DeviceQueue 提交并证明完成。
        DeviceBuffer *readback = f.device->CreateBuffer(ObjectNameBuilder("UploadUsesIboRead"),
                                                        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                        kBytes, kBytes, nullptr,
                                                        BufferAllocPolicy::Readback);
        if (!Check(readback != nullptr, "IBO 读回缓冲必须创建成功"))
        {
            delete ibo;
            return false;
        }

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

        delete readback;
        delete ibo;
        return contents_ok;
    }

    /**
     * 「确定未提交」分支：用生产注入点让提交预留在驱动之前失败。
     * 必须走 discard 协议、lane 信号不落地、staging 被安全销毁，
     * 且同一命令缓冲随后仍能正常上传（证明丢弃确实收口了）。
     */
    bool RunNotSubmittedRound(Fixture &f, GpuUploadQueue &upload)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 9u);

        DeviceBuffer *staging = f.device->CreateBuffer(ObjectNameBuilder("UploadUsesNsSrc"),
                                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                       kBytes, kBytes, pattern,
                                                       BufferAllocPolicy::CPUVisible);
        DeviceBuffer *target  = f.device->CreateBuffer(ObjectNameBuilder("UploadUsesNsDst"),
                                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                       kBytes, kBytes, nullptr,
                                                       BufferAllocPolicy::Readback);
        if (!Check(staging != nullptr && target != nullptr, "未提交轮两块缓冲必须创建成功"))
        {
            if (staging) delete staging;
            if (target)  delete target;
            return false;
        }

        const uint64_t lane_before = upload.GetUploadLaneValue();

        SubmissionFaults::Arm(kSubmissionFaultReserveOOM, 1);

        Completion c;
        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, target, 0, kBytes,
                                                     UploadPriority::Normal, OnComplete, &c, true);
        Check(id != 0, "未提交轮入队必须返回有效任务号");
        Check(Drive(upload, [&c] { return c.calls > 0; }) >= 0, "未提交任务必须收敛出终态回调");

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
        const bool recovered = RunUpdateRound(f, upload, 10u, "UploadUsesAfterDiscard");
        Check(recovered, "未提交 discard 之后同一命令缓冲必须仍能正常上传");

        delete target;
        return recovered;
    }

    /**
     * 「结果不可判定」分支：驱动可能已发出。
     * 用途集合被冻结为 Quarantined，staging 可能仍被 GPU 读取 ⇒ 绝不提前销毁；
     * 终态回调照发（上层不能永久停在 Loading），任务留在在飞表保守保活；
     * 此后该命令单元拒绝「无证据上传」，诚实终态失败而不是静默无限重试。
     */
    bool RunUnknownRound(Fixture &f, GpuUploadQueue &upload)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 5u);

        DeviceBuffer *staging = f.device->CreateBuffer(ObjectNameBuilder("UploadUsesUnkSrc"),
                                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                       kBytes, kBytes, pattern,
                                                       BufferAllocPolicy::CPUVisible);
        DeviceBuffer *target  = f.device->CreateBuffer(ObjectNameBuilder("UploadUsesUnkDst"),
                                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                       kBytes, kBytes, nullptr,
                                                       BufferAllocPolicy::Readback);
        if (!Check(staging != nullptr && target != nullptr, "不可判定轮两块缓冲必须创建成功"))
        {
            if (staging) delete staging;
            if (target)  delete target;
            return false;
        }

        const uint64_t lane_before = upload.GetUploadLaneValue();

        SubmissionFaults::Arm(kSubmissionFaultSubmitDriverFail, 1);

        Completion c;
        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, target, 0, kBytes,
                                                     UploadPriority::Normal, OnComplete, &c, true);
        Check(id != 0, "不可判定轮入队必须返回有效任务号");

        // R1：不可判定提交不得在 Update 里提前发业务终态。调用方收到终态就会回收
        // 共享 staging / 目标载荷，而此时 GPU 可能仍在读写它们。
        for (int i = 0; i < 5; ++i)
            upload.Update();

        Check(c.calls == 0, "不可判定提交不得在 Update 里提前发终态（GPU 可能仍在使用）");

        Check(SubmissionFaults::Hits(kSubmissionFaultSubmitDriverFail) == 1u,
              "注入必须真的命中生产驱动失败分支");
        Check(upload.GetUploadLaneValue() == lane_before,
              "不可判定绝不推进 lane 信号值");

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
        Check(upload.FindTask(id) != nullptr, "不可判定任务不得被后续 Update 悄悄完成");

        // 设备级完成证明（WaitIdle）之后，队列才给出唯一业务终态。
        upload.Quiesce();

        Check(c.calls == 1, "Quiesce 后不可判定任务的终态回调必须恰好一次");
        Check(c.submit_unknown, "驱动可能已发出必须标成不可判定");
        Check(c.state == UploadTaskState::Cancelled, "不可判定必须给上层一个终态");
        Check(!c.token.IsValid(), "不可判定不得交出有效 token");
        Check(c.report_valid && c.report.state == ResourceUseSetState::Quarantined,
              "不可判定必须把用途集合冻结为 Quarantined，绝不回滚成未提交");

        for (int i = 0; i < 5; ++i)
            upload.Update();
        Check(c.calls == 1, "不可判定任务的终态回调不得重复");
        Check(upload.FindTask(id) != nullptr, "不可判定任务不得被后续 Update 悄悄完成");

        SubmissionFaults::Clear();

        // 证据链已断 ⇒ 后续上传必须诚实终态失败，而不是无证据继续或无限重试。
        DeviceBuffer *staging2 = f.device->CreateBuffer(ObjectNameBuilder("UploadUsesUnkSrc2"),
                                                        VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                        kBytes, kBytes, pattern,
                                                        BufferAllocPolicy::CPUVisible);
        if (Check(staging2 != nullptr, "隔离后的第二个 staging 必须创建成功"))
        {
            Completion c2;
            const uint64_t id2 = upload.EnqueueBufferCopy(staging2, 0, target, 0, kBytes,
                                                          UploadPriority::Normal, OnComplete, &c2, true);
            Check(id2 != 0, "隔离后入队必须返回有效任务号");
            Check(Drive(upload, [&c2] { return c2.calls > 0; }) >= 0,
                  "隔离后的上传必须终态失败而不是静默无限重试");
            Check(c2.state == UploadTaskState::Cancelled, "隔离后上传必须终态失败");
            Check(!c2.token.IsValid(), "隔离后不得交出任何 token");
        }

        // staging 与目标由调用方持有所有权的部分在此归还；
        // 不可判定任务的 staging 随队列析构（WaitIdle 之后）一起释放。
        delete target;
        return true;
    }
    /**
     * 直接注册为托管载荷的 DeviceBuffer：它自己的 Write/Map 就是写入权威。
     * 写入成功之后镜像必须失效，否则无损卸载会恢复旧字节。
     */
    bool RunDeviceBufferWriteAuthority(Fixture &f)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 1234u);

        DeviceBuffer *buf = f.device->CreateBuffer(
            ObjectNameBuilder("ContentAuthority"),
            VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            kBytes, kBytes, pattern, BufferAllocPolicy::CPUVisible);

        if (!Check(buf != nullptr, "内容权威轮缓冲必须创建成功"))
            return false;

        const uint64 v1 = buf->GetContentSource().NextVersion();
        Check(v1 == 1, "尚无内容时首个版本必须是 1");
        Check(buf->CaptureContent(pattern, kBytes, v1), "必须能捕获初始内容");
        Check(buf->GetContentSource().HasLatestContent(), "捕获后必须报告有最新内容");

        Check(buf->Write(pattern, kBytes), "DeviceBuffer::Write 必须经真实写入路径成功");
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

        delete buf;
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

        IndexBuffer *ibo = f.device->CreateIBO(ObjectNameBuilder("ContentBypass"),
                                               IndexType::U32, kIndexCount, pattern,
                                               BufferAllocPolicy::CPUVisible);

        if (!Check(ibo != nullptr, "绕过包装层轮 IBO 必须创建成功"))
            return false;

        if (!Check(ibo->GetGPUBuffer() != nullptr,
                   "前置：CPUVisible IBO 必须带 staged source"))
        {
            delete ibo;
            return false;
        }

        Check(ibo->CaptureContent(pattern, kBytes, ibo->GetContentSource().NextVersion()),
              "前置：必须能捕获镜像");
        Check(ibo->GetContentSource().HasLatestContent(), "前置：镜像必须有效");

        Check(ibo->GetGPUBuffer()->Write(pattern, 0, kBytes),
              "直接写 staged source 必须成功");
        Check(!ibo->GetContentSource().HasLatestContent(),
              "直接写 staged source 后所有者镜像必须失效");

        delete ibo;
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

    bool RunSharedStagingRound(Fixture &f, GpuUploadQueue &upload)
    {
        const VkDeviceSize baseline = upload.GetCurrentStagingMemory();

        uint32_t pattern[kIndexCount];
        FillPattern(pattern, 99u);

        DeviceBuffer *staging = f.device->CreateBuffer(ObjectNameBuilder("UploadSharedSrc"),
                                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                       kBytes, kBytes, pattern,
                                                       BufferAllocPolicy::CPUVisible);
        if (!Check(staging != nullptr, "共享 staging 必须创建成功"))
            return false;

        constexpr int kN = 3;
        // vkCmdCopyBuffer 的偏移/长度必须 4 字节对齐，不能简单三等分。
        const VkDeviceSize part = kBytes / 4u;

        DeviceBuffer *targets[kN] = {};

        bool created = true;

        for (int i = 0; i < kN; ++i)
        {
            targets[i] = f.device->CreateBuffer(
                ObjectNameBuilder("UploadSharedDst"), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                part, part, nullptr, BufferAllocPolicy::Readback);

            if (!Check(targets[i] != nullptr, "共享 staging 的目标缓冲必须创建成功"))
                created = false;
        }

        SharedStagingCtx ctx;

        if (created)
        {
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

                Check(id != 0, "共享 staging 的每个子任务都必须入队成功");
            }

            Check(Drive(upload, [&ctx] { return ctx.calls >= kN; }) >= 0,
                  "共享 staging 的子任务必须全部收敛");
            Check(ctx.calls == kN, "每个子任务必须恰好一次回调（不得合并或重复）");
            Check(ctx.completed == kN, "共享 staging 的子任务必须全部 Completed");
            Check(ctx.unknown == 0, "正常路径不得出现不可判定提交");
            Check(ctx.tokens[0].IsValid() && ctx.tokens[1].IsValid() && ctx.tokens[2].IsValid(),
                  "每个子任务必须交出各自的真实凭据");
            Check(!(ctx.tokens[0].submit_serial == ctx.tokens[1].submit_serial &&
                    ctx.tokens[1].submit_serial == ctx.tokens[2].submit_serial),
                  "同一 staging 的子任务凭据不得互相冒充");
            Check(ctx.states[0] == UploadTaskState::Completed &&
                  ctx.states[1] == UploadTaskState::Completed &&
                  ctx.states[2] == UploadTaskState::Completed,
                  "每个子任务终态都必须是 Completed");
            Check(upload.GetCurrentStagingMemory() == baseline,
                  "全部子任务完成后 staging 预算才归零（不得提前释放）");

            for (int i = 0; i < kN; ++i)
                Check(!targets[i]->GetContentSource().HasLatestContent(),
                      "GPU 写入后目标镜像必须失效（不得恢复旧字节）");
        }

        // 调用方持有 staging（owns_staging=false），全部子任务完成后由这里回收。
        delete staging;

        for (int i = 0; i < kN; ++i)
            delete targets[i];

        return created;
    }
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

    {
        GpuUploadQueue upload(f.device);

        // 连续 6 轮 > kResourceUseSetMaxSubmits(4)：证明「重用 CB 前确认完成/reset」
        // 真的收敛。任何一条同步路径漏报完成，这里都会在第 5 轮卡死。
        bool reuse_ok = true;
        for (uint32_t round = 0; round < 6u; ++round)
        {
            const AnsiString tag = AnsiString("UploadUsesRound") + AnsiString::numberOf(round);
            if (!RunUpdateRound(f, upload, round * 13u + 1u, tag.c_str()))
                reuse_ok = false;
        }
        Check(reuse_ok, "同一命令缓冲连续 6 轮上传必须全部闭环（超过提交槽上限）");

        Check(RunDeviceBufferWriteAuthority(f),
              "DeviceBuffer 写入/映射必须让内容镜像失效");
        Check(RunStagedSourceWriteAuthority(f),
              "直接写 staged source 必须让所有者镜像失效");
        Check(RunImmediateRound(f, upload), "Immediate 同步路径必须闭环并交接证据");
        Check(RunIboRound(f, upload), "真实几何 IBO 目标必须被生产上传真的写入");
        Check(RunSharedStagingRound(f, upload),
              "共享 staging 的多个子任务必须各自闭环且预算最后归零");
        Check(RunNotSubmittedRound(f, upload), "确定未提交必须走 discard 且可恢复");
        Check(RunUnknownRound(f, upload), "结果不可判定必须保守保活并诚实失败");
    }

    f.Teardown();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestBufferUploadUsesGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestBufferUploadUsesGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}


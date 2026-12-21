// TestBufferRetireGPU.cpp —— rhp-buffer-retire：IBO 生产退休路径的真机证据
//
// 判据不是「接口存在」，而是**真实设备上退休次序与销毁授权真的成立**：
//   1) 先证实 GPU 仍在飞（生产完成预言机给出 Pending）且资源仍存活，再请求退休；
//   2) 未证明完成时泵一条都不销毁；证明完成后读回内容正确，随后恰好销毁一次；
//   3) CPU 借用与 GPU 完成的两种次序（先退休后归还 / 先归还后退休）都不提前销毁；
//   4) 无凭据 / 未静默 / 预留失败一律拒绝且一字未改，清掉故障后重试成功；
//   5) 没有任何完成证明（空预言机 ⇒ Unknown）时记录保守保留；
//   6) 关闭被借用阻塞（Blocked）后，归还 + 泵即可收敛到经准入的 Closed。
//
// 表、域、借用、退休环、完成队列、授权表、上传队列、完成预言机**全是生产实现**，
// 不是试点专用的另一套注册表/提交器。BufferManager 的转发层由 CPU 侧
// TestBufferHandleLifecycle（BO-13）与 TestGeometryRetirement 的源码契约钉住。
//
// 为什么必须有真机这一段：「GPU 是否真的还在读这块缓冲」「读回内容是否真的正确」
// 「VkBuffer 是否真的恰好销毁一次」只有真实设备能证；纯 CPU 侧只能钉次序与契约。
//
// 全程开标准 validation（lunarg + khronos）：注入计数器在收尾断言验证层错误为 0。
//
// 运行：`TestBufferRetireGPU`（仓库根），退出码 0 = 全部通过；无设备环境时自行跳过。

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/GeometryBufferAllocator.h>
#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#include <hgl/render/vulkan/buffer/IndexBuffer.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/DeviceMemory.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/GpuUploadQueue.h>
#include <hgl/scene/module/GpuUploadTask.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestVKValidationCount.h"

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

    constexpr uint32_t     kSmallCount = 256;
    constexpr VkDeviceSize kSmallBytes = VkDeviceSize(kSmallCount) * sizeof(uint32_t);

    // 大拷贝：128 MiB 的 staging→IBO DMA 在真实设备上需要毫秒级时间，
    // 提交返回与预言机查询之间只有微秒级间隔 ⇒ 「仍在飞」是可稳定观测的事实。
    constexpr VkDeviceSize kBigBytes   = VkDeviceSize(128) * 1024 * 1024;
    constexpr uint32_t     kBigCount   = uint32_t(kBigBytes / sizeof(uint32_t));

    uint32_t WordAt(const uint32_t i, const uint32_t seed)
    {
        return (0xA5000000u ^ (i * 2654435761u)) + seed;
    }

    void FillPattern(uint32_t *out, const uint32_t seed)
    {
        for (uint32_t i = 0; i < kSmallCount; ++i)
            out[i] = WordAt(i, seed);
    }

    struct Completion
    {
        int                calls = 0;
        UploadTaskState    state = UploadTaskState::Queued;
        GpuSubmissionToken token;
    };

    void OnComplete(GpuUploadTask *task, void *user)
    {
        Completion *c = static_cast<Completion *>(user);
        if (!c || !task)
            return;

        ++c->calls;
        c->state = task->state;
        c->token = task->submission_token;
    }

    struct Fixture
    {
        Window         *win    = nullptr;
        Instance *inst   = nullptr;
        Device   *device = nullptr;

        // 观测通道：把 IBO 内容搬出来核对。命令缓冲每次现建现销，避免用途集合
        // 的提交槽上限影响多轮读回（观测通道不参与被测退休路径）。
        Queue *obs_queue = nullptr;

        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestBufferRetireGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestBufferRetireGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;   // CreateInstance 失败时不接管所有权
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            obs_queue = device->CreateQueue(ObjectNameBuilder("RetireObsQueue"), 4);
            return obs_queue != nullptr;
        }

        void Teardown()
        {
            SubmissionFaults::Clear();

            if (device)
            {
                RunRawQueueOp(device->GetSubmissionTracker(), device->GetGraphicsQueue(),
                              [this] { return device->WaitIdleResult(); });
            }

            if (obs_queue) { delete obs_queue; obs_queue = nullptr; }

            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功（IBO 已全部经授权表销毁）");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }

            // validation 归实例所有，销毁实例前取快照（含关闭路径的错误）。
            if (validation) validation_errors = validation->TotalErrors();

            if (inst) { delete inst; inst = nullptr; }
            if (win)  { delete win;  win  = nullptr; }
        }
    };

    /// 生产退休底座：句柄表 + 完成队列 + 退休环，与 GraphicsContext 的值成员同构。
    struct RetireFixture
    {
        BufferSlotMap           slots;
        DeferredRetirementQueue retirement;
        BufferRetireRing        ring;

        RetireFixture() : ring(slots, retirement, false) {}

        bool Bind(Device *device)
        {
            const DeviceRuntimeState *attr = device ? device->GetDevAttr() : nullptr;
            const uint64 generation = attr ? attr->device_generation : 0;
            if (generation == 0)
                return false;

            const uint64 domain = GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::Device(ResourceKind::Buffer,
                                           NextContextId(), generation));

            return domain != 0 && slots.BindDomain(domain) && slots.BindDeviceGeneration(generation);
        }

        BufferHandle Register(BufferOwner *payload)
        {
            return CommitBufferRegistration(slots, payload);
        }

    private:

        static uint64 NextContextId()
        {
            static uint64 next = 1;
            return next++;
        }
    };

    void BuildOracle(GpuUploadQueue &upload, MultiQueueCompletionOracle &oracle)
    {
        oracle.Clear();
        oracle.Add(upload.GetTransferQueue());
        oracle.Add(upload.GetGraphicsQueue());
    }

    template<typename Pred>
    int Drive(GpuUploadQueue &upload, Pred pred, const int max_iters = 4000)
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

    /// 用独立观测命令缓冲把 IBO 的若干区段搬进 host-visible 缓冲，并证明该次提交完成。
    bool ObsCopy(Fixture &f, IndexBuffer *ibo, Buffer &dst,
                 const VkBufferCopy *regions, const uint32_t region_count)
    {
        RenderCmdBuffer *cmd = f.device->CreateRenderCommandBuffer(ObjectNameBuilder("RetireObsCmd"));
        if (!Check(cmd != nullptr, "观测命令缓冲必须创建成功"))
            return false;

        bool ok = false;
        const VkCommandBuffer cb = VkCommandBuffer(*cmd);

        if (Check(cmd->Begin(), "观测命令缓冲必须可开始录制"))
        {
            vkCmdCopyBuffer(cb, ibo->GetBuffer(), dst.GetBuffer(), region_count, regions);

            if (Check(cmd->End(), "观测命令缓冲必须可结束录制"))
            {
                const SubmitResult res = f.obs_queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
                if (Check(res.IsSubmitted(), "观测 copy 提交必须成功"))
                    ok = Check(WaitProven(*f.obs_queue, res.token), "观测 token 必须可证明完成");
            }
        }

        delete cmd;
        return ok;
    }

    /// 小块 IBO：全字比对。
    bool ReadbackSmall(Fixture &f, IndexBuffer *ibo, const uint32_t seed, const char *tag)
    {
        Buffer *rb = f.device->CreateBuffer(ObjectNameBuilder("RetireSmallRead"),
                                                  VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                  kSmallBytes, kSmallBytes, nullptr,
                                                  BufferAllocPolicy::Readback);
        if (!Check(rb != nullptr, "小块读回缓冲必须创建成功"))
            return false;

        VkBufferCopy region{};
        region.size = kSmallBytes;

        bool ok = false;
        if (ObsCopy(f, ibo, *rb, &region, 1))
        {
            DeviceMemory *mem    = rb->GetMemory();
            uint32_t     *mapped = mem ? static_cast<uint32_t *>(mem->Map(0, kSmallBytes)) : nullptr;

            if (Check(mapped != nullptr, "小块读回必须可映射"))
            {
                mem->InvalidateMapped();

                bool same = true;
                for (uint32_t i = 0; i < kSmallCount; ++i)
                {
                    if (mapped[i] != WordAt(i, seed))
                    {
                        same = false;
                        GLogError(u8"[FAIL] %s 第 %u 个字读回 %u，期望 %u", tag, i, mapped[i], WordAt(i, seed));
                        break;
                    }
                }
                mem->Unmap();
                ok = Check(same, "小块 IBO 读回必须与写入图案逐字一致");
            }
        }

        BufferLifecycleAccess::Destroy(rb);
        return ok;
    }

    /// 大块 IBO：首 / 中 / 尾三段各 1024 字抽样比对（全量 128 MiB 读回无必要）。
    bool ReadbackBigSample(Fixture &f, IndexBuffer *ibo, const uint32_t seed)
    {
        constexpr uint32_t     kSampleWords = 1024;
        constexpr VkDeviceSize kSampleBytes = VkDeviceSize(kSampleWords) * sizeof(uint32_t);

        const VkDeviceSize offsets[3] = { 0,
                                          kBigBytes / 2 - kSampleBytes / 2,
                                          kBigBytes - kSampleBytes };

        Buffer *rb = f.device->CreateBuffer(ObjectNameBuilder("RetireBigRead"),
                                                  VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                  3 * kSampleBytes, 3 * kSampleBytes, nullptr,
                                                  BufferAllocPolicy::Readback);
        if (!Check(rb != nullptr, "大块读回缓冲必须创建成功"))
            return false;

        VkBufferCopy regions[3];
        for (int i = 0; i < 3; ++i)
        {
            regions[i].srcOffset = offsets[i];
            regions[i].dstOffset = VkDeviceSize(i) * kSampleBytes;
            regions[i].size      = kSampleBytes;
        }

        bool ok = false;
        if (ObsCopy(f, ibo, *rb, regions, 3))
        {
            DeviceMemory *mem    = rb->GetMemory();
            uint32_t     *mapped = mem ? static_cast<uint32_t *>(mem->Map(0, 3 * kSampleBytes)) : nullptr;

            if (Check(mapped != nullptr, "大块读回必须可映射"))
            {
                mem->InvalidateMapped();

                bool same = true;
                for (int r = 0; r < 3 && same; ++r)
                {
                    const uint32_t base = uint32_t(offsets[r] / sizeof(uint32_t));
                    for (uint32_t i = 0; i < kSampleWords; ++i)
                    {
                        const uint32_t got    = mapped[r * kSampleWords + i];
                        const uint32_t expect = WordAt(base + i, seed);
                        if (got != expect)
                        {
                            same = false;
                            GLogError(u8"[FAIL] 大块抽样段 %d 第 %u 个字读回 %u，期望 %u", r, i, got, expect);
                            break;
                        }
                    }
                }
                mem->Unmap();
                ok = Check(same, "大块 IBO 首/中/尾抽样读回必须与写入图案一致");
            }
        }

        BufferLifecycleAccess::Destroy(rb);
        return ok;
    }

    // 与生产 `BufferManager::BorrowIBO` 同构的子类核对：载荷不是 IBO ⇒ 空借用。
    BufferBorrow BorrowIndexOnly(BufferSlotMap &map, const BufferHandle handle)
    {
        BufferBorrow borrow(map, handle);

        if (borrow && borrow->GetBufferKind() != BufferKind::Index)
            return BufferBorrow();

        return borrow;
    }

    /// 建一块已写入图案的小 IBO 并登记进生产句柄表。失败时所有权仍归本函数。
    IndexBuffer *MakeRegisteredIBO(Fixture &f, RetireFixture &rf, const uint32_t seed,
                                   const char *name, BufferHandle &out_handle)
    {
        uint32_t pattern[kSmallCount];
        FillPattern(pattern, seed);

        IndexBuffer *ibo = f.device->CreateIndexBuffer(ObjectNameBuilder(name), IndexType::U32,
                                               kSmallCount, pattern,
                                               BufferAllocPolicy::GPUDeviceLocal);
        if (!Check(ibo != nullptr, "小 IBO 必须创建成功"))
            return nullptr;

        out_handle = rf.Register(ibo);
        if (!Check(out_handle.IsValid(), "IBO 必须登记进生产句柄表"))
        {
            BufferLifecycleAccess::Destroy(ibo);
            return nullptr;
        }

        return ibo;
    }

    /// 走生产上传队列把 staging 写进 IBO，返回真实提交凭据（失败返回无效 token）。
    GpuSubmissionToken UploadToIBO(Fixture &f, GpuUploadQueue &upload, IndexBuffer *ibo,
                                   const uint32_t seed, const char *name, Completion &c)
    {
        uint32_t pattern[kSmallCount];
        FillPattern(pattern, seed);

        Buffer *staging = f.device->CreateBuffer(ObjectNameBuilder(name),
                                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                       kSmallBytes, kSmallBytes, pattern,
                                                       BufferAllocPolicy::CPUVisible);
        if (!Check(staging != nullptr, "上传 staging 必须创建成功"))
            return GpuSubmissionToken();

        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, ibo, 0, kSmallBytes,
                                                     UploadPriority::Normal, OnComplete, &c, true);
        if (!Check(id != 0, "生产入队必须返回有效任务号"))
            return GpuSubmissionToken();

        Check(Drive(upload, [&c] { return c.calls > 0; }) >= 0, "上传必须在有限步内收敛");
        Check(c.state == UploadTaskState::Completed, "上传终态必须是 Completed");
        return c.token;
    }

    /**
     * 内容来源轮（C11 试点前提）：CPU 镜像必须与真实 GPU 字节逐字节一致。
     *
     * 只验证「镜像真的代表这次提交的内容」：创建 IBO 后用与生产工厂同口径的
     * `CaptureContent` 捕获，再从 GPU 真实 copy 读回比对。卸载/恢复本身属 C12。
     */
    bool RunContentMirrorRound(Fixture &f, GpuUploadQueue &upload)
    {
        const uint32_t seed = 90210u;

        uint32_t pattern[kSmallCount];
        FillPattern(pattern, seed);

        // 创建期不直接带数据：GPU 上传必须经生产队列取得**完成证明**后再比对，
        // 否则读回可能早于上传完成，比对结果无意义。
        IndexBuffer *ibo = f.device->CreateIndexBuffer(ObjectNameBuilder("ContentMirrorIBO"),
                                               IndexType::U32, kSmallCount, nullptr,
                                               BufferAllocPolicy::GPUDeviceLocal);
        if (!Check(ibo != nullptr, "内容镜像轮的 IBO 必须创建成功"))
            return false;

        Check(ibo->GetContentSource().GetAbility() == BufferContentAbility::NoSource,
              "未捕获时 IBO 不得声称可无损恢复");

        Completion c;
        const GpuSubmissionToken token = UploadToIBO(f, upload, ibo, seed, "ContentMirrorSrc", c);
        if (!Check(token.IsValid(), "内容镜像轮的上传必须取得真实提交凭据"))
        {
            BufferLifecycleAccess::Destroy(ibo);
            return false;
        }

        const bool captured = Check(ibo->CaptureContent(pattern, kSmallBytes, 1),
                                    "与工厂同口径的内容捕获必须成功");
        Check(ibo->GetContentSource().GetVersion() == 1,
              "内容版本必须如实记录");

        Buffer *rb = f.device->CreateBuffer(ObjectNameBuilder("ContentMirrorRead"),
                                                  VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                  kSmallBytes, kSmallBytes, nullptr,
                                                  BufferAllocPolicy::Readback);
        if (!Check(rb != nullptr, "内容镜像读回缓冲必须创建成功"))
        {
            BufferLifecycleAccess::Destroy(ibo);
            return false;
        }

        bool ok = captured;

        VkBufferCopy region{};
        region.size = kSmallBytes;

        if (ObsCopy(f, ibo, *rb, &region, 1))
        {
            DeviceMemory *mem    = rb->GetMemory();
            uint8_t      *mapped = mem ? static_cast<uint8_t *>(mem->Map(0, kSmallBytes)) : nullptr;

            if (Check(mapped != nullptr, "内容镜像读回必须可映射"))
            {
                mem->InvalidateMapped();

                uint8_t mirror[kSmallBytes];
                uint64  version = 0;

                const bool have_mirror =
                    Check(ibo->GetContentSource().CopyLatest(mirror, sizeof(mirror), 1, version) &&
                          version == 1,
                          "最新版本镜像必须可拷出且版本一致");

                ok = have_mirror &&
                     Check(memcmp(mapped, mirror, sizeof(mirror)) == 0,
                           "GPU 真实字节必须与 CPU 镜像逐字节一致");

                mem->Unmap();
            }
            else
            {
                ok = false;
            }
        }
        else
        {
            ok = false;
        }

        BufferLifecycleAccess::Destroy(rb);
        BufferLifecycleAccess::Destroy(ibo);   // 未登记：所有权仍在本函数
        return ok;
    }

    /**
     * 内容来源的真实写入语义：CPU 写入后镜像必须作废，版本水位前移。
     *
     * 创建时以 nullptr 建 IBO（与几何生产路径一致）→ 捕获一次 → 用生产写入入口
     * 改内容 → 镜像必须立即失效（旧镜像不得再声称可恢复）→ 用 NextVersion 重新
     * 捕获必须成功。这条链不依赖卸载/恢复（属 C12）。
     */
    bool RunContentInvalidationRound(Fixture &f)
    {
        const uint32_t seed = 31415u;

        uint32_t pattern[kSmallCount];
        FillPattern(pattern, seed);

        IndexBuffer *ibo = f.device->CreateIndexBuffer(ObjectNameBuilder("ContentWriteIBO"),
                                               IndexType::U32, kSmallCount, nullptr,
                                               BufferAllocPolicy::CPUVisible);
        if (!Check(ibo != nullptr, "内容写入轮的 IBO 必须创建成功"))
            return false;

        if (!Check(ibo->Write(pattern, kSmallCount), "内容写入轮：写入必须成功"))
        {
            BufferLifecycleAccess::Destroy(ibo);
            return false;
        }

        // 真实写入会让镜像作废：这里先捕获，再写一次，验证作废确实发生。
        if (!Check(ibo->CaptureContent(pattern, kSmallBytes,
                                       ibo->GetContentSource().NextVersion()),
                   "内容写入轮：写入后必须可以捕获镜像"))
        {
            BufferLifecycleAccess::Destroy(ibo);
            return false;
        }

        const uint64 captured_version = ibo->GetContentSource().GetVersion();

        Check(ibo->GetContentSource().HasLatestContent(),
              "内容写入轮：捕获后必须可声称可恢复");

        uint32_t changed[kSmallCount];
        FillPattern(changed, seed + 1u);

        Check(ibo->Write(changed, kSmallCount), "内容写入轮：第二次写入必须成功");
        Check(!ibo->GetContentSource().HasLatestContent(),
              "内容写入轮：写入后旧镜像必须立即作废（不得冒充最新内容）");
        Check(ibo->GetContentSource().NextVersion() == captured_version + 1,
              "内容写入轮：作废后版本水位必须前移，重捕获才能用新版本");
        Check(!ibo->CaptureContent(pattern, kSmallBytes, captured_version),
              "内容写入轮：不得用旧版本把旧镜像重新入册");

        Check(ibo->CaptureContent(changed, kSmallBytes,
                                  ibo->GetContentSource().NextVersion()),
              "内容写入轮：新内容必须可按新版本捕获");

        uint8_t mirror[kSmallBytes];
        uint64  version = 0;
        Check(ibo->GetContentSource().CopyLatest(mirror, sizeof(mirror), 0, version) &&
              version == captured_version + 1 &&
              memcmp(mirror, changed, sizeof(mirror)) == 0,
              "内容写入轮：镜像必须正好是第二次写入的字节");

        BufferLifecycleAccess::Destroy(ibo);
        return true;
    }

    /**
     * 轮次 A：GPU 仍在飞时退休。
     *
     * 先证实 Pending + 资源存活，再退休；未证明完成时泵不动；证明完成后读回正确，
     * 随后恰好销毁一次（授权表存活数回到基线、跟踪对象数下降、重复泵不再销毁）。
     */
    bool RunPendingRound(Fixture &f, GpuUploadQueue &upload, RetireFixture &rf)
    {
        const uint32_t seed = 20260u;

        IndexBuffer *ibo = f.device->CreateIndexBuffer(ObjectNameBuilder("RetireBigIBO"), IndexType::U32,
                                               kBigCount, nullptr, BufferAllocPolicy::GPUDeviceLocal);
        if (!Check(ibo != nullptr, "大块 IBO 必须创建成功"))
            return false;

        Buffer *staging = f.device->CreateBuffer(ObjectNameBuilder("RetireBigSrc"),
                                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                       kBigBytes, kBigBytes, nullptr,
                                                       BufferAllocPolicy::CPUVisible);
        if (!Check(staging != nullptr, "大块 staging 必须创建成功"))
        {
            BufferLifecycleAccess::Destroy(ibo);
            return false;
        }

        {
            DeviceMemory *mem    = staging->GetMemory();
            uint32_t     *mapped = mem ? static_cast<uint32_t *>(mem->Map(0, kBigBytes)) : nullptr;
            if (!Check(mapped != nullptr, "大块 staging 必须可映射"))
            {
                BufferLifecycleAccess::Destroy(staging);
                BufferLifecycleAccess::Destroy(ibo);
                return false;
            }

            for (uint32_t i = 0; i < kBigCount; ++i)
                mapped[i] = WordAt(i, seed);

            mem->Flush(kBigBytes);
            mem->Unmap();
        }

        const BufferHandle h = rf.Register(ibo);
        if (!Check(h.IsValid(), "大块 IBO 必须登记进生产句柄表"))
        {
            BufferLifecycleAccess::Destroy(staging);
            BufferLifecycleAccess::Destroy(ibo);
            return false;
        }

        upload.SetMaxStagingMemory(VkDeviceSize(512) * 1024 * 1024);

        Completion c;
        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, ibo, 0, kBigBytes,
                                                     UploadPriority::Normal, OnComplete, &c, false);
        if (!Check(id != 0, "大块入队必须返回有效任务号"))
        {
            BufferLifecycleAccess::Destroy(staging);
            return false;
        }

        Check(Drive(upload, [&] { return upload.GetTaskState(id) == UploadTaskState::InFlight; }) >= 0,
              "大块拷贝必须进入在飞状态");

        GpuUploadTask *task = upload.FindTask(id);
        if (!Check(task != nullptr, "在飞任务必须可查回"))
        {
            BufferLifecycleAccess::Destroy(staging);
            return false;
        }

        const GpuSubmissionToken token = task->submission_token;
        Check(token.IsValid(), "在飞任务必须已交出真实提交凭据");

        MultiQueueCompletionOracle oracle;
        BuildOracle(upload, oracle);

        // ── 退休前置事实：GPU 仍在飞，资源仍存活 ──
        Check(oracle.Query(token) == SubmissionCompletion::Pending,
              "退休前必须证实 GPU 仍在飞（生产预言机给出 Pending）");
        Check(rf.slots.IsAlive(h), "GPU 在飞时句柄必须仍存活");
        Check(rf.slots.PeekForDiagnostics(h) == ibo, "GPU 在飞时载荷必须仍是这块 IBO");
        Check(c.calls == 0, "GPU 在飞时不得提前回调完成");

        const int live_before    = rf.ring.LedgerLiveCount();
        const size_t tracked_before = f.device->GetTrackedObjectCount();
        const uint64 destroyed_before = rf.ring.GetStats().destroyed;

        Check(rf.ring.RetireDetailed(h, token, "gpu-pending") == BufferRetireRing::RetireResult::Retired,
              "在飞退休必须受理（身份立即失效，载荷等完成证明）");
        Check(!rf.slots.IsAlive(h), "受理后句柄身份必须立即失效");
        Check(rf.ring.PendingRetirementCount() == 1u, "必须留下一条待完成记录");
        Check(rf.ring.LedgerLiveCount() == live_before + 1,
              "载荷必须转入授权表在飞态，而不是被销毁");
        Check(f.device->GetTrackedObjectCount() == tracked_before, "VkBuffer 不得提前销毁");

        // ── 未证明完成 ⇒ 泵一条都不销毁 ──
        Check(rf.ring.Pump(&oracle) == 0, "GPU 未完成时泵必须一条都不销毁");
        Check(rf.ring.LedgerLiveCount() == live_before + 1, "未完成时载荷必须仍在授权表里");
        Check(rf.ring.PendingRetirementCount() == 1u, "未完成时记录必须保留");
        Check(rf.ring.GetStats().destroyed == destroyed_before, "未完成时销毁计数不得前进");

        // ── 等 GPU 真的完成（仍用生产预言机判定）──
        Check(Drive(upload, [&] { return oracle.Query(token) == SubmissionCompletion::Complete; }) >= 0,
              "大块拷贝必须在有限步内被证明完成");
        Check(Drive(upload, [&c] { return c.calls > 0; }) >= 0, "完成回调必须收敛");
        Check(c.calls == 1 && c.state == UploadTaskState::Completed, "完成回调必须恰好一次且终态 Completed");

        // ── 解除等待后读回：此刻载荷仍存活（退休尚未泵）──
        Check(rf.ring.LedgerLiveCount() == live_before + 1, "读回前载荷必须仍存活");
        const bool contents_ok = ReadbackBigSample(f, ibo, seed);
        Check(contents_ok, "解除等待后读回内容必须正确");

        // ── 恰好销毁一次 ──
        const size_t tracked_before_pump = f.device->GetTrackedObjectCount();
        Check(rf.ring.Pump(&oracle) == 1, "完成证明后必须恰好销毁一条");
        Check(rf.ring.LedgerLiveCount() == live_before, "销毁后授权表必须回到基线（无泄漏、无重复）");
        Check(f.device->GetTrackedObjectCount() < tracked_before_pump, "VkBuffer 必须真的被销毁");
        Check(rf.ring.PendingRetirementCount() == 0u, "待完成记录必须清空");
        Check(rf.ring.WaitingBorrowCount() == 0u, "不得留下借用等待项");
        Check(rf.ring.GetStats().destroyed == destroyed_before + 1, "销毁计数必须恰好前进一格");

        Check(rf.ring.Pump(&oracle) == 0, "重复泵不得再销毁");
        Check(rf.ring.LedgerLiveCount() == live_before, "重复泵不得二次销毁");
        Check(rf.ring.GetStats().destroyed == destroyed_before + 1, "重复泵不得推进销毁计数");
        Check(rf.slots.GetStats().live_count == 0u, "句柄表必须回到零存活");

        BufferLifecycleAccess::Destroy(staging);
        return contents_ok;
    }

    /**
     * 轮次 B：CPU 借用与 GPU 完成的两种次序。
     *
     * retire_before_return=true  ⇒ 先退休（借用仍在）后归还：受理为 RetiredPendingUses，
     *                              归还前泵不动，归还后泵恰好销毁一次。
     * retire_before_return=false ⇒ 先归还后退休：受理为 Retired，泵恰好销毁一次。
     * 两条路径都不得提前销毁，且读回内容都必须正确。
     */
    bool RunOrderingRound(Fixture &f, GpuUploadQueue &upload, RetireFixture &rf,
                          const bool retire_before_return)
    {
        const char *tag  = retire_before_return ? "先退休后归还" : "先归还后退休";
        const uint32_t seed = retire_before_return ? 31u : 57u;

        BufferHandle h;
        IndexBuffer *ibo = MakeRegisteredIBO(f, rf, seed, "RetireOrderIBO", h);
        if (!ibo)
            return false;

        BufferBorrow borrow = BorrowIndexOnly(rf.slots, h);
        if (!Check(static_cast<bool>(borrow), "必须能取到带租约的 IBO 借用"))
            return false;

        Completion c;
        const GpuSubmissionToken token = UploadToIBO(f, upload, ibo, seed, "RetireOrderSrc", c);
        if (!Check(token.IsValid(), "必须拿到真实提交凭据"))
            return false;

        MultiQueueCompletionOracle oracle;
        BuildOracle(upload, oracle);
        Check(oracle.Query(token) == SubmissionCompletion::Complete, "本轮上传必须已证明完成");

        // 借用持有期间读回：资源必须仍存活且内容正确。
        Check(rf.slots.IsAlive(h), "借用持有期间句柄必须仍存活");
        const bool contents_ok = ReadbackSmall(f, ibo, seed, tag);
        Check(contents_ok, "借用持有期间读回内容必须正确");

        const int live_before = rf.ring.LedgerLiveCount();
        const uint64 destroyed_before = rf.ring.GetStats().destroyed;

        if (retire_before_return)
        {
            Check(rf.ring.RetireDetailed(h, token, "order-retire-first")
                      == BufferRetireRing::RetireResult::RetiredPendingUses,
                  "借用未归还时退休必须受理为「等借用」");
            Check(!rf.slots.IsAlive(h), "受理后身份必须立即失效");
            Check(rf.ring.WaitingBorrowCount() == 1u, "必须留下一条借用等待项");
            Check(rf.ring.PendingRetirementCount() == 0u, "借用未归还时不得占用完成队列");
            Check(rf.ring.LedgerLiveCount() == live_before + 1,
                  "借用未归还时载荷必须已登记且仍存活（退回 Owned，绝不销毁）");

            Check(rf.ring.Pump(&oracle) == 0, "借用未归还时泵不得销毁");
            Check(rf.ring.WaitingBorrowCount() == 1u, "泵后等待项必须原样保留");
            Check(rf.ring.GetStats().destroyed == destroyed_before, "归还前销毁计数不得前进");

            borrow.Reset();
            Check(rf.ring.LedgerLiveCount() == live_before + 1,
                  "归还本身不得销毁载荷（必须经泵）");

            Check(rf.ring.Pump(&oracle) == 1, "归还后泵必须恰好销毁一次");
        }
        else
        {
            borrow.Reset();
            Check(rf.ring.LedgerLiveCount() == live_before, "归还本身不得销毁载荷");
            Check(rf.slots.IsAlive(h), "未退休时归还借用不得让身份失效");

            Check(rf.ring.RetireDetailed(h, token, "order-return-first")
                      == BufferRetireRing::RetireResult::Retired,
                  "借用已归还时退休必须直接受理");
            Check(!rf.slots.IsAlive(h), "受理后身份必须立即失效");
            Check(rf.ring.WaitingBorrowCount() == 0u, "不得留下借用等待项");
            Check(rf.ring.PendingRetirementCount() == 1u, "必须留下一条待完成记录");
            Check(rf.ring.LedgerLiveCount() == live_before + 1, "载荷必须转入授权表而不是被销毁");

            Check(rf.ring.Pump(&oracle) == 1, "完成已证明时泵必须恰好销毁一次");
        }

        Check(rf.ring.LedgerLiveCount() == live_before, "两种次序都必须回到授权表基线");
        Check(rf.ring.GetStats().destroyed == destroyed_before + 1, "销毁计数必须恰好前进一格");
        Check(rf.ring.PendingRetirementCount() == 0u, "待完成记录必须清空");
        Check(rf.ring.WaitingBorrowCount() == 0u, "借用等待项必须清空");
        Check(rf.slots.GetStats().live_count == 0u, "句柄表必须回到零存活");
        Check(rf.ring.Pump(&oracle) == 0, "重复泵不得再销毁");
        Check(rf.ring.LedgerLiveCount() == live_before, "重复泵不得二次销毁");

        return contents_ok;
    }

    /**
     * 轮次 C：拒绝可重试 + 无证明保守保留。
     *
     * 未静默 / 无凭据 / 预留失败一律拒绝且一字未改；清掉故障后重试成功。
     * 空预言机（没有任何判定依据 ⇒ Unknown）时记录必须保留，换上真预言机才销毁。
     */
    bool RunRejectionRound(Fixture &f, GpuUploadQueue &upload, RetireFixture &rf)
    {
        BufferHandle h;
        IndexBuffer *ibo = MakeRegisteredIBO(f, rf, 91u, "RetireRejectIBO", h);
        if (!ibo)
            return false;

        Check(!f.device->IsQuiesceProven(), "运行期设备不得声称已静默");

        const int live_before = rf.ring.LedgerLiveCount();
        const uint64 destroyed_before = rf.ring.GetStats().destroyed;

        // ① 未静默 ⇒ 静默点释放必须拒绝，且句柄/载荷一字未改。
        Check(rf.ring.RetireQuiesced(h, false, "not-quiesced")
                  == BufferRetireRing::RetireResult::RejectedNoToken,
              "未证明静默时静默点释放必须拒绝");
        Check(rf.slots.IsAlive(h), "拒绝后句柄必须仍存活");
        Check(rf.slots.PeekForDiagnostics(h) == ibo, "拒绝后载荷必须原样保留");
        Check(rf.ring.LedgerLiveCount() == live_before, "拒绝不得改变授权表");
        Check(rf.ring.PendingRetirementCount() == 0u && rf.ring.WaitingBorrowCount() == 0u,
              "拒绝不得留下任何退休记录");

        // ② 无效凭据 ⇒ 拒绝。
        const GpuSubmissionToken invalid;
        Check(rf.ring.RetireDetailed(h, invalid, "invalid-token")
                  == BufferRetireRing::RetireResult::RejectedNoToken,
              "无凭据退休必须拒绝");
        Check(rf.slots.IsAlive(h), "无凭据拒绝后句柄必须仍存活");

        // ③ 预留失败 ⇒ 拒绝；清掉注入后重试成功。
        Completion c;
        const GpuSubmissionToken token = UploadToIBO(f, upload, ibo, 91u, "RetireRejectSrc", c);
        if (!Check(token.IsValid(), "必须拿到真实提交凭据"))
            return false;

        rf.retirement.SetReserveFailureForTesting(true);
        Check(rf.ring.RetireDetailed(h, token, "reserve-fail")
                  == BufferRetireRing::RetireResult::RejectedQueue,
              "完成队列预留失败时退休必须拒绝");
        Check(rf.slots.IsAlive(h), "预留失败后句柄必须仍存活（可重试）");
        Check(rf.ring.PendingRetirementCount() == 0u, "预留失败不得留下半条记录");
        // 拒绝路径只回滚「在飞」标记：载荷已登记为 Owned 且仍由环持有，既没销毁也没泄漏。
        Check(rf.ring.LedgerLiveCount() == live_before + 1,
              "预留失败后载荷必须仍存活（退回 Owned，绝不销毁）");
        Check(rf.slots.PeekForDiagnostics(h) == ibo, "预留失败不得改变槽内所有权");
        rf.retirement.SetReserveFailureForTesting(false);

        Check(rf.ring.RetireDetailed(h, token, "retry") == BufferRetireRing::RetireResult::Retired,
              "清掉故障后同一凭据重试必须成功");
        Check(!rf.slots.IsAlive(h), "重试成功后身份必须失效");
        Check(rf.ring.PendingRetirementCount() == 1u, "重试成功必须留下一条待完成记录");

        // ④ 没有任何判定依据（空预言机 ⇒ Unknown）⇒ 保守保留。
        MultiQueueCompletionOracle empty;
        Check(empty.Query(token) == SubmissionCompletion::Unknown, "空预言机必须给出 Unknown");
        Check(rf.ring.Pump(&empty) == 0, "无完成证明时泵必须一条都不销毁");
        Check(rf.ring.PendingRetirementCount() == 1u, "无证明时记录必须保留");
        Check(rf.ring.LedgerLiveCount() == live_before + 1, "无证明时载荷必须仍存活");
        Check(rf.ring.GetStats().destroyed == destroyed_before, "无证明时销毁计数不得前进");

        //  nullptr 预言机同样不得销毁。
        Check(rf.ring.Pump(nullptr) == 0, "空指针预言机必须一条都不销毁");
        Check(rf.ring.PendingRetirementCount() == 1u, "空指针预言机后记录必须保留");

        // ⑤ 换上真预言机 ⇒ 恰好销毁一次。
        MultiQueueCompletionOracle oracle;
        BuildOracle(upload, oracle);
        Check(oracle.Query(token) == SubmissionCompletion::Complete, "真预言机必须给出 Complete");
        Check(rf.ring.Pump(&oracle) == 1, "有完成证明后必须恰好销毁一条");
        Check(rf.ring.LedgerLiveCount() == live_before, "销毁后授权表必须回到基线");
        Check(rf.ring.GetStats().destroyed == destroyed_before + 1, "销毁计数必须恰好前进一格");
        Check(rf.slots.GetStats().live_count == 0u, "句柄表必须回到零存活");

        return true;
    }

    /**
     * 轮次 D：关闭被阻塞后收敛。
     *
     * 借用未归还 ⇒ TryClose 返回 BlockedByUses 并给出具体归因；归还 + 泵之后
     * 占用清零，重试关闭经准入通过（Closed + ClosedViaAdmission）。
     */
    bool RunCloseConvergenceRound(Fixture &f, GpuUploadQueue &upload, RetireFixture &rf)
    {
        BufferHandle h;
        IndexBuffer *ibo = MakeRegisteredIBO(f, rf, 123u, "RetireCloseIBO", h);
        if (!ibo)
            return false;

        BufferBorrow borrow = BorrowIndexOnly(rf.slots, h);
        if (!Check(static_cast<bool>(borrow), "必须能取到带租约的 IBO 借用"))
            return false;

        Completion c;
        const GpuSubmissionToken token = UploadToIBO(f, upload, ibo, 123u, "RetireCloseSrc", c);
        if (!Check(token.IsValid(), "必须拿到真实提交凭据"))
            return false;

        const int live_before = rf.ring.LedgerLiveCount();

        Check(rf.ring.RetireDetailed(h, token, "close-blocked")
                  == BufferRetireRing::RetireResult::RetiredPendingUses,
              "借用未归还时退休必须受理为「等借用」");

        BufferSlotMap::CloseBlockers blockers;
        Check(rf.slots.TryClose(nullptr, &blockers) == BufferSlotMap::CloseResult::BlockedByUses,
              "仍有借用时关闭必须被阻塞");
        Check(blockers.borrow_slots == 1u, "阻塞归因必须指出恰好一个借用槽位");
        Check(!rf.slots.ClosedViaAdmission(), "被阻塞的关闭不得声称经准入通过");
        Check(rf.ring.LedgerLiveCount() == live_before + 1,
              "关闭被阻塞时载荷必须仍存活（已登记未销毁）");

        borrow.Reset();

        MultiQueueCompletionOracle oracle;
        BuildOracle(upload, oracle);
        Check(rf.ring.Pump(&oracle) == 1, "归还后泵必须恰好销毁一次");
        Check(rf.ring.LedgerLiveCount() == live_before, "销毁后授权表必须回到基线");
        Check(rf.ring.WaitingBorrowCount() == 0u && rf.ring.PendingRetirementCount() == 0u,
              "退休环必须完全收敛");

        Check(!rf.slots.PeekCloseBlockers().Any(), "收敛后不得再有任何占用挡住关闭");
        Check(rf.slots.TryClose(nullptr, &blockers) == BufferSlotMap::CloseResult::Closed,
              "占用清完后重试关闭必须成功");
        Check(rf.slots.ClosedViaAdmission(), "关闭必须经准入通过");
        Check(rf.slots.GetStats().live_count == 0u, "关闭后句柄表必须零存活");

        return true;
    }

    /**
     * 轮次 E：真实设备上「上传在飞时撤销」的终态收敛。
     *
     * 大块 DMA 在提交后仍处于 InFlight（与 RunPendingRound 同一可观测事实）；
     * 此时 CancelUpload 必须把任务置为 Discarded，随后 Update 补发**恰好一次**
     * 终态回调（携带 Discarded），并释放 staging 记账。之后设备关闭必须收敛，
     * 不能因为撤销留下悬挂的提交/缓冲。
     */
    bool RunCancelledInflightRound(Fixture &f, GpuUploadQueue &upload)
    {
        const uint32_t seed = 20261u;

        IndexBuffer *ibo = f.device->CreateIndexBuffer(ObjectNameBuilder("CancelInflightIBO"),
                                               IndexType::U32, kBigCount, nullptr,
                                               BufferAllocPolicy::GPUDeviceLocal);
        if (!Check(ibo != nullptr, "撤销轮 IBO 必须创建成功"))
            return false;

        Buffer *staging = f.device->CreateBuffer(ObjectNameBuilder("CancelInflightSrc"),
                                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                                       kBigBytes, kBigBytes, nullptr,
                                                       BufferAllocPolicy::CPUVisible);
        if (!Check(staging != nullptr, "撤销轮 staging 必须创建成功"))
        {
            BufferLifecycleAccess::Destroy(ibo);
            return false;
        }

        upload.SetMaxStagingMemory(VkDeviceSize(512) * 1024 * 1024);

        Completion c;
        const uint64_t id = upload.EnqueueBufferCopy(staging, 0, ibo, 0, kBigBytes,
                                                     UploadPriority::Normal, OnComplete, &c, false);
        if (!Check(id != 0, "撤销轮入队必须返回有效任务号"))
        {
            BufferLifecycleAccess::Destroy(staging);
            BufferLifecycleAccess::Destroy(ibo);
            return false;
        }

        if (!Check(Drive(upload, [&] { return upload.GetTaskState(id) == UploadTaskState::InFlight; }) >= 0,
                   "撤销轮大块拷贝必须进入在飞状态"))
        {
            BufferLifecycleAccess::Destroy(ibo);
            return false;
        }

        Check(c.calls == 0, "撤销前不得已经回调完成");
        Check(upload.CancelUpload(id), "在飞任务必须可撤销");
        Check(upload.GetTaskState(id) == UploadTaskState::Discarded,
              "在飞撤销后必须处于 Discarded");

        Check(Drive(upload, [&] { return c.calls > 0; }) >= 0,
              "撤销后必须在有限步内补发终态回调");
        Check(c.calls == 1, "终态回调必须恰好一次");
        Check(c.state == UploadTaskState::Discarded, "终态回调必须携带 Discarded");

        // 再轮询不得重复通知。
        for (int i = 0; i < 8; ++i)
            upload.Update();
        Check(c.calls == 1, "撤销终态回调不得重复派发");

        ValueArray<GpuUploadTask *> completed;
        upload.ExtractCompletedTasks(completed);

        bool found = false;
        for (int i = 0; i < completed.GetCount(); ++i)
        {
            if (completed[i] && completed[i]->task_id == id)
                found = true;

            delete completed[i];
        }

        Check(found, "撤销任务必须进入完成表");
        Check(upload.FindTask(id) == nullptr, "完成表提取后任务必须从任务表注销");

        if (!Check(f.device->WaitIdleResult() == VK_SUCCESS, "撤销后设备必须能静默收敛"))
            return false;

        // staging 由本用例持有（入队时未移交所有权）：设备静默后自行释放。
        BufferLifecycleAccess::Destroy(staging);
        BufferLifecycleAccess::Destroy(ibo);
        return true;
    }

}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferRetireGPU"));

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        f.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    {
        GpuUploadQueue upload(f.device);

        Check(RunContentMirrorRound(f, upload),
              "CPU 内容镜像必须与真实 GPU 字节一致（试点无损卸载的前提）");

        Check(RunContentInvalidationRound(f),
              "CPU 写入必须让内容镜像作废并前移版本水位");

        {
            RetireFixture rf;
            if (Check(rf.Bind(f.device), "Buffer 句柄域必须绑定到真实设备代"))
                Check(RunPendingRound(f, upload, rf), "GPU 在飞时退休必须不提前销毁且读回正确");
        }

        {
            RetireFixture rf;
            if (Check(rf.Bind(f.device), "先退休后归还轮的句柄域必须绑定成功"))
                Check(RunOrderingRound(f, upload, rf, true), "先退休后归还必须不提前销毁");
        }

        {
            RetireFixture rf;
            if (Check(rf.Bind(f.device), "先归还后退休轮的句柄域必须绑定成功"))
                Check(RunOrderingRound(f, upload, rf, false), "先归还后退休必须不提前销毁");
        }

        {
            RetireFixture rf;
            if (Check(rf.Bind(f.device), "拒绝重试点的句柄域必须绑定成功"))
                Check(RunRejectionRound(f, upload, rf), "拒绝必须可重试且无证明时保守保留");
        }

        {
            RetireFixture rf;
            if (Check(rf.Bind(f.device), "关闭收敛轮的句柄域必须绑定成功"))
                Check(RunCloseConvergenceRound(f, upload, rf), "关闭 Blocked 后必须收敛");
        }

        // 撤销轮不需要退休夹具，直接用同一上传队列。
        Check(RunCancelledInflightRound(f, upload), "真机在飞上传撤销必须恰好通知一次并收敛");
    }

    f.Teardown();

    Check(f.validation_errors == 0u,
          "0 Validation Error：验证层全程（含关闭路径）不得报任何错误");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestBufferRetireGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestBufferRetireGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
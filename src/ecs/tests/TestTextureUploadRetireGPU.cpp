// TestTextureUploadRetireGPU.cpp —— rh6-upload：纹理上传端到端与三态回收的真机证据
//
// 判据不是「接口存在」，而是**真实设备上 BufferToImage 生产链的终态语义成立**：
//   R1 正常完成：生产入口 CreateTexture2DAsync 入队 → UpdateUploadQueue 派发 →
//      完成回调恰好一次；lane 信号值递增（提交成功才 Commit）；staging 记账退还；
//      ReadbackTexture 逐字节比对证明像素真的进了显存；随后 Destory + 宽限泵回收。
//   R2 Queued 取消：入队后不派发直接 CancelUpload → 恰好一次 Cancelled 回调；
//      lane 不推进（从未提交）；消费契约 = 调用方对 Cancelled 目标纹理显式 Destory。
//   R3 InFlight 取消：派发后 CancelUpload → GPU 完成后恰好一次 Discarded 回调；
//      目标纹理由 UpdateUploadQueue 自行走宽限销毁（调用方不得重复 Destory）；
//      设备追踪对象计数回到轮次基线，证明无泄漏。
//   R4 派发失败（生产注入点 kSubmissionFaultSubmitDriverFail）：失败走 Cancelled
//      补发恰好一次；命中计数>0（真走了该分支）；lane 不推进、staging 记账退还；
//      清障后同数据重试成功（队列未被一次性失败打坏）。
//
// 夹具与 PL8（TestResourceTelemetryProductionLifetime）同源：64x64 窗口 +
// 开 standard validation 的实例 + 真实设备，再经 GraphicsContext::Initialize()
// 拿到**设备背书**的 TextureManager（生产实现，非裸队列特化）。
// 全程无设备 ⇒ [SKIP]（不算通过）；设备就位后任何失败一律判红。
// 收尾硬判据：上下文与设备都经正式 Close 到终态；设备追踪对象数归零；
// 验证层错误（含关闭路径）为 0。
//
// 运行：仓库根目录（ctest 已注册 WORKING_DIRECTORY），退出码 0 = 全部通过。

#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GpuUploadQueue.h>
#include <hgl/scene/module/GpuUploadTask.h>
#include <hgl/scene/module/TextureManager.h>
#include "LifecycleTestAccess.h"
#include <hgl/common/RenderOptions.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/platform/Window.h>
#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/TextureRetireClock.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Format.h>
#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/VKObjectNameBuilder.h>
#include <hgl/render/vulkan/buffer/DeviceMemoryPool.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/VKTextureCreateInfo.h>
#include <hgl/render/vulkan/VKTextureReadback.h>

#include "TestVKValidationCount.h"

#include <cstring>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_passed = 0;
    int g_failed = 0;
    int g_skipped = 0;

    void Skip(const char *reason)
    {
        ++g_skipped;
        GLogInfo(u8"[SKIP] %s", reason);
    }

    bool Check(bool condition, const char *message)
    {
        if (condition)
        {
            ++g_passed;
            return true;
        }

        ++g_failed;
        GLogError(u8"[FAIL] %s", message);
        return false;
    }

    // ── 像素图样：每个像素可由 (index, seed) 复算，源与比对共用同一函数 ──
    uint32_t PixelAt(uint32_t i, uint32_t seed)
    {
        return (0x5A7E0000u ^ (i * 2654435761u)) + seed;
    }

    void FillPattern(uint32_t *out, uint32_t count, uint32_t seed)
    {
        for (uint32_t i = 0; i < count; ++i)
            out[i] = PixelAt(i, seed);
    }

    // 回调记录：终态判定只信回调现场捕获的状态与纹理指针（任务对象随后即被删除）。
    struct UploadRecord
    {
        int             calls   = 0;
        UploadTaskState state   = UploadTaskState::Queued;
        Texture        *texture = nullptr;
    };

    void OnUpload(GpuUploadTask *task, void *user)
    {
        UploadRecord *rec = static_cast<UploadRecord *>(user);
        if (!rec || !task)
            return;

        ++rec->calls;
        rec->state   = task->state;
        rec->texture = task->target_texture;
    }

    // 构造生产口径的 RGBA8 直传 tci（堆上，所有权移交 CreateTexture2DAsync）。
    // usage 额外加 TRANSFER_SRC：本测试用 ReadbackTexture 做内容断言（头注已声明约束）。
    TextureCreateInfo *MakeRGBA8TCI(const void *pixels,
                                    uint32_t w, uint32_t h,
                                    const char *name)
    {
        ColorTextureCreateInfo *tci = new ColorTextureCreateInfo(
            PF_RGBA8UN, VkExtent2D{ w, h }, U8String((const u8char *)name));

        tci->pixels         = const_cast<void *>(pixels);
        tci->total_bytes    = VkDeviceSize(w) * h * 4;
        tci->origin_mipmaps = 1;
        tci->target_mipmaps = 1;
        tci->usage |= ImageUsageFlagBits::eTransferSrc;

        return tci;
    }

    struct DeviceProbe
    {
        Window         *win    = nullptr;
        Instance *inst   = nullptr;
        Device   *device = nullptr;

        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors       = 0;
        size_t   device_residual_objects = 0;
        bool     device_close_terminal   = false;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TextureUploadRetireProbe"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TextureUploadRetireProbe"), validation, &cili);
            if (!inst)
            {
                delete validation;   // CreateInstance 失败时不接管所有权
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            return device != nullptr;
        }

        void Teardown()
        {
            if (device)
            {
                device->WaitIdle();
                SubmissionFaults::Clear();

                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                device_close_terminal   = report.IsTerminalSuccess();
                device_residual_objects = device->GetTrackedObjectCount();
                GLogInfo(u8"[rh6-upload] 设备关闭报告：%s", report.ToString().c_str());

                delete device;
                device = nullptr;
            }

            // validation 归实例所有，销毁实例前取快照（含关闭路径的错误）。
            if (validation) validation_errors = validation->TotalErrors();

            if (inst) { delete inst; inst = nullptr; }
            if (win)  { delete win;  win  = nullptr; }
        }
    };

    void TestTextureUploadRetirement()
    {
        DeviceProbe probe;
        if (!probe.Setup())
        {
            probe.Teardown();
            Skip("建不出真实 Vulkan 设备（窗口/实例/设备任一环失败），纹理上传真机链未验证");
            return;
        }

        // GraphicsContext 析构按 fail-fast 契约 abort：关闭未到终态宁可丢弃所有权
        // （泄漏一个上下文）也不把契约违约升级成整个套件的崩溃（PL8 同口径）。
        hgl::AutoDelete<GraphicsContext> graphics { new GraphicsContext(probe.device) };

        auto close_terminal = [&probe, &graphics]() -> bool
        {
            if (probe.device)
            {
                DeviceCloseReport step;
                (void)probe.device->PrepareCloseGate(DeviceClosePolicy::Default());
                (void)probe.device->CloseStopAdmissions(step);
                (void)probe.device->CloseResolveRecorded(step);
                (void)probe.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step);
                (void)probe.device->CloseQuiesce(step);
            }

            for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
                graphics->Close();

            if (graphics->IsClosed())
                return true;

            const DeviceCloseReport &report = graphics->GetCloseReport();
            GLogError(u8"rh6-upload 关闭未到终态：status=%d stage=%d，丢弃上下文所有权以免中止套件",
                      static_cast<int>(report.status), static_cast<int>(report.stage));
            graphics.Discard();
            return false;
        };

        if (!graphics->Initialize())
        {
            Check(false, "设备已就位，GraphicsContext::Initialize() 必须完成（失败即缺陷，不算环境跳过）");
            Check(close_terminal(), "上下文必须关闭到终态（Initialize 失败退出路径）");
            probe.Teardown();
            return;
        }

        TextureManager *tm = graphics->GetTextureManager();
        if (!tm || !tm->GetUploadQueue())
        {
            Check(false, "设备已就位，TextureManager 与其生产上传队列必须就绪（失败即缺陷）");
            Check(close_terminal(), "上下文必须关闭到终态（管理器未就绪退出路径）");
            probe.Teardown();
            return;
        }

        GpuUploadQueue *queue  = tm->GetUploadQueue();
        Device   *device = probe.device;

        // 泵一轮让 EnsureResources 落地，再记录后端形态（transfer 支路存在与否都算真机证据）。
        tm->UpdateUploadQueue();
        GLogInfo(u8"[rh6-upload] transfer 队列=%s graphics 队列=%s",
                 queue->GetTransferQueue() ? "有" : "无(回落 graphics)",
                 queue->GetGraphicsQueue() ? "有" : "无");

        // 读回托管 wrapper 是设备级懒创建常驻设施（GetReadbackQueue 的 16 个 fence 环，
        // 直到设备 Close 才销毁）。若留给 R1 的首次读回触发创建，这 16 个 VkFence 会
        // 永久落在 R1 基线之外，使「轮次追踪数回到基线」永远不成立。此处先预热，
        // 让各轮的 tracked0 只度量该轮自己创建的纹理/上传资源。
        Check(device->GetReadbackQueue() != nullptr,
              "读回托管队列必须可在真机设备上创建（轮次基线预热，失败即缺陷）");

        // 有界泵：每轮先排空设备再 Update，直到谓词成立或轮次耗尽。
        auto pump_until = [&](const UploadRecord &rec, int max_rounds) -> bool
        {
            for (int i = 0; i < max_rounds; ++i)
            {
                device->WaitIdle();
                tm->UpdateUploadQueue();
                if (rec.calls > 0)
                    return true;
            }
            return rec.calls > 0;
        };

        // ── 退休时钟（rh7-texture-bindless-clock-migration）──────────────────
        // 阈值与水位都取自「已成功提交」计数（R3-G）：空转 UpdateUploadQueue 不再
        // 推进任何回收。这里绑定真实队列，并用空提交把时钟往前推。
        hgl::render::vulkan::Queue *clock_queue = queue->GetGraphicsQueue() ? queue->GetGraphicsQueue()
                                                             : queue->GetTransferQueue();
        if (!Check(clock_queue != nullptr, "退休时钟必须绑定到真实 Queue（失败即缺陷）"))
        {
            Check(close_terminal(), "上下文必须关闭到终态（时钟缺失退出路径）");
            probe.Teardown();
            return;
        }
        tm->SetRetireClockQueue(clock_queue);

        // 一次空提交：推进提交序号，并在 WaitIdle 后让完成水位追平。
        auto tick_clock = [&]() -> bool
        {
            RenderCmdBuffer *cmd =
                device->CreateRenderCommandBuffer(ObjectNameBuilder("TexRetireClockCmd"));
            if (!cmd)
                return false;

            bool ok = cmd->Begin() && cmd->End();
            if (ok)
            {
                const SubmitResult res = clock_queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
                ok = res.IsSubmitted();
            }

            // 必须等 GPU 执行完再归还命令缓冲：pending 状态下 vkFreeCommandBuffers 违反
            // VUID-vkFreeCommandBuffers-pCommandBuffers-00047。
            if (ok)
                device->WaitIdle();
            delete cmd;
            return ok;
        };

        // 与读回队列同理：命令池与 fence 环是懒创建的常驻设施，必须先预热，
        // 否则它们会永久落在各轮 tracked0 之外，使「回到基线」永远不成立。
        Check(tick_clock(), "退休时钟预热提交必须成功（失败即缺陷）");

        // 凭据泵：Destory 之后推进 kTextureRetireEpochDelay+extra 次**真实提交**，
        // 每次都等完成再 Update，保证 pending 到期真删。
        auto pump_retire = [&](int extra_rounds)
        {
            for (int i = 0; i < int(kTextureRetireEpochDelay) + extra_rounds; ++i)
            {
                Check(tick_clock(), "凭据泵：推进退休时钟的空提交必须成功");
                tm->UpdateUploadQueue();
            }
        };

        // ── R1 正常完成：回调恰好一次 + lane 递增 + 记账退还 + 内容逐字节 + 宽限回收 ──
        {
            const uint64_t   lane0     = queue->GetUploadLaneValue();
            const VkDeviceSize stg0    = queue->GetCurrentStagingMemory();
            const size_t     tracked0  = device->GetTrackedObjectCount();
            const DeviceMemoryPoolStats pool0 = device->GetMemoryPool()->GetStats();

            static uint32_t px1[16 * 16];
            FillPattern(px1, 16 * 16, 0x1111u);

            UploadRecord rec1;
            const uint64_t id1 = tm->CreateTexture2DAsync(
                MakeRGBA8TCI(px1, 16, 16, "RH6_R1_Upload"),
                UploadPriority::High, 0, OnUpload, &rec1);

            Check(id1 != 0, "R1 CreateTexture2DAsync 必须返回非 0 任务 id");
            Check(rec1.calls == 0, "R1 入队阶段不得有回调");
            Check(id1 != 0 && tm->GetUploadState(id1) == UploadTaskState::Queued,
                  "R1 派发前状态必须是 Queued");

            tm->UpdateUploadQueue();   // 派发（提交成功 ⇒ InFlight）
            const bool done = pump_until(rec1, 100);

            Check(done, "R1 有界泵内必须收到完成回调");
            Check(rec1.calls == 1, "R1 完成回调必须恰好一次");
            Check(rec1.state == UploadTaskState::Completed, "R1 终态必须是 Completed");
            Check(rec1.texture != nullptr, "R1 完成任务必须携带目标纹理");
            Check(queue->GetUploadLaneValue() > lane0, "R1 提交成功后 lane 信号值必须递增");
            Check(queue->GetCurrentStagingMemory() == stg0,
                  "R1 完成后 staging 记账必须退还到基线");
            Check(id1 != 0 && tm->GetUploadState(id1) == UploadTaskState::Completed,
                  "R1 任务提取后 GetUploadState 必须报 Completed（完成历史）");

            // 内容断言：GPU→CPU 读回逐字节比对（纹理带 TRANSFER_SRC，单 mip 单层）。
            ValueArray<uint8_t> rb;
            TextureReadbackInfo info;
            const bool readback = rec1.texture && ReadbackTexture(device, rec1.texture, rb, &info);
            Check(readback, "R1 ReadbackTexture 必须成功");
            Check(info.valid && info.width == 16 && info.height == 16 &&
                      info.pixel_size == 4 && info.format == VK_FORMAT_R8G8B8A8_UNORM,
                  "R1 读回描述必须与创建的 16x16 RGBA8 一致");
            Check(rb.GetCount() == int(16 * 16 * 4) &&
                      std::memcmp(rb.GetData(), px1, rb.GetCount()) == 0,
                  "R1 读回像素必须与源图样逐字节一致");

            // 退休：消费方显式 Destory ⇒ 提交凭据到期后 UpdateUploadQueue 真删；追踪对象回基线。
            if (rec1.texture) TextureManagerTestAccess::Destroy(*tm, rec1.texture);
            pump_retire(2);
            const DeviceMemoryPoolStats pool1 = device->GetMemoryPool()->GetStats();
            const size_t idle_chunk_delta = pool1.idle_chunks > pool0.idle_chunks
                ? static_cast<size_t>(pool1.idle_chunks - pool0.idle_chunks) : 0u;
            Check(pool1.live_sub_allocations == pool0.live_sub_allocations,
                  "R1 设备内存池活子分配数必须回到轮次基线（纹理与读回 staging 已释放）");
            Check(device->GetTrackedObjectCount() == tracked0 + idle_chunk_delta,
                  "R1 设备追踪对象数增量只能等于内存池新保留的空闲 Chunk（无纹理/VkBuffer 泄漏）");
        }

        // ── R2 Queued 取消：一次 Cancelled 回调、lane 不推进、消费方负责 Destory ──
        {
            const uint64_t   lane0     = queue->GetUploadLaneValue();
            const VkDeviceSize stg0    = queue->GetCurrentStagingMemory();
            const size_t     tracked0  = device->GetTrackedObjectCount();

            static uint32_t px2[8 * 8];
            FillPattern(px2, 8 * 8, 0x2222u);

            UploadRecord rec2;
            const uint64_t id2 = tm->CreateTexture2DAsync(
                MakeRGBA8TCI(px2, 8, 8, "RH6_R2_QueuedCancel"),
                UploadPriority::Low, 0, OnUpload, &rec2);

            Check(id2 != 0, "R2 CreateTexture2DAsync 必须返回非 0 任务 id");
            Check(tm->CancelUpload(id2), "R2 Queued 任务取消必须返回 true");
            Check(rec2.calls == 0, "R2 Cancel 本身不得就地补发回调（由生产泵统一发）");

            tm->UpdateUploadQueue();   // 泵到终态：Cancelled 恰好补发一次
            Check(rec2.calls == 1, "R2 Cancelled 回调必须恰好一次");
            Check(rec2.state == UploadTaskState::Cancelled, "R2 终态必须是 Cancelled");
            Check(rec2.texture != nullptr, "R2 Cancelled 任务仍须携带目标纹理（消费方负责回收）");
            Check(queue->GetUploadLaneValue() == lane0, "R2 从未提交，lane 值必须不动");
            Check(queue->GetCurrentStagingMemory() == stg0, "R2 取消后 staging 记账必须退还");

            tm->UpdateUploadQueue();
            tm->UpdateUploadQueue();
            Check(rec2.calls == 1, "R2 后续泵不得重复回调");

            // 消费契约：Queued 取消的目标纹理由调用方 Destory（管理器不管 Cancelled）。
            if (rec2.texture) TextureManagerTestAccess::Destroy(*tm, rec2.texture);
            pump_retire(2);
            Check(device->GetTrackedObjectCount() == tracked0,
                  "R2 凭据泵后设备追踪对象数必须回到轮次基线");
        }

        // ── R3 InFlight 取消：一次 Discarded 回调，目标纹理由 UpdateUploadQueue 自动回收 ──
        {
            const uint64_t lane0    = queue->GetUploadLaneValue();
            const size_t   tracked0 = device->GetTrackedObjectCount();

            static uint32_t px3[32 * 32];
            FillPattern(px3, 32 * 32, 0x3333u);

            UploadRecord rec3;
            const uint64_t id3 = tm->CreateTexture2DAsync(
                MakeRGBA8TCI(px3, 32, 32, "RH6_R3_InFlightCancel"),
                UploadPriority::Normal, 0, OnUpload, &rec3);

            Check(id3 != 0, "R3 CreateTexture2DAsync 必须返回非 0 任务 id");

            tm->UpdateUploadQueue();   // 派发进 InFlight（未排空 ⇒ 此刻不应有回调）
            Check(rec3.calls == 0, "R3 派发轮不得提前回调");
            Check(tm->CancelUpload(id3), "R3 InFlight 任务取消必须返回 true");
            Check(queue->GetUploadLaneValue() > lane0, "R3 派发已成功提交，lane 值必须递增");

            const bool done = pump_until(rec3, 100);   // 内部先 WaitIdle（水位判据）再泵

            Check(done, "R3 Discarded 回调必须在有界泵内到达");
            Check(rec3.calls == 1, "R3 Discarded 回调必须恰好一次");
            Check(rec3.state == UploadTaskState::Discarded, "R3 终态必须是 Discarded");
            Check(rec3.texture != nullptr, "R3 回调现场必须能看到目标纹理指针（回收前）");

            // Discarded 的 Destory 由 UpdateUploadQueue 完成（提取轮已入宽限表）：
            // 消费方不得再手动 Destory（双重入队即缺陷）。宽限到期后真删 ⇒ 追踪数回基线。
            pump_retire(3);
            Check(device->GetTrackedObjectCount() == tracked0,
                  "R3 Discarded 纹理必须由管理器自动回收，宽限泵后追踪对象数回基线");
        }

        // ── R4 派发失败注入：Cancelled + lane 不动 + 记账退还，清障后重试成功 ──
        {
            const uint64_t   lane0     = queue->GetUploadLaneValue();
            const VkDeviceSize stg0    = queue->GetCurrentStagingMemory();
            const size_t     tracked0  = device->GetTrackedObjectCount();

            static uint32_t px4[8 * 8];
            FillPattern(px4, 8 * 8, 0x4444u);

            UploadRecord rec4;
            const uint64_t id4 = tm->CreateTexture2DAsync(
                MakeRGBA8TCI(px4, 8, 8, "RH6_R4_SubmitFail"),
                UploadPriority::Normal, 0, OnUpload, &rec4);

            Check(id4 != 0, "R4 CreateTexture2DAsync 必须返回非 0 任务 id");

            SubmissionFaults::Arm(kSubmissionFaultSubmitDriverFail, 1);
            tm->UpdateUploadQueue();   // 生产提交点短路失败

            Check(SubmissionFaults::Hits(kSubmissionFaultSubmitDriverFail) >= 1,
                  "R4 注入必须真实命中生产提交分支（计数为 0 即无效通过）");
            SubmissionFaults::Clear();   // Clear 会清零 hits，必须先读后清
            Check(rec4.calls == 1, "R4 派发失败的终态回调必须恰好一次");
            Check(rec4.state == UploadTaskState::Cancelled,
                  "R4 派发失败必须走 Cancelled 语义（FailTask）");
            Check(rec4.texture != nullptr, "R4 失败任务仍携带目标纹理（调用方 Destory）");
            Check(queue->GetUploadLaneValue() == lane0, "R4 提交失败不得推进 lane 值");
            Check(queue->GetCurrentStagingMemory() == stg0, "R4 失败后 staging 记账必须退还");

            if (rec4.texture) TextureManagerTestAccess::Destroy(*tm, rec4.texture);
            pump_retire(2);

            // 清障重试：同数据新任务必须能正常完成 ⇒ 一次性失败没有打坏队列。
            UploadRecord rec5;
            const uint64_t id5 = tm->CreateTexture2DAsync(
                MakeRGBA8TCI(px4, 8, 8, "RH6_R4_Retry"),
                UploadPriority::Normal, 0, OnUpload, &rec5);

            Check(id5 != 0, "R4 清障后重新入队必须成功");
            tm->UpdateUploadQueue();
            const bool retry_ok = pump_until(rec5, 100);
            Check(retry_ok && rec5.calls == 1 && rec5.state == UploadTaskState::Completed,
                  "R4 清障后重试必须恰好一次完成回调");

            if (rec5.texture)
            {
                ValueArray<uint8_t> rb;
                TextureReadbackInfo info;
                Check(ReadbackTexture(device, rec5.texture, rb, &info) &&
                          rb.GetCount() == int(8 * 8 * 4) &&
                          std::memcmp(rb.GetData(), px4, rb.GetCount()) == 0,
                      "R4 重试纹理读回必须与源图样逐字节一致");
                TextureManagerTestAccess::Destroy(*tm, rec5.texture);
            }
            pump_retire(2);
            Check(device->GetTrackedObjectCount() == tracked0,
                  "R4 全轮结束凭据泵后设备追踪对象数必须回到轮次基线");
        }

        GLogInfo(u8"[rh6-upload] 真机轮次跑完：R1 完成/内容、R2 Queued 取消、R3 InFlight 撤销、R4 派发失败+重试");

        Check(close_terminal(), "上下文必须关闭到终态");
        graphics = nullptr;   // 显式析构：模块 Release 先于设备关闭

        probe.Teardown();
        Check(probe.device_close_terminal, "真机设备必须经正式 Close 到达终态");
        Check(probe.device_residual_objects == 0,
              "设备 Close 后追踪对象数必须为 0（上传链不得残留存活 Vk 对象）");
        Check(probe.validation_errors == 0u,
              "0 Validation Error：验证层全程（含关闭路径）不得报任何错误");
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestTextureUploadRetireGPU"));

    TestTextureUploadRetirement();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestTextureUploadRetireGPU: %d 项通过, %d 项失败 ===",
                  g_passed, g_failed);
        return 1;
    }

    if (g_skipped != 0)
    {
        // 跳过 ≠ 通过：无设备环境下纹理上传真机链就是没有证据。
        GLogWarning(u8"=== TestTextureUploadRetireGPU: %d 项通过, "
                    u8"%d 项跳过（真机上传链未验证，不计入通过）===",
                    g_passed, g_skipped);
        return 0;
    }

    GLogInfo(u8"=== TestTextureUploadRetireGPU: %d 项全部通过 ===", g_passed);
    return 0;
}

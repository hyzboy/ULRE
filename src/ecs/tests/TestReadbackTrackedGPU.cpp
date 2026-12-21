// TestReadbackTrackedGPU.cpp —— rh6-readback：帧外读回托管化与 token 证据退休的真机证据
//
// 判据分两层：
//   S1 源码契约（无设备也判红）：VKTextureReadback.cpp / VKBufferReadback.cpp 不再出现
//      任何自持 fence / 裸队列旁路（vkCreateFence、vkWaitForFences、vkGetFenceStatus、
//      return vkQueueSubmit、vkQueueWaitIdle、UINT64_MAX），提交/等待全部走
//      GetReadbackQueue + SubmitDetailed + WaitSubmissionComplete；退休判据落在
//      ReadbackRetirement.h 的 token 证据上；设备关闭路径在销毁读回 wrapper 之前
//      先 DiscardAllRetiredReadbacks（顺序钉死）。
//   S2 真机端到端（无设备 ⇒ [SKIP]，不算通过）：
//      A 同步纹理读回：生产上传链落图 → ReadbackTexture 逐字节一致 → 零挂账；
//      B buffer 读回：host 可见 buffer 写图样 → ReadbackBuffer 逐字节一致 → 零挂账；
//      C 批量读回：同一纹理两条目 → ReadbackTextureBatch 内容一致 → 零挂账；
//      D/F 三条入口分别注入 NotSubmitted / Failed / Unknown，检查中间状态与实际对象保活，
//        清障后内容恢复，重复收割不提前回收，正式 Close 清空六组未知残局。
//
// 运行：仓库根目录（ctest 已注册 WORKING_DIRECTORY），退出码 0 = 全部通过或仅环境跳过。

#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/scene/module/GpuUploadQueue.h>
#include <hgl/scene/module/GpuUploadTask.h>
#include <hgl/scene/module/TextureManager.h>
#include "LifecycleTestAccess.h"
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/platform/Window.h>
#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/VKBufferReadback.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Format.h>
#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/VKTextureCreateInfo.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/render/vulkan/buffer/Buffer.h>

#include "TestVKValidationCount.h"
#include "TestThreadTeardown.h"
#include "../../Render/Vulkan/ReadbackRetirement.h"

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

    // ── S1：源码契约 ────────────────────────────────────────────────────────
    // 注意：所有 needle 必须是纯 ASCII，且避开注释里的 API 提及（如 VUID 文案）。

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream opener(path);
        if (!opener || opener->GetSize() <= 0)
            return false;

        char chunk[4096];
        char filtered[4096];
        int64 got;
        while ((got = opener->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
        {
            int f = 0;
            for (int64 i = 0; i < got; ++i)
            {
                if (chunk[i] != '\r')
                    filtered[f++] = chunk[i];
            }
            if (f > 0)
                out_text.Strcat(filtered, f);
        }

        return true;
    }

    bool Contains(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    uint32_t CountOf(const AnsiString &src, const char *needle)
    {
        if (!needle || !*needle)
            return 0;

        uint32_t count = 0;
        const char *cursor = src.c_str();
        const size_t len = strlen(needle);

        while ((cursor = strstr(cursor, needle)) != nullptr)
        {
            ++count;
            cursor += len;
        }

        return count;
    }

    void TestSourceContract()
    {
        AnsiString tex, buf, retire, dev;
        if (!ReadSource(OS_TEXT("src/Render/Vulkan/VKTextureReadback.cpp"), tex)
            || !ReadSource(OS_TEXT("src/Render/Vulkan/VKBufferReadback.cpp"), buf)
            || !ReadSource(OS_TEXT("src/Render/Vulkan/ReadbackRetirement.h"), retire)
            || !ReadSource(OS_TEXT("src/Render/Vulkan/VKDevice.cpp"), dev))
        {
            Check(false, "读回源文件必须可读（从仓库根运行本测试）");
            return;
        }

        // 旁路彻底消除：自持 fence / 裸队列提交 / 无界等待一条都不许回来。
        const char *kForbidden[] = {
            "vkCreateFence", "vkWaitForFences", "vkGetFenceStatus",
            "return vkQueueSubmit", "vkQueueWaitIdle", "UINT64_MAX"
        };
        for (const char *needle : kForbidden)
        {
            Check(!Contains(tex, needle), "VKTextureReadback.cpp 不得再出现自持提交/无界等待旁路");
            Check(!Contains(buf, needle), "VKBufferReadback.cpp 不得再出现自持提交/无界等待旁路");
        }

        // 托管链必须真实在场（不是仅删除旧码）。
        const char *kRequiredTex[] = {
            "GetReadbackQueue()", "SubmitDetailed(", "WaitSubmissionComplete(",
            "IsDeterministicNotSubmitted()", "RetireReadbackResources(",
            "GetReadbackRetirementBook()", "Device::HarvestAllReadbackRetirements()"
        };
        for (const char *needle : kRequiredTex)
            Check(Contains(tex, needle), "VKTextureReadback.cpp 必须走托管提交+token 证据退休");

        const char *kRequiredBuf[] = {
            "GetReadbackQueue()", "SubmitDetailed(", "WaitSubmissionComplete(",
            "IsDeterministicNotSubmitted()", "RetireReadbackResources(",
            "GetReadbackRetirementBook()"
        };
        for (const char *needle : kRequiredBuf)
            Check(Contains(buf, needle), "VKBufferReadback.cpp 必须走托管提交+有界等待+残局挂账");

        // 退休队列：token 证据判据 + 有界容量 + 设备级归属。
        Check(Contains(retire, "IsSubmissionComplete(e.token)"),
              "退休回收判据必须是托管提交 token 的完成证明");
        Check(Contains(retire, "QueryToken(e.token) == SubmissionQueryResult::DeviceLost"),
              "device lost 必须经 QueryToken/IsDeviceLost 判定回收");
        Check(Contains(retire, "kMaxRetiredReadbacks = 8"),
              "退休队列必须有界（容量 8）");
        Check(Contains(retire, "class ReadbackRetirementBook"),
              "L3-1a：退休账本必须是类，由设备持有");
        Check(Contains(retire, "bool TryAcquire(ReadbackRetirementBook *target)"),
              "L3-1a：容量预留必须绑定到具体设备的账本");
        Check(!Contains(retire, "static ReadbackRetirementState state"),
              "L3-1a：不得再回到进程级静态账本");
        Check(!Contains(retire, "DiscardAllRetiredReadbacks"),
              "L3-1a：关闭清空必须是设备级 API，不再是全局函数");

        // 关闭顺序：静默/丢失门通过后清空本设备挂账，再删除账本与 wrapper。
        const char *gate = strstr(dev.c_str(), "readback_retirement->DiscardAll();");
        const char *delbook = strstr(dev.c_str(), "delete readback_retirement;");
        const char *delq = strstr(dev.c_str(), "delete readback_queue;");
        Check(gate != nullptr && delbook != nullptr && delq != nullptr
                  && gate < delbook && delbook < delq,
              "VKDevice 关闭必须先清空本设备挂账，再销毁账本与读回 wrapper");
        Check(Contains(dev, "readback_retirement->Count()) + \""),
              "关闭失败报告必须给出本设备仍在途的条数（保留而非静默丢弃）");

        // L3-1c：预排空必须有界（token 证据），且提交租约覆盖到事务收口。
        for (const AnsiString *src : { &tex, &buf })
        {
            Check(Contains(*src, "WaitQueueBounded("),
                  "L3-1c 预排空必须走有界实现（token 证据）");
            Check(CountOf(*src, "WaitQueue()") == 0,
                  "L3-1c 读回不得再调用无界 WaitQueue()");
        }

        AnsiString queue;
        if (ReadSource(OS_TEXT("src/Render/Vulkan/VKQueue.cpp"), queue))
        {
            const char *admit = strstr(queue.c_str(), "BeginSubmitAdmission()");
            const char *settle = strstr(queue.c_str(), "SubmitTransactionGuard");
            Check(admit != nullptr && settle != nullptr,
                  "L3-1c SubmitDetailed 必须在提交前取得准入租约，并由事务守卫覆盖收口");
            Check(Contains(queue, "bool Queue::WaitQueueBounded("),
                  "L3-1c 必须有界排空实现存在");
        }
    }

    // L3-1a：并发预留只能成功 kMaxRetiredReadbacks 次；失败者不得留下预留。
    void TestConcurrentReservation()
    {
        constexpr uint32_t kRacers = 12;

        ReadbackRetirementBook *book = new ReadbackRetirementBook();

        struct ReservationRacer : public hgl::Thread
        {
            ReadbackRetirementBook *book = nullptr;
            ReadbackRetirementReservation reservation;
            bool granted = false;

            bool Execute() override
            {
                granted = reservation.TryAcquire(book);
                return false;
            }
        };

        ReservationRacer racers[kRacers];
        for (uint32_t i = 0; i < kRacers; ++i)
        {
            racers[i].book = book;
            Check(racers[i].Start(), "concurrent reservation racer must start");
        }

        for (uint32_t i = 0; i < kRacers; ++i)
            hgl::test::WaitThreadOrExit(racers[i], "concurrent reservation racer must finish");

        uint32_t granted = 0;
        for (uint32_t i = 0; i < kRacers; ++i)
        {
            if (racers[i].granted)
            {
                ++granted;
                Check(racers[i].reservation.IsHeld(), "granted racer must actually hold its reservation");
            }
            else
            {
                Check(!racers[i].reservation.IsHeld(), "rejected racer must not keep a reservation");
            }
        }

        Check(granted == kMaxRetiredReadbacks,
              "concurrent racers must win exactly the book capacity, never more");
        Check(book->ReservedCount() == kMaxRetiredReadbacks,
              "book must account exactly the granted reservations");
        Check(book->Count() == 0u, "reservations alone must not publish retired entries");

        // 全部释放后容量必须完整恢复。
        for (uint32_t i = 0; i < kRacers; ++i)
            racers[i].reservation.Release();

        Check(book->ReservedCount() == 0u, "released reservations must restore the whole capacity");

        delete book;
    }

    // L3-1a：设备级账本隔离。两台设备的容量/清空必须互不影响——
    // 旧实现是进程级静态状态，任一设备满或关闭都会波及其他设备。
    void TestRetirementBookIsolation()
    {
        ReadbackRetirementBook *dev_a = new ReadbackRetirementBook();
        ReadbackRetirementBook *dev_b = new ReadbackRetirementBook();

        {
            ReadbackRetirementReservation full[kMaxRetiredReadbacks];
            for (uint32_t i = 0; i < kMaxRetiredReadbacks; ++i)
                Check(full[i].TryAcquire(dev_a), "device A reservation must succeed until full");

            Check(dev_a->ReservedCount() == kMaxRetiredReadbacks,
                  "device A must account every reservation locally");

            ReadbackRetirementReservation overflow_a;
            Check(!overflow_a.TryAcquire(dev_a), "device A must reject when its own book is full");

            ReadbackRetirementReservation b;
            Check(b.TryAcquire(dev_b),
                  "device B capacity must stay available while device A is full");
            Check(dev_b->ReservedCount() == 1u && dev_a->ReservedCount() == kMaxRetiredReadbacks,
                  "reservation counters must never leak across device books");

            Check(dev_a->Count() == 0u && dev_b->Count() == 0u,
                  "reserved-but-unpublished slots must not appear as retired entries");
            Check(HarvestRetiredReadbacks(dev_a) == 0u && HarvestRetiredReadbacks(dev_b) == 0u,
                  "empty books must harvest nothing");

            Check(dev_a->DiscardAll() == 0u,
                  "discarding an empty book must not invent releases");
        }

        // 释放后各自容量独立恢复，且销毁一本账不影响另一本。
        {
            ReadbackRetirementReservation again;
            Check(again.TryAcquire(dev_b), "device B capacity must survive device A discard");
        }

        delete dev_a;
        Check(dev_b->ReservedCount() == 0u && dev_b->Count() == 0u,
              "destroying device A's book must not disturb device B's book");
        delete dev_b;
    }

    // ── S2：真机端到端 ──────────────────────────────────────────────────────

    uint32_t PixelAt(uint32_t i, uint32_t seed)
    {
        return (0xC0FFEE00u ^ (i * 2246822519u)) + seed;
    }

    void FillPattern(uint32_t *out, uint32_t count, uint32_t seed)
    {
        for (uint32_t i = 0; i < count; ++i)
            out[i] = PixelAt(i, seed);
    }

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

    TextureCreateInfo *MakeRGBA8TCI(const void *pixels, uint32_t w, uint32_t h,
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
        uint32_t readback_retired_at_close = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("ReadbackTrackedProbe"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("ReadbackTrackedProbe"), validation, &cili);
            if (!inst)
            {
                delete validation;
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
                readback_retired_at_close = device->GetReadbackRetirementCount();
                GLogInfo(u8"[rh6-readback] 设备关闭报告：%s", report.ToString().c_str());

                delete device;
                device = nullptr;
            }

            if (validation) validation_errors = validation->TotalErrors();

            if (inst) { delete inst; inst = nullptr; }
            if (win)  { delete win;  win  = nullptr; }
        }
    };

    void CheckRetiredFailure(Device *device, hgl::render::vulkan::Queue *queue, uint32_t expected,
                             const ResourceIdentity *src_key = nullptr)
    {
        RetiredReadback snapshot[kMaxRetiredReadbacks]{};
        ReadbackRetirementBook *book = device ? device->GetReadbackRetirementBook() : nullptr;
        const uint32_t count = book ? book->Snapshot(snapshot, kMaxRetiredReadbacks) : 0u;

        Check(count == expected, "F indeterminate readback retains exactly one cmd/staging pair");
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto &entry = snapshot[i];
            Check(entry.queue == queue && entry.cmd && entry.staging && !entry.token.IsValid(),
                  "F unknown submission retains its owner and payload without inventing a token");
            if (!entry.cmd)
                continue;

            auto &uses = entry.cmd->GetUseSet();
            if (Check(uses.IsFrozen() && uses.GetState() == ResourceUseSetState::Quarantined,
                      "F possibly issued command must be quarantined, not confirmed discarded"))
            {
                Check(entry.cmd->RequestUseDiscard("readback-regression").status == FrameSubmitStatus::Rejected
                          && entry.cmd->ConfirmUseDiscard("readback-regression").status == FrameSubmitStatus::Rejected,
                      "F missing submission evidence must not authorize discard");
            }

            // H2：托管来源的 Read 用途必须随命令一起保留（源保活证据不随超时/未知丢失）。
            // 只检查本次新增的最新一条：更早的挂账条目可能来自别的来源（如裸 VkBuffer）。
            if (src_key && IsUsableResourceIdentity(*src_key) && i + 1u == count)
            {
                UseSetUseEvidence evidence;
                Check(uses.QueryUseEvidence(*src_key, evidence),
                      "H2 挂账命令必须仍带源资源用途槽（未知提交不得丢弃保活证据）");
                Check(evidence.present && evidence.usage == ResourceUsage::Read,
                      "H2 该用途槽必须是 Read（读回读取源资源）");
            }
        }
    }

    void TestReadbackCapacity(Device *device, Texture *texture, Buffer *source)
    {
        ReadbackRetirementReservation reservations[kMaxRetiredReadbacks];
        for (uint32_t i = 0; i < kMaxRetiredReadbacks; ++i)
            Check(reservations[i].TryAcquire(device->GetReadbackRetirementBook()), "capacity reservation must succeed until full");

        ReadbackRetirementReservation overflow;
        Check(!overflow.TryAcquire(device->GetReadbackRetirementBook()), "capacity reservation must reject before any submission");

        hgl::render::vulkan::Queue *queue = device->GetReadbackQueue();
        const uint64_t submits = queue->GetSubmitCount();
        uint32_t output[16 * 16]{};
        ValueArray<uint8_t> pixels;
        TextureBatchReadbackItem item;
        item.texture = texture;
        const char *error = nullptr;

        Check(!ReadbackBuffer(device, source->GetBuffer(), 0, sizeof(output), output),
              "full queue must reject buffer readback");
        Check(!ReadbackTexture(device, texture, pixels),
              "full queue must reject texture readback");
        Check(!ReadbackTextureBatch(device, &item, 1, pixels, 16ull * 1024 * 1024, 5000, &error)
                  && error && std::strcmp(error, "readback_backpressure") == 0,
              "full queue must reject batch readback with backpressure");
        Check(queue->GetSubmitCount() == submits && device->GetReadbackRetirementCount() == 0,
              "capacity rejection must neither submit nor create retired entries");

        reservations[0].Release();
        Check(overflow.TryAcquire(device->GetReadbackRetirementBook()), "released reservation must immediately restore capacity");
    }

    // 并发提交交错：多个线程同时对同一设备发起 Buffer / Texture 读回。
    // 已有的 TestConcurrentReservation 只竞争预留、不真正提交；本用例补的正是
    // 「提交与收割交错」——满队时必须是背压拒绝（而非删掉可能在飞的资源），
    // 且任何时刻挂账数不得超过容量。
    void TestConcurrentReadbackSubmit(Device *device, Texture *texture,
                                      Buffer *source, const uint32_t *pixels)
    {
        constexpr uint32_t kThreads = 8;
        constexpr uint32_t kRounds  = 6;

        ReadbackRetirementBook *book = device ? device->GetReadbackRetirementBook() : nullptr;
        if (!Check(book != nullptr, "G 并发提交需要设备级退休账本"))
            return;

        // F 段刻意留下无法证明完成的残局（Invalid token），本段只断言**增量**：
        // 并发读回成功后不得新增挂账，也不得把既有残局当成已完成而回收。
        const uint32_t baseline = book->Count();

        struct SubmitRacer : public hgl::Thread
        {
            Device     *device   = nullptr;
            Texture          *texture  = nullptr;
            Buffer     *source   = nullptr;
            const uint32_t   *pixels   = nullptr;
            ReadbackRetirementBook *book = nullptr;
            uint32_t          index    = 0;
            uint32_t          rounds   = 0;

            uint32_t ok_count       = 0;
            uint32_t reject_count   = 0;
            uint32_t content_bad    = 0;
            uint32_t over_capacity  = 0;
            uint32_t harvest_count  = 0;

            bool Execute() override
            {
                for (uint32_t r = 0; r < rounds; ++r)
                {
                    // 偶数线程走 buffer，奇数线程走 texture：两条入口共用同一退休队列。
                    if ((index & 1u) == 0u)
                    {
                        uint32_t out[16 * 16]{};
                        if (ReadbackBuffer(device, source->GetBuffer(), 0, sizeof(out), out))
                        {
                            ++ok_count;
                            if (std::memcmp(out, pixels, sizeof(out)) != 0)
                                ++content_bad;
                        }
                        else
                            ++reject_count;
                    }
                    else
                    {
                        ValueArray<uint8_t> rb;
                        if (ReadbackTexture(device, texture, rb))
                        {
                            ++ok_count;
                            if (rb.GetCount() != int(sizeof(uint32_t) * 16 * 16)
                                || std::memcmp(rb.GetData(), pixels, sizeof(uint32_t) * 16 * 16) != 0)
                                ++content_bad;
                        }
                        else
                            ++reject_count;
                    }

                    // 每次提交后观察一次账本：挂账 + 预留都不得超过容量。
                    const uint32_t used = book->Count() + book->ReservedCount();
                    if (used > kMaxRetiredReadbacks)
                        ++over_capacity;

                    harvest_count += RetirePendingReadbacks();
                }

                return false;
            }
        };

        SubmitRacer racers[kThreads];
        for (uint32_t i = 0; i < kThreads; ++i)
        {
            racers[i].device  = device;
            racers[i].texture = texture;
            racers[i].source  = source;
            racers[i].pixels  = pixels;
            racers[i].book    = book;
            racers[i].index   = i;
            racers[i].rounds  = kRounds;
            if (!Check(racers[i].Start(), "G 并发读回线程必须启动"))
                return;
        }

        uint32_t ok_total = 0, reject_total = 0, content_bad = 0, over_capacity = 0;
        for (uint32_t i = 0; i < kThreads; ++i)
        {
            hgl::test::WaitThreadOrExit(racers[i], "G 并发读回线程必须收尾");
            ok_total      += racers[i].ok_count;
            reject_total  += racers[i].reject_count;
            content_bad   += racers[i].content_bad;
            over_capacity += racers[i].over_capacity;
        }

        Check(over_capacity == 0,
              "G 任何时刻挂账+预留都不得超过退休队列容量（超出即已提前处置了仍可能在飞的资源）");
        Check(content_bad == 0, "G 成功的并发读回必须字节正确（不得交叉污染 staging）");
        Check(ok_total + reject_total == kThreads * kRounds,
              "G 每次并发读回都必须有明确结论（成功或背压拒绝，不得静默吞掉）");

        // 同步成功路径不留挂账；背压路径不产生挂账。收割后再确认一次。
        RetirePendingReadbacks();
        Check(book->Count() == baseline,
              "G 并发读回收敛后不得新增退休挂账（成功已同步证明完成，拒绝未提交）");
        Check(book->ReservedCount() == 0u,
              "G 并发读回收敛后不得留下未归还的容量预留");
        Check(device->GetReadbackRetirementCount() == baseline,
              "G 设备侧读回挂账不得因并发读回而增加");

        GLogInfo(u8"[rh6-readback] G 并发提交交错：成功=%u 拒绝=%u 内容错误=%u 超容量=%u",
                 ok_total, reject_total, content_bad, over_capacity);
    }

    // 来源身份与用途登记（L3-1b）：托管来源必须真的被登记成 Read 用途，
    // 且在没有完成证据（未知提交）时继续被命令的 UseSet 覆盖。
    // 裸 VkBuffer 入口按契约只要求调用方保活，不登记用途——这条差异也在这里钉住。
    void TestReadbackSourceIdentity(Device *device, Buffer *source, const uint32_t *pixels)
    {
        if (!Check(device != nullptr && source != nullptr, "H 来源身份用例需要真机设备与托管源"))
            return;

        constexpr VkDeviceSize bytes = 16 * 16 * sizeof(uint32_t);

        // H1：托管 Buffer 重载（identity_required=true）必须成功且字节正确。
        {
            const uint32_t before = device->GetReadbackRetirementCount();
            uint32_t out[16 * 16]{};
            Check(ReadbackBuffer(source, 0, bytes, out)
                      && std::memcmp(out, pixels, sizeof(out)) == 0,
                  "H1 托管 Buffer 读回必须成功且字节正确（身份可用时不得误拒）");
            Check(device->GetReadbackRetirementCount() == before,
                  "H1 托管成功路径不得新增退休挂账");
        }

        // H2：未知提交 ⇒ 命令连同源 Read 用途一起保留这一事实，在 F 段的
        // 每次未知提交后被 CheckRetiredFailure 逐条断言（那里状态最真实，
        // 且能拿到该次提交对应的挂账条目）。这里补源码契约：托管来源缺身份必须拒绝。
        AnsiString buf_src, tex_src, retire_src;
        if (ReadSource(OS_TEXT("src/Render/Vulkan/VKBufferReadback.cpp"), buf_src)
            && ReadSource(OS_TEXT("src/Render/Vulkan/VKTextureReadback.cpp"), tex_src)
            && ReadSource(OS_TEXT("src/Render/Vulkan/ReadbackRetirement.h"), retire_src))
        {
            Check(Contains(buf_src, "managed source has no usable identity: refused"),
                  "H2 buffer 托管来源缺身份必须 fail-closed 拒绝（不得静默读回）");
            Check(Contains(tex_src, "texture has no usable identity: readback refused"),
                  "H2 纹理缺身份必须 fail-closed 拒绝");
            Check(Contains(retire_src, "RecordReadbackSourceReadUse"),
                  "H2 来源用途登记入口必须存在（提交前登记 Read）");
            Check(strstr(buf_src.c_str(), "RecordReadbackSourceReadUse") < strstr(buf_src.c_str(), "SubmitDetailed("),
                  "H2 用途登记必须先于提交（否则在飞期间源无保活证据）");
        }
    }

    void TestReadbackFailureStates(Device *device, Texture *texture,
                                   Buffer *source, const uint32_t *pixels)
    {
        hgl::render::vulkan::Queue *queue = device->GetReadbackQueue();
        if (!Check(queue != nullptr, "F readback queue must exist"))
            return;

        const uint32_t faults[] = {
            kSubmissionFaultReserveOOM,
            kSubmissionFaultSubmitDriverFail,
            kSubmissionFaultSubmitUnknown
        };
        // 纹理托管来源的身份：batch / 单纹理两条路径都必须带 Read 用途槽；
        // buffer 路径用裸 VkBuffer 重载，按契约不登记用途（不冒充已覆盖）。
        const ResourceIdentity tex_key = MakeResourceIdentity(texture->GetHandle());
        uint32_t retired = device->GetReadbackRetirementCount();
        Check(retired == 0u, "F fault rounds must start without retired readbacks");
        const char *paths[] = { "batch", "buffer", "texture" };
        for (int path = 0; path < 3; ++path)
        {
            for (const uint32_t fault : faults)
            {
                const int64_t recording = UseSetAuditRecording();
                const int64_t recorded = UseSetAuditRecorded();
                const size_t tracked = device->GetTrackedObjectCount();
                const uint64_t submits = queue->GetSubmitCount();
                uint32_t output[16 * 16]{};
                ValueArray<uint8_t> pool;
                pool.Add(0xABu);
                TextureBatchReadbackItem item;
                item.texture = texture;
                TextureReadbackInfo info;
                const char *error = nullptr;

                SubmissionFaults::Arm(fault, 1);
                bool ok = false;
                if (path == 0)
                    ok = ReadbackTextureBatch(device, &item, 1, pool,
                                               16ull * 1024 * 1024, 5000, &error);
                else if (path == 1)
                    ok = ReadbackBuffer(device, source->GetBuffer(), 0, sizeof(output), output);
                else
                    ok = ReadbackTexture(device, texture, pool, &info);
                const uint32_t hits = SubmissionFaults::Hits(fault);
                SubmissionFaults::Clear();
                GLogInfo(u8"[readback-fault] path=%s fault=%s hits=%u",
                         paths[path], SubmissionFaults::FaultName(fault), hits);
                Check(hits == 1u && !ok, "F production fault must be consumed exactly once and reject readback");
                Check(queue->GetSubmitCount() == submits, "F failed attempt must not publish a successful submission");
                if (path == 1)
                {
                    uint32_t untouched[16 * 16]{};
                    Check(std::memcmp(output, untouched, sizeof(output)) == 0,
                          "F failed buffer readback must not publish bytes");
                }
                else if (path == 0)
                {
                    Check(pool.GetCount() == 0 && error
                              && std::strcmp(error, "readback_submit_failed") == 0
                              && item.error && std::strcmp(item.error, error) == 0,
                          "F failed batch must clear output and report submission failure");
                }
                else
                {
                    Check(pool.GetCount() == 0 && !info.valid,
                          "F failed texture readback must not publish pixels or a valid description");
                }

                Check(UseSetAuditRecording() == recording && UseSetAuditRecorded() == recorded,
                      "F internally retired commands must not remain in the external dispatch window");
                if (fault == kSubmissionFaultReserveOOM)
                {
                    Check(device->GetReadbackRetirementCount() == retired
                              && device->GetTrackedObjectCount() == tracked,
                          "F deterministic rejection must reclaim cmd/staging immediately");
                }
                else
                {
                    ++retired;
                    Check(device->GetTrackedObjectCount() > tracked,
                          "F indeterminate rejection must keep actual Vulkan objects alive");
                    // buffer 路径（path==1）用的是裸 VkBuffer 重载 ⇒ 按契约不登记用途；
                    // 其余两条走托管纹理来源，必须能查到 Read 用途槽。
                    CheckRetiredFailure(device, queue, retired,
                                        (path == 1) ? nullptr : &tex_key);
                }
                Check(RetirePendingReadbacks() == 0u && RetirePendingReadbacks() == 0u
                          && device->GetReadbackRetirementCount() == retired,
                      "F repeated harvesting without completion evidence must retain every pair");
            }
        }

        uint32_t output[16 * 16]{};
        Check(ReadbackBuffer(device, source->GetBuffer(), 0, sizeof(output), output)
                  && std::memcmp(output, pixels, sizeof(output)) == 0,
              "F clearing injection must restore real buffer readback and bytes");
        ValueArray<uint8_t> pool;
        TextureReadbackInfo info;
        Check(ReadbackTexture(device, texture, pool, &info) && info.valid
                  && pool.GetCount() == sizeof(output)
                  && std::memcmp(pool.GetData(), pixels, sizeof(output)) == 0,
              "F clearing injection must restore real texture readback and bytes");
        Check(device->GetReadbackRetirementCount() == retired,
              "F a later successful submission must not settle an unknown earlier attempt");
    }

    void TestReadbackTracked()
    {
        DeviceProbe probe;
        if (!probe.Setup())
        {
            probe.Teardown();
            Skip("建不出真实 Vulkan 设备（窗口/实例/设备任一环失败），读回托管链未验证");
            return;
        }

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
            GLogError(u8"rh6-readback 关闭未到终态：status=%d stage=%d，丢弃上下文所有权以免中止套件",
                      static_cast<int>(report.status), static_cast<int>(report.stage));
            graphics.Discard();
            return false;
        };

        if (!graphics->Initialize())
        {
            Check(false, "设备已就位，GraphicsContext::Initialize() 必须完成（失败即缺陷）");
            Check(close_terminal(), "上下文必须关闭到终态（Initialize 失败退出路径）");
            probe.Teardown();
            return;
        }

        TextureManager *tm = graphics->GetTextureManager();
        if (!tm || !tm->GetUploadQueue())
        {
            Check(false, "设备已就位，TextureManager 与上传队列必须就绪（失败即缺陷）");
            Check(close_terminal(), "上下文必须关闭到终态（管理器未就绪退出路径）");
            probe.Teardown();
            return;
        }

        Device *device = probe.device;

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

        // 上传一张 16x16 RGBA8（生产入口），返回回调记录里的目标纹理。
        static uint32_t px[16 * 16];
        FillPattern(px, 16 * 16, 0x2B4Du);

        UploadRecord rec;
        const uint64_t id = tm->CreateTexture2DAsync(
            MakeRGBA8TCI(px, 16, 16, "RH6RB_Tex"), UploadPriority::High, 0, OnUpload, &rec);
        tm->UpdateUploadQueue();

        if (!Check(id != 0 && pump_until(rec, 100), "纹理必须经生产队列上传完成")
            || !rec.texture)
        {
            Check(close_terminal(), "上下文必须关闭到终态（上传失败退出路径）");
            probe.Teardown();
            return;
        }

        // ── A 同步纹理读回：内容一致 + 零挂账 ──
        {
            ValueArray<uint8_t> rb;
            TextureReadbackInfo info;
            const bool ok = ReadbackTexture(device, rec.texture, rb, &info);
            Check(ok, "A 托管同步纹理读回必须成功");
            Check(info.valid && info.width == 16 && info.height == 16
                      && info.pixel_size == 4 && info.format == VK_FORMAT_R8G8B8A8_UNORM,
                  "A 读回描述必须与创建的 16x16 RGBA8 一致");
            Check(rb.GetCount() == int(16 * 16 * 4)
                      && std::memcmp(rb.GetData(), px, rb.GetCount()) == 0,
                  "A 读回像素必须与源图样逐字节一致（托管提交+有界等待真实生效）");
            Check(device->GetReadbackRetirementCount() == 0u,
                  "A 同步成功路径不得留下退休挂账");
        }

        // ── B buffer 读回：host 写图样 → GPU copy → 读回比对 ──
        {
            constexpr VkDeviceSize bytes = 16 * 16 * sizeof(uint32_t);
            Buffer *src = device->CreateBuffer(
                ObjectNameBuilder(AnsiString("ReadbackTrackedSrc")),
                VK_BUFFER_USAGE_TRANSFER_SRC_BIT, bytes, bytes, nullptr,
                BufferAllocPolicy::Readback, SharingMode::Exclusive);
            Check(src != nullptr, "B 源 buffer（host 可见 + TRANSFER_SRC）必须创建成功");

            bool content_ok = false;
            if (src && src->GetGPUBuffer())
            {
                src->GetGPUBuffer()->Write(px, 0, bytes);
                src->Flush(0, bytes);   // HOST_CACHED：确保 GPU copy 看到 CPU 写入

                static uint32_t out[16 * 16];
                std::memset(out, 0, sizeof(out));
                // 走 (device, VkBuffer) 重载 ⇒ 真实的 GPU copy + 托管提交路径
                content_ok = ReadbackBuffer(device, src->GetBuffer(), 0, bytes, out)
                          && std::memcmp(out, px, sizeof(out)) == 0;
                BufferLifecycleAccess::Destroy(src);
            }
            Check(content_ok, "B buffer 读回必须与源图样逐字节一致");
            Check(device->GetReadbackRetirementCount() == 0u,
                  "B buffer 成功路径不得留下退休挂账");
        }

        // ── C 批量读回：同一纹理两条目，合并缓冲 + 256 对齐 ──
        {
            TextureBatchReadbackItem items[2];
            items[0].texture = rec.texture;
            items[1].texture = rec.texture;

            ValueArray<uint8_t> pool;
            const char *err = nullptr;
            const bool ok = ReadbackTextureBatch(device, items, 2, pool,
                                                 16ull * 1024 * 1024, 5000, &err);
            Check(ok, "C 批量读回必须整批成功");
            if (ok)
            {
                const int expect = 16 * 16 * 4;
                bool match = items[0].byte_count == uint64_t(expect)
                          && items[1].byte_count == uint64_t(expect)
                          && items[0].error == nullptr && items[1].error == nullptr
                          && pool.GetCount() >= int(items[1].offset + items[1].byte_count);
                if (match)
                {
                    match = std::memcmp(pool.GetData() + items[0].offset, px, expect) == 0
                         && std::memcmp(pool.GetData() + items[1].offset, px, expect) == 0;
                }
                Check(match, "C 批量两条目像素必须各自与源图样逐字节一致（区间/对齐正确）");
            }
            Check(device->GetReadbackRetirementCount() == 0u,
                  "C 批量成功路径不得留下退休挂账");
        }

        // ── D/F 失败注入：分辨提交事实、派发窗归属与回收责任 ──
        {
            TextureBatchReadbackItem items[1];
            items[0].texture = rec.texture;

            ValueArray<uint8_t> pool;
            const char *err = nullptr;
            {
                constexpr VkDeviceSize bytes = 16 * 16 * sizeof(uint32_t);
                BufferAutoDelete<Buffer> source(device->CreateBuffer(
                    ObjectNameBuilder(AnsiString("ReadbackFailureSrc")),
                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT, bytes, bytes, nullptr,
                    BufferAllocPolicy::Readback, SharingMode::Exclusive));
                if (Check(source && source->GetGPUBuffer(), "F fault probe source must exist"))
                {
                    source->GetGPUBuffer()->Write(px, 0, bytes);
                    source->Flush(0, bytes);
                    TestReadbackCapacity(device, rec.texture, source);
                    TestReadbackFailureStates(device, rec.texture, source, px);
                    TestConcurrentReadbackSubmit(device, rec.texture, source, px);
                    TestReadbackSourceIdentity(device, source, px);
                    // Faults short-circuit before the driver; the successful retry also waits its token.
                }
            }

            // 清障后同参数重试：一次性失败不得打坏读回链。
            pool.Clear();
            err = nullptr;
            const bool retry = ReadbackTextureBatch(device, items, 1, pool,
                                                    16ull * 1024 * 1024, 5000, &err);
            Check(retry && items[0].error == nullptr
                      && pool.GetCount() >= int(items[0].byte_count)
                      && std::memcmp(pool.GetData() + items[0].offset, px, 16 * 16 * 4) == 0,
                  "D 清障后批量读回必须恢复可用且内容正确");

            // 挂账条目持有 Invalid token（Failed 无法证明完成）：正常收割不回收，
            // 必须靠关闭路径 DiscardAllRetiredReadbacks 清空 ⇒ 此处仍应恰为 6。
            Check(RetirePendingReadbacks() == 0u, "D 收割不得伪造完成证明");
            Check(device->GetReadbackRetirementCount() == 6u,
                  "D Failed 残局在完成无法证明时必须持续挂账（不得提前回收）");

            TextureManagerTestAccess::Destroy(*tm, rec.texture);
            for (int i = 0; i < 4; ++i)
                tm->UpdateUploadQueue();

            Check(close_terminal(), "上下文必须关闭到终态");
            graphics = nullptr;   // 模块 Release 先于设备关闭

            probe.Teardown();

            Check(probe.readback_retired_at_close == 0u, "D 设备 Close 后退休挂账必须被清空（无关闭期泄漏）");
            Check(probe.device_close_terminal, "真机设备必须经正式 Close 到达终态");
            Check(probe.device_residual_objects == 0,
                  "设备 Close 后追踪对象数必须为 0（读回链不得残留存活 Vk 对象）");
            Check(probe.validation_errors == 0u,
                  "0 Validation Error：验证层全程（含关闭路径）不得报任何错误");
            GLogInfo(u8"[rh6-readback] 真机轮次跑完：A 同步、B buffer、C 批量、D 失败注入+关闭清零");
            return;
        }
    }
}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestReadbackTrackedGPU"));

    TestSourceContract();
    TestConcurrentReservation();
    TestRetirementBookIsolation();
    TestReadbackTracked();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestReadbackTrackedGPU: %d 项通过, %d 项失败 ===",
                  g_passed, g_failed);
        return 1;
    }

    if (g_skipped != 0)
    {
        GLogWarning(u8"=== TestReadbackTrackedGPU: %d 项通过, "
                    u8"%d 项跳过（真机读回链未验证，不计入通过）===",
                    g_passed, g_skipped);
        return 0;
    }

    GLogInfo(u8"=== TestReadbackTrackedGPU: %d 项全部通过 ===", g_passed);
    return 0;
}

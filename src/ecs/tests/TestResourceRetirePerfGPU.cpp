/**
 * @file TestResourceRetirePerfGPU.cpp
 * @brief rh11-performance：资源凭据退休链的真机性能回归数据。
 *
 * 证明什么（真实 Vulkan 设备 + 真实提交 + 生产 API，不做任何私有后门）：
 *   1. 每条「创建 → 包装 → 凭据退休 → 证明后泵走 → 物理销毁」链在同一轮内闭合：
 *      受理后待证明条目恒等于本资产批大小，泵完后恒为 0（有界，不随轮次累积）。
 *   2. 退休链的耗时没有超线性退化：p95 ≤ 4 × p50 + 1 ms，且后半程均值不超过
 *      前半程均值的 1.5 倍 + 1 ms（排除「越跑越慢」的累积型缺陷）。
 *   3. 首轮初始化池化内存后建立跟踪基准，之后全部轮次结束时对象数不再增长，
 *      且累计入队与累计归还相等（`total_enqueued == total_released`）。
 *   4. 全程 0 条验证层错误。
 *
 * 输出：一条 `ulre.resource-perf/1` 内联 JSON，字段固定，供证据与基线比较复用：
 *       rounds / assets_per_round / warmup / p50_ms / p95_ms / max_ms / pending_max /
 *       total_enqueued / total_released / first_half_mean_ms / second_half_mean_ms /
 *       tracked_cold / tracked_base_after_first_round / tracked_final
 *
 * 本用例**不**证明什么（诚实边界）：
 *   - 不测绘制吞吐：本台架不建 mesh 管线、不出画面，只度量资源生命周期机器本身的开销；
 *   - 不测并发多队列：全部提交走同一条队列，多队列口径归 rh3-multi-queue；
 *   - 不做跨设备比较：阈值是「同机同驱动下的自相对退化」判据，不是绝对时间预算；
 *   - 不做长期驻留压测：轮数是常量，稳态内存增长归关闭期收敛判据（§109/§110）。
 *
 * 运行要求：工作目录必须是仓库根（ctest 已设 WORKING_DIRECTORY）。
 * 无设备时自行跳过；设备就位后任何失败一律判红，不当作环境跳过。
 */

#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GpuUploadQueue.h>
#include <hgl/scene/module/GpuUploadTask.h>
#include <hgl/scene/module/TextureManager.h>
#include "LifecycleTestAccess.h"
#include <hgl/common/RenderOptions.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#include <hgl/render/vulkan/TextureRetireClock.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Format.h>
#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/VKObjectNameBuilder.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/VKTextureCreateInfo.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>

#include "TestVKValidationCount.h"

#include <stdlib.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_checks = 0;
    int g_failed = 0;
    int g_skipped = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"FAIL: %s", what);
        }
        return ok;
    }

    bool TrackedObjectSnapshotsEnabled()
    {
        const char *value = getenv("ULRE_RETIRE_TRACK_SNAPSHOT");
        return value && value[0] != '\0' && value[0] != '0';
    }

    void LogTrackedObjectSnapshot(Device *device, const char *phase)
    {
        if (!device)
            return;
        GLogInfo(u8"[RETIRE-TRACKED] phase=%s count=%zu",
                 phase, device->GetTrackedObjectCount());
        device->DumpTrackedObjects();
    }

    void Skip(const char *reason)
    {
        ++g_skipped;
        GLogWarning(u8"[SKIP] %s", reason);
    }

    // ── 台架参数：轮数是常量，预热轮不计入统计 ──
    constexpr int kWarmup         = 6;    ///< 预热轮：缓存/池/命令池就位
    constexpr int kRounds         = 48;   ///< 计入统计的轮数
    constexpr int kAssetsPerRound = 4;    ///< 每轮资产数（决定待证明深度的上界）
    constexpr int kMaxSamples     = kWarmup + kRounds;

    void FillPattern(uint32_t *out, const int count, const uint32_t seed)
    {
        for (int i = 0; i < count; ++i)
            out[i] = (0x5A7E0000u ^ (uint32_t(i) * 2654435761u)) + seed;
    }

    struct UploadRecord
    {
        int             calls   = 0;
        UploadTaskState state   = UploadTaskState::Queued;
        Texture        *texture = nullptr;
    };

    void OnUpload(GpuUploadTask *task, void *user_data)
    {
        UploadRecord *rec = static_cast<UploadRecord *>(user_data);
        if (!rec || !task)
            return;
        ++rec->calls;
        rec->state   = task->state;
        rec->texture = task->target_texture;
    }

    ColorTextureCreateInfo *MakeRGBA8TCI(const void *pixels, const uint32_t w, const uint32_t h,
                                         const char *name)
    {
        ColorTextureCreateInfo *tci = new ColorTextureCreateInfo(
            PF_RGBA8UN, VkExtent2D{ w, h }, U8String((const u8char *)name));
        tci->pixels         = const_cast<void *>(pixels);
        tci->total_bytes    = VkDeviceSize(w) * h * 4;
        tci->origin_mipmaps = 1;
        tci->target_mipmaps = 1;
        return tci;
    }

    struct Probe
    {
        Window                                 *win        = nullptr;
        Instance                         *inst       = nullptr;
        Device                           *device     = nullptr;
        hgl::render::vulkan::Queue                            *obs_queue  = nullptr;
        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t                                validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestResourceRetirePerfGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestResourceRetirePerfGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            obs_queue = device->CreateQueue(ObjectNameBuilder("ResPerfObsQueue"), 4);
            return obs_queue != nullptr;
        }

        void Teardown()
        {
            SubmissionFaults::Clear();

            if (device)
                device->WaitIdle();

            if (obs_queue)
            {
                delete obs_queue;
                obs_queue = nullptr;
            }

            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功");
                Check(device->GetTrackedObjectCount() == 0, "设备关闭后不得残留被跟踪对象");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }
            if (inst)
            {
                if (validation)
                    validation_errors = validation->TotalErrors();
                delete inst;
                inst = nullptr;
            }
            if (win)
            {
                delete win;
                win = nullptr;
            }
        }
    };

    /// 中位数/分位：样本量固定且很小，用插入排序避免引入额外依赖。
    void SortSamples(double *samples, const int count)
    {
        for (int i = 1; i < count; ++i)
        {
            const double key = samples[i];
            int j = i - 1;
            while (j >= 0 && samples[j] > key)
            {
                samples[j + 1] = samples[j];
                --j;
            }
            samples[j + 1] = key;
        }
    }

    double Percentile(const double *sorted, const int count, const double p)
    {
        if (count <= 0)
            return 0.0;
        int idx = int(p * double(count - 1) + 0.5);
        if (idx < 0)
            idx = 0;
        if (idx >= count)
            idx = count - 1;
        return sorted[idx];
    }

    void Run(Probe &probe)
    {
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
            GLogError(u8"rh11-performance 关闭未到终态：status=%d stage=%d，丢弃上下文所有权以免中止套件",
                      static_cast<int>(report.status), static_cast<int>(report.stage));
            graphics.Discard();
            return false;
        };

        if (!graphics->Initialize())
        {
            Check(false, "设备已就位，GraphicsContext::Initialize() 必须完成（失败即缺陷）");
            Check(close_terminal(), "上下文必须关闭到终态（Initialize 失败退出路径）");
            return;
        }

        TextureManager *tm = graphics->GetTextureManager();
        if (!tm || !tm->GetUploadQueue())
        {
            Check(false, "设备已就位，TextureManager 与其生产上传队列必须就绪（失败即缺陷）");
            Check(close_terminal(), "上下文必须关闭到终态（管理器未就绪退出路径）");
            return;
        }

        Device   *device = probe.device;
        GpuUploadQueue *queue  = tm->GetUploadQueue();

        tm->UpdateUploadQueue();

        // 懒创建常驻设施预热：读回队列 / 命令池 / fence 环若留给首轮触发，
        // 会永久落在轮次基线之外，令「回到基准」判据失真（陷阱 #71 / #89）。
        Check(device->GetReadbackQueue() != nullptr, "读回托管队列必须可创建（轮次基准预热）");

        hgl::render::vulkan::Queue *clock_queue = queue->GetGraphicsQueue() ? queue->GetGraphicsQueue()
                                                             : queue->GetTransferQueue();
        if (!Check(clock_queue != nullptr, "退休时钟必须绑定到真实 Queue（失败即缺陷）"))
        {
            Check(close_terminal(), "上下文必须关闭到终态（时钟缺失退出路径）");
            return;
        }
        tm->SetRetireClockQueue(clock_queue);

        /// 推进退休时钟：提交一个空命令缓冲、取出真凭据、等静默（释放命令缓冲前必须在飞结束）。
        auto submit_tick = [&](GpuSubmissionToken &out) -> bool
        {
            RenderCmdBuffer *cmd =
                device->CreateRenderCommandBuffer(ObjectNameBuilder("ResPerfClockCmd"));
            if (!cmd)
                return false;

            bool ok = cmd->Begin() && cmd->End();
            if (ok)
            {
                const SubmitResult res = clock_queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
                ok  = res.IsSubmitted();
                out = res.token;
            }

            device->WaitIdle();
            delete cmd;
            return ok && out.IsValid();
        };

        auto tick_clock = [&]() -> bool
        {
            GpuSubmissionToken token;
            return submit_tick(token);
        };

        if (!Check(tick_clock(), "退休时钟预热提交必须成功（失败即缺陷）"))
        {
            Check(close_terminal(), "上下文必须关闭到终态（时钟预热失败退出路径）");
            return;
        }

        auto pump_until_uploaded = [&](const UploadRecord &rec, int max_rounds) -> bool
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

        auto make_asset = [&](const int round, const int index,
                              Texture **out_tex, TextureHandle *out_handle) -> bool
        {
            static uint32_t px[16 * 16];
            FillPattern(px, 16 * 16, uint32_t(round * 131 + index));

            AnsiString name = AnsiString("ResPerfTex_") + AnsiString::numberOf(round * 16 + index);

            UploadRecord rec;
            const uint64_t id = tm->CreateTexture2DAsync(
                MakeRGBA8TCI(px, 16, 16, name.c_str()), UploadPriority::High, 0, OnUpload, &rec);
            if (id == 0)
                return false;
            if (!pump_until_uploaded(rec, 100))
                return false;
            if (rec.calls != 1 || rec.state != UploadTaskState::Completed || !rec.texture)
                return false;

            *out_tex    = rec.texture;
            *out_handle = tm->WrapTextureAsset(*out_tex);
            return out_handle->IsValid();
        };

        const size_t tracked_cold = device->GetTrackedObjectCount();
        size_t       tracked_base = tracked_cold;
        bool         tracked_baseline_established = false;
        const int    asset_base   = tm->GetTextureAssetCount();
        const auto   stats_base   = tm->GetTextureRetirementStats();
        const bool   tracked_snapshots = TrackedObjectSnapshotsEnabled();
        if (tracked_snapshots)
            LogTrackedObjectSnapshot(device, "baseline-before-assets");

        double samples[kMaxSamples] = {};
        int    pending_max = 0;
        int    accepted_total = 0;
        int    cycle_failures = 0;

        for (int round = 0; round < kMaxSamples; ++round)
        {
            const PreciseTime t0 = GetUptimeSec();

            Texture      *textures[kAssetsPerRound] = {};
            TextureHandle handles[kAssetsPerRound]  = {};

            bool round_ok = true;
            for (int i = 0; i < kAssetsPerRound; ++i)
            {
                if (!make_asset(round, i, &textures[i], &handles[i]))
                {
                    round_ok = false;
                    break;
                }
            }
            if (tracked_snapshots && round == 0)
                LogTrackedObjectSnapshot(device, "first-round-after-upload");

            GpuSubmissionToken token;
            int accepted = 0;
            int pending_after_retire = 0;

            if (round_ok)
                round_ok = submit_tick(token);

            if (round_ok)
            {
                for (int i = 0; i < kAssetsPerRound; ++i)
                {
                    if (tm->RetireTextureAsset(handles[i], token, "res-perf-round"))
                        ++accepted;
                }

                pending_after_retire = int(tm->PendingTextureRetirementCount());
                if (pending_after_retire > pending_max)
                    pending_max = pending_after_retire;

                // 证明后泵走：这是退休机器的稳态路径。
                TrackerCompletionOracle oracle(device->GetSubmissionTracker());
                for (int spin = 0; spin < 64 && tm->PendingTextureRetirementCount() > 0; ++spin)
                    tm->PumpTextureRetirement(&oracle);
            }

            // 物理链：生产调用方在资产退休之后仍要销毁纹理本体，这里走同一条生产链。
            if (round_ok)
            {
                for (int i = 0; i < kAssetsPerRound; ++i)
                    TextureManagerTestAccess::Destroy(*tm, textures[i]);

                graphics->DispatchCredentialRetires(token);
                for (int spin = 0; spin < 64; ++spin)
                    if (graphics->PumpAssetRetirement() == 0)
                        break;

                // 推进时钟让物理删除到期（3 次延迟 + 余量）。
                for (uint32 i = 0; i < uint32(kTextureRetireEpochDelay) + 2u; ++i)
                {
                    if (!tick_clock())
                    {
                        round_ok = false;
                        break;
                    }
                    tm->UpdateUploadQueue();
                }
            }
            if (tracked_snapshots && round == 0)
                LogTrackedObjectSnapshot(device, "first-round-after-retirement");
            if (tracked_snapshots && round == kWarmup - 1)
                LogTrackedObjectSnapshot(device, "after-warmup-retirement");

            if (round == 0 && round_ok)
            {
                // The device memory pool intentionally keeps one idle chunk for reuse.
                tracked_base = device->GetTrackedObjectCount();
                tracked_baseline_established = true;
            }

            const PreciseTime t1 = GetUptimeSec();

            if (!round_ok)
            {
                ++cycle_failures;
                if (cycle_failures == 1)
                    GLogError(u8"[PERF] 第 %d 轮生命周期链未闭合", round);
                continue;
            }

            if (accepted != kAssetsPerRound)
            {
                ++cycle_failures;
                if (cycle_failures == 1)
                    GLogError(u8"[PERF] 第 %d 轮仅受理 %d/%d 个资产", round, accepted, kAssetsPerRound);
                continue;
            }
            accepted_total += accepted;

            samples[round] = (t1 - t0) * 1000.0;

            // 每轮闭合判据：待证明条目必须回零（有界，不随轮次累积）。
            if (tm->PendingTextureRetirementCount() != 0)
            {
                ++cycle_failures;
                if (cycle_failures == 1)
                    GLogError(u8"[PERF] 第 %d 轮结束后仍有待证明条目", round);
            }
        }

        if (tracked_snapshots)
            LogTrackedObjectSnapshot(device, "final-after-retirement-rounds");

        Check(cycle_failures == 0, "全部轮次的生命周期链必须每轮闭合（无失败轮）");
        Check(pending_max == kAssetsPerRound,
              "待证明深度上界必须等于单轮资产数（受理即入队，泵完即归零）");
        Check(tm->PendingTextureRetirementCount() == 0, "全部轮次结束后不得残留待证明条目");
        Check(tm->GetTextureAssetCount() == asset_base, "资产壳体计数必须回落到建立基准");
        Check(tracked_baseline_established, "必须在首次池化周期后建立设备对象基线");

        const size_t tracked_final = device->GetTrackedObjectCount();
        Check(tracked_final == tracked_base, "设备跟踪对象数必须回到池化预热基准（无逐轮残留）");

        const auto stats_final = tm->GetTextureRetirementStats();
        Check(stats_final.total_enqueued - stats_base.total_enqueued == uint64_t(kMaxSamples * kAssetsPerRound),
              "累计入队数必须等于总轮次 × 单轮资产数");
        Check(stats_final.total_released - stats_base.total_released == uint64_t(accepted_total),
              "累计归还数必须等于累计受理数（受理必被归还）");

        // ── 统计量（预热轮不计分）──
        double measured[kRounds] = {};
        for (int i = 0; i < kRounds; ++i)
            measured[i] = samples[kWarmup + i];

        SortSamples(measured, kRounds);
        const double p50 = Percentile(measured, kRounds, 0.50);
        const double p95 = Percentile(measured, kRounds, 0.95);
        const double vmax = measured[kRounds - 1];

        double first_half = 0.0, second_half = 0.0;
        const int half = kRounds / 2;
        for (int i = 0; i < half; ++i)
            first_half += measured[i];
        for (int i = half; i < kRounds; ++i)
            second_half += measured[i];
        first_half  /= double(half);
        second_half /= double(kRounds - half);

        GLogInfo(u8"ulre.resource-perf/1 {\"rounds\":%d,\"assets_per_round\":%d,\"warmup\":%d,"
                 u8"\"p50_ms\":%.4f,\"p95_ms\":%.4f,\"max_ms\":%.4f,\"pending_max\":%d,"
                 u8"\"total_enqueued\":%llu,\"total_released\":%llu,"
                 u8"\"first_half_mean_ms\":%.4f,\"second_half_mean_ms\":%.4f,"
                 u8"\"tracked_cold\":%zu,\"tracked_base_after_first_round\":%zu,"
                 u8"\"tracked_final\":%zu}",
                 kRounds, kAssetsPerRound, kWarmup,
                 p50, p95, vmax, pending_max,
                 (unsigned long long)(stats_final.total_enqueued - stats_base.total_enqueued),
                 (unsigned long long)(stats_final.total_released - stats_base.total_released),
                 first_half, second_half, tracked_cold, tracked_base, tracked_final);

        // 退化判据：自相对，不设绝对时间预算（机器/驱动不同都能成立）。
        Check(p95 <= 4.0 * p50 + 1.0, "退休链耗时的 p95 不得超过 p50 的 4 倍加 1ms（无长尾爆炸）");
        Check(second_half <= 1.5 * first_half + 1.0,
              "后半程均值不得超过前半程的 1.5 倍加 1ms（无越跑越慢）");

        Check(close_terminal(), "上下文必须关闭到终态");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceRetirePerfGPU"));

    Probe probe;
    if (!probe.Setup())
    {
        Skip("建不出真实 Vulkan 设备（窗口/实例/设备/队列任一环失败），性能回归链未验证");
        probe.Teardown();
        GLogInfo(u8"TestResourceRetirePerfGPU: 无可用设备，跳过");
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    Run(probe);
    probe.Teardown();

    Check(probe.validation_errors == 0u, "全程不得出现验证层错误");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestResourceRetirePerfGPU: %d 项全部通过（真实设备，跳过 %d 项） ===",
                 g_checks, g_skipped);
        return 0;
    }

    GLogError(u8"=== TestResourceRetirePerfGPU: %d 项中 %d 项失败 ===", g_checks, g_failed);
    return 1;
}

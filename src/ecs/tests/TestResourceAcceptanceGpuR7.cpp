// TestResourceAcceptanceGpuR7.cpp —— R7 独立 GPU 计时（真实 Vulkan timestamp）
//
// 目的：为 r7-performance 提供独立于 CPU 台架的真实 GPU 计时证据。
// 做法：
//   · 创建真实窗口 / 实例 / 设备 / 队列（生产 Queue::SubmitDetailed 提交）；
//   · 创建生产 IndexBuffer（GPUDeviceLocal，4 MiB）；
//   · 每次提交录制：Top-of-pipe timestamp → vkCmdFillBuffer 3MiB → Bottom-of-pipe timestamp；
//   · 通过真实提交凭据证明完成（WaitSubmissionComplete，不使用 vkQueueWaitIdle 旁路）；
//   · 读取 VkQueryPool 的 64 位时间戳，按设备的 timestampPeriod 换算为微秒；
//   · 输出固定字段 JSON：ulre.r7-gpu-timing/1。
//
// 无可用设备/窗口时返回 77（CTest SKIP，不计通过）。
// 全程启用标准验证层并断言零错误。

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/buffer/IndexBuffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/ValueArray.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestVKValidationCount.h"
#include <cstdint>

using namespace hgl;
using namespace hgl::render;
using namespace hgl::scene;
using namespace hgl::render::vulkan;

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
            GLogError(u8"TestResourceAcceptanceGpuR7 失败: %s", what);
        }
        return ok;
    }

    void SortSamples(ValueArray<double> &samples)
    {
        const int count = samples.GetCount();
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

    double Percentile(const ValueArray<double> &sorted, const double p)
    {
        const int count = sorted.GetCount();
        if (count <= 0)
            return 0.0;
        int idx = int(p * double(count - 1) + 0.5);
        if (idx < 0) idx = 0;
        if (idx >= count) idx = count - 1;
        return sorted[idx];
    }

    constexpr uint32_t kWarmup  = 4u;
    constexpr uint32_t kSamples = 32u;
    constexpr uint32_t kTotal   = kWarmup + kSamples;
    constexpr uint32_t kFillCount = 1024u * 1024u;   // 4 MiB U32

    struct Fixture
    {
        Window   *win = nullptr;
        Instance *inst = nullptr;
        Device   *device = nullptr;
        Queue    *queue = nullptr;
        RenderCmdBuffer *cmd = nullptr;
        vk_validation_test::ValidationCountOut *validation = nullptr;

        static constexpr uint32_t kFenceCount = 4u;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestResourceAcceptanceGpuR7"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestResourceAcceptanceGpuR7"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            GLogInfo(u8"[R7-GPU-TIMING] stage=create-queue-cmd");
            queue = device->CreateQueue(ObjectNameBuilder("R7GpuTimingQueue"), kFenceCount);
            cmd   = device->CreateRenderCommandBuffer(ObjectNameBuilder("R7GpuTimingCmd"));
            GLogInfo(u8"[R7-GPU-TIMING] stage=setup-done");
            return queue != nullptr && cmd != nullptr;
        }

        void Teardown()
        {
            SubmissionFaults::Clear();

            if (device)
            {
                RunRawQueueOp(device->GetSubmissionTracker(), device->GetGraphicsQueue(),
                              [this] { return device->WaitIdleResult(); });
            }

            if (cmd)   { delete cmd;   cmd   = nullptr; }
            if (queue) { delete queue; queue = nullptr; }

            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }

            if (inst)
            {
                if (validation)
                    Check(validation->TotalErrors() == 0u, "全程不得出现验证层错误");
                delete inst;
                inst = nullptr;
                validation = nullptr;
            }

            if (win) { delete win; win = nullptr; }
        }
    };

    void Run(Fixture &f)
    {
        GLogInfo(u8"[R7-GPU-TIMING] stage=device-handle");
        const VkDevice vk_device = f.device->GetDevice();
        const VkPhysicalDeviceProperties &props = f.device->GetPhyDevice()->GetProperties();
        const double timestamp_period_ns = double(props.limits.timestampPeriod);
        if (!Check(timestamp_period_ns > 0.0, "设备必须报告有效 timestampPeriod"))
            return;

        GLogInfo(u8"[R7-GPU-TIMING] stage=create-ibo");
        IndexBuffer *ibo = f.device->CreateIndexBuffer(
            ObjectNameBuilder("R7GpuTimingFill"), IndexType::U32, kFillCount,
            nullptr, BufferAllocPolicy::GPUDeviceLocal);
        if (!Check(ibo != nullptr, "生产 IndexBuffer 必须创建成功"))
            return;

        GLogInfo(u8"[R7-GPU-TIMING] stage=create-query-pool");
        const VkBuffer vk_buffer = ibo->GetBuffer();
        const VkDeviceSize fill_bytes = VkDeviceSize(kFillCount) * sizeof(uint32_t);

        VkQueryPoolCreateInfo qpci{};
        qpci.sType      = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qpci.queryType  = VK_QUERY_TYPE_TIMESTAMP;
        qpci.queryCount = kTotal * 2u;

        VkQueryPool pool = VK_NULL_HANDLE;
        if (!Check(vkCreateQueryPool(vk_device, &qpci, nullptr, &pool) == VK_SUCCESS,
                   "timestamp query pool 必须创建成功"))
        {
            BufferLifecycleAccess::Destroy(ibo);
            return;
        }

        GLogInfo(u8"[R7-GPU-TIMING] stage=record-samples");
        ValueArray<double> measured_us;
        measured_us.Reserve(static_cast<int>(kTotal));
        bool all_samples_ok = true;

        for (uint32_t s = 0; s < kTotal; ++s)
        {
            const uint32_t first = s * 2u;

            if (!Check(f.cmd->Begin(), "命令缓冲 Begin 必须成功"))
            {
                all_samples_ok = false;
                break;
            }

            VkCommandBuffer cb = static_cast<VkCommandBuffer>(*f.cmd);
            vkCmdResetQueryPool(cb, pool, first, 2u);
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool, first);
            f.cmd->FillBuffer(vk_buffer, 0, fill_bytes, 0x52000000u ^ s);
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, pool, first + 1u);

            if (!Check(f.cmd->End(), "命令缓冲 End 必须成功"))
            {
                all_samples_ok = false;
                break;
            }

            const SubmitResult res = f.queue->SubmitDetailed(f.cmd, nullptr, 0, nullptr, 0);
            if (!Check(res.IsSubmitted() && res.token.IsValid(), "真实提交必须成功并交出有效 token"))
            {
                all_samples_ok = false;
                break;
            }

            if (!Check(f.queue->WaitSubmissionComplete(res.token, 2000000000ull),
                       "提交必须被证明完成（有界等待）"))
            {
                all_samples_ok = false;
                break;
            }

            uint64_t ts[2] = { 0, 0 };
            const VkResult qr = vkGetQueryPoolResults(
                vk_device, pool, first, 2u, sizeof(ts), ts, sizeof(uint64_t),
                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            if (!Check(qr == VK_SUCCESS, "timestamp 查询结果必须可读"))
            {
                all_samples_ok = false;
                break;
            }

            if (ts[1] < ts[0])
            {
                Check(false, "GPU timestamp 必须单调不减");
                all_samples_ok = false;
                break;
            }

            const double us = double(ts[1] - ts[0]) * timestamp_period_ns / 1000.0;
            measured_us.Add(us);
        }

        vkDestroyQueryPool(vk_device, pool, nullptr);
        BufferLifecycleAccess::Destroy(ibo);

        if (!Check(all_samples_ok && measured_us.GetCount() == int(kTotal),
                   "全部 GPU 计时采样必须完成"))
            return;

        ValueArray<double> scored;
        scored.Reserve(static_cast<int>(kSamples));
        for (uint32_t i = 0; i < kSamples; ++i)
            scored.Add(measured_us[static_cast<int>(kWarmup + i)]);

        // 确认 payload 执行确实占用 GPU 时间（不得全为 0）。
        bool nonzero = true;
        for (int i = 0; i < scored.GetCount(); ++i)
            if (scored[i] <= 0.0)
                nonzero = false;
        Check(nonzero, "每个 GPU 计时样本必须大于 0（fill 确实在 GPU 上执行）");

        SortSamples(scored);
        const double p50 = Percentile(scored, 0.50);
        const double p95 = Percentile(scored, 0.95);
        const double vmax = scored[scored.GetCount() - 1];

        GLogInfo(u8"ulre.r7-gpu-timing/1 {\"device\":\"%s\",\"timestamp_period_ns\":%.3f,"
                 u8"\"warmup\":%u,\"samples\":%u,\"fill_bytes\":%llu,"
                 u8"\"p50_us\":%.3f,\"p95_us\":%.3f,\"max_us\":%.3f,"
                 u8"\"submit_path\":\"Queue::SubmitDetailed + WaitSubmissionComplete + VkQueryPool timestamp\"}",
                 props.deviceName, timestamp_period_ns,
                 kWarmup, kSamples, static_cast<unsigned long long>(fill_bytes),
                 p50, p95, vmax);

        GLogInfo(u8"[R7-GPU-TIMING] device=%s samples=%u p50_us=%.3f p95_us=%.3f max_us=%.3f",
                 props.deviceName, kSamples, p50, p95, vmax);
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceAcceptanceGpuR7"));

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"TestResourceAcceptanceGpuR7: 无可用窗口/Vulkan 设备，跳过");
        f.Teardown();
        return 77;
    }

    GLogInfo(u8"[R7-GPU-TIMING] stage=entering-run");
    Run(f);
    GLogInfo(u8"[R7-GPU-TIMING] stage=run-done");
    f.Teardown();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestResourceAcceptanceGpuR7: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestResourceAcceptanceGpuR7: %d 项中 %d 项失败 ===", g_checks, g_failed);
    return 1;
}

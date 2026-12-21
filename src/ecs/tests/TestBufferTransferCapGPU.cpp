// TestBufferTransferCapGPU.cpp —— rhp-buffer-transfer-cap：IBO 真机双向 transfer 能力
//
// 判据不是「掩码里有某一位」，而是**命令真的读写了这块 IBO**：
//   1) 四条生产 policy（GPUDeviceLocal / StagedUpload / GPUOnly / CPUVisible）各建一块 IBO；
//   2) 按各自语义把已知索引数据送进设备侧内存（DMA copy / staging CopyToDevice / 直写）；
//   3) 录一条以 **IBO 为源** 的 vkCmdCopyBuffer，目标是 host-visible 缓冲；
//   4) 走生产 Queue 提交，拿到 token 并**证明完成**（不是 vkQueueWaitIdle 旁路）；
//   5) 映射目标、invalidate、逐 uint32 比对内容。
//
// 为什么必须有真机这一段：TRANSFER_SRC 缺失在纯 CPU 侧完全不报错，只在真机 copy 时
// 才由 validation 层拒绝。而 VKBufferReadback 自带 fence + vkQueueWaitIdle，用它读回
// 会绕过提交凭据链，证不出「命令在真实提交里被执行」。所以这里只用生产提交路径。
//
// 全程开标准 validation（lunarg + khronos）：能力位不合法时驱动会在录制/提交处报错，
// 日志里出现 Validation Error 即视为不通过（由日志扫描判定）。
//
// 运行：`TestBufferTransferCapGPU`，退出码 0 = 全部通过；无设备环境时自行跳过。

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/buffer/IndexBuffer.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/DeviceMemory.h>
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

    constexpr uint32_t kIndexCount = 256;
    constexpr VkDeviceSize kBytes  = VkDeviceSize(kIndexCount) * sizeof(uint32_t);

    struct Fixture
    {
        Window           *win    = nullptr;
        Instance   *inst   = nullptr;
        Device     *device = nullptr;
        Queue      *queue  = nullptr;
        RenderCmdBuffer  *cmd    = nullptr;

        static constexpr uint32_t kFenceCount = 4;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestBufferTransferCapGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            inst = CreateInstance(U8_TEXT("TestBufferTransferCapGPU"), nullptr, &cili);
            if (!inst)
                return false;

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            queue = device->CreateQueue(ObjectNameBuilder("TransferCapQueue"), kFenceCount);
            cmd   = device->CreateRenderCommandBuffer(ObjectNameBuilder("TransferCapCmd"));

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

    void FillPattern(uint32_t *out)
    {
        for (uint32_t i = 0; i < kIndexCount; ++i)
            out[i] = 0xA5000000u ^ (i * 2654435761u);
    }

    /// 同队列内 copy→copy 的读写依赖：TRANSFER_WRITE → TRANSFER_READ
    void TransferWriteBarrier(const VkCommandBuffer cb, const VkBuffer buffer)
    {
        VkBufferMemoryBarrier barrier{};
        barrier.sType               = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        barrier.buffer              = buffer;
        barrier.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.size                = VK_WHOLE_SIZE;

        vkCmdPipelineBarrier(cb,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 1, &barrier, 0, nullptr);
    }

    void CopyWhole(const VkCommandBuffer cb, const VkBuffer src, const VkBuffer dst)
    {
        VkBufferCopy region{};
        region.srcOffset = 0;
        region.dstOffset = 0;
        region.size      = kBytes;
        vkCmdCopyBuffer(cb, src, dst, 1, &region);
    }

    /// 一条 policy 的完整闭环。返回 false 表示这条路径没走通（已记 FAIL）。
    bool RunPolicy(Fixture &f, const BufferAllocPolicy policy, const char *tag)
    {
        uint32_t pattern[kIndexCount];
        FillPattern(pattern);

        const ObjectNameBuilder ibo_name(tag);
        IndexBuffer *ibo = f.device->CreateIndexBuffer(ibo_name, IndexType::U32, kIndexCount,
                                               pattern, policy);
        if (!Check(ibo != nullptr, "IBO 必须创建成功"))
            return false;

        Check(ibo->GetCount() == kIndexCount, "IBO 索引数必须与请求一致");
        Check(ibo->GetStride() == sizeof(uint32_t), "U32 索引步长必须是 4");

        const BufferUsageFlags usage = ibo->GetUsage();
        Check(usage.Has(BufferUsageFlagBits::eTransferSrc), "实际 usage 必须含 TRANSFER_SRC");
        Check(usage.Has(BufferUsageFlagBits::eTransferDst), "实际 usage 必须含 TRANSFER_DST");
        Check(usage.Has(BufferUsageFlagBits::eIndexBuffer), "实际 usage 必须含 INDEX");
        Check(usage.Has(BufferUsageFlagBits::eShaderDeviceAddress), "实际 usage 必须含 BDA");
        Check(usage == IndexBufferUsage(), "实际 usage 必须与统一掩码逐位一致");

        // GPUDeviceLocal 没有 staged_source（纯设备内存，Map/Write 禁用），
        // 所以一律走 BufferOwner 的裸 VkBuffer，不经 GPUBuffer 视图。
        const VkBuffer ibo_vk = ibo->GetBuffer();
        Check(ibo_vk != VK_NULL_HANDLE, "IBO 必须持有真实 VkBuffer");

        // 读回目标：host-visible，只作 copy 目标。
        Buffer *dst = f.device->CreateBuffer(ObjectNameBuilder("TransferCapDst"),
                                                   BufferUsageFlagBits::eTransferDst,
                                                   kBytes, kBytes, nullptr,
                                                   BufferAllocPolicy::Readback);
        if (!Check(dst != nullptr, "读回目标缓冲必须创建成功"))
        {
            BufferLifecycleAccess::Destroy(ibo);
            return false;
        }

        // GPUDeviceLocal 忽略 inline data，需要一块 host-visible 源把数据 DMA 进去。
        Buffer *src = nullptr;
        if (policy == BufferAllocPolicy::GPUDeviceLocal)
        {
            src = f.device->CreateBuffer(ObjectNameBuilder("TransferCapSrc"),
                                         BufferUsageFlagBits::eTransferSrc,
                                         kBytes, kBytes, pattern,
                                         BufferAllocPolicy::CPUVisible);
            if (!Check(src != nullptr, "DMA 源缓冲必须创建成功"))
            {
                BufferLifecycleAccess::Destroy(dst);
                BufferLifecycleAccess::Destroy(ibo);
                return false;
            }
        }

        const VkCommandBuffer cb = VkCommandBuffer(*f.cmd);

        Check(f.cmd->Begin(), "命令缓冲必须可开始录制");

        if (src)
        {
            CopyWhole(cb, src->GetBuffer(), ibo_vk);
            TransferWriteBarrier(cb, ibo_vk);
        }
        else if (policy == BufferAllocPolicy::StagedUpload || policy == BufferAllocPolicy::GPUOnly)
        {
            // staging 内容只有经 CopyToDevice 才落到设备侧内存——这正是生产上传路径。
            GPUBuffer *staging = ibo->GetGPUBuffer();
            if (Check(staging != nullptr, "staging 路径必须有 GPUBuffer 上传视图"))
            {
                staging->CopyToDevice(cb);
                TransferWriteBarrier(cb, ibo_vk);
            }
        }

        // 本步的核心判据：IBO 作为 copy 的**源**。
        CopyWhole(cb, ibo_vk, dst->GetBuffer());

        Check(f.cmd->End(), "命令缓冲必须可结束录制");

        const SubmitResult res = f.queue->SubmitDetailed(f.cmd, nullptr, 0, nullptr, 0);
        const bool submitted = Check(res.IsSubmitted(), "copy 提交必须成功");
        Check(res.token.IsValid(), "成功提交必须交出有效 token");

        bool contents_ok = false;
        if (submitted && Check(WaitProven(*f.queue, res.token), "token 必须可证明完成"))
        {
            DeviceMemory *mem    = dst->GetMemory();
            uint32_t     *mapped = mem ? static_cast<uint32_t *>(mem->Map(0, kBytes)) : nullptr;

            if (Check(mapped != nullptr, "读回目标必须可映射"))
            {
                mem->InvalidateMapped();

                contents_ok = true;
                for (uint32_t i = 0; i < kIndexCount; ++i)
                {
                    if (mapped[i] != pattern[i])
                    {
                        contents_ok = false;
                        GLogError(u8"[FAIL] %s 第 %u 个索引读回 %u，期望 %u",
                                  tag, i, mapped[i], pattern[i]);
                        break;
                    }
                }
                mem->Unmap();
            }
        }

        Check(contents_ok, "以 IBO 为源的真实 copy 必须把内容原样搬到目标");

        BufferLifecycleAccess::Destroy(dst);
        if (src)
            BufferLifecycleAccess::Destroy(src);
        BufferLifecycleAccess::Destroy(ibo);

        return contents_ok;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferTransferCapGPU"));

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        f.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    // 四条生产 policy 全覆盖：任何一条少一个能力位都会在这里被 validation 拒绝。
    const bool local_ok  = RunPolicy(f, BufferAllocPolicy::GPUDeviceLocal, "TransferCapLocal");
    const bool staged_ok = RunPolicy(f, BufferAllocPolicy::StagedUpload,   "TransferCapStaged");
    const bool gpu_ok    = RunPolicy(f, BufferAllocPolicy::GPUOnly,        "TransferCapGPUOnly");
    const bool rebar_ok  = RunPolicy(f, BufferAllocPolicy::CPUVisible,     "TransferCapReBar");

    Check(local_ok,  "GPUDeviceLocal：DMA 写入 + IBO 作源读回必须闭环");
    Check(staged_ok, "StagedUpload：staging 上传 + IBO 作源读回必须闭环");
    Check(gpu_ok,    "GPUOnly：staging 上传 + IBO 作源读回必须闭环");
    Check(rebar_ok,  "CPUVisible/ReBar：直写 + IBO 作源读回必须闭环");

    f.Teardown();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestBufferTransferCapGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestBufferTransferCapGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
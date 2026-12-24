// TestBufferRangePoolGPU.cpp —— BufferRangePool 真实设备验证。
//
// 覆盖：Block 内多 Range 对齐分配、BDA/描述符绑定登记用途、已录制未提交命令
// 阻止回收、丢弃用途后回收复用、已提交命令用途重置后回收、预算超限 fail-closed、
// 关闭期安全销毁 Block。

#include <hgl/app/AppFramework.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/buffer/BufferRangePool.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/time/Time.h>
#include <hgl/type/String.h>

#include <cstdint>
using namespace hgl;
using namespace hgl::app;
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
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }

    bool WaitProven(Queue &queue, const GpuSubmissionToken &token)
    {
        if (!token.IsValid())
            return false;
        for (int i = 0; i < 1000; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.005);
        }
        return false;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferRangePoolGPU"));

    AppFramework app(OS_TEXT("TestBufferRangePoolGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过 BufferRangePool 真机验收");
        (void)app.Close();
        return 77;
    }

    Device *device = app.GetDevice();
    if (!Check(device != nullptr, "设备初始化成功"))
        return 1;

    Queue *queue = device->CreateQueue(ObjectNameBuilder("RangePoolTestQueue"), 4);
    RenderCmdBuffer *cmd = device->CreateRenderCommandBuffer(ObjectNameBuilder("RangePoolTestCmd"));
    if (!Check(queue != nullptr && cmd != nullptr, "测试队列与命令缓冲创建成功"))
        return 1;

    BufferRangePoolConfig cfg;
    cfg.initial_block_bytes = 256u * 1024u;
    cfg.max_total_bytes = 512u * 1024u;
    cfg.max_ranges = 32;
    cfg.alignment = 16;

    BufferRangePool pool;
    Check(pool.Init(device, cfg, "TestRangePool"), "Pool Init 成功");
    Check(pool.IsReady() && pool.GetAlignment() >= 16, "Pool 就绪且对齐已确定");
    const VkDeviceSize align = pool.GetAlignment();

    uint32_t data_a[256];
    uint32_t data_b[256];
    for (uint32_t i = 0; i < 256; ++i)
    {
        data_a[i] = 0x11110000u + i;
        data_b[i] = 0x22220000u + i;
    }

    BufferRangeHandle handle_a;
    {
        BufferRangeWriteLease lease = pool.Acquire(sizeof(data_a), "RangeA");
        Check(lease.IsValid() && lease.GetSize() >= sizeof(data_a), "RangeA 申请成功");
        Check(lease.Write(0, data_a, sizeof(data_a)), "RangeA 写入成功");
        Check(lease.Commit(handle_a) && handle_a.IsValid(), "RangeA 提交 Generate 成功");
    }

    BufferRangeHandle handle_b;
    {
        BufferRangeWriteLease lease = pool.Acquire(sizeof(data_b), "RangeB");
        Check(lease.IsValid(), "RangeB 申请成功");
        Check(lease.Zero(0, lease.GetSize()) && lease.Write(0, data_b, sizeof(data_b)), "RangeB 写入成功");
        Check(lease.Commit(handle_b) && handle_b.IsValid(), "RangeB 提交成功");
    }

    Check(handle_a.GetOffset() != handle_b.GetOffset(), "两个 Range 偏移不重叠");
    Check(handle_a.GetResourceIdentity().low != handle_b.GetResourceIdentity().low
          || handle_a.GetResourceIdentity().high != handle_b.GetResourceIdentity().high,
          "两个 Range 拥有独立资源身份");
    Check(handle_a.GetResourceIdentity().high != handle_a.GetPhysicalIdentity().high
          || handle_a.GetResourceIdentity().low != handle_a.GetPhysicalIdentity().low,
          "逻辑 Range 身份不同于物理 Block 身份");
    Check(handle_a.GetPhysicalIdentity().high == handle_b.GetPhysicalIdentity().high
          && handle_a.GetPhysicalIdentity().low == handle_b.GetPhysicalIdentity().low,
          "同 Block 内多个 Range 必须共享同一物理身份");

    BufferRangePoolStats stats = pool.GetStats();
    Check(stats.block_count == 1u && stats.block_creations == 1u
          && stats.published_ranges == 2u && stats.active_ranges == 2u,
          "两个 Range 位于同一个预分配 Block 内");

    // 已录制未提交命令必须阻止退休 Range 复用。
    Check(cmd->Begin(), "命令缓冲 Begin 成功");
    uint64_t addr_a = 0;
    VkDescriptorBufferInfo desc_a{};
    uint64_t probe_addr = 0;
    VkDescriptorBufferInfo probe_desc{};
    Check(!handle_a.BindBda(cmd, ResourceUsage::Read, 1, align, probe_addr)
          && probe_addr == 0,
          "非对齐子范围绑定必须被拒且不写出地址");
    Check(!handle_a.BindBda(cmd, ResourceUsage::Read, 0, 0, probe_addr),
          "零长度子范围绑定必须被拒");
    Check(!handle_a.BindBda(cmd, ResourceUsage::Read, handle_a.GetSize(), 16, probe_addr),
          "越界起点子范围绑定必须被拒");
    Check(!handle_a.BindBda(cmd, ResourceUsage::Read, 0, handle_a.GetSize() + 1, probe_addr),
          "超长尺寸子范围绑定必须被拒");
    Check(!handle_a.BindDescriptor(cmd, ResourceUsage::Read, 1, align, probe_desc),
          "非对齐子范围描述符绑定必须被拒");
    Check(handle_a.BindBda(cmd, ResourceUsage::Read, 0, sizeof(data_a), addr_a) && addr_a != 0,
          "RangeA BDA 绑定并登记用途成功");
    Check(handle_a.BindDescriptor(cmd, ResourceUsage::Read, 0, sizeof(data_a), desc_a)
          && desc_a.buffer != VK_NULL_HANDLE && desc_a.range == sizeof(data_a),
          "RangeA 描述符绑定并登记用途成功");
    Check(desc_a.offset == handle_a.GetOffset(), "描述符偏移等于 Range 偏移");
    Check(handle_a.Retire(), "RangeA 关闭准入成功");
    Check(!handle_a.BindBda(cmd, ResourceUsage::Read, 0, sizeof(data_a), probe_addr),
          "已关闭 Range 必须立即拒绝新 BDA 绑定");
    Check(!handle_a.BindDescriptor(cmd, ResourceUsage::Read, 0, sizeof(data_a), probe_desc),
          "已关闭 Range 必须立即拒绝新描述符绑定");
    Check(cmd->End(), "命令缓冲 End 成功（不提交）");
    handle_a = BufferRangeHandle();
    pool.Collect();

    stats = pool.GetStats();
    Check(stats.recycled_ranges == 0u && stats.retiring_ranges >= 1u,
          "已录制未提交命令阻止 RangeA 回收");
    Check(stats.block_creations == 1u, "阻塞期间不新建 Block");

    Check(cmd->RequestUseDiscard("range-pool-test-discard").Ok()
          && cmd->ConfirmUseDiscard("range-pool-test-discard").Ok(),
          "丢弃已录制未提交命令的用途");
    pool.Collect();
    stats = pool.GetStats();
    Check(stats.recycled_ranges >= 1u && stats.block_creations == 1u,
          "丢弃用途后 RangeA 被回收且仍复用同一 Block");

    // 子范围 A 释放后，同 Block 的 RangeB 仍可独立绑定；Range+Block 双登记
    // 让同一 Block 物理身份在多个 Range 间复用（不会新增 Block）。
    Check(cmd->Begin(), "RangeA 回收后重新 Begin 成功");
    uint64_t addr_b = 0;
    VkDescriptorBufferInfo desc_b{};
    Check(handle_b.BindBda(cmd, ResourceUsage::Read, 0, sizeof(data_b), addr_b) && addr_b != 0,
          "RangeA 释放后同 Block 内 RangeB 仍可 BDA 绑定");
    Check(handle_b.BindDescriptor(cmd, ResourceUsage::Read, 0, sizeof(data_b), desc_b)
          && desc_b.offset == handle_b.GetOffset() && desc_b.range == sizeof(data_b),
          "RangeA 释放后同 Block 内 RangeB 描述符仍指向自身偏移");
    Check(addr_b != addr_a, "不同 Range 的切片地址必须落在各自区间");
    Check(cmd->End(), "RangeB 绑定后 End 成功");
    Check(cmd->RequestUseDiscard("range-pool-test-range-b").Ok()
          && cmd->ConfirmUseDiscard("range-pool-test-range-b").Ok(),
          "丢弃 RangeB 用途");
    pool.Collect();
    stats = pool.GetStats();
    Check(stats.block_creations == 1u && stats.block_count == 1u,
          "RangeA 释放与 RangeB 复用不得重建底层 Block");
    Check(handle_b.IsValid() && !handle_b.IsRetiring(),
          "RangeB 未关闭前其子范围仍保持有效");

    // 已提交命令：完成后仍需所有者 reset 才能释放用途。
    BufferRangeHandle handle_c;
    {
        BufferRangeWriteLease lease = pool.Acquire(sizeof(data_a), "RangeC");
        Check(lease.IsValid() && lease.Write(0, data_a, sizeof(data_a)), "RangeC 申请写入成功");
        Check(lease.Commit(handle_c) && handle_c.IsValid(), "RangeC 提交成功");
    }
    Check(cmd->Begin(), "第二轮命令缓冲 Begin 成功");
    uint64_t addr_c = 0;
    Check(handle_c.BindBda(cmd, ResourceUsage::Read, 0, sizeof(data_a), addr_c) && addr_c != 0,
          "RangeC BDA 绑定并登记用途成功");
    Check(cmd->End(), "第二轮命令缓冲 End 成功");
    const SubmitResult submit = queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
    Check(submit.IsSubmitted(), "含 RangeC 用途的命令提交成功");
    if (Check(WaitProven(*queue, submit.token), "提交 token 证明完成"))
    {
        Check(handle_c.Retire(), "RangeC 关闭准入成功");
        handle_c = BufferRangeHandle();
        pool.Collect();
        stats = pool.GetStats();
        Check(stats.retiring_ranges >= 1u,
              "命令集合所有者尚未 reset 时，即使提交完成仍保守保留 RangeC");

        Check(cmd->Begin(), "完成后重新 Begin 重置上一代用途");
        pool.Collect();
        stats = pool.GetStats();
        Check(stats.retiring_ranges == 0u && stats.recycled_ranges >= 2u,
              "所有者 reset 旧用途后 RangeC 被回收复用");
        Check(cmd->End(), "重置命令缓冲 End 成功");
    }

    // 预算超限 fail-closed。
    BufferRangeWriteLease too_big = pool.Acquire(cfg.max_total_bytes, "TooBig");
    Check(!too_big.IsValid(), "超过 Pool 总预算的申请被拒绝");
    stats = pool.GetStats();
    Check(stats.allocation_failures >= 1u, "预算拒绝计入 allocation_failures");

    // 关闭所有子范围；底层 Block 物理身份只有在全部 Range 用途收敛后才允许销毁。
    Check(handle_b.Retire(), "RangeB 关闭准入成功");
    handle_b = BufferRangeHandle();
    pool.Collect();
    stats = pool.GetStats();
    Check(stats.active_ranges == 0u && stats.retiring_ranges == 0u,
          "全部 Range 关闭且用途收敛后范围表必须清空");

    pool.BeginClose();
    Check(pool.Shutdown(false),
          "全部子范围与底层 Block 用途证明收敛后 Shutdown(false) 必须成功");
    stats = pool.GetStats();
    Check(stats.block_count == 0u, "关闭后 Block 数为 0");

    pool.Release();
    Check(!pool.IsReady(), "Release 后池不再就绪");
    Check(pool.Init(device, cfg, "TestRangePoolReinit") && pool.IsReady(),
          "Release 后同一包装对象可重新 Init");
    Check(pool.Shutdown(true), "重新 Init 的池可关闭");
    pool.Release();
    Check(!pool.IsReady(), "第二次 Release 后池不再就绪");

    delete cmd;
    delete queue;
    const DeviceCloseReport report = app.Close();
    Check(report.IsTerminalSuccess(), "设备关闭终态成功");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestBufferRangePoolGPU: %d 项全部通过 ===", g_checks);
        return 0;
    }
    GLogError(u8"=== TestBufferRangePoolGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}

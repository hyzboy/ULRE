// TestSharedRangeProofGPU.cpp —— 共享子区间提交证明台账（sc-proof）真机验收。
//
// §8 四类必验场景：
//  1. 已录制未提交：句柄归还后条目仍保留，所有者确认丢弃后才回收；
//  2. 已提交未完成：保留；完成后仍须所有者 reset 才回收；
//  3. Unknown（查询快照故障注入）：隔离、永不复用，仅终局 Shutdown(true) 释放；
//  4. 两个队列 wrapper 各自真实 token：全部完成且命令 reset 前不得回收。
// 另覆盖：双身份登记（逻辑+物理）、切片校验 fail-closed、BeginClose 拒新绑定。

#include <hgl/app/AppFramework.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/buffer/SharedRangeProofRegistry.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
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
    hgl::logger::InitLogger(OS_TEXT("TestSharedRangeProofGPU"));

    AppFramework app(OS_TEXT("TestSharedRangeProofGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过 SharedRangeProof 真机验收");
        (void)app.Close();
        return 77;
    }

    Device *device = app.GetDevice();
    if (!Check(device != nullptr, "设备初始化成功"))
        return 1;

    Queue *queue_a = device->CreateQueue(ObjectNameBuilder("SharedProofQueueA"), 4);
    Queue *queue_b = device->CreateQueue(ObjectNameBuilder("SharedProofQueueB"), 4);
    RenderCmdBuffer *cmd = device->CreateRenderCommandBuffer(ObjectNameBuilder("SharedProofCmd"));
    if (!Check(queue_a != nullptr && queue_b != nullptr && cmd != nullptr,
               "两个队列 wrapper 与命令缓冲创建成功"))
        return 1;

    // 物理 Buffer 由测试作为拥有者创建并声明完整覆盖（台账不拥有、不销毁它）。
    BufferAutoDelete<Buffer> arena(device->CreateArenaBuffer("SharedProofArena", 64u * 1024u));
    if (!Check(arena != nullptr, "Arena Buffer 创建成功"))
        return 1;
    const VkBuffer vk_buffer = arena->GetBuffer();
    const uint64_t base_address = device->GetBufferDeviceAddressAligned16(vk_buffer);
    const ResourceIdentity physical = arena->GetResourceIdentity();
    if (!Check(vk_buffer != VK_NULL_HANDLE && base_address != 0
               && IsUsableResourceIdentity(physical),
               "物理 Buffer 句柄/地址/身份齐备"))
        return 1;

    ResourceUseIndexAccess index_access = device->GetDevAttr()->AcquireUseIndexForRetirement();
    ResourceUseIndex *index = index_access.Get();
    if (!Check(index != nullptr && index->DeclareFullCoverage(physical),
               "拥有者为物理身份声明完整覆盖"))
        return 1;

    SharedRangeProofConfig cfg;
    cfg.max_ranges = 16;
    SharedRangeProofRegistry registry;
    Check(registry.Init(device, cfg, "TestSharedRangeProof"), "台账 Init 成功");
    Check(registry.IsReady() && registry.GetAlignment() >= 16, "台账就绪且对齐已确定");
    const VkDeviceSize align = registry.GetAlignment();

    // ── 注册/发布/双身份 ───────────────────────────────────────────────────
    SharedRangeHandle handle_a = registry.Register(vk_buffer, physical, base_address,
                                                   0, 4096, "RangeA");
    Check(handle_a.IsValid(), "RangeA 注册成功（构建期）");
    Check(!IsUsableResourceIdentity(handle_a.GetResourceIdentity()),
          "构建期不发放逻辑身份");
    Check(registry.Publish(handle_a), "RangeA 发布成功");
    const ResourceIdentity logical_a = handle_a.GetResourceIdentity();
    Check(IsUsableResourceIdentity(logical_a), "发布后逻辑身份可用");
    Check(!SameResourceIdentity(logical_a, physical), "逻辑身份不同于物理身份");
    Check(SameResourceIdentity(handle_a.GetPhysicalIdentity(), physical),
          "物理身份回读一致");

    // ── 场景 1：已录制未提交 ⇒ 归还句柄也不得回收 ──────────────────────────
    Check(cmd->Begin(), "命令缓冲 Begin 成功");
    uint64_t addr = 0;
    uint64_t probe_addr = 12345;
    VkDescriptorBufferInfo desc{};
    VkDescriptorBufferInfo probe_desc{};
    Check(!handle_a.BindBda(cmd, ResourceUsage::Read, 1, align, probe_addr) && probe_addr == 0,
          "非对齐切片绑定被拒且不写出地址");
    Check(!handle_a.BindBda(cmd, ResourceUsage::Read, 0, 0, probe_addr),
          "零长度切片绑定被拒");
    Check(!handle_a.BindBda(cmd, ResourceUsage::Read, 4096, 16, probe_addr),
          "越界起点切片绑定被拒");
    Check(!handle_a.BindBda(cmd, ResourceUsage::Read, 0, 4097, probe_addr),
          "超长切片绑定被拒");
    Check(handle_a.BindBda(cmd, ResourceUsage::Read, 0, 1024, addr)
          && addr == base_address + 0,
          "RangeA BDA 绑定成功且地址落在区间起点");
    Check(handle_a.BindDescriptor(cmd, ResourceUsage::Read, 0, 1024, desc)
          && desc.buffer == vk_buffer && desc.offset == 0 && desc.range == 1024,
          "RangeA 描述符绑定成功");
    Check(cmd->End(), "命令缓冲 End 成功（不提交）");

    Check(handle_a.Retire(), "RangeA 关闭新准入成功");
    Check(!handle_a.BindBda(cmd, ResourceUsage::Read, 0, 1024, probe_addr),
          "已关闭区间立即拒绝新绑定");
    handle_a = SharedRangeHandle();
    registry.Collect();
    SharedRangeProofStats stats = registry.GetStats();
    Check(stats.recycled_ranges == 0u && stats.retiring_ranges >= 1u,
          "场景1：已录制未提交 ⇒ 句柄归还后条目仍保留");

    Check(cmd->RequestUseDiscard("shared-proof-discard").Ok()
          && cmd->ConfirmUseDiscard("shared-proof-discard").Ok(),
          "所有者确认丢弃已录制用途");
    registry.Collect();
    stats = registry.GetStats();
    Check(stats.recycled_ranges >= 1u && stats.active_ranges == 0u,
          "场景1：确认丢弃后条目回收复用");

    // ── 场景 2：已提交 ⇒ 完成前保留；完成后仍须所有者 reset ────────────────
    SharedRangeHandle handle_b = registry.Register(vk_buffer, physical, base_address,
                                                   4096, 4096, "RangeB");
    Check(handle_b.IsValid() && registry.Publish(handle_b), "RangeB 注册并发布成功");
    Check(cmd->Begin(), "第二轮 Begin 成功");
    Check(handle_b.BindBda(cmd, ResourceUsage::Read, 0, 1024, addr)
          && addr == base_address + 4096,
          "RangeB 绑定地址落在自身偏移");
    Check(cmd->End(), "第二轮 End 成功");
    const SubmitResult submit_b = queue_a->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
    Check(submit_b.IsSubmitted(), "含 RangeB 用途的命令提交成功");
    Check(handle_b.Retire(), "RangeB 关闭新准入成功");
    handle_b = SharedRangeHandle();
    registry.Collect();
    stats = registry.GetStats();
    Check(stats.retiring_ranges >= 1u,
          "场景2：提交在途/未完成证明前条目保留");
    if (Check(WaitProven(*queue_a, submit_b.token), "RangeB 提交 token 证明完成"))
    {
        registry.Collect();
        stats = registry.GetStats();
        Check(stats.retiring_ranges >= 1u,
              "场景2：完成后所有者未 reset 前仍保守保留");
        Check(cmd->Begin(), "完成后重新 Begin 重置上一代用途");
        registry.Collect();
        stats = registry.GetStats();
        Check(stats.retiring_ranges == 0u && stats.recycled_ranges >= 2u,
              "场景2：所有者 reset 后条目回收");
        Check(cmd->End(), "重置后 End 成功");
        Check(cmd->RequestUseDiscard("shared-proof-reset").Ok()
              && cmd->ConfirmUseDiscard("shared-proof-reset").Ok(),
              "重置代用途确认丢弃");
        registry.Collect();
    }

    // ── 场景 3：Unknown ⇒ 隔离，正常 Collect 永不回收，仅终局释放 ──────────
    SharedRangeHandle handle_c = registry.Register(vk_buffer, physical, base_address,
                                                   8192, 4096, "RangeC");
    Check(handle_c.IsValid() && registry.Publish(handle_c), "RangeC 注册并发布成功");
    Check(cmd->Begin(), "第三轮 Begin 成功");
    Check(handle_c.BindBda(cmd, ResourceUsage::Read, 0, 1024, addr),
          "RangeC 绑定并登记用途成功");
    Check(cmd->End(), "第三轮 End 成功（不提交）");
    Check(handle_c.Retire(), "RangeC 关闭新准入成功");

    index->SetQuerySnapshotFaultForTesting(ResourceUseIndex::kQuerySnapshotFaultReserve);
    handle_c = SharedRangeHandle();
    registry.Collect();
    index->SetQuerySnapshotFaultForTesting(ResourceUseIndex::kQuerySnapshotFaultNone);

    stats = registry.GetStats();
    Check(stats.quarantined_ranges == 1u && stats.quarantined_total >= 1u,
          "场景3：Unknown 判定 ⇒ 条目隔离并计数");
    registry.Collect();
    registry.Collect();
    stats = registry.GetStats();
    Check(stats.quarantined_ranges == 1u && stats.recycled_ranges == 2u,
          "场景3：隔离条目正常 Collect 永不回收");
    Check(cmd->RequestUseDiscard("shared-proof-quarantine").Ok()
          && cmd->ConfirmUseDiscard("shared-proof-quarantine").Ok(),
          "隔离条目的命令用途确认丢弃（仍不得复用）");
    registry.Collect();
    stats = registry.GetStats();
    Check(stats.quarantined_ranges == 1u,
          "场景3：丢弃用途后隔离条目仍不复用");
    Check(registry.Shutdown(true), "场景3：终局 Shutdown(true) 释放隔离条目");
    Check(registry.IsDrained(), "场景3：终局关闭后台账排空");

    // ── 场景 4：两个队列 wrapper 的真实 token 各自完成前不得回收 ───────────
    // 可重提交命令单元同一时刻只能挂在一条在途提交上：两条命令分别经两个 wrapper
    // 真实提交，同一区间的两份用途凭据分属两个 token。
    RenderCmdBuffer *cmd_b = device->CreateRenderCommandBuffer(ObjectNameBuilder("SharedProofCmdB"));
    if (!Check(cmd_b != nullptr, "第二条命令缓冲创建成功"))
        return 1;

    SharedRangeProofRegistry dual;
    Check(dual.Init(device, cfg, "DualQueueProof"), "双队列台账 Init 成功");
    SharedRangeHandle shared = dual.Register(vk_buffer, physical, base_address,
                                             12288, 4096, "DualShared");
    SharedRangeHandle share_a = shared;
    SharedRangeHandle share_b = shared;
    Check(shared.IsValid() && dual.Publish(shared), "双队列用例区间发布成功");

    Check(cmd->Begin(), "队列A命令 Begin 成功");
    Check(share_a.BindBda(cmd, ResourceUsage::Read, 0, 1024, addr), "区间经命令A绑定成功");
    Check(cmd->End(), "队列A命令 End 成功");
    const SubmitResult submit_1 = queue_a->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
    Check(submit_1.IsSubmitted(), "用途A经队列A提交成功");
    share_a = SharedRangeHandle();

    Check(cmd_b->Begin(), "队列B命令 Begin 成功");
    Check(share_b.BindBda(cmd_b, ResourceUsage::Read, 0, 1024, addr), "同一区间经命令B绑定成功");
    Check(cmd_b->End(), "队列B命令 End 成功");
    const SubmitResult submit_2 = queue_b->SubmitDetailed(cmd_b, nullptr, 0, nullptr, 0);
    Check(submit_2.IsSubmitted(), "用途B经队列B提交成功");
    share_b = SharedRangeHandle();

    Check(shared.Retire(), "共享区间关闭新准入");
    shared = SharedRangeHandle();
    dual.Collect();
    stats = dual.GetStats();
    Check(stats.recycled_ranges == 0u && stats.retiring_ranges == 1u,
          "场景4：两条在途提交未证明前条目保留");

    if (Check(WaitProven(*queue_a, submit_1.token), "队列A token 证明完成"))
    {
        dual.Collect();
        stats = dual.GetStats();
        Check(stats.recycled_ranges == 0u,
              "场景4：仅队列A token 完成不得回收（队列B token 未完成）");
        if (Check(WaitProven(*queue_b, submit_2.token), "队列B token 证明完成"))
        {
            dual.Collect();
            stats = dual.GetStats();
            Check(stats.recycled_ranges == 0u,
                  "场景4：两 token 均完成但所有者未 reset/discard 前仍保守保留");
            Check(cmd->Begin(), "命令A重新 Begin 重置用途");
            Check(cmd->End(), "命令A重置后 End 成功");
            Check(cmd->RequestUseDiscard("shared-proof-dual-a").Ok()
                  && cmd->ConfirmUseDiscard("shared-proof-dual-a").Ok(),
                  "命令A重置代用途确认丢弃");
            Check(cmd_b->Begin(), "命令B重新 Begin 重置用途");
            Check(cmd_b->End(), "命令B重置后 End 成功");
            Check(cmd_b->RequestUseDiscard("shared-proof-dual-b").Ok()
                  && cmd_b->ConfirmUseDiscard("shared-proof-dual-b").Ok(),
                  "命令B重置代用途确认丢弃");
            dual.Collect();
            stats = dual.GetStats();
            Check(stats.retiring_ranges == 0u && stats.recycled_ranges == 1u,
                  "场景4：两队列 token 均完成且两条命令用途均收敛后才回收");
        }
    }
    dual.BeginClose();
    Check(dual.Shutdown(true), "双队列台账终局关闭成功");

    // ── BeginClose 拒新绑定/新注册；物理 Buffer 归拥有者销毁 ───────────────
    SharedRangeHandle handle_d = registry.Register(vk_buffer, physical, base_address,
                                                   20480, 4096, "RangeD");
    Check(!handle_d.IsValid(), "终局关闭后的台账拒绝新注册");
    Check(registry.Shutdown(true), "空台账重复终局关闭幂等成功");

    index_access = ResourceUseIndexAccess();
    delete cmd;
    delete cmd_b;
    delete queue_a;
    delete queue_b;
    arena = nullptr; // 物理 Buffer 由拥有者（本测试）销毁，台账从未触碰它

    const DeviceCloseReport report = app.Close();
    Check(report.IsTerminalSuccess(), "设备关闭终态成功");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestSharedRangeProofGPU: %d 项全部通过 ===", g_checks);
        return 0;
    }
    GLogError(u8"=== TestSharedRangeProofGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
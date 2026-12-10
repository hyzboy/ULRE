// TestBufferCloseGate.cpp —— 上下文关闭闸门（C03 关闭侧）行为用例
//
// 目标：关闭不得在还有「录制中 / 已录制未提交」命令单元时进入静默点。
// 设备层明确不代命令所有者确认丢弃，`vkDeviceWaitIdle` 也不能证明这些内容
// 以后不会再提交。因此：
//   · 存在录制/已录制单元 ⇒ Close 必须 Blocked，且不得标记为已关闭；
//   · Blocked 可重试（幂等），不是因为「第一次已经关了一半」而改变结论；
//   · 所有者确认丢弃后 ⇒ Close 成功，且恰好关闭一次。
//
// 纯 CPU：使用空上下文（无 GPU 设备）与生产 ResourceUseSet，不创建 Vulkan 设备。

#include <hgl/graph/core/GraphicsContext.h>
#include <hgl/vk/VKResourceUseSet.h>
#include <hgl/vk/VKDeviceClose.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::graph;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestBufferCloseGate 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    /// 一条仍在录制的命令单元（用途集合进入 Recording）。
    bool BeginRecordingUnit(ResourceUseSet &set, CommandOwner &owner, const uint64 owner_id)
    {
        owner.id         = owner_id;
        owner.generation = 1;

        if (!set.Open(owner, 8u, true, "close-gate"))
            return false;

        return set.BeginRecording().Ok();
    }

    // ── G1-a：仍有录制中的命令单元 ⇒ 必须 Blocked ──────────────────────────
    void TestRecordingUnitBlocksClose()
    {
        GraphicsContext graphics(nullptr);

        ResourceUseSet set;
        CommandOwner owner{};

        if (!Check(BeginRecordingUnit(set, owner, 9001u), "G1-a 命令单元必须进入录制"))
            return;

        const DeviceCloseReport blocked = graphics.Close();

        Check(blocked.status == DeviceCloseStatus::Blocked,
              "G1-a 仍有录制中单元时关闭必须 Blocked");
        Check(!graphics.IsClosed(),
              "G1-a Blocked 不得把上下文标记为已关闭");

        // 重试：结论必须一致，不能因为「第一次已走过某些阶段」而放行。
        Check(graphics.Close().status == DeviceCloseStatus::Blocked,
              "G1-a 阻塞未解除前重试必须仍然 Blocked");
        Check(!graphics.IsClosed(), "G1-a 重试失败后仍不得标记为已关闭");
    }

    // ── G1-b：已录制未提交 ⇒ 必须 Blocked ──────────────────────────────────
    void TestRecordedUnitBlocksClose()
    {
        GraphicsContext graphics(nullptr);

        ResourceUseSet set;
        CommandOwner owner{};

        if (!Check(BeginRecordingUnit(set, owner, 9002u), "G1-b 命令单元必须进入录制"))
            return;

        Check(set.EndRecording().Ok(), "G1-b 必须完成录制");

        const DeviceCloseReport blocked = graphics.Close();

        Check(blocked.status == DeviceCloseStatus::Blocked,
              "G1-b 已录制未提交时关闭必须 Blocked");
        Check(!graphics.IsClosed(), "G1-b Blocked 不得标记为已关闭");
    }

    // ── G1-c：所有者确认丢弃后必须可以关闭，且恰好一次 ────────────────────
    void TestDiscardThenCloseSucceeds()
    {
        GraphicsContext graphics(nullptr);

        ResourceUseSet set;
        CommandOwner owner{};

        if (!Check(BeginRecordingUnit(set, owner, 9003u), "G1-c 命令单元必须进入录制"))
            return;

        Check(graphics.Close().status == DeviceCloseStatus::Blocked,
              "G1-c 前置：仍有录制时必须 Blocked");

        Check(set.RequestDiscard("close-gate-discard").Ok(), "G1-c 丢弃请求必须被受理");
        Check(set.ConfirmDiscard(owner, "close-gate-discard").Ok(),
              "G1-c 丢弃必须由命令所有者确认");

        const DeviceCloseReport closed = graphics.Close();

        Check(closed.IsTerminalSuccess(), "G1-c 所有者没收后关闭必须成功");
        Check(graphics.IsClosed(), "G1-c 成功后必须标记为已关闭");

        // 再次 Close 必须幂等返回既有报告，不得重复执行关闭序列。
        const DeviceCloseReport again = graphics.Close();
        Check(again.IsTerminalSuccess(), "G1-c 重复关闭必须幂等成功");
        Check(graphics.IsClosed(), "G1-c 重复关闭不得改变已关闭状态");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferCloseGate"));

    TestRecordingUnitBlocksClose();
    TestRecordedUnitBlocksClose();
    TestDiscardThenCloseSucceeds();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestBufferCloseGate: %d 项失败 / %d 项检查 ===",
                  g_failed, g_passed + g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestBufferCloseGate: %d 项全部通过 ===", g_passed);
    return 0;
}

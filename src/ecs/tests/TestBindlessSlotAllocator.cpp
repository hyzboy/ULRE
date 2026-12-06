// TestBindlessSlotAllocator.cpp —— rh5-bindless-slots：绑定槽分配器的状态机
//
// 背景：bindless 槽号就是 shader 侧的数组下标。同一个槽被「二次归还」后，`Allocate`
// 会把同一 handle 发给两个纹理 —— shader 静默采到别人的图（ABA），比崩溃更难查。
// 因此分配器必须有严格状态机：Reserved → Live → Retiring → Empty，任何跨状态跳跃
// 一律拒绝，而不是"照做"。
//
// 本测试钉住：
//   SB-1 容量与高水位：连续分配得到 1..N，超出返回 0（fail-closed）
//   SB-2 状态机：MarkLive 只接受 Reserved；Retire 只接受 Live；重复退休被拒
//   SB-3 回收：只有到期且仍处于 Retiring 的槽回空闲表；回收后再次分配不复用同一 handle
//
// 运行：`TestBindlessSlotAllocator`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include<hgl/vk/VKBindlessSlotAllocator.h>
#include<hgl/common/RenderOptions.h>
#include<hgl/log/Log.h>

using hgl::graph::BindlessSlotAllocator;

namespace
{
    int g_phase = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestBindlessSlotAllocator 失败（阶段 %d）: %s", g_phase, what);

        return ok;
    }
}

int main()
{
    // ── SB-1 容量与高水位 ──────────────────────────────────────────────
    g_phase = 1;
    {
        BindlessSlotAllocator allocator(8192);

        for (uint32_t i = 1; i <= 8192; ++i)
            if (!Check(allocator.Allocate() == i, "SB-1 连续分配必须得到 1..N"))
                return 1;

        if (!Check(allocator.Allocate() == 0, "SB-1 超出上限必须返回 0（fail-closed）"))
            return 1;

        if (!Check(allocator.GetHighWaterMark() == 8192, "SB-1 高水位必须等于容量"))
            return 1;
    }

    // ── SB-2 状态机 ───────────────────────────────────────────────────
    g_phase = 2;
    {
        BindlessSlotAllocator allocator(64);

        const uint32_t a = allocator.Allocate();
        const uint32_t b = allocator.Allocate();

        if (!Check(a == 1 && b == 2, "SB-2 前置：前两个句柄为 1、2"))
            return 2;

        if (!Check(!allocator.IsLive(a), "SB-2 刚分配的槽不得报告为存活"))
            return 2;

        // 未 MarkLive 就退休：拒绝（否则 Reserve 阶段失败的上传会把槽当成可回收）
        if (!Check(!allocator.Retire(a, 100), "SB-2 Reserved 槽不得直接退休"))
            return 2;

        if (!Check(allocator.MarkLive(a), "SB-2 Reserved → Live 必须允许"))
            return 2;

        if (!Check(!allocator.MarkLive(a), "SB-2 重复 MarkLive 必须拒绝"))
            return 2;

        if (!Check(allocator.Retire(a, 100), "SB-2 Live → Retiring 必须允许"))
            return 2;

        if (!Check(!allocator.Retire(a, 100), "SB-2 重复退休必须拒绝（否则槽会二次入空闲表）"))
            return 2;

        if (!Check(!allocator.MarkLive(a), "SB-2 Retiring 槽不得再标活"))
            return 2;

        if (!Check(allocator.GetRetiringCount() == 1, "SB-2 退休表必须只有一条记录"))
            return 2;

        if (!Check(!allocator.Retire(0, 100) && !allocator.Retire(999, 100),
                   "SB-2 句柄 0 与越界句柄必须拒绝"))
            return 2;
    }

    // ── SB-3 回收与复用 ───────────────────────────────────────────────
    g_phase = 3;
    {
        BindlessSlotAllocator allocator(16);

        const uint32_t a = allocator.Allocate();
        if (!Check(allocator.MarkLive(a), "SB-3 前置：MarkLive 成功"))
            return 3;

        if (!Check(allocator.Retire(a, 100), "SB-3 前置：退休成功"))
            return 3;

        // 未到期：不得回收
        if (!Check(allocator.Reclaim(100) == 0, "SB-3 未到期不得回收"))
            return 3;

        // 到期：回收一次，且只回收一次
        if (!Check(allocator.Reclaim(100 + HGL_FRAME_SLOT_TOTAL) == 1, "SB-3 到期必须回收一条"))
            return 3;

        if (!Check(allocator.Reclaim(100 + HGL_FRAME_SLOT_TOTAL * 2) == 0,
                   "SB-3 重复回收不得再交回任何槽（防二次归还）"))
            return 3;

        // 回收后的槽可以被复用，但同一时刻只能发给一个调用方
        const uint32_t reused = allocator.Allocate();
        if (!Check(reused == a, "SB-3 回收的槽应被优先复用"))
            return 3;

        const uint32_t other = allocator.Allocate();
        if (!Check(other != 0 && other != reused, "SB-3 复用的槽不得同时发两次"))
            return 3;

        if (!Check(allocator.GetFreeCount() == 0, "SB-3 复用后空闲表必须为空"))
            return 3;
    }

    GLogInfo(u8"TestBindlessSlotAllocator 全部通过（SB-1..SB-3）");
    return 0;
}

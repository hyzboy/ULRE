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
//   SB-3 回收：只有水位追平阈值且仍处于 Retiring 的槽回空闲表；回收后再次分配不复用同一 handle
//   SB-4 凭据时钟纯函数（rh7-texture-bindless-clock-migration，R3-G）：
//        提交计数 0 不造凭据、+宽限、单调、水位必须追平、水位 0 一律不收
//   SB-5 无凭据即永久 pin：默认阈值与 FromSubmit(0) 都不得被任何有限水位放行
//
// 运行：`TestBindlessSlotAllocator`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include<hgl/render/vulkan/VKBindlessSlotAllocator.h>
#include<hgl/render/vulkan/TextureRetireClock.h>
#include<hgl/log/Log.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

using hgl::render::vulkan::BindlessSlotAllocator;
using hgl::render::vulkan::kTextureRetireEpochDelay;
using hgl::render::vulkan::TextureRetireEpochFromSubmit;
using hgl::render::vulkan::TextureRetireEpochProven;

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

    // ── SB-3 回收与复用（凭据水位语义，不是帧号）────────────────────────
    g_phase = 3;
    {
        BindlessSlotAllocator allocator(16);

        const uint32_t a = allocator.Allocate();
        if (!Check(allocator.MarkLive(a), "SB-3 前置：MarkLive 成功"))
            return 3;

        // 阈值由调用方算好传入，分配器**原样记录**（宽限不再藏在 Retire 里）
        if (!Check(allocator.Retire(a, 100), "SB-3 前置：退休成功"))
            return 3;

        // 水位未追平：不得回收
        if (!Check(allocator.Reclaim(99) == 0, "SB-3 水位未追平不得回收"))
            return 3;

        // 追平即收：证明 Retire 没有再自行加 HGL_FRAME_SLOT_TOTAL 之类的宽限
        if (!Check(allocator.Reclaim(100) == 1, "SB-3 水位追平阈值必须回收一条"))
            return 3;

        if (!Check(allocator.Reclaim(1000) == 0,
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

    // ── SB-4 凭据时钟纯函数（R3-G）─────────────────────────────────────
    g_phase = 4;
    {
        if (!Check(TextureRetireEpochFromSubmit(0ull) == UINT64_MAX,
                   "SB-4 提交计数 0 不得造出凭据（必须退回永久 pin）"))
            return 4;

        if (!Check(TextureRetireEpochFromSubmit(1ull) - 1ull == kTextureRetireEpochDelay,
                   "SB-4 宽限必须等于 kTextureRetireEpochDelay"))
            return 4;

        if (!Check(TextureRetireEpochFromSubmit(10ull) == 10ull + kTextureRetireEpochDelay,
                   "SB-4 阈值必须是提交计数 + 宽限"))
            return 4;

        if (!Check(TextureRetireEpochFromSubmit(11ull) > TextureRetireEpochFromSubmit(10ull),
                   "SB-4 阈值必须随提交计数单调递增"))
            return 4;

        if (!Check(!TextureRetireEpochProven(TextureRetireEpochFromSubmit(10ull), 10ull),
                   "SB-4 水位只到提交点、未覆盖宽限 ⇒ 不得判为已完成"))
            return 4;

        if (!Check(TextureRetireEpochProven(TextureRetireEpochFromSubmit(10ull),
                                            10ull + kTextureRetireEpochDelay),
                   "SB-4 水位追平阈值 ⇒ 必须判为已完成"))
            return 4;

        if (!Check(!TextureRetireEpochProven(0ull, 0ull),
                   "SB-4 水位 0 是「没有凭据」，不得让任何阈值显得已完成"))
            return 4;

        if (!Check(!TextureRetireEpochProven(UINT64_MAX, UINT64_MAX),
                   "SB-4 永久 pin 的阈值不得被任何水位放行"))
            return 4;
    }

    // ── SB-5 无凭据即永久 pin / 无水位一个都不收 ────────────────────────
    g_phase = 5;
    {
        BindlessSlotAllocator allocator(16);

        const uint32_t pinned_default = allocator.Allocate();
        const uint32_t pinned_zero    = allocator.Allocate();
        const uint32_t bounded        = allocator.Allocate();

        if (!Check(allocator.MarkLive(pinned_default) && allocator.MarkLive(pinned_zero)
                       && allocator.MarkLive(bounded),
                   "SB-5 前置：三个槽都标活"))
            return 5;

        if (!Check(allocator.Retire(pinned_default),
                   "SB-5 前置：默认阈值退休成功"))
            return 5;

        if (!Check(allocator.Retire(pinned_zero, TextureRetireEpochFromSubmit(0ull)),
                   "SB-5 前置：提交计数 0 推出的阈值退休成功"))
            return 5;

        if (!Check(allocator.Retire(bounded, 5), "SB-5 前置：有界阈值退休成功"))
            return 5;

        if (!Check(allocator.Reclaim(0) == 0,
                   "SB-5 没有水位（0）时一个槽都不得回收"))
            return 5;

        if (!Check(allocator.Reclaim(1000) == 1,
                   "SB-5 有限水位只放行有界阈值，pin 的两条必须留下"))
            return 5;

        if (!Check(allocator.Reclaim(UINT64_MAX) == 0,
                   "SB-5 永久 pin 不得被任何水位放行（由关闭序列整体清理）"))
            return 5;

        if (!Check(allocator.GetRetiringCount() == 2 && allocator.GetFreeCount() == 1,
                   "SB-5 退休表必须只剩两条 pin，空闲表只有被回收的那一个"))
            return 5;
    }

    GLogInfo(u8"TestBindlessSlotAllocator 全部通过（SB-1..SB-5）");
    return 0;
}

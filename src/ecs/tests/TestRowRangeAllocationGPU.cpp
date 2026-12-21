// TestRowRangeAllocationGPU.cpp —— rh5-range-allocations：连续行区间的真机分配语义
//
// 背景（inventory「GPU 行与区间」行）：GPU 侧数据块（材质字段行、纹理引出行、
// 实例矩阵段……）都以**连续行区间**为单位申请。行号若不再保证连续，
// 块内第 i 行就不再是 `first + i`，调用方持有的行号表会静默错位；区间若
// 半途回滚，会留下无法解释的空洞。这两条只有真实行池能证明——
// 纯 CPU 侧只能钉接口形状。
//
// 本测试在真实设备上钉住（RR 系列）：
//   RR-1 创建口径：容量 / 预留行 / 初始活跃数为零，且池就绪
//   RR-2 连续性：同一区间内第 i 行恒为 first+i，区间内全部 Active
//   RR-3 不重叠：两个已发放区间无交集
//   RR-4 复用：整段归还后再申请，拿到同样大小的连续段（可复用已回收空间）
//   RR-5 全有或全无：容量不足时整段拒绝，活跃行数一格不变（无半截回滚）
//   RR-6 fail-closed：count 0 / 越界起点 / 非活跃行区间一律拒绝
//   RR-7 预留行不参与分配：任何发放行号都 >= 预留行数
//   RR-8 重置：Reset 后池回到未创建状态，AcquireRun 拒绝
//
// 行池是生产实现（`ActiveRowPool`），不是测试专用替身；关闭时走设备默认关闭策略。
//
// 运行：`TestRowRangeAllocationGPU`，退出码 0 = 全部通过；非零 = 首个失败阶段。

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/PhysicalDevice.h>
#include <hgl/render/vulkan/buffer/ActiveRowPool.h>
#include <hgl/platform/Window.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



namespace
{
    using namespace hgl;
    using namespace hgl::scene;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;
    int g_first_fail = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            if (g_failed == 0)
                g_first_fail = g_phase;

            ++g_failed;
            GLogError(u8"TestRowRangeAllocationGPU 失败（阶段 %d）: %s", g_phase, what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    constexpr uint32_t kRowBytes  = 16;
    constexpr uint32_t kCapacity  = 64;
    constexpr uint32_t kReserved  = 1;      ///< 行 0 哨兵
    constexpr uint32_t kSsboId    = 7;

    struct Fixture
    {
        Window         *win    = nullptr;
        Instance *inst   = nullptr;
        Device   *device = nullptr;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestRowRangeAllocationGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            inst = CreateInstance(U8_TEXT("TestRowRangeAllocationGPU"), nullptr, &cili);
            if (!inst)
                return false;

            device = CreateRenderDevice(inst, win, nullptr);
            return device != nullptr;
        }

        void Teardown()
        {
            if (device)
            {
                device->WaitIdleResult();
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());

                delete device;
                device = nullptr;
            }

            if (inst) { delete inst; inst = nullptr; }
            if (win)  { delete win;  win  = nullptr; }
        }
    };

    constexpr uint32_t kInvalid = ActiveRowPool::InvalidRowID;

    bool Overlaps(const uint32_t a, const uint32_t an, const uint32_t b, const uint32_t bn)
    {
        return a < b + bn && b < a + an;
    }

    void Run(Fixture &fixture)
    {
        ActiveRowPool pool;

        g_phase = 1;
        Check(pool.Create(fixture.device, AnsiString("RowRangeTest"), kRowBytes,
                          kCapacity, kSsboId, kReserved, false),
              "RR-1 行池创建成功");
        Check(pool.IsReady(), "RR-1 池就绪");
        Check(pool.GetRowCapacity() == kCapacity, "RR-1 容量与申请一致");
        Check(pool.GetReservedRowCount() == kReserved, "RR-1 预留行数一致");
        // 预留行按设计「直接占住行号」，因此创建后活跃数即等于预留数。
        Check(pool.GetActiveCount() == kReserved, "RR-1 创建后活跃行数等于预留行数");

        // ── RR-2 连续性 ──────────────────────────────────────────────
        g_phase = 2;
        bool active_snapshot[kCapacity] = {};
        for (uint32_t row = 0; row < kCapacity; ++row)
            active_snapshot[row] = pool.IsActive(row);

        const uint32_t first_a = pool.AcquireRun(4);

        Check(first_a != kInvalid, "RR-2 4 行区间申请成功");
        Check(first_a >= kReserved, "RR-7 发放行号不小于预留行数");
        Check(pool.GetActiveCount() == kReserved + 4, "RR-2 活跃行数为预留+4");

        bool contiguous = true;
        bool all_active = true;
        for (uint32_t i = 0; i < 4; ++i)
        {
            // 逐行核对「首行 + i」确实 Active；连续性由下面的新增行集合证明，
            // 不能再写成 `row != first_a + i` 这种同一表达式自比（恒假不成立）。
            if (!pool.IsActive(first_a + i))
                all_active = false;
        }
        Check(all_active, "RR-2 区间内全部行 Active");

        // 连续性实证：与申请前的活跃快照求差，新增活跃行必须恰好是
        // first_a .. first_a+3 这 4 行，且没有别的行被牵连。
        uint32_t added = 0;
        bool     only_run_rows = true;
        for (uint32_t row = 0; row < kCapacity; ++row)
        {
            const bool now_active  = pool.IsActive(row);
            const bool was_active  = active_snapshot[row];

            if (now_active == was_active)
                continue;

            ++added;

            if (!now_active || row < first_a || row >= first_a + 4)
                only_run_rows = false;
        }
        if (added != 4)
            contiguous = false;
        if (!only_run_rows)
            contiguous = false;
        Check(contiguous, "RR-2 新增活跃行恰为连续区间 first+i");

        const uint32_t first_b = pool.AcquireRun(2);
        Check(first_b != kInvalid, "RR-2 第二段 2 行申请成功");
        Check(pool.GetActiveCount() == kReserved + 6, "RR-2 累计活跃行数为预留+6");

        // ── RR-3 不重叠 ──────────────────────────────────────────────
        g_phase = 3;
        Check(!Overlaps(first_a, 4, first_b, 2), "RR-3 两段区间无交集");

        bool b_contiguous = true;
        for (uint32_t i = 0; i < 2; ++i)
            if (!pool.IsActive(first_b + i))
                b_contiguous = false;
        Check(b_contiguous, "RR-3 第二段各行 Active");

        // ── RR-4 复用 ────────────────────────────────────────────────
        g_phase = 4;
        Check(pool.ReleaseRun(first_b, 2), "RR-4 归还第二段");
        Check(pool.GetActiveCount() == kReserved + 4, "RR-4 归还后活跃行数为预留+4");

        const uint32_t first_c = pool.AcquireRun(2);
        Check(first_c != kInvalid, "RR-4 归还后可再申请同样大小区间");
        Check(pool.GetActiveCount() == kReserved + 6, "RR-4 再申请后活跃行数为预留+6");
        Check(first_c == first_b, "RR-4 优先复用刚归还的连续段");

        bool c_contiguous = true;
        for (uint32_t i = 0; i < 2; ++i)
            if (!pool.IsActive(first_c + i))
                c_contiguous = false;
        Check(c_contiguous, "RR-4 复用段仍保证连续");

        // ── RR-5 全有或全无 ──────────────────────────────────────────
        g_phase = 5;
        const uint32_t active_before = pool.GetActiveCount();
        const uint32_t huge = pool.AcquireRun(kCapacity);

        Check(huge == kInvalid, "RR-5 容量不足时整段拒绝");
        Check(pool.GetActiveCount() == active_before, "RR-5 拒绝后活跃行数一格不变（无半截回滚）");

        // ── RR-6 fail-closed ─────────────────────────────────────────
        g_phase = 6;
        Check(pool.AcquireRun(0) == kInvalid, "RR-6 count 0 被拒");
        Check(pool.AcquireRun(kCapacity + 1) == kInvalid, "RR-6 超过容量的 count 被拒");
        Check(!pool.ReleaseRun(kInvalid, 2), "RR-6 非法起点归还被拒");
        Check(!pool.ReleaseRun(kCapacity, 1), "RR-6 越界起点归还被拒");
        Check(pool.GetActiveCount() == active_before, "RR-6 拒绝操作不改变活跃行数");

        // ── RR-9 原子归还：区间含非活跃行时整段拒绝 ─────────────────
        g_phase = 8;
        const uint32_t before_atomic = pool.GetActiveCount();

        Check(pool.Release(first_a + 1), "RR-9 前提：单行归还成功");
        Check(pool.GetActiveCount() == before_atomic - 1, "RR-9 前提：活跃数减少 1");

        const uint32_t before_reject = pool.GetActiveCount();
        Check(!pool.ReleaseRun(first_a, 4),
              "RR-9 区间含非活跃行必须整段拒绝");
        Check(pool.GetActiveCount() == before_reject,
              "RR-9 拒绝时不得部分释放（活跃数一格不变）");
        Check(pool.IsActive(first_a) && pool.IsActive(first_a + 2) && pool.IsActive(first_a + 3),
              "RR-9 拒绝后同区间其他行必须仍然 Active");

        // ── RR-10 预留行不可归还、不会被发放 ─────────────────────────
        g_phase = 9;
        for (uint32_t row = 0; row < kReserved; ++row)
        {
            Check(!pool.Release(row), "RR-10 预留行归还被拒");
            Check(pool.IsActive(row), "RR-10 预留行仍保持占用");
        }
        Check(!pool.ReleaseRun(0, kReserved), "RR-10 预留区间批量归还被拒");

        bool never_hands_out_reserved = true;
        for (uint32_t attempt = 0; attempt < 8; ++attempt)
        {
            const uint32_t row = pool.AcquireRun(1);

            if (row == kInvalid)
                continue;
            if (row < kReserved)
                never_hands_out_reserved = false;
        }
        Check(never_hands_out_reserved, "RR-10 后续发放绝不包括预留行");

        // ── RR-8 重置 ────────────────────────────────────────────────
        g_phase = 10;
        pool.Reset();
        Check(!pool.IsReady(), "RR-8 Reset 后回到未创建状态");
        Check(pool.AcquireRun(1) == kInvalid, "RR-8 未创建时申请被拒");
    }
}//namespace

int main(int, char **)
{
    Fixture fixture;

    if (!fixture.Setup())
    {
        GLogError(u8"TestRowRangeAllocationGPU: 无法创建真实设备（本机 GPU 不可用）");
        fixture.Teardown();
        return 9;
    }

    Run(fixture);

    fixture.Teardown();

    if (g_failed == 0)
    {
        GLogInfo(u8"TestRowRangeAllocationGPU 全部通过：%d 项断言（真实设备）", g_passed);
        return 0;
    }

    GLogError(u8"TestRowRangeAllocationGPU 失败 %d 项（通过 %d 项），首个失败阶段 %d",
              g_failed, g_passed, g_first_fail);
    return g_first_fail;
}

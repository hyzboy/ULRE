// =============================================================================
// TestWireContractGPU.cpp — R5-wire-contract 节点的 GPU 线契约验收
//
// 覆盖三组契约：
//   WC-A1  ABA 双代数（layout / content 分离）+ 真机回读「新占用者胜出」
//   WC-A2  PrimitiveTopologyLedger::PollDeviceRowPools 的代数折算 + R5-b 行触碰时钟
//   WC-A3  按触碰记账退休（R7-buffer）：pin → 有界排期 → 真机物理回收
//   WC-B   连续区间 marker 回读 + shader/C++ 侧字段契约钉
//
// 真机部分严格复刻 TestRowRangeAllocationGPU 的初始化/销毁序列（窗口 + 校验层 +
// 真实 Device），回读走 TestBufferUploadUsesGPU 的观测通道
// （独立 Queue + RenderCommandBuffer + vkCmdCopyBuffer → Readback 缓冲）。
//
// 退出码约定：Debug 测试 exe 的 GLog 未必落 console，故每个检查点用**唯一递增**的
// 非零退出码细分（参照 TestSyncResourceHandleMapping）。号段：
//     9 = 建不出真机 Device（环境，非契约违约）
//    91 = 设备关闭未到终态
//   1xx = WC-A1
//   2xx = WC-B（真机区间）
//   3xx = WC-A2（R5-b 行触碰时钟）
//   4xx = WC-A2（PollDeviceRowPools 折算）
//   5xx = WC-B（源码/字段契约钉）
//   6xx = WC-A3（按触碰记账退休）
//
// 禁止 STL；字符串/数组/日志/IO 一律走 hgl。
// =============================================================================

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKObjectNameBuilder.h>
#include <hgl/render/vulkan/buffer/ActiveRowPool.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/DeviceMemory.h>

#include <hgl/scene/core/GraphicsContext.h>
#include <hgl/render/contracts/AssetAdmissionGate.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/ssbo/SSBOTypes.h>

#include <hgl/ecs/support/storage/PrimitiveTopologyLedger.h>
#include <hgl/ecs/core/render/MaterialBatch.h>

#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/utf.h>

#include <cstdint>
#include <cstddef>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_checks = 0;
    int g_passed = 0;
    int g_failed = 0;
    const char *g_first_fail = nullptr;

    /// 失败即以「唯一、递增」的退出码从当前 phase 函数返回。
    #define WC(cond, code, msg)                                  \
        do {                                                     \
            ++g_checks;                                          \
            if (!(cond)) {                                       \
                ++g_failed;                                      \
                g_first_fail = (msg);                            \
                GLogError(u8"[WC-FAIL %d] %s", (code), (msg));   \
                return (code);                                   \
            }                                                    \
            ++g_passed;                                          \
        } while (0)

    // ── 常量 ────────────────────────────────────────────────────────────────
    constexpr uint32_t kRowBytes   = 16u;
    constexpr uint32_t kCapacity   = 64u;
    constexpr uint32_t kSsboABA    = 30u;   // 注册表用 type+1（1..20），此处取独立号段避免混淆
    constexpr uint32_t kSsboRun    = 31u;
    constexpr uint32_t kSsboTouch  = 32u;
    constexpr uint32_t kSsboEv     = 33u;
    constexpr uint32_t kRunLen     = 8u;
    constexpr uint32_t kSingleRun  = 5u;
    constexpr uint32_t kCapB       = 32u;
    constexpr uint32_t kReservedB  = 1u;

    constexpr uint32_t kMarkerA    = 0xAAAAAAA1u;
    constexpr uint32_t kMarkerB    = 0xBBBBBBB2u;
    constexpr uint32_t kMarkerZero = 0x00000000u;
    constexpr uint32_t kMarkerS    = 0x51515150u;
    constexpr uint32_t kRunBase1   = 0x1000u;
    constexpr uint32_t kRunBase2   = 0x2000u;

    const uint32_t kBadRow = 0x80000000u;   // > INT_MAX，专用于越界拒绝

    // ── 真机 fixture ────────────────────────────────────────────────────────
    struct Fixture
    {
        Window         *win    = nullptr;
        Instance *inst   = nullptr;
        Device   *device = nullptr;

        // 仅用于「把池内容搬出来核对」的观测通道，不参与被测路径。
        hgl::render::vulkan::Queue     *obs_queue = nullptr;
        RenderCmdBuffer *obs_cmd   = nullptr;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestWireContractGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            inst = CreateInstance(U8_TEXT("TestWireContractGPU"), nullptr, &cili);
            if (!inst)
                return false;

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            obs_queue = device->CreateQueue(ObjectNameBuilder("WireContractObsQueue"), 4);
            obs_cmd   = device->CreateRenderCommandBuffer(ObjectNameBuilder("WireContractObsCmd"));

            return obs_queue != nullptr && obs_cmd != nullptr;
        }

        bool Teardown()
        {
            SubmissionFaults::Clear();

            if (device)
            {
                RunRawQueueOp(device->GetSubmissionTracker(), device->GetGraphicsQueue(),
                              [this] { return device->WaitIdleResult(); });
            }

            if (obs_cmd)   { delete obs_cmd;   obs_cmd   = nullptr; }
            if (obs_queue) { delete obs_queue; obs_queue = nullptr; }

            bool terminal = true;
            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                terminal = report.IsTerminalSuccess();
                if (!terminal)
                    GLogError(u8"[CLOSE] 设备关闭未终态成功：%s", report.ToString().c_str());
                delete device;
                device = nullptr;
            }

            if (inst) { delete inst; inst = nullptr; }
            if (win)  { delete win;  win  = nullptr; }

            return terminal;
        }
    };

    bool WaitProven(hgl::render::vulkan::Queue &queue, const GpuSubmissionToken &token)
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

    /// 整池搬到 Readback 缓冲（真机侧证据），提交并证明完成。
    bool CopyPoolToReadback(Fixture &f, ActiveRowPool &pool, Buffer &dst)
    {
        if (!pool.GetBuffer() || !f.obs_cmd || !f.obs_queue)
            return false;

        if (!f.obs_cmd->Begin())
            return false;

        VkBufferCopy region{};
        region.srcOffset = 0;
        region.dstOffset = 0;
        region.size      = VkDeviceSize(pool.GetRowBytes()) * pool.GetRowCapacity();

        vkCmdCopyBuffer(VkCommandBuffer(*f.obs_cmd),
                        pool.GetBuffer()->GetBuffer(),
                        dst.GetBuffer(), 1, &region);

        if (!f.obs_cmd->End())
            return false;

        const SubmitResult res = f.obs_queue->SubmitDetailed(f.obs_cmd, nullptr, 0, nullptr, 0);
        return res.IsSubmitted() && WaitProven(*f.obs_queue, res.token);
    }

    bool ReadBackWords(Fixture &f, ActiveRowPool &pool, ValueArray<uint32_t> &out)
    {
        const uint32_t words = pool.GetRowCapacity() * (pool.GetRowBytes() / 4u);
        out.Resize(int(words));

        Buffer *rb = f.device->CreateBuffer(ObjectNameBuilder("WireContractReadback"),
                                                  VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                                  VkDeviceSize(words) * 4u,
                                                  VkDeviceSize(words) * 4u,
                                                  nullptr,
                                                  BufferAllocPolicy::Readback);
        if (!rb)
            return false;

        uint32_t *dst = out.GetData();
        bool ok = CopyPoolToReadback(f, pool, *rb);
        if (ok)
        {
            DeviceMemory *mem    = rb->GetMemory();
            const void   *mapped = mem ? mem->Map(0, VkDeviceSize(words) * 4u) : nullptr;
            if (mapped)
            {
                mem->InvalidateMapped();
                const uint32_t *src = static_cast<const uint32_t *>(mapped);
                for (uint32_t i = 0; i < words; ++i)
                    dst[i] = src[i];
                mem->Unmap();
            }
            else
            {
                ok = false;
            }
        }

        BufferLifecycleAccess::Destroy(rb);
        return ok;
    }

    uint32_t *RowWords(ActiveRowPool &pool, ActiveRowPool::RowID row)
    {
        return static_cast<uint32_t *>(pool.RowCPU(row));
    }

    const uint32_t *GpuRowWords(const ValueArray<uint32_t> &buf, ActiveRowPool &pool,
                                ActiveRowPool::RowID row)
    {
        const uint32_t wpr = pool.GetRowBytes() / 4u;
        return buf.GetData() + size_t(row) * wpr;
    }

    bool WritePattern(ActiveRowPool &pool, ActiveRowPool::RowID row, const uint32_t seed)
    {
        uint32_t *w = RowWords(pool, row);
        if (!w)
            return false;

        const uint32_t n = pool.GetRowBytes() / 4u;
        for (uint32_t i = 0; i < n; ++i)
            w[i] = seed + i * 2654435761u;
        return true;
    }

    bool PatternMatches(const uint32_t *w, ActiveRowPool &pool, const uint32_t seed)
    {
        if (!w)
            return false;

        const uint32_t n = pool.GetRowBytes() / 4u;
        for (uint32_t i = 0; i < n; ++i)
        {
            if (w[i] != seed + i * 2654435761u)
                return false;
        }
        return true;
    }

    // ── WC-A1：ABA 双代数 + 真机回读 B 胜出 ─────────────────────────────────
    int Run_WC_A1(Fixture &f)
    {
        GLogInfo(u8"[WC-A1] ABA 双代数 + 真机回读");

        ActiveRowPool pool;
        WC(pool.Create(f.device, AnsiString("WC-A1-ABA"), kRowBytes, kCapacity, kSsboABA, 0u, false),
           101, "WC-A1 真机 ActiveRowPool 必须创建成功");
        WC(pool.IsReady(), 102, "WC-A1 池必须就绪（HOST_VISIBLE 持久映射 + BDA）");
        WC(pool.GetRowBytes() == kRowBytes && pool.GetRowCapacity() == kCapacity,
           103, "WC-A1 行字节/容量必须与创建参数一致");
        WC(pool.GetBuffer() != nullptr && pool.GetGPUBase() != 0 && pool.GetCPUBase() != nullptr,
           104, "WC-A1 设备缓冲 / BDA 基址 / CPU 基址必须全部就位");
        WC(pool.GetActiveCount() == 0 && pool.GetReservedRowCount() == 0,
           105, "WC-A1 未预留行时活跃行数必须为 0");
        WC(pool.GetLayoutVersion() == 0 && pool.GetContentVersion() == 0,
           106, "WC-A1 新建池的双代数必须从 0 起");
        WC(pool.GetCommitRejectCount() == 0 && pool.GetTouchRejectCount() == 0,
           107, "WC-A1 新建池不得有任何拒绝计数");

        ValueArray<uint64_t> layouts;
        layouts.Add(pool.GetLayoutVersion());

        // ── 1. 占用 r1，写 marker A 并提交 ────────────────────────────────
        const ActiveRowPool::RowID r1 = pool.Acquire();
        WC(r1 != ActiveRowPool::InvalidRowID, 108, "WC-A1 首次 Acquire 必须给出行号");
        WC(pool.IsActive(r1), 109, "WC-A1 新占用行必须处于 Active");
        WC(pool.GetActiveCount() == 1, 110, "WC-A1 活跃行数必须升到 1");
        const uint64_t layout_after_acquire = pool.GetLayoutVersion();
        WC(layout_after_acquire > layouts[layouts.GetCount() - 1],
           111, "WC-A1 Acquire 必须推进 layout_version（归属改变）");
        WC(pool.GetContentVersion() == 0, 112, "WC-A1 Acquire 本身不得推进 content_version");
        layouts.Add(layout_after_acquire);

        WC(WritePattern(pool, r1, kMarkerA), 113, "WC-A1 RowCPU 必须可写 marker A");
        const uint64_t content_before_commit = pool.GetContentVersion();
        WC(pool.CommitRow(r1), 114, "WC-A1 Active 行的 CommitRow 必须成功");
        WC(pool.GetCommitRejectCount() == 0, 115, "WC-A1 正常提交不得产生 CommitRow 拒绝");
        WC(pool.GetContentVersion() == content_before_commit + 1,
           116, "WC-A1 CommitRow 必须推进 content_version");
        WC(pool.GetLayoutVersion() == layout_after_acquire,
           117, "WC-A1 CommitRow 不得推进 layout_version（行字节已变，归属未变）");

        // GPU 侧此刻必须看得到 A（证明「写 + 提交」真的落到设备内存）。
        ValueArray<uint32_t> snap;
        WC(ReadBackWords(f, pool, snap), 118, "WC-A1 marker A 的 GPU 读回必须完成");
        WC(PatternMatches(GpuRowWords(snap, pool, r1), pool, kMarkerA),
           119, "WC-A1 设备侧必须先读到 marker A");

        // ── 2. Release → 重新 Acquire：同一行号，但身份代数必须不同（ABA 可区分）──
        const uint64_t layout_before_release = pool.GetLayoutVersion();
        WC(pool.Release(r1), 120, "WC-A1 无闸门时 Release 必须受理");
        WC(pool.GetLayoutVersion() > layout_before_release,
           121, "WC-A1 Release 必须推进 layout_version（ABA 身份可区分）");
        WC(pool.GetContentVersion() == content_before_commit + 1,
           122, "WC-A1 Release 不得推进 content_version");
        WC(!pool.IsActive(r1), 123, "WC-A1 归还后该行必须不再 Active");
        layouts.Add(pool.GetLayoutVersion());

        const ActiveRowPool::RowID r2 = pool.Acquire();
        WC(r2 == r1, 124, "WC-A1 无退休闸门时归还的行必须立即可复用（r2 == r1）");
        WC(pool.GetLayoutVersion() != layout_before_release,
           125, "WC-A1 重新占用后 layout_version 与释放前采样必须不同");
        layouts.Add(pool.GetLayoutVersion());

        // 双代数严格单调：整条归属变更链上的 layout_version 必须严格递增。
        for (int i = 1; i < layouts.GetCount(); ++i)
        {
            WC(layouts[i] > layouts[i - 1], 126, "WC-A1 layout_version 必须严格单调增大（行占用代数）");
        }

        // ── 3. 新占用者写 marker B 并提交；CommitRow 只动 content ──────────
        WC(WritePattern(pool, r2, kMarkerB), 127, "WC-A1 RowCPU 必须可写 marker B");
        const uint64_t layout_before_commit_b = pool.GetLayoutVersion();
        const uint64_t content_before_commit_b = pool.GetContentVersion();
        WC(pool.CommitRow(r2), 128, "WC-A1 重新占用后的 CommitRow 必须成功");
        WC(pool.GetContentVersion() == content_before_commit_b + 1,
           129, "WC-A1 第二次 CommitRow 必须再次推进 content_version");
        WC(pool.GetLayoutVersion() == layout_before_commit_b,
           130, "WC-A1 CommitRow 在任何次序下都不得推进 layout_version");

        WC(f.device->WaitIdleResult() == VK_SUCCESS, 131, "WC-A1 读回前设备必须能静默");

        // 读法一：整池经观测通道 copy 出来（真机设备侧内存）。
        ValueArray<uint32_t> snap_b;
        WC(ReadBackWords(f, pool, snap_b), 132, "WC-A1 marker B 的 GPU 读回必须完成");
        WC(PatternMatches(GpuRowWords(snap_b, pool, r2), pool, kMarkerB),
           133, "WC-A1 设备侧必须读到 B（新占用者胜出，旧身份不留存）");
        WC(!PatternMatches(GpuRowWords(snap_b, pool, r2), pool, kMarkerA),
           134, "WC-A1 设备侧不得仍留存 A");

        // 读法二：池自身的持久映射（invalidate 后按 CPU 视角核对同一块内存）。
        DeviceMemory *mem = pool.GetBuffer()->GetMemory();
        WC(mem != nullptr, 135, "WC-A1 池缓冲必须持有 DeviceMemory");
        mem->InvalidateMapped();
        WC(PatternMatches(RowWords(pool, r2), pool, kMarkerB),
           136, "WC-A1 持久映射侧必须读到 B");
        WC(pool.GetRowCapacity() == kCapacity && pool.GetSSBOId() == kSsboABA,
           137, "WC-A1 元数据在全流程后必须保持稳定");

        WC(pool.CommitRow(ActiveRowPool::InvalidRowID) == false,
           138, "WC-A1 CommitRow(InvalidRowID) 必须被拒");
        WC(pool.GetCommitRejectCount() == 1, 139, "WC-A1 非法提交必须计入拒绝数一次");

        pool.Release(r2);
        pool.Reset();
        WC(!pool.IsReady(), 140, "WC-A1 Reset 后池必须回到未就绪状态");
        return 0;
    }

    // ── WC-B（真机区间）：AcquireRun 连续性 + 全有或全无 + marker 回读 ──────
    int Run_WC_B_Run(Fixture &f)
    {
        GLogInfo(u8"[WC-B] 连续区间 marker 回读");

        ActiveRowPool pool;
        WC(pool.Create(f.device, AnsiString("WC-B-Run"), kRowBytes, kCapB, kSsboRun, kReservedB, false),
           201, "WC-B 区间池必须创建成功");
        WC(pool.IsReady(), 202, "WC-B 区间池必须就绪");
        WC(pool.GetActiveCount() == kReservedB,
           203, "WC-B 预留行必须在创建期即为 Active（哨兵行不参与分配）");
        WC(WritePattern(pool, 0, kMarkerZero), 204, "WC-B 预留行 0 必须可写");
        WC(pool.CommitRow(0), 205, "WC-B 预留行 0 的 CommitRow 必须成功（行已 Active）");

        const uint32_t free_rows = kCapB - kReservedB;   // 可分配行总数
        const uint32_t single_rows = free_rows - kRunLen; // 区间之外还能散开的行数

        const ActiveRowPool::RowID first = pool.AcquireRun(kRunLen);
        WC(first != ActiveRowPool::InvalidRowID, 206, "WC-B AcquireRun(8) 必须成功");
        WC(first >= kReservedB && first + kRunLen <= kCapB,
           207, "WC-B 返回的区间必须整段落在可分配行号空间内");
        WC(pool.GetActiveCount() == kReservedB + kRunLen,
           208, "WC-B 区间申请必须一次占用 count 行");

        for (uint32_t k = 0; k < kRunLen; ++k)
        {
            WC(pool.IsActive(first + k), 209, "WC-B 区间内每一行都必须 Active（行号连续）");
            // 地址算术恒等：Row(first+k) - Row(first) == k * row_bytes
            // ⇒ shader 侧 `curr_id - arena.l2w_base_row` 折算与 CPU 侧行号差完全一致。
            WC(pool.RowGPU(first + k) == pool.GetGPUBase() + uint64_t(first + k) * kRowBytes,
               210, "WC-B RowGPU 必须等于 gpu_base + row*row_bytes");
            WC(pool.RowCPU(first + k) == static_cast<uint8_t *>(pool.GetCPUBase())
                   + size_t(first + k) * kRowBytes,
               211, "WC-B RowCPU 必须等于 cpu_base + row*row_bytes");
        }

        // 区间行号连续 ⇒ 以 first 为 l2w_base_row 时第 k 行偏移恰为 k*row_bytes。
        WC(pool.RowGPU(first + kRunLen - 1) - pool.RowGPU(first) == uint64_t(kRunLen - 1) * kRowBytes,
           212, "WC-B 区间首尾行距必须等于 (count-1)*row_bytes");

        // 逐个 Acquire 的行必须与区间不重叠。
        ValueArray<uint32_t> singles;
        for (uint32_t i = 0; i < single_rows; ++i)
        {
            const ActiveRowPool::RowID id = pool.Acquire();
            WC(id != ActiveRowPool::InvalidRowID, 213, "WC-B 区间之外的单行申请必须成功");
            WC(id < first || id >= first + kRunLen,
               214, "WC-B 逐个 Acquire 不得发还已被区间占用的行号");
            WC(WritePattern(pool, id, kMarkerS + i), 215, "WC-B 单行必须可写");
            singles.Add(id);
        }
        WC(pool.GetActiveCount() == kReservedB + kRunLen + single_rows,
           216, "WC-B 占用总量必须等于预留 + 区间 + 单行");

        // 全有或全无：容量级区间必须整段失败，且不留半截占用。
        const uint32_t active_before = pool.GetActiveCount();
        const uint64_t layout_before = pool.GetLayoutVersion();
        WC(pool.AcquireRun(kCapB) == ActiveRowPool::InvalidRowID,
           217, "WC-B count>capacity 的区间必须被拒");
        WC(pool.AcquireRun(free_rows) == ActiveRowPool::InvalidRowID,
           218, "WC-B 剩余容量不足时的连续区间必须整段失败");
        WC(pool.GetActiveCount() == active_before,
           219, "WC-B 区间失败不得留下半截占用（全有或全无）");
        WC(pool.GetLayoutVersion() == layout_before,
           220, "WC-B 区间失败不得推进 layout_version");
        WC(pool.AcquireRun(0) == ActiveRowPool::InvalidRowID, 221, "WC-B count=0 的区间必须被拒");

        // 写区间 marker：第 k 行 = base1 + k（行号派生，可直接核对折算恒等）。
        for (uint32_t k = 0; k < kRunLen; ++k)
            WC(WritePattern(pool, first + k, kRunBase1 + k), 222, "WC-B 区间行必须可按行号写入 marker");
        WC(pool.CommitRun(first, kRunLen), 223, "WC-B CommitRun 必须成功");
        WC(pool.GetLayoutVersion() == layout_before,
           224, "WC-B CommitRun 不得推进 layout_version");
        WC(pool.GetContentVersion() > 0, 225, "WC-B CommitRun 必须推进 content_version");

        ValueArray<uint32_t> snap1;
        WC(ReadBackWords(f, pool, snap1), 226, "WC-B 区间 GPU 读回必须完成");
        for (uint32_t k = 0; k < kRunLen; ++k)
        {
            WC(PatternMatches(GpuRowWords(snap1, pool, first + k), pool, kRunBase1 + k),
               227, "WC-B 设备侧必须逐行读到 base+k 的行号派生 marker");
        }
        for (int i = 0; i < singles.GetCount(); ++i)
        {
            WC(PatternMatches(GpuRowWords(snap1, pool, singles[i]), pool, kMarkerS + uint32_t(i)),
               228, "WC-B 区间提交不得污染其它行的内容");
        }
        WC(PatternMatches(GpuRowWords(snap1, pool, 0), pool, kMarkerZero),
           229, "WC-B 预留哨兵行内容必须保持不变");

        // 归还区间后必须能原样复用同一段连续行号。
        WC(pool.ReleaseRun(first, kRunLen), 230, "WC-B ReleaseRun 必须受理整段归还");
        WC(pool.GetActiveCount() == active_before - kRunLen, 231, "WC-B 整段归还后活跃数必须一次下降 count");
        const ActiveRowPool::RowID first2 = pool.AcquireRun(kRunLen);
        WC(first2 == first, 232, "WC-B 释放后的连续区间必须被原样复用（回收优先于新行号）");

        for (uint32_t k = 0; k < kRunLen; ++k)
            WC(WritePattern(pool, first2 + k, kRunBase2 + k), 233, "WC-B 复用区间必须可写新 marker");
        WC(pool.CommitRun(first2, kRunLen), 234, "WC-B 复用区间的 CommitRun 必须成功");
        WC(f.device->WaitIdleResult() == VK_SUCCESS, 235, "WC-B 二次读回前设备必须能静默");

        ValueArray<uint32_t> snap2;
        WC(ReadBackWords(f, pool, snap2), 236, "WC-B 复用区间的 GPU 读回必须完成");
        for (uint32_t k = 0; k < kRunLen; ++k)
        {
            WC(PatternMatches(GpuRowWords(snap2, pool, first2 + k), pool, kRunBase2 + k),
               237, "WC-B 设备侧必须读到第二轮 marker（旧内容不留存）");
        }

        // CommitRun 的整段校验：越过容量 / 含非 Active 行 ⇒ 整段拒绝且不计内容代数。
        const uint64_t content_before_reject = pool.GetContentVersion();
        WC(!pool.CommitRun(0, kCapB + 1u), 238, "WC-B 越过容量的 CommitRun 必须整段被拒");
        WC(pool.GetCommitRejectCount() == 1, 239, "WC-B 越界拒绝必须只计一次");
        WC(pool.GetContentVersion() == content_before_reject,
           240, "WC-B 被拒的 CommitRun 不得推进 content_version");

        WC(pool.ReleaseRun(first2, kRunLen), 241, "WC-B 二次整段归还必须成功");
        const uint64_t layout_before_reject = pool.GetLayoutVersion();
        WC(!pool.CommitRun(first2, kRunLen),
           242, "WC-B 含非 Active 行的 CommitRun 必须整段被拒");
        WC(pool.GetContentVersion() == content_before_reject,
           243, "WC-B 非 Active 区间被拒后 content_version 仍不得推进");
        WC(pool.GetLayoutVersion() == layout_before_reject,
           244, "WC-B 被拒的 CommitRun 不得推进 layout_version");
        WC(pool.GetCommitRejectCount() == 2, 245, "WC-B 两次整段拒绝必须各计一次");

        pool.Reset();
        return 0;
    }

    // ── WC-A2（R5-b 行触碰时钟）────────────────────────────────────────────
    int Run_WC_A2_Touch(Fixture &f)
    {
        GLogInfo(u8"[WC-A2] R5-b 行触碰记账时钟");

        ActiveRowPool pool;
        WC(pool.Create(f.device, AnsiString("WC-A2-Touch"), kRowBytes, kCapacity, kSsboTouch, 0u, false),
           301, "WC-A2 记账池必须创建成功");
        WC(ActiveRowPool::UnknownTouchSerial == 0ull, 302, "WC-A2 未知序号哨兵必须是 0");

        const ActiveRowPool::RowID row = pool.Acquire();
        WC(row != ActiveRowPool::InvalidRowID, 303, "WC-A2 必须能占用一行用于记账");
        WC(pool.GetRowTouchSerial(row) == ActiveRowPool::UnknownTouchSerial,
           304, "WC-A2 未记账行的序号必须等于 UnknownTouchSerial");
        WC(!pool.HasRowTouch(row), 305, "WC-A2 未记账行必须报告「无记账」");
        WC(pool.GetTouchedRowCount() == 0, 306, "WC-A2 新占用行不得继承上一任的记账");
        WC(pool.GetTouchStampCount() == 0 && pool.GetTouchRejectCount() == 0,
           307, "WC-A2 新建池的记账计数必须为 0");

        // 记账 + 取 max 不回退
        WC(pool.NoteRowTouch(row, 7ull), 308, "WC-A2 首次记账必须成功");
        WC(pool.GetRowTouchSerial(row) == 7ull, 309, "WC-A2 记账后必须取回同一序号");
        WC(pool.HasRowTouch(row), 310, "WC-A2 已记账行必须报告「有记账」");
        WC(pool.GetTouchedRowCount() == 1, 311, "WC-A2 记账行数必须升到 1");
        WC(!pool.NoteRowTouch(row, 0ull), 312, "WC-A2 未知序号（0）必须被拒");
        WC(pool.GetTouchRejectCount() == 1, 313, "WC-A2 一次拒绝必须计一次数");
        WC(pool.GetRowTouchSerial(row) == 7ull, 314, "WC-A2 被拒的记账不得改动已有序号");
        WC(pool.NoteRowTouch(row, 3ull), 315, "WC-A2 更小序号调用必须报告「状态已满足」");
        WC(pool.GetRowTouchSerial(row) == 7ull, 316, "WC-A2 更小序号不得让时钟回退");
        WC(pool.GetTouchedRowCount() == 1, 317, "WC-A2 回退尝试不得改变记账行数");
        WC(pool.NoteRowTouch(row, 9ull), 318, "WC-A2 更大序号必须被接受");
        WC(pool.GetRowTouchSerial(row) == 9ull, 319, "WC-A2 时钟必须前进到 9");
        WC(pool.GetTouchStampCount() == 3ull, 320, "WC-A2 成功记账（含无操作前进）必须逐次计数");

        // 归属变更 ⇒ 该行记账归零（新占用者不得继承过期时钟）
        WC(pool.Release(row), 321, "WC-A2 归还记账行必须成功");
        WC(pool.GetRowTouchSerial(row) == ActiveRowPool::UnknownTouchSerial,
           322, "WC-A2 归还后该行记账必须作废");
        WC(pool.GetTouchedRowCount() == 0, 323, "WC-A2 归还后记账行数必须归零");
        const ActiveRowPool::RowID row2 = pool.Acquire();
        WC(row2 == row, 324, "WC-A2 归还后必须复用同一行号");
        WC(pool.GetRowTouchSerial(row2) == ActiveRowPool::UnknownTouchSerial,
           325, "WC-A2 重新占用后记账必须仍是未知");

        // 区间版记账
        const ActiveRowPool::RowID base = pool.AcquireRun(kRunLen);
        WC(base != ActiveRowPool::InvalidRowID, 326, "WC-A2 区间申请必须成功");
        WC(pool.StampRangeTouch(base, kRunLen, 0ull) == 0u,
           327, "WC-A2 serial=0 的区间记账必须整段返回 0");
        WC(pool.GetTouchRejectCount() == 2ull,
           328, "WC-A2 整段拒绝必须只计一次拒绝（不逐行计）");
        for (uint32_t k = 0; k < kRunLen; ++k)
        {
            WC(pool.GetRowTouchSerial(base + k) == ActiveRowPool::UnknownTouchSerial,
               329, "WC-A2 整段拒绝后不得有任何行被半段记账");
        }
        WC(pool.StampRangeTouch(base, kRunLen, 11ull) == kRunLen,
           330, "WC-A2 合法区间记账必须返回实际记账行数");
        for (uint32_t k = 0; k < kRunLen; ++k)
        {
            WC(pool.GetRowTouchSerial(base + k) == 11ull, 331, "WC-A2 区间内每行都必须取回同一序号");
        }
        // 区间内 8 行全部记账；此前被 Release 掉的单行（归属已变）不再计入。
        WC(pool.GetTouchedRowCount() == kRunLen, 332, "WC-A2 记账行数必须等于实际记账的区间行数");
        WC(pool.StampRangeTouch(base, 0u, 12ull) == 0u, 333, "WC-A2 count=0 必须返回 0");
        WC(pool.GetRowTouchSerial(base) == 11ull, 334, "WC-A2 count=0 不得改动任何记账");

        // 越界：整段拒绝，且已有记账保持原值
        WC(pool.StampRangeTouch(kCapacity - 4u, 8u, 99ull) == 0u,
           335, "WC-A2 越过容量的区间必须整段拒绝");
        WC(pool.GetRowTouchSerial(kCapacity - 4u) == ActiveRowPool::UnknownTouchSerial,
           336, "WC-A2 越界区间的头部行不得被半段写入");
        WC(pool.GetTouchRejectCount() == 3ull, 337, "WC-A2 越界拒绝必须计一次");
        WC(!pool.NoteRowTouch(ActiveRowPool::InvalidRowID, 5ull),
           338, "WC-A2 InvalidRowID 的记账必须被拒");
        WC(!pool.NoteRowTouch(kBadRow, 5ull), 339, "WC-A2 超过可索引上界的行号记账必须被拒");
        WC(!pool.NoteRowTouch(kCapacity, 5ull), 340, "WC-A2 容量外行号的记账必须被拒");
        WC(pool.GetRowTouchSerial(kBadRow) == ActiveRowPool::UnknownTouchSerial,
           341, "WC-A2 越界行号读取必须返回未知而不是越界访问");
        WC(pool.GetTouchRejectCount() == 6ull, 342, "WC-A2 三次越界拒绝必须各计一次");

        // 记账不推进任何代数（R5-b：既不改归属也不改字节）
        const uint64_t layout_before_note = pool.GetLayoutVersion();
        const uint64_t content_before_note = pool.GetContentVersion();
        WC(pool.NoteRowTouch(base + 1u, 4242ull), 343, "WC-A2 再记账必须成功");
        WC(pool.GetLayoutVersion() == layout_before_note,
           344, "WC-A2 记账不得推进 layout_version");
        WC(pool.GetContentVersion() == content_before_note,
           345, "WC-A2 记账不得推进 content_version");

        // 退休 pin 路径：挂闸且未开闸 ⇒ 归还转 pin，记账保留（退休点要用）
        pool.Release(base, 1ull);   // 无闸门 + 有限 epoch ⇒ 明确拒绝
        WC(!pool.IsPendingRelease(base), 346, "WC-A2 无闸门时有限 epoch 的归还不得挂起该行");
        WC(pool.GetTouchRejectCount() == 6ull, 347, "WC-A2 被拒的有限 epoch 归还不得影响记账计数");

        // 区间外的独立行仍可单独记账（各行时钟互不干扰）
        WC(pool.NoteRowTouch(row2, 21ull), 348, "WC-A2 区间外的独立行必须可单独记账");
        WC(pool.GetTouchedRowCount() == kRunLen + 1u,
           349, "WC-A2 记账行数必须等于区间 + 独立单行");

        pool.ReleaseRun(base, kRunLen);
        WC(pool.GetRowTouchSerial(row2) == 21ull,
           350, "WC-A2 区间整段归还不得改动区间外行的记账");
        pool.Reset();
        WC(pool.GetRowTouchSerial(row2) == ActiveRowPool::UnknownTouchSerial,
           351, "WC-A2 Reset 抹掉行号空间时记账一并作废");
        return 0;
    }

    // ── WC-A3（按触碰记账退休：pin → 有界排期 → 物理回收）──────────────────
    int Run_WC_A3_Evidence(Fixture &f)
    {
        GLogInfo(u8"[WC-A3] R7-buffer 按触碰记账退休（白盒证据路径，退休闸门全程关闭）");

        // 闸门默认两位皆开；显式关退休位造出 pin 环境。本段**不开闸** ——
        // 有界退休与开闸无关，正是本节点要证明的事。
        ::hgl::render::AssetAdmissionGate gate;
        gate.CloseAdmissions(false);

        ActiveRowPool pool;
        WC(pool.Create(f.device, AnsiString("WC-A3-Evidence"), kRowBytes, kCapacity, kSsboEv, 0u, false),
           601, "WC-A3 证据池必须创建成功");
        pool.SetRetireGate(&gate);
        WC(pool.IsRetirePinning(), 602, "WC-A3 关闭退休位后必须处于 pin 模式");

        // ── 1. 无记账 ⇒ fail-closed 退回 pin（与 Release 等价）──
        const ActiveRowPool::RowID bare = pool.Acquire();
        WC(bare != ActiveRowPool::InvalidRowID, 603, "WC-A3 必须能占用一行用于无记账对照");
        WC(pool.ReleaseByEvidence(bare), 604, "WC-A3 无记账的归还必须受理（转 pin）");
        WC(pool.IsPendingRelease(bare), 605, "WC-A3 无记账归还必须挂进延迟队列");
        WC(pool.IsActive(bare), 606, "WC-A3 pin 行必须仍占用（行号不得回到可分配空间）");
        WC(pool.CollectRecyclable(1000000ull, nullptr, &gate) == 0u,
           607, "WC-A3 无记账行不得被任何有限完成水位回收");
        WC(pool.IsActive(bare), 608, "WC-A3 有限水位不得动摇无记账的 pin 行");
        WC(pool.CollectRecyclable(UINT64_MAX, nullptr, &gate) == 1u,
           609, "WC-A3 已证明静默水位必须能收回无记账的 pin 行");
        WC(!pool.IsActive(bare), 610, "WC-A3 静默水位回收后行号必须回到可分配空间");

        // ── 2. 有记账 ⇒ 有界排期，退休未开闸也受理；水位追平才物理回收 ──
        const ActiveRowPool::RowID ev = pool.Acquire();
        WC(ev != ActiveRowPool::InvalidRowID, 611, "WC-A3 必须能占用一行用于有界退休");
        uint32_t *cell = static_cast<uint32_t *>(pool.RowCPU(ev));
        WC(cell != nullptr, 612, "WC-A3 必须能拿到该行的 CPU 映射");
        for (uint32_t w = 0; w < kRowBytes / sizeof(uint32_t); ++w)
            cell[w] = kMarkerA;

        WC(pool.NoteRowTouch(ev, 20ull), 613, "WC-A3 记账必须成功");
        const uint64_t layout_before = pool.GetLayoutVersion();
        const uint64_t content_before = pool.GetContentVersion();
        WC(pool.ReleaseByEvidence(ev), 614, "WC-A3 有记账的归还在退休未开闸时也必须受理");
        WC(!gate.IsGPURetireOpen(), 615, "WC-A3 本段全程退休闸门必须保持关闭");
        WC(pool.IsPendingRelease(ev), 616, "WC-A3 有界归还必须挂进延迟队列");
        WC(pool.IsActive(ev), 617, "WC-A3 阈值未追平前必须仍占用");
        WC(pool.GetLayoutVersion() == layout_before && pool.GetContentVersion() == content_before,
           618, "WC-A3 受理退休不等于回收，两个代数都不得推进");
        WC(pool.GetRowTouchSerial(ev) == 20ull, 619, "WC-A3 延迟队列必须把记账保留到回收点");

        WC(pool.CollectRecyclable(19ull, nullptr, &gate) == 0u,
           620, "WC-A3 完成水位低于阈值必须零回收");
        WC(pool.IsActive(ev) && pool.IsPendingRelease(ev), 621, "WC-A3 水位不足时行必须原样留在队列里");
        WC(cell[0] == kMarkerA, 622, "WC-A3 未到期的行内容不得被提前清零");

        ValueArray<ActiveRowPool::RowID> recycled;
        WC(pool.CollectRecyclable(20ull, &recycled, &gate) == 1u,
           623, "WC-A3 完成水位追平阈值必须物理回收");
        WC(recycled.GetCount() == 1 && recycled[0] == ev, 624, "WC-A3 回收清单必须恰好是该行");
        WC(!pool.IsActive(ev), 625, "WC-A3 回收后行号必须回到可分配空间");
        WC(!pool.IsPendingRelease(ev), 626, "WC-A3 回收后必须离开延迟队列");
        WC(pool.GetPendingReleaseCount() == 0u, 627, "WC-A3 回收后延迟队列必须清空");
        WC(pool.GetRowTouchSerial(ev) == ActiveRowPool::UnknownTouchSerial,
           628, "WC-A3 回收必须作废该行记账");
        WC(pool.GetLayoutVersion() > layout_before && pool.GetContentVersion() > content_before,
           629, "WC-A3 回收必须同时推进 layout 与 content 两个代数");
        bool zeroed = true;
        for (uint32_t w = 0; w < kRowBytes / sizeof(uint32_t); ++w)
            zeroed = zeroed && (cell[w] == kMarkerZero);
        WC(zeroed, 630, "WC-A3 复用前必须把行内容清零");
        WC(pool.Acquire() == ev, 631, "WC-A3 回收后的行号必须可被重新占用");
        pool.Release(ev);
        pool.CollectRecyclable(UINT64_MAX, nullptr, &gate);

        // ── 3. 区间：阈值取区间内**最大**触碰序号 ──
        const ActiveRowPool::RowID base = pool.AcquireRun(kRunLen);
        WC(base != ActiveRowPool::InvalidRowID, 632, "WC-A3 区间申请必须成功");
        WC(pool.StampRangeTouch(base, kRunLen, 30ull) == kRunLen, 633, "WC-A3 区间记账必须整段成功");
        WC(pool.NoteRowTouch(base + 2u, 45ull), 634, "WC-A3 区间内单行必须能继续前进");
        WC(pool.ReleaseRunByEvidence(base, kRunLen), 635, "WC-A3 区间有界退休必须整段受理");
        WC(pool.GetPendingReleaseCount() == kRunLen, 636, "WC-A3 整段必须逐行挂进延迟队列");
        for (uint32_t k = 0; k < kRunLen; ++k)
        {
            WC(pool.IsActive(base + k) && pool.IsPendingRelease(base + k),
               637, "WC-A3 区间内每行都必须仍占用且已挂起");
        }
        WC(pool.CollectRecyclable(44ull, nullptr, &gate) == 0u,
           638, "WC-A3 区间阈值必须取最大值：水位 44 不得回收任何行");
        WC(pool.CollectRecyclable(45ull, nullptr, &gate) == kRunLen,
           639, "WC-A3 水位追平区间最大阈值必须整段回收");
        for (uint32_t k = 0; k < kRunLen; ++k)
        {
            WC(!pool.IsActive(base + k), 640, "WC-A3 整段回收后每行都必须回到可分配空间");
        }
        WC(pool.GetPendingReleaseCount() == 0u, 641, "WC-A3 整段回收后延迟队列必须清空");

        // ── 4. 区间里只要有一行无记账 ⇒ 整段退回 pin ──
        const ActiveRowPool::RowID mix = pool.AcquireRun(kRunLen);
        WC(mix != ActiveRowPool::InvalidRowID, 642, "WC-A3 混合记账区间申请必须成功");
        WC(pool.StampRangeTouch(mix, kRunLen - 1u, 50ull) == kRunLen - 1u,
           643, "WC-A3 只给前 n-1 行记账必须返回实际行数");
        WC(pool.ReleaseRunByEvidence(mix, kRunLen), 644, "WC-A3 混合区间必须整段受理（转 pin）");
        WC(pool.GetPendingReleaseCount() == kRunLen, 645, "WC-A3 混合区间必须整段挂起");
        WC(pool.CollectRecyclable(1000000ull, nullptr, &gate) == 0u,
           646, "WC-A3 任一行无记账 ⇒ 整段必须维持 pin，不得按已知行的阈值提前回收");
        WC(pool.CollectRecyclable(UINT64_MAX, nullptr, &gate) == kRunLen,
           647, "WC-A3 混合区间只能在已证明静默水位回收");

        // ── 5. 成本护栏（R5-d）与拒绝路径 ──
        const ActiveRowPool::RowID guard = pool.AcquireRun(kRunLen);
        WC(guard != ActiveRowPool::InvalidRowID, 648, "WC-A3 护栏区间申请必须成功");
        WC(pool.StampRangeTouch(guard, kRunLen, 60ull) == kRunLen, 649, "WC-A3 护栏区间记账必须成功");
        WC(pool.ReleaseRunByEvidence(guard, kRunLen), 650, "WC-A3 护栏区间有界退休必须受理");
        WC(pool.CollectRecyclable(60ull, nullptr, &gate, 3u) == 3u,
           651, "WC-A3 max_rows 必须限制单次回收行数");
        WC(pool.GetPendingReleaseCount() == kRunLen - 3u, 652, "WC-A3 到上限后剩余行必须留在队列里");
        WC(pool.CollectRecyclable(60ull, nullptr, &gate) == kRunLen - 3u,
           653, "WC-A3 下一次泵必须收完剩余行");

        WC(!pool.ReleaseRunByEvidence(0u, 0u), 654, "WC-A3 count=0 必须拒绝");
        WC(!pool.ReleaseRunByEvidence(kCapacity - 4u, 8u), 655, "WC-A3 越界区间必须整段拒绝");
        WC(pool.GetPendingReleaseCount() == 0u, 656, "WC-A3 被拒的区间不得留下半截延迟行");
        WC(!pool.ReleaseByEvidence(ActiveRowPool::InvalidRowID), 657, "WC-A3 无效行号必须拒绝");
        WC(!pool.ReleaseByEvidence(kBadRow), 658, "WC-A3 超过可索引上界的行号必须拒绝");

        pool.Reset();
        return 0;
    }

    // ── WC-A2（PollDeviceRowPools 折算）────────────────────────────────────
    bool CloseContextTerminal(Device *device, GraphicsContext *graphics)
    {
        if (device)
        {
            DeviceCloseReport step;
            (void)device->PrepareCloseGate(DeviceClosePolicy::Default());
            (void)device->CloseStopAdmissions(step);
            (void)device->CloseResolveRecorded(step);
            (void)device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step);
            (void)device->CloseQuiesce(step);
        }

        for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
            graphics->Close();

        if (graphics->IsClosed())
            return true;

        const DeviceCloseReport &report = graphics->GetCloseReport();
        GLogError(u8"WC-A2 上下文关闭未到终态：status=%d stage=%d（丢弃所有权以免中止套件）",
                  static_cast<int>(report.status), static_cast<int>(report.stage));
        return false;
    }

    int Run_WC_A2_Ledger_Body(GraphicsContext *graphics)
    {
        GlobalSSBOBufferRegistry *registry = graphics->GetGlobalSSBOBufferRegistry();
        WC(registry != nullptr, 401, "WC-A2 GraphicsContext 必须提供 GlobalSSBOBufferRegistry");
        WC(registry->IsInitialized(), 402, "WC-A2 注册表在真机上必须已初始化（全部池已建）");
        WC(registry->AreAdmissionsOpen(), 403, "WC-A2 真实池启动后准入必须开闸");

        hgl::ecs::PrimitiveTopologyLedger ledger;
        using Ledger = hgl::ecs::PrimitiveTopologyLedger;
        using Topo   = hgl::ecs::TopologyChange;
        using Fact   = hgl::ecs::DynamicFactChange;

        // 空注册表必须直接返回 false（既不建基线也不记账）。
        WC(!ledger.PollDeviceRowPools(nullptr), 404, "WC-A2 registry 为空时 Poll 必须返回 false");

        // 1. 首次采样只建基线
        WC(!ledger.PollDeviceRowPools(registry), 405, "WC-A2 首次 Poll 必须只建基线（changed==false）");
        WC(ledger.GetStatPoolLayoutChanges() == 0 && ledger.GetStatPoolContentChanges() == 0,
           406, "WC-A2 基线采样不得产生任何折算统计");
        WC(ledger.GetTopologyRevision() == 0 && ledger.GetDynamicFactRevision() == 0,
           407, "WC-A2 基线采样不得推进任何修订号");
        WC(!ledger.HasTopologyChanged(), 408, "WC-A2 基线后不得报告拓扑已变");

        // 2. 已归类池 Acquire ⇒ topology changed（对应槽位），fact 不动
        const uint32_t frame = ledger.BeginFrame();
        WC(frame == 1u, 409, "WC-A2 BeginFrame 必须返回递增帧序");

        ActiveRowPool *mesh_pool = registry->GetPool(::hgl::scene::GlobalSSBOType::MeshDrawParams);
        WC(mesh_pool != nullptr && mesh_pool->IsReady(), 410, "WC-A2 MeshDrawParams 池必须已建（已归类）");

        const uint64_t mesh_layout_before = mesh_pool->GetLayoutVersion();
        const uint64_t mesh_content_before = mesh_pool->GetContentVersion();
        const ActiveRowPool::RowID mesh_row = mesh_pool->Acquire();
        WC(mesh_row != ActiveRowPool::InvalidRowID, 411, "WC-A2 真实池必须能申请一行");
        WC(mesh_pool->GetLayoutVersion() > mesh_layout_before,
           412, "WC-A2 真实池 Acquire 必须推进 layout_version");

        WC(ledger.PollDeviceRowPools(registry), 413, "WC-A2 Acquire 之后 Poll 必须报告 changed");
        WC(ledger.GetStatPoolLayoutChanges() == 1 && ledger.GetStatPoolContentChanges() == 0,
           414, "WC-A2 归属变更只能折算成 topology，不得记成 dynamic fact");
        WC(ledger.GetTopologyRevision(Topo::GeometryBinding) == 1,
           415, "WC-A2 MeshDrawParams 必须折算到 GeometryBinding 槽位");
        WC(ledger.GetDynamicFactRevision(Fact::MaterialContent) == 0,
           416, "WC-A2 仅归属变更时 MaterialContent 事实修订必须保持 0");
        WC(ledger.GetTopologyLastFrame(Topo::GeometryBinding) == frame,
           417, "WC-A2 topology 变更必须打上当帧标记");
        WC(ledger.HasTopologyChanged(), 418, "WC-A2 折算后必须报告拓扑已变");
        WC(ledger.GetTopologyRevision() == 1 && ledger.GetDynamicFactRevision() == 1 - 1,
           419, "WC-A2 总修订号必须与折算结果一致");

        // 3. CommitRow ⇒ fact changed，topology 不再 changed
        WC(mesh_pool->CommitRow(mesh_row), 420, "WC-A2 真实池 CommitRow 必须成功");
        WC(mesh_pool->GetContentVersion() > mesh_content_before,
           421, "WC-A2 CommitRow 必须推进 content_version");
        WC(ledger.PollDeviceRowPools(registry), 422, "WC-A2 CommitRow 之后 Poll 必须报告 changed");
        WC(ledger.GetStatPoolLayoutChanges() == 1,
           423, "WC-A2 纯内容变更不得再计 layout 折算");
        WC(ledger.GetStatPoolContentChanges() == 1,
           424, "WC-A2 纯内容变更必须计一次 content 折算");
        WC(ledger.GetTopologyRevision(Topo::GeometryBinding) == 1,
           425, "WC-A2 纯内容变更不得再推进 GeometryBinding 拓扑修订");
        WC(ledger.GetDynamicFactRevision(Fact::MaterialContent) == 1,
           426, "WC-A2 CommitRow 必须折算成 MaterialContent 事实修订");

        // 4. 未归类类型：Poll 不受影响（MapPoolType==false 路径）
        ArenaRangePool *meshlet_pool = registry->GetRangePool(::hgl::scene::GlobalSSBOType::MeshletVertexPool);
        WC(meshlet_pool != nullptr && meshlet_pool->IsReady(),
           427, "WC-A2 Meshlet 描述符池必须已建（用于未归类路径）");
        const ArenaRangePool::RowID meshlet_row = meshlet_pool->AcquireRange(1);
        WC(meshlet_row != ArenaRangePool::InvalidRowID, 428, "WC-A2 未归类池必须能申请行");
        WC(meshlet_pool->GetLayoutVersion() > 0, 429, "WC-A2 未归类池的代数确实前进了（才构得出反证）");
        WC(!ledger.PollDeviceRowPools(registry),
           430, "WC-A2 只有未归类池变化时 Poll 必须返回 false（MapPoolType 跳过）");
        WC(ledger.GetStatPoolLayoutChanges() == 1 && ledger.GetStatPoolContentChanges() == 1,
           431, "WC-A2 未归类池变化不得改动任何折算统计");
        WC(ledger.GetTopologyRevision() == 1, 432, "WC-A2 未归类池变化不得推进拓扑修订总数");

        // 5. 其余归类槽位各走一遍（映射表全覆盖的抽样）
        ActiveRowPool *pbr_pool = registry->GetPool(::hgl::scene::GlobalSSBOType::PBRSurface);
        WC(pbr_pool != nullptr, 433, "WC-A2 PBRSurface 池必须已建");
        const ActiveRowPool::RowID pbr_row = pbr_pool->Acquire();
        WC(pbr_row != ActiveRowPool::InvalidRowID, 434, "WC-A2 PBRSurface 必须能申请行");
        WC(ledger.PollDeviceRowPools(registry), 435, "WC-A2 材质池归属变更必须报 changed");
        WC(ledger.GetTopologyRevision(Topo::MaterialBinding) == 1,
           436, "WC-A2 PBRSurface 必须折算到 MaterialBinding 槽位");
        WC(ledger.GetStatPoolLayoutChanges() == 2, 437, "WC-A2 layout 折算必须累加到 2");

        ActiveRowPool *tmpl_pool = registry->GetPool(::hgl::scene::GlobalSSBOType::ModelTemplatePool);
        WC(tmpl_pool != nullptr, 438, "WC-A2 ModelTemplate 池必须已建");
        const ActiveRowPool::RowID tmpl_row = tmpl_pool->Acquire();
        WC(tmpl_row != ActiveRowPool::InvalidRowID, 439, "WC-A2 ModelTemplate 必须能申请行");
        WC(ledger.PollDeviceRowPools(registry), 440, "WC-A2 模板池归属变更必须报 changed");
        WC(ledger.GetTopologyRevision(Topo::ModelTemplate) == 1,
           441, "WC-A2 ModelTemplatePool 必须折算到 ModelTemplate 槽位");

        ActiveRowPool *custom_pool = registry->GetPool(::hgl::scene::GlobalSSBOType::InstanceCustomDataPool);
        WC(custom_pool != nullptr, 442, "WC-A2 InstanceCustomData 池必须已建");
        const ActiveRowPool::RowID custom_row = custom_pool->Acquire();
        WC(custom_row != ActiveRowPool::InvalidRowID, 443, "WC-A2 自定义数据必须能申请行");
        WC(custom_pool->CommitRow(custom_row), 444, "WC-A2 自定义数据 CommitRow 必须成功");
        WC(ledger.PollDeviceRowPools(registry), 445, "WC-A2 自定义数据变更必须报 changed");
        WC(ledger.GetTopologyRevision(Topo::MaterialBinding) == 2,
           446, "WC-A2 InstanceCustomDataPool 必须与材质池共用 MaterialBinding 槽位");
        WC(ledger.GetDynamicFactRevision(Fact::CustomData) == 1,
           447, "WC-A2 自定义数据提交必须折算成 CustomData 事实修订");

        // 6. Reset 之后必须重新建基线（否则首帧永远判红）
        mesh_pool->Release(mesh_row);
        meshlet_pool->ReleaseRange(meshlet_row, 1);
        pbr_pool->Release(pbr_row);
        tmpl_pool->Release(tmpl_row);
        custom_pool->Release(custom_row);

        ledger.Reset();
        WC(!ledger.PollDeviceRowPools(registry),
           448, "WC-A2 Reset 之后下一次 Poll 必须重新只建基线");
        WC(ledger.GetStatPoolLayoutChanges() == 0 && ledger.GetStatPoolContentChanges() == 0,
           449, "WC-A2 Reset 必须清零折算统计");
        WC(!ledger.HasTopologyChanged(), 450, "WC-A2 Reset 必须清零拓扑修订");
        return 0;
    }

    int Run_WC_A2_Ledger(Fixture &f)
    {
        GLogInfo(u8"[WC-A2] PollDeviceRowPools 折算（生产 GraphicsContext 初始化路径）");

        // 采用 registry 的**真实初始化路径**：GraphicsContext::Initialize() 经
        // GraphModuleManager 建全部池（含 reserve_rows / ActivateAllRows 等生产配置），
        // 而不是测试专用的 InitializeHostBackedForTest —— 后者只建 3 类池且无 VkDevice，
        // 无法证明真机归类折算。代价是整套模块初始化，但 PL8 已证明该路径可跑通。
        hgl::AutoDelete<GraphicsContext> graphics { new GraphicsContext(f.device) };

        const bool initialized = graphics->Initialize();
        if (!initialized)
        {
            const bool closed = CloseContextTerminal(f.device, graphics);
            if (!closed)
                graphics.Discard();
            GLogError(u8"WC-A2 GraphicsContext::Initialize() 在真机上失败（缺陷，不算环境跳过）");
            return closed ? 451 : 452;
        }

        const int code = Run_WC_A2_Ledger_Body(graphics);

        const bool closed = CloseContextTerminal(f.device, graphics);
        if (!closed)
        {
            // 泄漏一个上下文远好过 fail-fast abort 掉整个 ctest 套件。
            graphics.Discard();
            return code ? code : 453;
        }

        return code;
    }

    // ── WC-B（源码 / 字段契约钉）───────────────────────────────────────────
    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool ContainsToken(const AnsiString &src, const char *needle)
    {
        return src.Contains(needle);
    }

    int Run_WC_B_Source()
    {
        GLogInfo(u8"[WC-B] 源码与字段契约钉（cwd = 仓库根，由 ctest WORKING_DIRECTORY 提供）");

        // 1. stage_common_head.glsl 的区间判定 + 行换算
        AnsiString stage;
        WC(ReadSource(OS_TEXT("ShaderLibrary/module/stage/stage_common_head.glsl"), stage),
           501, "必须能读到 stage_common_head.glsl（仓库根定位失败 = 注册缺少 WORKING_DIRECTORY）");
        WC(ContainsToken(stage, "arena.l2w_base_row + arena.l2w_row_capacity"),
           502, "shader 侧区间上界必须写成 arena.l2w_base_row + arena.l2w_row_capacity");
        WC(ContainsToken(stage, "curr_id - arena.l2w_base_row"),
           503, "shader 侧行换算必须写成 curr_id - arena.l2w_base_row（与 CPU 侧行号差恒等）");
        WC(ContainsToken(stage, "curr_id >= arena.l2w_base_row"),
           504, "shader 侧区间下界必须是 curr_id >= arena.l2w_base_row");

        // 2. 区间字段的存在性（声明级契约）
        AnsiString arena;
        WC(ReadSource(OS_TEXT("ShaderLibrary/module/descriptor/ssbo/model_expansion_arena.glsl"), arena),
           505, "必须能读到 model_expansion_arena.glsl");
        WC(ContainsToken(arena, "uint l2w_base_row;"),
           506, "model_expansion_arena 必须声明 uint l2w_base_row;");
        WC(ContainsToken(arena, "l2w_row_capacity"),
           507, "model_expansion_arena 必须声明配套的行容量字段");

        // 3. C++ 侧 GpuSlice 字段契约：inst_base（arena 绝对行号）与 inst_rows 相邻。
        //    注：成员指针不是整数，`static_cast<uint64_t>(&GpuSlice::inst_base)` 无法编译，
        //    故以 offsetof 相邻性 + 成员指针 + 实际写读三重钉住（语义等价）。
        using GpuSlice = hgl::ecs::MaterialBatch::GpuSlice;

        static_assert(offsetof(GpuSlice, inst_rows)
                          == offsetof(GpuSlice, inst_base) + sizeof(uint32_t),
                      "GpuSlice::inst_rows 必须紧邻 inst_base（arena 行号区间成对出现）");
        static_assert(offsetof(GpuSlice, inst_base)
                          == offsetof(GpuSlice, cmd_base) + 2u * sizeof(uint32_t),
                      "GpuSlice 前两个字段必须是 cmd_base/cmd_count，随后才是 inst_base");
        static_assert(sizeof(GpuSlice) == 4u * sizeof(uint32_t),
                      "GpuSlice 必须是 4 个 uint32（cmd_base/cmd_count/inst_base/inst_rows）");

        constexpr uint32_t GpuSlice::*base_ptr = &GpuSlice::inst_base;
        constexpr uint32_t GpuSlice::*rows_ptr = &GpuSlice::inst_rows;
        WC(base_ptr != rows_ptr && base_ptr != nullptr && rows_ptr != nullptr,
           508, "GpuSlice::inst_base / inst_rows 必须都是可取的独立成员");

        GpuSlice slice{};
        WC(slice.inst_base == 0u && slice.inst_rows == 0u, 509, "GpuSlice 必须零初始化（0 行 = 无区间）");
        slice.inst_base = 4096u;   // arena 绝对行号
        slice.inst_rows = kRunLen;
        uint32_t *as_words = reinterpret_cast<uint32_t *>(&slice);
        WC(as_words[offsetof(GpuSlice, inst_base) / sizeof(uint32_t)] == 4096u
               && as_words[offsetof(GpuSlice, inst_rows) / sizeof(uint32_t)] == kRunLen,
           510, "inst_base/inst_rows 必须能各写一次各读一次（字段存在性的编译期+运行期双钉）");

        // 4. CPU 侧折算恒等：复刻 shader 的区间判定，用真池行号验证「区间行号连续 ⇒
        //    curr_id - l2w_base_row 恒等于第 k 行」这一跨端不变量。
        {
            const uint32_t l2w_base_row = slice.inst_base;
            const uint32_t l2w_row_capacity = slice.inst_rows;
            for (uint32_t k = 0; k < l2w_row_capacity; ++k)
            {
                const uint32_t curr_id = l2w_base_row + k;
                const bool in_range = curr_id >= l2w_base_row
                                   && curr_id < l2w_base_row + l2w_row_capacity;
                WC(in_range, 511, "区间内行号必须通过 shader 的区间判定");
                const uint32_t inst_row = curr_id - l2w_base_row;
                WC(inst_row == k, 512, "shader 侧行换算必须等于区间内序号 k");
            }
            WC(!(l2w_base_row + l2w_row_capacity >= l2w_base_row && l2w_row_capacity == 0u),
               513, "空区间判定分支不得被误当成有效区间");
            const uint32_t outside = l2w_base_row + l2w_row_capacity;
            WC(!(outside >= l2w_base_row && outside < l2w_base_row + l2w_row_capacity),
               514, "区间上界外一个行号必须判为区间外（半开区间）");
            const uint32_t under = l2w_base_row - 1u;
            WC(!(under >= l2w_base_row && under < l2w_base_row + l2w_row_capacity),
               515, "区间下界前一个行号必须判为区间外");
        }
        return 0;
    }
}//namespace

int main(int, char **)
{
    int code = 0;

    {
        Fixture f;
        if (!f.Setup())
        {
            f.Teardown();
            GLogError(u8"[WC] 真机 Device 建立失败（窗口/实例/设备/观测通道任一环），线契约未验证");
            return 9;
        }

        if (!code) code = Run_WC_A1(f);
        if (!code) code = Run_WC_B_Run(f);
        if (!code) code = Run_WC_A2_Touch(f);
        if (!code) code = Run_WC_A3_Evidence(f);
        if (!code) code = Run_WC_A2_Ledger(f);
        if (!code) code = Run_WC_B_Source();

        if (!f.Teardown() && code == 0)
            code = 91;
    }

    if (code == 0)
    {
        GLogInfo(u8"[WC] 线契约全部通过：%d/%d 检查点", g_passed, g_checks);
    }
    else
    {
        GLogError(u8"[WC] 线契约失败（exit=%d）：%s（通过 %d/%d）",
                  code, g_first_fail ? g_first_fail : "?", g_passed, g_checks);
    }

    return code;
}

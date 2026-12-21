// TestStagingHandoffContract.cpp —— B05：传输 staging 阶段门禁
//
// 用真实 `LoadedFileManager`（IO 线程 + Pump 派发）驱动 Direct-to-Staging 路径，
// 配合 `StagingHandoffLedger` 把四个阶段分开观测：
//
//   IoWriting（IO 可能仍在写）→ CallbackDispatched → UploadOwned → GpuInFlight → Released
//
// 冻结以下结论：
//   S1 正常直读：字节写入调用方缓冲，终态恰好一次，账本无泄漏；
//   S2 容量不足（BufferTooSmall）：失败终态走取消回收，不得误记为上传成功；
//   S3 IO 未确认结束时（IoWriting / CancelPending）CanReclaim 必须为假；
//   S4 GPU 在飞期间不得取消（须先有完成证据）；
//   S5 重复终态/迟到回调不得覆盖状态或重复计数；
//   S6 容量耗尽显式拒绝且不改变已有条目；
//   S7 关闭报告按未终态条目计泄漏（字节数可归因）。
//
// 诚实边界：本门禁验证“所有权的阶段契约与统计”，不依赖 Vulkan，也不声称
// 已复现历史 staging 残留的根因。真实 GPU 上传完成证明由 B04 组件与真机门禁覆盖。

#include <hgl/asset/LoadedFileManager.h>
#include <hgl/asset/StagingHandoffLedger.h>

#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/sync/Atomic.h>
#include <hgl/time/Time.h>
#include <hgl/type/ManagedArray.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::asset;
using namespace hgl::scene;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    struct TestCompletionOracle final : SubmissionCompletionOracle
    {
        GpuSubmissionToken expected;
        SubmissionCompletion state = SubmissionCompletion::Pending;

        SubmissionCompletion Query(const GpuSubmissionToken &token) const override
        {
            if (token.queue_instance != expected.queue_instance ||
                token.device_generation != expected.device_generation ||
                token.submit_serial != expected.submit_serial ||
                token.fence_index != expected.fence_index)
                return SubmissionCompletion::Unknown;

            return state;
        }
    };

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestStagingHandoffContract 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    class MemoryByteSource final : public io::AsyncFileByteSource
    {
        OSString route;

    public:

        static constexpr int64 kSize = 4;
        static const uint8 kBytes[kSize];

        MemoryByteSource()
        {
            route = OS_TEXT("StagingHandoffMemorySource");
        }

        const OSString &GetRoutePath() const override { return route; }

        int64 GetSize() override { return kSize; }

        int64 Read(uint8 *buffer, int64 length) override
        {
            const int64 n = length < kSize ? length : kSize;

            for (int64 i = 0; i < n; ++i)
                buffer[i] = kBytes[i];

            return n;
        }
    };

    const uint8 MemoryByteSource::kBytes[MemoryByteSource::kSize] = {0xDE, 0xAD, 0xBE, 0xEF};

    class BlockingByteSource final : public io::AsyncFileByteSource
    {
        OSString route = OS_TEXT("StagingHandoffBlockingSource");
        atom_uint &entered;
        atom_uint &resume;

    public:
        BlockingByteSource(atom_uint &read_entered, atom_uint &read_resume)
            : entered(read_entered), resume(read_resume) {}

        const OSString &GetRoutePath() const override { return route; }
        int64 GetSize() override { return MemoryByteSource::kSize; }

        int64 Read(uint8 *buffer, int64 length) override
        {
            if (length < MemoryByteSource::kSize)
                return 0;
            buffer[0] = MemoryByteSource::kBytes[0];
            entered.store(1);
            const PreciseTime start = GetTimeSec();
            while (resume.load() == 0 && GetTimeSec() - start < 10.0)
                SleepSecond(0.002);
            if (resume.load() == 0)
                return 0;
            for (int i = 1; i < MemoryByteSource::kSize; ++i)
                buffer[i] = MemoryByteSource::kBytes[i];
            return MemoryByteSource::kSize;
        }
    };

    bool WaitFor(const atom_uint &counter, const uint32 expect, const double timeout = 10.0)
    {
        const PreciseTime begin = GetTimeSec();

        while (counter.load() < expect)
        {
            if (GetTimeSec() - begin > timeout)
                return false;

            SleepSecond(0.002);
        }

        return true;
    }

    class StagingHandler final : public LoadedFileHandler
    {
    public:

        explicit StagingHandler(StagingHandoffLedger *l) : ledger(l) {}

        StagingHandoffLedger *ledger = nullptr;

        atom_uint loaded   {0};
        atom_uint failed   {0};
        atom_uint cancelled{0};

        uint64 last_id = 0;

        void CompleteUnsuccessfulIo(const FileLoadTicket &ticket)
        {
            if (!Check(ledger->IoDone(ticket.id) == StagingHandoffResult::Ok,
                       "S2 失败或取消回调必须确认 IO 结束"))
                return;
            if (ledger->PhaseOf(ticket.id) == StagingPhase::CallbackDispatched)
                Check(ledger->Cancel(ticket.id) == StagingHandoffResult::Ok,
                      "S2 未预先取消时必须回收");
            else
                Check(ledger->PhaseOf(ticket.id) == StagingPhase::Cancelled,
                      "S2 已请求取消时 IO 结束必须直接终结");
        }

        void OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *) override
        {
            last_id = ticket.id;

            // 回调到达 = IO 已结束。随后按真实 Direct-to-Staging 顺序推进。
            Check(ledger->IoDone(ticket.id) == StagingHandoffResult::Ok, "S1 IO 结束必须可确认");
            Check(ledger->HandOff(ticket.id) == StagingHandoffResult::Ok, "S1 必须可移交上传");
            Check(ledger->Complete(ticket.id) == StagingHandoffResult::Ok, "S1 同步路径必须可正常完成");

            loaded.fetch_add(1);
        }

        void OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError) override
        {
            last_id = ticket.id;

            CompleteUnsuccessfulIo(ticket);

            failed.fetch_add(1);
        }

        void OnFileCancelled(const FileLoadTicket &ticket) override
        {
            last_id = ticket.id;

            CompleteUnsuccessfulIo(ticket);

            cancelled.fetch_add(1);
        }
    };

    void PumpUntil(LoadedFileManager &manager, const atom_uint &counter, const uint32 expect)
    {
        int guard = 0;

        while (counter.load() < expect && guard++ < 5000)
        {
            manager.Pump(8);
            SleepSecond(0.002);
        }
    }

    // ── S1：真实直读成功路径 ────────────────────────────────────────────
    void TestRealDirectSuccess()
    {
        LoadedFileManager manager;
        StagingHandoffLedger ledger;
        StagingHandler handler(&ledger);

        Check(manager.Start(1), "S1 管理器必须启动");

        uint8 staging[8] = {0};
        MemoryByteSource *source = new MemoryByteSource;

        const FileLoadId id = manager.SubmitDirect(
            OS_TEXT("staging-handoff-success.bin"), staging, (int64)sizeof(staging),
            &handler, io::AsyncFilePriority::Normal, nullptr, source);

        Check(id != 0, "S1 直读提交必须被接受");
        Check(ledger.Begin(id, MemoryByteSource::kSize) == StagingHandoffResult::Ok,
              "S1 staging 必须可登记");

        // IO 尚未确认前不得回收。
        Check(!ledger.CanReclaim(id), "S1 IO 写入期间不得回收 staging");

        PumpUntil(manager, handler.loaded, 1);
        Check(handler.loaded.load() == 1, "S1 必须收到 loaded 回调");
        Check(ledger.PhaseOf(id) == StagingPhase::Released, "S1 终态必须为 Released");
        Check(ledger.CanReclaim(id), "S1 终态必须可回收");
        Check(ledger.LeakCount() == 0, "S1 不得残留未终态 staging");
        Check(ledger.LeakBytes() == 0, "S1 不得残留 staging 字节");

        bool same = true;
        for (int64 i = 0; i < MemoryByteSource::kSize; ++i)
            if (staging[i] != MemoryByteSource::kBytes[i])
                same = false;
        Check(same, "S1 字节必须直写进调用方缓冲");

        manager.Stop(thread::ShutdownMode::CancelPending);
        manager.Collect();
    }

    // ── S2：真实容量不足失败路径 ────────────────────────────────────────
    void TestRealDirectFailure()
    {
        LoadedFileManager manager;
        StagingHandoffLedger ledger;
        StagingHandler handler(&ledger);

        Check(manager.Start(1), "S2 管理器必须启动");

        uint8 tiny[2] = {0};
        MemoryByteSource *source = new MemoryByteSource;

        const FileLoadId id = manager.SubmitDirect(
            OS_TEXT("staging-handoff-failure.bin"), tiny, (int64)sizeof(tiny),
            &handler, io::AsyncFilePriority::Normal, nullptr, source);

        Check(id != 0, "S2 超容量提交必须被接受以便走失败终态");
        Check(ledger.Begin(id, sizeof(tiny)) == StagingHandoffResult::Ok,
              "S2 staging 必须可登记");

        PumpUntil(manager, handler.failed, 1);
        Check(handler.failed.load() == 1, "S2 必须以失败收尾");
        Check(ledger.PhaseOf(id) == StagingPhase::Cancelled, "S2 失败终态必须为 Cancelled");
        Check(ledger.CanReclaim(id), "S2 取消终态必须可回收");
        Check(ledger.LeakCount() == 0, "S2 不得残留未终态 staging");
        Check(ledger.GetStats().completed == 0, "S2 不得误记为正常完成");

        manager.Stop(thread::ShutdownMode::CancelPending);
        manager.Collect();
    }

    void TestRealDirectCancellationDuringWrite()
    {
        LoadedFileManager manager;
        StagingHandoffLedger ledger;
        StagingHandler handler(&ledger);
        atom_uint entered {0};
        atom_uint resume {0};
        uint8 staging[8] = {0};
        ManagedArray<BlockingByteSource> source_owner;

        if (!Check(manager.Start(1), "S8 管理器必须启动"))
            return;
        source_owner.Create(entered, resume);
        const FileLoadId id = manager.SubmitDirect(
            OS_TEXT("staging-handoff-cancel.bin"), staging, sizeof(staging), &handler,
            io::AsyncFilePriority::Normal, nullptr, source_owner.DetachAt(0));
        if (!Check(id != 0 && ledger.Begin(id, MemoryByteSource::kSize) == StagingHandoffResult::Ok,
                   "S8 直读必须登记"))
        {
            resume.store(1);
            manager.Stop(thread::ShutdownMode::CancelPending);
            manager.Collect();
            return;
        }

        const bool writing = WaitFor(entered, 1);
        Check(writing, "S8 必须观察到 IO 正在写入");
        Check(ledger.Cancel(id) == StagingHandoffResult::Ok &&
              ledger.Cancel(id) == StagingHandoffResult::Ok &&
              manager.Cancel(id), "S8 重复取消与真实 IO 取消必须受理");
        manager.Pump(8);
        Check(!ledger.CanReclaim(id) && handler.cancelled.load() == 0,
              "S8 IO 尚未退出时不能回收或派发终态");
        resume.store(1);
        PumpUntil(manager, handler.cancelled, 1);
        Check(handler.cancelled.load() == 1 && handler.loaded.load() == 0,
              "S8 IO 退出后必须恰好派发一次取消");
        Check(ledger.PhaseOf(id) == StagingPhase::Cancelled && ledger.CanReclaim(id) &&
              ledger.GetStats().cancelled == 1,
              "S8 确认取消后账本必须恰好结算一次");
        manager.Stop(thread::ShutdownMode::CancelPending);
        manager.Collect();
    }

    // ── S3/S4/S5：阶段迁移纪律（纯 CPU） ────────────────────────────────
    void TestPhaseDiscipline()
    {
        StagingHandoffLedger ledger;

        Check(ledger.Begin(1, 64) == StagingHandoffResult::Ok, "S3 前置：登记必须成功");
        Check(!ledger.CanReclaim(1), "S3 IoWriting 不得回收");

        Check(ledger.Cancel(1) == StagingHandoffResult::Ok, "S3 取消请求必须受理");
        Check(ledger.PhaseOf(1) == StagingPhase::CancelPending, "S3 取消未确认必须为 CancelPending");
        Check(!ledger.CanReclaim(1), "S3 CancelPending 期间 IO 仍可能写，不得回收");

        Check(ledger.Cancel(1) == StagingHandoffResult::Ok, "S3 重复取消应幂等受理");
        Check(ledger.PhaseOf(1) == StagingPhase::CancelPending,
              "S3 重复取消不得冒充 IO 已结束");
        Check(!ledger.CanReclaim(1), "S3 重复取消后仍不得回收");

        Check(ledger.IoDone(1) == StagingHandoffResult::Ok, "S3 IO 确认必须成功");
        Check(ledger.PhaseOf(1) == StagingPhase::Cancelled, "S3 取消确认后必须为终态");
        Check(ledger.CanReclaim(1), "S3 取消确认后必须可回收");

        // S5：迟到回调/重复终态不得覆盖。
        Check(ledger.IoDone(1) == StagingHandoffResult::AlreadyTerminal,
              "S5 迟到 IoDone 必须报 AlreadyTerminal");
        Check(ledger.Complete(1) == StagingHandoffResult::AlreadyTerminal,
              "S5 取消后不得再正常完成");

        // S4：GPU 在飞不得取消。
        Check(ledger.Begin(2, 128) == StagingHandoffResult::Ok, "S4 前置：登记必须成功");
        Check(ledger.IoDone(2) == StagingHandoffResult::Ok, "S4 前置：IO 必须结束");
        Check(ledger.HandOff(2) == StagingHandoffResult::Ok, "S4 前置：必须可移交");
        TestCompletionOracle oracle;
        oracle.expected.queue_instance = 1;
        oracle.expected.device_generation = 2;
        oracle.expected.submit_serial = 3;
        oracle.expected.fence_index = 1;
        oracle.expected.submitted = 1;

        Check(ledger.Submit(2, GpuSubmissionToken()) == StagingHandoffResult::InvalidSubmission,
              "S4 无效凭据不得提交");
        Check(ledger.Submit(2, oracle.expected) == StagingHandoffResult::Ok, "S4 前置：必须可提交");
        Check(!ledger.CanReclaim(2), "S4 GPU 在飞不得回收");
        Check(ledger.Cancel(2) == StagingHandoffResult::Illegal, "S4 GPU 在飞不得取消");
        Check(ledger.PhaseOf(2) == StagingPhase::GpuInFlight, "S4 拒绝不得改变阶段");

        Check(ledger.Complete(2) == StagingHandoffResult::Illegal, "S4 不得绕过完成证据");
        Check(ledger.CompleteGpu(2, oracle) == StagingHandoffResult::GpuPending,
              "S4 Pending 不得回收");
        oracle.state = SubmissionCompletion::Unknown;
        Check(ledger.CompleteGpu(2, oracle) == StagingHandoffResult::GpuUnknown,
              "S4 Unknown 不得回收");
        Check(!ledger.CanReclaim(2), "S4 无证明时仍不得回收");
        oracle.expected.fence_index = 2;
        oracle.state = SubmissionCompletion::Complete;
        Check(ledger.CompleteGpu(2, oracle) == StagingHandoffResult::GpuUnknown,
              "S4 不匹配的提交凭据不得回收");
        oracle.expected.fence_index = 1;
        oracle.state = SubmissionCompletion::Complete;
        Check(ledger.CompleteGpu(2, oracle) == StagingHandoffResult::Ok, "S4 完成证据到位后必须可完成");
        Check(ledger.CanReclaim(2), "S4 完成后必须可回收");

        // S9：所有权已交给上传作业后，handler 不得单方面回收。
        Check(ledger.Begin(3, 96) == StagingHandoffResult::Ok, "S9 前置：登记必须成功");
        Check(ledger.IoDone(3) == StagingHandoffResult::Ok, "S9 前置：IO 必须结束");
        Check(ledger.Cancel(3) == StagingHandoffResult::Ok &&
              ledger.PhaseOf(3) == StagingPhase::Cancelled,
              "S9 回调派发后 handler 仍可回收");
        Check(ledger.Begin(4, 96) == StagingHandoffResult::Ok, "S9 前置：登记第二条");
        Check(ledger.IoDone(4) == StagingHandoffResult::Ok, "S9 前置：IO 必须结束");
        Check(ledger.HandOff(4) == StagingHandoffResult::Ok, "S9 前置：必须可移交上传");
        Check(ledger.Cancel(4) == StagingHandoffResult::Illegal,
              "S9 移交上传后 handler 不得取消");
        Check(ledger.PhaseOf(4) == StagingPhase::UploadOwned && !ledger.CanReclaim(4),
              "S9 拒绝取消不得把上传中的 staging 变成可回收");
        Check(ledger.Complete(4) == StagingHandoffResult::Ok && ledger.CanReclaim(4),
              "S9 上传作业完成后才可回收");
    }

    // ── S6/S7：容量与泄漏对账 ───────────────────────────────────────────
    void TestCapacityAndLeakAccounting()
    {
        StagingHandoffLedger ledger(2);

        Check(ledger.Begin(10, 100) == StagingHandoffResult::Ok, "S6 上限内必须成功");
        Check(ledger.Begin(11, 200) == StagingHandoffResult::Ok, "S6 上限内必须成功");
        Check(ledger.Begin(12, 300) == StagingHandoffResult::Capacity, "S6 超限必须显式拒绝");
        Check(ledger.PhaseOf(12) == StagingPhase::Invalid, "S6 拒绝不得留下条目");
        Check(ledger.GetStats().rejected_capacity == 1, "S6 拒绝必须可归因");

        Check(ledger.Begin(10, 100) == StagingHandoffResult::DuplicateId, "S6 重复编号必须拒绝");

        // 只有 11 走完；10 仍在 IO 写入 ⇒ 泄漏必须如实统计。
        Check(ledger.IoDone(11) == StagingHandoffResult::Ok, "S7 前置：IO 必须结束");
        Check(ledger.Cancel(11) == StagingHandoffResult::Ok, "S7 前置：必须可取消回收");

        Check(ledger.LeakCount() == 1, "S7 未终态条目必须计为泄漏");
        Check(ledger.LeakBytes() == 100, "S7 泄漏字节必须按条目归因");
        Check(ledger.BytesInPhase(StagingPhase::IoWriting) == 100,
              "S7 阶段字节必须可归因");
        Check(!ledger.CanReclaim(10), "S7 仍在 IO 写入的 staging 不得回收");

        Check(ledger.CompactTerminal() == 1, "S7 只能压缩已终态条目");
        Check(ledger.GetStats().slot_count == 1, "S7 压缩后必须只留未终态条目");
        Check(ledger.LeakCount() == 1, "S7 压缩不得把未终态条目当作已回收");
        Check(ledger.Begin(11, 999) == StagingHandoffResult::StaleId,
              "压缩后不得复用旧编号，否则迟到回调会命中新请求");
        Check(ledger.IoDone(11) == StagingHandoffResult::UnknownId,
              "旧请求迟到回调不得推进其他请求");
        Check(ledger.Begin(12, 300) == StagingHandoffResult::Ok,
              "容量拒绝未受理的较新编号必须仍可重试");
        Check(ledger.IoDone(11) == StagingHandoffResult::UnknownId &&
              ledger.GetStats().rejected_stale_id == 1,
              "新请求在途时旧回调必须被拒绝并可归因");
        Check(!ledger.CanReclaim(12), "旧回调不能使新请求可回收");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestStagingHandoffContract"));

    TestPhaseDiscipline();
    TestCapacityAndLeakAccounting();
    TestRealDirectSuccess();
    TestRealDirectFailure();
    TestRealDirectCancellationDuringWrite();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestStagingHandoffContract: %d 项失败 / %d 项检查 ===", g_failed, g_failed + g_passed);
        return 1;
    }

    GLogInfo(u8"=== TestStagingHandoffContract: %d 项全部通过 ===", g_passed);
    return 0;
}

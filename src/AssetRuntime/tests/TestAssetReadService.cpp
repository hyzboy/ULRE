#include <hgl/asset/AssetReadService.h>
#include <hgl/asset/LoadedFileManager.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/thread/Thread.h>
#include <hgl/time/Time.h>
#include <hgl/utf.h>

#include <cstring>

using namespace hgl;
using namespace hgl::asset;

namespace
{
    int failures = 0;

#define CHECK(expr)                                                               \
    do                                                                            \
    {                                                                             \
        if (!(expr))                                                              \
        {                                                                         \
            GLogError(u8"asset read check failed: %s (%s:%d)", #expr, __FILE__, __LINE__); \
            ++failures;                                                           \
        }                                                                         \
    } while (0)

    AnsiString AsKey(const OSString &path)
    {
        const U8String text = ToU8String(path);
        return AnsiString(reinterpret_cast<const char *>(text.c_str()), text.Length());
    }

    bool WriteFile(const OSString &path, const char *bytes, uint32 size)
    {
        io::FileOutputStream *stream = io::CreateFileOutputStream(path);
        if (!stream)
            return false;
        const bool ok = stream->Write(bytes, size) == static_cast<int64>(size);
        delete stream;
        return ok;
    }

    bool WaitReady(AssetReadService &service, AssetSubscriptionId subscription,
                   AssetTaskSnapshot &snapshot, double timeout = 5.0)
    {
        const double start = GetTimeSec();
        while (GetTimeSec() - start < timeout)
        {
            service.Pump();
            service.Collect();
            if (service.GetSubscriptionSnapshot(subscription, snapshot)
                && snapshot.state == AssetTaskState::Ready)
                return true;
            SleepSecond(0.002);
        }
        return false;
    }

    bool WaitJobsDrained(AssetReadService &service, double timeout = 5.0)
    {
        const double start = GetTimeSec();
        while (GetTimeSec() - start < timeout)
        {
            service.Pump();
            service.Collect();
            if (service.GetJobCount() == 0)
                return true;
            SleepSecond(0.002);
        }
        return false;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestAssetReadService"));

    const OSString root = OS_TEXT("AssetReadServiceTestTmp");
    const OSString model_path = root + OS_TEXT("/model.dat");
    const OSString retry_path = root + OS_TEXT("/retry.dat");
    const char payload[] = "MODEL-PAYLOAD-0123456789";
    const uint32 payload_size = static_cast<uint32>(sizeof(payload) - 1);
    const char retry_payload[] = "RETRY-PAYLOAD";
    const uint32 retry_size = static_cast<uint32>(sizeof(retry_payload) - 1);

    filesystem::FileDelete(model_path);
    filesystem::FileDelete(retry_path);
    filesystem::DeletePath(root);
    CHECK(filesystem::MakePath(root));
    CHECK(WriteFile(model_path, payload, payload_size));
    CHECK(WriteFile(retry_path, retry_payload, retry_size));

    AnsiString model_identity;
    AnsiString retry_identity;
    CHECK(AssetReadService::MakeModelReadKey(AsKey(model_path), model_identity));
    CHECK(AssetReadService::MakeModelReadKey(AsKey(retry_path), retry_identity));
    CHECK(model_identity != retry_identity);

    LoadedFileManager manager;
    CHECK(manager.Start(1));

    {
        AssetReadService service(&manager);
        AssetTaskId task_a = 0, task_b = 0, task_variant = 0;
        uint64 generation = 0;

        const AssetSubscriptionId world1 = service.Subscribe(model_identity, AnsiString("mdl4"), &task_a, &generation);
        const AssetSubscriptionId world2 = service.Subscribe(model_identity, AnsiString("mdl4"), &task_b);
        const AssetSubscriptionId variant = service.Subscribe(model_identity, AnsiString("mdl4-variant"), &task_variant);
        CHECK(world1 != 0 && world2 != 0 && variant != 0);
        CHECK(task_a == task_b && task_a != task_variant);
        CHECK(service.DispatchPending() == 2);
        CHECK(service.GetJobCount() == 2);

        AssetTaskSnapshot snapshot_a, snapshot_b, snapshot_variant;
        CHECK(WaitReady(service, world1, snapshot_a));
        CHECK(WaitReady(service, world2, snapshot_b));
        CHECK(WaitReady(service, variant, snapshot_variant));
        CHECK(snapshot_a.size == payload_size && snapshot_b.size == payload_size);
        CHECK(snapshot_a.data != nullptr
              && std::memcmp(snapshot_a.data, payload, payload_size) == 0);
        CHECK(snapshot_b.data != nullptr
              && std::memcmp(snapshot_b.data, payload, payload_size) == 0);
        CHECK(snapshot_variant.size == payload_size && snapshot_variant.data != nullptr);
        CHECK(snapshot_a.id == task_a && snapshot_variant.id == task_variant);
        CHECK(snapshot_a.generation == generation);
        CHECK(service.GetJobCount() == 0);

        CHECK(service.Cancel(world1));
        AssetTaskSnapshot remaining;
        CHECK(service.GetSubscriptionSnapshot(world2, remaining));
        CHECK(remaining.state == AssetTaskState::Ready && remaining.consumers == 1);
        CHECK(!service.GetSubscriptionSnapshot(world1, remaining));
        CHECK(service.Cancel(world2));
        CHECK(!service.GetSubscriptionSnapshot(world2, remaining));
        CHECK(service.GetBroker().GetTaskCount() == 1);

        const AssetSubscriptionId cancelled = service.Subscribe(retry_identity, AnsiString("mdl4"));
        CHECK(cancelled != 0 && service.DispatchPending() == 1);
        CHECK(service.Cancel(cancelled));
        CHECK(service.GetBroker().GetTaskCount() == 1);
        CHECK(WaitJobsDrained(service));
        CHECK(service.GetSubscriptionSnapshot(variant, remaining));
        CHECK(remaining.state == AssetTaskState::Ready);
        CHECK(service.Cancel(variant));
        CHECK(service.GetBroker().GetTaskCount() == 0);

        AssetTaskId before_task = task_variant;
        AssetTaskId retried_task = 0;
        uint64 retried_generation = 0;
        const AssetSubscriptionId retried = service.Subscribe(retry_identity, AnsiString("mdl4"),
                                                              &retried_task, &retried_generation);
        CHECK(retried != 0 && retried_task != before_task && retried_generation == 1);
        CHECK(service.DispatchPending() == 1);
        AssetTaskSnapshot retried_snapshot;
        CHECK(WaitReady(service, retried, retried_snapshot));
        CHECK(retried_snapshot.data != nullptr
              && retried_snapshot.size == retry_size
              && std::memcmp(retried_snapshot.data, retry_payload, retry_size) == 0);
        CHECK(service.Cancel(retried));

        const AssetSubscriptionId pending = service.Subscribe(retry_identity, AnsiString("mdl4"));
        CHECK(pending != 0 && service.GetBroker().GetTaskCount() == 1);
        service.Shutdown();
        CHECK(!service.IsAccepting());
        CHECK(service.GetBroker().GetTaskCount() == 0);
        CHECK(service.GetBroker().GetSubscriptionCount() == 0);
        CHECK(service.GetJobCount() == 0);
        service.Shutdown();
        CHECK(service.Subscribe(retry_identity, AnsiString("mdl4")) == 0);
    }

    manager.Stop();
    filesystem::FileDelete(model_path);
    filesystem::FileDelete(retry_path);
    filesystem::DeletePath(root);

    if (failures != 0)
        return 1;

    GLogInfo(u8"Asset read service: PASS");
    return 0;
}

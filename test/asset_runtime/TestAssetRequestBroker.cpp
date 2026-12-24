#include <hgl/asset/AssetRequestBroker.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstring>

using namespace hgl;
using namespace hgl::asset;

namespace
{
    struct SubmitCall
    {
        AssetTaskId task = 0;
        uint64 generation = 0;
        AnsiString identity;
        AnsiString variant;
    };

    class FakeExecutor final : public AssetRequestExecutor
    {
    public:
        ManagedArray<SubmitCall> calls;
        bool accept = true;

        bool Submit(AssetTaskId task, uint64 generation,
                    const AnsiString &identity, const AnsiString &variant) override
        {
            if (!accept)
                return false;

            SubmitCall *call = calls.Create();
            call->task = task;
            call->generation = generation;
            call->identity = identity;
            call->variant = variant;
            return true;
        }

        void Cancel(AssetTaskId, uint64) override {}
    };

    int g_failures = 0;

#define CHECK(expr)                                                               \
    do                                                                            \
    {                                                                             \
        if (!(expr))                                                              \
        {                                                                         \
            GLogError(u8"broker check failed: %s (%s:%d)", #expr, __FILE__, __LINE__); \
            ++g_failures;                                                         \
        }                                                                         \
    } while (0)
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestAssetRequestBroker"));
    const AnsiString base(500, 'a');
    const AnsiString longA = base + AnsiString(":one");
    const AnsiString longB = base + AnsiString(":two");

    AssetRequestBroker broker;
    AssetTaskId task1 = 0, task2 = 0, task3 = 0, task4 = 0;
    uint64 generation = 0;

    const AssetSubscriptionId world1 = broker.Subscribe(longA, AnsiString("mdl4"), &task1, &generation);
    const AssetSubscriptionId world2 = broker.Subscribe(longA, AnsiString("mdl4"), &task4);
    const AssetSubscriptionId variantB = broker.Subscribe(longA, AnsiString("mdl4-repack"));
    const AssetSubscriptionId otherIdentity = broker.Subscribe(longB, AnsiString("mdl4"));
    const AssetSubscriptionId otherTask = broker.Subscribe(longA, AnsiString("mdl4"));

    AssetTaskId variantTask = 0, longBTask = 0;
    CHECK(broker.GetSubscriptionTask(variantB, variantTask));
    CHECK(broker.GetSubscriptionTask(otherIdentity, longBTask));
    CHECK(task1 == task4 && variantTask != task1 && longBTask != task1 && variantTask != longBTask);
    AssetTaskId otherTaskId = 0;
    CHECK(broker.GetSubscriptionTask(otherTask, otherTaskId) && otherTaskId == task1);
    CHECK(broker.GetTaskCount() == 3);
    CHECK(broker.GetSubscriptionCount() == 5);

    AssetTaskSnapshot snapshot;
    CHECK(broker.GetTask(task1, snapshot));
    CHECK(snapshot.identity == longA && snapshot.variant == AnsiString("mdl4"));
    CHECK(snapshot.consumers == 3);

    FakeExecutor executor;
    CHECK(broker.DispatchPending(&executor) == 3);
    CHECK(executor.calls.GetCount() == 3);
    CHECK(broker.DispatchPending(&executor) == 0);

    const AssetSubscriptionId lateWhileRunning = broker.Subscribe(longA, AnsiString("mdl4"));
    CHECK(broker.DispatchPending(&executor) == 0);
    CHECK(broker.GetSubscriptionSnapshot(lateWhileRunning, snapshot));
    CHECK(snapshot.state == AssetTaskState::Running && snapshot.consumers == 4);
    CHECK(broker.GetSubscriptionCount() == 6);

    AssetTaskId cancel_task = 0;
    uint64 cancel_generation = 0;
    CHECK(broker.Cancel(world1, &cancel_task, &cancel_generation));
    CHECK(cancel_task == 0 && cancel_generation == 0);
    CHECK(!broker.Cancel(world1));
    CHECK(!broker.GetSubscriptionTask(world1, task2));

    const void *bytes = "payload-bytes";
    const uint32 byte_count = 13;
    CHECK(!broker.Complete(task1, generation + 1, true, bytes, byte_count));
    CHECK(broker.Complete(task1, generation, false, bytes, byte_count));
    CHECK(broker.GetTask(task1, snapshot));
    CHECK(snapshot.state == AssetTaskState::Failed && snapshot.data == nullptr && snapshot.size == 0);

    const AssetSubscriptionId lateFailed = broker.Subscribe(longA, AnsiString("mdl4"), &task2);
    CHECK(task2 == task1);
    CHECK(broker.DispatchPending(&executor) == 0);
    CHECK(broker.GetSubscriptionSnapshot(lateFailed, snapshot));
    CHECK(snapshot.state == AssetTaskState::Failed && snapshot.consumers == 4);

    uint64 retry_generation = 0;
    CHECK(!broker.Retry(variantB, &retry_generation));
    CHECK(broker.Retry(world2, &retry_generation, &task2));
    CHECK(task2 == task1 && retry_generation == generation + 1);
    CHECK(!broker.Complete(task1, generation, true, bytes, byte_count));
    CHECK(broker.DispatchPending(&executor) == 1);
    CHECK(broker.GetSubscriptionSnapshot(lateFailed, snapshot));
    CHECK(snapshot.generation == retry_generation && snapshot.state == AssetTaskState::Running);

    CHECK(broker.Complete(task1, retry_generation, true, bytes, byte_count));
    AssetTaskSnapshot ready;
    CHECK(broker.GetSubscriptionSnapshot(lateFailed, ready));
    CHECK(ready.state == AssetTaskState::Ready && ready.size == byte_count);
    CHECK(ready.data != nullptr && std::memcmp(ready.data, bytes, byte_count) == 0);
    CHECK(!broker.Complete(task1, retry_generation, true, bytes, byte_count));
    CHECK(!broker.Retry(world2));

    const AssetSubscriptionId lateReady = broker.Subscribe(longA, AnsiString("mdl4"));
    CHECK(broker.GetSubscriptionSnapshot(lateReady, snapshot));
    CHECK(snapshot.state == AssetTaskState::Ready && snapshot.consumers == 5);
    CHECK(snapshot.data == ready.data && snapshot.size == byte_count);

    CHECK(broker.Cancel(lateFailed, &cancel_task, &cancel_generation));
    CHECK(broker.GetTask(task1, snapshot) && snapshot.state == AssetTaskState::Ready);
    CHECK(broker.Cancel(lateReady));
    CHECK(broker.Cancel(lateWhileRunning));
    CHECK(broker.Cancel(world2));
    CHECK(broker.Cancel(otherTask));
    CHECK(!broker.GetTask(task1, snapshot));
    CHECK(broker.GetSubscriptionCount() == 2);
    CHECK(!broker.Complete(task1, retry_generation, true, bytes, byte_count));

    CHECK(broker.Cancel(otherIdentity, &cancel_task, &cancel_generation));
    CHECK(cancel_task == longBTask && cancel_generation == 1);
    CHECK(!broker.GetTask(longBTask, snapshot));
    CHECK(!broker.Complete(longBTask, cancel_generation, true, bytes, byte_count));

    CHECK(broker.Cancel(variantB, &cancel_task, &cancel_generation));
    CHECK(cancel_task == variantTask && cancel_generation == 1);
    CHECK(!broker.Complete(variantTask, cancel_generation, false));
    CHECK(broker.GetTaskCount() == 0 && broker.GetSubscriptionCount() == 0);

    executor.accept = false;
    AssetTaskId rejectedTask = 0;
    uint64 rejectedGeneration = 0;
    const AssetSubscriptionId rejected = broker.Subscribe(AnsiString("reject"), AnsiString("v"), &rejectedTask, &rejectedGeneration);
    CHECK(broker.DispatchPending(&executor) == 1);
    CHECK(broker.GetSubscriptionSnapshot(rejected, snapshot));
    CHECK(snapshot.state == AssetTaskState::Failed);
    uint64 retryRejected = 0;
    CHECK(broker.Retry(rejected, &retryRejected));
    CHECK(retryRejected == rejectedGeneration + 1);
    executor.accept = true;
    CHECK(broker.DispatchPending(&executor) == 1);
    CHECK(broker.Complete(rejectedTask, retryRejected, true, nullptr, 0));
    CHECK(broker.GetSubscriptionSnapshot(rejected, snapshot));
    CHECK(snapshot.state == AssetTaskState::Ready && snapshot.data == nullptr && snapshot.size == 0);
    CHECK(broker.Cancel(rejected));
    CHECK(broker.GetTaskCount() == 0);

    if (g_failures != 0)
        return 1;

    GLogInfo(u8"Asset request broker: PASS");
    return 0;
}

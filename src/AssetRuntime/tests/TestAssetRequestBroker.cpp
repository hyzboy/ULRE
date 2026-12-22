#include <hgl/asset/AssetRequestBroker.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::asset;

int main()
{
    AssetRequestBroker broker;
    const AnsiString uri("model:chess");
    const AnsiString deviceA("gpu:A");
    const AnsiString deviceB("gpu:B");

    const AssetSubscriptionId world1 = broker.Subscribe(uri, deviceA);
    const AssetSubscriptionId world2 = broker.Subscribe(uri, deviceA);
    const AssetSubscriptionId otherGpu = broker.Subscribe(uri, deviceB);

    AssetTaskId task1 = 0, task2 = 0, task3 = 0;
    if(!broker.GetSubscriptionTask(world1, task1) || !broker.GetSubscriptionTask(world2, task2)
       || !broker.GetSubscriptionTask(otherGpu, task3)
       || task1 != task2 || task1 == task3 || broker.GetTaskCount() != 2)
        return 1;

    AssetTaskSnapshot snapshot;
    if(!broker.GetTask(task1, snapshot) || snapshot.consumers != 2)
        return 2;

    AssetTaskId cancel_task = 0;
    uint64 cancel_generation = 0;
    if(!broker.Cancel(world1, &cancel_task, &cancel_generation) || cancel_task != 0)
        return 3;
    if(!broker.GetTask(task1, snapshot) || snapshot.consumers != 1
       || snapshot.state != AssetTaskState::Pending)
        return 4;

    if(!broker.MarkRunning(task1, snapshot.generation)
       || !broker.Complete(task1, snapshot.generation, false))
        return 5;
    if(!broker.GetTask(task1, snapshot) || snapshot.state != AssetTaskState::Failed)
        return 6;

    uint64 old_generation = snapshot.generation;
    uint64 new_generation = 0;
    if(!broker.Retry(world2, &new_generation) || new_generation == old_generation)
        return 7;
    if(broker.Complete(task1, old_generation, true))
        return 8;
    if(!broker.MarkRunning(task1, new_generation)
       || !broker.Complete(task1, new_generation, true))
        return 9;

    if(!broker.Cancel(world2, &cancel_task, &cancel_generation))
        return 10;
    if(cancel_task != 0)
        return 11;

    if(!broker.Cancel(otherGpu, &cancel_task, &cancel_generation)
       || cancel_task != task3 || cancel_generation == 0)
        return 12;
    if(broker.Complete(task3, cancel_generation, true))
        return 13;

    GLogInfo(u8"Asset request broker: PASS");
    return 0;
}

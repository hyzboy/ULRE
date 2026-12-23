#include<hgl/ecs/core/WorldRetirementQueue.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/String.h>

using namespace hgl;
using namespace hgl::ecs;

static int retired = 0;
static bool ready = false;
static void Retire(void *payload) { if (payload) ++retired; }
static bool CanRetire(const void *) { return ready; }

int main()
{
    logger::InitLogger(OS_TEXT("TestWorldRetirementQueue"));
    WorldRetirementQueue queue;
    int owner_a = 0, owner_b = 0, payload = 0;
    if (queue.Submit(&owner_a, &payload, Retire, CanRetire) != true || queue.Pump()
        || queue.GetPendingCount() != 1u)
    {
        GLogError(u8"未完成条目不应退休");
        return 1;
    }
    ready = true;
    if (!queue.Pump() || retired != 1 || queue.GetPendingCount() != 0u || queue.Pump())
    {
        GLogError(u8"就绪条目应恰好退休一次");
        return 2;
    }
    if (!queue.Submit(&owner_b, &payload, Retire) || !queue.Submit(&owner_b, &payload, Retire))
        return 3;
    queue.CancelOwner(&owner_b);
    if (queue.GetPendingCount() != 0u || queue.Pump() || retired != 1)
    {
        GLogError(u8"取消所有者不得执行回调");
        return 4;
    }
    GLogInfo(u8"TestWorldRetirementQueue passed");
    return 0;
}

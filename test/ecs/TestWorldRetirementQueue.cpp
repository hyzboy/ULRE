#include<hgl/ecs/core/WorldRetirementQueue.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/String.h>
#include<hgl/type/Smart.h>

using namespace hgl;
using namespace hgl::ecs;

static int retired = 0;
static bool ready = false;
static void Retire(void *payload) { if (payload) ++retired; }
static bool CanRetire(const void *) { return ready; }

namespace
{
    int executed = 0;
    int destroyed = 0;

    class CountedPayload final : public WorldRetirementPayload
    {
    public:
        explicit CountedPayload(bool ready) : ready_(ready) {}
        ~CountedPayload() override { ++destroyed; }
        bool Ready() const override { return ready_; }
        void Execute() override { ++executed; ready_ = true; }
    private:
        bool ready_;
    };
}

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

    // 托管载荷：多个未就绪载荷都被保留；CancelOwner 不丢弃它们。
    SharedPtr<WorldRetirementPayload> blocked_a(new CountedPayload(false));
    SharedPtr<WorldRetirementPayload> blocked_b(new CountedPayload(false));
    SharedPtr<WorldRetirementPayload> ready_c(new CountedPayload(true));
    if (!queue.SubmitOwned(blocked_a) || !queue.SubmitOwned(blocked_b)
        || !queue.SubmitOwned(ready_c) || queue.GetPendingCount() != 3u)
        return 5;
    queue.CancelOwner(&owner_a);
    if (queue.GetPendingCount() != 3u)
    {
        GLogError(u8"CancelOwner 不得丢弃托管退休证据");
        return 6;
    }
    // 未就绪在前也不得阻塞后续就绪项；每次 Pump 只退休一项。
    if (!queue.Pump() || executed != 1 || queue.GetPendingCount() != 2u)
        return 7;
    if (queue.Pump() || queue.GetPendingCount() != 2u)
    {
        GLogError(u8"未就绪托管载荷应继续保留");
        return 8;
    }
    // ForceDrain：证明静默后强制执行全部剩余项（含未就绪），FIFO。
    if (!queue.ForceDrain() || executed != 3 || queue.GetPendingCount() != 0u)
        return 9;
    if (queue.ForceDrain() || queue.Pump())
        return 10;
    blocked_a = nullptr; blocked_b = nullptr; ready_c = nullptr;
    if (destroyed != 3)
    {
        GLogError(u8"托管载荷应在退休后随最后一个引用释放");
        return 11;
    }

    // 混合 FIFO：raw 在前、托管在后，ForceDrain 保持提交顺序。
    retired = 0; executed = 0;
    if (!queue.Submit(&owner_a, &payload, Retire))
        return 12;
    SharedPtr<WorldRetirementPayload> tail(new CountedPayload(false));
    if (!queue.SubmitOwned(tail) || !queue.ForceDrain()
        || retired != 1 || executed != 1 || queue.GetPendingCount() != 0u)
        return 13;

    GLogInfo(u8"TestWorldRetirementQueue passed");
    return 0;
}

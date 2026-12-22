#pragma once

#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>
#include <cstring>

namespace hgl::asset
{
    using AssetSubscriptionId = uint64;
    using AssetTaskId = uint64;

    enum class AssetTaskState : uint8_t
    {
        Pending = 0,
        Running,
        Ready,
        Failed,
        Cancelled
    };

    struct AssetTaskSnapshot
    {
        AssetTaskId          id = 0;
        uint64               generation = 0;
        AssetTaskState       state = AssetTaskState::Pending;
        int                  consumers = 0;
        AnsiString           identity;
        AnsiString           variant;
    };

    /**
     * Device-independent request ledger. A task is shared only when both logical
     * identity and variant match; cancellation of the last subscription requests
     * task cancellation, while stale generations can never complete a task.
     */
    class AssetRequestBroker
    {
    private:
        struct Task
        {
            AssetTaskId    id = 0;
            uint64         generation = 0;
            AssetTaskState state = AssetTaskState::Pending;
            int            consumers = 0;
            char           identity[384] = {};
            char           variant[384] = {};
        };
        struct Subscription
        {
            AssetSubscriptionId id = 0;
            AssetTaskId         task_id = 0;
            bool                cancelled = false;
        };

        ValueArray<Task>         tasks;
        ValueArray<Subscription> subscriptions;
        AssetTaskId              next_task_id = 1;
        AssetSubscriptionId      next_subscription_id = 1;

        Task *FindTask(AssetTaskId id);
        const Task *FindTask(AssetTaskId id)const;
        Subscription *FindSubscription(AssetSubscriptionId id);

    public:
        AssetRequestBroker() = default;
        AssetRequestBroker(const AssetRequestBroker &) = delete;
        AssetRequestBroker &operator=(const AssetRequestBroker &) = delete;

        AssetSubscriptionId Subscribe(const AnsiString &identity, const AnsiString &variant);
        bool Cancel(AssetSubscriptionId subscription,
                    AssetTaskId *out_cancel_task = nullptr,
                    uint64 *out_cancel_generation = nullptr);
        bool Retry(AssetSubscriptionId subscription, uint64 *out_new_generation = nullptr);
        bool MarkRunning(AssetTaskId task, uint64 generation);
        bool Complete(AssetTaskId task, uint64 generation, bool success);
        bool IsCurrent(AssetTaskId task, uint64 generation)const;
        bool GetTask(AssetTaskId task, AssetTaskSnapshot &out)const;
        bool GetSubscriptionTask(AssetSubscriptionId subscription, AssetTaskId &out_task)const;
        int GetTaskCount()const { return tasks.GetCount(); }
        void Clear();
    };
}//namespace hgl::asset

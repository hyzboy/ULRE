#pragma once

#include <hgl/type/ManagedArray.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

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

        /// Borrowed result bytes; valid until the task is retried, reclaimed or cleared.
        const void *         data = nullptr;
        uint32               size = 0;
    };

    /** Execution boundary for a request broker. Implementations own only the I/O task. */
    class AssetRequestExecutor
    {
    public:
        virtual ~AssetRequestExecutor() = default;
        virtual bool Submit(AssetTaskId task, uint64 generation,
                            const AnsiString &identity, const AnsiString &variant) = 0;
        virtual void Cancel(AssetTaskId task, uint64 generation) = 0;
    };

    /**
     * Device-independent request ledger. A task is shared by every active subscription
     * with the same complete identity and variant, including while it holds a terminal
     * result. Failed tasks are retried only explicitly. Cancelling the last subscription
     * reclaims the entry and requests cancellation only if work is still active.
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
            AnsiString     identity;
            AnsiString     variant;
            void *         data = nullptr;
            uint32         size = 0;

            Task() = default;
            Task(const Task &) = delete;
            Task &operator=(const Task &) = delete;
            ~Task();
            void ReleaseData();
        };
        struct Subscription
        {
            AssetSubscriptionId id = 0;
            AssetTaskId         task_id = 0;
        };

        ManagedArray<Task>      tasks;
        ValueArray<Subscription> subscriptions;
        AssetTaskId              next_task_id = 1;
        AssetSubscriptionId      next_subscription_id = 1;

        Task *FindTask(AssetTaskId id);
        const Task *FindTask(AssetTaskId id)const;
        int FindSubscription(AssetSubscriptionId id)const;
        int FindTaskIndex(AssetTaskId id)const;
        Task *FindSharedTask(const AnsiString &identity, const AnsiString &variant);
        bool CompleteTask(Task &task, bool success, const void *data, uint32 size);

    public:
        AssetRequestBroker() = default;
        AssetRequestBroker(const AssetRequestBroker &) = delete;
        AssetRequestBroker &operator=(const AssetRequestBroker &) = delete;

        AssetSubscriptionId Subscribe(const AnsiString &identity, const AnsiString &variant,
                                      AssetTaskId *out_task = nullptr,
                                      uint64 *out_generation = nullptr);
        bool Cancel(AssetSubscriptionId subscription,
                    AssetTaskId *out_cancel_task = nullptr,
                    uint64 *out_cancel_generation = nullptr);
        bool Retry(AssetSubscriptionId subscription, uint64 *out_new_generation = nullptr,
                   AssetTaskId *out_task = nullptr);
        int DispatchPending(AssetRequestExecutor *executor);
        bool MarkRunning(AssetTaskId task, uint64 generation);
        bool Complete(AssetTaskId task, uint64 generation, bool success,
                      const void *data = nullptr, uint32 size = 0);
        bool IsCurrent(AssetTaskId task, uint64 generation)const;
        bool GetTask(AssetTaskId task, AssetTaskSnapshot &out)const;
        bool GetSubscriptionTask(AssetSubscriptionId subscription, AssetTaskId &out_task)const;
        bool GetSubscriptionSnapshot(AssetSubscriptionId subscription, AssetTaskSnapshot &out)const;
        bool GetSubscriptionIdAt(int index, AssetSubscriptionId &out_subscription)const;
        int GetTaskCount()const { return tasks.GetCount(); }
        int GetSubscriptionCount()const { return subscriptions.GetCount(); }
        void Clear();
    };
}//namespace hgl::asset

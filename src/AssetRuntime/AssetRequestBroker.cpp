#include <hgl/asset/AssetRequestBroker.h>
#include <hgl/platform/Platform.h>

#include <cstring>

namespace hgl::asset
{
    namespace
    {
        bool SameText(const AnsiString &a, const AnsiString &b)
        {
            return a.Length() == b.Length()
                && (a.Length() == 0
                    || std::memcmp(a.c_str(), b.c_str(), static_cast<size_t>(a.Length())) == 0);
        }
    }

    AssetRequestBroker::Task::~Task()
    {
        ReleaseData();
    }

    void AssetRequestBroker::Task::ReleaseData()
    {
        if (data)
            hgl_free(data);
        data = nullptr;
        size = 0;
    }

    AssetRequestBroker::Task *AssetRequestBroker::FindTask(AssetTaskId id)
    {
        for (int i = 0; i < tasks.GetCount(); ++i)
            if (tasks[i]->id == id)
                return tasks[i];
        return nullptr;
    }

    const AssetRequestBroker::Task *AssetRequestBroker::FindTask(AssetTaskId id) const
    {
        for (int i = 0; i < tasks.GetCount(); ++i)
            if (tasks[i]->id == id)
                return tasks[i];
        return nullptr;
    }

    int AssetRequestBroker::FindSubscription(AssetSubscriptionId id) const
    {
        for (int i = 0; i < subscriptions.GetCount(); ++i)
            if (subscriptions[i].id == id)
                return i;
        return -1;
    }

    int AssetRequestBroker::FindTaskIndex(AssetTaskId id) const
    {
        for (int i = 0; i < tasks.GetCount(); ++i)
            if (tasks[i]->id == id)
                return i;
        return -1;
    }

    AssetRequestBroker::Task *AssetRequestBroker::FindSharedTask(const AnsiString &identity,
                                                                  const AnsiString &variant)
    {
        for (int i = 0; i < tasks.GetCount(); ++i)
        {
            Task *task = tasks[i];
            if (task->consumers > 0
                && SameText(task->identity, identity)
                && SameText(task->variant, variant))
                return task;
        }
        return nullptr;
    }

    AssetSubscriptionId AssetRequestBroker::Subscribe(const AnsiString &identity,
                                                       const AnsiString &variant,
                                                       AssetTaskId *out_task,
                                                       uint64 *out_generation)
    {
        Task *task = FindSharedTask(identity, variant);

        if (!task)
        {
            task = tasks.Create();
            task->id = next_task_id++;
            task->generation = 1;
            task->identity = identity;
            task->variant = variant;
        }

        ++task->consumers;

        Subscription sub;
        sub.id = next_subscription_id++;
        sub.task_id = task->id;
        subscriptions.Add(sub);

        if (out_task)
            *out_task = task->id;
        if (out_generation)
            *out_generation = task->generation;

        return sub.id;
    }

    bool AssetRequestBroker::Cancel(AssetSubscriptionId subscription_id,
                                    AssetTaskId *out_cancel_task,
                                    uint64 *out_cancel_generation)
    {
        const int sub_index = FindSubscription(subscription_id);
        if (sub_index < 0)
            return false;

        const AssetTaskId task_id = subscriptions[sub_index].task_id;
        subscriptions.Delete(sub_index);

        Task *task = FindTask(task_id);
        if (!task)
            return true;

        if (task->consumers > 0)
            --task->consumers;

        if (task->consumers > 0)
            return true;

        const bool active = task->state == AssetTaskState::Pending
                         || task->state == AssetTaskState::Running;

        if (active)
        {
            if (out_cancel_task)
                *out_cancel_task = task->id;
            if (out_cancel_generation)
                *out_cancel_generation = task->generation;
        }

        const int task_index = FindTaskIndex(task_id);
        if (task_index >= 0)
            tasks.DeleteOwnedElementAtPosition(task_index);
        return true;
    }

    bool AssetRequestBroker::Retry(AssetSubscriptionId subscription_id,
                                   uint64 *out_new_generation,
                                   AssetTaskId *out_task)
    {
        const int sub_index = FindSubscription(subscription_id);
        if (sub_index < 0)
            return false;

        Task *task = FindTask(subscriptions[sub_index].task_id);
        if (!task || task->state != AssetTaskState::Failed)
            return false;

        task->ReleaseData();
        ++task->generation;
        task->state = AssetTaskState::Pending;

        if (out_new_generation)
            *out_new_generation = task->generation;
        if (out_task)
            *out_task = task->id;
        return true;
    }

    int AssetRequestBroker::DispatchPending(AssetRequestExecutor *executor)
    {
        if (!executor)
            return 0;

        int dispatched = 0;
        for (int i = 0; i < tasks.GetCount(); ++i)
        {
            Task *task = tasks[i];
            if (task->state != AssetTaskState::Pending || task->consumers <= 0)
                continue;

            const AssetTaskId id = task->id;
            const uint64 generation = task->generation;
            const AnsiString identity = task->identity;
            const AnsiString variant = task->variant;
            task->state = AssetTaskState::Running;
            ++dispatched;

            if (!executor->Submit(id, generation, identity, variant))
            {
                if (Task *current = FindTask(id))
                {
                    if (current->generation == generation
                        && current->state == AssetTaskState::Running)
                    {
                        current->state = AssetTaskState::Failed;
                    }
                }
            }
        }
        return dispatched;
    }

    bool AssetRequestBroker::MarkRunning(AssetTaskId task_id, uint64 generation)
    {
        Task *task = FindTask(task_id);
        if (!task || task->generation != generation || task->state != AssetTaskState::Pending)
            return false;
        task->state = AssetTaskState::Running;
        return true;
    }

    bool AssetRequestBroker::CompleteTask(Task &task, bool success, const void *data, uint32 size)
    {
        if (!success)
        {
            task.ReleaseData();
            task.state = AssetTaskState::Failed;
            return true;
        }

        void *copy = nullptr;
        if (size > 0)
        {
            if (!data)
            {
                task.ReleaseData();
                task.state = AssetTaskState::Failed;
                return true;
            }

            copy = hgl_malloc(static_cast<size_t>(size));
            if (!copy)
            {
                task.ReleaseData();
                task.state = AssetTaskState::Failed;
                return true;
            }
            std::memcpy(copy, data, static_cast<size_t>(size));
        }

        task.ReleaseData();
        task.data = copy;
        task.size = size;
        task.state = AssetTaskState::Ready;
        return true;
    }

    bool AssetRequestBroker::Complete(AssetTaskId task_id, uint64 generation, bool success,
                                      const void *data, uint32 size)
    {
        Task *task = FindTask(task_id);
        if (!task || task->generation != generation || task->state != AssetTaskState::Running)
            return false;
        return CompleteTask(*task, success, data, size);
    }

    bool AssetRequestBroker::IsCurrent(AssetTaskId task_id, uint64 generation) const
    {
        const Task *task = FindTask(task_id);
        return task && task->generation == generation
            && task->state != AssetTaskState::Cancelled;
    }

    bool AssetRequestBroker::GetTask(AssetTaskId task_id, AssetTaskSnapshot &out) const
    {
        const Task *task = FindTask(task_id);
        if (!task)
            return false;

        out.id = task->id;
        out.generation = task->generation;
        out.state = task->state;
        out.consumers = task->consumers;
        out.identity = task->identity;
        out.variant = task->variant;
        out.data = task->data;
        out.size = task->size;
        return true;
    }

    bool AssetRequestBroker::GetSubscriptionTask(AssetSubscriptionId subscription_id,
                                                 AssetTaskId &out_task) const
    {
        const int sub_index = FindSubscription(subscription_id);
        if (sub_index < 0)
            return false;
        out_task = subscriptions[sub_index].task_id;
        return true;
    }

    bool AssetRequestBroker::GetSubscriptionSnapshot(AssetSubscriptionId subscription_id,
                                                     AssetTaskSnapshot &out) const
    {
        const int sub_index = FindSubscription(subscription_id);
        if (sub_index < 0)
            return false;
        return GetTask(subscriptions[sub_index].task_id, out);
    }

    bool AssetRequestBroker::GetSubscriptionIdAt(int index,
                                                  AssetSubscriptionId &out_subscription) const
    {
        if (index < 0 || index >= subscriptions.GetCount())
            return false;
        out_subscription = subscriptions[index].id;
        return true;
    }

    void AssetRequestBroker::Clear()
    {
        subscriptions.Clear();
        tasks.Clear();
    }
}//namespace hgl::asset

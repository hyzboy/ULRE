#include <hgl/asset/AssetRequestBroker.h>

namespace hgl::asset
{
    namespace
    {
        void CopyKey(char (&dst)[384], const AnsiString &src)
        {
            int len = src.Length();
            if(len > 383)
                len = 383;
            if(len > 0)
                std::memcpy(dst, src.c_str(), static_cast<size_t>(len));
            dst[len] = 0;
        }
    }
    AssetRequestBroker::Task *AssetRequestBroker::FindTask(AssetTaskId id)
    {
        for (Task &task : tasks)
            if (task.id == id)
                return &task;
        return nullptr;
    }

    const AssetRequestBroker::Task *AssetRequestBroker::FindTask(AssetTaskId id) const
    {
        for (const Task &task : tasks)
            if (task.id == id)
                return &task;
        return nullptr;
    }

    AssetRequestBroker::Subscription *AssetRequestBroker::FindSubscription(AssetSubscriptionId id)
    {
        for (Subscription &sub : subscriptions)
            if (sub.id == id)
                return &sub;
        return nullptr;
    }

    AssetSubscriptionId AssetRequestBroker::Subscribe(const AnsiString &identity, const AnsiString &variant)
    {
        Task *task = nullptr;
        for (Task &existing : tasks)
        {
            if (existing.identity[0] == identity.c_str()[0]
                && std::strcmp(existing.identity, identity.c_str()) == 0
                && std::strcmp(existing.variant, variant.c_str()) == 0
                && (existing.state == AssetTaskState::Pending || existing.state == AssetTaskState::Running))
            {
                task = &existing;
                break;
            }
        }

        if (!task)
        {
            Task created;
            created.id = next_task_id++;
            created.generation = 1;
            CopyKey(created.identity, identity);
            CopyKey(created.variant, variant);
            tasks.Add(created);
            task = &tasks[tasks.GetCount() - 1];
        }

        ++task->consumers;
        Subscription sub;
        sub.id = next_subscription_id++;
        sub.task_id = task->id;
        subscriptions.Add(sub);
        return sub.id;
    }

    bool AssetRequestBroker::Cancel(AssetSubscriptionId subscription_id,
                                    AssetTaskId *out_cancel_task,
                                    uint64 *out_cancel_generation)
    {
        Subscription *sub = FindSubscription(subscription_id);
        if (!sub || sub->cancelled)
            return false;
        Task *task = FindTask(sub->task_id);
        if (!task)
            return false;

        sub->cancelled = true;
        if (task->consumers > 0)
            --task->consumers;
        if (task->consumers == 0
            && (task->state == AssetTaskState::Pending || task->state == AssetTaskState::Running))
        {
            task->state = AssetTaskState::Cancelled;
            if (out_cancel_task)
                *out_cancel_task = task->id;
            if (out_cancel_generation)
                *out_cancel_generation = task->generation;
        }
        return true;
    }

    bool AssetRequestBroker::Retry(AssetSubscriptionId subscription_id, uint64 *out_new_generation)
    {
        Subscription *sub = FindSubscription(subscription_id);
        if (!sub || sub->cancelled)
            return false;
        Task *task = FindTask(sub->task_id);
        if (!task || task->state != AssetTaskState::Failed)
            return false;

        ++task->generation;
        task->state = AssetTaskState::Pending;
        if (out_new_generation)
            *out_new_generation = task->generation;
        return true;
    }

    bool AssetRequestBroker::MarkRunning(AssetTaskId task_id, uint64 generation)
    {
        Task *task = FindTask(task_id);
        if (!task || !IsCurrent(task_id, generation) || task->state != AssetTaskState::Pending)
            return false;
        task->state = AssetTaskState::Running;
        return true;
    }

    bool AssetRequestBroker::Complete(AssetTaskId task_id, uint64 generation, bool success)
    {
        Task *task = FindTask(task_id);
        if (!task || !IsCurrent(task_id, generation) || task->state != AssetTaskState::Running)
            return false;
        task->state = success ? AssetTaskState::Ready : AssetTaskState::Failed;
        return true;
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
        out.identity = AnsiString(task->identity);
        out.variant = AnsiString(task->variant);
        return true;
    }

    bool AssetRequestBroker::GetSubscriptionTask(AssetSubscriptionId subscription_id, AssetTaskId &out_task) const
    {
        for (const Subscription &sub : subscriptions)
        {
            if (sub.id == subscription_id && !sub.cancelled)
            {
                out_task = sub.task_id;
                return true;
            }
        }
        return false;
    }

    void AssetRequestBroker::Clear()
    {
        tasks.Clear();
        subscriptions.Clear();
    }
}//namespace hgl::asset

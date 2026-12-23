#pragma once

#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::ecs
{
    /// World-owned deferred retirement. Payloads must outlive their owner; CancelOwner
    /// removes pending callbacks before that owner is destroyed.
    class WorldRetirementQueue
    {
    public:
        using ExecuteFn = void (*)(void *payload);
        using ReadyFn = bool (*)(const void *payload);

        bool Submit(void *owner, void *payload, ExecuteFn execute, ReadyFn ready = nullptr)
        {
            if (!owner || !payload || !execute)
                return false;
            const int index = tasks_.GetCount();
            if (!tasks_.Resize(index + 1))
                return false;
            Task &task = tasks_[index];
            task.owner = owner;
            task.payload = payload;
            task.execute = execute;
            task.ready = ready;
            return true;
        }

        /// Returns true when at least one completed item was retired. One item is
        /// retired per pass to bound callback work and avoid re-entrant queue growth.
        bool Pump()
        {
            if (pumping_)
                return false;
            pumping_ = true;
            bool retired = false;
            for (int i = 0; i < tasks_.GetCount(); ++i)
            {
                Task &task = tasks_[i];
                if (task.ready && !task.ready(task.payload))
                    continue;
                const ExecuteFn execute = task.execute;
                void *payload = task.payload;
                tasks_.Delete(i);
                execute(payload);
                retired = true;
                break;
            }
            pumping_ = false;
            return retired;
        }

        /// Cancel before destroying the callback owner. Never executes payloads.
        void CancelOwner(void *owner)
        {
            for (int i = tasks_.GetCount() - 1; i >= 0; --i)
                if (tasks_[i].owner == owner)
                    tasks_.Delete(i);
        }

        uint32_t GetPendingCount() const { return static_cast<uint32_t>(tasks_.GetCount()); }

    private:
        struct Task
        {
            void *owner = nullptr;
            void *payload = nullptr;
            ExecuteFn execute = nullptr;
            ReadyFn ready = nullptr;
        };

        ValueArray<Task> tasks_;
        bool pumping_ = false;
    };
}

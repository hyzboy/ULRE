#pragma once

#include <hgl/type/ManagedArray.h>
#include <hgl/type/Smart.h>
#include <cstdint>

namespace hgl::ecs
{
    /// Owned retirement work. Unlike a raw callback, the payload keeps everything
    /// it needs alive and can be retained until the world has proven quiescence.
    class WorldRetirementPayload
    {
    public:
        virtual ~WorldRetirementPayload() = default;
        virtual bool Ready() const { return true; }
        virtual void Execute() = 0;
    };

    /// World-owned deferred retirement. Raw payloads are non-owning and must outlive
    /// their owner; managed payloads carry their own ownership and are never dropped
    /// by CancelOwner. ForceDrain is only for a proven quiescent/lost world close.
    class WorldRetirementQueue
    {
    public:
        using ExecuteFn = void (*)(void *payload);
        using ReadyFn = bool (*)(const void *payload);

        bool Submit(void *owner, void *payload, ExecuteFn execute, ReadyFn ready = nullptr)
        {
            if (!owner || !payload || !execute)
                return false;
            Task *task = tasks_.Create();
            if (!task)
                return false;
            task->owner = owner;
            task->payload = payload;
            task->execute = execute;
            task->ready = ready;
            return true;
        }

        bool SubmitOwned(const hgl::SharedPtr<WorldRetirementPayload> &payload)
        {
            if (!payload)
                return false;
            Task *task = tasks_.Create();
            if (!task)
                return false;
            task->owned = payload;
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
                Task *task = tasks_[i];
                if (!task)
                    continue;
                if (task->owned)
                {
                    if (!task->owned->Ready())
                        continue;

                    const hgl::SharedPtr<WorldRetirementPayload> owned = task->owned;
                    tasks_.DeleteOwnedElementAtPosition(i);
                    owned->Execute();
                    retired = true;
                    break;
                }

                if (task->ready && !task->ready(task->payload))
                    continue;
                const ExecuteFn execute = task->execute;
                void *payload = task->payload;
                tasks_.DeleteOwnedElementAtPosition(i);
                execute(payload);
                retired = true;
                break;
            }
            pumping_ = false;
            return retired;
        }

        /// Execute all retained work after quiescence/device-loss has been proven,
        /// including items whose readiness could not be observed. FIFO order is kept.
        bool ForceDrain()
        {
            if (pumping_)
                return false;
            pumping_ = true;
            bool retired = false;
            while (tasks_.GetCount() > 0)
            {
                Task *task = tasks_[0];
                if (!task)
                {
                    tasks_.DeleteOwnedElementAtPosition(0);
                    continue;
                }
                if (task->owned)
                {
                    const hgl::SharedPtr<WorldRetirementPayload> owned = task->owned;
                    tasks_.DeleteOwnedElementAtPosition(0);
                    owned->Execute();
                }
                else
                {
                    const ExecuteFn execute = task->execute;
                    void *payload = task->payload;
                    tasks_.DeleteOwnedElementAtPosition(0);
                    if (execute)
                        execute(payload);
                }
                retired = true;
            }
            pumping_ = false;
            return retired;
        }

        /// Cancel raw callbacks before destroying their owner. Never executes or drops
        /// managed evidence; those carry their own lifetime and are drained by close.
        void CancelOwner(void *owner)
        {
            for (int i = tasks_.GetCount() - 1; i >= 0; --i)
            {
                const Task *task = tasks_[i];
                if (task && !task->owned && task->owner == owner)
                    tasks_.DeleteOwnedElementAtPosition(i);
            }
        }

        uint32_t GetPendingCount() const { return static_cast<uint32_t>(tasks_.GetCount()); }

    private:
        struct Task
        {
            void *owner = nullptr;
            void *payload = nullptr;
            ExecuteFn execute = nullptr;
            ReadyFn ready = nullptr;
            hgl::SharedPtr<WorldRetirementPayload> owned;
        };

        ManagedArray<Task> tasks_;
        bool pumping_ = false;
    };
}

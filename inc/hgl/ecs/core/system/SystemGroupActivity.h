#pragma once

#include <hgl/ecs/core/system/SystemSchedule.h>
#include <hgl/type/UnorderedMap.h>

namespace hgl::ecs
{
    /**
     * 每世界的通用系统组活动计数与安装状态。
     * 键为不透明 SystemGroupKey；具体组枚举/组名/组件映射由上层策略维护。
     */
    class SystemGroupActivity
    {
        struct GroupState
        {
            uint32_t component_count = 0;
            bool installed = false;
        };

        UnorderedMap<uint32_t, GroupState> states;

        GroupState *FindState(const SystemGroupKey group)
        {
            return group.IsNone() ? nullptr : states.GetValuePointerByKey(group.Value());
        }

        const GroupState *FindState(const SystemGroupKey group) const
        {
            return group.IsNone() ? nullptr : states.GetValuePointerByKey(group.Value());
        }

    public:
        void Add(const SystemGroupKey group)
        {
            if (group.IsNone())
                return;

            ++states[group.Value()].component_count;
        }

        bool Remove(const SystemGroupKey group)
        {
            GroupState *state = FindState(group);
            if (!state)
                return true;

            if (state->component_count > 0)
                --state->component_count;

            return state->component_count == 0;
        }

        bool IsInstalled(const SystemGroupKey group) const
        {
            const GroupState *state = FindState(group);
            return state && state->installed;
        }

        void MarkInstalled(const SystemGroupKey group)
        {
            if (group.IsNone())
                return;

            states[group.Value()].installed = true;
        }

        void Reset()
        {
            states.Clear();
        }
    };
}

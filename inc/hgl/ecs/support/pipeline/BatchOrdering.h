#pragma once

#include <hgl/type/ValueArray.h>

namespace hgl::ecs
{
    namespace pass_prepare
    {
        /// Stable insertion sort over HGL values using an existing comparator.
        /// Equal keys keep their original relative order (only strictly-less
        /// elements move before the current value).
        template<typename T, typename Less>
        inline void StableSortValueArray(ValueArray<T> &values, const Less &less)
        {
            const int count = values.GetCount();
            for (int i = 1; i < count; ++i)
            {
                const T value = values[i];
                int insert_at = i;
                while (insert_at > 0 && less(value, values[insert_at - 1]))
                {
                    values[insert_at] = values[insert_at - 1];
                    --insert_at;
                }
                values[insert_at] = value;
            }
        }
    }//namespace pass_prepare
}//namespace hgl::ecs

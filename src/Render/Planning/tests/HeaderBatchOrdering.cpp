#include <hgl/render/planning/BatchOrdering.h>

bool CheckPlanningBatchOrdering()
{
    hgl::ValueArray<int> values;
    values.Add(3);
    values.Add(1);
    values.Add(2);
    values.Add(1);
    hgl::ecs::pass_prepare::StableSortValueArray(values, [](int a, int b) { return a < b; });
    return values.GetCount() == 4 && values[0] == 1 && values[1] == 1 && values[2] == 2 && values[3] == 3;
}

#include <hgl/log/Log.h>

bool CheckPlanningBatchOrdering();
bool CheckPlanningBatchPlanning();
bool CheckPlanningMaterialSelectionFacts();
bool CheckPlanningMaterialSelectionPolicy();
bool CheckPlanningRenderPassSlot();
bool CheckPlanningRenderStrategyTable();
bool CheckPlanningPassPlan();
bool CheckPlanningBoundingVolumeCull();

int main()
{
    struct Check
    {
        const char *name;
        bool (*run)();
    };
    const Check checks[] = {
        {"BatchOrdering", &CheckPlanningBatchOrdering},
        {"BatchPlanning", &CheckPlanningBatchPlanning},
        {"MaterialSelectionFacts", &CheckPlanningMaterialSelectionFacts},
        {"MaterialSelectionPolicy", &CheckPlanningMaterialSelectionPolicy},
        {"RenderPassSlot", &CheckPlanningRenderPassSlot},
        {"RenderStrategyTable", &CheckPlanningRenderStrategyTable},
        {"PassPlan", &CheckPlanningPassPlan},
        {"BoundingVolumeCull", &CheckPlanningBoundingVolumeCull},
    };

    for (const Check &check : checks)
    {
        if (!check.run())
        {
            GLogError(u8"[RenderPlanningStandalone] %s 失败", check.name);
            return 1;
        }
    }

    GLogInfo(u8"[RenderPlanningStandalone] 七个独立头闭包与纯规划回归通过");
    return 0;
}

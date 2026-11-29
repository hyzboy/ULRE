#ifndef CULL_DIAGNOSTIC_STAGE_GLSL
#define CULL_DIAGNOSTIC_STAGE_GLSL

#define CULL_DIAGNOSTIC_STAGE_S3_ENTITY_FRUSTUM 3u
#define CULL_DIAGNOSTIC_STAGE_S4_PART_FRUSTUM 4u
#define CULL_DIAGNOSTIC_STAGE_S5_PART_HIZ 5u
#define CULL_DIAGNOSTIC_STAGE_S6_MESHLET_FRUSTUM 6u
#define CULL_DIAGNOSTIC_STAGE_S7_MESHLET_CONE 7u
#define CULL_DIAGNOSTIC_STAGE_S8_MESHLET_HIZ 8u

bool cull_diagnostic_stage_active(const uint arena_flags, const uint stage)
{
    if ((arena_flags & MODEL_EXPANSION_FLAG_CULL_BYPASS) != 0u)
        return false;
    if ((arena_flags & MODEL_EXPANSION_FLAG_DIAGNOSTIC_CUMULATIVE) != 0u)
    {
        const uint target_stage =
            (arena_flags >> MODEL_EXPANSION_FLAG_DIAGNOSTIC_STAGE_SHIFT)
            & MODEL_EXPANSION_FLAG_DIAGNOSTIC_STAGE_MASK;
        return stage <= target_stage;
    }
    if ((arena_flags & MODEL_EXPANSION_FLAG_DIAGNOSTIC_ISOLATED) != 0u)
    {
        const uint target_stage =
            (arena_flags >> MODEL_EXPANSION_FLAG_DIAGNOSTIC_STAGE_SHIFT)
            & MODEL_EXPANSION_FLAG_DIAGNOSTIC_STAGE_MASK;
        return stage == target_stage;
    }
    return true;
}

#endif

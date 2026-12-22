#include <hgl/render/planning/BoundingVolumeCull.h>
#include <cmath>

bool CheckPlanningBoundingVolumeCull()
{
    using namespace hgl::render::planning;
    const glm::mat4 identity(1.0f);
    const glm::mat4 zero(0.0f);
    glm::mat4 scaled(1.0f);
    scaled[0][0] = 4.0f;
    scaled[1][1] = 2.0f;
    scaled[2][2] = 8.0f;

    if (std::fabs(GetMaxWorldScale(identity) - 1.0f) > 1e-5f)
        return false;
    if (std::fabs(GetMaxWorldScale(zero) - 1.0f) > 1e-5f
        || GetMaxWorldScaleRaw(zero) != 0.0f)
        return false;
    if (std::fabs(ToWorldBoundingRadius(2.0f, scaled) - 16.0f) > 1e-5f)
        return false;

    const glm::vec3 extents = ToWorldAABBExtents(glm::vec3(1.0f), scaled);
    return std::fabs(extents.x - 4.0f) < 1e-5f
        && std::fabs(extents.y - 2.0f) < 1e-5f
        && std::fabs(extents.z - 8.0f) < 1e-5f;
}

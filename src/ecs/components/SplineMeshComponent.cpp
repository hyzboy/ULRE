#include <hgl/ecs/components/SplineMeshComponent.h>

namespace hgl::ecs
{
    void SplineMeshComponent::OnDetach()
    {
        enabled = false;
        published_revision = 0u;
        status_reason = SplineMeshStatusReason::Disabled;
    }
}

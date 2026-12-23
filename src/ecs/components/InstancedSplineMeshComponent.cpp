#include <hgl/ecs/components/InstancedSplineMeshComponent.h>

namespace hgl::ecs
{
    void InstancedSplineMeshComponent::OnDetach()
    {
        enabled = false;
        published_revision = 0u;
        status_reason = SplineMeshStatusReason::Disabled;
    }
}

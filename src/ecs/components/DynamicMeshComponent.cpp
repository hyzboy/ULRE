#include <hgl/ecs/components/DynamicMeshComponent.h>

namespace hgl::ecs
{
    void DynamicMeshComponent::OnDetach()
    {
        enabled = false;
        published_revision = 0u;
    }
}

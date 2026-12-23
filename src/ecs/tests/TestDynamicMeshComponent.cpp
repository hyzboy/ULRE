#include <hgl/ecs/components/DynamicMeshComponent.h>
#include <hgl/log/Log.h>
#include <cmath>

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene;

namespace
{
    int checks = 0;
    int failed = 0;

    void Check(bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"[FAIL] %s", what);
        }
    }

    DynamicMeshVertex Vertex(float x)
    {
        DynamicMeshVertex v{};
        v.position[0] = x;
        return v;
    }
}

int main()
{
    DynamicMeshComponent component;
    const DynamicMeshVertex triangle[3] = { Vertex(0.0f), Vertex(1.0f), Vertex(0.0f) };
    const uint32_t indices[3] = { 0u, 1u, 2u };
    const uint32_t bad_indices[3] = { 0u, 1u, 3u };
    Check(ComponentTypeOf<DynamicMeshComponent>::value == ComponentType::DynamicMesh, "type tag");
    Check(kComponentTypeTable[static_cast<uint32_t>(ComponentType::DynamicMesh)].gpu_row_bytes == 0u, "CPU-only row");
    Check(component.Set(triangle, 3u, indices, 3u) == DynamicMeshStatus::Ok, "valid set");
    const uint64_t revision = component.requested_revision;
    const DynamicMeshVertex *data = component.data.GetVertices();
    Check(component.Set(triangle, 3u, bad_indices, 3u) == DynamicMeshStatus::IndexOutOfRange, "bad index rejected");
    Check(component.requested_revision == revision && component.data.GetVertices() == data, "bad set atomic");
    Check(component.Set(triangle, 1u, indices, 3u) == DynamicMeshStatus::IndexOutOfRange, "short vertex set rejected");
    Check(component.Set(nullptr, 3u, indices, 3u) == DynamicMeshStatus::NullVertices, "null vertex set rejected");
    Check(component.requested_revision == revision && component.data.GetVertexCount() == 3u, "all failures preserve previous");
    DynamicMeshVertex bad_triangle[3] = { Vertex(0.0f), Vertex(1.0f), Vertex(0.0f) };
    bad_triangle[1].color[0] = INFINITY;
    Check(component.Set(bad_triangle, 3u, indices, 3u) == DynamicMeshStatus::NonFiniteVertex, "non finite set rejected");
    Check(component.requested_revision == revision, "non finite preserves revision");
    const DynamicMeshPart part{ triangle, 3u, indices, 3u, { 2.0f, 0.0f, 0.0f } };
    Check(component.Merge(&part, 1u) == DynamicMeshStatus::Ok, "merge succeeds");
    Check(component.data.GetVertices()[0].position[0] == 2.0f && component.data.GetRevision() == 2u, "merge translates and commits");
    Check(component.Clear() == DynamicMeshStatus::Ok && component.IsEmpty(), "empty clears geometry");
    Check(component.Clear() == DynamicMeshStatus::Ok && component.data.GetRevision() == 4u, "empty set is valid snapshot");
    component.OnDetach();
    Check(!component.enabled && component.published_revision == 0u && component.IsEmpty(), "detach withdraws publication");
    GLogInfo(u8"[TestDynamicMeshComponent] checks=%d failed=%d", checks, failed);
    return failed == 0 ? 0 : 1;
}

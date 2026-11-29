#include <hgl/ecs/support/cull/CullDiagnosticIdentityMap.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    CullDiagnosticIdentityMap map;

    CullDiagnosticIdentity a{
        3u, 2u, 7u, 11u, 25u, 1u, 4u, 99u
    };
    CullDiagnosticIdentity b = a;
    b.instance_row = 2u;

    const uint32_t row_a = map.Register(a);
    const uint32_t row_a_duplicate = map.Register(a);
    const uint32_t row_b = map.Register(b);

    if (row_a == 0u
        || row_a_duplicate != row_a
        || row_b == 0u
        || row_b == row_a
        || map.GetCount() != 2u)
    {
        GLogError(u8"Cull diagnostic identity map registration failed");
        return 1;
    }

    CullDiagnosticIdentity resolved;
    if (!map.Resolve(row_a, resolved)
        || resolved != a
        || !map.Resolve(row_b, resolved)
        || resolved != b)
    {
        GLogError(u8"Cull diagnostic identity map resolution failed");
        return 2;
    }

    uint32_t found = 0u;
    if (!map.Find(b, found) || found != row_b)
    {
        GLogError(u8"Cull diagnostic identity map lookup failed");
        return 3;
    }

    CullDiagnosticIdentity invalid = a;
    invalid.geometry_id = 0u;
    if (map.Register(invalid) !=
        CullDiagnosticIdentityMap::kInvalidIdentityRow)
    {
        GLogError(u8"Cull diagnostic identity map accepted invalid identity");
        return 4;
    }

    map.Clear();
    if (map.GetCount() != 0u
        || map.Resolve(row_a, resolved))
    {
        GLogError(u8"Cull diagnostic identity map clear failed");
        return 5;
    }

    GLogInfo(u8"TestCullDiagnosticIdentityMap: all checks passed");
    return 0;
}

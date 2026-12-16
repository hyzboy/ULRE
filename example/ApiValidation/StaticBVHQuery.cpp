// StaticBVHQuery —— 通用静态 AABB BVH 的独立 CPU 示例（无需 Vulkan）。
//
// 展示 CMMath 的可复用空间索引：
//   1. 把一组有限 AABB 建树，查询与给定区域相交的原始 ID；
//   2. 与逐项线性扫描对拍，并打印节点访问数；
//   3. 构造 100000 个质心完全相同的包围盒，验证重复键仍保持对数树高。
//
// 运行：StaticBVHQuery；退出码 0 = 全部判据通过。

#include<hgl/math/spatial/StaticBVH.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/ValueArray.h>
#include<cmath>

using namespace hgl;
using namespace hgl::math;
using namespace hgl::math::spatial;

namespace
{
    Bounds3f Stamp(const float x, const float y, const float z, const float radius)
    {
        Bounds3f bounds;
        MakeBounds3f(glm::vec3(x - radius, y - radius, z - radius),
                     glm::vec3(x + radius, y + radius, z + radius), bounds);
        return bounds;
    }

    bool SameSet(const ValueArray<uint32_t> &actual, const ValueArray<uint8_t> &expected)
    {
        int expected_count = 0;
        for (int i = 0; i < expected.GetCount(); ++i)
            if (expected[i] != 0u)
                ++expected_count;
        if (actual.GetCount() != expected_count)
            return false;

        ValueArray<uint8_t> seen;
        for (int i = 0; i < expected.GetCount(); ++i)
            seen.Add(0u);

        for (int i = 0; i < actual.GetCount(); ++i)
        {
            const uint32_t id = actual[i];
            if (id >= static_cast<uint32_t>(expected.GetCount()) || seen[id] != 0u
             || expected[id] == 0u)
                return false;
            seen[id] = 1u;
        }
        return true;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("StaticBVHQuery"));

    constexpr uint32_t kCount = 4096u;
    ValueArray<Bounds3f> bounds;
    for (uint32_t i = 0u; i < kCount; ++i)
    {
        const float x = static_cast<float>(i % 64u) * 2.5f;
        const float y = static_cast<float>(i / 64u) * 2.0f;
        const float z = std::sin(static_cast<float>(i) * 0.13f) * 2.0f;
        bounds.Add(Stamp(x, y, z, 0.4f + static_cast<float>(i % 4u) * 0.15f));
    }

    StaticBVH tree;
    if (!tree.Build(bounds.GetData(), kCount, 4u))
    {
        GLogError(u8"StaticBVHQuery: build failed");
        return 1;
    }

    GLogInfo(u8"[StaticBVHQuery] items=%u nodes=%d depth=%u",
             kCount, tree.GetNodes().GetCount(), tree.GetTreeDepth());

    bool ok = true;
    for (uint32_t query = 0u; query < 8u && ok; ++query)
    {
        const Bounds3f region = Stamp(20.0f + static_cast<float>(query) * 12.0f,
                                      45.0f, 0.0f, 12.0f);
        ValueArray<uint32_t> actual;
        uint32_t visited = 0u;
        if (!tree.QueryIntersects(region, actual, &visited))
        {
            ok = false;
            break;
        }

        if (query == 0u)
        {
            // Report the first query separately; later queries only verify results.
            GLogInfo(u8"[StaticBVHQuery] region hits=%d visited_nodes=%u",
                     actual.GetCount(), visited);
        }

        ValueArray<uint8_t> expected;
        for (int i = 0; i < bounds.GetCount(); ++i)
            expected.Add(bounds[i].Intersects(region) ? 1u : 0u);
        ok = SameSet(actual, expected);
    }

    ValueArray<Bounds3f> identical;
    for (uint32_t i = 0u; i < 100000u; ++i)
        identical.Add(Stamp(7.0f, -11.0f, 3.0f, 1.0f));

    ok = tree.Build(identical.GetData(), 100000u, 4u) && ok;
    const uint32_t duplicate_depth = tree.GetTreeDepth();
    const int duplicate_nodes = tree.GetNodes().GetCount();
    ok = duplicate_depth <= 17u && duplicate_nodes <= 199999
      && tree.GetIndices().GetCount() == 100000 && ok;

    ValueArray<uint32_t> hits;
    ok = tree.QueryIntersects(Stamp(7.0f, -11.0f, 3.0f, 0.25f), hits) && ok;
    ok = hits.GetCount() == 100000 && ok;

    GLogInfo(u8"[StaticBVHQuery] duplicate_centroids=100000 nodes=%d depth=%u hits=%d result=%s",
             duplicate_nodes, duplicate_depth, hits.GetCount(), ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

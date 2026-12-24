#include<hgl/scene/render/DynamicMesh.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/DynamicMeshComponent.h>
#include<hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include<hgl/ecs/render/FamilyPresentationFacts.h>
#include<hgl/math/geometry/BoundingVolumes.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>

#include<climits>
#include<cmath>

using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }

    DynamicMeshVertex MakeVertex(float x, float y, float z, float r = 1.0f, float g = 1.0f, float b = 1.0f)
    {
        DynamicMeshVertex v{};
        v.position[0] = x;
        v.position[1] = y;
        v.position[2] = z;
        v.color[0] = r;
        v.color[1] = g;
        v.color[2] = b;
        v.color[3] = 1.0f;
        return v;
    }

    void TestFormat()
    {
        const GeometryVertexFormat format = CreateDynamicMeshVertexFormat();
        Check(format.GetCount() == 2u, "首版格式恰好两条顶点流");
        const auto *pos = format.Find(::hgl::render::VertexSemantic::Position);
        const auto *col = format.Find(::hgl::render::VertexSemantic::Color);
        Check(pos && pos->format == VK_FORMAT_R32G32B32_SFLOAT, "Position 流必须为 V3F");
        Check(col && col->format == VK_FORMAT_R32G32B32A32_SFLOAT, "Color 流必须为 V4F");
    }

    void TestQuarantinedVersionUseMode()
    {
        using Mode = hgl::ecs::DynamicMeshRenderPipeline::VersionUseMode;
        Check(!hgl::ecs::DynamicMeshRenderPipeline::IsVersionUseModeAvailable(Mode::Composite),
              "复合模式在隔离期必须不可选");
        Check(hgl::ecs::DynamicMeshRenderPipeline::IsVersionUseModeAvailable(Mode::PerItem),
              "逐项模式始终可用");

        hgl::ecs::DynamicMeshRenderPipeline pipeline(nullptr);
        Check(pipeline.GetVersionUseMode() == Mode::PerItem, "默认模式必须为逐项");
        Check(!pipeline.SetVersionUseMode(Mode::Composite), "复合模式请求必须被拒绝");
        Check(pipeline.GetVersionUseMode() == Mode::PerItem, "拒绝后模式保持逐项");
        Check(pipeline.SetVersionUseMode(Mode::PerItem), "逐项模式请求保持允许");
    }

    void TestTelemetryPolicy()
    {
        hgl::ecs::DynamicMeshRenderPipeline pipeline(nullptr);
        const hgl::ecs::DynamicMeshFrameTelemetry initial = pipeline.GetFrameTelemetry();
        Check(!pipeline.IsFrameTelemetryEnabled() && !initial.enabled,
              "诊断遥测必须默认关闭");
        Check(pipeline.SetFrameTelemetryEnabled(true) && pipeline.IsFrameTelemetryEnabled(),
              "未初始化流水线可显式开启诊断遥测");
        Check(pipeline.SetFrameTelemetryEnabled(false) && !pipeline.IsFrameTelemetryEnabled(),
              "诊断遥测可重新关闭");
    }

    void TestValidationAndAtomicSet()
    {
        const DynamicMeshVertex v[3] = {
            MakeVertex(0, 0, 0), MakeVertex(2, 0, 0), MakeVertex(0, 4, 0)
        };
        const uint32_t good_indices[3] = { 0, 1, 2 };

        DynamicMeshData data;
        Check(data.Set(v, 3, good_indices, 3) == DynamicMeshStatus::Ok, "合法三角形可发布");
        Check(data.GetRevision() == 1u, "成功发布版本递增");
        Check(data.GetVertexCount() == 3u && data.GetIndexCount() == 3u, "数量与发布一致");
        Check(data.GetBounds().aabb.GetMin().x == 0.0f && data.GetBounds().aabb.GetMax().y == 4.0f,
              "AABB 按顶点位置计算");

        const uint64_t revision = data.GetRevision();
        const uint32_t bad_indices[3] = { 0, 1, 3 };
        Check(DynamicMeshData::Validate(v, 3, bad_indices, 3) == DynamicMeshStatus::IndexOutOfRange,
              "索引越界被拒绝");
        Check(data.Set(v, 3, bad_indices, 3) == DynamicMeshStatus::IndexOutOfRange,
              "Set 返回索引越界");
        Check(data.GetRevision() == revision && data.GetIndexCount() == 3u, "失败不修改旧快照");

        const uint32_t not_triangle[2] = { 0, 1 };
        Check(data.Set(v, 3, not_triangle, 2) == DynamicMeshStatus::IndexCountNotTriangleMultiple,
              "索引数非3倍数被拒绝");
        Check(data.Set(v, 3, nullptr, 3) == DynamicMeshStatus::NullIndices, "空索引指针被拒绝");
        Check(data.Set(v, 0, nullptr, 3) == DynamicMeshStatus::IndexOutOfRange, "零顶点不可带索引");
        Check(data.Set(v, 3, nullptr, 0) == DynamicMeshStatus::OrphanVertices, "孤立方顶点不被当作空网格");

        DynamicMeshVertex nan_vertex[3] = { v[0], v[1], v[2] };
        nan_vertex[1].position[0] = NAN;
        Check(data.Set(nan_vertex, 3, good_indices, 3) == DynamicMeshStatus::NonFiniteVertex,
              "NaN 位置被拒绝");
        Check(data.GetRevision() == revision, "非法位置不推进版本");

        Check(data.Set(nullptr, 0, nullptr, 0) == DynamicMeshStatus::Ok, "空网格合法");
        Check(data.GetVertexCount() == 0u && data.GetIndexCount() == 0u, "空网格数量为零");
        Check(data.GetRevision() == revision + 1u, "空网格也产生新版本");
        Check(!data.GetBounds().aabb.IsValid(), "空网格无有效包围盒");
    }

    void TestMergeAndOverflow()
    {
        const DynamicMeshVertex part_a[3] = {
            MakeVertex(-1, 0, 0, 1, 0, 0), MakeVertex(0, 0, 0, 1, 0, 0), MakeVertex(0, 1, 0, 1, 0, 0)
        };
        const uint32_t indices_a[3] = { 0, 1, 2 };

        const DynamicMeshVertex part_b[3] = {
            MakeVertex(0, 0, 0, 0, 1, 0), MakeVertex(2, 0, 0, 0, 1, 0), MakeVertex(0, 2, 0, 0, 1, 0)
        };
        const uint32_t indices_b[3] = { 0, 2, 1 };

        DynamicMeshPart parts[2]{};
        parts[0].vertices = part_a;
        parts[0].vertex_count = 3;
        parts[0].indices = indices_a;
        parts[0].index_count = 3;
        parts[0].translation[0] = 10.0f;

        parts[1].vertices = part_b;
        parts[1].vertex_count = 3;
        parts[1].indices = indices_b;
        parts[1].index_count = 3;
        parts[1].translation[0] = -2.0f;
        parts[1].translation[1] = 5.0f;

        DynamicMeshData data;
        Check(data.Merge(parts, 2) == DynamicMeshStatus::Ok, "两个常规几何合并成功");
        Check(data.GetVertexCount() == 6u && data.GetIndexCount() == 6u, "合并数量为总和");
        Check(data.GetRevision() == 1u, "合并快照有版本");

        const DynamicMeshVertex *v = data.GetVertices();
        const uint32_t *i = data.GetIndices();
        Check(v[0].position[0] == 9.0f && v[3].position[0] == -2.0f && v[4].position[0] == 0.0f,
              "各部件位置按翻译进入统一空间");
        Check(v[0].color[0] == 1.0f && v[0].color[1] == 0.0f
              && v[3].color[0] == 0.0f && v[3].color[1] == 1.0f, "合并保留顶点属性");
        Check(i[0] == 0 && i[1] == 1 && i[2] == 2
              && i[3] == 3 && i[4] == 5 && i[5] == 4, "第二个部件索引加顶点基址且保持绕序");
        Check(data.GetBounds().aabb.GetMin().x == -2.0f
              && data.GetBounds().aabb.GetMax().x == 10.0f
              && data.GetBounds().aabb.GetMin().y == 0.0f
              && data.GetBounds().aabb.GetMax().y == 7.0f,
              "合并包围盒覆盖全部平移顶点");

        const uint64_t revision = data.GetRevision();
        DynamicMeshPart invalid = parts[0];
        const uint32_t bad_index[3] = { 0, 1, 7 };
        invalid.indices = bad_index;
        Check(data.Merge(&invalid, 1) == DynamicMeshStatus::IndexOutOfRange, "非法部件索引越界被拒绝");
        DynamicMeshPart nan_part = parts[0];
        nan_part.translation[0] = NAN;
        Check(data.Merge(&nan_part, 1) == DynamicMeshStatus::NonFiniteVertex, "非有限翻译被拒绝");
        Check(data.GetRevision() == revision && data.GetVertexCount() == 6u, "合并失败保留旧快照");

        DynamicMeshPart overflow = parts[0];
        overflow.vertex_count = UINT32_MAX;
        overflow.index_count = 0u;
        Check(data.Merge(&overflow, 1) == DynamicMeshStatus::TooManyElements, "单部件元素数上限被拒绝");

        Check(data.Merge(nullptr, 0) == DynamicMeshStatus::Ok, "零部件合并清为空快照");
        Check(data.GetVertexCount() == 0u && data.GetIndexCount() == 0u, "零部件结果为空");

        const uint64_t empty_rev = data.GetRevision();
        Check(data.Merge(nullptr, 1) == DynamicMeshStatus::PartOverflow, "空指针非零部件数被拒绝");
        Check(data.GetRevision() == empty_rev && data.GetVertexCount() == 0u, "非法部件列表保留旧快照");

        // 源索引基址非零：4 个源顶点中仅使用 1,2,3，合并到第二个部件后加输出顶点基址。
        const DynamicMeshVertex base_vertices[4] = {
            MakeVertex(0.0f, 0.0f, 0.0f, 0.1f, 0.1f, 0.1f),
            MakeVertex(1.0f, 0.0f, 0.0f, 0.2f, 0.2f, 0.2f),
            MakeVertex(2.0f, 0.0f, 0.0f, 0.3f, 0.3f, 0.3f),
            MakeVertex(3.0f, 0.0f, 0.0f, 0.4f, 0.4f, 0.4f),
        };
        const uint32_t base_indices[3] = { 1u, 2u, 3u };
        DynamicMeshPart base_part{};
        base_part.vertices = base_vertices;
        base_part.vertex_count = 4u;
        base_part.indices = base_indices;
        base_part.index_count = 3u;
        base_part.translation[0] = -5.0f;

        DynamicMeshPart base_parts[2] = { parts[0], base_part };
        Check(data.Merge(base_parts, 2u) == DynamicMeshStatus::Ok, "非零局部索引基址合并成功");
        const uint32_t *base_out = data.GetIndices();
        Check(data.GetVertexCount() == 7u && data.GetIndexCount() == 6u, "非零基址部件总数量正确");
        Check(base_out[0] == 0u && base_out[1] == 1u && base_out[2] == 2u
              && base_out[3] == 4u && base_out[4] == 5u && base_out[5] == 6u,
              "第二部件非零源索引加首个部件顶点基址且不重复偏移");
        Check(data.GetVertices()[3].color[3] == 1.0f
              && data.GetVertices()[6].position[0] == -2.0f,
              "非零基址部件属性与平移完整复制");

        // 平移后浮点上溢：必须拒绝并保留旧版本，不能发布含 Inf 的快照。
        const uint64_t base_rev = data.GetRevision();
        const DynamicMeshVertex large_vertex[3] = {
            MakeVertex(3.0e38f, 0.0f, 0.0f),
            MakeVertex(3.0e38f, 1.0f, 0.0f),
            MakeVertex(3.0e38f, 0.0f, 1.0f),
        };
        const uint32_t inf_indices[3] = { 0u, 1u, 2u };
        DynamicMeshPart inf_part{};
        inf_part.vertices = large_vertex;
        inf_part.vertex_count = 3u;
        inf_part.indices = inf_indices;
        inf_part.index_count = 3u;
        inf_part.translation[0] = 3.0e38f;
        Check(data.Merge(&inf_part, 1u) == DynamicMeshStatus::NonFiniteVertex, "平移后溢出为Inf被拒绝");
        Check(data.GetRevision() == base_rev && data.GetVertexCount() == 7u, "平移溢出保留旧快照");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestDynamicMeshContract"));
    TestFormat();
    TestQuarantinedVersionUseMode();
    TestTelemetryPolicy();
    TestValidationAndAtomicSet();
    TestMergeAndOverflow();

    hgl::ecs::ECSContext world("DynamicMeshFacts");
    hgl::ecs::DynamicMeshRenderPipeline pipeline(&world);
    hgl::ecs::Entity *entity = world.CreateEntity<hgl::ecs::Entity>("Facts");
    hgl::ecs::DynamicMeshComponent *component = entity
        ? entity->AddComponent<hgl::ecs::DynamicMeshComponent>() : nullptr;
    const DynamicMeshVertex vertices[3] = {
        MakeVertex(0.0f, 0.0f, 0.0f),
        MakeVertex(1.0f, 0.0f, 0.0f),
        MakeVertex(0.0f, 1.0f, 0.0f),
    };
    const uint32_t indices[3] = { 0u, 1u, 2u };
    Check(component != nullptr
          && component->Set(vertices, 3u, indices, 3u) == DynamicMeshStatus::Ok,
          "动态网格挂载组件可提交 CPU 版本");
    const hgl::ecs::ComponentRow::Identity identity = component
        ? component->GetIdentity(hgl::ecs::ComponentType::DynamicMesh)
        : hgl::ecs::ComponentRow::Identity{};
    Check(identity.IsValid() && pipeline.ObserveMountedComponent(identity),
          "动态网格挂载记录可观测");
    hgl::ecs::presentation::FamilyPresentationFacts fact{};
    Check(pipeline.GetPresentationFacts(identity, fact)
          && fact.family == hgl::ecs::presentation::PresentationFamily::DynamicMesh
          && fact.stable_id == identity.generation && fact.revision == 2u
          && fact.visible && !fact.drawable,
          "未同步 GPU 的挂载动态网格只发布可见不可绘制事实");
    if (entity)
        entity->RemoveComponent<hgl::ecs::DynamicMeshComponent>();
    hgl::ecs::presentation::FamilyPresentationFacts removed_fact{};
    Check(!pipeline.GetPresentationFacts(identity, removed_fact),
          "移除挂载动态网格后公共事实不再发布");
    ValueArray<hgl::ecs::presentation::FamilyPresentationFacts> facts;
    pipeline.CollectPresentationFacts(facts);
    Check(facts.IsEmpty(), "移除后不收集任何动态网格事实");
    ValueArray<hgl::ecs::presentation::FamilyPresentationFacts> candidates;
    hgl::ecs::presentation::BuildFamilyPresentationCandidates(
        ValueArray<hgl::ecs::presentation::FamilyPresentationFacts>{}, candidates);
    Check(candidates.IsEmpty(), "未就绪家庭事实不产生候选");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestDynamicMeshContract: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestDynamicMeshContract: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}

#include <hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <glm/glm.hpp>

using namespace hgl;
using namespace hgl::ecs;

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
            GLogError(u8"[TransformContract] FAIL: %s", what);
        }
        return ok;
    }

    bool Near(const glm::vec3 &a, const glm::vec3 &b, const float eps = 1e-4f)
    {
        return glm::distance(a, b) <= eps;
    }

    void TestRowAddressArithmetic()
    {
        TransformAssignmentBuffer tab(nullptr, 2, 4, 3);

        Check(tab.GetFrameEpoch() == 0u, "initial frame epoch is zero");
        Check(tab.GetDynamicBaseIndex() == 5u, "frame 0 dynamic base = 1 + static budget");
        Check(tab.GetPrevDynamicBaseIndex() == 8u, "frame 0 previous base = wrapped ring slot");
        Check(tab.GetModelExpansionBaseIndex() == 11u,
              "expansion base starts after identity + static + dynamic ring");
        Check(tab.GetModelExpansionPrevBaseIndex() == 11u + ULRE_MAX_VISIBLE_ENTITIES,
              "previous expansion segment follows current expansion segment");
        Check(tab.GetModelExpansionLateBaseIndex() == 11u + 2u * ULRE_MAX_VISIBLE_ENTITIES,
              "late expansion segment has its own slot slice");
        Check(tab.GetModelExpansionShadowBaseIndex() == 11u + 3u * ULRE_MAX_VISIBLE_ENTITIES,
              "shadow expansion segment has its own slot slice");

        uint32_t row = 0u;
        Check(tab.TryGetStaticRow(0u, row) && row == kFirstObjectL2WSlot,
              "static slot 0 maps to row 1");
        Check(tab.TryGetStaticRow(3u, row) && row == 4u, "last static slot maps to 1 + slot");
        Check(!tab.TryGetStaticRow(4u, row), "static slot beyond budget is rejected");
        Check(tab.TryGetDynamicRow(0u, row) && row == 5u, "dynamic slot 0 maps to current base");
        Check(tab.TryGetDynamicRow(2u, row) && row == 7u, "dynamic slot follows current base");
        Check(!tab.TryGetDynamicRow(3u, row), "dynamic slot beyond budget is rejected");
        Check(tab.TryGetPrevDynamicRow(0u, row) && row == 8u, "previous dynamic row maps to previous base");

        tab.SetFrameIndex(1u);
        Check(tab.GetFrameEpoch() == 1u, "frame entry advances epoch");
        Check(tab.GetDynamicBaseIndex() == 8u, "frame 1 dynamic base moves by dynamic budget");
        Check(tab.GetPrevDynamicBaseIndex() == 5u, "frame 1 previous base is frame 0");
        Check(tab.GetModelExpansionBaseIndex() == 11u + 4u * ULRE_MAX_VISIBLE_ENTITIES,
              "expansion base follows current frame slot");

        tab.SetFrameIndex(2u);
        Check(tab.GetFrameEpoch() == 2u && tab.GetDynamicBaseIndex() == 5u &&
              tab.GetPrevDynamicBaseIndex() == 8u,
              "ring wraps to frame 0 while epoch keeps increasing");

        tab.SetFrameIndex(2u);
        Check(tab.GetFrameEpoch() == 3u, "every frame entry advances epoch even for same ring index");
    }

    void TestUnreadyTransformRowsFailClosed()
    {
        ECSContext world("TransformContractUnready");
        Entity *unconfigured = world.CreateEntity<Entity>("Unconfigured");
        Entity *configured = world.CreateEntity<Entity>("Configured");
        Check(unconfigured != nullptr && configured != nullptr, "entities created");

        const TransformID id = world.Spatial().CreateTransform(configured->GetEntityID(), Mobility::Static);
        TransformAccessor tf = world.Spatial().GetTransform(id);
        Check(tf.IsValid(), "configured transform is live");
        tf.SetLocalPosition(glm::vec3(3.0f, 4.0f, 5.0f));

        auto system = world.RegisterSystem<TransformSystem>();
        Check(system != nullptr, "TransformSystem registered");
        if (!system)
            return;

        // No graphics context / L2W buffer: addresses must fail closed, never look like row 1.
        system->WriteEntityTransformRows();

        const EntityGPU *plain_row = world.EntityRenderState().EntityGPU().Row(unconfigured->GetEntityID());
        const EntityGPU *tf_row = world.EntityRenderState().EntityGPU().Row(configured->GetEntityID());
        Check(plain_row && plain_row->row[uint32_t(ComponentType::Transform)] == 0u &&
              plain_row->prev_transform_id == 0u,
              "genuinely unconfigured entity uses row 0 sentinel");
        Check(tf_row && tf_row->row[uint32_t(ComponentType::Transform)] == 0u &&
              tf_row->prev_transform_id == 0u,
              "configured transform with unready buffer is invalid, not identity fallback");
    }

    void TestHierarchyGenerationAndOrphaning()
    {
        ECSContext world("TransformContractHierarchy");

        Entity *ep = world.CreateEntity<Entity>("Parent");
        Entity *ec = world.CreateEntity<Entity>("Child");
        Entity *eg = world.CreateEntity<Entity>("Grandchild");
        Check(ep && ec && eg, "hierarchy entities created");

        const TransformID parent_id = world.Spatial().CreateTransform(ep->GetEntityID(), Mobility::Static);
        const TransformID child_id = world.Spatial().CreateTransform(ec->GetEntityID(), Mobility::Static);
        const TransformID grand_id = world.Spatial().CreateTransform(eg->GetEntityID(), Mobility::Static);

        TransformAccessor parent = world.Spatial().GetTransform(parent_id);
        TransformAccessor child = world.Spatial().GetTransform(child_id);
        TransformAccessor grand = world.Spatial().GetTransform(grand_id);
        Check(parent.IsValid() && child.IsValid() && grand.IsValid(), "live hierarchy handles valid");

        parent.SetLocalPosition(glm::vec3(10.0f, 0.0f, 0.0f));
        child.SetLocalPosition(glm::vec3(0.0f, 5.0f, 0.0f));
        grand.SetLocalPosition(glm::vec3(0.0f, 0.0f, 2.0f));
        child.SetParent(parent_id);
        grand.SetParent(child_id);

        Check(Near(glm::vec3(child.GetWorldMatrix()[3]), glm::vec3(10.0f, 5.0f, 0.0f)),
              "child composes parent world matrix");
        Check(Near(glm::vec3(grand.GetWorldMatrix()[3]), glm::vec3(10.0f, 5.0f, 2.0f)),
              "grandchild composes ancestor world matrices");

        const uint64_t child_version = child.GetVersion();
        const uint64_t grand_version = grand.GetVersion();
        const uint32_t live_before = world.Spatial().GetLiveTransformCount(false);

        world.DestroyEntity(ep->GetEntityID());

        Check(!parent.IsValid() && !world.Spatial().GetTransform(parent_id).IsValid(),
              "destroyed parent row generation invalidates old and new handles");
        Check(child.IsValid() && grand.IsValid(), "live children survive parent destruction");
        Check(child.GetParent() == INVALID_TRANSFORM_ID && grand.GetParent() == child_id,
              "direct child is orphaned while deeper hierarchy stays attached");
        Check(world.Spatial().GetLiveTransformCount(false) == live_before - 1u,
              "only parent slot is released");

        Check(child.GetVersion() > child_version && grand.GetVersion() > grand_version,
              "orphaning bumps child and descendant versions for re-upload");
        Check(child.IsDirty() && grand.IsDirty(), "orphaning marks subtree dirty");
        Check(Near(glm::vec3(child.GetWorldMatrix()[3]), glm::vec3(0.0f, 5.0f, 0.0f)),
              "orphaned child evaluates from its own local transform");
        Check(Near(glm::vec3(grand.GetWorldMatrix()[3]), glm::vec3(0.0f, 5.0f, 2.0f)),
              "grandchild follows orphaned child");

        // A freed row id must be rejected as a new parent rather than masking a stale matrix.
        child.SetParent(parent_id);
        Check(child.GetParent() == INVALID_TRANSFORM_ID,
              "dead parent handle is rejected and hierarchy stays unchanged");

        Entity *er = world.CreateEntity<Entity>("ReparentRoot");
        const TransformID root_id = world.Spatial().CreateTransform(er->GetEntityID(), Mobility::Static);
        TransformAccessor root = world.Spatial().GetTransform(root_id);
        root.SetLocalPosition(glm::vec3(0.0f, 0.0f, 7.0f));
        child.SetParent(root_id);
        Check(child.GetParent() == root_id, "live reparent succeeds after rejection");
        Check(Near(glm::vec3(grand.GetWorldMatrix()[3]), glm::vec3(0.0f, 5.0f, 9.0f)),
              "descendant propagation updates grandchild world position");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTransformContract"));

    TestRowAddressArithmetic();
    TestUnreadyTransformRowsFailClosed();
    TestHierarchyGenerationAndOrphaning();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestTransformContract: %d 项检查全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestTransformContract: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}

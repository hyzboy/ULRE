#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/support/pipeline/PipelineMaterialRenderer.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <cstring>
#include <vector>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::render::vulkan;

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
            GLogError(u8"[TransformAssignmentGPU] FAIL: %s", what);
        }
        return ok;
    }

    bool Near(const glm::vec3 &a, const glm::vec3 &b, const float eps = 1e-4f)
    {
        return glm::distance(a, b) <= eps;
    }

    bool ReadRow(TransformAssignmentBuffer *tab, const uint32_t row, glm::mat4 &out)
    {
        if (!tab || !tab->GetTransformDataBuffer())
            return false;
        GPUBuffer *gpu = tab->GetTransformDataBuffer()->GetGPUBuffer();
        if (!gpu || row >= gpu->GetSize() / sizeof(glm::mat4))
            return false;

        const VkDeviceSize offset = sizeof(glm::mat4) * row;
        void *mapped = gpu->Map(offset, sizeof(glm::mat4));
        if (!mapped)
            return false;

        std::memcpy(&out, mapped, sizeof(glm::mat4));
        gpu->Unmap();
        return true;
    }

    bool ReadWorldPos(TransformAssignmentBuffer *tab, const uint32_t row, glm::vec3 &out)
    {
        glm::mat4 m;
        if (!ReadRow(tab, row, m))
            return false;
        out = glm::vec3(m[3]);
        return true;
    }

    uint32_t EntityTransformRow(ECSContext *world, const EntityID id)
    {
        const EntityGPU *row = world->EntityRenderState().EntityGPU().Row(id);
        return row ? row->row[uint32_t(ComponentType::Transform)] : 0u;
    }

    uint32_t EntityPrevTransformRow(ECSContext *world, const EntityID id)
    {
        const EntityGPU *row = world->EntityRenderState().EntityGPU().Row(id);
        return row ? row->prev_transform_id : 0u;
    }

    Entity *CreateTransformEntity(ECSContext *world, const char *name, const Mobility mobility,
                                  const glm::vec3 &local_pos, TransformID &out_id, TransformAccessor &out_accessor)
    {
        Entity *entity = world->CreateEntity<Entity>(name);
        if (!entity)
        {
            out_id = INVALID_TRANSFORM_ID;
            out_accessor = TransformAccessor();
            return nullptr;
        }

        out_id = world->Spatial().CreateTransform(entity->GetEntityID(), mobility);
        out_accessor = world->Spatial().GetTransform(out_id);
        if (out_accessor.IsValid())
            out_accessor.SetLocalPosition(local_pos);
        return entity;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTransformAssignmentGPU"));

    AppFramework app(OS_TEXT("TestTransformAssignmentGPU"));
    if (!app.Init(64, 64))
    {
        if (app.IsInitEnvironmentUnavailable())
        {
            GLogWarning(u8"[TransformAssignmentGPU] no graphics environment, skipping");
            (void)app.Close();
            return 77;
        }
        GLogError(u8"[TransformAssignmentGPU] AppFramework::Init failed");
        (void)app.Close();
        return 1;
    }

    ECSContext *world = app.GetECSContext();
    Device *device = app.GetDevice();
    if (!Check(world != nullptr && device != nullptr, "default world and device available"))
    {
        (void)app.Close();
        return 1;
    }

    auto tf_sys = world->GetSystem<TransformSystem>();
    if (!tf_sys)
        tf_sys = world->RegisterSystem<TransformSystem>();
    if (!Check(tf_sys != nullptr, "TransformSystem available"))
    {
        (void)app.Close();
        return 1;
    }

    Entity *static_e = nullptr;
    Entity *movable_e = nullptr;
    Entity *unconfigured_e = nullptr;
    TransformID static_id = INVALID_TRANSFORM_ID;
    TransformID movable_id = INVALID_TRANSFORM_ID;
    TransformAccessor static_tf;
    TransformAccessor movable_tf;

    static_e = CreateTransformEntity(world, "StaticA", Mobility::Static,
                                     glm::vec3(1.0f, 2.0f, 3.0f), static_id, static_tf);
    movable_e = CreateTransformEntity(world, "MovableA", Mobility::Movable,
                                      glm::vec3(7.0f, 8.0f, 9.0f), movable_id, movable_tf);
    unconfigured_e = world->CreateEntity<Entity>("Unconfigured");
    Check(static_e && movable_e && unconfigured_e && static_tf.IsValid() && movable_tf.IsValid(),
          "test entities created");

    // Parent/child hierarchy (static) verifies descendant re-upload through real rows.
    TransformID parent_id = INVALID_TRANSFORM_ID;
    TransformID child_id = INVALID_TRANSFORM_ID;
    TransformAccessor parent_tf;
    TransformAccessor child_tf;
    Entity *parent_e = CreateTransformEntity(world, "StaticParent", Mobility::Static,
                                             glm::vec3(10.0f, 0.0f, 0.0f), parent_id, parent_tf);
    Entity *child_e = CreateTransformEntity(world, "StaticChild", Mobility::Static,
                                            glm::vec3(0.0f, 5.0f, 0.0f), child_id, child_tf);
    if (parent_e && child_e)
        child_tf.SetParent(parent_id);
    Check(parent_e && child_e && child_tf.GetParent() == parent_id, "static hierarchy created");

    // First submit allocates the budget buffer. Then enter a real frame epoch so
    // same-epoch incremental behavior is exercised instead of epoch-0 full fills.
    tf_sys->SubmitTransformUpdates();
    TransformAssignmentBuffer *tab = tf_sys->GetTransformBuffer();
    if (!Check(tab && tab->GetTransformDataBuffer(), "L2W buffer allocated"))
    {
        (void)app.Close();
        return 1;
    }

    world->SetFrameIndex(0u);
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();
    Check(tab->GetFrameEpoch() == 1u, "frame epoch entered");
    Check(EntityTransformRow(world, unconfigured_e->GetEntityID()) == 0u,
          "unconfigured entity keeps invalid row 0");

    uint32_t static_slot = INVALID_TRANSFORM_SLOT;
    uint32_t movable_slot = INVALID_TRANSFORM_SLOT;
    uint32_t parent_slot = INVALID_TRANSFORM_SLOT;
    uint32_t child_slot = INVALID_TRANSFORM_SLOT;
    Check(world->Spatial().TryGetTransformSlot(static_id, false, static_slot) &&
          world->Spatial().TryGetTransformSlot(movable_id, true, movable_slot) &&
          world->Spatial().TryGetTransformSlot(parent_id, false, parent_slot) &&
          world->Spatial().TryGetTransformSlot(child_id, false, child_slot),
          "stable slots resolved");

    const uint32_t static_row = kFirstObjectL2WSlot + static_slot;
    const uint32_t movable_row_frame0 = tab->GetDynamicBaseIndex() + movable_slot;
    const uint32_t parent_row = kFirstObjectL2WSlot + parent_slot;
    const uint32_t child_row = kFirstObjectL2WSlot + child_slot;

    glm::vec3 pos;
    glm::mat4 identity;
    Check(ReadRow(tab, kIdentityL2WSlot, identity) && Near(glm::vec3(identity[3]), glm::vec3(0.0f)) &&
          Near(glm::vec3(identity[0]), glm::vec3(1.0f, 0.0f, 0.0f)),
          "identity row 0 is initialized");
    Check(ReadWorldPos(tab, static_row, pos) && Near(pos, glm::vec3(1.0f, 2.0f, 3.0f)),
          "static matrix written at kFirstObjectL2WSlot + slot");
    Check(ReadWorldPos(tab, movable_row_frame0, pos) && Near(pos, glm::vec3(7.0f, 8.0f, 9.0f)),
          "dynamic matrix written at current frame base + slot");
    Check(ReadWorldPos(tab, parent_row, pos) && Near(pos, glm::vec3(10.0f, 0.0f, 0.0f)),
          "parent static row written");
    Check(ReadWorldPos(tab, child_row, pos) && Near(pos, glm::vec3(10.0f, 5.0f, 0.0f)),
          "child row contains composed world matrix");

    const uint32_t base0 = tab->GetDynamicBaseIndex();
    const uint32_t prev0 = tab->GetPrevDynamicBaseIndex();
    Check(EntityTransformRow(world, static_e->GetEntityID()) == static_row &&
          EntityPrevTransformRow(world, static_e->GetEntityID()) == static_row,
          "static entity publishes same current/previous row");
    Check(EntityTransformRow(world, movable_e->GetEntityID()) == base0 + movable_slot &&
          EntityPrevTransformRow(world, movable_e->GetEntityID()) == prev0 + movable_slot,
          "movable entity publishes current and previous ring rows");

    // ── Frame slot 1: current/previous views diverge; same-epoch updates stay in current slot ──
    world->SetFrameIndex(1u);
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();
    Check(tab->GetFrameEpoch() == 2u, "second frame entry advances epoch");

    const uint32_t base1 = tab->GetDynamicBaseIndex();
    Check(base1 == prev0, "frame 1 dynamic base is the previous frame base");
    Check(ReadWorldPos(tab, base1 + movable_slot, pos) && Near(pos, glm::vec3(7.0f, 8.0f, 9.0f)),
          "frame 1 dynamic slot populated");
    Check(EntityTransformRow(world, movable_e->GetEntityID()) == base1 + movable_slot &&
          EntityPrevTransformRow(world, movable_e->GetEntityID()) == base0 + movable_slot,
          "movable entity row moves to current ring slot, prev points to frame 0");

    movable_tf.SetLocalPosition(glm::vec3(17.0f, 18.0f, 19.0f));
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();
    Check(ReadWorldPos(tab, base1 + movable_slot, pos) && Near(pos, glm::vec3(17.0f, 18.0f, 19.0f)),
          "same-epoch movable update reaches current frame slice");
    Check(ReadWorldPos(tab, base0 + movable_slot, pos) && Near(pos, glm::vec3(7.0f, 8.0f, 9.0f)),
          "same-epoch movable update leaves previous frame slice untouched");

    // Parent change propagates to child through MarkLocalChanged and GPU upload.
    parent_tf.SetLocalPosition(glm::vec3(20.0f, 0.0f, 0.0f));
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();
    Check(ReadWorldPos(tab, parent_row, pos) && Near(pos, glm::vec3(20.0f, 0.0f, 0.0f)),
          "same-epoch parent update reaches GPU row");
    Check(ReadWorldPos(tab, child_row, pos) && Near(pos, glm::vec3(20.0f, 5.0f, 0.0f)),
          "same-epoch parent update propagates to descendant GPU row");

    // ── Ring wrap: frame 2 reuses slot 0, historical slot 1 remains intact ──
    world->SetFrameIndex(2u);
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();
    Check(tab->GetDynamicBaseIndex() == base0, "ring wraps back to frame 0 address");
    Check(ReadWorldPos(tab, base0 + movable_slot, pos) && Near(pos, glm::vec3(17.0f, 18.0f, 19.0f)),
          "wrapped current slice receives latest movable transform");
    Check(ReadWorldPos(tab, base1 + movable_slot, pos) && Near(pos, glm::vec3(17.0f, 18.0f, 19.0f)),
          "other ring slice is not overwritten by wrap");
    Check(EntityTransformRow(world, movable_e->GetEntityID()) == base0 + movable_slot &&
          EntityPrevTransformRow(world, movable_e->GetEntityID()) == base1 + movable_slot,
          "entity previous row follows ring wrap");

    // ── Same-epoch same-size slot replacement must refresh mapping and upload new owner ──
    TransformID replace_a_id = INVALID_TRANSFORM_ID;
    TransformID replace_b_id = INVALID_TRANSFORM_ID;
    TransformAccessor replace_a_tf;
    TransformAccessor replace_b_tf;
    Entity *replace_a_e = CreateTransformEntity(world, "StaticReplaceA", Mobility::Static,
                                                glm::vec3(30.0f, 0.0f, 0.0f), replace_a_id, replace_a_tf);
    Entity *replace_b_e = CreateTransformEntity(world, "StaticReplaceB", Mobility::Static,
                                                glm::vec3(40.0f, 0.0f, 0.0f), replace_b_id, replace_b_tf);
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();

    uint32_t replace_a_slot = INVALID_TRANSFORM_SLOT;
    Check(replace_a_e && replace_b_e &&
          world->Spatial().TryGetTransformSlot(replace_a_id, false, replace_a_slot),
          "replacement setup created");

    const auto stale_handles = world->Spatial().GetStaticTransforms();
    const TransformDataStorage *readonly_storage = world->Spatial().Transforms();
    TransformDataStorage *storage = world->Spatial().Transforms();
    const uint32_t slot_count_before = static_cast<uint32_t>(world->Spatial().GetStaticTransforms().size());
    const uint32_t old_owner = stale_handles[replace_a_slot];

    world->DestroyEntity(replace_a_e->GetEntityID());
    TransformID replace_c_id = INVALID_TRANSFORM_ID;
    TransformAccessor replace_c_tf;
    Entity *replace_c_e = CreateTransformEntity(world, "StaticReplaceC", Mobility::Static,
                                                glm::vec3(50.0f, 0.0f, 0.0f), replace_c_id, replace_c_tf);
    uint32_t replace_c_slot = INVALID_TRANSFORM_SLOT;
    Check(replace_c_e &&
          world->Spatial().TryGetTransformSlot(replace_c_id, false, replace_c_slot) &&
          replace_c_slot == replace_a_slot &&
          static_cast<uint32_t>(world->Spatial().GetStaticTransforms().size()) == slot_count_before,
          "same-size replacement reuses the freed slot without changing table length");
    Check(readonly_storage && !readonly_storage->IsLiveRow(old_owner) && readonly_storage->IsLiveRow(replace_c_id),
          "old handle generation is dead while replacement handle is live");

    // No SetFrameIndex/UpdateStaticDirty here: only incremental SubmitTransformUpdates runs.
    tf_sys->SubmitTransformUpdates();
    const uint32_t replace_row = kFirstObjectL2WSlot + replace_c_slot;
    Check(ReadWorldPos(tab, replace_row, pos) && Near(pos, glm::vec3(50.0f, 0.0f, 0.0f)),
          "same-epoch reused slot uploads replacement matrix");
    Check(EntityTransformRow(world, replace_c_e->GetEntityID()) == replace_row,
          "replacement entity publishes reused slot row");
    Check(ReadWorldPos(tab, kFirstObjectL2WSlot + child_slot, pos) && Near(pos, glm::vec3(20.0f, 5.0f, 0.0f)),
          "existing rows remain intact after replacement refresh");

    // A stale handle supplied by an old slot snapshot must never overwrite live GPU data.
    std::vector<uint32_t> stale_dirty;
    stale_dirty.push_back(replace_a_slot);
    tab->WriteStaticDirtyIndices(*storage, stale_handles, stale_dirty);
    Check(ReadWorldPos(tab, replace_row, pos) && Near(pos, glm::vec3(50.0f, 0.0f, 0.0f)),
          "stale/dead handle generation is rejected by L2W writer");

    // ── Mobility migration: row moves segment, entity row and GPU row follow ──
    TransformID moving_id = INVALID_TRANSFORM_ID;
    TransformAccessor moving_tf;
    Entity *moving_e = CreateTransformEntity(world, "MobilityMover", Mobility::Movable,
                                             glm::vec3(60.0f, 1.0f, 2.0f), moving_id, moving_tf);
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();
    moving_tf.SetMobility(Mobility::Static);
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();

    uint32_t moved_static_slot = INVALID_TRANSFORM_SLOT;
    uint32_t old_movable_slot = INVALID_TRANSFORM_SLOT;
    Check(moving_e && moving_tf.IsStatic() &&
          world->Spatial().TryGetTransformSlot(moving_id, false, moved_static_slot) &&
          !world->Spatial().TryGetTransformSlot(moving_id, true, old_movable_slot),
          "mobility migration moves slot from dynamic to static segment");
    const uint32_t moved_row = kFirstObjectL2WSlot + moved_static_slot;
    Check(EntityTransformRow(world, moving_e->GetEntityID()) == moved_row,
          "migrated entity publishes static segment row");
    Check(ReadWorldPos(tab, moved_row, pos) && Near(pos, glm::vec3(60.0f, 1.0f, 2.0f)),
          "migrated static row contains preserved world transform");

    // ── Shared transform buffer is borrowed as Read; reset does not retire world ownership ──
    RenderCmdBuffer *cmd = device->CreateRenderCommandBuffer(ObjectNameBuilder("TransformContractCmd"));
    if (Check(cmd != nullptr, "render command buffer created"))
    {
        Buffer *shared = tab->GetTransformDataBuffer();
        if (Check(cmd->Begin(), "command recording begins"))
        {
            const FrameDiag register_diag = PipelineMaterialRenderer::RecordModelIndirectUse(cmd, shared);
            Check(register_diag.Ok(), "shared transform buffer read use registers");

            ResourceUsage usage = ResourceUsage::Write;
            uint32_t closure = 0u;
            const bool hit = cmd->GetUseSet().QueryUse(shared->GetResourceIdentity(), usage, closure);
            Check(hit && usage == ResourceUsage::Read, "shared transform buffer use is registered as Read");

            Check(cmd->End(), "command recording ends");
            Check(cmd->ConfirmUseReset("transform-contract-shared-read").Ok(), "unsubmitted read use resets");
            Check(tab->GetTransformDataBuffer() == shared && tab->GetTransformDataBuffer() != nullptr,
                  "shared transform buffer remains owned and alive after borrowed use reset");
            Check(ReadWorldPos(tab, replace_row, pos) && Near(pos, glm::vec3(50.0f, 0.0f, 0.0f)),
                  "shared transform buffer remains readable after borrowed use reset");
        }
        delete cmd;
    }

    // Do not retain a shared ownership reference to the world-owned system past Close.
    tf_sys.reset();
    tab = nullptr;

    const bool closed = app.Close().IsTerminalSuccess();
    Check(closed, "application closes cleanly");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestTransformAssignmentGPU: %d 项检查全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestTransformAssignmentGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}

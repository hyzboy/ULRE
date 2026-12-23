#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/support/transform/TransformAssignmentBuffer.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/support/transform/TransformReadBinding.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/BufferRangePool.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cstdint>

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
            GLogError(u8"[TransformReadBindingGPU] FAIL: %s", what);
        }
        return ok;
    }

    Entity *CreateTransformEntity(ECSContext *world, const char *name, const Mobility mobility,
                                  TransformID &out_id, TransformAccessor &out_accessor)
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
        return entity;
    }

    bool HasReadUse(RenderCmdBuffer *cmd, const ResourceIdentity &identity)
    {
        ResourceUsage usage = ResourceUsage::Write;
        uint32_t closure = 0u;
        return cmd && IsUsableResourceIdentity(identity)
            && cmd->GetUseSet().QueryUse(identity, usage, closure)
            && usage == ResourceUsage::Read;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTransformReadBindingGPU"));

    AppFramework app(OS_TEXT("TestTransformReadBindingGPU"));
    if (!app.Init(64, 64))
    {
        if (app.IsInitEnvironmentUnavailable())
        {
            GLogWarning(u8"[TransformReadBindingGPU] no graphics environment, skipping");
            (void)app.Close();
            return 77;
        }
        GLogError(u8"[TransformReadBindingGPU] AppFramework::Init failed");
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

    TransformID static_id = INVALID_TRANSFORM_ID;
    TransformID movable_id = INVALID_TRANSFORM_ID;
    TransformAccessor static_tf;
    TransformAccessor movable_tf;
    Entity *static_e = CreateTransformEntity(world, "Static", Mobility::Static, static_id, static_tf);
    Entity *movable_e = CreateTransformEntity(world, "Movable", Mobility::Movable, movable_id, movable_tf);
    if (Check(static_e && movable_e && static_tf.IsValid() && movable_tf.IsValid(),
              "test transforms created"))
    {
        static_tf.SetLocalPosition(glm::vec3(1.0f, 2.0f, 3.0f));
        movable_tf.SetLocalPosition(glm::vec3(7.0f, 8.0f, 9.0f));
    }

    tf_sys->SubmitTransformUpdates();
    world->SetFrameIndex(0u);
    tf_sys->Update(0.0f);
    tf_sys->SubmitTransformUpdates();

    TransformAssignmentBuffer *tab = tf_sys->GetTransformBuffer();
    if (!Check(tab && tab->GetTransformDataBuffer() && tab->GetTransformDataBuffer()->GetGPUBuffer(),
              "world L2W buffer allocated and ready"))
    {
        tf_sys.reset();
        (void)app.Close();
        return 1;
    }

    BufferRangePool index_pool;
    BufferRangePoolConfig pool_cfg;
    pool_cfg.initial_block_bytes = 4096u;
    pool_cfg.max_total_bytes = 64u * 1024u;
    pool_cfg.max_ranges = 64u;
    if (!Check(index_pool.Init(device, pool_cfg, "TransformReadIndexPool"), "index range pool initialized"))
    {
        tf_sys.reset();
        (void)app.Close();
        return 1;
    }

    uint32_t static_slot = INVALID_TRANSFORM_SLOT;
    uint32_t movable_slot = INVALID_TRANSFORM_SLOT;
    uint32_t static_row = 0u;
    uint32_t dynamic_row0 = 0u;
    if (Check(world->Spatial().TryGetTransformSlot(static_id, false, static_slot)
              && world->Spatial().TryGetTransformSlot(movable_id, true, movable_slot)
              && tab->TryGetStaticRow(static_slot, static_row)
              && tab->TryGetDynamicRow(movable_slot, dynamic_row0),
              "world slots resolve through xf row helpers"))
    {
        TransformReadBinding binding;
        AnsiString reason;
        TransformID handles[2] = { static_id, movable_id };
        const bool resolved = ResolveTransformReadBinding(*world, index_pool, handles, 2u, 2u,
                                                           false, binding, reason);
        Check(resolved && binding.IsValid(), "transform binding resolves");
        Check(binding.IsValid() && !binding.IsIdentity()
              && binding.GetFirstInstance() == 2u
              && binding.GetInstanceCount() == 2u
              && binding.GetIndexTableCount() == 4u
              && binding.GetIndexRangeBytes() == 16u,
              "index range covers first_instance + instance_count");
        uint32_t row = 99u;
        Check(binding.TryGetIndexRow(0u, row) && row == kIdentityL2WSlot
              && binding.TryGetIndexRow(1u, row) && row == kIdentityL2WSlot,
              "prefix before first_instance is filled with identity row");
        Check(binding.TryGetIndexRow(2u, row) && row == static_row,
              "static handle maps to static L2W row");
        Check(binding.TryGetIndexRow(3u, row) && row == dynamic_row0,
              "movable handle maps to current frame dynamic L2W row");
        Check(binding.GetIndexIdentity().high != 0u
              && binding.GetIndexPhysicalIdentity().high != 0u
              && !SameResourceIdentity(binding.GetIndexIdentity(), binding.GetIndexPhysicalIdentity()),
              "index range has distinct logical and physical identities");
        Check(SameResourceIdentity(binding.GetMatrixIdentity(),
                                   tab->GetTransformDataBuffer()->GetResourceIdentity())
              && binding.GetMatrixAddress() != 0
              && (binding.GetMatrixAddress() % 16u) == 0u,
              "matrix binding borrows the aligned world L2W buffer identity");

        RenderCmdBuffer *cmd_view_a = device->CreateRenderCommandBuffer(ObjectNameBuilder("TransformBindingViewA"));
        RenderCmdBuffer *cmd_view_b = device->CreateRenderCommandBuffer(ObjectNameBuilder("TransformBindingViewB"));
        if (Check(cmd_view_a && cmd_view_b, "two view command buffers created"))
        {
            if (Check(cmd_view_a->Begin() && cmd_view_b->Begin(), "two view recordings begin"))
            {
                uint64_t matrix_a = 0u, index_a = 0u;
                uint64_t matrix_b = 0u, index_b = 0u;
                Check(binding.BindForRecord(*world, cmd_view_a, matrix_a, index_a)
                      && matrix_a == binding.GetMatrixAddress()
                      && index_a != 0u && (index_a % 16u) == 0u,
                      "view A binds aligned index and matrix addresses");
                Check(binding.BindForRecord(*world, cmd_view_b, matrix_b, index_b)
                      && matrix_b == matrix_a && index_b == index_a,
                      "view B shares the same immutable content and addresses");

                Check(HasReadUse(cmd_view_a, binding.GetIndexIdentity())
                      && HasReadUse(cmd_view_a, binding.GetIndexPhysicalIdentity())
                      && HasReadUse(cmd_view_b, binding.GetIndexIdentity())
                      && HasReadUse(cmd_view_b, binding.GetIndexPhysicalIdentity()),
                      "each view independently registers index logical and physical reads");
                Check(HasReadUse(cmd_view_a, binding.GetMatrixIdentity())
                      && HasReadUse(cmd_view_b, binding.GetMatrixIdentity()),
                      "each view registers the borrowed matrix Read");
                Check(tab->GetTransformDataBuffer() != nullptr,
                      "binding does not retire the world-owned matrix buffer");
            }
            Check(cmd_view_a->End() && cmd_view_b->End(), "two view recordings end");
            Check(cmd_view_a->ConfirmUseReset("transform-binding-view-a").Ok()
                  && cmd_view_b->ConfirmUseReset("transform-binding-view-b").Ok(),
                  "two view reads reset without retiring world matrix");
            Check(tab->GetTransformDataBuffer() != nullptr
                  && tab->GetTransformDataBuffer()->GetGPUBuffer() != nullptr,
                  "world matrix buffer remains alive after viewing");
        }
        delete cmd_view_a;
        delete cmd_view_b;

        // Identity default: only 0+1 is allowed and maps to row 0.
        TransformReadBinding identity_binding;
        Check(ResolveTransformReadBinding(*world, index_pool, nullptr, 0u, 0u, true,
                                          identity_binding, reason)
              && identity_binding.IsValid() && identity_binding.IsIdentity()
              && identity_binding.GetIndexTableCount() == 1u
              && identity_binding.TryGetIndexRow(0u, row) && row == kIdentityL2WSlot,
              "identity default resolves the single 0+1 row range");

        RenderCmdBuffer *cmd = device->CreateRenderCommandBuffer(ObjectNameBuilder("TransformBindingStale"));
        if (Check(cmd != nullptr, "stale-check command buffer created"))
        {
            if (Check(cmd->Begin(), "identity binding recording begins"))
            {
                uint64_t matrix_addr = 0u, index_addr = 0u;
                Check(identity_binding.BindForRecord(*world, cmd, matrix_addr, index_addr)
                      && matrix_addr != 0u && index_addr != 0u
                      && (index_addr % 16u) == 0u,
                      "identity binding binds aligned index and matrix addresses");
                Check(HasReadUse(cmd, identity_binding.GetIndexIdentity())
                      && HasReadUse(cmd, identity_binding.GetIndexPhysicalIdentity())
                      && HasReadUse(cmd, identity_binding.GetMatrixIdentity()),
                      "identity binding registers both index identities and matrix Read");
            }
            Check(cmd->End(), "identity binding recording ends");
            Check(cmd->ConfirmUseReset("transform-binding-identity").Ok(),
                  "identity use resets conservatively");

            // Invalid inputs fail before allocating a new range.
            const uint32_t active_before = index_pool.GetStats().active_ranges;
            TransformReadBinding rejected;
            Check(!ResolveTransformReadBinding(*world, index_pool, nullptr, 0u, 0u, false,
                                               rejected, reason)
                  && !rejected.IsValid(),
                  "missing handles cannot silently fall back to identity");
            Check(!ResolveTransformReadBinding(*world, index_pool, nullptr, 0u, 1u, true,
                                               rejected, reason),
                  "identity fallback requires first_instance zero");
            TransformID invalid_handles[1] = { INVALID_TRANSFORM_ID };
            Check(!ResolveTransformReadBinding(*world, index_pool, invalid_handles, 1u, 0u, false,
                                               rejected, reason),
                  "invalid handle is rejected");
            TransformID one_handle[1] = { static_id };
            Check(!ResolveTransformReadBinding(*world, index_pool, one_handle, 1u, UINT32_MAX, false,
                                               rejected, reason),
                  "first_instance + count overflow is rejected");
            Check(index_pool.GetStats().active_ranges == active_before,
                  "rejected resolves do not allocate index ranges");

            // Frame epoch change (including later ring wrap) makes the old binding stale.
            world->SetFrameIndex(1u);
            tf_sys->Update(0.0f);
            tf_sys->SubmitTransformUpdates();
            uint64_t m = 123u, i = 123u;
            Check(!binding.BindForRecord(*world, cmd, m, i) && m == 0u && i == 0u,
                  "stale frame epoch rejects binding and zeroes outputs");

            TransformReadBinding frame1;
            const bool frame1_ok = ResolveTransformReadBinding(*world, index_pool, handles, 2u, 0u,
                                                               false, frame1, reason);
            uint32_t dynamic_row1 = 0u;
            Check(frame1_ok && tab->TryGetDynamicRow(movable_slot, dynamic_row1), "frame 1 binding resolves");
            Check(frame1.TryGetIndexRow(1u, row) && row == dynamic_row1 && dynamic_row1 != dynamic_row0,
                  "new frame resolves the rotated dynamic ring row");
            if (Check(cmd->Begin(), "frame 1 recording begins"))
            {
                Check(frame1.BindForRecord(*world, cmd, m, i) && m != 0u && i != 0u,
                      "fresh frame binding binds");
            }
            Check(cmd->End() && cmd->ConfirmUseReset("transform-binding-frame1").Ok(),
                  "frame 1 use resets");

            // Mobility migration changes the row inside the same frame epoch.
            if (movable_tf.IsValid())
                movable_tf.SetMobility(Mobility::Static);
            tf_sys->Update(0.0f);
            tf_sys->SubmitTransformUpdates();
            Check(!frame1.BindForRecord(*world, cmd, m, i) && m == 0u && i == 0u,
                  "row/mobility change requires a fresh resolve");

            // Ring wrap advances epoch even when the slot address repeats.
            world->SetFrameIndex(2u);
            tf_sys->Update(0.0f);
            tf_sys->SubmitTransformUpdates();
            TransformID rebound_handles[1] = { static_id };
            TransformReadBinding late_frame;
            Check(ResolveTransformReadBinding(*world, index_pool, rebound_handles, 1u, 0u, false,
                                              late_frame, reason),
                  "wrapped frame resolves a new binding");
            Check(!frame1.BindForRecord(*world, cmd, m, i) && m == 0u && i == 0u,
                  "old ring binding cannot be reused after wrap/epoch advance");
            if (Check(cmd->Begin(), "wrapped frame recording begins"))
            {
                Check(late_frame.BindForRecord(*world, cmd, m, i) && m != 0u && i != 0u,
                      "wrapped frame fresh binding binds");
            }
            Check(cmd->End() && cmd->ConfirmUseReset("transform-binding-wrap").Ok(),
                  "wrapped frame use resets");
        }
        delete cmd;
        binding = TransformReadBinding{};
        identity_binding = TransformReadBinding{};
    }

    // Release all shared strong handles before force-closing the range pool.
    index_pool.Shutdown(true);
    tf_sys.reset();
    tab = nullptr;

    const bool closed = app.Close().IsTerminalSuccess();
    Check(closed, "application closes cleanly");

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestTransformReadBindingGPU: %d checks passed ===", g_checks);
        return 0;
    }
    GLogError(u8"=== TestTransformReadBindingGPU: %d checks, %d failed ===", g_checks, g_failed);
    return 1;
}

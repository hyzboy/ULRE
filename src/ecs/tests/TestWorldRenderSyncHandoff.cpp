// C12: one read-only world handoff exposes spatial, render-data and runner facets,
// and stopping/closed worlds publish no new handoff or candidate work.
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/render/WorldRenderSyncView.h>
#include <hgl/ecs/support/render/WorldRenderData.h>
#include <hgl/ecs/support/render/WorldRenderRunner.h>
#include <hgl/ecs/support/spatial/WorldSpatialState.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestWorldRenderSyncHandoff"));

    static_assert(std::is_const_v<std::remove_reference_t<decltype(*std::declval<WorldSpatialReadAccess>().Get())>>,
                  "spatial facet must be read-only");
    static_assert(std::is_const_v<std::remove_reference_t<decltype(*std::declval<WorldRenderDataReadAccess>().Get())>>,
                  "render data facet must be read-only");
    static_assert(std::is_const_v<std::remove_reference_t<decltype(*std::declval<WorldRenderRunnerReadAccess>().Get())>>,
                  "runner facet must be read-only");

    ECSContext context("WorldSyncHandoff");
    const uint64_t before = context.GetRenderSyncSequence();

    const WorldRenderSyncHandoff first = context.SynchronizeRenderHandoff();
    if (!first.IsPublished()
     || first.Sequence() != before + 1u
     || context.GetRenderSyncSequence() != first.Sequence())
    {
        GLogError(u8"TestWorldRenderSyncHandoff: initial handoff must publish once");
        return 1;
    }

    if (first.Spatial().Get() != &context.Spatial()
     || first.RenderData().Get() != &context.RenderData()
     || first.Runner().Get() != &context.Runner())
    {
        GLogError(u8"TestWorldRenderSyncHandoff: facets must reference existing world state");
        return 2;
    }

    const uint64_t after_first = context.GetRenderSyncSequence();
    const WorldSpatialReadAccess spatial = first.Spatial();
    const WorldRenderDataReadAccess render_data = first.RenderData();
    const WorldRenderRunnerReadAccess runner = first.Runner();
    if (!spatial || !render_data || !runner
     || context.GetRenderSyncSequence() != after_first)
    {
        GLogError(u8"TestWorldRenderSyncHandoff: facet reads must not republish");
        return 3;
    }

    const WorldRenderSyncHandoff second = context.SynchronizeRenderHandoff();
    if (!second.IsPublished() || second.Sequence() != after_first + 1u)
    {
        GLogError(u8"TestWorldRenderSyncHandoff: explicit resync must advance once");
        return 4;
    }

    const uint64_t before_close = context.GetRenderSyncSequence();
    context.Shutdown();
    if (!context.IsCloseTerminal())
    {
        GLogError(u8"TestWorldRenderSyncHandoff: inactive empty world must close");
        return 5;
    }

    const WorldRenderSyncHandoff closed = context.SynchronizeRenderHandoff();
    if (closed.IsPublished() || closed
     || closed.Sequence() != 0u
     || context.GetRenderSyncSequence() != before_close)
    {
        GLogError(u8"TestWorldRenderSyncHandoff: closed world must not publish");
        return 6;
    }

    GLogInfo(u8"TestWorldRenderSyncHandoff passed");
    return 0;
}

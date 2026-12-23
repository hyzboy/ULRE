#pragma once

#include <hgl/type/String.h>
#include <hgl/type/UnorderedMap.h>

namespace hgl::ecs
{
    class RenderPipelineBase;
    class WorldRetirementQueue;

    class WorldRenderPipelineRegistry
    {
    private:
        hgl::UnorderedMap<AnsiString, RenderPipelineBase*> pipelines;
        WorldRetirementQueue *retirement_queue = nullptr;

        void Retire(RenderPipelineBase *pipeline);

    public:
        ~WorldRenderPipelineRegistry();

        /// Attach world-owned retirement so replacement/Clear retain GPU-active
        /// pipelines until the world close proof drains the queue.
        void AttachRetirementQueue(WorldRetirementQueue *queue) { retirement_queue = queue; }

        RenderPipelineBase *Get(const char *name);
        RenderPipelineBase *Get(const AnsiString &name);

        void Register(const char *name, RenderPipelineBase *pipeline);
        void Register(const AnsiString &name, RenderPipelineBase *pipeline);
        void Clear();
    };
}

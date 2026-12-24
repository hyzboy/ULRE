#include <hgl/ecs/support/render/WorldRenderPipelineRegistry.h>
#include <hgl/ecs/core/WorldRetirementQueue.h>
#include <hgl/ecs/support/pipeline/RenderPipelineBase.h>

namespace hgl::ecs
{
    namespace
    {
        class RetiredPipelinePayload final : public WorldRetirementPayload
        {
        public:
            explicit RetiredPipelinePayload(RenderPipelineBase *pipeline)
                : pipeline_(pipeline)
            {}

            /// Replacement/Clear is not GPU completion evidence. Hold until a proven
            /// world close force-drains, or until an owner proves readiness elsewhere.
            bool Ready() const override { return false; }

            /// The task removal after Execute drops the last reference and destructs
            /// the pipeline, matching the former immediate-delete lifetime point.
            void Execute() override {}

        private:
            hgl::SharedPtr<RenderPipelineBase> pipeline_;
        };
    }

    WorldRenderPipelineRegistry::~WorldRenderPipelineRegistry()
    {
        Clear();
    }

    RenderPipelineBase *WorldRenderPipelineRegistry::Get(const char *name)
    {
        if (!name)
            return nullptr;

        return Get(AnsiString(name));
    }

    RenderPipelineBase *WorldRenderPipelineRegistry::Get(const AnsiString &name)
    {
        RenderPipelineBase **pipeline = pipelines.GetValuePointerByKey(name);
        return pipeline ? *pipeline : nullptr;
    }

    void WorldRenderPipelineRegistry::Retire(RenderPipelineBase *pipeline)
    {
        if (!pipeline)
            return;

        if (retirement_queue)
        {
            hgl::SharedPtr<WorldRetirementPayload> payload(
                new RetiredPipelinePayload(pipeline));
            if (retirement_queue->SubmitOwned(payload))
                return;
            return;
        }

        delete pipeline;
    }

    void WorldRenderPipelineRegistry::Register(const char *name, RenderPipelineBase *pipeline)
    {
        if (!name)
            return;

        Register(AnsiString(name), pipeline);
    }

    void WorldRenderPipelineRegistry::Register(const AnsiString &name, RenderPipelineBase *pipeline)
    {
        if (!pipeline)
            return;

        RenderPipelineBase **old = pipelines.GetValuePointerByKey(name);
        if (old && *old)
        {
            if (*old == pipeline)
                return;
            Retire(*old);
            *old = pipeline;
            return;
        }

        pipelines[name] = pipeline;
    }

    void WorldRenderPipelineRegistry::Clear()
    {
        for (auto &pair : pipelines)
            Retire(pair.second);

        pipelines.Clear();
    }
}


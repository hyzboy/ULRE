#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/systems/tick/SkeletalAnimationSystem.h>
#include <hgl/ecs/components/SkeletonAnimationComponent.h>
#include <hgl/ecs/core/ECSCoreContext.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/type/ValueArray.h>
#include <hgl/ecs/support/render/RenderProfileRuntime.h>

namespace hgl::ecs
{
    SkeletalAnimationSystem::SkeletalAnimationSystem(const AnsiString &name)
        : System(name)
    {
        SetExecutionPhase(ExecutionPhase::TickTransform);
    }

    void SkeletalAnimationSystem::Update(float deltaTime)
    {
        ECSCoreContext *ctx = GetCoreContext();
        if (!ctx)
            return;

        ValueArray<SkeletonAnimationComponent *> components;
        ctx->GetComponents<SkeletonAnimationComponent>(components);

        scene::GlobalSSBOBufferRegistry *registry = nullptr;
        if (auto *world = dynamic_cast<ECSContext *>(ctx))
        {
            if (auto *graphics = world->Environment().GetGraphicsContext())
                registry = graphics->GetGlobalSSBOBufferRegistry();
        }

        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this),
                0, 0, static_cast<uint64_t>(profile::RenderProfileMetric::ElementUpdate), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementUpdate, profile_context);

        const float dt = deltaTime > 0.0f ? deltaTime : 0.0f;
        uint64_t active_instances = 0;
        uint64_t active_bones = 0;
        for (int i = 0; i < components.GetCount(); ++i)
        {
            SkeletonAnimationComponent *comp = components[i];
            if (!comp || comp->JointCount() <= 0)
                continue;
            ++active_instances;
            active_bones += static_cast<uint64_t>(comp->JointCount());

            if (comp->playing)
            {
                comp->current_time += dt * comp->playback_speed;
                if (comp->clip_duration > 0.0f)
                {
                    if (comp->loop)
                    {
                        comp->current_time = comp->current_time - comp->clip_duration *
                            static_cast<int>(comp->current_time / comp->clip_duration);
                        if (comp->current_time < 0.0f)
                            comp->current_time += comp->clip_duration;
                    }
                    else if (comp->current_time > comp->clip_duration)
                    {
                        comp->current_time = comp->clip_duration;
                        comp->playing = false;
                    }
                    else if (comp->current_time < 0.0f)
                    {
                        comp->current_time = 0.0f;
                    }
                }
                comp->pose_dirty = true;
            }

            if (comp->pose_dirty)
                comp->UpdatePose();

            if (registry)
                comp->UploadBonePalette(registry);
        }
        if (profile_runtime)
        {
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           active_instances, reinterpret_cast<uint64_t>(this));
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkBones,
                                           active_bones, reinterpret_cast<uint64_t>(this));
        }
    }
}

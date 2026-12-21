#include <hgl/ecs/components/SkeletonAnimationComponent.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/core/ECSCoreContext.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl::ecs
{
    float SkeletonAnimationComponent::ComputeClipDuration(const scene::skeletal::AnimClipAsset &clip)
    {
        float duration = 0.0f;
        for (int i = 0; i < clip.ChannelCount(); ++i)
        {
            const scene::skeletal::AnimChannelMeta &meta = clip.metas[i];
            if (meta.time_count == 0 || i >= clip.time_offsets.GetCount())
                continue;
            const int idx = clip.time_offsets[i] + static_cast<int>(meta.time_count) - 1;
            if (idx >= 0 && idx < clip.times.GetCount())
            {
                const float t = clip.times[idx];
                if (t > duration)
                    duration = t;
            }
        }
        return duration;
    }

    bool SkeletonAnimationComponent::InitializeFromFiles(const OSString &skeletonPath,
                                                         const OSString &animPath,
                                                         AnsiString *error)
    {
        skeleton.Clear();
        clip.Clear();
        joint_world_matrices.Clear();
        joint_skin_matrices.Clear();
        current_time = 0.0f;
        clip_duration = 0.0f;
        pose_dirty = true;

        if (!scene::skeletal::LoadSkeletonAsset(skeletonPath, skeleton, error))
            return false;
        if (!scene::skeletal::LoadAnimClipAsset(animPath, clip, error))
            return false;

        clip_duration = ComputeClipDuration(clip);
        animator.Initialize(skeleton);
        animator.BindClip(&clip);
        UpdatePose();
        return true;
    }

    bool SkeletonAnimationComponent::InitializeFromAssetURIs(const OSString &skeletonURI,
                                                            const OSString &animURI,
                                                            AnsiString *error)
    {
        skeleton.Clear();
        clip.Clear();
        joint_world_matrices.Clear();
        joint_skin_matrices.Clear();
        current_time = 0.0f;
        clip_duration = 0.0f;
        pose_dirty = true;

        io::InputStream *skeleton_stream = scene::OpenAssetInputStream(
            skeletonURI, asset::AssetType::Skeleton, error);
        if (!skeleton_stream)
            return false;
        const bool skeleton_ok = scene::skeletal::LoadSkeletonAssetFromStream(
            skeleton_stream, skeleton, error);
        delete skeleton_stream;
        if (!skeleton_ok)
            return false;

        io::InputStream *anim_stream = scene::OpenAssetInputStream(
            animURI, asset::AssetType::Animation, error);
        if (!anim_stream)
            return false;
        const bool anim_ok = scene::skeletal::LoadAnimClipAssetFromStream(
            anim_stream, clip, error);
        delete anim_stream;
        if (!anim_ok)
            return false;

        clip_duration = ComputeClipDuration(clip);
        animator.Initialize(skeleton);
        animator.BindClip(&clip);
        UpdatePose();
        return true;
    }

    void SkeletonAnimationComponent::UpdatePose()
    {
        animator.Sample(current_time);
        animator.BuildWorldMatrices(joint_world_matrices);
        animator.BuildJointMatrices(joint_skin_matrices);
        pose_dirty = false;
    }

    bool SkeletonAnimationComponent::UploadBonePalette(scene::GlobalSSBOBufferRegistry *registry)
    {
        if (!registry)
            return false;

        const int joint_count = JointCount();
        if (joint_count <= 0 || joint_skin_matrices.GetCount() < joint_count * 16)
            return false;

        const uint32_t count = static_cast<uint32_t>(joint_count);
        if (bone_palette_offset == 0 || bone_palette_count != count)
        {
            if (bone_palette_offset != 0)
                ReleaseBonePalette(registry);

            const uint32_t first = registry->AcquireRowRange(
                scene::GlobalSSBOType::BoneMatrixPool, count);
            if (first == hgl::render::vulkan::ActiveRowPool::InvalidRowID)
            {
                MLogWarningF(ECSCore,"[SkeletonAnimation] BoneMatrixPool 分配失败（joints={}）", count);
                return false;
            }
            bone_palette_offset = first;
            bone_palette_count = count;
        }

        if (!registry->WriteRowRange(scene::GlobalSSBOType::BoneMatrixPool,
                                     bone_palette_offset,
                                     static_cast<const void *>(joint_skin_matrices.GetData()),
                                     count))
        {
            MLogWarningF(ECSCore,"[SkeletonAnimation] BoneMatrixPool 上传失败（row={} count={}）",
                        bone_palette_offset, count);
            return false;
        }
        return true;
    }

    void SkeletonAnimationComponent::ReleaseBonePalette(scene::GlobalSSBOBufferRegistry *registry)
    {
        if (registry && bone_palette_offset != 0 && bone_palette_count != 0)
            registry->ReleaseRowRange(scene::GlobalSSBOType::BoneMatrixPool,
                                      bone_palette_offset, bone_palette_count);
        bone_palette_offset = 0;
        bone_palette_count = 0;
    }

    void SkeletonAnimationComponent::OnDetach()
    {
        if (bone_palette_offset != 0 && owner)
        {
            if (auto *context = owner->GetContextAs<ECSContext>())
            {
                if (auto *graphics = context->Environment().GetGraphicsContext())
                    ReleaseBonePalette(graphics->GetGlobalSSBOBufferRegistry());
            }
        }
        ReleaseBonePalette(nullptr);
    }

    SkeletonAnimationComponent *GetSkeletonAnimation(Entity *owner)
    {
        return owner ? owner->GetComponent<SkeletonAnimationComponent>() : nullptr;
    }

    const SkeletonAnimationComponent *GetSkeletonAnimation(const Entity *owner)
    {
        return owner ? owner->GetComponent<SkeletonAnimationComponent>() : nullptr;
    }
}

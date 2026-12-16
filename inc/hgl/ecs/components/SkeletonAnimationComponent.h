#pragma once

#include <hgl/ecs/core/entity/ComponentRow.h>
#include <hgl/scene/mesh/SkeletalAsset.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::scene { class GlobalSSBOBufferRegistry; }

namespace hgl::ecs
{
    /**
     * @brief 实体级骨骼动画播放状态（CPU 权威）。
     *
     * 由 `SkeletalAnimationSystem` 在 TickTransform 阶段推进时间并采样：
     *   · `joint_world_matrices` = 模型空间关节世界矩阵（每关节 16 float，列主序，骨架调试/挂点用）
     *   · `joint_skin_matrices`  = world * inverse_bind（每关节 16 float，GPU 蒙皮调色板上传源）
     * `bone_palette_offset` 为 Phase 3 GPU 蒙皮池预留（0 = 未分配/未启用蒙皮）。
     *
     * 组件持有 skeleton/clip 的独立副本，不依赖外部资源寿命。
     */
    struct SkeletonAnimationComponent : public ComponentRow
    {
        scene::skeletal::SkeletonAsset skeleton;
        scene::skeletal::AnimClipAsset clip;
        scene::skeletal::SkeletalAnimator animator;

        float current_time = 0.0f;
        float clip_duration = 0.0f;
        float playback_speed = 1.0f;
        bool playing = true;
        bool loop = true;
        bool pose_dirty = true;

        uint32_t bone_palette_offset = 0;   ///< BoneMatrixPool 起始行（0 = 未分配）
        uint32_t bone_palette_count = 0;    ///< 已分配行数（= 关节数）

        ValueArray<float> joint_world_matrices;   ///< joint_count * 16, column-major
        ValueArray<float> joint_skin_matrices;    ///< joint_count * 16, column-major

        SkeletonAnimationComponent() = default;
        ~SkeletonAnimationComponent() = default;

        SkeletonAnimationComponent(const SkeletonAnimationComponent &) = delete;
        SkeletonAnimationComponent &operator=(const SkeletonAnimationComponent &) = delete;

        bool InitializeFromFiles(const OSString &skeletonPath,
                                 const OSString &animPath,
                                 AnsiString *error = nullptr);

        /// 通过资产 URI（如 `pack(res):id:<32 hex>`）取流装载；流由本方法负责关闭。
        bool InitializeFromAssetURIs(const OSString &skeletonURI,
                                     const OSString &animURI,
                                     AnsiString *error = nullptr);

        /// 立即按当前 current_time 重新采样并更新世界/蒙皮矩阵。
        void UpdatePose();

        /// 申请 BoneMatrixPool 连续行区间并上传 joint_skin_matrices（幂等）。
        bool UploadBonePalette(scene::GlobalSSBOBufferRegistry *registry);
        void ReleaseBonePalette(scene::GlobalSSBOBufferRegistry *registry);

        /// 类型化池卸载钩子：实体销毁时归还 BoneMatrixPool 行区间，避免实例 churn 泄漏行。
        void OnDetach();

        int JointCount() const { return skeleton.JointCount(); }

        static float ComputeClipDuration(const scene::skeletal::AnimClipAsset &clip);
    };

    template<> struct ComponentTypeOf<SkeletonAnimationComponent>
    {
        static constexpr ComponentType value = ComponentType::SkeletonAnimation;
    };

    SkeletonAnimationComponent *GetSkeletonAnimation(Entity *owner);
    const SkeletonAnimationComponent *GetSkeletonAnimation(const Entity *owner);
}

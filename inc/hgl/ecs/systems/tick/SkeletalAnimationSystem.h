#pragma once

#include <hgl/ecs/core/system/System.h>
#include <hgl/type/String.h>

namespace hgl::ecs
{
    /**
     * @brief 骨骼动画播放/采样系统（CPU 权威，TickTransform 阶段）。
     *
     * 遍历所有 `SkeletonAnimationComponent`：推进播放时间（循环/钳制）、
     * 调用 `SkeletalAnimator::Sample` 并刷新关节世界矩阵与蒙皮矩阵。
     * 不依赖 Vulkan；GPU 调色板上传由后续阶段接入。
     */
    class SkeletalAnimationSystem : public System
    {
    public:
        explicit SkeletalAnimationSystem(const AnsiString &name = "SkeletalAnimationSystem");
        ~SkeletalAnimationSystem() override = default;

        void Update(float deltaTime) override;
    };
}

#pragma once

#include <hgl/CoreType.h>
#include <hgl/type/EnumUtil.h>

namespace hgl::render
{
    /**
     * 全局 SSBO 行池类型。数值、顺序与枚举名是场景、材质与后端共享的稳定契约；
     * 具体 Arena、物理行布局与 GPU 地址由 Scene/Render 实现持有。
     */
    enum class GlobalSSBOType : uint8_t
    {
        MeshDrawParams = 0,
        PBRSurface,
        EmissiveSurface,
        TransmissionSurface,
        PBRAdvancedSurface,
        GeometryAABB,
        ModelTemplatePool,
        ModelPartPool,
        InstanceCustomDataPool,
        MeshletVertexPool,
        MeshletTrianglePool,
        ClusterMetaPool,
        ClusterDescriptorPool,
        ClusterBoundsPool,
        ClusterGroupPool,
        ClusterMemberPool,
        ClusterDgfBlockPool,
        ClusterGeometryBasePool,
        BoneMatrixPool,
        SplineCurvePool,
        SplineSectionPool,

        ENUM_CLASS_RANGE(MeshDrawParams, SplineSectionPool)
    };

    constexpr uint32_t GlobalSSBOTypeCount = static_cast<uint32_t>(GlobalSSBOType::RANGE_SIZE);

    constexpr bool IsGlobalSSBOType(const GlobalSSBOType type) noexcept
    {
        return type >= GlobalSSBOType::BEGIN_RANGE && type <= GlobalSSBOType::END_RANGE;
    }
}

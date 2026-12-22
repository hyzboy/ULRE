#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/render/contracts/GlobalSSBOType.h>
#include <hgl/type/EnumUtil.h>
#include <hgl/CoreType.h>

namespace hgl::scene
{
    using ::hgl::render::GlobalSSBOType;
    using ::hgl::render::GlobalSSBOTypeCount;
    using ::hgl::render::IsGlobalSSBOType;
}

namespace hgl::mtl
{
    // SSBO 类型枚举：用于在 Recipe/Spec 中以稳定整数传递“结构体数据落在哪类缓冲”。
    // B2 兼容：场景侧的全局 SSBO 行类型枚举在材质域仍以非限定名使用
    using ::hgl::scene::GlobalSSBOType;
    using ::hgl::scene::GlobalSSBOTypeCount;

    enum class SSBOType : uint16_t
    {
        MeshDrawParams=0,

        LocalToWorld,
        LocalToWorldIndex,

        UserDefined,

        ENUM_CLASS_RANGE(MeshDrawParams,UserDefined)
    };

    using SSBOCategory = SSBOType;

    inline const char *GetSSBOTypeName(const SSBOType type) noexcept
    {
        switch (type)
        {
        case SSBOType::MeshDrawParams: return "MeshDrawParams";
        case SSBOType::LocalToWorldIndex: return "LocalToWorldIndex";
        case SSBOType::LocalToWorld: return "LocalToWorld";
        case SSBOType::UserDefined: return "UserDefined";
        default: return "Unknown";
        }
    }

    inline uint32_t GetSSBOTypeStructVersion(const SSBOType type) noexcept
    {
        switch (type)
        {
        case SSBOType::LocalToWorldIndex:
        case SSBOType::LocalToWorld:
            return 1;
        default:
            break;
        }

        return 0;
    }

    inline uint32_t GetSSBOTypeStructStride(const SSBOType type) noexcept
    {
        switch (type)
        {
        case SSBOType::LocalToWorldIndex:
            return sizeof(uint32_t);
        case SSBOType::LocalToWorld:
            return sizeof(float) * 16;
        default:
            break;
        }

        return 0;
    }

    constexpr uint32_t SSBOIdNamespaceBit = 0x80000000u;
    constexpr uint32_t SSBOIdLocalMask = 0x7fffffffu;

    constexpr uint32_t MakeRecipeSSBOId(const uint32_t local_id) noexcept
    {
        return local_id & SSBOIdLocalMask;
    }

    constexpr uint32_t MakeECSSSBOId(const uint32_t local_id) noexcept
    {
        return (local_id & SSBOIdLocalMask) | SSBOIdNamespaceBit;
    }

    constexpr bool IsECSSSBOId(const uint32_t ssbo_id) noexcept
    {
        return (ssbo_id & SSBOIdNamespaceBit) != 0;
    }

    constexpr uint32_t GetSSBOIdLocalPart(const uint32_t ssbo_id) noexcept
    {
        return ssbo_id & SSBOIdLocalMask;
    }

    namespace ECSReservedSSBOId
    {
        constexpr uint32_t LocalToWorldIndex   = MakeECSSSBOId(1);
        constexpr uint32_t LocalToWorldData     = MakeECSSSBOId(2);
    }

    struct SSBOAddress
    {
        SSBOType ssbo_type = SSBOType::UserDefined;
        uint32_t ssbo_id = 0;
        uint32_t slot = 0;
    };

    inline SSBOAddress MakeSSBOAddress(const SSBOType ssbo_type, const uint32_t ssbo_id, const uint32_t slot) noexcept
    {
        return SSBOAddress{ssbo_type, ssbo_id, slot};
    }

}

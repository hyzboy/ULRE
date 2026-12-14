#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/type/EnumUtil.h>
#include <hgl/CoreType.h>

namespace hgl::scene
{
    /**
     * GlobalSSBOType - 全局单一数组池类型枚举
     * 统一管理由 GlobalSSBOBufferRegistry 托管的固定上限 Arena 行池
     * （MeshDrawParams + 材质表面字段；原 ::hgl::mtl::MaterialSSBOType 已并入本枚举）。
     * 每个类型在 GPU 侧拥有唯一持久 BDA，地址登记进全局地址表（GlobalAddresses SSBO，
     * 经 pc_root.addr_global_addresses 寻址——原 Set 0 的 GlobalAddressesInfo UBO 已退役）。
     *
     * `GeometryAABB` 与 `ClusterGeometryBasePool` 是**不自发行号**的类型（一号双表）：
     * 它们与 `MeshDrawParams` **同 ID 索引**，行号唯一来源 = MeshDrawParams 池，
     * 本池只把 [0, capacity) 静态置 Active（B3 定稿；C3-W5 沿用同款口径）。
     */
    enum class GlobalSSBOType : uint8_t
    {
        MeshDrawParams = 0,
        PBRSurface,
        EmissiveSurface,
        TransmissionSurface,
        PBRAdvancedSurface,     // Filament 高级材质扩展行（64 B）：前 32B 与 PBRSurfaceRow 逐字节同构
        GeometryAABB,           // 几何本地 AABB（32 B），与 MeshDrawParams 同 ID 索引的平行表
        // （原 MaterialData 材质数据组件行已退役：GPU 侧从未消费该池 —— 收集路径经
        //  MaterialAuthoringSideTable 直接把 content 行三元组写进 recipe.material_ssbo_binding，
        //  shader 只经 MaterialInstanceAddresses 的 BDA 读内容行。2026-11 refactor）
        ModelTemplatePool,      // 模型模板行（128 B）：部件段索引 + LOD/阴影代理槽（GPU 常驻模板池，plan T1）
        ModelPartPool,          // 模型部件行（128 B）：模板内连续部件段（local_matrix + AABB + geometry/material id）
        InstanceCustomDataPool, // 实例自定义数据行（16 B）：Vector4f custom_color（T6.2）
        MeshletDescriptorPool,  // Meshlet 描述符（16 B）：局部顶点/三角形偏移、bounds 索引与计数
        MeshletBoundsPool,      // Meshlet 包围球与法线锥（32 B）
        MeshletVertexPool,      // Meshlet 局部顶点到 Geometry 顶点的映射（4 B）
        MeshletTrianglePool,    // 每行一个打包的三角形局部索引（4 B）
        // ── 阶段 C1：Cluster DAG 全量表（行号 = 稳定 cluster ID，与发布表分离）──
        // 表本身不复制几何：ClusterDescriptorPool 行里的 vertex/triangle/bounds 偏移
        // 仍指向上面三个 Meshlet* 池的同一段数据（只是基址不同）。
        ClusterMetaPool,        // ClusterMetaRow（16 B）：owner_group / refined_group / depth+flags
        ClusterDescriptorPool,  // MeshletDescriptorRow（16 B）：**全部** cluster 的可绘制描述符
        ClusterBoundsPool,      // MeshletBoundsRow（32 B）：**全部** cluster 的可见性 bounds（含累计误差）
        ClusterGroupPool,       // ClusterGroupRow（48 B）：误差球 + 成员段
        ClusterMemberPool,      // ClusterMemberRow（4 B）：group 成员 cluster 下标
        ClusterLeafIdPool,      // ClusterMemberRow（4 B）：叶 cluster 下标（升序，发布集合的真源）
        // C3-W5：**一号双表**（第二个）——行号 = geometry_id（与 MeshDrawParams 同 ID 索引），
        // 汇总一个几何的 Cluster DAG 六表基址偏移/计数，供工作项生成内核查表。
        ClusterGeometryBasePool,

        ENUM_CLASS_RANGE(MeshDrawParams, ClusterGeometryBasePool)
    };

    constexpr uint32_t GlobalSSBOTypeCount = static_cast<uint32_t>(GlobalSSBOType::RANGE_SIZE);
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

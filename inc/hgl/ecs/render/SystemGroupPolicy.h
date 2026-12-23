#pragma once

#include <hgl/ecs/core/system/SystemRegistry.h>
#include <hgl/ecs/core/system/SystemSchedule.h>
#include <hgl/ecs/support/storage/ComponentTypeTable.h>

namespace hgl::ecs
{
    /**
     * 渲染系统组策略（唯一策略表）。
     *
     * 具体组枚举、组名与"组件类型 → 系统组"映射归 ECS.Render；Core 只按通用
     * SystemGroupKey 维护元素索引、活动计数与快照失效。
     */
    enum class SystemGroupID : uint8_t
    {
        None = 0,
        Primitive,      ///< 图元（渲染元素标记 = GeometryData）
        Line,           ///< 线条
        Text,           ///< 文本
        Hierarchy2D,    ///< 2D 层级（Transform2D / Layer2D / Sprite2D 驱动）
        SplineMesh,     ///< 实时曲线变形（SplineMesh / InstancedSplineMesh 驱动）
        Particle,       ///< 正式粒子发射器（ParticleEmitter 驱动）
        DynamicMesh,    ///< 顶点/索引规模或拓扑可变的局部三角形网格

        Count
    };

    constexpr uint32_t kSystemGroupCount = static_cast<uint32_t>(SystemGroupID::Count);

    constexpr SystemGroupKey ToSystemGroupKey(const SystemGroupID group) noexcept
    {
        return SystemGroupKey{static_cast<int32_t>(group)};
    }

    constexpr SystemGroupID SystemGroupFromKey(const SystemGroupKey key) noexcept
    {
        for (uint32_t g = 1; g < kSystemGroupCount; ++g)
        {
            if (key.Value() == static_cast<int32_t>(g))
                return static_cast<SystemGroupID>(g);
        }

        return SystemGroupID::None;
    }

    /// 组名（唯一一份字符串）：用于桥接仍按名键控的一次性路径（组注册表 / 安装器 / 管线）。
    constexpr const char *kSystemGroupNames[kSystemGroupCount] =
    {
        "",             // None
        "Primitive",
        "Line",
        "Text",
        "Hierarchy2D",
        "SplineMesh",
        "Particle",
        "DynamicMesh",
    };

    constexpr const char *SystemGroupName(const SystemGroupID group) noexcept
    {
        const uint32_t index = static_cast<uint32_t>(group);
        return index < kSystemGroupCount ? kSystemGroupNames[index] : kSystemGroupNames[0];
    }

    constexpr bool SystemGroupNameEquals(const char *a, const char *b) noexcept
    {
        if (!a || !b)
            return false;

        for (uint32_t i = 0;; ++i)
        {
            if (a[i] != b[i])
                return false;

            if (a[i] == '\0')
                return true;
        }
    }

    /// 组名 → SystemGroupID（严格：只认 kSystemGroupNames；未知返回 None）。
    constexpr SystemGroupID SystemGroupFromName(const char *name) noexcept
    {
        for (uint32_t g = 0; g < kSystemGroupCount; ++g)
        {
            if (SystemGroupNameEquals(name, kSystemGroupNames[g]))
                return static_cast<SystemGroupID>(g);
        }

        return SystemGroupID::None;
    }

    /// 组件类型 → 系统组的单一策略表（None 表示不驱动任何系统组）。
    struct ComponentSystemGroupRule
    {
        ComponentType component;
        SystemGroupID group;
    };

    constexpr ComponentSystemGroupRule kComponentSystemGroupRules[] =
    {
        { ComponentType::Geometry,     SystemGroupID::Primitive },
        { ComponentType::Lines,        SystemGroupID::Line },
        { ComponentType::Text,         SystemGroupID::Text },
        { ComponentType::SimpleLines,  SystemGroupID::Line },
        { ComponentType::Transform2D,  SystemGroupID::Hierarchy2D },
        { ComponentType::Layer2D,      SystemGroupID::Hierarchy2D },
        { ComponentType::Sprite2D,     SystemGroupID::Hierarchy2D },
        { ComponentType::SplineMesh,           SystemGroupID::SplineMesh },
        { ComponentType::InstancedSplineMesh,  SystemGroupID::SplineMesh },
        { ComponentType::ParticleEmitter,      SystemGroupID::Particle },
        { ComponentType::DynamicMesh,          SystemGroupID::DynamicMesh },
    };

    constexpr SystemGroupID GetComponentGroup(const ComponentType type) noexcept
    {
        if (type == ComponentType::None)
            return SystemGroupID::None;

        for (const ComponentSystemGroupRule &rule : kComponentSystemGroupRules)
        {
            if (rule.component == type)
                return rule.group;
        }

        return SystemGroupID::None;
    }

    /// 把一个世界的元素类型名绑定到 Core 通用组键（由 ECSContext 构造时调用）。
    void RegisterRenderSystemGroups(SystemRegistry &registry);
}

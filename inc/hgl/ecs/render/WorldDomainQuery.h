#pragma once

#include <hgl/ecs/core/entity/ComponentRow.h>
#include <hgl/ecs/core/entity/EntityHandle.h>
#include <hgl/ecs/render/SystemGroupPolicy.h>
#include <hgl/ecs/support/storage/ComponentTypeTable.h>
#include <cstdint>

namespace hgl::ecs
{
    /// World-side assembly state for a component-driven render domain.
    enum class DomainAssemblyState : uint8_t
    {
        NotAssembled = 0,   ///< no prerequisite (group/pipeline/systems) is available
        Partial,            ///< some prerequisites exist, but the domain is not fully installed
        Assembled,          ///< component type, group, pipeline and required systems are present
    };

    /// Per-mount observation state. Values are returned by copy; no pipeline/batch pointer is exposed.
    enum class DomainMountState : uint8_t
    {
        NotAssembled = 0,   ///< the domain is not assembled in this world
        Missing,            ///< the domain is assembled (or mount requested) but no such component is mounted
        Pending,            ///< mount exists, latest request is not yet published/drawable
        Published,          ///< latest request is published and drawable
        Failed,             ///< the latest input or publish attempt was rejected/failed
        Stale,              ///< the queried mount identity/publication no longer matches live state
        Disabled,           ///< mount exists but is disabled and cannot present
    };

    /// Reason paired with DomainMountState. None is reported for ordinary Pending/Published mounts.
    enum class DomainQueryReason : uint8_t
    {
        None = 0,
        UnsupportedComponentType,
        InvalidEntity,
        ComponentMissing,
        IdentityMismatch,
        StaleMount,
        StalePublication,
        Disabled,
        WaitingResources,
        InvalidInput,
        InvalidCurve,
        InvalidForwardAxis,
        UnsupportedTransform,
        InvalidSections,
        EmptyInput,
        PublishFailed,
        PipelineMissing,
        GroupNotInstalled,
        AssemblyIncomplete,
    };

    /// Read-only capability/assembly snapshot for one component domain.
    struct DomainCapabilities
    {
        ComponentType component_type = ComponentType::None;
        SystemGroupID group = SystemGroupID::None;
        DomainAssemblyState assembly = DomainAssemblyState::NotAssembled;

        bool supported = false;             ///< this query layer implements the domain
        bool type_registered = false;       ///< known entry in kComponentTypeTable
        bool world_scoped = false;          ///< component rows are world-private
        bool group_installed = false;       ///< SystemGroupActivity marks this group installed
        bool pipeline_registered = false;   ///< named render pipeline exists in the world registry
        bool systems_present = false;       ///< all required domain systems are registered
        bool systems_enabled = false;       ///< all required domain systems are registered and enabled
        /// Pipeline exposes per-entity mount records (Spline). DynamicMesh currently has no
        /// entity/mount -> pipeline record binding, so its mount state relies on component metadata.
        bool mount_record_observable = false;

        uint32_t required_system_count = 0;
        uint32_t enabled_required_system_count = 0;
        uint32_t group_tracked_system_count = 0;
        uint32_t group_enabled_tracked_system_count = 0;
    };

    /// Identity-stable mount query. A valid expected_identity observes that exact mount generation;
    /// an invalid expected_identity observes the entity's current mount.
    struct DomainMountQuery
    {
        EntityID entity{};
        ComponentType component_type = ComponentType::None;
        ComponentRow::Identity expected_identity{};
    };

    /// Read-only mount observation. Every field is a value/copy; no mutable pipeline or batch data leaks.
    struct DomainMountStatus
    {
        EntityID entity{};
        ComponentType component_type = ComponentType::None;
        ComponentRow::Identity identity{}; ///< current mount identity (invalid when no current mount)
        DomainMountState state = DomainMountState::NotAssembled;
        DomainQueryReason reason = DomainQueryReason::None;
        DomainAssemblyState assembly = DomainAssemblyState::NotAssembled;

        bool has_mount = false;
        bool group_installed = false;
        bool pipeline_registered = false;
        bool record_exists = false;
        bool drawable = false;
        bool dirty = false;

        uint64_t requested_revision = 0u;  ///< component input revision (if tracked by the component)
        uint64_t cpu_revision = 0u;        ///< CPU bake revision (Spline); 0 when not tracked
        uint64_t published_revision = 0u;  ///< latest published record/component revision
        uint64_t pipeline_revision = 0u;   ///< pipeline record revision when record_exists
        uint64_t collision_revision = 0u;  ///< Spline collision publication revision
        uint64_t retirement_pending = 0u;  ///< pipeline versions owned by this record awaiting retirement

        uint32_t instance_count = 0u;
        uint32_t section_count = 0u;
        uint32_t vertex_count = 0u;
        uint32_t index_count = 0u;

        /// Raw component-side status:
        /// DynamicMesh -> scene::DynamicMeshStatus; Spline -> SplineMeshStatusReason.
        uint8_t source_status = 0u;
    };

    /// Read-only state for a component-driven render system group.
    struct RenderGroupStatus
    {
        SystemGroupID group = SystemGroupID::None;
        bool valid = false;
        bool installed = false;
        bool active = false;              ///< installed and at least one mapped component mount exists
        uint32_t component_type_count = 0u; ///< component types mapped to this group by policy
        uint32_t component_count = 0u;      ///< live entity mounts of those component types
        /// Registered systems whose RenderElementType maps to this group name.
        /// On-demand domains may register required systems without that element-type binding;
        /// use DomainCapabilities.systems_present/systems_enabled for their concrete readiness.
        uint32_t tracked_system_count = 0u;
        uint32_t enabled_tracked_system_count = 0u;
        bool tracked_systems_enabled = false; ///< tracked_system_count > 0 and all tracked systems enabled
    };
}

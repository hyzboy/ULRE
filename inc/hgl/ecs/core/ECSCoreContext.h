#pragma once

#include <hgl/ecs/core/entity/Object.h>
#include <hgl/ecs/core/entity/EntityManager.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/core/system/SystemRegistry.h>
#include <hgl/ecs/core/WorldRetirementQueue.h>
#include <hgl/ecs/core/ComponentMountObserver.h>
#include <hgl/ecs/support/storage/ComponentPoolRegistry.h>
#include <hgl/ecs/support/storage/ComponentPool.h>
#include <hgl/type/Smart.h>
#include <hgl/type/ValueArray.h>
#include <hgl/log/Log.h>
#include <cstdint>
#include <utility>

namespace hgl::ecs
{
    class CameraComponent;

    /**
     * ECSCoreContext —— 纯净的 ECS 核心上下文。
     *
     * 职责：
     * - 实体生命周期管理（EntityManager / Entity）
     * - 组件池生命周期管理（ComponentPoolRegistry / ComponentPool）
     * - 系统注册与调度（SystemRegistry / System）
     * - 实体生命周期与结构变更虚钩子分发
     *
     * 边界约束：
     * - 零 Vulkan / 零图形 / 零渲染管线依赖
     * - 属于 ULRE.ECS.Core
     */
    /**
     * R2-D：关闭阶段状态（取代原先的 `shutdown_in_progress` 重入布尔位）。
     *
     * 放在 ECS.Core 层且刻意不引用任何图形/设备类型（§3.3-6 与「零 Vulkan」边界）：
     * 只有 `ECSContext::Close()` 才把它翻译成 `::hgl::render::vulkan::DeviceCloseReport`。
     *
     * - `Running`   ：正常可变更状态。
     * - `Stopping`  ：一次关闭正在进行（等价于旧布尔位为真的区间）。
     * - `::hgl::render::vulkan::Closed`    ：已走到终态（销毁完成，或空世界直清完成）。
     *
     * 注意：`Stopping` 结束后回到 `::hgl::render::vulkan::Closed`，而旧的 `shutdown_in_progress` 在完成后是 false，
     * 因此「Shutdown 之后仍允许创建实体」这一既有行为由 `IsShutdownInProgress()` 精确保留，
     * 不得改用 `IsCloseTerminal()` 去做准入判断。
     */
    enum class EcsClosePhase : uint8_t
    {
        Running,
        Stopping,
        Closed,
    };

    /// 返回与给定组件类型互斥的组件类型（None 表示无互斥）。
    inline constexpr ComponentType MutuallyExclusiveComponentType(const ComponentType type) noexcept
    {
        switch (type)
        {
            case ComponentType::SplineMesh:
                return ComponentType::InstancedSplineMesh;
            case ComponentType::InstancedSplineMesh:
                return ComponentType::SplineMesh;
            default:
                return ComponentType::None;
        }
    }

    class ECSCoreContext : public Object
    {
        friend class Entity;
        friend class SystemRegistry;
    protected:
        OBJECT_LOGGER

        AutoDelete<EntityManager> entity_manager;
        SystemRegistry system_registry;
        ComponentPoolRegistry component_pool_registry;

        bool active = false;
        EcsClosePhase close_phase = EcsClosePhase::Running;
        bool notifying_entity_lifecycle = false;
        bool mutating_component = false;

    public:
        explicit ECSCoreContext(const char *name = "CoreWorld");
        explicit ECSCoreContext(const AnsiString &name = "CoreWorld");
        ~ECSCoreContext() override;

        bool IsActive() const { return active; }
        void SetActive(bool a) { active = a; }

        /// R2-D：关闭阶段（`Stopping` 与旧 `shutdown_in_progress` 同区间）
        EcsClosePhase GetClosePhase() const { return close_phase; }
        bool IsShutdownInProgress() const { return close_phase == EcsClosePhase::Stopping; }
        bool IsCloseTerminal() const { return close_phase == EcsClosePhase::Closed; }

        virtual void Shutdown();

        // ── 实体管理 ──
        Entity *GetEntity(EntityID id);
        const Entity *GetEntity(EntityID id) const;
        virtual void DestroyEntity(EntityID id);
        virtual void DestroyEntity(Entity *entity);

        template<typename Fn>
        void ForEachAliveEntity(Fn &&fn) const
        {
            const EntityManager *em = entity_manager;
            if (em)
                em->ForEachAliveEntity(std::forward<Fn>(fn));
        }

        template<typename T = Entity, typename... Args>
        T *CreateEntity(Args &&...args)
        {
            static_assert(std::is_base_of_v<Entity, T>, "T must derive from hgl::ecs::Entity");

            if (!CanMutateEntities() || !entity_manager || IsShutdownInProgress())
                return nullptr;

            T *entity = entity_manager->CreateEntity<T>(std::forward<Args>(args)...);
            if (!entity)
                return nullptr;

            entity->SetContext(this);
            NotifyEntityCreated(entity->GetEntityID());
            return entity;
        }

    private:
        // ── 组件存储接口（T2-c）──
        template<typename T>
        typename ComponentStorageTraits<T>::PoolType *GetTypedPool() const
        {
            return component_pool_registry.Get<T>();
        }

        template<typename T>
        typename ComponentStorageTraits<T>::PoolType *EnsureTypedPool()
        {
            return component_pool_registry.Ensure<T>();
        }

    public:
        template<typename T, typename... Args>
        T *CreateComponent(Entity *owner, Args &&...args)
        {
            if (!CanMutateEntities() || !owner || owner->destroying || owner->GetCoreContext() != this
                || GetEntity(owner->GetEntityID()) != owner)
                return nullptr;

            constexpr ComponentType type = ComponentTypeOf<T>::value;
            constexpr ComponentType conflict_type = MutuallyExclusiveComponentType(type);

            if constexpr (conflict_type != ComponentType::None)
            {
                if (owner->GetComponentRow(conflict_type) != 0u)
                {
                    LogErrorF("拒绝挂载互斥组件：实体已存在 SplineMesh / InstancedSplineMesh 中的另一类");
                    return nullptr;
                }
            }

            MutationScope scope(mutating_component);
            auto *pool = EnsureTypedPool<T>();

            const uint32_t old_row = owner->SetComponentRow(type, 0);
            if (old_row)
            {
                const ComponentRow *old_header = pool->GetRowHeader(old_row);
                const ComponentRow::Identity old_identity = old_header
                    ? old_header->GetIdentity(type) : ComponentRow::Identity{};
                pool->DestroyRow(old_row);
                OnComponentRowRemoved(type);
                if (old_identity.IsValid())
                    NotifyComponentMountInvalidated(old_identity);
            }

            const uint32_t row = pool->Create(owner, std::forward<Args>(args)...);
            if (row)
            {
                ComponentRow *component = pool->GetRowHeader(row);
                if (component)
                    component->mount_generation = ++next_component_mount_generation_[static_cast<uint32_t>(type)];
            }
            owner->SetComponentRow(type, row);
            OnComponentRowAdded(type);
            NotifyEntityRowsChanged(owner, type);
            owner->MarkSceneDirty();

            return pool->Row(row);
        }

        template<typename T>
        T *GetComponentByRow(const uint32_t row) const
        {
            auto *pool = GetTypedPool<T>();
            return pool ? pool->Row(row) : nullptr;
        }

        template<typename T>
        void GetComponents(ValueArray<T *> &out) const
        {
            out.Clear();
            auto *pool = GetTypedPool<T>();
            if (!pool)
                return;

            const uint32_t count = pool->GetActiveCount();
            out.Reserve(int(count));
            for (uint32_t i = 0; i < count; ++i)
                out.Add(pool->GetActiveRow(i));
        }

    protected:
        virtual void ClearComponentPools();
        virtual void DestroyComponent(ComponentType type, uint32_t row);
        virtual void ConfigureSystem(System *system)
        {
            if (system)
                system->SetCoreContext(this);
        }

    public:
        // ── 虚生命周期与变更钩子（派生类扩展领域副作用）──
        virtual void OnEntityCreated(EntityID id) {}
        virtual void OnEntityRowsChanged(const Entity *entity, ComponentType type) {}
        virtual void OnSceneStructureDirty() {}
        virtual void OnEntityDestroyed(EntityID id) {}
        virtual void OnEntityDestroying(EntityID id) {}
        virtual void OnEntityCleanup(EntityID id) {}
        virtual void OnComponentRowAdded(ComponentType type) {}
        virtual void OnComponentRowRemoved(ComponentType type) {}

    private:
        uint64_t next_component_mount_generation_[COMPONENT_TYPE_COUNT] = {};
        WorldRetirementQueue retirement_queue_;
        ValueArray<ComponentMountObserver *> component_mount_observers_;

        void NotifyComponentMountInvalidated(const ComponentRow::Identity &identity);

    public:
        WorldRetirementQueue &GetRetirementQueue() { return retirement_queue_; }
        const WorldRetirementQueue &GetRetirementQueue() const { return retirement_queue_; }

        /// Register a world-local observer.  Returns false for null or duplicate receivers.
        bool AddComponentMountObserver(ComponentMountObserver *observer);
        bool RemoveComponentMountObserver(ComponentMountObserver *observer);
        uint32_t GetComponentMountObserverCount() const;

    public:
        /// 绑定存活检查：同实体同类型替换、卸载或销毁后返回 false。
        template<typename T>
        bool IsComponentIdentityCurrent(const ComponentRow::Identity &identity) const
        {
            constexpr ComponentType type = ComponentTypeOf<T>::value;
            if (!identity.IsValid() || identity.type != type)
                return false;
            const Entity *entity = GetEntity(identity.entity);
            if (!entity)
                return false;
            const uint32_t row = entity->GetComponentRow(type);
            if (!row)
                return false;
            const ComponentPoolBase *pool = component_pool_registry.Get(type);
            const ComponentRow *component = pool ? pool->GetRowHeader(row) : nullptr;
            return component && component->GetIdentity(type) == identity;
        }

        uint64_t GetComponentMountGeneration(ComponentType type) const
        {
            const uint32_t index = static_cast<uint32_t>(type);
            return index < COMPONENT_TYPE_COUNT ? next_component_mount_generation_[index] : 0u;
        }

        /// 当前仍存活的行可直接取得其身份；失效绑定不得通过此接口“重新认领”旧记录。
        template<typename T>
        ComponentRow::Identity GetCurrentComponentIdentity(const EntityID entity_id) const
        {
            constexpr ComponentType type = ComponentTypeOf<T>::value;
            const Entity *entity = GetEntity(entity_id);
            if (!entity)
                return {};
            const uint32_t row = entity->GetComponentRow(type);
            const ComponentPoolBase *pool = component_pool_registry.Get(type);
            const ComponentRow *component = row && pool ? pool->GetRowHeader(row) : nullptr;
            return component ? component->GetIdentity(type) : ComponentRow::Identity{};
        }

        // ── 系统管理 ──
        SystemRegistry &GetSystemRegistry() { return system_registry; }
        const SystemRegistry &GetSystemRegistry() const { return system_registry; }

        template<typename T>
        std::shared_ptr<T> RegisterSystem(std::shared_ptr<T> system)
        {
            if (!system)
                return nullptr;
            const size_t key = typeid(T).hash_code();
            system_registry.AddOrUpdate(key, system);
            return system;
        }

        template<typename T, typename... Args>
        std::shared_ptr<T> RegisterSystem(Args &&...args)
        {
            auto system = std::make_shared<T>(std::forward<Args>(args)...);
            const size_t key = typeid(T).hash_code();
            system_registry.AddOrUpdate(key, system);
            return system;
        }

        template<typename T>
        std::shared_ptr<T> GetSystem() const
        {
            const size_t key = typeid(T).hash_code();
            return std::static_pointer_cast<T>(system_registry.Find(key));
        }

        virtual void SetSystemGroupEnabled(SystemGroupKey group, bool enabled);

        virtual void Tick(float deltaTime);

    protected:
        bool CanMutateEntities();
        void ClearEntities();
        virtual void RunSystemUpdate(System *system, float deltaTime);

    private:
        class MutationScope
        {
            bool &state;
            const bool previous;
        public:
            explicit MutationScope(bool &value) : state(value), previous(value) { state = true; }
            ~MutationScope() { state = previous; }
        };

        void NotifyEntityCreated(EntityID id)
        {
            MutationScope scope(notifying_entity_lifecycle);
            OnEntityCreated(id);
        }

        void NotifyEntityRowsChanged(const Entity *entity, ComponentType type)
        {
            MutationScope scope(notifying_entity_lifecycle);
            OnEntityRowsChanged(entity, type);
        }

        void NotifySceneStructureDirty()
        {
            if (notifying_entity_lifecycle)
            {
                LogErrorF("实体生命周期回调期间不能重入场景结构通知");
                return;
            }
            MutationScope scope(notifying_entity_lifecycle);
            OnSceneStructureDirty();
        }

        void NotifyEntityDestroyed(EntityID id)
        {
            MutationScope scope(notifying_entity_lifecycle);
            OnEntityDestroyed(id);
        }
    };

    // ── Entity 组件挂载/卸载内联定义 ──

    template<typename T>
    T *Entity::GetContextAs() const
    {
        static_assert(std::is_base_of_v<ECSCoreContext, T>, "T must derive from ECSCoreContext");
        return dynamic_cast<T *>(context);
    }

    template<typename T, typename... Args>
    T *Entity::AddComponent(Args &&...args)
    {
        static_assert(!std::is_same_v<T, CameraComponent>,
                      "相机不能经 Entity::AddComponent 挂载：走世界级入口 ECSContext::GetOrCreateCamera");

        return context ? context->CreateComponent<T>(this, std::forward<Args>(args)...) : nullptr;
    }

    template<typename T>
    T *Entity::GetComponent() const
    {
        static_assert(!std::is_same_v<T, CameraComponent>,
                      "相机不能经 Entity::GetComponent 读取：走世界级入口 ECSContext::GetCameraByEntity");

        return context ? context->GetComponentByRow<T>(GetComponentRow(ComponentTypeOf<T>::value)) : nullptr;
    }

    template<typename T>
    bool Entity::HasComponent() const
    {
        return GetComponentRow(ComponentTypeOf<T>::value) != 0;
    }

    template<typename T>
    void Entity::RemoveComponent()
    {
        if (context && !context->CanMutateEntities())
            return;

        constexpr ComponentType type = ComponentTypeOf<T>::value;
        static_assert(type != ComponentType::None,
                      "组件必须有类型号（T2-c：实体槽 = 按类型行号）");

        const uint32_t row = SetComponentRow(type, 0);
        if (!row)
            return;

        if (context)
        {
            context->DestroyComponent(type, row);
            context->NotifyEntityRowsChanged(this, type);
        }

        MarkSceneDirty();
    }
}

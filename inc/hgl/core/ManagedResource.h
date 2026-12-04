#pragma once

/**
 * ManagedResource —— 通用受管载荷与**唯一销毁授权**（rh2-single-owner）。
 *
 * 问题：句柄、槽表、退休队列、注册表容器都会「碰」载荷，但只有一个是它的
 * 所有者。没有显式授权时，多条路径（创建失败回滚、替换、Clear/ReleaseAll、
 * 析构、队列回收）都可能各自 delete 一次 —— 重复销毁或泄漏。
 *
 * 本类型把所有权收敛成一个可判定状态机：
 *
 *   Empty ──Adopt──> Owned ──Release──> Transferred（交出，不再销毁）
 *                       │
 *                       └──Destroy──> Destroyed（恰好一次）
 *
 * 约束：
 *   · 槽表/队列只持有**受管理关系**（裸载荷指针 + 授权 ID），不直接 delete；
 *   · `Adopt` 在已拥有时失败，绝不覆盖既有拥有关系（覆盖即丢所有权）；
 *   · 移动转移授权，源对象变 Empty，析构不会二次销毁；
 *   · `Destroy` 重复调用返回 `AlreadyDestroyed`，不再次析构。
 *
 * 本类型不打印日志、不分配。`new`/`delete` 只出现在这里的唯一授权点。
 */

#include <hgl/CoreType.h>
#include <hgl/sync/Atomic.h>

namespace hgl
{
    /// 销毁/授权的结论。空与已交出都不是「销毁」，必须能区分。
    enum class ManagedDestroyResult : uint8
    {
        NoOwnership = 0,   ///< 从未拥有 / 已交出：没有可销毁的载荷
        Destroyed,         ///< 本次完成销毁（恰好一次）
        AlreadyDestroyed,  ///< 已经销毁过：不得再次析构
    };

    enum class ManagedState : uint8
    {
        Empty = 0,
        Owned,
        Transferred,
        Destroyed,
    };

    template<typename Payload>
    class ManagedResource
    {
    private:

        Payload *   payload      = nullptr;
        uint64      authorize_id = 0;
        ManagedState state       = ManagedState::Empty;

        static uint64 NextAuthorizationId() noexcept
        {
            static atom_uint64 counter {1};
            return counter.fetch_add(1);
        }

    public:

        ManagedResource() = default;

        explicit ManagedResource(Payload *adopted)
        {
            Adopt(adopted);
        }

        ~ManagedResource()
        {
            Destroy();
        }

        ManagedResource(const ManagedResource &) = delete;
        ManagedResource &operator=(const ManagedResource &) = delete;

        ManagedResource(ManagedResource &&other) noexcept
            : payload(other.payload), authorize_id(other.authorize_id), state(other.state)
        {
            other.payload      = nullptr;
            other.authorize_id = 0;
            other.state        = ManagedState::Empty;
        }

        ManagedResource &operator=(ManagedResource &&other) noexcept
        {
            if (this == &other)
                return *this;

            Destroy();

            payload      = other.payload;
            authorize_id = other.authorize_id;
            state        = other.state;

            other.payload      = nullptr;
            other.authorize_id = 0;
            other.state        = ManagedState::Empty;

            return *this;
        }

    public:

        /// 接管一个载荷。已拥有可用载荷时**拒绝**（覆盖会丢所有权）。
        bool Adopt(Payload *adopted) noexcept
        {
            if (!adopted)
                return false;

            if (state == ManagedState::Owned)
                return false;

            payload      = adopted;
            authorize_id = NextAuthorizationId();
            state        = ManagedState::Owned;

            return true;
        }

        bool IsValid() const noexcept { return state == ManagedState::Owned && payload != nullptr; }

        Payload *Get() const noexcept { return IsValid() ? payload : nullptr; }

        ManagedState GetState() const noexcept { return state; }

        /// 唯一销毁授权 ID：随每次取用递增，换主后旧 ID 不再有效。
        uint64 AuthorizationId() const noexcept
        {
            return state == ManagedState::Owned ? authorize_id : 0;
        }

        /// 交出所有权（不销毁）。返回 nullptr 表示本对象并不拥有载荷。
        Payload *Release() noexcept
        {
            if (state != ManagedState::Owned)
                return nullptr;

            Payload *handed = payload;

            payload      = nullptr;
            authorize_id = 0;
            state        = ManagedState::Transferred;

            return handed;
        }

        /// 销毁一次。重复调用被拒，不会二次析构。
        ManagedDestroyResult Destroy() noexcept
        {
            if (state == ManagedState::Destroyed)
                return ManagedDestroyResult::AlreadyDestroyed;

            if (state != ManagedState::Owned || !payload)
                return ManagedDestroyResult::NoOwnership;

            delete payload;

            payload      = nullptr;
            authorize_id = 0;
            state        = ManagedState::Destroyed;

            return ManagedDestroyResult::Destroyed;
        }
    };
}//namespace hgl

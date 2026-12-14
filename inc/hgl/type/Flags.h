#pragma once

namespace hgl
{
    /**
     * 位掩码枚举特征。
     *
     * 仿照 Vulkan-HPP 的 Flags 设计：
     *   - 默认 isBitmask = false，不对任意枚举开放位运算符；
     *   - 通过 HGL_ENABLE_BITMASK_FLAGS(EnumType, AllFlags) 显式注册后，
     *     才可以对该枚举执行 | / & / ^ / ~ 并得到类型安全的 Flags<EnumType>。
     */
    template<typename BitType>
    struct FlagTraits
    {
        static constexpr bool isBitmask = false;
    };

    template<bool Condition, typename T = void>
    struct EnableIf
    {
    };

    template<typename T>
    struct EnableIf<true, T>
    {
        using type = T;
    };

    template<bool Condition, typename T = void>
    using EnableIfT = typename EnableIf<Condition, T>::type;

    /**
     * 强类型位掩码容器（零 STL、零运行时开销）。
     *
     * 设计要点：
     *   1. 单一成员 m_mask，内存布局与底层整型完全一致；
     *   2. 所有成员函数 constexpr noexcept；
     *   3. 仅允许同一种 BitType 的 Flags 之间做位运算，跨掩码类型不可隐式互转；
     *   4. 保留从底层整型（MaskType）的隐式兼容构造，方便与原生 Vulkan C API 平滑衔接；
     *   5. 到原生整型的转换显式化（ToMask / static_cast），避免意外退化。
     */
    template<typename BitType>
    class Flags
    {
    public:
        using BitsType = BitType;
        using MaskType = __underlying_type(BitType);

    private:
        MaskType m_mask{0};

    public:
        constexpr Flags() noexcept = default;

        constexpr Flags(BitType bit) noexcept
            : m_mask(static_cast<MaskType>(bit))
        {
        }

        constexpr Flags(const Flags &rhs) noexcept = default;

        constexpr Flags(MaskType flags) noexcept
            : m_mask(flags)
        {
        }

        constexpr Flags &operator=(const Flags &rhs) noexcept = default;

        // ── relational ────────────────────────────────────────────────
        constexpr bool operator<(const Flags &rhs) const noexcept { return m_mask < rhs.m_mask; }
        constexpr bool operator<=(const Flags &rhs) const noexcept { return m_mask <= rhs.m_mask; }
        constexpr bool operator>(const Flags &rhs) const noexcept { return m_mask > rhs.m_mask; }
        constexpr bool operator>=(const Flags &rhs) const noexcept { return m_mask >= rhs.m_mask; }
        constexpr bool operator==(const Flags &rhs) const noexcept { return m_mask == rhs.m_mask; }
        constexpr bool operator!=(const Flags &rhs) const noexcept { return m_mask != rhs.m_mask; }

        // ── logical ───────────────────────────────────────────────────
        constexpr bool operator!() const noexcept { return !m_mask; }

        // ── bitwise ───────────────────────────────────────────────────
        constexpr Flags operator&(const Flags &rhs) const noexcept { return Flags(static_cast<MaskType>(m_mask & rhs.m_mask)); }
        constexpr Flags operator|(const Flags &rhs) const noexcept { return Flags(static_cast<MaskType>(m_mask | rhs.m_mask)); }
        constexpr Flags operator^(const Flags &rhs) const noexcept { return Flags(static_cast<MaskType>(m_mask ^ rhs.m_mask)); }

        constexpr Flags operator~() const noexcept
        {
            return Flags(static_cast<MaskType>(static_cast<MaskType>(~m_mask) & FlagTraits<BitType>::allFlags));
        }

        constexpr Flags &operator|=(const Flags &rhs) noexcept
        {
            m_mask = static_cast<MaskType>(m_mask | rhs.m_mask);
            return *this;
        }

        constexpr Flags &operator&=(const Flags &rhs) noexcept
        {
            m_mask = static_cast<MaskType>(m_mask & rhs.m_mask);
            return *this;
        }

        constexpr Flags &operator^=(const Flags &rhs) noexcept
        {
            m_mask = static_cast<MaskType>(m_mask ^ rhs.m_mask);
            return *this;
        }

        // ── cast ──────────────────────────────────────────────────────
        constexpr explicit operator bool() const noexcept { return m_mask != 0; }
        constexpr explicit operator MaskType() const noexcept { return m_mask; }

        constexpr MaskType ToMask() const noexcept { return m_mask; }
        constexpr MaskType ToBinary() const noexcept { return m_mask; }

        // ── query ─────────────────────────────────────────────────────
        constexpr bool Has(BitType bit) const noexcept
        {
            const MaskType value = static_cast<MaskType>(bit);
            return (m_mask & value) == value;
        }

        constexpr bool Has(const Flags &rhs) const noexcept
        {
            return (m_mask & rhs.m_mask) == rhs.m_mask;
        }

        constexpr bool HasAny(const Flags &rhs) const noexcept
        {
            return (m_mask & rhs.m_mask) != 0;
        }
    };

    // ── BitType 与 Flags 的混合位运算（Vulkan-HPP 风格）──────────────
    template<typename BitType>
    constexpr Flags<BitType> operator&(BitType bit, const Flags<BitType> &flags) noexcept
    {
        return flags & bit;
    }

    template<typename BitType>
    constexpr Flags<BitType> operator|(BitType bit, const Flags<BitType> &flags) noexcept
    {
        return flags | bit;
    }

    template<typename BitType>
    constexpr Flags<BitType> operator^(BitType bit, const Flags<BitType> &flags) noexcept
    {
        return flags ^ bit;
    }

    // ── BitType 与 BitType 的位运算（仅对已注册的位掩码枚举开放）──────
    template<typename BitType, EnableIfT<FlagTraits<BitType>::isBitmask, int> = 0>
    constexpr Flags<BitType> operator&(BitType lhs, BitType rhs) noexcept
    {
        return Flags<BitType>(lhs) & rhs;
    }

    template<typename BitType, EnableIfT<FlagTraits<BitType>::isBitmask, int> = 0>
    constexpr Flags<BitType> operator|(BitType lhs, BitType rhs) noexcept
    {
        return Flags<BitType>(lhs) | rhs;
    }

    template<typename BitType, EnableIfT<FlagTraits<BitType>::isBitmask, int> = 0>
    constexpr Flags<BitType> operator^(BitType lhs, BitType rhs) noexcept
    {
        return Flags<BitType>(lhs) ^ rhs;
    }

    template<typename BitType, EnableIfT<FlagTraits<BitType>::isBitmask, int> = 0>
    constexpr Flags<BitType> operator~(BitType bit) noexcept
    {
        return ~Flags<BitType>(bit);
    }

    // ── BitType 在左、Flags 在右的比较（Vulkan-HPP 风格）────────────
    template<typename BitType>
    constexpr bool operator<(BitType bit, const Flags<BitType> &flags) noexcept
    {
        return flags > bit;
    }

    template<typename BitType>
    constexpr bool operator<=(BitType bit, const Flags<BitType> &flags) noexcept
    {
        return flags >= bit;
    }

    template<typename BitType>
    constexpr bool operator>(BitType bit, const Flags<BitType> &flags) noexcept
    {
        return flags < bit;
    }

    template<typename BitType>
    constexpr bool operator>=(BitType bit, const Flags<BitType> &flags) noexcept
    {
        return flags <= bit;
    }

    template<typename BitType>
    constexpr bool operator==(BitType bit, const Flags<BitType> &flags) noexcept
    {
        return flags == bit;
    }

    template<typename BitType>
    constexpr bool operator!=(BitType bit, const Flags<BitType> &flags) noexcept
    {
        return flags != bit;
    }
}//namespace hgl

/**
 * 为位掩码枚举启用 Flags 特征与位运算符。
 *
 * 必须在全局作用域调用（宏内部会打开 namespace hgl 写入特化）：
 *   HGL_ENABLE_BITMASK_FLAGS(MyNamespace::MyFlagBits,
 *                            uint32_t(0x1) | uint32_t(0x2))
 * AllFlagsExpression 应为底层整型掩码表达式（不要用该枚举自身的 Enum::eA|Enum::eB，
 * 特化尚未完成时位运算符的 SFINAE 特征尚不可见）。
 */
#define HGL_ENABLE_BITMASK_FLAGS(EnumType, AllFlagsExpression)                     \
    namespace hgl                                                                  \
    {                                                                              \
        template<>                                                                 \
        struct FlagTraits<EnumType>                                                \
        {                                                                          \
            static constexpr bool isBitmask = true;                                \
            static constexpr Flags<EnumType>::MaskType allFlags =                  \
                static_cast<Flags<EnumType>::MaskType>(AllFlagsExpression);        \
        };                                                                         \
    }

#pragma once

#include <hgl/CoreType.h>

namespace hgl::ecs
{
    /// Strongly typed scheduling domain key. Core only compares/stores it; layers define their own domains.
    class SystemDomainKey
    {
        uint32_t value_ = 0;

    public:
        constexpr SystemDomainKey() noexcept = default;
        constexpr explicit SystemDomainKey(const uint32_t value) noexcept : value_(value) {}

        constexpr uint32_t Value() const noexcept { return value_; }
        constexpr bool operator==(const SystemDomainKey &rhs) const noexcept { return value_ == rhs.value_; }
        constexpr bool operator!=(const SystemDomainKey &rhs) const noexcept { return value_ != rhs.value_; }
    };

    /// Optional generic group key used as a tie-breaker inside one order number.
    class SystemGroupKey
    {
        int32_t value_ = 0;

    public:
        constexpr SystemGroupKey() noexcept = default;
        constexpr explicit SystemGroupKey(const int32_t value) noexcept : value_(value) {}

        constexpr int32_t Value() const noexcept { return value_; }
        constexpr bool IsNone() const noexcept { return value_ == 0; }
        constexpr bool operator==(const SystemGroupKey &rhs) const noexcept { return value_ == rhs.value_; }
        constexpr bool operator!=(const SystemGroupKey &rhs) const noexcept { return value_ != rhs.value_; }
    };

    struct SystemSchedule
    {
        SystemDomainKey domain{};
        int32_t order = 0;
        SystemGroupKey group{};
    };

    /// Core default domain (gameplay tick). Rendering layers define their own domain keys and phase mappings.
    inline constexpr SystemDomainKey kDefaultSystemDomain{0};

    /// Core-owned ordering numbers for the Core systems that live in the default domain.
    /// Rendering layers may keep their own phase mapping numerically aligned without Core knowing it.
    inline constexpr int32_t kCoreSystemOrderInput = 0;
    inline constexpr int32_t kCoreSystemOrderPhysics = 1;
    inline constexpr int32_t kCoreSystemOrderTransform = 2;
}

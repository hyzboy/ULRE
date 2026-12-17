#pragma once

#include <hgl/type/RangeAllocator.h>

namespace hgl::vk
{
    // 源码兼容入口：实现已收敛到 CMCore 的 hgl::RangeAllocator。
    // 新消费者应直接包含 <hgl/type/RangeAllocator.h> 并使用 hgl::RangeAllocation。
    using RangeSpan = ::hgl::RangeSpan;
    using RangeAllocation = ::hgl::RangeAllocation;
    using RangeAllocatorStats = ::hgl::RangeAllocatorStats;
    using RangeAllocator = ::hgl::RangeAllocator;
}


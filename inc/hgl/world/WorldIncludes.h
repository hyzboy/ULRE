#pragma once

#include<hgl/mtl/MtlIncludes.h>
#include<hgl/vk/VkFwd.h>
#include<hgl/graph/contracts/ViewportInfo.h>

namespace hgl::mtl {}
namespace hgl::scene { namespace ssbo {} }

namespace hgl::world
{
    namespace mtl  = ::hgl::mtl;
    namespace ssbo = ::hgl::scene::ssbo;

    using namespace ::hgl::math;
}

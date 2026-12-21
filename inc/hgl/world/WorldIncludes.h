#pragma once

#include<hgl/mtl/MtlIncludes.h>
#include<hgl/render/vulkan/VkFwd.h>
#include<hgl/render/contracts/ViewportInfo.h>

namespace hgl::mtl {}
namespace hgl::scene { namespace ssbo {} }

namespace hgl::world
{
    namespace mtl  = ::hgl::mtl;
    namespace ssbo = ::hgl::scene::ssbo;

    using namespace ::hgl::math;
}

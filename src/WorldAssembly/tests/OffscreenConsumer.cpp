#include <hgl/world/assembly/OffscreenWorld.h>
#include <hgl/scene/vulkan/GraphicsContext.h>

int main()
{
    hgl::world::OffscreenWorldDesc desc;
    desc.width = 64;
    desc.height = 32;
    desc.cull_mode = hgl::ecs::CullMode::Inherit;
    desc.depth_format = PF_UNDEFINED;

    const auto create = &hgl::world::OffscreenWorld::Create;
    hgl::scene::GraphicsContext *gc = nullptr;
    if (desc.width == 0u && gc)
        gc->OnResize(VkExtent2D{0, 0});

    return create ? 0 : 2;
}

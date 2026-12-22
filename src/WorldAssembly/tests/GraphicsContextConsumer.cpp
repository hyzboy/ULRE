#include <hgl/scene/vulkan/GraphicsContext.h>

int main()
{
    const auto initialize = &hgl::scene::GraphicsContext::Initialize;
    const auto shutdown = &hgl::scene::GraphicsContext::Shutdown;
    const auto close = &hgl::scene::GraphicsContext::Close;
    const auto stop_async = &hgl::scene::GraphicsContext::StopAsyncProducers;
    const auto on_resize = &hgl::scene::GraphicsContext::OnResize;
    const auto get_device = &hgl::scene::GraphicsContext::GetDevice;
    const auto get_texture = &hgl::scene::GraphicsContext::GetManager<hgl::scene::TextureManager>;
    const auto get_geometry = &hgl::scene::GraphicsContext::GetManager<hgl::scene::GeometryManager>;

    return initialize && shutdown && close && stop_async && on_resize
        && get_device && get_texture && get_geometry ? 0 : 2;
}

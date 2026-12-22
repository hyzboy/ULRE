#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/SceneAssetReadAccess.h>
#include <hgl/scene/vulkan/SceneDeviceCloseAccess.h>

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
    using GC = hgl::scene::GraphicsContext;
    const auto get_read_access =
        static_cast<hgl::scene::SceneAssetReadAccess (GC::*)()>(&GC::GetAssetReadAccess);
    const auto get_files =
        static_cast<hgl::LoadedFileManager *(GC::*)()>(&GC::GetLoadedFileManager);
    const auto get_reads =
        static_cast<hgl::asset::AssetReadService *(GC::*)()>(&GC::GetAssetReadService);
    const auto get_domain =
        static_cast<uint64 (GC::*)() const>(&GC::GetAssetDeviceDomain);
    const auto get_residency =
        static_cast<hgl::scene::AssetResidencyBoard &(GC::*)()>(&GC::GetAssetResidencyBoard);
    const auto get_close_access =
        &GC::GetDeviceCloseAccess;

    return initialize && shutdown && close && stop_async && on_resize
        && get_device && get_texture && get_geometry
        && get_read_access && get_files && get_reads && get_domain && get_residency
        && get_close_access ? 0 : 2;
}

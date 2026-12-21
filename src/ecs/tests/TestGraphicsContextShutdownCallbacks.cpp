#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    int first_count = 0;
    int second_count = 0;

    void FirstCallback() { ++first_count; }
    void SecondCallback() { ++second_count; }

    class Dependent final : public hgl::render::vulkan::IDeviceCloseContributor
    {
    public:
        const char *CloseContributorName() const override { return "TestDependent"; }
        bool ContributorStopProducers(hgl::AnsiString &) override { return true; }
        bool ContributorRetireResources(hgl::AnsiString &) override { return true; }
    };
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestGraphicsContextShutdownCallbacks"));

    {
        hgl::scene::GraphicsContext graphics(nullptr);
        graphics.AddShutdownCallback(nullptr);
        graphics.AddShutdownCallback(&FirstCallback);
        graphics.AddShutdownCallback(&FirstCallback);
        graphics.AddShutdownCallback(&SecondCallback);
        Dependent dependent;
        if (!graphics.RegisterCloseDependent(&dependent)
         || !graphics.RegisterCloseDependent(&dependent)
         || graphics.Close().status != hgl::render::vulkan::DeviceCloseStatus::Blocked
         || first_count != 0 || second_count != 0)
        {
            GLogError(u8"GraphicsContext did not preserve live dependents");
            return 3;
        }
        graphics.UnregisterCloseDependent(&dependent);
        graphics.Shutdown();
        graphics.Shutdown();

        if (first_count != 1 || second_count != 1)
        {
            GLogError(u8"GraphicsContext shutdown callbacks were not called exactly once");
            return 1;
        }

        graphics.AddShutdownCallback(&FirstCallback);
    }

    if (first_count != 2 || second_count != 1)
    {
        GLogError(u8"GraphicsContext destructor did not release a re-registered callback");
        return 2;
    }

    return 0;
}

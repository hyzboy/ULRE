// 该范例演示：通过 SimpleScene 高层入口创建带材质的立方体和 ViewModel 相机。
#include <hgl/app/WorkManager.h>
#include <hgl/color/Color4f.h>
#include "../Shared/ExampleBoundedRun.h"
#include <hgl/world/assembly/SimpleScene.h>

using namespace hgl::app;
using namespace hgl;

class SimpleCubeApp final : public WorkObject
{
private:
    world::SimpleScene scene_;
    ulre_example::BoundedRun bounded_run_{ "SC" };

public:
    bool Init() override
    {
        SetClearColor(Color4f(0.2f, 0.2f, 0.2f, 1.0f));

        if (!scene_.Initialize(GetECSContext(), GetGraphicsContext()))
            return false;

        const world::SimpleVertexAttributeDesc layout[] =
        {
            { world::SimpleVertexSemantic::Position, world::SimpleVertexFormat::Vec3Float, nullptr },
            { world::SimpleVertexSemantic::Normal,   world::SimpleVertexFormat::Vec3Float, nullptr }
        };

        world::SimplePrimitiveDesc primitive;
        primitive.name = "CubeEntity";
        primitive.geometry_uri = "geo:builtin:cube";
        primitive.attributes = layout;
        primitive.attribute_count = 2;
        primitive.material_recipe_uri =
            "rcp:pack(ShaderLibrary):asset/recipe/Examples/GettingStarted/SimpleCube.DebugNormalColor";
        primitive.material_data_uri =
            "mtldata:pack(ShaderLibrary):asset/material_data/simple_cube";
        primitive.material_data_row = 0;

        if (!scene_.AddPrimitive(primitive))
            return false;

        world::SimpleCameraDesc camera;
        camera.name = "MainCamera";
        camera.mode = world::SimpleCameraControlMode::ViewModel;
        camera.target[0] = 0.0f;
        camera.target[1] = 0.0f;
        camera.target[2] = 0.0f;
        camera.distance = 6.0f;
        camera.yaw = 45.0f;
        camera.pitch = -20.0f;
        camera.is_main_camera = true;
        camera.viewport_info = GetViewportInfo();

        return scene_.AddCamera(camera);
    }

    void Tick(double delta_time) override
    {
        WorkObject::Tick(delta_time);
        bounded_run_.TickFrame();
        if (bounded_run_.ShouldExit())
            RequestExit(0);
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<SimpleCubeApp>(OS_TEXT("Simple Cube"), argc, argv, 1280, 720);
}

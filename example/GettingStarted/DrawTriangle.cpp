// 该范例演示：通过 SimpleScene 高层入口创建自定义顶点图元，并保留有界运行控制。
#include <hgl/app/WorkManager.h>
#include "../Shared/ExampleBoundedRun.h"
#include <hgl/world/assembly/SimpleScene.h>
#include <cstdint>

using namespace hgl::app;
using namespace hgl;

namespace
{
    constexpr uint32_t VERTEX_COUNT = 3;

    const float position_data_float[VERTEX_COUNT][2] =
    {
        { 0.5f,  0.25f },
        { 0.75f, 0.75f },
        { 0.25f, 0.75f }
    };

    int16_t position_data[VERTEX_COUNT][2] = {};

    const float color_data[VERTEX_COUNT][4] =
    {
        { 1.0f, 0.0f, 0.0f, 1.0f },
        { 0.0f, 1.0f, 0.0f, 1.0f },
        { 0.0f, 0.0f, 1.0f, 1.0f }
    };
}

class DrawTriangleApp final : public WorkObject
{
private:
    world::SimpleScene scene_;
    ulre_example::BoundedRun bounded_run_{ "DT" };

public:
    bool Init() override
    {
        if (!scene_.Initialize(GetECSContext(), GetGraphicsContext()))
            return false;

        uint32_t width = 0;
        uint32_t height = 0;
        if (!scene_.GetViewportExtent(width, height))
            return false;

        for (uint32_t i = 0; i < VERTEX_COUNT; ++i)
        {
            position_data[i][0] = static_cast<int16_t>(position_data_float[i][0] * width);
            position_data[i][1] = static_cast<int16_t>(position_data_float[i][1] * height);
        }

        const world::SimpleVertexAttributeDesc attributes[] =
        {
            { world::SimpleVertexSemantic::Position, world::SimpleVertexFormat::Vec2Int16, position_data },
            { world::SimpleVertexSemantic::Color,    world::SimpleVertexFormat::Vec4Float, color_data }
        };

        world::SimplePrimitiveDesc primitive;
        primitive.name = "TriangleEntity";
        primitive.vertex_count = VERTEX_COUNT;
        primitive.attributes = attributes;
        primitive.attribute_count = 2;
        primitive.material_recipe_uri =
            "rcp:pack(ShaderLibrary):asset/recipe/Examples/GettingStarted/DrawTriangle.VertexColor";

        return scene_.AddPrimitive(primitive);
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
    return RunFramework<DrawTriangleApp>(OS_TEXT("Draw Triangle"), argc, argv);
}

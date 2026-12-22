#pragma once

#include <hgl/type/Smart.h>
#include <cstdint>

namespace hgl::ecs { class ECSContext; }
namespace hgl::scene { class GraphicsContext; }
namespace hgl::render { struct ViewportInfo; }

namespace hgl::world
{
    enum class SimpleVertexSemantic : uint8_t
    {
        Position = 0,
        Normal,
        TexCoord,
        Color
    };

    enum class SimpleVertexFormat : uint8_t
    {
        Vec2Int16 = 0,
        Vec3Float,
        Vec4Float
    };

    struct SimpleVertexAttributeDesc
    {
        SimpleVertexSemantic semantic = SimpleVertexSemantic::Position;
        SimpleVertexFormat format = SimpleVertexFormat::Vec3Float;
        const void *data = nullptr;
    };

    struct SimplePrimitiveDesc
    {
        const char *name = "Primitive";
        /// 非空时从内置几何资产创建；否则用 attributes 中的原始顶点数据创建运行期几何。
        const char *geometry_uri = nullptr;
        uint32_t vertex_count = 0;
        const SimpleVertexAttributeDesc *attributes = nullptr;
        uint32_t attribute_count = 0;
        const char *material_recipe_uri = nullptr;
        const char *material_data_uri = nullptr;
        uint32_t material_data_row = 0;
        float position[3] = { 0.0f, 0.0f, 0.0f };
        float scale[3] = { 1.0f, 1.0f, 1.0f };
    };

    enum class SimpleCameraControlMode : uint8_t
    {
        FirstPerson = 0,
        ViewModel,
        LookAt,
        Free
    };

    struct SimpleCameraDesc
    {
        const char *name = "MainCamera";
        SimpleCameraControlMode mode = SimpleCameraControlMode::ViewModel;
        float target[3] = { 0.0f, 1.0f, 0.0f };
        float distance = 6.0f;
        float yaw = 45.0f;
        float pitch = -20.0f;
        bool is_main_camera = true;
        const hgl::render::ViewportInfo *viewport_info = nullptr;
    };

    /**
     * 面向普通示例的小型场景装配入口：把图元、材质和相机装配到主 ECS 世界。
     * 实现使用现有 GeometryCreater / PrimitiveAsset / ECS 系统，不创建平行渲染路径。
     */
    class SimpleScene
    {
    private:
        struct Impl;
        hgl::AutoDelete<Impl> impl_;

    public:
        SimpleScene();
        ~SimpleScene();

        SimpleScene(const SimpleScene &) = delete;
        SimpleScene &operator=(const SimpleScene &) = delete;

        bool Initialize(ecs::ECSContext *world, scene::GraphicsContext *graphics);
        bool GetViewportExtent(uint32_t &width, uint32_t &height);

        bool AddPrimitive(const SimplePrimitiveDesc &desc);
        bool AddCamera(const SimpleCameraDesc &desc);
    };
}

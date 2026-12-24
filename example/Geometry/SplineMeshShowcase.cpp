// SplineMeshShowcase —— 实时变形 SplineMesh 与分段物理碰撞演示。
//
// 覆盖点：
//   1) 调用方注册 Cube / Tube(Pipe) / Plane(道路) 等图元，源网格沿变形主轴细分 64 段，
//      由 SplineMeshComponent / SplineMeshBakeSystem 生成局部曲线与映射绑定；
//   2) 曲线每帧变化时复用世界内局部缓存，由候选链把去重后的曲线/段驻留到设备双池并
//      发布不可变批表与间接绘制，旧版本按提交证据退休；
//   3) 分段复合碰撞代理同步到 ModelCollisionProxyComponent + JoltPhysicsSystem，
//      动态小球落在实时变形的道路/管道上发生滚动与碰撞；
//   4) [1]/[2]/[3]/[4] 切换模式；Space 暂停；[ ] 调节曲线分段数；B 重置小球；
//      鼠标左拖旋转、右拖平移、滚轮缩放。SMS_MODE / SMS_SECTIONS 用于有界运行。
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/render/SystemGroupPolicy.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/TextComponent.h>
#include<hgl/ecs/components/RigidBodyComponent.h>
#include<hgl/ecs/components/ModelCollisionProxyComponent.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/ecs/systems/tick/JoltPhysicsInstall.h>
#include<hgl/ecs/systems/tick/JoltPhysicsSystem.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include<hgl/ecs/components/SplineMeshComponent.h>
#include<hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/scene/vulkan/assets/GeometryAsset.h>
#include<hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/geo/GeometryBuilder.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/render/DynamicMesh.h>
#include<hgl/scene/font/FontSource.h>
#include<hgl/scene/font/TextCharSSBO.h>
#include<hgl/color/Color4ub.h>
#include<hgl/math/Vector.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/app/WorkManager.h>
#include "../Shared/ExampleAppBase.h"
#include<cmath>
#include<cstdlib>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::mtl;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::curve;

namespace
{
    constexpr char kSplineSourceRecipe[] =
        "rcp:pack(ShaderLibrary):asset/recipe/Examples/Environment/BasicLitSunDirection.Lit";
    constexpr char kSplineSourceMaterialData[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/basic_lit_sun_direction";

    struct SplineSourceFixture
    {
        Geometry *geometry = nullptr;
        ::hgl::mtl::MaterialRecipe recipe{};
        PrimitiveAsset primitive{};
        PrimitiveHandle handle;
    };

    uint32_t PackColor(const uint8_t r, const uint8_t g, const uint8_t b, const uint8_t a = 255u)
    {
        return Color4ub(r, g, b, a).packUnorm4x8();
    }

    bool KeyPressed(const bool down, bool &previous)
    {
        const bool pressed = down && !previous;
        previous = down;
        return pressed;
    }

    DynamicMeshVertex MakeDMVertex(const math::Vector3f &p, const float r, const float g, const float b)
    {
        DynamicMeshVertex v{};
        v.position[0] = p.x;
        v.position[1] = p.y;
        v.position[2] = p.z;
        v.color[0] = r;
        v.color[1] = g;
        v.color[2] = b;
        v.color[3] = 1.0f;
        return v;
    }

    constexpr float kPi = 3.14159265358979323846f;

    Geometry *CreateSplinePlane(GeometryCreater &creater, const uint segments)
    {
        if(!creater.Init("SplinePlane", (segments + 1u) * 3u, segments * 12u))
            return nullptr;
        inline_geometry::GeometryBuilder builder(&creater);
        if(!builder.IsValid())
            return nullptr;
        for(uint y = 0u; y <= segments; ++y)
        {
            const float v = static_cast<float>(y) / static_cast<float>(segments);
            for(uint x = 0u; x <= 2u; ++x)
            {
                const float u = static_cast<float>(x) * 0.5f;
                builder.WriteVertex(u - 0.5f, v - 0.5f, 0.0f);
                builder.WriteNTB(0.0f, 0.0f, 1.0f);
                builder.WriteTexCoord(u, v);
            }
        }
        auto indices = creater.GetIndexAccessor<uint32>();
        uint32 *ip = indices;
        if(!ip)
            return nullptr;
        for(uint y = 0u; y < segments; ++y)
        {
            for(uint x = 0u; x < 2u; ++x)
            {
                const uint32 a = y * 3u + x;
                *ip++ = a; *ip++ = a + 1u; *ip++ = a + 3u;
                *ip++ = a + 1u; *ip++ = a + 4u; *ip++ = a + 3u;
            }
        }
        return creater.CreateWithAABB(math::Vector3f(-0.5f, -0.5f, 0.0f),
                                     math::Vector3f(0.5f, 0.5f, 0.0f));
    }

    CurveData BuildAnimatedCurve(const double t, const float amplitude)
    {
        constexpr uint32_t kNodeCount = 5u;
        math::Vector3f points[kNodeCount];
        const float breathe = 0.85f + 0.15f * std::sin(static_cast<float>(t) * 0.55f);
        for(uint32_t i = 0u; i < kNodeCount; ++i)
        {
            const float u = static_cast<float>(i) / static_cast<float>(kNodeCount - 1u);
            const float x = -6.0f + 12.0f * u;
            // S 形曲线：沿 X 拉伸，Z 轴前半段上拱、后半段下凹，中点回到中轴形成拐点。
            const float z = 2.3f * breathe * std::sin(u * 2.0f * kPi)
                          + 0.18f * amplitude * std::sin(static_cast<float>(t) * 1.15f + u * 5.2f);
            const float y = 0.35f * amplitude * std::sin(static_cast<float>(t) * 0.7f + u * 3.1f);
            points[i] = math::Vector3f(x, y, z);
        }
        return MakeHermiteCurve(points, kNodeCount, false);
    }

    CurveData BuildAnimatedRibbon2DCurve(const double t)
    {
        constexpr uint32_t kNodeCount = 9u;
        constexpr float kRadius = 4.5f;
        math::Vector3f points[kNodeCount];
        float widths[kNodeCount];
        // 弧形：一段明显的圆弧，两端下垂/内收，形成清楚的弧线而非直线。
        const float sweep = 1.22f + 0.10f * std::sin(static_cast<float>(t) * 0.6f);
        for(uint32_t i = 0u; i < kNodeCount; ++i)
        {
            const float u = static_cast<float>(i) / static_cast<float>(kNodeCount - 1u);
            const float theta = (u * 2.0f - 1.0f) * sweep;
            points[i] = math::Vector3f(kRadius * std::sin(theta),
                                       kRadius * std::cos(theta) - kRadius + 0.4f,
                                       0.0f);
            widths[i] = 1.0f + 0.35f * std::sin(static_cast<float>(t) * 0.9f + u * 5.0f);
        }

        CurveData curve = MakeHermiteCurve(points, kNodeCount, false);
        curve.space = CurveSpace::Curve2D;
        for(uint32_t i = 0u; i < kNodeCount; ++i)
            curve.nodes[static_cast<int>(i)].attributes.width = widths[i];
        return curve;
    }
}

class SplineMeshShowcaseApp final : public ulre_example::ExampleAppBase
{
    enum class ShowMode : uint8_t
    {
        Pipe = 0,
        Cube,
        PlaneRoad,
        Ribbon2D,
        Count
    };

    ECSContext *world = nullptr;
    SplineMeshRenderPipeline *pipeline = nullptr;
    JoltPhysicsSystem *physics_raw = nullptr;
    FontSourceLease hud_font;
    TextComponent *hud = nullptr;

    SplineSourceFixture source_fixtures[4];
    ShowMode mode = ShowMode::PlaneRoad;
    uint32_t section_count = 48u;
    GlobalSSBOBinding material_binding{};

    Entity *surface_entity = nullptr;
    SplineMeshComponent *surface_component = nullptr;

    static constexpr uint32_t kBallCount = 4u;
    Entity *ball_entities[kBallCount]{};
    PrimitiveHandle ball_visual_handle{};

    double elapsed = 0.0;
    double auto_switch_timer = 0.0;
    uint64_t frame_index = 0u;
    bool paused = false;
    bool auto_switch = true;

    bool prev_1 = false;
    bool prev_2 = false;
    bool prev_3 = false;
    bool prev_4 = false;
    bool prev_space = false;
    bool prev_left = false;
    bool prev_right = false;
    bool prev_b = false;

    U16String last_hud;

    static const char *ModeName(const ShowMode m)
    {
        switch(m)
        {
            case ShowMode::Pipe: return "Pipe(Tube)";
            case ShowMode::Cube: return "Cube";
            case ShowMode::PlaneRoad: return "PlaneRoad";
            case ShowMode::Ribbon2D: return "Ribbon2D";
            default: return "Unknown";
        }
    }

    bool CreateSources()
    {
        GraphicsContext *graphics = world ? world->Environment().GetGraphicsContext() : nullptr;
        GeometryManager *geometry_manager = graphics ? graphics->GetGeometryManager() : nullptr;
        GeometryAssetRegistry *geometry_registry = graphics ? graphics->GetGeometryAssetRegistry() : nullptr;
        ::hgl::mtl::MaterialDataBlockRegistry *material_blocks =
            graphics ? graphics->GetMaterialDataBlockRegistry() : nullptr;
        GlobalSSBOBufferRegistry *global_ssbo =
            graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        if(!geometry_manager || !geometry_registry || !material_blocks || !global_ssbo)
            return false;

        const GeometryVertexFormat source_format{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2F},
            {VertexSemantic::Normal,   VF_V3F},
        };
        GeometryBufferPool *source_pool =
            geometry_manager->CreateGeometryBufferPool(source_format);
        if(!source_pool || !source_pool->Init(HGL_SIZE_1MB, HGL_SIZE_1MB, IndexType::U32))
            return false;

        const ::hgl::mtl::MaterialRecipe *loaded_recipe =
            graphics->FindOrLoadMaterialRecipe(kSplineSourceRecipe);
        if(!loaded_recipe
        || !material_blocks->GetRowBinding(global_ssbo,
                                           ToOSString(kSplineSourceMaterialData),
                                           0u,
                                           material_binding))
            return false;

        PrimitiveAssetRegistry *primitive_registry = graphics->GetPrimitiveAssetRegistry();
        if(!primitive_registry)
            return false;

        // 源头几何体在这里由调用方自行生成：三种 3D 源都在拉伸主轴（局部 Y/Z）上
        // 预留足够长的纵向切片，GPU 逐顶点变形才能贴合 S 形曲线；切片只属于调用方
        // 的几何数据，管线本身不生成任何几何。
        constexpr uint kLongitudinalSegments = 64u;

        const U8String geometry_ids[4] = {
            U8String(u8"runtime:SplineShowcase.PipeTube"),
            U8String(u8"runtime:SplineShowcase.Cube"),
            U8String(u8"runtime:SplineShowcase.Road"),
            U8String(u8"runtime:SplineShowcase.Ribbon")
        };

        GeometryCreater creater(source_pool);
        SharedCreaterScope scope(geometry_registry, &creater);

        inline_geometry::TubeCreateInfo tube_desc{};
        tube_desc.length = 2.0f;
        tube_desc.outer_radius = 1.0f;
        tube_desc.inner_radius = 0.6f;
        tube_desc.segments = 64u;
        tube_desc.generate_caps = true;
        tube_desc.length_segments = kLongitudinalSegments;

        inline_geometry::CubeCreateInfo cube_desc{};
        cube_desc.segments_x = 2u;
        cube_desc.segments_y = kLongitudinalSegments;
        cube_desc.segments_z = 2u;
        cube_desc.ntb = NTBType::Normal;
        cube_desc.tex_coord = true;

        for(uint32_t i = 0u; i < 4u; ++i)
        {
            Geometry *raw_geometry = nullptr;
            switch(i)
            {
                case 0u: raw_geometry = inline_geometry::CreateTube(&creater, &tube_desc); break;
                case 1u: raw_geometry = inline_geometry::CreateCube(&creater, &cube_desc); break;
                case 2u:
                case 3u: raw_geometry = CreateSplinePlane(creater, kLongitudinalSegments); break;
                default: break;
            }
            Geometry *geometry = raw_geometry
                ? geometry_registry->AdoptRuntimeGeometry(raw_geometry, geometry_ids[i], "[SplineShowcase]")
                : nullptr;
            if(!geometry
            || !geometry->EnsureMeshDrawParams(global_ssbo, graphics->GetDevice()))
                return false;

            SplineSourceFixture &fixture = source_fixtures[i];
            fixture.geometry = geometry;
            fixture.recipe = *loaded_recipe;
            fixture.primitive = PrimitiveAsset(fixture.geometry,
                                               &fixture.recipe,
                                               PrimitiveType::Triangles);
            if(!fixture.primitive.IsValid())
                return false;

            U8String primitive_id = geometry_ids[i];
            primitive_id += U8String(u8".primitive");
            fixture.handle = primitive_registry->RegisterRuntimeAsset(fixture.primitive, primitive_id);
            if(!fixture.handle.IsValid())
                return false;
        }

        auto *material_data = world->RenderData().GetOrCreateMaterialData(surface_entity->GetEntityID());
        if(!material_data)
            return false;
        material_data->SetDataResource(material_binding);
        return true;
    }

    bool SelectMode(const ShowMode new_mode)
    {
        if(!surface_component)
            return false;
        if(new_mode == mode && surface_component->primitive_handle.IsValid())
            return true;

        mode = new_mode;
        const SplineSourceFixture &fixture = source_fixtures[static_cast<uint32_t>(mode)];
        if(!fixture.handle.IsValid())
            return false;
        surface_component->primitive_handle = fixture.handle;
        surface_component->bake_mode = (mode == ShowMode::Ribbon2D)
            ? SplineBakeMode::Ribbon2D : SplineBakeMode::Curve3D;
        surface_component->forward_axis = (mode == ShowMode::Pipe)
            ? SplineForwardAxis::Z : SplineForwardAxis::Y;
        surface_component->section_count = section_count;
        surface_component->bake_options.tolerance = 0.01f;
        surface_component->range_start = 0.0f;
        surface_component->range_end = 1.0f;
        surface_component->enable_collision = true;
        surface_component->MarkDirty();
        return true;
    }

    bool PublishActiveCurve()
    {
        if(!surface_component)
            return false;

        const float amplitude = 1.0f;
        if(mode == ShowMode::Ribbon2D)
        {
            surface_component->curve = BuildAnimatedRibbon2DCurve(elapsed);
            surface_component->bake_mode = SplineBakeMode::Ribbon2D;
            surface_component->forward_axis = SplineForwardAxis::Y;
            surface_component->ribbon_up = math::Vector3f(0.0f, 0.0f, 1.0f);
            surface_component->section_count = section_count;
            surface_component->bake_options.tolerance = 0.01f;
            surface_component->MarkDirty();
            return true;
        }

        surface_component->curve = BuildAnimatedCurve(elapsed, amplitude);
        surface_component->bake_mode = SplineBakeMode::Curve3D;
        surface_component->forward_axis = (mode == ShowMode::Pipe)
            ? SplineForwardAxis::Z
            : SplineForwardAxis::Y;
        surface_component->frame_options.initial_up = (mode == ShowMode::PlaneRoad)
            ? math::Vector3f(0.0f, -1.0f, 0.0f)
            : math::Vector3f(0.0f, 0.0f, 1.0f);
        surface_component->section_count = section_count;
        surface_component->bake_options.tolerance = 0.01f;
        surface_component->MarkDirty();
        return true;
    }

    bool CreatePhysics()
    {
        auto physics = InstallJoltPhysics(world);
        if(!physics)
            return false;
        physics_raw = physics.get();
        return physics_raw != nullptr;
    }

    bool PrepareSurfaceEntity()
    {
        surface_entity = world->CreateEntity<Entity>("SplineCollisionSurface");
        if(!surface_entity)
            return false;

        world->Spatial().CreateTransform(surface_entity->GetEntityID(), Mobility::Static);
        auto *proxy = surface_entity->AddComponent<ModelCollisionProxyComponent>();
        auto *rb = surface_entity->AddComponent<RigidBodyComponent>();
        surface_component = surface_entity->AddComponent<SplineMeshComponent>();
        if(!proxy || !rb || !surface_component)
            return false;
        surface_component->enabled = true;
        surface_component->enable_collision = true;
        surface_component->collision_width_scale = 1.0f;
        surface_component->collision_thickness_scale = 1.0f;
        rb->motion_type = BodyMotionType::Static;
        rb->friction = 0.6f;
        rb->restitution = 0.1f;
        return true;
    }

    void ResetBalls()
    {
        if(!world || !physics_raw)
            return;

        for(uint32_t i = 0u; i < kBallCount; ++i)
        {
            Entity *ball = ball_entities[i];
            if(!ball)
                continue;

            const float x = -3.6f + static_cast<float>(i) * 2.4f;
            const float z = 2.1f + static_cast<float>(i % 2u) * 0.8f;
            const math::Vector3f pos(x, 0.0f, z);
            const glm::quat rot = glm::identity<glm::quat>();

            TransformAccessor transform = world->Spatial().GetTransformByEntity(ball->GetEntityID());
            if(transform.IsValid())
            {
                transform.SetWorldPosition(pos);
                transform.SetWorldRotation(rot);
            }

            RigidBodyComponent *rb = GetRigidBody(ball);
            if(rb && rb->IsValidBody() && physics_raw)
            {
                physics_raw->SetPositionAndRotation(rb->jolt_body_id, pos, rot, true);
                physics_raw->SetLinearVelocity(rb->jolt_body_id, math::Vector3f(0.35f * (static_cast<float>(i) - 1.5f), 0.0f, -1.4f));
                physics_raw->SetAngularVelocity(rb->jolt_body_id, math::Vector3f(0.0f, 0.0f, 0.0f));
            }
        }
    }

    bool PrepareBallVisual()
    {
        auto *device = GetDevice();
        auto *buffer_manager = GetManager<BufferManager>();
        auto *geometry_registry = GetGeometryAssetRegistry();
        auto *graphics = GetGraphicsContext();
        auto *primitive_registry = graphics ? graphics->GetPrimitiveAssetRegistry() : nullptr;
        const MaterialRecipe *recipe = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Debug/SimplestAxis.VertexColor");
        if(!device || !buffer_manager || !geometry_registry || !primitive_registry || !recipe)
            return false;

        static constexpr float positions[8][3] = {
            {-0.27f, -0.27f, -0.27f}, { 0.27f, -0.27f, -0.27f},
            {-0.27f,  0.27f, -0.27f}, { 0.27f,  0.27f, -0.27f},
            {-0.27f, -0.27f,  0.27f}, { 0.27f, -0.27f,  0.27f},
            {-0.27f,  0.27f,  0.27f}, { 0.27f,  0.27f,  0.27f}
        };
        static constexpr float colors[8][4] = {
            {0.85f, 0.25f, 0.18f, 1.0f}, {0.85f, 0.25f, 0.18f, 1.0f},
            {0.85f, 0.25f, 0.18f, 1.0f}, {0.85f, 0.25f, 0.18f, 1.0f},
            {1.0f, 0.62f, 0.18f, 1.0f}, {1.0f, 0.62f, 0.18f, 1.0f},
            {1.0f, 0.62f, 0.18f, 1.0f}, {1.0f, 0.62f, 0.18f, 1.0f}
        };
        static constexpr uint32_t indices[36] = {
            0,1,2, 2,1,3, 4,6,5, 5,6,7,
            0,4,1, 1,4,5, 2,3,6, 3,7,6,
            0,2,4, 4,2,6, 1,5,3, 3,5,7
        };
        const GeometryVertexFormat format = {
            {VertexSemantic::Position, VF_V3F}, {VertexSemantic::Color, VF_V4F}
        };
        GeometryCreater creater(device, format, buffer_manager);
        if(!creater.Init("BallVisual", 8, 36)
         || !creater.WriteVertexAttribBuffer(VAN::Position, VF_V3F, positions)
         || !creater.WriteVertexAttribBuffer(VAN::Color, VF_V4F, colors)
         || !creater.WriteIBO(indices))
            return false;
        Geometry *geometry = creater.CreateWithAABB(math::Vector3f(-0.27f), math::Vector3f(0.27f));
        geometry = geometry ? geometry_registry->AdoptRuntimeGeometry(
            geometry, U8String(u8"runtime:SplineShowcase.BallVisual"), "[SplineShowcase]") : nullptr;
        auto *global_ssbo = graphics->GetGlobalSSBOBufferRegistry();
        if(!geometry || !global_ssbo || !geometry->EnsureMeshDrawParams(global_ssbo, device))
            return false;
        PrimitiveAsset asset(geometry, recipe, PrimitiveType::Triangles);
        ball_visual_handle = primitive_registry->RegisterRuntimeAsset(
            asset, U8String(u8"runtime:SplineShowcase.BallVisual"));
        return ball_visual_handle.IsValid();
    }

    bool CreateBalls()
    {
        if(!PrepareBallVisual())
            return false;
        for(uint32_t i = 0u; i < kBallCount; ++i)
        {
            Entity *ball = world->CreateEntity<Entity>("SplinePhysicsBall");
            if(!ball)
                return false;
            ball_entities[i] = ball;

            world->Spatial().CreateTransform(ball->GetEntityID(), Mobility::Movable);
            TransformAccessor transform = world->Spatial().GetTransformByEntity(ball->GetEntityID());
            transform.SetWorldPosition(math::Vector3f(-3.6f + static_cast<float>(i) * 2.4f, 0.0f, 4.0f));

            auto *proxy = ball->AddComponent<ModelCollisionProxyComponent>();
            auto *rb = ball->AddComponent<RigidBodyComponent>();
            auto *visual = world->GetOrCreateGeometryData(ball);
            if(!proxy || !rb || !visual)
                return false;
            visual->SetPrimitiveAssetHandle(ball_visual_handle);

            const float radius = 0.28f;
            const math::Vector3f corners[8] = {
                {-radius, -radius, -radius}, {radius, -radius, -radius},
                {-radius,  radius, -radius}, {radius,  radius, -radius},
                {-radius, -radius,  radius}, {radius, -radius,  radius},
                {-radius,  radius,  radius}, {radius,  radius,  radius}
            };
            proxy->AddConvexHull(corners, 8u, math::Vector3f(0.0f, 0.0f, 0.0f));
            rb->motion_type = BodyMotionType::Dynamic;
            rb->mass = 1.0f;
            rb->friction = 0.5f;
            rb->restitution = 0.45f;
            rb->linear_damping = 0.05f;
            rb->angular_damping = 0.1f;

            if(physics_raw)
                physics_raw->CreateOrUpdateBody(ball);
        }

        ResetBalls();
        return true;
    }

    void HandleInput()
    {
        auto input_holder = world ? world->GetSystem<InputSystem>() : decltype(world->GetSystem<InputSystem>())();
        InputSystem *input = input_holder.get();
        if(!input)
            return;

        if(KeyPressed(input->IsKeyDown(io::KeyboardButton::_1), prev_1))
            SelectMode(ShowMode::Pipe);
        if(KeyPressed(input->IsKeyDown(io::KeyboardButton::_2), prev_2))
            SelectMode(ShowMode::Cube);
        if(KeyPressed(input->IsKeyDown(io::KeyboardButton::_3), prev_3))
            SelectMode(ShowMode::PlaneRoad);
        if(KeyPressed(input->IsKeyDown(io::KeyboardButton::_4), prev_4))
            SelectMode(ShowMode::Ribbon2D);

        if(KeyPressed(input->IsKeyDown(io::KeyboardButton::Space), prev_space))
            paused = !paused;

        if(KeyPressed(input->IsKeyDown(io::KeyboardButton::LeftBracket), prev_left))
        {
            if(section_count > 16u)
                section_count -= 8u;
        }
        if(KeyPressed(input->IsKeyDown(io::KeyboardButton::RightBracket), prev_right))
        {
            if(section_count < 96u)
                section_count += 8u;
        }
        if(KeyPressed(input->IsKeyDown(io::KeyboardButton::B), prev_b))
            ResetBalls();

    }

    void UpdateHud()
    {
        if(!hud || !pipeline)
            return;

        SplineMeshRecordStats record_stats{};
        const bool have_mesh = surface_entity
            && pipeline->GetComponentRecordStats(surface_entity->GetEntityID(), record_stats);
        SplineMeshPipelineStats pipe{};
        pipeline->GetPipelineStats(pipe);

        U16String text = U16_TEXT("== SplineMeshShowcase ==\n");
        text += U16_TEXT("[1] Pipe  [2] Cube  [3] PlaneRoad  [4] Ribbon2D   [Space] ");
        text += paused ? U16_TEXT("继续") : U16_TEXT("暂停");
        text += U16_TEXT("   [ / ] 段数=");
        text += U16String::numberOf(section_count);
        text += U16_TEXT("   [B] 重置小球   [左拖] 旋转 [右拖] 平移 [滚轮] 缩放\nMode=");
        switch(mode)
        {
            case ShowMode::Pipe: text += U16_TEXT("Pipe(Tube)"); break;
            case ShowMode::Cube: text += U16_TEXT("Cube"); break;
            case ShowMode::PlaneRoad: text += U16_TEXT("PlaneRoad"); break;
            case ShowMode::Ribbon2D: text += U16_TEXT("Ribbon2D"); break;
            default: text += U16_TEXT("Unknown"); break;
        }
        if(have_mesh)
        {
            text += U16_TEXT("  rev=");
            text += U16String::numberOf(static_cast<uint64>(record_stats.revision));
            text += U16_TEXT("/");
            text += U16String::numberOf(static_cast<uint64>(record_stats.published_revision));
            text += U16_TEXT("  sections=");
            text += U16String::numberOf(record_stats.section_count);
        }
        text += U16_TEXT("\nlive_versions=");
        text += U16String::numberOf(pipe.live_versions);
        text += U16_TEXT("  pending_retire=");
        text += U16String::numberOf(pipe.pending_retirement);
        text += U16_TEXT("  ranges_active=");
        text += U16String::numberOf(pipe.range_stats.active_ranges);
        text += U16_TEXT("  blocks=");
        text += U16String::numberOf(pipe.range_stats.block_count);
        const ModelCollisionProxyComponent *surface_proxy =
            GetModelCollisionProxy(surface_entity);
        text += U16_TEXT("\ncollision_segments=");
        text += U16String::numberOf(surface_proxy
            ? static_cast<uint64>(surface_proxy->GetBodyCount()) : 0ull);
        text += U16_TEXT("  physics_bodies=");
        text += U16String::numberOf(kBallCount + 1u);

        if(text != last_hud)
        {
            last_hud = text;
            hud->SetText(text);
        }
    }

public:
    SplineMeshShowcaseApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "SMS";
        cfg.selfcheck_frame = 20u;
        cfg.dump_frame = 20u;
        SetupExampleConfig(cfg);
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.025f, 0.035f, 0.065f, 1.0f));

        world = GetECSContext();
        if(!world || !world->EnsureCameraSystem())
        {
            GLogError(u8"[SplineShowcase] ECS 世界或相机系统不可用");
            return false;
        }
        world->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);

        // SplineMesh and DynamicMesh submit their own draws; neither consumes HZB.
        // Keep CSM, but leave occlusion history disabled for this demo.
        if(auto cull_system = world->GetSystem<GPUCullSystem>())
            cull_system->SetHZBCullingEnabled(false);

        auto light_system = world->GetSystem<LightSystem>();
        if(!light_system)
            light_system = world->RegisterSystem<LightSystem>();
        if(!light_system)
        {
            GLogError(u8"[SplineShowcase] 主方向光系统不可用");
            return false;
        }
        light_system->SetMainLightDirection(math::Vector3f(0.35f, -0.75f, 0.55f));
        light_system->SetMainLightColor(Color4f(1.0f, 0.94f, 0.86f, 1.0f));
        light_system->SetMainLightIntensity(3.0f);

        if(!EnsureSystemGroupSystems(world, SystemGroupID::SplineMesh, GetActiveRenderTarget()))
        {
            GLogError(u8"[SplineShowcase] SplineMesh 系统组安装失败");
            return false;
        }

        pipeline = dynamic_cast<SplineMeshRenderPipeline *>(
            world->PipelineRegistry().Get(SplineMeshRenderPipeline::kName));
        if(!pipeline)
        {
            GLogError(u8"[SplineShowcase] SplineMeshRenderPipeline 未注册");
            return false;
        }

        if(!CreatePhysics() || !PrepareSurfaceEntity())
        {
            GLogError(u8"[SplineShowcase] 物理系统初始化失败");
            return false;
        }

        Entity *camera_entity = world->CreateEntity<Entity>("SplineMeshCamera");
        CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        if(!camera)
        {
            GLogError(u8"[SplineShowcase] 相机创建失败");
            return false;
        }

        camera->control_mode = CameraControlMode::ViewModel;
        camera->custom_matrices = false;
        camera->target = math::Vector3f(0.0f, 0.0f, 0.2f);
        camera->yaw = 90.0f;
        camera->pitch = -20.264f;
        camera->distance = 13.858f;
        camera->fov = 55.0f;
        camera->near_plane = 0.1f;
        camera->far_plane = 100.0f;
        camera->position = math::Vector3f(0.0f, -13.0f, 5.0f);
        camera->forward = math::Vector3f(0.0f, 0.95f, -0.30f);
        camera->right = math::Vector3f(1.0f, 0.0f, 0.0f);
        camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->is_main_camera = true;
        camera->viewport_info = GetViewportInfo();
        camera->matrix_dirty = true;

        hud_font = CreateFontSource(OS_TEXT("微软雅黑"), 20);
        if(!hud_font)
        {
            GLogError(u8"[SplineShowcase] 测试字体不可用");
            return false;
        }
        Entity *hud_entity = world->CreateEntity();
        hud = hud_entity ? hud_entity->AddComponent<TextComponent>() : nullptr;
        if(!hud)
            return false;

        layout::CharStyle hud_style{};
        hud_style.text_color = PackColor(205, 225, 245);
        hud->SetFontSource(hud_font.Get());
        hud->SetStartPosition({ 40, 30 });
        hud->SetCharStyle(hud_style);
        hud->SetText(U16_TEXT("== SplineMeshShowcase =="));

        if(!CreateSources())
        {
            GLogError(u8"[SplineShowcase] 调用方几何/材质源创建失败");
            return false;
        }

        if(const char *m = getenv("SMS_MODE"))
        {
            if(strcmp(m, "pipe") == 0 || strcmp(m, "1") == 0)
                mode = ShowMode::Pipe;
            else if(strcmp(m, "cube") == 0 || strcmp(m, "2") == 0)
                mode = ShowMode::Cube;
            else if(strcmp(m, "road") == 0 || strcmp(m, "3") == 0)
                mode = ShowMode::PlaneRoad;
            else if(strcmp(m, "ribbon") == 0 || strcmp(m, "ribbon2d") == 0 || strcmp(m, "4") == 0)
                mode = ShowMode::Ribbon2D;
        }
        if(const char *sections = getenv("SMS_SECTIONS"))
        {
            const int parsed = atoi(sections);
            if(parsed >= 16 && parsed <= 96)
                section_count = static_cast<uint32_t>(parsed);
        }

        if(!SelectMode(mode))
            return false;
        if(!CreateBalls())
            return false;

        PublishActiveCurve();
        UpdateHud();
        return true;
    }

    void OnPreTick(double delta_time) override
    {
        HandleInput();

        if(!paused)
            elapsed += delta_time;

        if(auto_switch && !paused)
        {
            auto_switch_timer += delta_time;
            if(auto_switch_timer >= 7.0)
            {
                auto_switch_timer = 0.0;
                const uint32_t next = (static_cast<uint32_t>(mode) + 1u) % static_cast<uint32_t>(ShowMode::Count);
                SelectMode(static_cast<ShowMode>(next));
            }
        }

        if(!PublishActiveCurve())
            GLogError(u8"[SplineShowcase] 发布曲线分段帧失败");

        UpdateHud();
    }

    void OnTick(double /*delta_time*/) override
    {
        ++frame_index;
        if(frame_index == 1u || (frame_index % 30u) == 0u)
        {
            SplineMeshPipelineStats pipe{};
            pipeline->GetPipelineStats(pipe);
            const ModelCollisionProxyComponent *surface_proxy =
                GetModelCollisionProxy(surface_entity);
            GLogInfo(u8"[SplineShowcase] frame=%llu mode=%s sections=%u ranges=%u blocks=%u live_versions=%u retired=%u collision_segments=%u",
                     static_cast<unsigned long long>(frame_index), ModeName(mode), section_count,
                     pipe.range_stats.active_ranges, pipe.range_stats.block_count,
                     pipe.live_versions, pipe.pending_retirement,
                     surface_proxy ? surface_proxy->GetBodyCount() : 0u);
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<SplineMeshShowcaseApp>(
        OS_TEXT("SplineMeshShowcase"), argc, argv, 1600, 900);
}

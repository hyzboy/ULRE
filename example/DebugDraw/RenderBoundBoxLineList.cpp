// 该范例主要演示使用ECS架构绘制多个几何体，并使用 DebugLineShape 系统以原生 LineList 绘制包围盒
// This example demonstrates rendering multiple geometries with ECS and drawing their bounding boxes
// via the DebugLineShape native LineList system.
//
// 与旧 RenderBoundBox（几何+材质行+LineQuad 路径）的对照：
//   · 包围盒不再是 Entity/Component，也不使用 Geometry/PrimitiveAsset/MaterialData；
//   · 全部包围盒作为 Box 形状注册进 DebugLineShapeManager，合并进单一 LineBuffer；
//   · 复用 VertexPaletteLines + linelist_128.mesh 原生 1px 线，单次 DrawMeshTasks 绘制；
//   · 颜色由调色板方案提供（Primary = GoldenYellow），世界矩阵在 CPU 烘焙进顶点。

#include<hgl/app/WorkManager.h>
#include<hgl/app/AppExit.h>
#include "../Shared/ExampleBoundedRun.h"
#include<hgl/scene/geo/GeometryBufferPool.h>
#include<hgl/log/Log.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/assets/GeometryPreset.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/mtl/MaterialRecipe.h>

#include<hgl/color/Color.h>
#include<hgl/math/geometry/AABB.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/String.h>

// ECS headers
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/support/line/DebugLineShapeManager.h>
#include<hgl/ecs/support/line/LineShapeTypes.h>
#if ULRE_ENABLE_PROFILING
#include<hgl/ecs/support/debug/ProfOverlaySystem.h>
#endif
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/render/vulkan/Format.h>
#include<hgl/util/hash/FNV1a.h>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<glm/gtx/quaternion.hpp>

#include<cmath>
#include<cstring>
#include<cstdlib>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;

using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    GeometryVertexFormat CreateGizmo3DGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::Normal,   VF_V3F},
        };
        return gvf;
    }
}

// 普通网格的材质数据行仍来自原数据块（Solid 网格着色）；包围盒颜色改由调色板方案提供。
constexpr const size_t COLOR_COUNT = 16;

namespace
{
    constexpr char MATERIAL_DATA_URI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/render_bound_box";
    constexpr uint32_t MATERIAL_DATA_ROW = 0;

    // 自检用期望清屏色（线性空间）
    constexpr float SELFCHECK_CLEAR_RGB[3] = { 0.2f, 0.2f, 0.2f };
    constexpr float SELFCHECK_CLEAR_TOLERANCE = 0.03f;
    constexpr float SELFCHECK_BBOX_TOLERANCE  = 0.10f;

    struct SelfCheckRGB
    {
        float r = 0.0f;
        float g = 0.0f;
        float b = 0.0f;
    };

    bool DecodeSelfCheckRGB(const VkFormat format, const uint8_t *px, SelfCheckRGB &out)
    {
        switch (format)
        {
            case VK_FORMAT_R8G8B8A8_UNORM:
            case VK_FORMAT_R8G8B8A8_SRGB:
                out = { float(px[0]) / 255.0f, float(px[1]) / 255.0f, float(px[2]) / 255.0f };
                return true;
            case VK_FORMAT_B8G8R8A8_UNORM:
            case VK_FORMAT_B8G8R8A8_SRGB:
                out = { float(px[2]) / 255.0f, float(px[1]) / 255.0f, float(px[0]) / 255.0f };
                return true;
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            {
                uint32_t v = 0;
                std::memcpy(&v, px, sizeof(v));
                out = { float(v & 1023u) / 1023.0f,
                        float((v >> 10) & 1023u) / 1023.0f,
                        float((v >> 20) & 1023u) / 1023.0f };
                return true;
            }
            case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            {
                uint32_t v = 0;
                std::memcpy(&v, px, sizeof(v));
                out = { float((v >> 20) & 1023u) / 1023.0f,
                        float((v >> 10) & 1023u) / 1023.0f,
                        float(v & 1023u) / 1023.0f };
                return true;
            }
            default:
                return false;
        }
    }

    bool IsSRGBSwapchainFormat(const VkFormat format)
    {
        return format == VK_FORMAT_R8G8B8A8_SRGB || format == VK_FORMAT_B8G8R8A8_SRGB;
    }

    float LinearToSRGBChannel(const float c)
    {
        if (c <= 0.0031308f)
            return c * 12.92f;
        return 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
    }

    void AdaptExpectedRGBToFormat(const VkFormat format, const float src[3], SelfCheckRGB &out)
    {
        if (IsSRGBSwapchainFormat(format))
            out = { LinearToSRGBChannel(src[0]), LinearToSRGBChannel(src[1]), LinearToSRGBChannel(src[2]) };
        else
            out = { src[0], src[1], src[2] };
    }

    float MaxRGBDelta(const SelfCheckRGB &a, const SelfCheckRGB &b)
    {
        const float dr = std::fabs(a.r - b.r);
        const float dg = std::fabs(a.g - b.g);
        const float db = std::fabs(a.b - b.b);
        return dr > dg ? (dr > db ? dr : db) : (dg > db ? dg : db);
    }

    math::Matrix4f ComposeTRS(const glm::vec3 &position, const glm::quat &rotation, const glm::vec3 &scale)
    {
        return glm::translate(math::Matrix4f(1.0f), position)
             * glm::mat4_cast(rotation)
             * glm::scale(math::Matrix4f(1.0f), scale);
    }
}

class RenderBoundBoxLineListApp:public WorkObject
{
private:

    struct MaterialData
    {
        scene::GlobalSSBOBinding material_data_ssbo_accessors[COLOR_COUNT]{};
    };

    struct MeshEntry
    {
        Geometry *geometry = nullptr;
        PrimitiveAsset asset;

        Entity *entity = nullptr;
        hgl::ecs::TransformAccessor transform;
        hgl::ecs::GeometryData *primitive_comp = nullptr;
        int color_index = 0;
        math::Matrix4f world_matrix = math::Matrix4f(1.0f);
    };

    ECSContext *ecs_context = nullptr;
    DebugLineShapeManager *line_shape_manager = nullptr;

    MaterialData solid;
    ::hgl::mtl::MaterialRecipe solid_recipe{};

    GeometryBufferPool *mesh_pool = nullptr;

    ulre_example::BoundedRun bounded_run_{"RBBL"};

    MeshEntry *floor_mesh = nullptr;           // floor
    hgl::ManagedArray<MeshEntry> render_mesh;
    hgl::ValueArray<LineShapeHandle> bbox_handles;

    Entity *camera_entity = nullptr;
    bool selfcheck = false;
    uint32_t selfcheck_frame = 0;
    uint32_t selfcheck_samples = 0;
    uint64_t selfcheck_first_hash = 0;

private:

    void CheckWireframe()
    {
        auto *target = ecs_context->Environment().GetRenderTarget();
        if (!line_shape_manager || line_shape_manager->GetShapeCount() != 12u || !line_shape_manager->IsDrawReady())
        {
            GLogError(u8"[RBBL] FAIL: line shape manager not ready (shapes=%u draw_ready=%d)",
                      line_shape_manager ? line_shape_manager->GetShapeCount() : 0u,
                      (line_shape_manager && line_shape_manager->IsDrawReady()) ? 1 : 0);
            hgl::app::RequestAppExit(1);
            return;
        }

        if (line_shape_manager->GetTotalLineCount() != 12u * 12u)
        {
            GLogError(u8"[RBBL] FAIL: expected 144 lines (12 boxes), got %u", line_shape_manager->GetTotalLineCount());
            hgl::app::RequestAppExit(1);
            return;
        }

        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info{};
        if (bbox_handles.IsEmpty() || !ReadbackColorTarget(target, pixels, 0, &info) || pixels.IsEmpty() || !info.valid
            || info.width == 0 || info.height == 0 || info.pixel_size < 3)
        {
            GLogError(u8"[RBBL] FAIL: wireframe frame readback unavailable");
            hgl::app::RequestAppExit(1);
            return;
        }

        // 新路径颜色来自 color_palette[LineColorScheme::Primary]=GoldenYellow，而不是材质数据行。
        const Color4f bbox_color = GetColor4f(COLOR::GoldenYellow, 1.0f);
        const float bbox_rgb[3] = { bbox_color.r, bbox_color.g, bbox_color.b };

        SelfCheckRGB expected_clear{};
        SelfCheckRGB expected_bbox{};
        AdaptExpectedRGBToFormat(info.format, SELFCHECK_CLEAR_RGB, expected_clear);
        AdaptExpectedRGBToFormat(info.format, bbox_rgb, expected_bbox);

        const uint8_t *base = pixels.GetData();
        uint64_t non_clear_pixels = 0;
        uint64_t bbox_pixels = 0;

        for (uint32_t y = 0; y < info.height; ++y)
        {
            const uint8_t *row = base + size_t(y) * size_t(info.row_pitch);
            for (uint32_t x = 0; x < info.width; ++x)
            {
                SelfCheckRGB rgb{};
                if (!DecodeSelfCheckRGB(info.format, row + size_t(x) * size_t(info.pixel_size), rgb))
                {
                    GLogError(u8"[RBBL] FAIL: unsupported readback format=%s", GetVulkanFormatName(info.format));
                    hgl::app::RequestAppExit(1);
                    return;
                }

                if (MaxRGBDelta(rgb, expected_clear) > SELFCHECK_CLEAR_TOLERANCE)
                    ++non_clear_pixels;
                if (MaxRGBDelta(rgb, expected_bbox) <= SELFCHECK_BBOX_TOLERANCE)
                    ++bbox_pixels;
            }
        }

        const uint64_t pixel_count = uint64_t(info.width) * uint64_t(info.height);
        if (bbox_pixels < 16ull || non_clear_pixels * 10000ull < pixel_count)
        {
            GLogError(u8"[RBBL] FAIL: wireframe pixels not found (non_clear=%llu bbox_color=%llu total=%llu format=%s)",
                      static_cast<unsigned long long>(non_clear_pixels),
                      static_cast<unsigned long long>(bbox_pixels),
                      static_cast<unsigned long long>(pixel_count),
                      GetVulkanFormatName(info.format));
            hgl::app::RequestAppExit(1);
            return;
        }

        hash::FNV1aHasher64 digest;
        digest.AppendBytes(pixels.GetData(), pixels.GetCount());
        const uint64_t frame_hash = digest.Result();

        GLogInfo(u8"[RBBL] FRAME sample=%u hash=%016llx non_clear=%llu bbox_color=%llu format=%s",
                 selfcheck_samples,
                 static_cast<unsigned long long>(frame_hash),
                 static_cast<unsigned long long>(non_clear_pixels),
                 static_cast<unsigned long long>(bbox_pixels),
                 GetVulkanFormatName(info.format));

        if (selfcheck_samples == 0)
        {
            selfcheck_first_hash = frame_hash;
        }
        else if (frame_hash != selfcheck_first_hash)
        {
            GLogError(u8"[RBBL] FAIL: frame hash unstable sample=%u hash=%016llx first=%016llx",
                      selfcheck_samples,
                      static_cast<unsigned long long>(frame_hash),
                      static_cast<unsigned long long>(selfcheck_first_hash));
            hgl::app::RequestAppExit(1);
            return;
        }

        if (++selfcheck_samples == 3u)
        {
            GLogInfo(u8"[RBBL] PASS: DebugLineShape native LineList wireframes are stable across three rendered frames (shapes=12 lines=144)");
            hgl::app::RequestAppExit(0);
        }
    }

    bool InitMaterialForDBS(MaterialData *md)
    {
        if (!md)
            return false;

        scene::GlobalSSBOBinding first{};
        if (!GetMaterialDataBinding(MATERIAL_DATA_URI, MATERIAL_DATA_ROW, first))
            return false;

        const uint32_t color_count = static_cast<uint32_t>(COLOR_COUNT);
        for (uint32_t i = 0; i < color_count; ++i)
            md->material_data_ssbo_accessors[i] = first.RowOffset(i);

        return true;
    }

    bool InitMaterialRecipes()
    {
        const ::hgl::mtl::MaterialRecipe *loaded_solid = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Debug/RenderBoundBox.Solid");
        if (!loaded_solid)
            return false;
        solid_recipe = *loaded_solid;
        return true;
    }

    bool InitSolidMDP()
    {
        if (!InitMaterialForDBS(&solid))
            return false;

        return (solid_recipe.material_ssbo_binding = solid.material_data_ssbo_accessors[0]).IsValid();
    }

    bool InitGeometryBufferPool()
    {
        auto *geometry_manager = GetManager<GeometryManager>();
        if (!geometry_manager)
            return false;

        mesh_pool = geometry_manager->CreateGeometryBufferPool(
            CreateGizmo3DGeometryVertexFormat());
        if (!mesh_pool)
            return false;
        if (!mesh_pool->Init(HGL_SIZE_1MB, HGL_SIZE_1MB, IndexType::U32))
            return false;
        return true;
    }

    MeshEntry *CreateMeshEntry(Geometry *geometry,const int color)
    {
        if(!geometry)
            return nullptr;

        PrimitiveAsset asset(geometry, &solid_recipe, PrimitiveType::Triangles);
        if (!asset.IsValid())
            return nullptr;

        MeshEntry *rm = render_mesh.Create();
        if (!rm)
            return nullptr;

        rm->geometry = geometry;
        rm->asset = asset;
        rm->color_index = color;
        return rm;
    }

    bool CreateGeometryMesh()
    {
        using namespace inline_geometry;

        GeometryCreater pc(mesh_pool);
        SharedCreaterScope scope(GetGeometryAssetRegistry(), &pc);

        static const char *geometry_uri[] =
        {
            "geo:builtin:plane_square",
            "geo:builtin:sphere_64",
            "geo:builtin:dome_64",
            "geo:builtin:cone",
            "geo:builtin:cylinder_big",
            "geo:builtin:torus_ring",
            "geo:builtin:hollow_cylinder_big",
            "geo:builtin:hex_sphere",
            "geo:builtin:capsule",
            "geo:builtin:tapered_capsule",
            "geo:builtin:cube_2x2x2",
            "geo:builtin:frustum",
        };

        static constexpr int geometry_count = int(sizeof(geometry_uri) / sizeof(geometry_uri[0]));

        for (int i = 0; i < geometry_count; ++i)
        {
            Geometry *geom = GetGeometry(geometry_uri[i]);
            if (!geom)
            {
                GLogError("[RenderBoundBoxLineList] CreateGeometry FAIL: %s", geometry_uri[i]);
                return false;
            }

            GLogInfo("[RenderBoundBoxLineList] CreateGeometry OK: %s geom=%p", geometry_uri[i], (void *)geom);

            MeshEntry *entry = CreateMeshEntry(geom, i);
            if (!entry)
                return false;

            if (i == 0)
                floor_mesh = entry;
        }

        return true;
    }

    bool InitECS()
    {
        ecs_context = GetECSContext();
        if(!ecs_context)
            return false;

        if(!CreateGeometryMesh())
            return false;

        if(!InitScene())
            return false;

        if(!InitBoundingBoxShapes())
            return false;

        return true;
    }

    bool InitScene()
    {
        if(!ecs_context)
            return false;

        if(!floor_mesh)
            return false;

        {
            floor_mesh->entity = ecs_context->CreateEntity<Entity>("Floor");
            floor_mesh->transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(floor_mesh->entity->GetEntityID(), Mobility::Static));
            floor_mesh->primitive_comp = floor_mesh->entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(floor_mesh->entity);
            hgl::ecs::MaterialData *material_data_comp = floor_mesh->entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(floor_mesh->entity);

            const glm::vec3 floor_pos(0.0f, 0.0f, 0.0f);
            const glm::quat floor_rot = glm::angleAxis(glm::radians(45.0f), glm::vec3(0.0f, 0.0f, 1.0f));
            const glm::vec3 floor_scale(1.0f, 1.0f, 1.0f);

            floor_mesh->transform.SetLocalPosition(floor_pos);
            floor_mesh->transform.SetLocalRotation(floor_rot);
            floor_mesh->transform.SetLocalScale(floor_scale);
            floor_mesh->transform.SetMobility(Mobility::Static);
            floor_mesh->world_matrix = ComposeTRS(floor_pos, floor_rot, floor_scale);

            floor_mesh->primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(floor_mesh->primitive_comp->GetOwnerID())->SetPrimitiveAsset(&floor_mesh->asset);
            hgl::ecs::MaterialData::MaterialDataAuthoringResource floor_struct{};
            floor_struct = solid.material_data_ssbo_accessors[floor_mesh->color_index];
            material_data_comp->SetDataResource(floor_struct);
        }

        const size_t total = static_cast<size_t>(render_mesh.GetCount());
        const size_t mesh_count = total > 1 ? (total - 1) : 1;
        size_t index = 0;

        for (int mesh_index = 0; mesh_index < render_mesh.GetCount(); ++mesh_index)
        {
            auto *rm = render_mesh[mesh_index];
            if(!rm || rm == floor_mesh)
                continue;

            const AnsiString mesh_name = AnsiString("Mesh_") + AnsiString::numberOf(static_cast<uint32>(index));
            rm->entity = ecs_context->CreateEntity<Entity>(mesh_name);
            rm->transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(rm->entity->GetEntityID(), Mobility::Static));
            rm->primitive_comp = rm->entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(rm->entity);
            hgl::ecs::MaterialData *material_data_comp = rm->entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(rm->entity);

            float angle = glm::radians(360.0f * static_cast<float>(index) / static_cast<float>(mesh_count));
            glm::quat rotation = glm::angleAxis(angle, glm::vec3(0.0f, 0.0f, 1.0f));
            glm::vec3 pos = glm::rotate(rotation, glm::vec3(6.5f, 0.0f, 0.0f));
            glm::vec3 scale(1.0f, 1.0f, 1.0f);

            rm->transform.SetLocalPosition(pos);
            rm->transform.SetLocalRotation(rotation);
            rm->transform.SetLocalScale(scale);
            rm->transform.SetMobility(Mobility::Static);
            rm->world_matrix = ComposeTRS(pos, rotation, scale);

            rm->primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(rm->primitive_comp->GetOwnerID())->SetPrimitiveAsset(&rm->asset);
            hgl::ecs::MaterialData::MaterialDataAuthoringResource mesh_struct{};
            mesh_struct = solid.material_data_ssbo_accessors[rm->color_index];
            material_data_comp->SetDataResource(mesh_struct);

            ++index;
        }

        return true;
    }

    bool InitBoundingBoxShapes()
    {
        if (!ecs_context)
            return false;

        line_shape_manager = GetDebugLineShapeManager(ecs_context);
        if (!line_shape_manager)
        {
            GLogError(u8"[RenderBoundBoxLineList] DebugLineShapeManager not registered");
            return false;
        }

        const LineColorScheme colors{}; // Primary = GoldenYellow（全局调色板）

        for (int i = 0; i < render_mesh.GetCount(); ++i)
        {
            auto *rm = render_mesh[i];
            if (!rm || !rm->entity || !rm->primitive_comp)
                continue;

            hgl::math::AABB local_aabb;
            if (!rm->primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()
                    ->GetOrCreateGeometryData(rm->primitive_comp->GetOwnerID())->GetLocalAABB(local_aabb))
                continue;

            const auto &center = local_aabb.GetCenter();
            const auto &size = local_aabb.GetLength();

            const LineShapeDesc box_desc = MakeBoxShapeDesc({size.x, size.y, size.z});
            const math::Matrix4f world = rm->world_matrix
                                       * math::TranslateMatrix(center.x, center.y, center.z);

            const LineShapeHandle handle = line_shape_manager->CreateShape(box_desc, colors, world);
            if (!handle.IsValid())
            {
                GLogError(u8"[RenderBoundBoxLineList] CreateShape(Box) failed at mesh %d", i);
                return false;
            }
            bbox_handles.Add(handle);
        }

        return bbox_handles.GetCount() == render_mesh.GetCount();
    }

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);

        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
        camera->distance = 12.0f;
        camera->yaw = 45.0f;
        camera->pitch = -20.0f;
        camera->is_main_camera = true;
        camera->matrix_dirty = true;

        camera->viewport_info = GetViewportInfo();

        return true;
    }

public:
    bool Init() override
    {
        selfcheck = getenv("RBBLL_SELFCHECK") != nullptr;
        SetClearColor(Color4f(0.2f,0.2f,0.2f,1.0f));
        if (!InitMaterialRecipes())
            return false;

        if (!InitSolidMDP())
            return false;

        if (!InitGeometryBufferPool())
            return false;

        if (!InitECS())
            return false;

        if (!InitCamera())
            return false;
#if ULRE_ENABLE_PROFILING
        if (selfcheck)
            if (auto overlay = ecs_context->GetSystem<ProfOverlaySystem>())
                overlay->Disable();
#endif

        return true;
    }

    const bool IsDestroy() const override
    {
        return bounded_run_.ShouldExit() || WorkObject::IsDestroy();
    }

    void Tick(double delta_time) override
    {
        bounded_run_.TickFrame();
        WorkObject::Tick(delta_time);
        if (!selfcheck)
            return;

        if (++selfcheck_frame >= 60u)
        {
            GLogError(u8"[RBBL] FAIL: wireframe self-check frame budget exhausted");
            hgl::app::RequestAppExit(1);
            return;
        }

        if (selfcheck_frame >= 8u)
        {
            auto *target = dynamic_cast<SwapchainRenderTarget *>(ecs_context->Environment().GetRenderTarget());
            if (!target)
            {
                GLogError(u8"[RBBL] FAIL: wireframe self-check requires a swapchain");
                hgl::app::RequestAppExit(1);
                return;
            }
            target->SetInFrameReadbackHook([this]() { CheckWireframe(); });
        }
    }
};

int os_main(int argc,os_char **argv)
{
    return RunFramework<RenderBoundBoxLineListApp>(OS_TEXT("Render Bounding Box (LineList)"),argc,argv,1280,720);
}

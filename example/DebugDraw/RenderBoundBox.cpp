// 该范例主要演示使用ECS架构绘制多个几何体，并渲染对应的包围盒
// This example demonstrates rendering multiple geometries with ECS and drawing their bounding boxes
//
// 本范例展示了：
// 1. 使用ECS架构创建多个实体
// 2. 使用TransformAccessor管理空间变换
// 3. 使用 GeometryData 管理渲染图元
// 4. 使用AABB生成包围盒实体
// 5. CameraSystem配置为ViewModel控制模式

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
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include<hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#if ULRE_ENABLE_PROFILING
#include<hgl/ecs/support/debug/ProfOverlaySystem.h>
#endif
#include<hgl/render/vulkan/VKShaderProgram.h>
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

    GeometryVertexFormat CreatePureColorGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
        };
        return gvf;
    }
}

// 颜色数值已搬到数据块文件；这里只保留行数（门禁测试会核对文件行数与它一致）
constexpr const size_t COLOR_COUNT = 16;
constexpr const uint32_t BOUND_BOX_COLOR_ROW = 5;
static_assert(BOUND_BOX_COLOR_ROW < COLOR_COUNT, "包围盒颜色行号必须落在材质数据块行数范围内");

namespace
{
    // 材质数据行的唯一来源：一个 URI + 行号，材质数值全部在块文件里
    constexpr char MATERIAL_DATA_URI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/render_bound_box";
    constexpr uint32_t MATERIAL_DATA_ROW = 0;

    // 自检用期望色（线性空间，与清屏色 / render_bound_box.material_data.toml 第 5 行一致）
    constexpr float SELFCHECK_CLEAR_RGB[3] = { 0.2f, 0.2f, 0.2f };
    constexpr float SELFCHECK_BBOX_RGB[3]  = { 1.0f, 0.88235295f, 0.20784314f };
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
}

class RenderBoundBoxApp:public WorkObject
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
    };

    struct BoundingBoxMesh
    {
        Entity *entity = nullptr;
        hgl::ecs::TransformAccessor transform;
        hgl::ecs::GeometryData *primitive_comp = nullptr;
    };

    ECSContext *  ecs_context      = nullptr;

    MaterialData solid;
    MaterialData wire;
    ::hgl::mtl::MaterialRecipe solid_recipe{};
    ::hgl::mtl::MaterialRecipe wire_recipe{};

    GeometryBufferPool *mesh_pool = nullptr;

    ulre_example::BoundedRun bounded_run_{"RBB"};

    MeshEntry *floor_mesh = nullptr;           // floor
    hgl::ManagedArray<MeshEntry> render_mesh;
    hgl::ValueArray<BoundingBoxMesh> bounding_boxes;

    Geometry *bbox_geometry = nullptr;
    PrimitiveAsset bbox_asset;

    Entity *camera_entity = nullptr;
    bool selfcheck = false;
    uint32_t selfcheck_frame = 0;
    uint32_t selfcheck_samples = 0;
    uint64_t selfcheck_first_hash = 0;

private:

    void CheckWireframe()
    {
        auto *target = ecs_context->Environment().GetRenderTarget();
        auto &pipelines = ecs_context->RenderData().GetMaterialRuntimePipelineTable();
        for (int i = 0; i < bounding_boxes.GetCount(); ++i)
        {
            const auto *box = &bounding_boxes[i];
            auto *program = pipelines.GetProgram(box->entity->GetEntityID(), target->GetRenderPass());
            if (!program || program->GetPrimitiveType() != PrimitiveType::Lines)
            {
                GLogError(u8"[RBB] FAIL: bounding-box program topology=%s, expected lines",
                          program ? GetPrimitiveTypeName(program->GetPrimitiveType()) : "missing");
                hgl::app::RequestAppExit(1);
                return;
            }
        }

        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info{};
        if (bounding_boxes.IsEmpty() || !ReadbackColorTarget(target, pixels, 0, &info) || pixels.IsEmpty() || !info.valid
            || info.width == 0 || info.height == 0 || info.pixel_size < 3)
        {
            GLogError(u8"[RBB] FAIL: wireframe frame readback unavailable");
            hgl::app::RequestAppExit(1);
            return;
        }

        SelfCheckRGB expected_clear{};
        SelfCheckRGB expected_bbox{};
        AdaptExpectedRGBToFormat(info.format, SELFCHECK_CLEAR_RGB, expected_clear);
        AdaptExpectedRGBToFormat(info.format, SELFCHECK_BBOX_RGB, expected_bbox);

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
                    GLogError(u8"[RBB] FAIL: unsupported readback format=%s", GetVulkanFormatName(info.format));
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
            GLogError(u8"[RBB] FAIL: wireframe pixels not found (non_clear=%llu bbox_color=%llu total=%llu format=%s)",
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

        GLogInfo(u8"[RBB] FRAME sample=%u hash=%016llx non_clear=%llu bbox_color=%llu format=%s",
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
            GLogError(u8"[RBB] FAIL: frame hash unstable sample=%u hash=%016llx first=%016llx",
                      selfcheck_samples,
                      static_cast<unsigned long long>(frame_hash),
                      static_cast<unsigned long long>(selfcheck_first_hash));
            hgl::app::RequestAppExit(1);
            return;
        }

        if (++selfcheck_samples == 3u)
        {
            GLogInfo(u8"[RBB] PASS: bounding-box programs use lines and wireframe pixels are stable across three rendered frames");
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

        // 同一数据块内的相邻行：基行 + 序号，不必逐行查 URI
        const uint32_t color_count = static_cast<uint32_t>(COLOR_COUNT);
        for (uint32_t i = 0; i < color_count; ++i)
            md->material_data_ssbo_accessors[i] = first.RowOffset(i);

        return true;
    }

    bool InitMaterialRecipes()
    {
        const ::hgl::mtl::MaterialRecipe *loaded_solid = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Debug/RenderBoundBox.Solid");
        const ::hgl::mtl::MaterialRecipe *loaded_wire = GetRecipe("rcp:pack(ShaderLibrary):asset/recipe/Examples/Debug/RenderBoundBox.Wire");
        if (!loaded_solid || !loaded_wire)
            return false;
        solid_recipe = *loaded_solid;
        wire_recipe = *loaded_wire;
        return true;
    }

    bool InitSolidMDP()
    {
        if (!InitMaterialForDBS(&solid))
            return false;

        return (solid_recipe.material_ssbo_binding = solid.material_data_ssbo_accessors[0]).IsValid();
    }

    bool InitWireMDP()
    {
        if (!InitMaterialForDBS(&wire))
            return false;

        return (wire_recipe.material_ssbo_binding = wire.material_data_ssbo_accessors[0]).IsValid();
    }

    bool InitGeometryBufferPool()
    {
        auto *geometry_manager = GetManager<GeometryManager>();
        if (!geometry_manager)
            return false;

        // 借用设备级共享顶点池：关闭时先清几何资产，再由 GeometryManager 释放池。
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

        // 共享顶点池：全部网格写进同一个 GeometryBufferPool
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
                GLogError("[RenderBoundBox] CreateGeometry FAIL: %s", geometry_uri[i]);
                return false;
            }

            GLogInfo("[RenderBoundBox] CreateGeometry OK: %s geom=%p", geometry_uri[i], (void *)geom);

            MeshEntry *entry = CreateMeshEntry(geom, i);
            if (!entry)
                return false;

            if (i == 0)
                floor_mesh = entry;
        }

        // Arrow is not part of the *.geo.toml shape schema yet -> disabled (same as RoundedBox below)
#if 0
        {
            auto geom = create_geometry("Arrow", [&](GeometryCreater *pc)
            {
                return CreateArrow(pc, &aci);
            });
            if (!geom)
                return false;

            if (!CreateMeshEntry(geom, 12))
                return false;
        }
#endif

        // 可以运行，但是生成的模型不对劲，有BUG
        // {
        //     RoundedBoxCreateInfo rbci;
        //     rbci.size = Vector3f(1.0f, 1.0f, 1.0f);
        //     rbci.edge_radius = 0.2f;
        //     rbci.edge_segments = 4;
        //     CreateMeshEntry(CreateRoundedBox(prim_creater,&rbci),&solid,13);
        // }

        // PipeElbow is not part of the *.geo.toml shape schema yet -> disabled
#if 0
        {
            auto geom = create_geometry("PipeElbow", [&](GeometryCreater *pc)
            {
                return CreatePipeElbow(pc, &peci);
            });
            if (!geom)
                return false;

            if (!CreateMeshEntry(geom, 14))
                return false;
        }
#endif
        return true;
    }

    bool CreateBoundingBoxMesh()
    {
        using namespace inline_geometry;

        // 线框盒：独立的纯色顶点布局（非标准几何格式）⇒ 走 format_override
        const GeometryVertexFormat bbox_format = CreatePureColorGeometryVertexFormat();
        bbox_geometry = GetGeometry("geo:builtin:bounding_box", &bbox_format);
        if (!bbox_geometry)
            return false;

        bbox_asset = PrimitiveAsset(bbox_geometry, &wire_recipe, PrimitiveType::Lines);
        return bbox_asset.IsValid();
    }

    bool InitECS()
    {
        ecs_context = GetECSContext();
        if(!ecs_context)
            return false;

        if(!CreateGeometryMesh())
            return false;

        if(!CreateBoundingBoxMesh())
            return false;

        if(!InitScene())
            return false;

        if(!InitBoundingBoxScene())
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

            floor_mesh->transform.SetLocalPosition(glm::vec3(0.0f, 0.0f, 0.0f));
            floor_mesh->transform.SetLocalRotation(glm::angleAxis(glm::radians(45.0f), glm::vec3(0.0f, 0.0f, 1.0f)));
            floor_mesh->transform.SetLocalScale(glm::vec3(1.0f, 1.0f, 1.0f));
            floor_mesh->transform.SetMobility(Mobility::Static);

            floor_mesh->primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(floor_mesh->primitive_comp->GetOwnerID())->SetPrimitiveAsset(&floor_mesh->asset);
            hgl::ecs::MaterialData::MaterialDataAuthoringResource floor_struct{};
            floor_struct =
                solid.material_data_ssbo_accessors[floor_mesh->color_index];
            material_data_comp->SetDataResource(floor_struct);
            // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删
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

            rm->transform.SetLocalPosition(pos);
            rm->transform.SetLocalRotation(rotation);
            rm->transform.SetLocalScale(glm::vec3(1.0f, 1.0f, 1.0f));
            rm->transform.SetMobility(Mobility::Static);

            rm->primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(rm->primitive_comp->GetOwnerID())->SetPrimitiveAsset(&rm->asset);
            hgl::ecs::MaterialData::MaterialDataAuthoringResource mesh_struct{};
            mesh_struct =
                solid.material_data_ssbo_accessors[rm->color_index];
            material_data_comp->SetDataResource(mesh_struct);
            // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删

            ++index;
        }

        return true;
    }

    bool InitBoundingBoxScene()
    {
        if(!bbox_asset.IsValid() || !bbox_geometry)
            return false;

        const auto &bbox_bounds = bbox_geometry->GetBoundingVolumes().aabb;
        const auto &unit_center = bbox_bounds.GetCenter();
        const auto &unit_size = bbox_bounds.GetLength();

        auto scale_component = [](const float target_size, const float unit_extent)
        {
            return (std::fabs(unit_extent) > 1e-6f) ? (target_size / unit_extent) : target_size;
        };

        for (int i = 0; i < render_mesh.GetCount(); ++i)
        {
            auto *rm = render_mesh[i];
            if(!rm || !rm->entity || !rm->primitive_comp)
                continue;

            hgl::math::AABB local_aabb;
            if(!rm->primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(rm->primitive_comp->GetOwnerID())->GetLocalAABB(local_aabb))
                continue;

            BoundingBoxMesh bbox{};

            const AnsiString bbox_name = AnsiString("BBox_") + AnsiString::numberOf(static_cast<uint32>(i));
            bbox.entity = ecs_context->CreateEntity<Entity>(bbox_name);
            bbox.transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(bbox.entity->GetEntityID(), Mobility::Static));
            bbox.primitive_comp = bbox.entity->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(bbox.entity);
            hgl::ecs::MaterialData *material_data_comp = bbox.entity->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(bbox.entity);

            bbox.transform.SetParent(ecs_context->Spatial().GetTransformID(rm->entity->GetEntityID()));

            const auto &center = local_aabb.GetCenter();
            const auto &size = local_aabb.GetLength();

            const glm::vec3 scale(scale_component(size.x, unit_size.x),
                                  scale_component(size.y, unit_size.y),
                                  scale_component(size.z, unit_size.z));
            const glm::vec3 local_position(center.x - unit_center.x * scale.x,
                                           center.y - unit_center.y * scale.y,
                                           center.z - unit_center.z * scale.z);

            bbox.transform.SetLocalPosition(local_position);
            bbox.transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
            bbox.transform.SetLocalScale(scale);
            bbox.transform.SetMobility(Mobility::Static);

            bbox.primitive_comp->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(bbox.primitive_comp->GetOwnerID())->SetPrimitiveAsset(&bbox_asset);
            hgl::ecs::MaterialData::MaterialDataAuthoringResource bbox_struct{};
            bbox_struct = wire.material_data_ssbo_accessors[BOUND_BOX_COLOR_ROW];
            material_data_comp->SetDataResource(bbox_struct);
            // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删

            bounding_boxes.Add(bbox);
        }

        return true;
    }

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        // 相机 = **世界级资源**：经世界访问器创建/取回（实体只是宿主），不直取组件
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
        selfcheck = getenv("RBB_SELFCHECK") != nullptr;
        SetClearColor(Color4f(0.2f,0.2f,0.2f,1.0f));
        if (!InitMaterialRecipes())
            return false;

        if(!InitSolidMDP())
            return false;

        if(!InitWireMDP())
            return false;

        if(!InitGeometryBufferPool())
            return false;

        if(!InitECS())
            return false;

        if(!InitCamera())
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
            GLogError(u8"[RBB] FAIL: wireframe self-check frame budget exhausted");
            hgl::app::RequestAppExit(1);
            return;
        }

        if (selfcheck_frame >= 8u)
        {
            auto *target = dynamic_cast<SwapchainRenderTarget *>(ecs_context->Environment().GetRenderTarget());
            if (!target)
            {
                GLogError(u8"[RBB] FAIL: wireframe self-check requires a swapchain");
                hgl::app::RequestAppExit(1);
                return;
            }
            // 帧内读回钩子走一次即清除（一次性）；每帧渲染前重挂以便连续采样 3 帧。
            target->SetInFrameReadbackHook([this]() { CheckWireframe(); });
        }
    }
};

int os_main(int argc,os_char **argv)
{
    return RunFramework<RenderBoundBoxApp>(OS_TEXT("Render Bounding Box"),argc,argv,1280,720);
}

// DynamicMeshShowcase —— 受管动态网格增删顶点/索引数量的示例。
//
// 示例在 CPU 上维护若干静态立方体，通过 DynamicMeshComponent 发布完整网格：
// 每增删一个立方体，顶点与索引数量随之变化；清空则合法撤销呈现。
// 自动循环与手动按键只改变这些数量，渲染、换版、退休和卸载由 ECS 管理。
// 红/绿/蓝探针仍是共享固定三角形，仅由变换驱动；R 键移除并重建探针实体。
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/TextComponent.h>
#include<hgl/ecs/components/DynamicMeshComponent.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/scene/render/DynamicMesh.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/mtl/MaterialRecipe.h>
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
#include<glm/gtc/quaternion.hpp>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::mtl;
using namespace hgl::ecs;
using namespace hgl::scene;

namespace
{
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

    DynamicMeshVertex MakeVertex(const float x, const float y, const float z,
                                 const float r, const float g, const float b)
    {
        DynamicMeshVertex v{};
        v.position[0] = x;
        v.position[1] = y;
        v.position[2] = z;
        v.color[0] = r;
        v.color[1] = g;
        v.color[2] = b;
        v.color[3] = 1.0f;
        return v;
    }
}

class DynamicMeshShowcaseApp final : public ulre_example::ExampleAppBase
{
    ECSContext *world = nullptr;
    FontSourceLease hud_font;
    TextComponent *hud = nullptr;

    static constexpr uint32_t kProbeCount = 3u;
    static constexpr float kProbeY = -0.10f;
    static constexpr char kProbeRecipeURI[] =
        "rcp:pack(ShaderLibrary):asset/recipe/Examples/Geometry/DynamicMeshShowcase.Probe";
    static constexpr char kProbeMaterialDataURI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/dynamic_mesh_showcase";

    PrimitiveHandle probe_asset_handle{};
    GlobalSSBOBinding probe_material_bindings[kProbeCount]{};
    EntityID probe_entity_ids[kProbeCount]{};
    TransformAccessor probe_transforms[kProbeCount]{};

    EntityID dynamic_entity_id{};
    DynamicMeshComponent *dynamic_mesh = nullptr;
    uint32_t cube_count = 0u;
    uint32_t probe_serial = 1u;

    static constexpr uint32_t kMaxCubes = 6u;
    double elapsed = 0.0;
    double auto_timer = 0.0;

    bool paused = false;
    bool auto_resize = true;
    bool auto_growing = true;

    bool prev_space = false;
    bool prev_a = false;
    bool prev_left = false;
    bool prev_right = false;
    bool prev_r = false;

    U16String last_hud;

    static void AppendCube(ValueArray<DynamicMeshVertex> &vertices,
                           ValueArray<uint32_t> &indices,
                           const uint32_t cube_index)
    {
        const float h = 0.42f;
        const float cx = -4.0f + static_cast<float>(cube_index) * 1.6f;
        const float cy = 0.0f;
        const float cz = 0.8f;

        const float faces[6][4][3] = {
            { { -h, -h, -h }, {  h, -h, -h }, {  h, -h,  h }, { -h, -h,  h } },
            { {  h,  h, -h }, { -h,  h, -h }, { -h,  h,  h }, {  h,  h,  h } },
            { { -h,  h, -h }, { -h, -h, -h }, { -h, -h,  h }, { -h,  h,  h } },
            { {  h, -h, -h }, {  h,  h, -h }, {  h,  h,  h }, {  h, -h,  h } },
            { { -h, -h,  h }, {  h, -h,  h }, {  h,  h,  h }, { -h,  h,  h } },
            { {  h, -h, -h }, { -h, -h, -h }, { -h,  h, -h }, {  h,  h, -h } },
        };
        const float colors[6][3] = {
            { 0.25f, 0.85f, 1.00f },
            { 0.15f, 0.35f, 0.75f },
            { 0.30f, 0.80f, 0.50f },
            { 1.00f, 0.65f, 0.25f },
            { 1.00f, 0.90f, 0.35f },
            { 0.55f, 0.35f, 0.80f },
        };

        for (uint32_t face = 0u; face < 6u; ++face)
        {
            const uint32_t base = static_cast<uint32_t>(vertices.GetCount());
            for (uint32_t corner = 0u; corner < 4u; ++corner)
            {
                vertices.Add(MakeVertex(cx + faces[face][corner][0],
                                        cy + faces[face][corner][1],
                                        cz + faces[face][corner][2],
                                        colors[face][0], colors[face][1], colors[face][2]));
            }
            indices.Add(base);
            indices.Add(base + 1u);
            indices.Add(base + 2u);
            indices.Add(base);
            indices.Add(base + 2u);
            indices.Add(base + 3u);
        }
    }

    bool SetCubeCount(const uint32_t count)
    {
        if (!dynamic_mesh || count > kMaxCubes)
            return false;

        DynamicMeshStatus status = DynamicMeshStatus::Ok;
        if (count == 0u)
        {
            status = dynamic_mesh->Clear();
        }
        else
        {
            ValueArray<DynamicMeshVertex> vertices;
            ValueArray<uint32_t> indices;
            for (uint32_t i = 0u; i < count; ++i)
                AppendCube(vertices, indices, i);

            status = dynamic_mesh->Set(vertices.GetData(),
                                       static_cast<uint32_t>(vertices.GetCount()),
                                       indices.GetData(),
                                       static_cast<uint32_t>(indices.GetCount()));
        }

        if (status != DynamicMeshStatus::Ok)
        {
            GLogError(u8"[DMS] 动态网格提交失败 status=%s cubes=%u",
                      GetDynamicMeshStatusName(status), count);
            return false;
        }

        cube_count = count;
        GLogInfo(u8"[DMS] cubes=%u verts=%u idx=%u rev=%llu",
                 cube_count,
                 dynamic_mesh->data.GetVertexCount(),
                 dynamic_mesh->data.GetIndexCount(),
                 static_cast<unsigned long long>(dynamic_mesh->requested_revision));
        return true;
    }

    bool PrepareProbeAsset()
    {
        auto *device = GetDevice();
        auto *buffer_manager = GetManager<BufferManager>();
        auto *geometry_registry = GetGeometryAssetRegistry();
        auto *graphics = GetGraphicsContext();
        auto *primitive_registry = graphics ? graphics->GetPrimitiveAssetRegistry() : nullptr;
        const MaterialRecipe *recipe = GetRecipe(kProbeRecipeURI);
        if (!device || !buffer_manager || !geometry_registry || !primitive_registry || !recipe)
            return false;

        static constexpr float positions[3][3] = {
            {  1.0f, 0.0f,  0.0f },
            { -0.5f, 0.0f,  0.8660254f },
            { -0.5f, 0.0f, -0.8660254f }
        };
        static constexpr uint32_t indices[3] = { 0u, 1u, 2u };
        const GeometryVertexFormat format = {
            { VertexSemantic::Position, VF_V3F }
        };

        GeometryCreater creater(device, format, buffer_manager);
        if (!creater.Init("ProbeTriangle", 3u, 3u)
         || !creater.WriteVertexAttribBuffer(VAN::Position, VF_V3F, positions)
         || !creater.WriteIBO(indices))
            return false;

        Geometry *geometry = creater.CreateWithAABB(
            math::Vector3f(-0.5f, 0.0f, -0.8660254f),
            math::Vector3f(1.0f, 0.0f, 0.8660254f));
        geometry = geometry ? geometry_registry->AdoptRuntimeGeometry(
            geometry, U8String(u8"runtime:DynamicMeshShowcase.ProbeTriangle"), "[DMS]") : nullptr;
        auto *global_ssbo = graphics->GetGlobalSSBOBufferRegistry();
        if (!geometry || !global_ssbo || !geometry->EnsureMeshDrawParams(global_ssbo, device))
            return false;

        PrimitiveAsset asset(geometry, recipe, PrimitiveType::Triangles);
        probe_asset_handle = primitive_registry->RegisterRuntimeAsset(
            asset, U8String(u8"runtime:DynamicMeshShowcase.ProbeTriangle"));
        return probe_asset_handle.IsValid();
    }

    bool PrepareProbeMaterials()
    {
        if (!GetMaterialDataBinding(kProbeMaterialDataURI, 0u, probe_material_bindings[0])
         || !probe_material_bindings[0].IsValid())
            return false;

        for (uint32_t i = 1u; i < kProbeCount; ++i)
            probe_material_bindings[i] = probe_material_bindings[0].RowOffset(i);

        return true;
    }

    void UpdateProbeTransforms()
    {
        const float phase = static_cast<float>(elapsed);
        const float center_x = -3.65f + 0.45f * std::cos(phase * 1.1f);
        const float center_z = 2.45f + 0.35f * std::sin(phase * 1.1f);
        const glm::quat rotation = glm::angleAxis(-phase * 2.2f, glm::vec3(0.0f, 1.0f, 0.0f));

        for (uint32_t i = 0u; i < kProbeCount; ++i)
        {
            if (!probe_transforms[i].IsValid())
                continue;

            const float orbit = phase * 1.6f + static_cast<float>(i) * 2.0943951f;
            const float cx = center_x + 0.62f * std::cos(orbit);
            const float cz = center_z + 0.50f * std::sin(orbit);
            const float size = 0.32f + 0.06f * std::sin(phase * 2.5f + static_cast<float>(i));

            probe_transforms[i].SetLocalTRS(glm::vec3(cx, kProbeY, cz),
                                            rotation,
                                            glm::vec3(size));
        }
    }

    bool CreateProbeEntities()
    {
        if (!world || !probe_asset_handle.IsValid())
            return false;

        for (uint32_t i = 0u; i < kProbeCount; ++i)
        {
            Entity *entity = world->CreateEntity<Entity>("OrbitProbe");
            if (!entity)
                return false;

            probe_entity_ids[i] = entity->GetEntityID();
            probe_transforms[i] = world->Spatial().GetTransform(
                world->Spatial().CreateTransform(probe_entity_ids[i], Mobility::Movable));
            if (!probe_transforms[i].IsValid())
                return false;

            hgl::ecs::GeometryData *visual = world->GetOrCreateGeometryData(probe_entity_ids[i]);
            hgl::ecs::MaterialData *material = world->RenderData().GetOrCreateMaterialData(probe_entity_ids[i]);
            if (!visual || !material)
                return false;

            visual->SetPrimitiveAssetHandle(probe_asset_handle);

            hgl::ecs::MaterialData::MaterialDataAuthoringResource resource{};
            resource = probe_material_bindings[i];
            if (!material->SetDataResource(resource))
                return false;
        }

        UpdateProbeTransforms();
        return true;
    }

    void RecreateProbe()
    {
        if (!world)
            return;

        for (uint32_t i = 0u; i < kProbeCount; ++i)
        {
            if (probe_entity_ids[i].IsValid())
                world->DestroyEntity(probe_entity_ids[i]);
            probe_entity_ids[i] = EntityID();
            probe_transforms[i] = TransformAccessor();
        }

        if (!CreateProbeEntities())
        {
            GLogError(u8"[DMS] 重建探针实体失败 serial=%u", probe_serial + 1u);
            return;
        }

        ++probe_serial;
        GLogInfo(u8"[DMS] 探针实体移除并重建 serial=%u entities=%u source=shared",
                 probe_serial, kProbeCount);
    }

    void HandleInput()
    {
        auto input_holder = world ? world->GetSystem<InputSystem>() : decltype(world->GetSystem<InputSystem>())();
        InputSystem *input = input_holder.get();
        if (!input)
            return;

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::Space), prev_space))
        {
            paused = !paused;
            GLogInfo(u8"[DMS] paused=%d", paused ? 1 : 0);
        }

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::A), prev_a))
        {
            auto_resize = !auto_resize;
            GLogInfo(u8"[DMS] auto_resize=%d", auto_resize ? 1 : 0);
        }

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::LeftBracket), prev_left))
        {
            if (cube_count > 0u)
                SetCubeCount(cube_count - 1u);
        }

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::RightBracket), prev_right))
        {
            if (cube_count < kMaxCubes)
                SetCubeCount(cube_count + 1u);
        }

        if (KeyPressed(input->IsKeyDown(io::KeyboardButton::R), prev_r))
            RecreateProbe();
    }

    void UpdateHud()
    {
        if (!hud || !world)
            return;

        const DomainMountStatus mesh = world->QueryDomainMount(
            dynamic_entity_id, ComponentType::DynamicMesh);

        U16String text = U16_TEXT("== DynamicMeshShowcase ==\n");
        text += U16_TEXT("[Space] ");
        text += paused ? U16_TEXT("继续") : U16_TEXT("暂停");
        text += U16_TEXT("   [A] 自动增删: ");
        text += auto_resize ? U16_TEXT("ON") : U16_TEXT("OFF");
        text += U16_TEXT("   [[] 移除Cube  []] 添加Cube   [R] 重建探针实体\n");
        text += U16_TEXT("dynamic cubes=");
        text += U16String::numberOf(cube_count);
        text += U16_TEXT("/");
        text += U16String::numberOf(kMaxCubes);
        text += U16_TEXT("   verts=");
        text += U16String::numberOf(mesh.vertex_count);
        text += U16_TEXT("   idx=");
        text += U16String::numberOf(mesh.index_count);
        text += U16_TEXT("   rev=");
        text += U16String::numberOf(mesh.requested_revision);
        text += U16_TEXT("/");
        text += U16String::numberOf(mesh.published_revision);
        text += U16_TEXT("   drawable=");
        text += U16String::numberOf(mesh.drawable ? 1u : 0u);

        text += U16_TEXT("\nprobe serial=");
        text += U16String::numberOf(probe_serial);
        text += U16_TEXT(" entities=");
        text += U16String::numberOf(kProbeCount);
        text += U16_TEXT(" source=shared-triangle");

        if (text != last_hud)
        {
            last_hud = text;
            hud->SetText(text);
        }
    }

public:
    DynamicMeshShowcaseApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "DMS";
        cfg.selfcheck_frame = 20u;
        cfg.dump_frame = 20u;
        SetupExampleConfig(cfg);
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.025f, 0.035f, 0.065f, 1.0f));

        world = GetECSContext();
        if (!world || !world->EnsureCameraSystem())
        {
            GLogError(u8"[DMS] ECS 世界或相机系统不可用");
            return false;
        }

        Entity *camera_entity = world->CreateEntity<Entity>("DynamicMeshCamera");
        CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        if (!camera)
        {
            GLogError(u8"[DMS] 相机创建失败");
            return false;
        }

        camera->control_mode = CameraControlMode::Free;
        camera->custom_matrices = true;
        camera->position = math::Vector3f(0.0f, -13.0f, 4.2f);
        camera->forward = math::Vector3f(0.0f, 0.95f, -0.25f);
        camera->right = math::Vector3f(1.0f, 0.0f, 0.0f);
        camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->custom_view = math::LookAtMatrix(camera->position,
                                                  math::Vector3f(0.0f, 0.0f, 0.8f),
                                                  camera->world_up);
        camera->custom_projection = math::PerspectiveMatrixReversedZ(55.0f,
                                                                      1600.0f / 900.0f,
                                                                      0.1f, 100.0f);
        camera->is_main_camera = true;
        camera->viewport_info = GetViewportInfo();
        camera->matrix_dirty = true;

        hud_font = CreateFontSource(OS_TEXT("微软雅黑"), 20);
        if (!hud_font)
        {
            GLogError(u8"[DMS] 测试字体「微软雅黑」不可用");
            return false;
        }

        Entity *hud_entity = world->CreateEntity();
        hud = hud_entity ? hud_entity->AddComponent<TextComponent>() : nullptr;
        if (!hud)
            return false;

        layout::CharStyle hud_style{};
        hud_style.text_color = PackColor(205, 225, 245);
        hud->SetFontSource(hud_font.Get());
        hud->SetStartPosition({ 40, 30 });
        hud->SetCharStyle(hud_style);
        hud->SetText(U16_TEXT("== DynamicMeshShowcase =="));

        Entity *dynamic_entity = world->CreateEntity<Entity>("DynamicMeshCubes");
        dynamic_entity_id = dynamic_entity ? dynamic_entity->GetEntityID() : EntityID();
        dynamic_mesh = dynamic_entity
            ? dynamic_entity->AddComponent<DynamicMeshComponent>() : nullptr;
        if (!dynamic_mesh || !SetCubeCount(1u))
        {
            GLogError(u8"[DMS] 动态网格组件创建失败");
            return false;
        }

        if (!PrepareProbeAsset() || !PrepareProbeMaterials() || !CreateProbeEntities())
        {
            GLogError(u8"[DMS] 探针初始化失败");
            return false;
        }

        UpdateHud();
        return true;
    }

    void OnPreTick(double delta_time) override
    {
        HandleInput();

        if (!paused)
        {
            elapsed += delta_time;

            if (auto_resize)
            {
                auto_timer += delta_time;
                if (auto_timer >= 0.8)
                {
                    auto_timer = 0.0;
                    if (auto_growing)
                    {
                        if (cube_count < kMaxCubes && SetCubeCount(cube_count + 1u)
                            && cube_count >= kMaxCubes)
                            auto_growing = false;
                    }
                    else
                    {
                        if (cube_count > 0u)
                            SetCubeCount(cube_count - 1u);
                        if (cube_count == 0u)
                            auto_growing = true;
                    }
                }
            }

            UpdateProbeTransforms();
        }

        UpdateHud();
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<DynamicMeshShowcaseApp>(
        OS_TEXT("DynamicMeshShowcase"), argc, argv, 1600, 900);
}

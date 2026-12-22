#include <hgl/world/assembly/SimpleScene.h>

#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/support/spatial/WorldSpatialState.h>
#include <hgl/ecs/support/render/WorldRenderData.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/components/CameraComponent.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/log/Log.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/String.h>
#include <hgl/utf.h>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <cstring>

namespace hgl::world
{
    struct SimpleScene::Impl
    {
        ecs::ECSContext *world = nullptr;
        scene::GraphicsContext *graphics = nullptr;
        hgl::ManagedArray<mtl::MaterialRecipe> recipes;
        hgl::ManagedArray<scene::PrimitiveAsset> assets;
    };

    namespace
    {
        render::VertexSemantic ToSemantic(const SimpleVertexSemantic semantic)
        {
            switch (semantic)
            {
            case SimpleVertexSemantic::Position: return render::VertexSemantic::Position;
            case SimpleVertexSemantic::Normal:   return render::VertexSemantic::Normal;
            case SimpleVertexSemantic::TexCoord: return render::VertexSemantic::TexCoord;
            case SimpleVertexSemantic::Color:    return render::VertexSemantic::Color;
            default:                             return render::VertexSemantic::Unknown;
            }
        }

        VkFormat ToFormat(const SimpleVertexFormat format)
        {
            switch (format)
            {
            case SimpleVertexFormat::Vec2Int16: return VF_V2I16;
            case SimpleVertexFormat::Vec3Float: return VF_V3F;
            case SimpleVertexFormat::Vec4Float: return VF_V4F;
            default:                            return VK_FORMAT_UNDEFINED;
            }
        }

        bool BuildFormat(const SimplePrimitiveDesc &desc, scene::GeometryVertexFormat &out_format)
        {
            if (!desc.attributes || desc.attribute_count == 0)
                return false;

            for (uint32_t i = 0; i < desc.attribute_count; ++i)
            {
                const auto &attr = desc.attributes[i];
                const auto semantic = ToSemantic(attr.semantic);
                const auto format = ToFormat(attr.format);
                if (semantic == render::VertexSemantic::Unknown || format == VK_FORMAT_UNDEFINED)
                    return false;
                out_format.Add(semantic, format);
            }
            return true;
        }

        ecs::CameraControlMode ToCameraMode(const SimpleCameraControlMode mode)
        {
            switch (mode)
            {
            case SimpleCameraControlMode::FirstPerson: return ecs::CameraControlMode::FirstPerson;
            case SimpleCameraControlMode::ViewModel:   return ecs::CameraControlMode::ViewModel;
            case SimpleCameraControlMode::LookAt:      return ecs::CameraControlMode::LookAt;
            case SimpleCameraControlMode::Free:        return ecs::CameraControlMode::Free;
            default:                                   return ecs::CameraControlMode::ViewModel;
            }
        }
    }

    SimpleScene::SimpleScene()
    {
        impl_ = new Impl();
    }

    SimpleScene::~SimpleScene() = default;

    bool SimpleScene::Initialize(ecs::ECSContext *world, scene::GraphicsContext *graphics)
    {
        if (!world || !graphics)
            return false;
        impl_->world = world;
        impl_->graphics = graphics;
        return true;
    }

    bool SimpleScene::GetViewportExtent(uint32_t &width, uint32_t &height)
    {
        if (!impl_ || !impl_->world)
            return false;
        auto *target = impl_->world->Environment().GetRenderTarget();
        if (!target)
            return false;
        const VkExtent2D &extent = target->GetExtent();
        width = extent.width;
        height = extent.height;
        return width != 0 && height != 0;
    }

    bool SimpleScene::AddPrimitive(const SimplePrimitiveDesc &desc)
    {
        if (!impl_->world || !impl_->graphics || !desc.name || !desc.material_recipe_uri)
            return false;

        scene::GeometryVertexFormat vertex_format;
        if (!BuildFormat(desc, vertex_format))
            return false;

        auto *registry = impl_->graphics->GetGeometryAssetRegistry();
        if (!registry)
            return false;

        scene::Geometry *geometry = nullptr;
        if (desc.geometry_uri && desc.geometry_uri[0] != '\0')
        {
            const scene::GeometryAsset *geometry_asset =
                registry->GetOrLoadURI(ToOSString(desc.geometry_uri), &vertex_format);
            geometry = geometry_asset ? geometry_asset->GetGeometry() : nullptr;
        }
        else
        {
            if (desc.vertex_count == 0)
                return false;
            auto *device = impl_->graphics->GetDevice();
            auto *buffer_manager = impl_->graphics->GetBufferManager();
            if (!device || !buffer_manager)
                return false;

            scene::GeometryCreater creater(device, vertex_format, buffer_manager);
            if (!creater.Init(desc.name, desc.vertex_count))
                return false;
            for (uint32_t i = 0; i < desc.attribute_count; ++i)
            {
                const auto &attr = desc.attributes[i];
                if (!attr.data || !creater.WriteVertexAttribBuffer(ToSemantic(attr.semantic),
                                                                   ToFormat(attr.format), attr.data))
                    return false;
            }
            geometry = creater.Create();
            if (!geometry)
                return false;
            geometry = registry->AdoptRuntimeGeometry(
                geometry,
                U8String(u8"runtime:") + ToU8String(AnsiString(desc.name)),
                "[SimpleScene]");
        }
        if (!geometry)
            return false;

        const mtl::MaterialRecipe *loaded_recipe =
            impl_->graphics->FindOrLoadMaterialRecipe(desc.material_recipe_uri);
        if (!loaded_recipe)
            return false;

        auto *entity = impl_->world->CreateEntity<ecs::Entity>(desc.name);
        if (!entity)
            return false;

        auto transform_id = impl_->world->Spatial().CreateTransform(entity->GetEntityID(), ecs::Mobility::Static);
        auto transform = impl_->world->Spatial().GetTransform(transform_id);
        transform.SetLocalPosition(glm::vec3(desc.position[0], desc.position[1], desc.position[2]));
        transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
        transform.SetLocalScale(glm::vec3(desc.scale[0], desc.scale[1], desc.scale[2]));
        transform.SetMobility(ecs::Mobility::Static);

        mtl::MaterialRecipe *recipe_copy = impl_->recipes.Create(*loaded_recipe);
        scene::PrimitiveAsset *asset = impl_->assets.Create(geometry, recipe_copy, render::PrimitiveType::Triangles);
        if (!recipe_copy || !asset)
            return false;

        auto *geometry_data = impl_->world->GetOrCreateGeometryData(entity);
        if (!geometry_data)
            return false;
        geometry_data->SetPrimitiveAsset(asset);

        if (desc.material_data_uri && desc.material_data_uri[0] != '\0')
        {
            auto *blocks = impl_->graphics->GetMaterialDataBlockRegistry();
            auto *global_ssbo = impl_->graphics->GetGlobalSSBOBufferRegistry();
            scene::GlobalSSBOBinding binding{};
            if (!blocks || !global_ssbo ||
                !blocks->GetRowBinding(global_ssbo, ToOSString(desc.material_data_uri),
                                       desc.material_data_row, binding))
                return false;
            auto *material_data = impl_->world->RenderData().GetOrCreateMaterialData(entity);
            if (!material_data || !material_data->SetDataResource(binding))
                return false;
        }
        return true;
    }

    bool SimpleScene::AddCamera(const SimpleCameraDesc &desc)
    {
        if (!impl_->world || !desc.name)
            return false;
        if (!impl_->world->EnsureCameraSystem())
            return false;
        auto *camera_entity = impl_->world->CreateEntity<ecs::Entity>(desc.name);
        if (!camera_entity)
            return false;
        auto *camera = impl_->world->GetOrCreateCamera(camera_entity);
        if (!camera)
            return false;

        camera->control_mode = ToCameraMode(desc.mode);
        camera->target = math::Vector3f(desc.target[0], desc.target[1], desc.target[2]);
        camera->distance = desc.distance;
        camera->yaw = desc.yaw;
        camera->pitch = desc.pitch;
        camera->is_main_camera = desc.is_main_camera;
        camera->matrix_dirty = true;
        camera->viewport_info = desc.viewport_info;
        return true;
    }
}

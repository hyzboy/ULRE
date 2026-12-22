#include <hgl/world/assembly/LevelLoader.h>
#include <hgl/color/Color4f.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/ecs/core/entity/EntityHandle.h>
#include <hgl/ecs/support/assembly/StaticMeshModelInstance.h>
#include <hgl/scene/assets/LevelSpec.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/render/vulkan/VkFwd.h>
#include <hgl/scene/vulkan/assets/LevelAssetRegistry.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include <hgl/scene/mesh/LoadStaticMesh.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/pipeline/RenderableBuilder.h>
#include <hgl/scene/vulkan/assets/GeometryPreset.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/ssbo/MaterialDataRows.h>
#include <hgl/filesystem/Path.h>
#include <hgl/ecs/components/CameraComponent.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/log/Log.h>
#include <hgl/type/StrChar.h>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/constants.hpp>

#include <cstring>

#include<hgl/mtl/MtlIncludes.h>

DEFINE_LOGGER_MODULE(LevelLoader)
USE_MODULE_LOGGER(LevelLoader)

namespace hgl::world
{
    namespace ssbo = ::hgl::scene::ssbo;

    namespace
    {
        struct RuntimeMaterial
        {
            AnsiString name;
            scene::GlobalSSBODataAccessor accessor;
            ManagedArray<scene::LevelTextureSpec> textures;
        };

        struct RuntimeNode
        {
            AnsiString name;
            ecs::EntityID entity_id = ecs::EntityID::Invalid();

            /// 本节点**自建**的几何（`presets:` 节点，由 `GeometryAssetRegistry` 托管）：
            /// 归本实例所有，`Release()` 里逐条归还。
            scene::Geometry *geometry = nullptr;

            /**
             * `geo:` 节点引用的几何资产**身份**（rh4-level-refs）。
             *
             * 这里此前存的是 `const GeometryAsset*` —— 资产表按 URI 持有并可能在
             * 关卡存续期间被清表/重建，裸指针既不能自证有效也无从核对。关卡实例
             * 跨帧存活，因此只记身份：需要资产时当次 `BorrowGeometry(handle)` 解析，
             * 解析不到即 fail-closed（装配阶段失败、运行期跳过该节点）。
             *
             * 与 `primitive` 里的几何身份同源（`PrimitiveAsset` 自己也算了一份），
             * 这里的是「本节点引用了哪份资产」的直接记录，供退休核对与诊断使用。
             */
            hgl::GeometryHandle geometry_handle;

            ::hgl::mtl::MaterialRecipe recipe;
            scene::GlobalSSBOBinding material_binding;
            scene::PrimitiveVariant variant;
            scene::PrimitiveAsset primitive;
            /// `model = "xxx.model"` 节点：实例化后的模型句柄（自带资产副本）
            ecs::StaticMeshModelInstance model_instance;

            /// c45b：释放进度（幂等重试用）。失败项保留为未完成，不得整体丢弃。
            bool entity_released = false;
            bool geometry_released = false;
        };

        OSString ResolveLevelPath(const OSString &level_filename,
                                  const OSString &reference)
        {
            if (reference.IsEmpty())
                return reference;

            const os_char *path = reference.c_str();
            if (path[0] == os_char('/')
                || path[0] == os_char('\\')
                || (reference.Length() >= 2 && path[1] == os_char(':')))
                return hgl::filesystem::NormalizeFilename(reference);

            // 包裹 URI（`pack(<name>):<target>`，或带 cubefile: 等方案前缀）不是磁盘
            // 相对路径：绝不与 level 目录拼接，原文交给按挂载索引解析的取流层。
            if (reference.StartsWithIgnoreCase(OS_TEXT("pack("))
                || reference.StartsWithIgnoreCase(OS_TEXT("cubefile:pack(")))
                return reference;

            if (level_filename.IsEmpty())
                return hgl::filesystem::NormalizeFilename(reference);

            hgl::filesystem::Path resolved =
                hgl::filesystem::Path(level_filename).GetParent();
            resolved /= reference;
            resolved.Normalize();
            return resolved.ToOSString();
        }

        bool HasPrefix(const AnsiString &value, const char *prefix)
        {
            const char *text = value.c_str();
            return text && std::strncmp(text, prefix, std::strlen(prefix)) == 0;
        }

        struct NodeTRS
        {
            glm::vec3 position{0.0f, 0.0f, 0.0f};
            glm::quat rotation{1.0f, 0.0f, 0.0f, 0.0f};
            glm::vec3 scale{1.0f, 1.0f, 1.0f};
            ecs::Mobility mobility = ecs::Mobility::Static;
        };

        NodeTRS MakeNodeTRS(const scene::LevelNodeSpec &node_spec)
        {
            NodeTRS trs;
            trs.mobility = hgl::stricmp(node_spec.mobility.c_str(), "static") == 0
                ? ecs::Mobility::Static
                : ecs::Mobility::Movable;
            if (node_spec.transform.rotation_angle_deg != 0.0f)
            {
                const math::Vector3f &axis = node_spec.transform.rotation_axis;
                const glm::vec3 normalized_axis = glm::normalize(glm::vec3(axis.x, axis.y, axis.z));
                trs.rotation = glm::angleAxis(glm::radians(node_spec.transform.rotation_angle_deg),
                                              normalized_axis);
            }
            trs.position = glm::vec3(node_spec.transform.position.x,
                                     node_spec.transform.position.y,
                                     node_spec.transform.position.z);
            trs.scale = glm::vec3(node_spec.transform.scale.x,
                                  node_spec.transform.scale.y,
                                  node_spec.transform.scale.z);
            return trs;
        }

        bool CreateMaterial(const scene::LevelMaterialSpec &spec,
                            scene::GlobalSSBOBufferRegistry *registry,
                            RuntimeMaterial *runtime)
        {
            if (!registry || !runtime)
                return false;

            runtime->name = spec.name;
            switch (spec.type)
            {
            case scene::LevelMaterialType::PBRSurface:
            {
                runtime->accessor = registry->GetAccessor<ssbo::PBRSurfaceRow>();
                ssbo::PBRSurfaceRow row{};
                row.base_color = spec.base_color;
                row.metallic = spec.metallic;
                row.roughness = spec.roughness;
                row.normal_scale = spec.normal_scale;
                row.fresnel = spec.fresnel;
                if (!runtime->accessor || !runtime->accessor.Write(row))
                    return false;
                break;
            }
            case scene::LevelMaterialType::EmissiveSurface:
            {
                runtime->accessor = registry->GetAccessor<ssbo::EmissiveSurfaceRow>();
                ssbo::EmissiveSurfaceRow row{};
                row.color = spec.color;
                if (!runtime->accessor || !runtime->accessor.Write(row))
                    return false;
                break;
            }
            case scene::LevelMaterialType::TransmissionSurface:
            {
                runtime->accessor = registry->GetAccessor<ssbo::TransmissionSurfaceRow>();
                ssbo::TransmissionSurfaceRow row{};
                row.trans_color = spec.trans_color.packUnorm4x8();
                if (!runtime->accessor || !runtime->accessor.Write(row))
                    return false;
                break;
            }
            case scene::LevelMaterialType::PBRAdvancedSurface:
            {
                runtime->accessor = registry->GetAccessor<ssbo::PBRAdvancedSurfaceRow>();
                ssbo::PBRAdvancedSurfaceRow row{};
                row.base_color = spec.base_color;
                row.metallic = spec.metallic;
                row.roughness = spec.roughness;
                row.normal_scale = spec.normal_scale;
                row.fresnel = spec.fresnel;
                row.clearcoat = spec.clearcoat;
                row.clearcoat_roughness = spec.clearcoat_roughness;
                row.sheen_roughness = spec.sheen_roughness;
                row.anisotropy = spec.anisotropy;
                row.sheen_color = spec.sheen_color.packUnorm4x8();
                row.subsurface_power = spec.subsurface_power;
                row.thickness = spec.thickness;
                if (!runtime->accessor || !runtime->accessor.Write(row))
                    return false;
                break;
            }
            default:
                return false;
            }

            for (int i = 0; i < spec.textures.GetCount(); ++i)
            {
                scene::LevelTextureSpec *texture = runtime->textures.Create();
                if (!texture)
                    return false;
                texture->name = spec.textures[i]->name;
                texture->uri = spec.textures[i]->uri;
                texture->required = spec.textures[i]->required;
            }

            return true;
        }


    }

    struct LevelInstance::Impl
    {
        ecs::ECSContext *world = nullptr;
        scene::GeometryAssetRegistry *geometry_registry = nullptr;
        ecs::EntityID camera_entity_id = ecs::EntityID::Invalid();
        Color4f previous_clear_color{0.0f, 0.0f, 0.0f, 1.0f};
        bool clear_color_changed = false;
        ManagedArray<RuntimeMaterial> materials;
        ManagedArray<RuntimeNode> nodes;

        const RuntimeMaterial *FindMaterial(const AnsiString &name) const
        {
            for (int i = 0; i < materials.GetCount(); ++i)
            {
                const RuntimeMaterial *material = materials[i];
                if (material && material->name == name)
                    return material;
            }
            return nullptr;
        }

        RuntimeNode *FindNode(const AnsiString &name)
        {
            for (int i = 0; i < nodes.GetCount(); ++i)
            {
                RuntimeNode *node = nodes[i];
                if (node && node->name == name)
                    return node;
            }
            return nullptr;
        }
    };

    LevelInstance::LevelInstance() : impl_(new Impl())
    {
    }

    bool LevelInstance::IsInstantiated() const
    {
        const Impl *state = static_cast<const Impl *>(impl_);
        return state && state->world != nullptr;
    }

    ecs::EntityID LevelInstance::GetCameraEntityID() const
    {
        const Impl *state = static_cast<const Impl *>(impl_);
        return state ? state->camera_entity_id : ecs::EntityID::Invalid();
    }

    int LevelInstance::GetMaterialCount() const
    {
        const Impl *state = static_cast<const Impl *>(impl_);
        return state ? state->materials.GetCount() : 0;
    }

    int LevelInstance::GetNodeCount() const
    {
        const Impl *state = static_cast<const Impl *>(impl_);
        return state ? state->nodes.GetCount() : 0;
    }

    const AnsiString *LevelInstance::GetNodeName(const int index) const
    {
        const Impl *state = static_cast<const Impl *>(impl_);
        if (!state || index < 0 || index >= state->nodes.GetCount())
            return nullptr;
        const RuntimeNode *node = state->nodes[index];
        return node ? &node->name : nullptr;
    }

    ecs::EntityID LevelInstance::GetNodeEntityID(const int index) const
    {
        const Impl *state = static_cast<const Impl *>(impl_);
        if (!state || index < 0 || index >= state->nodes.GetCount())
            return ecs::EntityID::Invalid();
        const RuntimeNode *node = state->nodes[index];
        return node ? node->entity_id : ecs::EntityID::Invalid();
    }

    const scene::PrimitiveAsset *LevelInstance::GetNodePrimitive(const int index) const
    {
        const Impl *state = static_cast<const Impl *>(impl_);
        if (!state || index < 0 || index >= state->nodes.GetCount())
            return nullptr;
        const RuntimeNode *node = state->nodes[index];
        return node ? &node->primitive : nullptr;
    }

    const ::hgl::mtl::MaterialRecipe *LevelInstance::GetNodeRecipe(const int index) const
    {
        const Impl *state = static_cast<const Impl *>(impl_);
        if (!state || index < 0 || index >= state->nodes.GetCount())
            return nullptr;
        const RuntimeNode *node = state->nodes[index];
        return node ? &node->recipe : nullptr;
    }

    LevelInstance::~LevelInstance()
    {
        if (!Release())
            MLogError(LevelLoader, "LevelInstance 析构时仍有未完成的释放责任（保留明细由关闭路径按残留处置）");
    }

    bool LevelInstance::Release()
    {
        Impl *state = impl_;
        if (!state)
            return true;

        bool complete = true;

        for (int i = 0; i < state->nodes.GetCount(); ++i)
        {
            RuntimeNode *node = state->nodes[i];

            if (!node)
                continue;

            if (node->model_instance.IsInstantiated())
            {
                // 模板退休失败 ⇒ 保活该节点（几何也不得提前放），下轮只重试未完成项。
                if (!node->model_instance.Release())
                {
                    complete = false;
                    continue;
                }

                node->entity_released = true;
            }
            else if (!node->entity_released && node->entity_id.IsValid() && state->world)
            {
                state->world->DestroyEntity(node->entity_id);
                node->entity_released = true;
            }

            if (!node->geometry_released && node->geometry && state->geometry_registry)
            {
                state->geometry_registry->RetireRuntimeGeometry(node->geometry,"LevelInstance::Release");
                node->geometry = nullptr;
                node->geometry_released = true;
            }
        }

        // 有未完成项 ⇒ 不得清空 `nodes`：那等于把「还没释放的责任」连同凭据一起丢掉。
        if (!complete)
            return false;

        state->nodes.Clear();
        state->materials.Clear();
        if (state->world && state->camera_entity_id.IsValid())
            state->world->DestroyEntity(state->camera_entity_id);
        state->camera_entity_id = ecs::EntityID::Invalid();
        if (state->clear_color_changed && state->world)
            if (auto *render_target = state->world->Environment().GetRenderTarget())
                render_target->SetClearColor(state->previous_clear_color);
        state->clear_color_changed = false;
        state->world = nullptr;
        state->geometry_registry = nullptr;
        return true;
    }

    bool LevelLoader::Instantiate(const scene::LevelSpec &spec,
                                  ecs::ECSContext *world,
                                  scene::GeometryCreater *creater,
                                  LevelInstance &out_instance,
                                  const OSString &level_filename)
    {
        if (!world || !creater || out_instance.IsInstantiated()
            || spec.schema != 1 || spec.name.IsEmpty())
        {
            MLogError(LevelLoader, "Instantiate: invalid arguments, occupied instance, or unsupported schema");
            return false;
        }

        auto &state = *out_instance.impl_;

        scene::GraphicsContext *gc = world->Environment().GetGraphicsContext();
        if (!gc)
        {
            MLogError(LevelLoader, "Instantiate: ECS world has no GraphicsContext");
            return false;
        }

        scene::GeometryAssetRegistry *geometry_registry = gc->GetGeometryAssetRegistry();
        scene::GlobalSSBOBufferRegistry *ssbo_registry = gc->GetGlobalSSBOBufferRegistry();
        if (!geometry_registry || !ssbo_registry)
        {
            MLogError(LevelLoader, "Instantiate: geometry or SSBO registry is unavailable");
            return false;
        }

        state.world = world;
        state.geometry_registry = geometry_registry;

        // geometry / model 节点共用的材质绑定：把 [materials] 的 SSBO 行与纹理写进
        // runtime->recipe。node.material 为空时直接成功并保持 out_bound=false。
        auto bind_material = [&](const scene::LevelNodeSpec &node_spec,
                                 RuntimeNode *runtime,
                                 bool &out_bound) -> bool
        {
            out_bound = false;
            if (node_spec.material.IsEmpty())
                return true;

            const RuntimeMaterial *material =
                state.FindMaterial(node_spec.material);
            if (!material)
            {
                MLogError(LevelLoader, "Instantiate: node references an unknown scene material");
                return false;
            }

            if (!material->accessor.GetGlobalSSBOBinding().IsValid())
            {
                MLogError(LevelLoader, "Instantiate: scene material has no valid SSBO row");
                return false;
            }

            runtime->material_binding =
                material->accessor.GetGlobalSSBOBinding();

            scene::TextureManager *texture_manager = gc->GetTextureManager();
            for (int texture_index = 0;
                 texture_index < material->textures.GetCount();
                 ++texture_index)
            {
                const scene::LevelTextureSpec &texture = *material->textures[texture_index];
                OSString texture_uri = texture.uri;
                if (texture_uri.StartsWithIgnoreCase(OS_TEXT("tex:")))
                    texture_uri = OSString(texture_uri.c_str() + 4);
                texture_uri = ResolveLevelPath(level_filename, texture_uri);
                const TextureHandle handle =
                    texture_manager
                        ? texture_manager->CreateTextureAsset(texture_uri, true)
                        : TextureHandle();
                // 配方只落库资源身份；句柄由 TextureManager 按 resource_id 持有。
                const scene::TextureAsset *asset =
                    (texture_manager && handle.IsValid())
                        ? texture_manager->ResolveTextureAsset(handle)
                        : nullptr;
                const U8String resource_id = asset ? asset->GetResourceId() : U8String();
                if (resource_id.IsEmpty()
                    || !runtime->recipe.AddTexture(
                        texture.name.c_str(),
                        std::string(reinterpret_cast<const char *>(resource_id.c_str()),
                                    static_cast<size_t>(resource_id.Length())),
                        texture.required,
                        0,
                        asset->GetAutoMipmaps()))
                {
                    MLogError(LevelLoader, "Instantiate: scene texture could not be added to recipe");
                    return false;
                }
            }

            out_bound = true;
            return true;
        };

        for (int i = 0; i < spec.materials.GetCount(); ++i)
        {
            auto *runtime = state.materials.Create();
            if (!runtime || !CreateMaterial(*spec.materials[i], ssbo_registry, runtime))
            {
                MLogError(LevelLoader, "Instantiate: failed to allocate scene material row");
                out_instance.Release();
                return false;
            }
        }

        for (int i = 0; i < spec.nodes.GetCount(); ++i)
        {
            const scene::LevelNodeSpec &node_spec = *spec.nodes[i];
            const bool uses_preset = HasPrefix(node_spec.geometry, "presets:");
            const bool uses_geometry_asset = HasPrefix(node_spec.geometry, "geo:");
            const bool uses_primitive_asset = HasPrefix(node_spec.geometry, "primitive:");
            const bool uses_model = !node_spec.model.IsEmpty();

            /// `geo:` 节点解析出的几何资产：**只在本次装配内借用**。
            /// 跨帧只记身份（`RuntimeNode::geometry_handle`），不记这个指针 ——
            /// 资产表清表/重建后裸指针既不能自证有效也无从核对（rh4-level-refs）。
            scene::GeometryAsset *node_geometry_asset = nullptr;

            const ::hgl::mtl::MaterialRecipe *recipe = nullptr;
            if (!uses_primitive_asset)
                recipe = gc->FindOrLoadMaterialRecipe(node_spec.recipe.c_str());
            if (!uses_primitive_asset && !recipe)
            {
                MLogError(LevelLoader, "Instantiate: material recipe could not be resolved");
                out_instance.Release();
                return false;
            }

            auto *runtime = state.nodes.Create();
            if (!runtime)
            {
                MLogError(LevelLoader, "Instantiate: failed to allocate runtime node");
                out_instance.Release();
                return false;
            }

            runtime->name = node_spec.name;
            if (recipe)
                runtime->recipe = *recipe;

            if (uses_model)
            {
                bool material_bound = false;
                if (!bind_material(node_spec, runtime, material_bound))
                {
                    out_instance.Release();
                    return false;
                }

                const NodeTRS trs = MakeNodeTRS(node_spec);
                const OSString pack_path = ResolveLevelPath(
                    level_filename, ToOSString(node_spec.model));
                const OSString base_dir =
                    hgl::filesystem::Path(pack_path).GetParent().ToOSString();

                std::vector<scene::PrimitiveAsset> model_assets;
                std::vector<scene::StaticMeshNode> model_nodes;
                std::vector<int32_t>        model_roots;
                if (!scene::LoadModelAsPrimitiveAssets(
                        gc->GetDevice(), geometry_registry,
                        scene::GetStandardGeometryVertexFormat(), &runtime->recipe,
                        pack_path, base_dir, model_assets, model_nodes, model_roots))
                {
                    MLogError(LevelLoader, "Instantiate: .model pack could not be loaded");
                    out_instance.Release();
                    return false;
                }

                ecs::StaticMeshModelInstance::Options options;
                options.mobility = trs.mobility;
                if (material_bound)
                {
                    options.material_rows = &runtime->material_binding;
                    options.material_row_count = 1;
                }
                if (!runtime->model_instance.Instantiate(
                        world, model_assets, model_nodes, model_roots, options))
                {
                    MLogError(LevelLoader, "Instantiate: model instance could not be created");
                    out_instance.Release();
                    return false;
                }

                runtime->entity_id = runtime->model_instance.GetRootEntity();
                ecs::TransformAccessor model_transform =
                    world->Spatial().GetTransform(runtime->model_instance.GetRootTransform());
                if (!runtime->entity_id.IsValid() || !model_transform.IsValid())
                {
                    MLogError(LevelLoader, "Instantiate: model root transform is unavailable");
                    out_instance.Release();
                    return false;
                }
                model_transform.SetLocalTRS(trs.position, trs.rotation, trs.scale);
                model_transform.SetMobility(trs.mobility);
                world->Spatial().SetEntityVisible(runtime->entity_id, node_spec.visible);
                continue;
            }

            if (uses_preset)
            {
                runtime->geometry =
                    scene::CreateGeometryPreset(creater, node_spec.geometry.c_str() + 8);
                if (!runtime->geometry)
                {
                    MLogError(LevelLoader, "Instantiate: geometry preset could not be created");
                    out_instance.Release();
                    return false;
                }

                runtime->geometry = geometry_registry->AdoptUniqueRuntimeGeometry(
                    runtime->geometry,"LevelLoader::Instantiate");
                if (!runtime->geometry)
                {
                    MLogError(LevelLoader, "Instantiate: geometry registry rejected generated geometry");
                    out_instance.Release();
                    return false;
                }
            }
            else if (uses_geometry_asset)
            {
                scene::GeometryAssetRegistry *registry = gc->GetGeometryAssetRegistry();
                const OSString asset_path = ResolveLevelPath(
                    level_filename,
                    ToOSString(AnsiString(node_spec.geometry.c_str() + 4)));
                node_geometry_asset =
                    registry ? registry->GetOrLoad(asset_path) : nullptr;
                if (!node_geometry_asset)
                {
                    MLogError(LevelLoader, "Instantiate: geometry asset could not be loaded");
                    out_instance.Release();
                    return false;
                }

                // 当场折成身份：装配产物里要留的是「哪份几何资产」，不是它的地址。
                // 表已清空/重建后这个身份必然解析失败 ⇒ 消费方 fail-closed；
                // 拿不到身份说明这份资产没走身份登记，记警告但保留旧行为（装配本身仍成功）。
                runtime->geometry_handle = registry->HandleOf(node_geometry_asset);
                if (!runtime->geometry_handle.IsValid())
                {
                    MLogWarning(LevelLoader,
                                "Instantiate: geometry asset has no registry identity; retirement checks will be unavailable");
                }
            }
            ecs::RenderableBuilder builder(world, node_spec.name.c_str());
            const NodeTRS trs = MakeNodeTRS(node_spec);
            builder.WithTransform(
                trs.position, trs.rotation, trs.scale, trs.mobility);

            bool material_bound = false;
            if (!bind_material(node_spec, runtime, material_bound))
            {
                out_instance.Release();
                return false;
            }
            if (material_bound)
                builder.WithMaterialDataResource(runtime->material_binding);

            if (uses_primitive_asset)
            {
                scene::PrimitiveAssetRegistry *registry = gc->GetPrimitiveAssetRegistry();
                const OSString asset_path = ResolveLevelPath(
                    level_filename,
                    ToOSString(AnsiString(node_spec.geometry.c_str() + 10)));
                const scene::PrimitiveAsset *primitive =
                    registry ? registry->GetOrLoad(asset_path) : nullptr;
                if (!primitive)
                {
                    MLogError(LevelLoader, "Instantiate: primitive asset could not be instantiated");
                    out_instance.Release();
                    return false;
                }

                const hgl::PrimitiveHandle primitive_handle = registry->HandleOf(primitive);
                if (!primitive_handle.IsValid())
                {
                    MLogError(LevelLoader, "Instantiate: primitive asset has no registry handle");
                    out_instance.Release();
                    return false;
                }
                builder.WithPrimitiveAssetHandle(primitive_handle);
                ecs::Entity *entity = builder.Build();
                if (!entity)
                {
                    MLogError(LevelLoader, "Instantiate: ECS primitive asset construction failed");
                    out_instance.Release();
                    return false;
                }

                runtime->entity_id = entity->GetEntityID();
                world->Spatial().SetEntityVisible(runtime->entity_id, node_spec.visible);
            }
            else
            {
                runtime->variant.material_recipe = &runtime->recipe;
                if (node_geometry_asset)
                    runtime->primitive = scene::PrimitiveAsset(
                        node_geometry_asset->GetGeometry(),
                        node_geometry_asset,
                        &runtime->variant,
                        1);
                else
                    runtime->primitive = scene::PrimitiveAsset(
                        runtime->geometry, &runtime->recipe);
                builder.WithPrimitiveAsset(&runtime->primitive);

                ecs::Entity *entity = builder.Build();
                if (!entity)
                {
                    MLogError(LevelLoader, "Instantiate: ECS renderable construction failed");
                    out_instance.Release();
                    return false;
                }

                runtime->entity_id = entity->GetEntityID();
                world->Spatial().SetEntityVisible(runtime->entity_id, node_spec.visible);
                continue;
            }
        }

        for (int i = 0; i < spec.nodes.GetCount(); ++i)
        {
            const scene::LevelNodeSpec &node_spec = *spec.nodes[i];
            if (node_spec.parent.IsEmpty())
                continue;

            RuntimeNode *child = state.FindNode(node_spec.name);
            RuntimeNode *parent = state.FindNode(node_spec.parent);
            if (!child || !parent)
            {
                MLogError(LevelLoader, "Instantiate: parent relationship could not be resolved");
                out_instance.Release();
                return false;
            }

            ecs::TransformAccessor child_transform =
                world->Spatial().GetTransformByEntity(child->entity_id);
            ecs::TransformAccessor parent_transform =
                world->Spatial().GetTransformByEntity(parent->entity_id);
            if (!child_transform.IsValid() || !parent_transform.IsValid())
            {
                MLogError(LevelLoader, "Instantiate: parent transform is unavailable");
                out_instance.Release();
                return false;
            }
            child_transform.SetParent(parent_transform.GetID());
        }

        if (spec.camera.enabled)
        {
            if (!world->EnsureCameraSystem())
            {
                MLogError(LevelLoader, "Instantiate: camera system is unavailable");
                out_instance.Release();
                return false;
            }

            ecs::Entity *camera_entity =
                world->CreateEntity<ecs::Entity>("LevelCamera");
            if (!camera_entity)
            {
                MLogError(LevelLoader, "Instantiate: camera entity creation failed");
                out_instance.Release();
                return false;
            }
            state.camera_entity_id = camera_entity->GetEntityID();

            ecs::CameraComponent *camera =
                world->GetOrCreateCamera(camera_entity, "LevelCamera");
            if (!camera)
            {
                MLogError(LevelLoader, "Instantiate: camera component creation failed");
                out_instance.Release();
                return false;
            }

            switch (spec.camera.mode)
            {
            case scene::LevelCameraMode::ViewModel:
                camera->control_mode = ecs::CameraControlMode::ViewModel;
                break;
            case scene::LevelCameraMode::Free:
                camera->control_mode = ecs::CameraControlMode::Free;
                break;
            case scene::LevelCameraMode::LookAt:
                camera->control_mode = ecs::CameraControlMode::LookAt;
                break;
            case scene::LevelCameraMode::FirstPerson:
                camera->control_mode = ecs::CameraControlMode::FirstPerson;
                break;
            default:
                MLogError(LevelLoader, "Instantiate: unsupported camera mode");
                out_instance.Release();
                return false;
            }

            camera->position = spec.camera.position;
            camera->target = spec.camera.target;
            camera->distance = spec.camera.distance;
            camera->yaw = spec.camera.yaw;
            camera->pitch = spec.camera.pitch;
            camera->fov = spec.camera.fov_deg;
            camera->near_plane = spec.camera.near_plane;
            camera->far_plane = spec.camera.far_plane;
            camera->is_main_camera = spec.camera.main;
            camera->matrix_dirty = true;
        }

        if (spec.clear_color.enabled)
        {
            auto *render_target = world->Environment().GetRenderTarget();
            if (!render_target)
            {
                MLogError(LevelLoader, "Instantiate: clear color requires a render target");
                out_instance.Release();
                return false;
            }
            state.previous_clear_color = render_target->GetClearColor();
            render_target->SetClearColor(spec.clear_color.value);
            state.clear_color_changed = true;
        }

        return true;
    }

    bool LevelLoader::Instantiate(const scene::LevelAsset &asset,
                                  ecs::ECSContext *world,
                                  scene::GeometryCreater *creater,
                                  LevelInstance &out_instance)
    {
        return Instantiate(asset.GetSpec(), world, creater, out_instance, asset.GetFilename());
    }

    bool LevelLoader::Instantiate(const LevelHandle handle,
                                  scene::LevelAssetRegistry *registry,
                                  ecs::ECSContext *world,
                                  scene::GeometryCreater *creater,
                                  LevelInstance &out_instance)
    {
        if (!registry || !handle.IsValid())
            return false;

        // 只在实例化期间借用定义：结束后自动归还；期间定义不会被卸载/释放。
        auto borrow = registry->BorrowLevel(handle);

        if (!borrow)
        {
            MLogError(LevelLoader, "Instantiate: level definition identity is stale");
            return false;
        }

        return Instantiate(*borrow.Get(), world, creater, out_instance);
    }
}

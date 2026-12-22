#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/world/WorldIncludes.h>

#include <hgl/ecs/core/entity/EntityHandle.h>
#include <hgl/render/vulkan/VkFwd.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/assets/LevelSpec.h>
#include <hgl/ecs/support/assembly/StaticMeshModelInstance.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/type/ManagedArray.h>

namespace hgl::scene
{
    class Geometry;
    class GeometryCreater;
    class GeometryAssetRegistry;
    class LevelAsset;
    class LevelAssetRegistry;
}

namespace hgl
{
    namespace ecs
    {
        class ECSContext;
    }


    namespace world
    {
        using ::hgl::scene::Geometry;
        using ::hgl::scene::GeometryAssetRegistry;
        using ::hgl::scene::GeometryCreater;
        using ::hgl::scene::LevelAsset;
        using ::hgl::scene::LevelAssetRegistry;

        class LevelInstance
        {
        public:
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

        private:
            ecs::ECSContext *world = nullptr;
            scene::GeometryAssetRegistry *geometry_registry = nullptr;
            ecs::EntityID camera_entity_id = ecs::EntityID::Invalid();
            Color4f previous_clear_color{0.0f, 0.0f, 0.0f, 1.0f};
            bool clear_color_changed = false;
            ManagedArray<RuntimeMaterial> materials;
            ManagedArray<RuntimeNode> nodes;

            friend class LevelLoader;

        public:
            LevelInstance() = default;
            ~LevelInstance();

            LevelInstance(const LevelInstance &) = delete;
            LevelInstance &operator=(const LevelInstance &) = delete;

            bool IsInstantiated() const { return world != nullptr; }

            /**
             * 幂等释放（c45b）：逐节点记录进度，失败项保留到下轮重试。
             *
             * @return true = 全部责任已结清（`nodes` 已清空、`world` 已解绑）；
             *         false = 仍有节点未释放（通常是模板退休被挡），对象必须继续存活
             *                 以便重试；此时**不得**丢弃 `nodes`。
             */
            bool Release();
            /// 关卡相机实体（`spec.camera.enabled` 为假时是 `EntityID::Invalid()`）；
            /// 取相机组件本身仍走世界级入口 `ECSContext::GetCameraByEntity`
            ecs::EntityID GetCameraEntityID() const { return camera_entity_id; }
            int GetMaterialCount() const { return materials.GetCount(); }
            const RuntimeMaterial *GetMaterial(int index) const
            {
                return index >= 0 && index < materials.GetCount() ? materials[index] : nullptr;
            }
            RuntimeNode *GetNode(int index)
            {
                return index >= 0 && index < nodes.GetCount() ? nodes[index] : nullptr;
            }
            int GetNodeCount() const { return nodes.GetCount(); }
        };

        class LevelLoader
        {
        public:
            static bool Instantiate(const scene::LevelAsset &asset,
                                    ecs::ECSContext *world,
                                    scene::GeometryCreater *creater,
                                    LevelInstance &out_instance);

            /**
             * 身份版实例化（c51）：只在实例化期间借用定义，结束后自动归还；
             * 定义表已清空/换代时旧句柄确定解析失败（fail-closed）。
             */
            static bool Instantiate(const LevelHandle handle,
                                    scene::LevelAssetRegistry *registry,
                                    ecs::ECSContext *world,
                                    scene::GeometryCreater *creater,
                                    LevelInstance &out_instance);

            static bool Instantiate(const scene::LevelSpec &spec,
                                    ecs::ECSContext *world,
                                    scene::GeometryCreater *creater,
                                    LevelInstance &out_instance,
                                    const OSString &level_filename = {});
        };
    }
}

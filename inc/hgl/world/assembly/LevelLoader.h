#pragma once

#include <hgl/ecs/core/entity/EntityHandle.h>
#include <hgl/graph/asset/PrimitiveAsset.h>
#include <hgl/graph/asset/GeometryAsset.h>
#include <hgl/graph/asset/LevelSpec.h>
#include <hgl/ecs/support/assembly/StaticMeshModelInstance.h>
#include <hgl/graph/module/GlobalSSBOBufferRegistry.h>
#include <hgl/type/ManagedArray.h>

namespace hgl
{
    namespace ecs
    {
        class ECSContext;
    }

    namespace graph
    {
        class GeometryCreater;
        class GeometryManager;
        class Geometry;
        class LevelAsset;

        class LevelInstance
        {
        public:
            struct RuntimeMaterial
            {
                AnsiString name;
                GlobalSSBODataAccessor accessor;
                ManagedArray<LevelTextureSpec> textures;
            };

            struct RuntimeNode
            {
                AnsiString name;
                ecs::EntityID entity_id = ecs::EntityID::Invalid();

                /// 本节点**自建**的几何（`presets:` 节点，由 `GeometryManager` 托管）：
                /// 归本实例所有，`Release()` 里逐条归还。
                Geometry *geometry = nullptr;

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

                mtl::MaterialRecipe recipe;
                PrimitiveVariant variant;
                PrimitiveAsset primitive;
                /// `model = "xxx.model"` 节点：实例化后的模型句柄（自带资产副本）
                ecs::StaticMeshModelInstance model_instance;
            };

        private:
            ecs::ECSContext *world = nullptr;
            GeometryManager *geometry_manager = nullptr;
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
            void Release();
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
            static bool Instantiate(const LevelAsset &asset,
                                    ecs::ECSContext *world,
                                    GeometryCreater *creater,
                                    LevelInstance &out_instance);

            static bool Instantiate(const LevelSpec &spec,
                                    ecs::ECSContext *world,
                                    GeometryCreater *creater,
                                    LevelInstance &out_instance,
                                    const OSString &level_filename = {});
        };
    }
}

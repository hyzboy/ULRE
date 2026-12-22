#pragma once

#include <hgl/core/ResourceHandle.h>
#include <hgl/ecs/core/entity/EntityHandle.h>
#include <hgl/type/Smart.h>
#include <hgl/type/String.h>

namespace hgl::mtl
{
    struct MaterialRecipe;
}

namespace hgl::scene
{
    class Geometry;
    class GeometryCreater;
    class GeometryAssetRegistry;
    class LevelAsset;
    class LevelAssetRegistry;
    struct LevelSpec;
    class PrimitiveAsset;
}

namespace hgl::ecs
{
    class ECSContext;
}

namespace hgl
{
    namespace world
    {
        using ::hgl::scene::Geometry;
        using ::hgl::scene::GeometryAssetRegistry;
        using ::hgl::scene::GeometryCreater;
        using ::hgl::scene::LevelAsset;
        using ::hgl::scene::LevelAssetRegistry;

        class LevelInstance
        {
        private:
            struct Impl;

            friend class LevelLoader;

            AutoDelete<Impl> impl_;

        public:
            LevelInstance();
            ~LevelInstance();

            LevelInstance(const LevelInstance &) = delete;
            LevelInstance &operator=(const LevelInstance &) = delete;

            bool IsInstantiated() const;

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
            ecs::EntityID GetCameraEntityID() const;
            int GetMaterialCount() const;

            int GetNodeCount() const;
            /// 借用节点字段；索引越界返回 nullptr，数据归本实例所有并在 `Release` 后失效。
            const AnsiString *GetNodeName(int index) const;
            ecs::EntityID GetNodeEntityID(int index) const;
            const scene::PrimitiveAsset *GetNodePrimitive(int index) const;
            const ::hgl::mtl::MaterialRecipe *GetNodeRecipe(int index) const;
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

#include<hgl/scene/vulkan/assets/GeometryAssetObject.h>
#include<hgl/asset/generated/GeometryMeta.gen.h>
#include<hgl/log/Log.h>
#include<hgl/utf.h>

namespace hgl::scene
{
    namespace
    {
        /// 加载器要访问注册器，但 `AssetLoaderFn` 是纯函数指针 ⇒ 只能靠这个
        /// 文件级槽位。约定「主线程、图形初始化后注册一次」，不做并发保护。
        GeometryAssetRegistry *g_geometry_registry = nullptr;

        bool LoadGeometryAsset(const asset::AssetURI &uri,
                               asset::AssetObjectPtr &out,
                               AnsiString &error)
        {
            if (!g_geometry_registry)
            {
                error = "geometry loader: registry not bound";
                return false;
            }

            GeometryAsset *geometry_asset = g_geometry_registry->GetOrLoadURI(uri.raw);

            if (!geometry_asset)
            {
                error  = "geometry loader: resolve failed for ";
                error += asset::AssetURISegmentToAnsi(uri.raw);
                return false;
            }

            // fix-asset-object-shells：外壳只拿身份 + 注册域，不拿裸资产指针。
            const GeometryHandle handle = g_geometry_registry->HandleOf(geometry_asset);

            if (!handle.IsValid())
            {
                error = "geometry loader: asset has no live identity";
                return false;
            }

            out = asset::AssetObjectPtr(new GeometryAssetObject(g_geometry_registry, handle, uri));

            return true;
        }
    }//namespace

    const asset::ClassMetaInfo *GeometryAssetObject::GetClassMetaInfo() const
    {
        return &asset::generated::Class_GeometryAssetSpec;
    }

    bool RegisterGeometryAssetLoader(GeometryAssetRegistry *registry)
    {
        if (!registry)
        {
            UnregisterGeometryAssetLoader();
            return false;
        }

        GeometryAssetRegistry *const previous = g_geometry_registry;
        g_geometry_registry = registry;

        // 注册失败必须回滚到**上一个**绑定：摘成 nullptr 会让既有加载器指向空槽。
        if (!asset::AssetFactory::Instance().Register(asset::AssetType::Geometry,
                                                     &LoadGeometryAsset))
        {
            g_geometry_registry = previous;
            return false;
        }

        return true;
    }

    bool UnregisterGeometryAssetLoader()
    {
        g_geometry_registry = nullptr;

        return asset::AssetFactory::Instance().Unregister(asset::AssetType::Geometry);
    }
}//namespace hgl::scene

#include <hgl/scene/vulkan/assets/MaterialDataBlockObject.h>

#include <hgl/asset/generated/MaterialDataBlockMeta.gen.h>
#include <hgl/log/Log.h>
#include <hgl/utf.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl
{
    namespace
    {
        /// `AssetLoaderFn` 是纯函数指针 ⇒ 只能靠文件级槽位拿到注册表。
        /// 约定「主线程、注册表建好后注册一次」，不做并发保护。
        MaterialDataBlockRegistry *g_material_data_block_registry = nullptr;

        bool LoadMaterialDataBlockAsset(const hgl::asset::AssetURI &uri,
                                        hgl::asset::AssetObjectPtr &out,
                                        AnsiString &error)
        {
            if (!g_material_data_block_registry)
            {
                error = "material data block loader: registry not bound";
                return false;
            }

            MaterialDataHandle handle =
                g_material_data_block_registry->GetOrLoadURIHandle(uri.raw);

            if (!handle.IsValid())
            {
                error  = "material data block loader: resolve failed for ";
                error += hgl::asset::AssetURISegmentToAnsi(uri.raw);
                return false;
            }

            const MaterialDataBlockAsset *resolved =
                g_material_data_block_registry->Resolve(handle);

            if (!resolved)
            {
                error  = "material data block loader: resolve failed for ";
                error += hgl::asset::AssetURISegmentToAnsi(uri.raw);
                return false;
            }

            if (resolved->IsFailed())
            {
                error  = "material data block loader: ";
                error += resolved->GetFailureReason();
                return false;
            }

            auto *object = new MaterialDataBlockObject(g_material_data_block_registry,
                                                       handle, uri);

            if (!object->IsValid())
            {
                // 份额取不到 ⇒ 外壳无法保证载荷在世，必须按失败处理（降级路径）
                error  = "material data block loader: share acquire failed for ";
                error += hgl::asset::AssetURISegmentToAnsi(uri.raw);
                delete object;
                return false;
            }

            out = hgl::asset::AssetObjectPtr(object);

            return true;
        }
    }//namespace

    const hgl::asset::ClassMetaInfo *MaterialDataBlockObject::GetClassMetaInfo() const
    {
        return &hgl::asset::generated::Class_MaterialDataBlockSpec;
    }

    bool RegisterMaterialDataBlockAssetLoader(MaterialDataBlockRegistry *registry)
    {
        if (!registry)
        {
            UnregisterMaterialDataBlockAssetLoader();
            return false;
        }

        MaterialDataBlockRegistry *const previous = g_material_data_block_registry;
        g_material_data_block_registry = registry;

        // 注册失败必须回滚到**上一个**绑定：摘成 nullptr 会让既有加载器指向空槽，
        // 之后任何一次加载都会走到它（fix-asset-object-shells 的对称性要求）。
        if (!hgl::asset::AssetFactory::Instance().Register(
                hgl::asset::AssetType::MaterialData, &LoadMaterialDataBlockAsset))
        {
            g_material_data_block_registry = previous;
            return false;
        }

        return true;
    }

    bool UnregisterMaterialDataBlockAssetLoader()
    {
        g_material_data_block_registry = nullptr;

        return hgl::asset::AssetFactory::Instance().Unregister(
            hgl::asset::AssetType::MaterialData);
    }
}//namespace hgl::mtl

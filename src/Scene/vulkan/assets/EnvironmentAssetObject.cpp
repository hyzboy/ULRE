#include <hgl/scene/vulkan/assets/EnvironmentAssetObject.h>

#include <hgl/asset/generated/EnvironmentMeta.gen.h>
#include <hgl/log/Log.h>
#include <hgl/utf.h>

namespace hgl::scene
{
    namespace
    {
        EnvironmentAssetRegistry *g_environment_registry = nullptr;

        bool LoadEnvironmentAsset(const hgl::asset::AssetURI &uri,
                                  hgl::asset::AssetObjectPtr &out,
                                  AnsiString &error)
        {
            if (!g_environment_registry)
            {
                error = "environment loader: registry not bound";
                return false;
            }

            EnvironmentHandle handle =
                g_environment_registry->GetOrLoadURIHandle(uri.raw);

            if (!handle.IsValid())
            {
                error  = "environment loader: resolve failed for ";
                error += hgl::asset::AssetURISegmentToAnsi(uri.raw);
                if (!g_environment_registry->GetLastError().IsEmpty())
                {
                    error += " (";
                    error += g_environment_registry->GetLastError();
                    error += ")";
                }
                return false;
            }

            auto *object = new EnvironmentAssetObject(g_environment_registry, handle, uri);

            if (!object->IsValid())
            {
                // 份额取不到 ⇒ 外壳无法保证载荷在世，必须按失败处理（降级路径）
                error  = "environment loader: share acquire failed for ";
                error += hgl::asset::AssetURISegmentToAnsi(uri.raw);
                delete object;
                return false;
            }

            out = hgl::asset::AssetObjectPtr(object);
            return true;
        }
    }//namespace

    const hgl::asset::ClassMetaInfo *EnvironmentAssetObject::GetClassMetaInfo() const
    {
        return &hgl::asset::generated::Class_EnvironmentSpec;
    }

    bool RegisterEnvironmentAssetLoader(EnvironmentAssetRegistry *registry)
    {
        if (!registry)
        {
            UnregisterEnvironmentAssetLoader();
            return false;
        }

        EnvironmentAssetRegistry *const previous = g_environment_registry;
        g_environment_registry = registry;

        // 注册失败必须回滚到**上一个**绑定（理由同 MaterialData 加载器）。
        if (!hgl::asset::AssetFactory::Instance().Register(
                hgl::asset::AssetType::Environment, &LoadEnvironmentAsset))
        {
            g_environment_registry = previous;
            return false;
        }

        return true;
    }

    bool UnregisterEnvironmentAssetLoader()
    {
        g_environment_registry = nullptr;

        return hgl::asset::AssetFactory::Instance().Unregister(
            hgl::asset::AssetType::Environment);
    }
}//namespace hgl::scene

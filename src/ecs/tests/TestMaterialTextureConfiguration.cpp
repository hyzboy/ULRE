#include <hgl/scene/assets/MaterialTextureConfigurationFile.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>
#include <hgl/scene/assets/TextureURI.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <hgl/asset/AssetID.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/log/Log.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    bool TestAsyncArrayHandleAndPerLayerReadiness()
    {
        TextureManager manager(nullptr);

        const TextureURI named = TextureURI::Parse(OS_TEXT("texarray:@freepik_icons"));
        const TextureURI by_file = TextureURI::Parse(
            OS_TEXT("texarray:file:res/image/texarray/freepik_icons.texarray.toml"));
        const TextureHandle h_named = manager.GetOrCreateTextureArrayAsset(named);
        const TextureHandle h_file = manager.GetOrCreateTextureArrayAsset(by_file);
        TextureAsset *asset = manager.ResolveTextureAsset(h_named);

        const bool handle_ok = h_named.IsValid() && h_file.IsValid() && h_named == h_file
            && asset && asset->IsTextureArray()
            && asset->GetPayloadState() == PayloadState::MetaOnly
            && asset->GetTexture() == nullptr && !asset->IsAsyncRequested();

        bool readiness_ok = false;
        if (asset)
        {
            asset->BeginTextureArrayLayers(2);
            asset->SetTextureArrayLayerState(0, TextureArrayLayerState::Ready);

            MaterialTextureAuthoringResource layer0;
            layer0.texture = h_named;
            layer0.kind = MaterialTextureResourceKind::Texture2DArray;
            layer0.array_layer = 0;
            layer0.required = true;

            MaterialTextureAuthoringResource layer1 = layer0;
            layer1.array_layer = 1;

            // 普通材质必须等整组 IsReady；显式逐层只看声明层。
            const bool ordinary_waits = !layer0.IsReady(&manager) && !layer1.IsReady(&manager);
            layer0.per_layer_ready = true;
            layer1.per_layer_ready = true;
            readiness_ok = ordinary_waits
                && layer0.IsReady(&manager)
                && !layer1.IsReady(&manager)
                && !layer1.IsTerminallyFailed(&manager);

            asset->SetTextureArrayLayerState(1, TextureArrayLayerState::Failed);
            readiness_ok = readiness_ok && layer1.IsTerminallyFailed(&manager);
        }

        manager.Release();
        return handle_ok && readiness_ok;
    }

    bool TestMipStreamingHandleIsolation()
    {
        TextureManager manager(nullptr);
        TextureMipPolicy policy;
        policy.max_dimension = 256;
        policy.initial_mip_limit = 64;
        TextureMipPolicy other = policy;
        other.max_dimension = 128;

        const OSString normal_first = OS_TEXT("identity-order-normal.Tex2D");
        const TextureHandle ordinary = manager.CreateTextureAsset(normal_first, false);
        const TextureHandle stream_after = manager.CreateMipStreamingTextureAsset(normal_first, policy);
        const OSString stream_first = OS_TEXT("identity-order-stream.Tex2D");
        const TextureHandle streamed = manager.CreateMipStreamingTextureAsset(stream_first, policy);
        const TextureHandle ordinary_after = manager.CreateTextureAsset(stream_first, false);
        const TextureHandle streamed_repeat = manager.CreateMipStreamingTextureAsset(stream_first, policy);
        const TextureHandle streamed_other = manager.CreateMipStreamingTextureAsset(stream_first, other);

        const OSString array_uri = OS_TEXT("texarray:@freepik_icons");
        const TextureHandle array_ordinary = manager.CreateTextureAsset(array_uri, false);
        const TextureHandle array_stream = manager.CreateMipStreamingTextureAsset(array_uri, policy);
        TextureAsset *normal_asset = manager.ResolveTextureAsset(ordinary_after);
        TextureAsset *stream_asset = manager.ResolveTextureAsset(stream_after);

        const bool ok = ordinary.IsValid() && stream_after.IsValid() && streamed.IsValid()
            && ordinary_after.IsValid() && streamed_repeat.IsValid() && streamed_other.IsValid()
            && ordinary != stream_after && streamed != ordinary_after
            && streamed == streamed_repeat && streamed != streamed_other
            && normal_asset && !normal_asset->HasMipStreaming()
            && stream_asset && stream_asset->HasMipStreaming()
            && stream_asset->GetResourceId() != normal_asset->GetResourceId()
            && array_ordinary.IsValid() && array_stream.IsValid() && array_ordinary != array_stream
            && manager.CreateTextureAsset(array_uri, false) == array_ordinary
            && manager.CreateMipStreamingTextureAsset(array_uri, policy) == array_stream;
        manager.Release();
        return ok;
    }

    bool TestMipmapHandleIdentity()
    {
        // T2：入口只交句柄。同一 (文件名, mipmap) 必须命中同一句柄，
        // 不同 mipmap 选项必须是不同句柄；指针只作就地解析出的临时借用。
        TextureManager manager(nullptr);
        const TextureHandle plain_handle = manager.CreateTextureAsset(OS_TEXT("mipmap-test-a.Tex2D"), false);
        const TextureHandle generated_handle = manager.CreateTextureAsset(OS_TEXT("mipmap-test-a.Tex2D"), true);
        const TextureHandle generated_first_handle = manager.CreateTextureAsset(OS_TEXT("mipmap-test-b.Tex2D"), true);
        const TextureHandle plain_second_handle = manager.CreateTextureAsset(OS_TEXT("mipmap-test-b.Tex2D"), false);
        TextureAsset *plain = manager.ResolveTextureAsset(plain_handle);
        TextureAsset *generated = manager.ResolveTextureAsset(generated_handle);
        TextureAsset *generated_first = manager.ResolveTextureAsset(generated_first_handle);
        TextureAsset *plain_second = manager.ResolveTextureAsset(plain_second_handle);
        const bool ok = plain && generated && generated_first && plain_second
            && plain_handle.IsValid() && generated_handle.IsValid()
            && generated_first_handle.IsValid() && plain_second_handle.IsValid()
            && plain_handle != generated_handle && generated_first_handle != plain_second_handle
            && !plain->GetAutoMipmaps() && generated->GetAutoMipmaps()
            && generated_first->GetAutoMipmaps() && !plain_second->GetAutoMipmaps()
            && plain->GetResourceId() != generated->GetResourceId()
            && generated_first->GetResourceId() != plain_second->GetResourceId()
            && manager.CreateTextureAsset(OS_TEXT("mipmap-test-a.Tex2D"), false) == plain_handle
            && manager.CreateTextureAsset(OS_TEXT("mipmap-test-a.Tex2D"), true) == generated_handle;
        manager.Release();
        return ok;
    }
}

int main()
{
    if (!TestMipmapHandleIdentity())
    {
        GLogError(u8"Mipmap loading options did not produce distinct texture identities");
        return 9;
    }
    if (!TestMipStreamingHandleIsolation())
    {
        GLogError(u8"Mip streaming and ordinary texture handles were not isolated in both creation orders");
        return 11;
    }
    if (!TestAsyncArrayHandleAndPerLayerReadiness())
    {
        GLogError(u8"Async texture-array handle or per-layer readiness contract failed");
        return 10;
    }
    MaterialTextureConfiguration original;
    original.id = asset::AssetID::Create().ToString();
    auto *first = original.textures.Create();
    first->uri = OS_TEXT("tex2d:assets/oak.Tex2D");
    first->auto_mipmaps = true;
    auto *second = original.textures.Create();
    second->uri = OS_TEXT("texarray:@bark");
    second->array_layer = 3;
    original.textures.Create();

    AnsiString error;
    ValueArray<uint8> encoded;
    MaterialTextureConfiguration decoded;
    if (!EncodeMaterialTextureConfiguration(original, encoded, error)
        || !DecodeMaterialTextureConfiguration(encoded.GetData(), encoded.GetCount(), decoded, error)
        || decoded.id != original.id || decoded.textures.GetCount() != 3
        || decoded.textures[0]->uri != first->uri || !decoded.textures[0]->auto_mipmaps
        || decoded.textures[1]->uri != second->uri || decoded.textures[1]->array_layer != 3
        || !decoded.textures[2]->uri.IsEmpty()
        || !HasSameTextureReferences(original, decoded))
    {
        GLogError(u8"Material texture configuration round trip failed: %s", error.c_str());
        return 1;
    }

    decoded.textures[0]->uri = OS_TEXT("tex2d:assets/willow.Tex2D");
    const bool detects_uri_change = !HasSameTextureReferences(original, decoded);
    decoded.textures[0]->uri = first->uri;
    decoded.textures[0]->auto_mipmaps = false;
    const bool detects_mipmap_change = !HasSameTextureReferences(original, decoded);
    decoded.textures[0]->auto_mipmaps = true;
    decoded.textures[1]->array_layer = 0;
    const bool detects_layer_change = !HasSameTextureReferences(original, decoded);
    decoded.textures[1]->array_layer = 3;
    MaterialTextureConfiguration shorter;
    shorter.textures.Create()->uri = first->uri;
    if (!detects_uri_change || !detects_mipmap_change || !detects_layer_change
        || !HasSameTextureReferences(original, decoded)
        || HasSameTextureReferences(original, shorter))
    {
        GLogError(u8"Material texture reference comparison did not compare the whole list");
        return 7;
    }

    if (DecodeMaterialTextureConfiguration(encoded.GetData(), 4, decoded, error)
        || decoded.textures.GetCount() != 3 || error.IsEmpty())
    {
        GLogError(u8"Truncated texture configuration was not rejected");
        return 2;
    }
    original.schema = 1;
    if (EncodeMaterialTextureConfiguration(original, encoded, error) || error.IsEmpty())
    {
        GLogError(u8"Unsupported texture configuration schema was not rejected");
        return 3;
    }
    original.schema = 2;
    const AnsiString saved_id = original.id;
    original.id = "invalid";
    if (EncodeMaterialTextureConfiguration(original, encoded, error) || error.IsEmpty())
    {
        GLogError(u8"Invalid texture configuration asset ID was not rejected");
        return 8;
    }
    original.id = saved_id;
    second->uri = OS_TEXT("texarray:");
    if (EncodeMaterialTextureConfiguration(original, encoded, error) || error.IsEmpty())
    {
        GLogError(u8"Invalid texture reference was not rejected");
        return 4;
    }
    second->uri = OS_TEXT("texarray:@bark");

    const OSString path = OS_TEXT("TestMaterialTextureConfiguration.tmp");
    if (filesystem::FileExist(path))
    {
        GLogError(u8"Refusing to overwrite an existing test file");
        return 5;
    }
    const bool saved = CreateMaterialTextureConfigurationFile(path, original, error);
    MaterialTextureConfiguration loaded;
    const bool loaded_ok = saved && LoadMaterialTextureConfiguration(path, loaded, error);
    original.textures[0]->uri = OS_TEXT("tex2d:assets/willow.Tex2D");
    const bool overwrite_rejected = saved && !CreateMaterialTextureConfigurationFile(path, original, error);
    MaterialTextureConfiguration unchanged;
    const bool unchanged_ok = overwrite_rejected && LoadMaterialTextureConfiguration(path, unchanged, error)
                           && unchanged.id == saved_id && unchanged.textures.GetCount() == 3
                           && unchanged.textures[0]->uri == OS_TEXT("tex2d:assets/oak.Tex2D");
    const bool removed = saved && filesystem::FileDelete(path);
    if (!loaded_ok || !unchanged_ok || !removed || loaded.textures.GetCount() != 3
        || loaded.textures[1]->array_layer != 3)
    {
        GLogError(u8"Material texture configuration file round trip failed: %s", error.c_str());
        return 6;
    }
    return 0;
}

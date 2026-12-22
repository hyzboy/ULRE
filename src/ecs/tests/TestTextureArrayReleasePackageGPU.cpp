// 发布包验收夹具：挂载只含发布产物的临时包，经最终配方入口驱动生产流送链。
// 用法：
//   TestTextureArrayReleasePackageGPU <package-res-root> accept
//   TestTextureArrayReleasePackageGPU <package-res-root> expect-fail
//   TestTextureArrayReleasePackageGPU <package-res-root> wrong-guid
// 失败退出 1，无可用设备退出 77（供 CTest SKIP_RETURN_CODE 使用）。

#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>
#include <hgl/scene/assets/TextureArraySpec.h>
#include <hgl/scene/assets/TextureURI.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/render/streaming/TextureStreamingSystem.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/scene/vulkan/assets/MaterialRecipeRegistry.h>
#include <hgl/asset/generated/MaterialRecipeSerialize.gen.h>
#include <hgl/serialize/FlatCodec.h>
#include <hgl/io/InputStream.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/Smart.h>
#include <cstring>

#include "TestVKValidationCount.h"

using namespace hgl;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::scene;
using namespace hgl::ecs;
using namespace hgl::mtl;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestTextureArrayReleasePackageGPU: %s", what);
        }
        return ok;
    }

    struct DeviceProbe
    {
        Window *win = nullptr;
        Instance *inst = nullptr;
        Device *device = nullptr;
        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors = 0;
        size_t residual_objects = 0;
        bool close_terminal = false;

        bool Setup()
        {
            InitNativeWindowSystem();
            win = CreateRenderWindow(OS_TEXT("TextureArrayReleasePackageProbe"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation = true;
            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TextureArrayReleasePackageProbe"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }
            device = CreateRenderDevice(inst, win, nullptr);
            return device != nullptr;
        }

        void Teardown()
        {
            if (device)
            {
                device->WaitIdle();
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                close_terminal = report.IsTerminalSuccess();
                residual_objects = device->GetTrackedObjectCount();
                delete device;
                device = nullptr;
            }
            if (validation)
                validation_errors = validation->TotalErrors();
            if (inst) { delete inst; inst = nullptr; }
            if (win) { delete win; win = nullptr; }
        }
    };

    bool CloseGraphics(DeviceProbe &probe, AutoDelete<GraphicsContext> &graphics)
    {
        if (probe.device)
        {
            DeviceCloseReport step;
            (void)probe.device->PrepareCloseGate(DeviceClosePolicy::Default());
            (void)probe.device->CloseStopAdmissions(step);
            (void)probe.device->CloseResolveRecorded(step);
            (void)probe.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step);
            (void)probe.device->CloseQuiesce(step);
        }

        for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
            graphics->Close();

        if (graphics->IsClosed())
            return true;

        graphics.Discard();
        return false;
    }

    bool DriveUntilSettled(DeviceProbe &probe, TextureManager *tm, ECSContext &ctx,
                           TextureStreamingSystem *system, TextureAsset *asset,
                           const bool expect_ready)
    {
        bool converged = false;
        const uint64 start_us = GetUptimeUs();
        const uint64 limit_us = 30ull * 1000ull * 1000ull;

        for (int spin = 0; spin < 20000; ++spin)
        {
            system->Update(1.0f / 60.0f);
            probe.device->WaitIdle();
            tm->UpdateUploadQueue();

            const PayloadState state = asset->GetPayloadState();
            if (expect_ready)
            {
                if (asset->IsReady() && tm->CountTextureArrayOperations() == 0)
                {
                    converged = true;
                    break;
                }
                if (state == PayloadState::LoadFailed)
                    break;
            }
            else
            {
                if (state == PayloadState::LoadFailed && tm->CountTextureArrayOperations() == 0)
                {
                    converged = true;
                    break;
                }
                if (asset->IsReady())
                    break;
            }

            if (GetUptimeUs() - start_us >= limit_us)
                break;
            SleepSecond(0.001);
        }

        (void)ctx;
        return converged;
    }

    bool LoadFinalRecipe(GraphicsContext *graphics, TextureManager *tm,
                         TextureHandle &out_handle, const char *&out_failure)
    {
        MaterialRecipeRegistry *recipes = graphics->GetMaterialRecipeRegistry();
        const OSString recipe_uri =
            OS_TEXT("rcp:pack(res):asset/recipe/Examples/Texture/TextureAsyncArray.UnlitTexture");

        AnsiString raw_error;
        io::InputStream *raw_stream = OpenAssetInputStream(
            recipe_uri, asset::AssetType::MaterialRecipe, &raw_error);
        if (!Check(raw_stream != nullptr, "从最终配方入口打开发布态 recipe.fb 字节流"))
        {
            delete raw_stream;
            out_failure = "baked recipe stream open failed";
            return false;
        }
        const int64 raw_size = raw_stream->CanSize() ? raw_stream->GetSize() : -1;
        ValueArray<uint8> raw_bytes;
        bool raw_read = raw_size > 0 && raw_bytes.Resize(static_cast<int>(raw_size));
        if (raw_read)
            raw_read = raw_stream->Read(raw_bytes.GetData(), raw_size) == raw_size;
        delete raw_stream;
        if (!Check(raw_read, "读取发布态 recipe.fb 全部字节"))
        {
            out_failure = "baked recipe read failed";
            return false;
        }

        MaterialRecipeSpec raw_spec;
        AnsiString raw_decode_error;
        const bool raw_decoded = serialize::fb::VerifyAndDecodeFlatBuffers<MaterialRecipeSpec>(
            raw_bytes.GetData(), static_cast<size_t>(raw_bytes.GetCount()),
            raw_spec, nullptr, &raw_decode_error);
        const bool raw_guid_ref =
            raw_decoded && raw_spec.name == "TextureAsyncArray.UnlitTexture"
            && raw_spec.textures.GetCount() == 1
            && raw_spec.textures[0] && raw_spec.textures[0]->resource_id.present
            && raw_spec.textures[0]->resource_id.value
                == "texarray:pack(res):id:01a28a3c5817730193e43da378dd6a91";
        Check(raw_guid_ref, "最终 recipe.fb 的内容确实引用数组 GUID（非物理路径）");
        if (!raw_guid_ref)
        {
            out_failure = "baked recipe does not reference array GUID";
            return false;
        }

        if (!Check(recipes && recipes->LoadFile(recipe_uri, tm), "从最终发布配方入口加载 recipe.fb"))
        {
            out_failure = "recipe load failed";
            return false;
        }

        const MaterialRecipe *recipe = recipes->FindByName("TextureAsyncArray.UnlitTexture");
        if (!Check(recipe != nullptr, "最终配方按名称可解析"))
        {
            out_failure = "recipe lookup failed";
            return false;
        }
        if (!Check(recipe->textures.size() == 1, "最终配方含唯一 base_color 纹理绑定"))
        {
            out_failure = "recipe texture count invalid";
            return false;
        }

        const RecipeTextureBinding &binding = recipe->textures[0];
        const TextureHandle binding_handle =
            (tm && !binding.resource_id.empty())
                ? tm->FindTextureAssetHandleByResourceId(binding.resource_id.c_str())
                : TextureHandle();
        const bool binding_ok =
            binding.texture_name == "base_color"
            && binding_handle.IsValid()
            && binding.required;
        if (!Check(binding_ok, "配方经数组 GUID 绑定受管纹理句柄"))
        {
            GLogError(u8"TestTextureArrayReleasePackageGPU: slot=%s resource=%s handle=%d required=%d",
                      binding.texture_name.c_str(), binding.resource_id.c_str(),
                      binding_handle.IsValid() ? 1 : 0, binding.required ? 1 : 0);
            out_failure = "recipe binding invalid";
            return false;
        }

        out_handle = binding_handle;
        return true;
    }

    bool CheckPublishedContract(TextureAsset *asset)
    {
        Check(asset && asset->IsTextureArray() && asset->IsReady()
              && asset->GetPayloadState() == PayloadState::Resident,
              "整组数组在发布包内达到 Resident 且可采样");
        Check(asset && asset->GetTextureArrayLayerCount() == 50
              && asset->GetTextureArrayReadyCount() == 50,
              "50 层全部进入 Ready 快照");

        bool all_layers_ready = true;
        for (uint32 i = 0; i < 50; ++i)
            if (!asset || !asset->IsTextureArrayLayerReady(i))
                all_layers_ready = false;
        Check(all_layers_ready, "0..49 每层均进入 Ready");

        const Texture *texture = asset ? asset->GetTexture() : nullptr;
        const Texture2DArray *array = texture ? static_cast<const Texture2DArray *>(texture) : nullptr;
        Check(array && array->GetWidth() == 512 && array->GetHeight() == 512
              && array->GetLayer() == 50 && array->GetMipLevel() == 8
              && array->GetFormat() == VK_FORMAT_BC7_UNORM_BLOCK,
              "发布纹理为 512x512 BC7UN 50 层 8 mip");

        TextureArraySpec spec;
        TextureArraySpecParseError spec_error;
        const TextureURI uri = TextureURI::Parse(
            OS_TEXT("texarray:pack(res):id:01a28a3c5817730193e43da378dd6a91"));
        const bool spec_ok = LoadTextureArraySpec(uri, spec, &spec_error);
        if (!Check(spec_ok, "发布态 .fb 可独立解码为数组规约"))
            GLogError(u8"TestTextureArrayReleasePackageGPU: spec error: %s",
                      spec_error.Format().c_str());

        Check(spec_ok && spec.schema == 2 && spec.name == "freepik_icons_50"
              && spec.id == "01a28a3c5817730193e43da378dd6a91"
              && spec.width == 512 && spec.height == 512
              && spec.format == "BC7UN" && spec.mipmaps == 8
              && spec.mip_policy == "source" && spec.layers.GetCount() == 50,
              "发布规约契约保持 512/512/BC7UN/8/source/50");

        if (spec_ok && spec.layers.GetCount() == 50)
        {
            Check(spec.layers[0]->name == "icon_001" && spec.layers[49]->name == "icon_050"
                  && spec.layers[0]->guid == "01a1c351ff4c792f9e08bdc2ae0b059f"
                  && spec.layers[49]->guid == "01a1c351ff577a6b9b64397140ceefa1",
                  "发布层顺序与首尾 GUID 保持");

            bool unique = true;
            bool id_refs_only = true;
            for (int i = 0; i < 50; ++i)
            {
                const TextureArrayLayerSpec &layer = *spec.layers[i];
                const AnsiString expected_uri =
                    AnsiString("pack(res):id:") + layer.guid;
                if (layer.uri != ToOSString(expected_uri.c_str()))
                    id_refs_only = false;
                for (int j = i + 1; j < 50; ++j)
                    if (layer.guid == spec.layers[j]->guid)
                        unique = false;
            }
            Check(unique, "发布层 GUID 50 个唯一");
            Check(id_refs_only, "发布层只以包内 GUID 引用，不含作者文件名");
        }

        return spec_ok && g_failed == 0;
    }

    bool RunAccept(DeviceProbe &probe, GraphicsContext *graphics, TextureManager *tm,
                   const TextureHandle handle)
    {
        TextureAsset *asset = tm->ResolveTextureAsset(handle);
        if (!Check(asset != nullptr && asset->IsTextureArray() && !asset->IsReady(),
                   "发布包数组句柄初始仅元数据、未提前就绪"))
            return false;

        bool converged = false;
        {
            ECSContext ctx("TextureArrayReleaseAcceptance");
            ctx.Environment().SetGraphicsContext(graphics);
            auto system = ctx.RegisterSystem<TextureStreamingSystem>();
            if (!Check(system != nullptr, "注册生产 TextureStreamingSystem"))
                return false;

            converged = DriveUntilSettled(probe, tm, ctx, system.get(), asset, true);
            Check(converged, "发布包 50 层在界内完成生产流送");
            Check(tm->CountTextureArrayOperations() == 0, "全部完成后数组操作全部结清");
            system->Shutdown();
            Check(tm->CountTextureArrayOperations() == 0, "关闭后无残留数组操作");
        }

        if (!converged)
            return false;
        return CheckPublishedContract(asset);
    }

    bool RunExpectFail(DeviceProbe &probe, GraphicsContext *graphics, TextureManager *tm,
                       const TextureHandle handle)
    {
        TextureAsset *asset = tm->ResolveTextureAsset(handle);
        if (!Check(asset != nullptr && asset->IsTextureArray(), "负例包仍能建立数组句柄"))
            return false;

        bool converged = false;
        {
            ECSContext ctx("TextureArrayReleaseFailure");
            ctx.Environment().SetGraphicsContext(graphics);
            auto system = ctx.RegisterSystem<TextureStreamingSystem>();
            if (!Check(system != nullptr, "负例注册生产驱动"))
                return false;

            converged = DriveUntilSettled(probe, tm, ctx, system.get(), asset, false);
            Check(converged, "截断/缺层发布包有界进入 LoadFailed 并结清操作");
            Check(!asset->IsReady() && asset->GetPayloadState() == PayloadState::LoadFailed,
                  "负例不得发布 Resident 或静默回退作者态");
            Check(tm->CountTextureArrayOperations() == 0, "负例失败后无残留数组操作");
            system->Shutdown();
            Check(tm->CountTextureArrayOperations() == 0, "负例关闭后无残留操作");
        }
        return converged;
    }

    bool RunWrongGuid(GraphicsContext *graphics, TextureManager *tm)
    {
        (void)graphics;
        const TextureURI bad = TextureURI::Parse(
            OS_TEXT("texarray:pack(res):id:01a28a3c5817730193e43da378dd6a92"));
        Check(ResolveTextureArraySpecPath(bad).IsEmpty(),
              "错误数组 GUID 在无作者 TOML 的发布包中无解析路径");
        Check(!tm->GetOrCreateTextureArrayAsset(bad).IsValid(),
              "错误数组 GUID 不得建立可加载句柄");
        return g_failed == 0;
    }
}

int main(int argc, char **argv)
{
    logger::InitLogger(OS_TEXT("TestTextureArrayReleasePackageGPU"));
    if (argc < 3 || !argv[1] || !argv[2])
    {
        GLogError(u8"用法: TestTextureArrayReleasePackageGPU <package-res-root> <accept|expect-fail|wrong-guid>");
        return 2;
    }

    const OSString package_root = ToOSString(argv[1]);
    const AnsiString mode = argv[2];

    DeviceProbe probe;
    if (!probe.Setup())
    {
        GLogWarning(u8"TestTextureArrayReleasePackageGPU: 无可用设备，跳过");
        probe.Teardown();
        return 77;
    }

    bool ok = false;
    AutoDelete<GraphicsContext> graphics{ new GraphicsContext(probe.device) };
    AssetSourceMountConfig mount{};
    mount.name = "res";
    mount.root = package_root;
    mount.build_index = true;
    mount.load_manifest = true;
    mount.save_manifest = false;
    mount.only_read = true;
    AnsiString mount_error;

    if (Check(MountAssetSource(mount, &mount_error), "临时发布包作为 res 挂载"))
    {
        if (Check(graphics && graphics->Initialize(), "生产 GraphicsContext 初始化"))
        {
            TextureManager *tm = graphics->GetTextureManager();
            if (Check(tm != nullptr, "生产 TextureManager 可用"))
            {
                if (mode == "wrong-guid")
                {
                    ok = RunWrongGuid(graphics, tm);
                }
                else
                {
                    TextureHandle handle;
                    const char *load_failure = "";
                    if (LoadFinalRecipe(graphics, tm, handle, load_failure))
                    {
                        if (mode == "accept")
                            ok = RunAccept(probe, graphics, tm, handle);
                        else if (mode == "expect-fail")
                            ok = RunExpectFail(probe, graphics, tm, handle);
                        else
                        {
                            GLogError(u8"未知模式: %s", mode.c_str());
                            ok = false;
                        }
                    }
                }
            }

            if (graphics)
                graphics->GetMaterialRecipeRegistry()->Clear();
            Check(CloseGraphics(probe, graphics), "GraphicsContext 关闭到终态");
        }
        else
        {
            if (!CloseGraphics(probe, graphics))
                GLogError(u8"初始化失败后的上下文关闭未达终态");
        }
        UnmountAllAssetSources();
    }

    probe.Teardown();
    Check(probe.close_terminal, "设备关闭到终态");
    Check(probe.residual_objects == 0, "台架无设备对象残留");
    Check(probe.validation_errors == 0, "发布包验收无 Vulkan 验证错误");

    ok = ok && g_failed == 0;
    if (ok)
    {
        GLogInfo(u8"TestTextureArrayReleasePackageGPU[%s]: 全部通过 checks=%d", mode.c_str(), g_checks);
    }
    else
    {
        GLogError(u8"TestTextureArrayReleasePackageGPU[%s]: 失败 %d/%d", mode.c_str(), g_failed, g_checks);
    }
    return ok ? 0 : 1;
}

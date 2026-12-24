#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/ImpostorComponent.h>
#include<hgl/ecs/support/impostor/ImpostorComponentSystem.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/ecs/systems/render/streaming/TextureStreamingSystem.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/asset/generated/TextureArraySerialize.gen.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/scene/assets/TextureArraySpec.h>
#include<hgl/scene/assets/TextureURI.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/impostor/ImpostorAsset.h>
#include<hgl/scene/impostor/ImpostorAssetLoader.h>
#include<hgl/scene/module/EnvironmentManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/texture/TextureLoader.h>
#include<hgl/serialize/FlatCodec.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/io/FileOutputStream.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<glm/gtc/matrix_transform.hpp>
#include<cmath>
#include<cstdio>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::scene::impostor;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace
{
    constexpr const char *kRoot = "build/test_impostor_load_gpu";
    constexpr uint32_t kSize = 128u;
    constexpr uint32_t kTexSize = 4u;

    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError("[ImpostorAssetLoadGPU] %s", what);
        }
        return ok;
    }

    void RemoveTree(const OSString &dir)
    {
        if (filesystem::FileExist(dir) && !filesystem::IsDirectory(dir))
        {
            filesystem::FileDelete(dir);
            return;
        }
        if (!filesystem::IsDirectory(dir))
            return;
        ValueArray<filesystem::FileInfo> infos;
        const int count = filesystem::GetFileInfoList(infos, dir, true, true, true);
        for (int i = 0; i < count; ++i)
            if (infos[i].is_file)
                filesystem::FileDelete(OSString(infos[i].fullname));
        for (int pass = 0; pass < 32; ++pass)
        {
            bool removed = false;
            for (int i = 0; i < count; ++i)
            {
                if (!infos[i].is_directory)
                    continue;
                const OSString path(infos[i].fullname);
                if (filesystem::IsDirectory(path) && filesystem::DeletePath(path))
                    removed = true;
            }
            if (!removed)
                break;
        }
        filesystem::DeletePath(dir);
    }

    OSString RootPath(const char *rel = nullptr)
    {
        OSString path = ToOSString(kRoot);
        if (rel && rel[0])
        {
            path += OS_TEXT("/");
            path += ToOSString(rel);
        }
        return path;
    }

    AnsiString MakeId(const uint32_t group, const uint32_t index)
    {
        char buf[33];
        snprintf(buf, sizeof(buf), "%08x%08x%08x%08x",
                 0x01a90000u, group, 0u, index);
        buf[32] = 0;
        return AnsiString(buf);
    }

    bool WriteBytes(const OSString &path, const void *data, const int size)
    {
        io::OpenFileOutputStream os(path, io::FileOpenMode::CreateTrunc);
        if (!os)
            return false;
        return size == 0 || os->Write(data, size) == size;
    }

    bool ReadBytes(const OSString &path, ValueArray<uint8_t> &out)
    {
        out.Clear();
        io::OpenFileInputStream fis(path);
        if (!fis)
            return false;
        const int64 size = fis->GetSize();
        if (size <= 0 || size > 64ll * 1024ll * 1024ll)
            return false;
        out.Resize(static_cast<int>(size));
        return fis->Read(out.GetData(), size) == size;
    }

    struct ManifestWriter
    {
        AnsiString entries;

        void Add(const char *type, const AnsiString &path, const char *file, const AnsiString &id)
        {
            entries += "\n[[assets]]\nid = \"";
            entries += id;
            entries += "\"\ntype = \"";
            entries += type;
            entries += "\"\npath = \"";
            entries += path;
            entries += "\"\nfile = \"";
            entries += file;
            entries += "\"\n";
        }

        bool Write() const
        {
            AnsiString text = "manifest_version = 1\npack_name = \"impgpu\"\n"
                              "hash_algorithm = \"XXH3-128\"\n";
            text += entries;
            return WriteBytes(RootPath(".asset_manifest.toml"), text.c_str(), text.Length());
        }
    };

    bool WriteTex2D(const char *relative, const uint8_t r, const uint8_t g, const uint8_t b,
                    const uint8_t a, ManifestWriter &manifest, const AnsiString &id)
    {
        TextureFileHeader header{};
        mem_copy(header.id_str, reinterpret_cast<const uint8_t *>("Texture"), 7u);
        header.version = 0u;
        header.type = static_cast<uint8_t>(VK_IMAGE_VIEW_TYPE_2D);
        header.width = kTexSize;
        header.height = kTexSize;
        header.layers = 1u;
        header.mipmaps = 1u;
        header.pixel_format.channels = 4u;
        header.pixel_format.colors[0] = 'R';
        header.pixel_format.colors[1] = 'G';
        header.pixel_format.colors[2] = 'B';
        header.pixel_format.colors[3] = 'A';
        header.pixel_format.bits[0] = 8u;
        header.pixel_format.bits[1] = 8u;
        header.pixel_format.bits[2] = 8u;
        header.pixel_format.bits[3] = 8u;
        header.pixel_format.datatype = static_cast<uint8_t>(hgl::render::vulkan::VulkanBaseType::UNORM);
        uint8_t pixels[kTexSize * kTexSize * 4u];
        for (uint32_t i = 0u; i < kTexSize * kTexSize; ++i)
        {
            pixels[i * 4u + 0u] = r;
            pixels[i * 4u + 1u] = g;
            pixels[i * 4u + 2u] = b;
            pixels[i * 4u + 3u] = a;
        }
        {
            io::OpenFileOutputStream os(RootPath(relative), io::FileOpenMode::CreateTrunc);
            if (!os || os->Write(&header, sizeof(header)) != sizeof(header)
             || os->Write(pixels, sizeof(pixels)) != sizeof(pixels))
                return false;
        }
        AnsiString logical = relative;
        manifest.Add("tex", logical, relative, id);
        return true;
    }

    bool WriteAtlasTex2D(const char *relative, const AnsiString &id,
                         const uint32_t cell_w, const uint32_t cell_h,
                         const uint32_t cols, const uint32_t rows,
                         const uint8_t (*colors)[4], ManifestWriter &manifest)
    {
        TextureFileHeader header{};
        mem_copy(header.id_str, reinterpret_cast<const uint8_t *>("Texture"), 7u);
        header.version = 0u;
        header.type = static_cast<uint8_t>(VK_IMAGE_VIEW_TYPE_2D);
        header.width = cell_w * cols;
        header.height = cell_h * rows;
        header.layers = 1u;
        header.mipmaps = 1u;
        header.pixel_format.channels = 4u;
        header.pixel_format.colors[0] = 'R';
        header.pixel_format.colors[1] = 'G';
        header.pixel_format.colors[2] = 'B';
        header.pixel_format.colors[3] = 'A';
        header.pixel_format.bits[0] = 8u;
        header.pixel_format.bits[1] = 8u;
        header.pixel_format.bits[2] = 8u;
        header.pixel_format.bits[3] = 8u;
        header.pixel_format.datatype = static_cast<uint8_t>(hgl::render::vulkan::VulkanBaseType::UNORM);
        ValueArray<uint8_t> pixels;
        pixels.Resize(static_cast<int>(header.width * header.height * 4u));
        uint8_t *dst = pixels.GetData();
        for (uint32_t y = 0u; y < header.height; ++y)
        {
            for (uint32_t x = 0u; x < header.width; ++x)
            {
                const uint32_t cell = (y / cell_h) * cols + (x / cell_w);
                const uint8_t *src = colors[cell];
                const size_t offset = (static_cast<size_t>(y) * header.width + x) * 4u;
                dst[offset + 0u] = src[0];
                dst[offset + 1u] = src[1];
                dst[offset + 2u] = src[2];
                dst[offset + 3u] = src[3];
            }
        }
        io::OpenFileOutputStream os(RootPath(relative), io::FileOpenMode::CreateTrunc);
        if (!os || os->Write(&header, sizeof(header)) != sizeof(header)
         || os->Write(pixels.GetData(), pixels.GetCount()) != pixels.GetCount())
            return false;
        AnsiString logical = relative;
        manifest.Add("tex", logical, relative, id);
        return true;
    }

    void AddAtlasSourceChannel(ImpostorSourceData &source, const ImpostorChannel channel,
                               const AnsiString &atlas_uri, const AnsiString &atlas_id,
                               const char *content_hash, const uint32_t width, const uint32_t height,
                               const uint32_t cols, const uint32_t rows, const uint32_t views)
    {
        ImpostorSourceChannel *ch = source.channels.Create();
        ch->channel = channel;
        ch->storage = ImpostorStorageKind::Atlas2D;
        ch->array_uri = atlas_uri;
        ch->array_guid = atlas_id;
        ch->format = "RGBA8UN";
        ch->width = width;
        ch->height = height;
        ch->mipmaps = 1u;
        ch->mip_policy = "source";
        ch->layer_count = views;
        ch->atlas_columns = cols;
        ch->atlas_rows = rows;
        ch->content_hash = content_hash;
        for (uint32_t v = 0u; v < views; ++v)
        {
            ImpostorSourceLayerRef *layer = ch->layers.Create();
            layer->guid = atlas_id;
            layer->content_hash = content_hash;
        }
    }

    bool WriteArray(const char *relative, const AnsiString &array_id, const char *layer_name,
                    const AnsiString &layer_guid, ManifestWriter &manifest)
    {
        TextureArrayBakedData array;
        array.schema = 2u;
        array.id = array_id;
        array.name = "array";
        array.width = kTexSize;
        array.height = kTexSize;
        array.format = "RGBA8UN";
        array.mipmaps = 1u;
        array.mip_policy = "source";
        TextureArrayBakedLayer *layer = array.layers.Create();
        layer->name = layer_name;
        layer->guid = layer_guid;
        ValueArray<uint8_t> bytes;
        AnsiString error;
        if (!serialize::fb::EncodeToFlatBuffers<TextureArrayBakedData>(bytes, array, nullptr, &error))
            return false;
        if (!WriteBytes(RootPath(relative), bytes.GetData(), bytes.GetCount()))
            return false;
        AnsiString logical = relative;
        logical = logical.SubString(0, logical.Length() - 12); // strip .texarray.fb
        manifest.Add("texarray", logical, relative, array_id);
        return true;
    }

    void AddSourceChannel(ImpostorSourceData &source, const ImpostorChannel channel,
                          const AnsiString &array_uri, const AnsiString &array_id,
                          const AnsiString &array_name, const AnsiString &tex_id,
                          const uint32_t width, const uint32_t height)
    {
        ImpostorSourceChannel *ch = source.channels.Create();
        ch->channel = channel;
        ch->array_uri = array_uri;
        ch->array_guid = array_id;
        ch->format = "RGBA8UN";
        ch->width = width;
        ch->height = height;
        ch->mipmaps = 1u;
        ch->mip_policy = "source";
        ch->layer_count = 1u;
        ch->content_hash = "22";
        ImpostorSourceLayerRef *layer = ch->layers.Create();
        layer->guid = tex_id;
        layer->content_hash = "11";
        (void)array_name;
    }

    bool WriteImpostorAsset(ImpostorSourceData &source, const char *relative,
                            ManifestWriter &manifest, const AnsiString &asset_id,
                            const char *asset_path)
    {
        ValueArray<ImpostorViewRecord> views;
        uint32_t ring_count = 0u;
        AnsiString error;
        if (!BuildImpostorViewRecords(source, views, ring_count, &error))
            return false;
        source.ring_count = ring_count;
        source.views.Clear();
        for (int i = 0; i < views.GetCount(); ++i)
            source.views.Add(views[i]);
        source.content_hash = "33";
        if (!ValidateImpostorSourceData(source, true, &error))
        {
            GLogError("[ImpostorAssetLoadGPU] source validation failed: %s", error.c_str());
            return false;
        }
        ImpostorBakedData baked;
        if (!BuildImpostorBakedData(source, baked, &error))
        {
            GLogError("[ImpostorAssetLoadGPU] build baked failed: %s", error.c_str());
            return false;
        }
        ValueArray<uint8_t> bytes;
        if (!EncodeImpostorBakedData(baked, bytes, &error))
        {
            GLogError("[ImpostorAssetLoadGPU] encode baked failed: %s", error.c_str());
            return false;
        }
        if (!WriteBytes(RootPath(relative), bytes.GetData(), bytes.GetCount()))
            return false;
        manifest.Add("imp", asset_path, relative, asset_id);
        return true;
    }

    void InitSourceBase(ImpostorSourceData &source, const AnsiString &id, const char *name,
                        const ImpostorMaterialMode mode, const ImpostorDepthEncoding depth)
    {
        source = ImpostorSourceData();
        source.schema = kImpostorAssetSchema;
        source.id = id;
        source.name = name;
        source.mode = mode;
        source.depth = depth;
        source.view_distribution = ImpostorViewDistribution::HorizontalRing;
        source.azimuth_count = 1u;
        source.elevation_count = 4u;
        source.width = kTexSize;
        source.height = kTexSize;
        source.alpha_cutoff = 0.5f;
        source.bounds_min = hgl::math::Vector3f(-1.0f, -1.0f, -1.0f);
        source.bounds_max = hgl::math::Vector3f(1.0f, 1.0f, 1.0f);
        ImpostorSourceDependency *dep = source.dependencies.Create();
        dep->kind = "model";
        dep->uri = "model:pack(impgpu):Dummy";
        dep->guid = MakeId(0x9001u, 0u);
        dep->content_hash = "00";
    }

    struct Readback
    {
        ValueArray<uint8_t> color;
        TextureReadbackInfo info;
        bool valid = false;
    };

    bool ReadColor(IRenderTarget *target, Readback &out)
    {
        out = Readback();
        if (!ReadbackColorTarget(target, out.color, 0u, &out.info))
            return false;
        out.valid = out.info.valid && out.info.width > 0u && out.info.height > 0u
                 && out.info.pixel_size >= 3u
                 && out.color.GetCount() >= static_cast<int>(out.info.row_pitch * out.info.height);
        return out.valid;
    }

    void DecodeColor(const Readback &rb, const uint32_t x, const uint32_t y,
                     uint8_t &r, uint8_t &g, uint8_t &b)
    {
        const uint8_t *p = rb.color.GetData() + size_t(y) * rb.info.row_pitch
                         + size_t(x) * rb.info.pixel_size;
        if (rb.info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            const uint32_t packed = uint32_t(p[0]) | (uint32_t(p[1]) << 8)
                                  | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
            r = static_cast<uint8_t>(((packed & 0x3FFu) * 255u + 511u) / 1023u);
            g = static_cast<uint8_t>((((packed >> 10) & 0x3FFu) * 255u + 511u) / 1023u);
            b = static_cast<uint8_t>((((packed >> 20) & 0x3FFu) * 255u + 511u) / 1023u);
        }
        else if (rb.info.format == VK_FORMAT_B8G8R8A8_UNORM || rb.info.format == VK_FORMAT_B8G8R8A8_SRGB
              || rb.info.format == VK_FORMAT_B8G8R8_UNORM || rb.info.format == VK_FORMAT_B8G8R8_SRGB)
        {
            b = p[0]; g = p[1]; r = p[2];
        }
        else
        {
            r = p[0]; g = p[1]; b = p[2];
        }
    }

    void ConfigureCamera(CameraComponent *camera, IRenderTarget *target,
                         const glm::vec3 &position, const glm::vec3 &up,
                         const glm::vec3 &forward, const glm::mat4 &projection)
    {
        const glm::vec3 right = glm::normalize(glm::cross(forward, up));
        camera->control_mode = CameraControlMode::Free;
        camera->custom_matrices = true;
        camera->position = math::Vector3f(position.x, position.y, position.z);
        camera->forward = math::Vector3f(forward.x, forward.y, forward.z);
        camera->right = math::Vector3f(right.x, right.y, right.z);
        camera->world_up = math::Vector3f(up.x, up.y, up.z);
        camera->yaw = glm::degrees(std::atan2(forward.y, forward.x));
        camera->pitch = glm::degrees(std::asin(glm::clamp(forward.z, -1.0f, 1.0f)));
        camera->is_main_camera = true;
        camera->viewport_info = target->GetViewportInfo();
        camera->custom_view = math::LookAtMatrix(camera->position, math::Vector3f(0.0f), camera->world_up);
        camera->custom_projection = projection;
        camera->matrix_dirty = true;
    }

    bool RenderRead(ECSContext *world, CameraComponent *camera, IRenderTarget *target, Readback &out)
    {
        TargetPassRequest req{};
        req.target = target;
        req.camera = camera;
        req.delta_time = 0.016f;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
        for (uint32_t i = 0u; i < 2u; ++i)
        {
            camera->matrix_dirty = true;
            if (!world->RenderTo(req))
                return false;
        }
        return ReadColor(target, out);
    }

    void SetMainLight(LightSystem *light, const glm::vec3 &to_light, const float intensity,
                      const float r, const float g, const float b)
    {
        const scene::LightRow *current = light ? light->GetMainLight() : nullptr;
        scene::LightRow row = current ? *current : scene::LightRow{};
        row.flags |= scene::kLightFlagEnabled;
        row.direction_intensity = hgl::math::Vector4f(to_light.x, to_light.y, to_light.z, intensity);
        row.color_angle = hgl::math::Vector4f(r, g, b, 8.0f);
        if (light)
            light->SetMainLight(row);
    }

    bool BuildReleasePackage()
    {
        RemoveTree(RootPath());
        if (!filesystem::MakePath(RootPath())
         || !filesystem::MakePath(RootPath("tex"))
         || !filesystem::MakePath(RootPath("arrays"))
         || !filesystem::MakePath(RootPath("imp")))
            return false;
        ManifestWriter manifest;

        // FixedColor asset: explicit light/coverage RGBA only.
        const AnsiString fixed_tex = MakeId(0x100u, 0u);
        const AnsiString fixed_array = MakeId(0x100u, 1u);
        const AnsiString fixed_asset = MakeId(0x100u, 2u);
        if (!WriteTex2D("tex/fixed.Tex2D", 220u, 40u, 20u, 255u, manifest, fixed_tex)
         || !WriteArray("arrays/fixed.texarray.fb", fixed_array, "l0", fixed_tex, manifest))
            return false;
        {
            ImpostorSourceData source;
            InitSourceBase(source, fixed_asset, "FixedHelmet", ImpostorMaterialMode::FixedColor,
                           ImpostorDepthEncoding::None);
            AddSourceChannel(source, ImpostorChannel::ShadedColor,
                             "texarray:pack(impgpu):arrays/fixed", fixed_array, "fixed", fixed_tex,
                             kTexSize, kTexSize);
            if (!WriteImpostorAsset(source, "imp/fixed.imp.fb", manifest, fixed_asset, "imp/fixed"))
                return false;
        }

        // Non-centre anchor FixedColor asset for automatic ImpostorComponent placement.
        {
            const AnsiString anchor_asset = MakeId(0x190u, 2u);
            ImpostorSourceData source;
            InitSourceBase(source, anchor_asset, "AnchorHelmet", ImpostorMaterialMode::FixedColor,
                           ImpostorDepthEncoding::None);
            source.anchor = hgl::math::Vector3f(0.0f, 1.2f, 0.0f);
            AddSourceChannel(source, ImpostorChannel::ShadedColor,
                             "texarray:pack(impgpu):arrays/fixed", fixed_array, "fixed", fixed_tex,
                             kTexSize, kTexSize);
            if (!WriteImpostorAsset(source, "imp/anchor.imp.fb", manifest, anchor_asset, "imp/anchor"))
                return false;
        }

        // Hand-authored-style 2D atlas: 4 views packed row-major in a 2x2 RGBA8 atlas.
        const AnsiString atlas_tex = MakeId(0x180u, 0u);
        const AnsiString atlas_asset = MakeId(0x180u, 2u);
        const uint8_t atlas_colors[4][4] = {
            { 210u, 40u, 20u, 255u }, { 30u, 200u, 40u, 255u },
            { 20u, 50u, 210u, 255u }, { 200u, 180u, 20u, 255u },
        };
        if (!WriteAtlasTex2D("tex/views.Tex2D", atlas_tex, kTexSize, kTexSize,
                             2u, 2u, atlas_colors, manifest))
            return false;
        {
            ImpostorSourceData source;
            InitSourceBase(source, atlas_asset, "AtlasHelmet", ImpostorMaterialMode::FixedColor,
                           ImpostorDepthEncoding::None);
            source.azimuth_count = 4u;
            AddAtlasSourceChannel(source, ImpostorChannel::ShadedColor,
                "tex2d:pack(impgpu):tex/views", atlas_tex, "a7a7", kTexSize, kTexSize,
                2u, 2u, 4u);
            if (!WriteImpostorAsset(source, "imp/atlas.imp.fb", manifest, atlas_asset, "imp/atlas"))
                return false;
        }
        // Atlas whose decoded texture dimensions do not match columns*cells.
        {
            ImpostorSourceData source;
            InitSourceBase(source, MakeId(0x181u, 2u), "BadAtlas", ImpostorMaterialMode::FixedColor,
                           ImpostorDepthEncoding::None);
            source.azimuth_count = 4u;
            AddAtlasSourceChannel(source, ImpostorChannel::ShadedColor,
                "tex2d:pack(impgpu):tex/views", atlas_tex, "a7a7", kTexSize, kTexSize,
                4u, 1u, 4u);
            if (!WriteImpostorAsset(source, "imp/badatlas.imp.fb", manifest,
                                    MakeId(0x181u, 2u), "imp/badatlas"))
                return false;
        }

        // PBR + 8-bit depth asset: six required channels.
        const ImpostorChannel required[kImpostorChannelCount] = {
            ImpostorChannel::ShadedColor, ImpostorChannel::BaseColor, ImpostorChannel::Normal,
            ImpostorChannel::Material, ImpostorChannel::Emissive, ImpostorChannel::Depth,
        };
        const uint8_t pbr_colors[6][4] = {
            { 10u, 20u, 30u, 255u },
            { 200u, 100u, 50u, 255u },
            { 255u, 128u, 128u, 255u },
            { 100u, 0u, 255u, 255u },
            { 0u, 0u, 0u, 0u },
            { 128u, 255u, 0u, 255u },
        };
        const AnsiString pbr_asset = MakeId(0x200u, 2u);
        AnsiString pbr_tex[6];
        AnsiString pbr_array[6];
        char tex_rel[6][32];
        char array_rel[6][40];
        char array_uri[6][64];
        for (int c = 0; c < 6; ++c)
        {
            pbr_tex[c] = MakeId(0x200u + static_cast<uint32_t>(c), 0u);
            pbr_array[c] = MakeId(0x200u + static_cast<uint32_t>(c), 1u);
            snprintf(tex_rel[c], sizeof(tex_rel[c]), "tex/pbr_%d.Tex2D", c);
            snprintf(array_rel[c], sizeof(array_rel[c]), "arrays/pbr_%d.texarray.fb", c);
            snprintf(array_uri[c], sizeof(array_uri[c]), "texarray:pack(impgpu):arrays/pbr_%d", c);
            if (!WriteTex2D(tex_rel[c], pbr_colors[c][0], pbr_colors[c][1],
                            pbr_colors[c][2], pbr_colors[c][3], manifest, pbr_tex[c])
             || !WriteArray(array_rel[c], pbr_array[c], "l0", pbr_tex[c], manifest))
                return false;
        }
        {
            ImpostorSourceData source;
            InitSourceBase(source, pbr_asset, "PbrHelmet", ImpostorMaterialMode::PBRSurface,
                           ImpostorDepthEncoding::Unorm8);
            for (int c = 0; c < 6; ++c)
                AddSourceChannel(source, required[c], array_uri[c], pbr_array[c], "pbr",
                                 pbr_tex[c], kTexSize, kTexSize);
            if (!WriteImpostorAsset(source, "imp/pbr.imp.fb", manifest, pbr_asset, "imp/pbr"))
                return false;
        }

        // Metadata-mismatch asset: declares 8x8 channels while arrays are 4x4.
        {
            ImpostorSourceData source;
            InitSourceBase(source, MakeId(0x300u, 2u), "BadWidth", ImpostorMaterialMode::PBRSurface,
                           ImpostorDepthEncoding::Unorm8);
            source.width = 8u;
            source.height = 8u;
            for (int c = 0; c < 6; ++c)
                AddSourceChannel(source, required[c], array_uri[c], pbr_array[c], "pbr",
                                 pbr_tex[c], 8u, 8u);
            if (!WriteImpostorAsset(source, "imp/badwidth.imp.fb", manifest,
                                    MakeId(0x300u, 2u), "imp/badwidth"))
                return false;
        }

        // Missing array asset: metadata points to an absent array GUID.
        {
            ImpostorSourceData source;
            InitSourceBase(source, MakeId(0x400u, 2u), "BadArray", ImpostorMaterialMode::FixedColor,
                           ImpostorDepthEncoding::None);
            AddSourceChannel(source, ImpostorChannel::ShadedColor,
                             "texarray:pack(impgpu):arrays/missing", MakeId(0xDEADu, 1u),
                             "missing", fixed_tex, kTexSize, kTexSize);
            if (!WriteImpostorAsset(source, "imp/badarray.imp.fb", manifest,
                                    MakeId(0x400u, 2u), "imp/badarray"))
                return false;
        }

        // Delayed GPU/streaming failure: array references absent layer texture GUID.
        {
            const AnsiString missing_layer = MakeId(0xBADu, 9u);
            const AnsiString bad_layer_array = MakeId(0x500u, 1u);
            const AnsiString bad_layer_asset = MakeId(0x500u, 2u);
            if (!WriteArray("arrays/badlayer.texarray.fb", bad_layer_array, "l0",
                            missing_layer, manifest))
                return false;
            ImpostorSourceData source;
            InitSourceBase(source, bad_layer_asset, "BadLayer", ImpostorMaterialMode::FixedColor,
                           ImpostorDepthEncoding::None);
            AddSourceChannel(source, ImpostorChannel::ShadedColor,
                             "texarray:pack(impgpu):arrays/badlayer", bad_layer_array,
                             "badlayer", missing_layer, kTexSize, kTexSize);
            if (!WriteImpostorAsset(source, "imp/badlayer.imp.fb", manifest,
                                    bad_layer_asset, "imp/badlayer"))
                return false;
        }

        return manifest.Write();
    }

    bool DriveStream(ImpostorAssetLoader &loader, TextureStreamingSystem *stream,
                     Device *device, TextureManager *tm, const ImpostorAssetLoadState target,
                     const int max_spins = 4000)
    {
        for (int spin = 0; spin < max_spins; ++spin)
        {
            if (stream)
                stream->Update(1.0f / 120.0f);
            device->WaitIdle();
            tm->UpdateUploadQueue();
            const ImpostorAssetLoadState state = loader.Update();
            if (state == target)
                return true;
            if (state == ImpostorAssetLoadState::Failed && target != ImpostorAssetLoadState::Failed)
                return false;
            if (state != ImpostorAssetLoadState::Loading
             && state != ImpostorAssetLoadState::Failed
             && target == ImpostorAssetLoadState::Failed)
                return false;
            SleepSecond(0.001);
        }
        return false;
    }

    bool RenderLoaderSnapshot(GraphicsContext *graphics, ECSContext *world,
                              InstanceRenderPipeline *pipeline, CameraComponent *camera,
                              IRenderTarget *target, const SharedPtr<ImpostorSnapshot> &snapshot,
                              const uint8_t expected_r, const uint8_t expected_g, const uint8_t expected_b,
                              LightSystem *light, const float tolerance, const bool require_red_dominant,
                              const char *label, const int view_index = 0)
    {
        bool ok = Check(snapshot && snapshot->IsValid(), "snapshot invalid before render");
        if (!ok)
            return false;
        if (!Check(view_index >= 0 && view_index < snapshot->layout.views.GetCount(),
                   "requested snapshot view missing"))
            return false;
        ImpostorBillboardBatch batch(graphics, pipeline, snapshot, label, 1u);
        const glm::mat4 model = glm::scale(glm::mat4(1.0f), glm::vec3(2.0f));
        ok = Check(batch.IsValid() && batch.AddInstance(model) == 0u, "batch create/add failed") && ok;
        if (!ok)
            return false;
        const ImpostorCaptureView &view = snapshot->layout.views[view_index];
        ImpostorBillboardCamera billboard;
        billboard.position = view.direction * 8.0f;
        billboard.forward = -view.direction;
        billboard.orthographic = false;
        const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);
        ConfigureCamera(camera, target, billboard.position, view.up, billboard.forward, projection);
        if (light)
        {
            SetMainLight(light, view.direction, 2.0f, 1.0f, 1.0f, 1.0f);
            if (auto *env = graphics->GetEnvironmentManager())
                env->SetAmbientProvider(::hgl::render::kEnvProfileDefault, "ambient_light_none");
        }
        ok = Check(batch.UpdateForCamera(billboard), "billboard camera update failed") && ok;
        Readback rb;
        ok = RenderRead(world, camera, target, rb) && ok;
        if (!rb.valid)
            return Check(false, "render readback invalid") && false;
        const uint32_t cx = rb.info.width / 2u;
        const uint32_t cy = rb.info.height / 2u;
        uint8_t r = 0u, g = 0u, b = 0u;
        DecodeColor(rb, cx, cy, r, g, b);
        if (expected_r == 0u && expected_g == 0u && expected_b == 0u)
        {
            const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            ok = Check(luma > 12.0f, "PBR baked billboard rendered dark/background") && ok;
            if (require_red_dominant)
                ok = Check(float(r) > float(g) * 1.2f, "PBR baked billboard not lit with expected base color") && ok;
        }
        else
        {
            ok = Check(std::fabs(float(r) - expected_r) <= tolerance
                    && std::fabs(float(g) - expected_g) <= tolerance
                    && std::fabs(float(b) - expected_b) <= tolerance,
                       "baked billboard rendered color mismatch") && ok;
        }
        if (!ok)
            GLogError("[ImpostorAssetLoadGPU] %s pixel=(%u,%u,%u)", label, r, g, b);
        return ok;
    }

    bool TestReleaseLoadAndRender(GraphicsContext *graphics, ECSContext *world,
                                  InstanceRenderPipeline *pipeline, CameraComponent *camera,
                                  IRenderTarget *target, LightSystem *light,
                                  TextureStreamingSystem *stream, Device *device)
    {
        bool ok = true;
        TextureManager *tm = graphics->GetTextureManager();
        ImpostorAssetLoader loader(graphics);

        // FixedColor: loading must not publish before all array layers are ready.
        ok = Check(loader.Start("imp:pack(impgpu):imp/fixed"), "start fixed loader") && ok;
        ok = Check(loader.GetState() == ImpostorAssetLoadState::Loading
                && !loader.GetSnapshot(), "fixed loader must be loading before streaming") && ok;
        ok = Check(loader.Update() == ImpostorAssetLoadState::Loading && !loader.GetSnapshot(),
                   "fixed loader has no partial snapshot") && ok;
        ok = Check(DriveStream(loader, stream, device, tm, ImpostorAssetLoadState::Ready),
                   "fixed loader converges ready") && ok;
        SharedPtr<ImpostorSnapshot> fixed_snapshot = loader.GetSnapshot();
        ok = Check(loader.GetRequiredChannelCount() == 1u && loader.GetReadyChannelCount() == 1u
                && fixed_snapshot && fixed_snapshot->IsValid()
                && fixed_snapshot->borrowed_channels
                && fixed_snapshot->resolved_model_path.IsEmpty()
                && fixed_snapshot->channels[static_cast<uint32_t>(ImpostorChannel::ShadedColor)] != nullptr
                && loader.GetAssetData().view_distribution == ImpostorViewDistribution::HorizontalRing,
                   "fixed loaded snapshot/metadata valid") && ok;
        ok = RenderLoaderSnapshot(graphics, world, pipeline, camera, target, fixed_snapshot,
                                  220u, 40u, 20u, nullptr, 30.0f, false, "BakedFixed") && ok;

        // Atlas2D: synchronously repacked into a runtime array for GPU sampling; every view cell
        // is read from its row-major atlas slot, including the last row/column.
        ok = Check(loader.Start("imp:pack(impgpu):imp/atlas"), "start atlas loader") && ok;
        ok = Check(loader.GetState() == ImpostorAssetLoadState::Loading && !loader.GetSnapshot()
                && loader.GetReadyChannelCount() == 0u,
                   "atlas loader starts without partial channels") && ok;
        ok = Check(loader.Update() == ImpostorAssetLoadState::Ready
                && loader.GetSnapshot() && loader.GetSnapshot()->IsValid()
                && loader.GetSnapshot()->borrowed_channels
                && loader.GetSnapshot()->owned_channels[static_cast<uint32_t>(ImpostorChannel::ShadedColor)],
                   "atlas loader publishes owned repacked array") && ok;
        SharedPtr<ImpostorSnapshot> atlas_snapshot = loader.GetSnapshot();
        ok = RenderLoaderSnapshot(graphics, world, pipeline, camera, target, atlas_snapshot,
                                  210u, 40u, 20u, nullptr, 30.0f, false, "AtlasCell0", 0) && ok;
        ok = RenderLoaderSnapshot(graphics, world, pipeline, camera, target, atlas_snapshot,
                                  30u, 200u, 40u, nullptr, 30.0f, false, "AtlasCell1", 1) && ok;
        ok = RenderLoaderSnapshot(graphics, world, pipeline, camera, target, atlas_snapshot,
                                  200u, 180u, 20u, nullptr, 30.0f, false, "AtlasCell3", 3) && ok;
        // Dropping the loader's snapshot must destroy the owned repacked array and reset to Idle.
        atlas_snapshot = nullptr;
        loader.Shutdown();
        ok = Check(loader.GetState() == ImpostorAssetLoadState::Idle
                && loader.GetSnapshot() == nullptr, "atlas loader shutdown retires owned array") && ok;

        // PBR + depth mode: loader publishes all six channels together and renders forward-lit.
        ok = Check(loader.Start("imp:pack(impgpu):imp/pbr"), "start pbr loader") && ok;
        ok = Check(loader.GetState() == ImpostorAssetLoadState::Loading && !loader.GetSnapshot(),
                   "pbr loader must be loading before streaming") && ok;
        ok = Check(loader.Update() == ImpostorAssetLoadState::Loading && !loader.GetSnapshot(),
                   "pbr loader must not publish partial arrays") && ok;
        ok = Check(DriveStream(loader, stream, device, tm, ImpostorAssetLoadState::Ready),
                   "pbr loader converges ready") && ok;
        SharedPtr<ImpostorSnapshot> pbr_snapshot = loader.GetSnapshot();
        ok = Check(loader.GetRequiredChannelCount() == 6u && loader.GetReadyChannelCount() == 6u
                && pbr_snapshot && pbr_snapshot->IsValid()
                && pbr_snapshot->spec.mode == ImpostorMaterialMode::PBRSurface
                && pbr_snapshot->spec.depth == ImpostorDepthEncoding::Unorm8
                && pbr_snapshot->GetChannelTexture(ImpostorChannel::Depth) != nullptr
                && pbr_snapshot->GetChannelTexture(ImpostorChannel::Emissive) != nullptr,
                   "pbr loaded snapshot/channels valid") && ok;
        ok = RenderLoaderSnapshot(graphics, world, pipeline, camera, target, pbr_snapshot,
                                  0u, 0u, 0u, light, 0.0f, true, "BakedPbr") && ok;
        // Hold snapshots only inside this scope; batch wrappers must retire cleanly.
        ok = Check(fixed_snapshot && pbr_snapshot, "snapshots held") && ok;
        return ok;
    }

    bool TestFailuresCancelRetryAndExit(GraphicsContext *graphics, ECSContext *world,
                                        InstanceRenderPipeline *pipeline, CameraComponent *camera,
                                        IRenderTarget *target, LightSystem *light,
                                        TextureStreamingSystem *stream, Device *device)
    {
        bool ok = true;
        TextureManager *tm = graphics->GetTextureManager();
        ImpostorAssetLoader loader(graphics);

        ok = Check(!loader.Start("imp:pack(impgpu):imp/missing")
                && loader.GetState() == ImpostorAssetLoadState::Failed
                && loader.GetReason() != ImpostorStatusReason::None
                && loader.GetSnapshot() == nullptr && !loader.GetError().IsEmpty(),
                   "missing baked asset fails with fallback state") && ok;

        ok = Check(!loader.Start("imp:pack(impgpu):imp/badatlas")
                && loader.GetState() == ImpostorAssetLoadState::Failed
                && loader.GetReason() == ImpostorStatusReason::InvalidSpec
                && loader.GetSnapshot() == nullptr,
                   "atlas dimensions/grid mismatch fails without snapshot") && ok;

        ok = Check(!loader.Start("imp:pack(impgpu):imp/badwidth")
                && loader.GetState() == ImpostorAssetLoadState::Failed
                && loader.GetReason() == ImpostorStatusReason::InvalidSpec
                && loader.GetSnapshot() == nullptr,
                   "channel/array contract mismatch fails without partial snapshot") && ok;

        ok = Check(!loader.Start("imp:pack(impgpu):imp/badarray")
                && loader.GetState() == ImpostorAssetLoadState::Failed
                && loader.GetSnapshot() == nullptr,
                   "missing channel array fails without partial snapshot") && ok;

        // Delayed failure after streaming starts must not publish partial channels.
        ok = Check(loader.Start("imp:pack(impgpu):imp/badlayer")
                && loader.GetState() == ImpostorAssetLoadState::Loading
                && !loader.GetSnapshot(), "badlayer starts loading") && ok;
        ok = Check(DriveStream(loader, stream, device, tm, ImpostorAssetLoadState::Failed),
                   "badlayer converges to failed") && ok;
        ok = Check(loader.GetState() == ImpostorAssetLoadState::Failed
                && loader.GetReason() != ImpostorStatusReason::None
                && loader.GetSnapshot() == nullptr,
                   "delayed array failure publishes no snapshot") && ok;

        // Cancel ignores late completion and retry reloads the same asset.
        ok = Check(loader.Start("imp:pack(impgpu):imp/fixed")
                && loader.GetState() == ImpostorAssetLoadState::Loading,
                   "start before cancel") && ok;
        loader.Cancel();
        ok = Check(loader.GetState() == ImpostorAssetLoadState::Cancelled
                && loader.GetReason() == ImpostorStatusReason::Cancelled
                && loader.GetSnapshot() == nullptr, "cancel state/reason clear") && ok;
        for (int spin = 0; spin < 400; ++spin)
        {
            stream->Update(1.0f / 120.0f);
            device->WaitIdle();
            tm->UpdateUploadQueue();
            loader.Update();
        }
        ok = Check(loader.GetState() == ImpostorAssetLoadState::Cancelled
                && loader.GetSnapshot() == nullptr, "late completion stays cancelled") && ok;
        ok = Check(loader.Start("imp:pack(impgpu):imp/fixed")
                && DriveStream(loader, stream, device, tm, ImpostorAssetLoadState::Ready)
                && loader.GetSnapshot() && loader.GetSnapshot()->IsValid(),
                   "retry after cancel publishes snapshot") && ok;
        SharedPtr<ImpostorSnapshot> retried = loader.GetSnapshot();
        ok = RenderLoaderSnapshot(graphics, world, pipeline, camera, target, retried,
                                  220u, 40u, 20u, nullptr, 30.0f, false, "BakedRetry") && ok;
        retried = nullptr;

        // Destroying a loader during loading leaves manager-owned arrays to converge safely.
        {
            ImpostorAssetLoader transient(graphics);
            ok = Check(transient.Start("imp:pack(impgpu):imp/badlayer"),
                       "transient loader start") && ok;
            transient.Update();
        }
        for (int spin = 0; spin < 600 && tm->CountTextureArrayOperations() != 0; ++spin)
        {
            stream->Update(1.0f / 120.0f);
            device->WaitIdle();
            tm->UpdateUploadQueue();
            SleepSecond(0.001);
        }
        ok = Check(tm->CountTextureArrayOperations() == 0,
                   "early loader exit leaves no array operations in flight") && ok;

        loader.Shutdown();
        ok = Check(loader.GetState() == ImpostorAssetLoadState::Idle
                && loader.GetSnapshot() == nullptr && loader.GetError().IsEmpty(),
                   "loader shutdown resets published state") && ok;
        return ok;
    }

    bool TestComponentAutoDisplay(GraphicsContext *graphics, ECSContext *world,
                                  CameraComponent *camera, IRenderTarget *target,
                                  TextureStreamingSystem *stream, Device *device)
    {
        bool ok = true;
        TextureManager *tm = graphics->GetTextureManager();
        const glm::vec3 cam_up(0.0f, 0.0f, 1.0f);
        const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);
        ConfigureCamera(camera, target, glm::vec3(8.0f, 0.0f, 0.0f), cam_up,
                        glm::vec3(-1.0f, 0.0f, 0.0f), projection);
        auto step = [&]() -> bool
        {
            stream->Update(1.0f / 120.0f);
            device->WaitIdle();
            tm->UpdateUploadQueue();
            if (graphics->BeginImpostorHostFrame() == 0u)
                return false;
            TargetPassRequest req{};
            req.target = target;
            req.camera = camera;
            req.delta_time = 1.0f / 60.0f;
            req.use_target_clear = false;
            req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
            camera->matrix_dirty = true;
            return world->RenderTo(req);
        };
        auto tick_until = [&](const ImpostorComponent *a, const ImpostorComponent *b) -> bool
        {
            for (int spin = 0; spin < 8000; ++spin)
            {
                if (!step())
                    return false;
                if (a && a->visible && a->load_state == ImpostorAssetLoadState::Ready
                 && (!b || (b->visible && b->load_state == ImpostorAssetLoadState::Ready)))
                    return true;
                SleepSecond(0.001);
            }
            return false;
        };
        auto project = [&](const glm::vec3 &p, uint32_t &out_x, uint32_t &out_y) -> bool
        {
            const glm::mat4 vp = camera->custom_projection * camera->custom_view;
            const glm::vec4 clip = vp * glm::vec4(p, 1.0f);
            if (!(clip.w > 1.0e-6f))
                return false;
            const glm::vec3 ndc = glm::vec3(clip) / clip.w;
            const int x = static_cast<int>(std::floor((ndc.x * 0.5f + 0.5f) * float(kSize)));
            const int y = static_cast<int>(std::floor((ndc.y * 0.5f + 0.5f) * float(kSize)));
            if (x < 0 || x >= int(kSize) || y < 0 || y >= int(kSize))
                return false;
            out_x = static_cast<uint32_t>(x);
            out_y = static_cast<uint32_t>(y);
            return true;
        };

        Entity *e1 = world->CreateEntity<Entity>("ImpostorCompA");
        Entity *e2 = world->CreateEntity<Entity>("ImpostorCompB");
        ok = Check(e1 && e2, "create component entities") && ok;
        if (!ok)
            return false;
        const EntityID e1id = e1->GetEntityID();
        const EntityID e2id = e2->GetEntityID();
        world->Spatial().CreateTransform(e1id, Mobility::Static);
        world->Spatial().CreateTransform(e2id, Mobility::Static);
        TransformAccessor ta1 = world->Spatial().GetTransformByEntity(e1id);
        TransformAccessor ta2 = world->Spatial().GetTransformByEntity(e2id);
        ok = Check(ta1.IsValid() && ta2.IsValid(), "create entity transforms") && ok;
        if (!ok)
            return false;
        ta1.SetLocalTRS(glm::vec3(0.0f, -1.6f, 0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.2f));
        ta2.SetLocalTRS(glm::vec3(0.0f, 1.6f, 0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.2f));
        ImpostorComponent *c1 = e1->AddComponent<ImpostorComponent>();
        ImpostorComponent *c2 = e2->AddComponent<ImpostorComponent>();
        ok = Check(c1 && c2, "add ImpostorComponent rows") && ok;
        if (!ok)
            return false;
        c1->SetAsset("imp:pack(impgpu):imp/fixed");
        c2->SetAsset("imp:pack(impgpu):imp/fixed");
        ok = Check(tick_until(c1, c2), "component auto loader converges and displays") && ok;

        ImpostorComponentBuildSystem *build = world->GetSystem<ImpostorComponentBuildSystem>().get();
        ImpostorComponentSystem *shared = build ? build->GetComponentSystem() : nullptr;
        const ImpostorObservation shared_ob1 = shared ? shared->QueryObservation(e1id) : ImpostorObservation{};
        const ImpostorObservation shared_ob2 = shared ? shared->QueryObservation(e2id) : ImpostorObservation{};
        ok = Check(shared && shared->GetBindingCount() == 2u
                && shared->GetSharedAssetGroupCount() == 1u
                && shared_ob1.bound && shared_ob2.bound
                && shared_ob1.asset_group_id != 0u
                && shared_ob1.asset_group_id == shared_ob2.asset_group_id
                && shared_ob1.batch_group_id != 0u
                && shared_ob1.batch_group_id == shared_ob2.batch_group_id
                && shared_ob1.batch_instance_count >= 2u
                && shared_ob1.snapshot_id != 0u
                && shared_ob1.batch_snapshot_id == shared_ob1.snapshot_id,
                   "entities sharing URI share one loader/snapshot/batch group") && ok;
        if (!ok)
            return false;

        Readback comp_rb;
        ok = Check(RenderRead(world, camera, target, comp_rb), "component display readback") && ok;
        if (comp_rb.valid)
        {
            for (int i = 0; i < 2; ++i)
            {
                uint32_t px = 0u, py = 0u;
                const glm::vec3 center(0.0f, i == 0 ? -1.6f : 1.6f, 0.0f);
                ok = Check(project(center, px, py), "component center projects on screen") && ok;
                if (ok)
                {
                    uint8_t r = 0u, g = 0u, b = 0u;
                    DecodeColor(comp_rb, px, py, r, g, b);
                    ok = Check(std::fabs(float(r) - 220.0f) <= 35.0f
                            && std::fabs(float(g) - 40.0f) <= 35.0f
                            && std::fabs(float(b) - 20.0f) <= 35.0f,
                               "both shared components render the baked FixedColor") && ok;
                }
            }
        }

        // Missing-view policy is part of the batch key, not the asset key.
        c1->missing_policy = ImpostorMissingViewPolicy::NearestReadyWithinAngle;
        c1->missing_max_angle_deg = 20.0f;
        ok = Check(tick_until(c1, c2), "policy split components remain displayed") && ok;
        const ImpostorObservation split_ob1 = shared->QueryObservation(e1id);
        const ImpostorObservation split_ob2 = shared->QueryObservation(e2id);
        ok = Check(shared->GetBindingCount() == 2u
                && shared->GetSharedAssetGroupCount() == 1u
                && split_ob1.bound && split_ob2.bound
                && split_ob1.asset_group_id == split_ob2.asset_group_id
                && split_ob1.batch_group_id != 0u && split_ob2.batch_group_id != 0u
                && split_ob1.batch_group_id != split_ob2.batch_group_id,
                   "same URI with different missing policy uses separate batches, one asset group") && ok;
        c1->missing_policy = ImpostorMissingViewPolicy::FallbackToModel;
        c1->missing_max_angle_deg = 35.0f;
        ok = Check(tick_until(c1, c2), "policy restore components remain displayed") && ok;
        const ImpostorObservation restored_ob1 = shared->QueryObservation(e1id);
        const ImpostorObservation restored_ob2 = shared->QueryObservation(e2id);
        ok = Check(shared->GetSharedAssetGroupCount() == 1u
                && restored_ob1.batch_group_id != 0u
                && restored_ob1.batch_group_id == restored_ob2.batch_group_id,
                   "restoring missing policy returns entities to the shared batch") && ok;

        // Hidden ancestor filters presentation without releasing binding or load state.
        Entity *parent = world->CreateEntity<Entity>("ImpostorHiddenParent");
        ok = Check(parent != nullptr, "create hidden ancestor entity") && ok;
        if (parent)
        {
            const EntityID parent_id = parent->GetEntityID();
            const TransformID parent_transform = world->Spatial().CreateTransform(parent_id, Mobility::Static);
            ok = Check(IsValidTransformID(parent_transform), "create hidden ancestor transform") && ok;
            if (ok && ta2.IsValid())
                ta2.SetParent(parent_transform);
            world->Spatial().SetEntityVisible(parent_id, false);
            ok = Check(step(), "render with hidden ancestor") && ok;
            ok = Check(!c2->visible && c2->load_state == ImpostorAssetLoadState::Ready
                    && shared->GetBindingCount() == 2u
                    && shared->GetSharedAssetGroupCount() == 1u,
                       "hidden ancestor hides component while retaining binding and ready state") && ok;
            world->Spatial().SetEntityVisible(parent_id, true);
            ok = Check(tick_until(c2, c1), "restored ancestor component displays") && ok;
        }

        // URI rebind to non-centre anchor asset: new shared group + anchor placement.
        if (ta2.IsValid())
            ta2.SetLocalTRS(glm::vec3(0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));
        c2->SetAsset("imp:pack(impgpu):imp/anchor");
        c2->visible = false;
        ok = Check(tick_until(c2, nullptr), "rebound anchor component converges") && ok;
        const ImpostorObservation anchor_obs = shared->QueryObservation(e2id);
        const ImpostorObservation peer_obs = shared->QueryObservation(e1id);
        ok = Check(shared->GetSharedAssetGroupCount() == 2u
                && anchor_obs.bound && anchor_obs.batch_group_id != 0u
                && anchor_obs.batch_group_id != peer_obs.batch_group_id
                && anchor_obs.draw_billboard
                && std::fabs(anchor_obs.world_center.x) <= 1.0e-3f
                && std::fabs(anchor_obs.world_center.y + 1.2f) <= 1.0e-3f
                && std::fabs(anchor_obs.world_center.z) <= 1.0e-3f,
                   "URI rebind selects anchor asset and applies non-centre anchor") && ok;
        if (ok)
        {
            Readback anchor_rb;
            ok = Check(RenderRead(world, camera, target, anchor_rb), "anchor display readback") && ok;
            if (anchor_rb.valid)
            {
                uint32_t ax = 0u, ay = 0u, ox = 0u, oy = 0u;
                ok = Check(project(glm::vec3(0.0f, -1.2f, 0.0f), ax, ay)
                        && project(glm::vec3(0.0f), ox, oy),
                           "anchor and origin project on screen") && ok;
                if (ok)
                {
                    uint8_t r = 0u, g = 0u, b = 0u;
                    DecodeColor(anchor_rb, ax, ay, r, g, b);
                    ok = Check(std::fabs(float(r) - 220.0f) <= 35.0f
                            && std::fabs(float(g) - 40.0f) <= 35.0f
                            && std::fabs(float(b) - 20.0f) <= 35.0f,
                               "anchor-shifted billboard renders at transformed local anchor") && ok;
                    DecodeColor(anchor_rb, ox, oy, r, g, b);
                    ok = Check(r < 30u && g < 30u && b < 30u,
                               "entity origin outside anchor-shifted billboard is background") && ok;
                }
            }
        }

        // Removing the rebound entity retires its slot/group; its peer stays visible.
        world->DestroyEntity(e2id);
        ok = Check(step(), "render after removing component entity") && ok;
        const ImpostorObservation removed_obs = shared->QueryObservation(e2id);
        const ImpostorObservation peer_after_obs = shared->QueryObservation(e1id);
        ok = Check(shared->GetBindingCount() == 1u
                && shared->GetSharedAssetGroupCount() == 1u
                && !removed_obs.mounted && !removed_obs.bound
                && removed_obs.batch_group_id == 0u
                && peer_after_obs.bound && peer_after_obs.ready
                && c1->visible && c1->load_state == ImpostorAssetLoadState::Ready,
                   "entity removal retires unshared asset group and keeps peer display") && ok;
        world->DestroyEntity(e1id);
        (void)step();
        const ImpostorObservation gone_obs = shared->QueryObservation(e1id);
        ok = Check(shared->GetBindingCount() == 0u
                && shared->GetSharedAssetGroupCount() == 0u
                && !gone_obs.bound && gone_obs.batch_group_id == 0u,
                   "removing last entity releases shared batch/loader") && ok;

        // Generated source: invalid spec fails closed with reason; valid shared
        // source converges through coordinator and unsubscribes on unload.
        const bool old_live = world->Runner().IsImpostorDemandLiveEnabled();
        world->Runner().SetImpostorDemandLiveEnabled(true);
        scene::impostor::ImpostorDemandCoordinator *coordinator =
            graphics->GetImpostorDemandCoordinator();
        const uint32_t subscriptions_before = coordinator ? coordinator->GetSubscriptionCount() : 0u;

        Entity *bad_entity = world->CreateEntity<Entity>("ImpostorGenInvalid");
        ImpostorComponent *bad = bad_entity ? bad_entity->AddComponent<ImpostorComponent>() : nullptr;
        ok = Check(bad != nullptr, "create generated invalid component") && ok;
        if (bad)
        {
            ImpostorGenerateSpec bad_spec;
            bad_spec.name.Clear();
            bad->SetGenerated("pack(res):FlightHelmet.ModelAsset/FlightHelmet.model", bad_spec);
            ok = Check(step(), "render invalid generated source") && ok;
            ok = Check(!bad->visible && bad->load_state == ImpostorAssetLoadState::Failed
                    && bad->reason == ImpostorStatusReason::InvalidSpec,
                       "invalid generated spec fails closed with InvalidSpec") && ok;
        }
        if (bad_entity)
            world->DestroyEntity(bad_entity->GetEntityID());
        (void)step();

        const AnsiString model_uri = "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model";
        ImpostorGenerateSpec gen;
        gen.schema = kImpostorSpecSchema;
        gen.name = "ComponentGenerated";
        gen.model_uri = model_uri;
        gen.mode = ImpostorMaterialMode::FixedColor;
        gen.depth = ImpostorDepthEncoding::None;
        gen.strategy = ImpostorGenerationStrategy::OnDemand;
        gen.views.distribution = ImpostorViewDistribution::HorizontalRing;
        gen.views.azimuth_count = 2u;
        gen.views.elevation_count = 1u;
        gen.views.base_elevation_deg = 0.0f;
        gen.views.min_elevation_deg = 0.0f;
        gen.views.max_elevation_deg = 0.0f;
        gen.width = 16u;
        gen.height = 16u;
        gen.SetAllChannelFormats(ImpostorOutputFormat::RGBA8UN);

        Entity *e3 = world->CreateEntity<Entity>("ImpostorGenA");
        Entity *e4 = world->CreateEntity<Entity>("ImpostorGenB");
        ok = Check(e3 && e4, "create generated component entities") && ok;
        if (e3 && e4)
        {
            const EntityID e3id = e3->GetEntityID();
            const EntityID e4id = e4->GetEntityID();
            world->Spatial().CreateTransform(e3id, Mobility::Static);
            world->Spatial().CreateTransform(e4id, Mobility::Static);
            TransformAccessor t3 = world->Spatial().GetTransformByEntity(e3id);
            TransformAccessor t4 = world->Spatial().GetTransformByEntity(e4id);
            if (t3.IsValid())
                t3.SetLocalTRS(glm::vec3(0.0f, -1.2f, 0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.2f));
            if (t4.IsValid())
                t4.SetLocalTRS(glm::vec3(0.0f, 1.2f, 0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.2f));
            ImpostorComponent *c3 = e3->AddComponent<ImpostorComponent>();
            ImpostorComponent *c4 = e4->AddComponent<ImpostorComponent>();
            ok = Check(c3 && c4, "add generated ImpostorComponent rows") && ok;
            if (c3 && c4)
            {
                c3->outside_policy = ImpostorOutsidePolicy::NearestEdge;
                c4->outside_policy = ImpostorOutsidePolicy::NearestEdge;
                c3->SetGenerated(model_uri, gen);
                c4->SetGenerated(model_uri, gen);
                c3->generate_views_per_step = 1u;
                c4->generate_views_per_step = 1u;
                ok = Check(tick_until(c3, c4), "shared generated components converge and display") && ok;
                const ImpostorObservation gen_ob3 = shared->QueryObservation(e3id);
                const ImpostorObservation gen_ob4 = shared->QueryObservation(e4id);
                ok = Check(shared->GetSharedAssetGroupCount() == 1u
                        && gen_ob3.bound && gen_ob4.bound
                        && gen_ob3.asset_group_id != 0u
                        && gen_ob3.asset_group_id == gen_ob4.asset_group_id
                        && gen_ob3.batch_group_id != 0u
                        && gen_ob3.batch_group_id == gen_ob4.batch_group_id
                        && gen_ob3.layer_count == 2u && gen_ob3.ready_view_count > 0u
                        && c3->total_view_count == 2u && c3->ready_view_count > 0u
                        && c3->load_state == ImpostorAssetLoadState::Ready,
                           "generated source dedups per shared request and tracks view counts") && ok;
            }
            world->DestroyEntity(e4id);
            world->DestroyEntity(e3id);
            (void)step();
            const ImpostorObservation gen_gone_obs = shared->QueryObservation(e3id);
            ok = Check(shared->GetBindingCount() == 0u
                    && shared->GetSharedAssetGroupCount() == 0u
                    && !gen_gone_obs.bound && gen_gone_obs.batch_group_id == 0u
                    && (!coordinator || coordinator->GetSubscriptionCount() == subscriptions_before),
                       "generated source unload releases binding, batch and subscription") && ok;
        }
        world->Runner().SetImpostorDemandLiveEnabled(old_live);

        // Let deferred buffer retirement retire across normal frame boundaries.
        for (int warm = 0; warm < 3; ++warm)
            (void)step();
        device->WaitIdle();
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorAssetLoadGPU"));
    if (!BuildReleasePackage())
    {
        GLogError("[ImpostorAssetLoadGPU] cannot build release package");
        RemoveTree(RootPath());
        return 1;
    }
    // Release-only check: no author TOML (except manifest), PNG or TGA exists.
    bool release_only = true;
    {
        ValueArray<filesystem::FileInfo> infos;
        const int count = filesystem::GetFileInfoList(infos, RootPath(), true, true, true);
        for (int i = 0; i < count; ++i)
        {
            if (!infos[i].is_file)
                continue;
            const OSString name = infos[i].fullname;
            const OSString filename = filesystem::GetFilename(name);
            if (filename == OS_TEXT(".asset_manifest.toml"))
                continue;
            if (filename.EndsWithIgnoreCase(OS_TEXT(".toml"))
             || filename.EndsWithIgnoreCase(OS_TEXT(".png"))
             || filename.EndsWithIgnoreCase(OS_TEXT(".tga")))
                release_only = false;
        }
    }
    if (!Check(release_only, "release package must contain no author TOML/PNG/TGA"))
    {
        RemoveTree(RootPath());
        return 1;
    }

    AppFramework app(OS_TEXT("TestImpostorAssetLoadGPU"));
    if (!app.Init(128, 128))
    {
        const bool env_unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning("[ImpostorAssetLoadGPU] no graphics session/Vulkan device; %s",
                    env_unavailable ? "skipping" : "init failed");
        (void)app.Close();
        RemoveTree(RootPath());
        return env_unavailable ? 77 : 1;
    }

    bool ok = true;
    GraphicsContext *graphics = app.GetECSContext()
        ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    ok = Check(graphics != nullptr, "graphics context unavailable") && ok;
    Device *device = graphics ? graphics->GetDevice() : nullptr;
    TextureManager *tm = graphics ? graphics->GetTextureManager() : nullptr;
    ok = Check(device && tm, "device or texture manager unavailable") && ok;

    AssetSourceMountConfig mount;
    mount.name = "impgpu";
    mount.root = RootPath();
    mount.build_index = true;
    mount.load_manifest = true;
    AnsiString mount_error;
    ok = Check(MountAssetSource(mount, &mount_error), "mount release package") && ok;

    OffscreenWorldDesc desc;
    desc.width = kSize;
    desc.height = kSize;
    desc.name = "ImpostorAssetLoadProbe";
    desc.resource_prefix = "ImpostorAssetLoadProbe";
    desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "offscreen world creation failed") && ok;

    if (ok && host)
    {
        ECSContext *world = host->GetWorld();
        IRenderTarget *target = host->GetRenderTarget();
        EnsureCoreEcsSystems(world, target);
        Entity *camera_entity = world->CreateEntity<Entity>("ImpostorLoadCamera");
        CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        InstanceRenderPipeline *pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        LightSystem *light = world->GetSystem<LightSystem>().get();
        ok = Check(camera && pipeline && light, "camera, light or instance pipeline missing") && ok;

        if (ok)
        {
            ECSContext stream_ctx("ImpostorAssetLoadStream");
            stream_ctx.Environment().SetGraphicsContext(graphics);
            auto stream_owner = stream_ctx.RegisterSystem<TextureStreamingSystem>();
            TextureStreamingSystem *stream = stream_owner ? stream_owner.get() : nullptr;
            ok = Check(stream != nullptr, "texture streaming system registration failed") && ok;
            if (ok)
            {
                ok = TestReleaseLoadAndRender(graphics, world, pipeline, camera, target,
                                              light, stream, device) && ok;
                ok = TestFailuresCancelRetryAndExit(graphics, world, pipeline, camera, target,
                                                    light, stream, device) && ok;
                ok = TestComponentAutoDisplay(graphics, world, camera, target, stream, device) && ok;
            }
            if (stream)
                stream->Shutdown();
        }
    }

    UnmountAssetSource("impgpu");
    RemoveTree(RootPath());

    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "prepare close failed") && ok;
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError("[ImpostorAssetLoadGPU] DestroyDependents failed: %s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    ok = Check(app.Close().IsTerminalSuccess(), "close failed") && ok;
    if (ok && g_failed == 0)
        GLogInfo(u8"=== TestImpostorAssetLoadGPU passed ===");
    return ok && g_failed == 0 ? 0 : 1;
}

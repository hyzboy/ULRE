#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/impostor/ImpostorCapture.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/asset/AssetIndex.h>
#include<hgl/scene/mesh/ModelPackFormat.h>
#include<hgl/scene/texture/TextureLoader.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/filesystem/Path.h>
#include<hgl/io/FileOutputStream.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/MemoryUtil.h>
#include<hgl/utf.h>
#include<glm/glm.hpp>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::scene;
using namespace hgl::scene::impostor;

namespace
{
    constexpr const char *kFixtureDir = "build/impostor_test_fixture";
    constexpr const char *kSourceName = "impostor_test";
    constexpr const char *kAlphaModel = "build/impostor_test_fixture/SyntheticAlpha.model";
    constexpr const char *kOpaqueModel = "build/impostor_test_fixture/SyntheticOpaque.model";

    bool Check(const bool ok, const char *what)
    {
        if (!ok) GLogError("[ImpostorPbrCaptureGPU] %s", what);
        return ok;
    }

    bool WriteFile(const OSString &path, const void *data, const int64 size)
    {
        io::FileOutputStream *fos = io::CreateFileOutputStream(path);
        if (!fos)
            return false;
        const bool ok = fos->Write(data, size) == size;
        delete fos;
        return ok;
    }

    void AddBytes(ValueArray<uint8_t> &out, const void *data, const int size)
    {
        out.Add(reinterpret_cast<const uint8_t *>(data), size);
    }

    int TextLength(const char *text)
    {
        int len = 0;
        while (text && text[len]) ++len;
        return len;
    }

    bool WriteTextFile(const OSString &path, const char *text)
    {
        return WriteFile(path, text, TextLength(text));
    }

    bool WriteTexture2D(const OSString &path, const uint8_t rgba[16])
    {
        TextureFileHeader h{};
        mem_zero(h);
        const char sig[7] = { 'T', 'e', 'x', 't', 'u', 'r', 'e' };
        mem_copy(h.id_str, reinterpret_cast<const uint8_t *>(sig), 7u);
        h.version = 0u;
        h.type = static_cast<uint8_t>(VK_IMAGE_VIEW_TYPE_2D);
        h.width = 2u;
        h.height = 2u;
        h.layers = 1u;
        h.pixel_format.channels = 4u;
        h.pixel_format.colors[0] = 'R';
        h.pixel_format.colors[1] = 'G';
        h.pixel_format.colors[2] = 'B';
        h.pixel_format.colors[3] = 'A';
        h.pixel_format.bits[0] = 8u;
        h.pixel_format.bits[1] = 8u;
        h.pixel_format.bits[2] = 8u;
        h.pixel_format.bits[3] = 8u;
        h.pixel_format.datatype = static_cast<uint8_t>(hgl::render::vulkan::VulkanBaseType::UNORM);
        h.mipmaps = 1u;

        ValueArray<uint8_t> bytes;
        bytes.Resize(static_cast<int>(sizeof(TextureFileHeader) + 16u));
        mem_copy(*reinterpret_cast<TextureFileHeader *>(bytes.GetData()), h);
        mem_copy<uint8_t>(bytes.GetData() + sizeof(TextureFileHeader), rgba, 16u);
        return WriteFile(path, bytes.GetData(), bytes.GetCount());
    }

    bool WriteModelPack(const OSString &path,
                        const asset::AssetID &recipe_id,
                        const asset::AssetID &data_id,
                        const asset::AssetID &geometry_id)
    {
        using namespace modelpack;
        PackedMaterial material{};
        mem_zero(material);
        material.original_index = 0;
        material.name_index = -1;
        material.recipe_id = PackAssetID(recipe_id);
        material.data_id = PackAssetID(data_id);
        material.data_row = 0;

        PackedPrimitive primitive{};
        mem_zero(primitive);
        primitive.geometry_index = 0;
        primitive.material_index = 0;

        PackedGeometry geometry{};
        mem_zero(geometry);
        geometry.original_index = 0;
        geometry.geometry_id = PackAssetID(geometry_id);

        PackedNode node{};
        mem_zero(node);
        node.original_index = 0;
        node.name_index = -1;
        node.trs_index = -1;
        node.bounds_index = -1;
        node.first_primitive = 0;
        node.primitive_count = 1;
        node.first_child = 0;
        node.child_count = 0;

        int32_t roots[1] = { 0 };
        uint8_t name_table[4] = {};
        int32_t node_prim[1] = { 0 };

        ValueArray<uint8_t> payload;
        ValueArray<ModelTableDesc> dir;
        auto add_table = [&](const ModelTableType type, const void *data, const uint32_t size, const uint32_t stride)
        {
            while (payload.GetCount() % 8)
                payload.Add(static_cast<uint8_t>(0));
            ModelTableDesc desc{};
            desc.type = static_cast<uint32_t>(type);
            desc.offset = static_cast<uint32_t>(payload.GetCount());
            desc.size = size;
            desc.stride = stride;
            if (size > 0u)
                AddBytes(payload, data, static_cast<int>(size));
            dir.Add(desc);
        };
        add_table(ModelTableType::NameTable, name_table, sizeof(name_table), 0u);
        add_table(ModelTableType::NodeTable, &node, sizeof(node), sizeof(PackedNode));
        add_table(ModelTableType::NodePrimIndex, node_prim, sizeof(node_prim), sizeof(int32_t));
        add_table(ModelTableType::NodeChildIndex, nullptr, 0u, sizeof(int32_t));
        add_table(ModelTableType::RootIndex, roots, sizeof(roots), sizeof(int32_t));
        add_table(ModelTableType::TRSTable, nullptr, 0u, sizeof(PackedTRS));
        add_table(ModelTableType::BoundsTable, nullptr, 0u, sizeof(hgl::math::BoundingVolumesData));
        add_table(ModelTableType::MaterialTable, &material, sizeof(material), sizeof(PackedMaterial));
        add_table(ModelTableType::PrimitiveTable, &primitive, sizeof(primitive), sizeof(PackedPrimitive));
        add_table(ModelTableType::GeometryTable, &geometry, sizeof(geometry), sizeof(PackedGeometry));
        add_table(ModelTableType::StringPool, nullptr, 0u, 1u);

        while (payload.GetCount() % 4)
            payload.Add(static_cast<uint8_t>(0));

        ModelPackHeader header{};
        mem_zero(header);
        header.magic = kModelPackV4Magic;
        header.version_major = kModelPackVersionMajor;
        header.version_minor = kModelPackVersionMinor;
        header.flags = kModelPackFlagLittleEndian;
        header.model_name_index = -1;
        header.node_count = 1;
        header.root_count = 1;
        header.primitive_count = 1;
        header.material_count = 1;
        header.geometry_count = 1;
        header.dir_offset = static_cast<uint32_t>(payload.GetCount());
        header.dir_count = static_cast<uint32_t>(dir.GetCount());
        const int dir_bytes = dir.GetCount() * static_cast<int>(sizeof(ModelTableDesc));
        AddBytes(payload, dir.GetData(), dir_bytes);
        header.payload_size = static_cast<uint32_t>(payload.GetCount());

        const char *names[2] = { kModelPackHeaderEntry, kModelPayloadEntry };
        const void *datas[2] = { &header, payload.GetData() };
        const uint32_t lengths[2] = { static_cast<uint32_t>(sizeof(ModelPackHeader)), static_cast<uint32_t>(payload.GetCount()) };
        const uint32_t name_lengths[2] = { static_cast<uint32_t>(TextLength(names[0])), static_cast<uint32_t>(TextLength(names[1])) };

        uint32_t info_size = 8u + (1u + name_lengths[0] + 1u) + (1u + name_lengths[1] + 1u) + 8u + 8u;
        ValueArray<uint8_t> pack;
        AddBytes(pack, "MiniPack", 8);
        AddBytes(pack, &info_size, 4);
        const uint32_t version = 1u;
        const uint32_t count = 2u;
        AddBytes(pack, &version, 4);
        AddBytes(pack, &count, 4);
        for (int i = 0; i < 2; ++i)
        {
            const uint8_t len = static_cast<uint8_t>(name_lengths[i]);
            AddBytes(pack, &len, 1);
        }
        for (int i = 0; i < 2; ++i)
        {
            AddBytes(pack, names[i], static_cast<int>(name_lengths[i] + 1u));
        }
        uint32_t offset = 0u;
        for (int i = 0; i < 2; ++i)
        {
            AddBytes(pack, &offset, 4);
            offset += lengths[i];
        }
        for (int i = 0; i < 2; ++i)
            AddBytes(pack, &lengths[i], 4);
        for (int i = 0; i < 2; ++i)
            AddBytes(pack, datas[i], static_cast<int>(lengths[i]));
        return WriteFile(path, pack.GetData(), pack.GetCount());
    }

    bool FindID(const asset::AssetIndexTable *index, const asset::AssetType type, const char8_t *logical, asset::AssetID &out)
    {
        asset::AssetIndexEntry entry{};
        if (!index || !index->FindByPath(type, U8String(logical), entry))
            return false;
        out = entry.id;
        return true;
    }

    const char *kAlphaRecipe =
        "schema = 1\n"
        "name = \"ImpostorTest.Alpha\"\n"
        "domain = \"StandardOpaque\"\n"
        "[render_state]\n"
        "alpha_test = true\n"
        "alpha_cutoff = 0.5\n"
        "[[textures]]\n"
        "name = \"base_color\"\n"
        "asset = \"tex2d:pack(impostor_test):Base\"\n"
        "[[textures]]\n"
        "name = \"normal\"\n"
        "asset = \"tex2d:pack(impostor_test):Normal\"\n"
        "[[textures]]\n"
        "name = \"orm\"\n"
        "asset = \"tex2d:pack(impostor_test):ORM\"\n"
        "[[textures]]\n"
        "name = \"emissive\"\n"
        "asset = \"tex2d:pack(impostor_test):Emissive\"\n"
        "[[textures]]\n"
        "name = \"opacity_mask\"\n"
        "asset = \"tex2d:pack(impostor_test):Mask\"\n";

    const char *kOpaqueRecipe =
        "schema = 1\n"
        "name = \"ImpostorTest.Opaque\"\n"
        "domain = \"StandardOpaque\"\n"
        "[[textures]]\n"
        "name = \"base_color\"\n"
        "asset = \"tex2d:pack(impostor_test):Base\"\n"
        "[[textures]]\n"
        "name = \"normal\"\n"
        "asset = \"tex2d:pack(impostor_test):Normal\"\n"
        "[[textures]]\n"
        "name = \"orm\"\n"
        "asset = \"tex2d:pack(impostor_test):ORM\"\n"
        "[[textures]]\n"
        "name = \"emissive\"\n"
        "asset = \"tex2d:pack(impostor_test):Emissive\"\n"
        "[[textures]]\n"
        "name = \"opacity_mask\"\n"
        "asset = \"tex2d:pack(impostor_test):Mask\"\n";

    const char *kBlendRecipe =
        "schema = 1\n"
        "name = \"ImpostorTest.Blend\"\n"
        "domain = \"StandardOpaque\"\n"
        "[render_state.pipeline]\n"
        "alpha_blend = true\n"
        "[[textures]]\n"
        "name = \"base_color\"\n"
        "asset = \"tex2d:pack(impostor_test):Base\"\n";

    const char *kDitherRecipe =
        "schema = 1\n"
        "name = \"ImpostorTest.Dither\"\n"
        "domain = \"StandardOpaque\"\n"
        "[render_state]\n"
        "dither = true\n"
        "[[textures]]\n"
        "name = \"base_color\"\n"
        "asset = \"tex2d:pack(impostor_test):Base\"\n";

    const char *kAdvancedRecipe =
        "schema = 1\n"
        "name = \"ImpostorTest.Advanced\"\n"
        "domain = \"StandardAdvanced\"\n"
        "[[textures]]\n"
        "name = \"base_color\"\n"
        "asset = \"tex2d:pack(impostor_test):Base\"\n"
        "[[textures]]\n"
        "name = \"normal\"\n"
        "asset = \"tex2d:pack(impostor_test):Normal\"\n"
        "[[textures]]\n"
        "name = \"orm\"\n"
        "asset = \"tex2d:pack(impostor_test):ORM\"\n"
        "[[textures]]\n"
        "name = \"emissive\"\n"
        "asset = \"tex2d:pack(impostor_test):Emissive\"\n";

    const char *kDataBlock =
        "schema = 1\n"
        "name = \"ImpostorTestData\"\n"
        "target = \"PBRSurface\"\n"
        "[[rows]]\n"
        "base_color = [0.5, 1.0, 0.5, 1.0]\n"
        "metallic = 0.5\n"
        "roughness = 0.8\n"
        "normal_scale = 1.0\n"
        "fresnel = 0.25\n";

    const char *kAdvancedDataBlock =
        "schema = 1\n"
        "name = \"ImpostorTestAdvancedData\"\n"
        "target = \"PBRAdvancedSurface\"\n"
        "[[rows]]\n"
        "base_color = [0.5, 1.0, 0.5, 1.0]\n"
        "metallic = 0.5\n"
        "roughness = 0.8\n"
        "normal_scale = 1.0\n"
        "fresnel = 0.25\n"
        "clearcoat = 1.0\n"
        "clearcoat_roughness = 0.2\n";

    bool CountCoverage(const ImpostorChannelImage *base, const ImpostorChannelImage *normal,
                       const ImpostorChannelImage *shaded, const ImpostorChannelImage *emissive,
                       uint32_t &covered)
    {
        covered = 0u;
        if (!base || !normal || !shaded || !emissive)
            return false;
        if (base->rgba.GetCount() != normal->rgba.GetCount()
         || base->rgba.GetCount() != shaded->rgba.GetCount()
         || base->rgba.GetCount() != emissive->rgba.GetCount())
            return false;
        for (int i = 0; i < base->rgba.GetCount(); i += 4)
        {
            const bool c = base->rgba[i + 3] != 0u;
            if ((normal->rgba[i + 3] != 0u) != c || (shaded->rgba[i + 3] != 0u) != c)
                return false;
            if (c) ++covered;
        }
        return true;
    }

    int DiffImageBytes(const ImpostorChannelImage *a, const ImpostorChannelImage *b)
    {
        if (!a || !b || a->rgba.GetCount() != b->rgba.GetCount()) return -1;
        int diff = 0;
        for (int i = 0; i < a->rgba.GetCount(); ++i)
            if (a->rgba[i] != b->rgba[i]) ++diff;
        return diff;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorPbrCaptureGPU"));
    AppFramework app(OS_TEXT("TestImpostorPbrCaptureGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning("[ImpostorPbrCaptureGPU] no Vulkan device; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    GraphicsContext *gc = app.GetECSContext() ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    ok = Check(gc != nullptr, "graphics context") && ok;

    if (ok)
    {
        const OSString dir = OSString(OS_TEXT("build/impostor_test_fixture"));
        ok = Check(hgl::filesystem::MakePath(dir), "create fixture dir") && ok;
        const uint8_t base_pixel[4][4] = {
            {200, 100, 80, 255}, {200, 100, 80, 255}, {200, 100, 80, 255}, {200, 100, 80, 255} };
        const uint8_t normal_pixel[4][4] = {
            {128, 128, 255, 255}, {128, 128, 255, 255}, {128, 128, 255, 255}, {128, 128, 255, 255} };
        const uint8_t orm_pixel[4][4] = {
            {128, 64, 192, 255}, {128, 64, 192, 255}, {128, 64, 192, 255}, {128, 64, 192, 255} };
        const uint8_t emissive_pixel[4][4] = {
            {20, 40, 60, 255}, {20, 40, 60, 255}, {20, 40, 60, 255}, {20, 40, 60, 255} };
        const uint8_t mask_pixel[4][4] = {
            {0, 0, 0, 255}, {255, 255, 255, 255}, {0, 0, 0, 255}, {255, 255, 255, 255} };
        ok = Check(WriteTexture2D(dir + OS_TEXT("/Base.Tex2D"), &base_pixel[0][0]), "write base texture") && ok;
        ok = Check(WriteTexture2D(dir + OS_TEXT("/Normal.Tex2D"), &normal_pixel[0][0]), "write normal texture") && ok;
        ok = Check(WriteTexture2D(dir + OS_TEXT("/ORM.Tex2D"), &orm_pixel[0][0]), "write orm texture") && ok;
        ok = Check(WriteTexture2D(dir + OS_TEXT("/Emissive.Tex2D"), &emissive_pixel[0][0]), "write emissive texture") && ok;
        ok = Check(WriteTexture2D(dir + OS_TEXT("/Mask.Tex2D"), &mask_pixel[0][0]), "write mask texture") && ok;
        ok = Check(WriteTextFile(dir + OS_TEXT("/SyntheticAlpha.recipe.toml"), kAlphaRecipe), "write alpha recipe") && ok;
        ok = Check(WriteTextFile(dir + OS_TEXT("/SyntheticOpaque.recipe.toml"), kOpaqueRecipe), "write opaque recipe") && ok;
        ok = Check(WriteTextFile(dir + OS_TEXT("/SyntheticBlend.recipe.toml"), kBlendRecipe), "write blend recipe") && ok;
        ok = Check(WriteTextFile(dir + OS_TEXT("/SyntheticDither.recipe.toml"), kDitherRecipe), "write dither recipe") && ok;
        ok = Check(WriteTextFile(dir + OS_TEXT("/SyntheticAdvanced.recipe.toml"), kAdvancedRecipe), "write advanced recipe") && ok;
        ok = Check(WriteTextFile(dir + OS_TEXT("/Synthetic.material_data.toml"), kDataBlock), "write material data") && ok;
        ok = Check(WriteTextFile(dir + OS_TEXT("/SyntheticAdvanced.material_data.toml"), kAdvancedDataBlock), "write advanced material data") && ok;

        int64 geometry_size = 0;
        void *geometry_bytes = hgl::filesystem::LoadFileToMemory(
            OS_TEXT("res/model/BasicModel.ModelAsset/BasicModel.0.geometry"), geometry_size, true);
        ok = Check(geometry_bytes && geometry_size > 0, "read fixture geometry") && ok;
        if (geometry_bytes)
        {
            ok = Check(WriteFile(dir + OS_TEXT("/Synthetic.geometry"), geometry_bytes, geometry_size), "write fixture geometry") && ok;
            delete[] static_cast<char *>(geometry_bytes);
        }

        AssetSourceMountConfig mount;
        mount.name = kSourceName;
        mount.root = dir;
        mount.build_index = true;
        mount.load_manifest = false;
        mount.save_manifest = false;
        mount.only_read = true;
        AnsiString mount_error;
        ok = Check(MountAssetSource(mount, &mount_error), "mount fixture source") && ok;

        const asset::AssetSource *source = GetMountedAssetSource(kSourceName);
        const asset::AssetIndexTable *index = source ? source->GetIndexTable() : nullptr;
        asset::AssetID recipe_alpha_id, recipe_opaque_id, recipe_blend_id, recipe_dither_id, recipe_advanced_id, data_id, advanced_data_id, geometry_id;
        ok = Check(FindID(index, asset::AssetType::MaterialRecipe, u8"SyntheticAlpha", recipe_alpha_id), "find alpha recipe id") && ok;
        ok = Check(FindID(index, asset::AssetType::MaterialRecipe, u8"SyntheticOpaque", recipe_opaque_id), "find opaque recipe id") && ok;
        ok = Check(FindID(index, asset::AssetType::MaterialRecipe, u8"SyntheticBlend", recipe_blend_id), "find blend recipe id") && ok;
        ok = Check(FindID(index, asset::AssetType::MaterialRecipe, u8"SyntheticDither", recipe_dither_id), "find dither recipe id") && ok;
        ok = Check(FindID(index, asset::AssetType::MaterialRecipe, u8"SyntheticAdvanced", recipe_advanced_id), "find advanced recipe id") && ok;
        ok = Check(FindID(index, asset::AssetType::MaterialData, u8"Synthetic", data_id), "find material data id") && ok;
        ok = Check(FindID(index, asset::AssetType::MaterialData, u8"SyntheticAdvanced", advanced_data_id), "find advanced material data id") && ok;
        ok = Check(FindID(index, asset::AssetType::Geometry, u8"Synthetic", geometry_id), "find geometry id") && ok;

        if (ok)
        {
            ok = Check(WriteModelPack(OSString(OS_TEXT("build/impostor_test_fixture/SyntheticAlpha.model")), recipe_alpha_id, data_id, geometry_id), "write alpha model") && ok;
            ok = Check(WriteModelPack(OSString(OS_TEXT("build/impostor_test_fixture/SyntheticOpaque.model")), recipe_opaque_id, data_id, geometry_id), "write opaque model") && ok;
            ok = Check(WriteModelPack(OSString(OS_TEXT("build/impostor_test_fixture/SyntheticBlend.model")), recipe_blend_id, data_id, geometry_id), "write blend model") && ok;
            ok = Check(WriteModelPack(OSString(OS_TEXT("build/impostor_test_fixture/SyntheticDither.model")), recipe_dither_id, data_id, geometry_id), "write dither model") && ok;
            ok = Check(WriteModelPack(OSString(OS_TEXT("build/impostor_test_fixture/SyntheticAdvanced.model")), recipe_advanced_id, advanced_data_id, geometry_id), "write advanced model") && ok;
        }

        if (ok)
        {
            ImpostorGenerateSpec spec;
            spec.schema = kImpostorSpecSchema;
            spec.name = "SyntheticPBR";
            spec.mode = ImpostorMaterialMode::PBRSurface;
            spec.views.distribution = ImpostorViewDistribution::LimitedPitchBand;
            spec.views.azimuth_count = 4u;
            spec.views.elevation_count = 3u;
            spec.views.min_elevation_deg = -60.0f;
            spec.views.max_elevation_deg = 60.0f;
            spec.width = 32u;
            spec.height = 32u;
            spec.depth = ImpostorDepthEncoding::Unorm8;
            spec.light_direction[0] = 0.3f;
            spec.light_direction[1] = 0.5f;
            spec.light_direction[2] = 0.8f;
            spec.light_color[0] = 1.0f; spec.light_color[1] = 1.0f; spec.light_color[2] = 1.0f;
            spec.ambient_color[0] = 0.2f; spec.ambient_color[1] = 0.2f; spec.ambient_color[2] = 0.2f;

            AutoDelete<ImpostorCaptureRenderer> renderer(new ImpostorCaptureRenderer(gc));
            ImpostorStatusReason reason = ImpostorStatusReason::None;
            ok = Check(renderer->Initialize(spec, AnsiString(kAlphaModel), &reason), "initialize PBR alpha capture") && ok;
            if (ok)
            {
                ImpostorCaptureData data;
                ok = Check(renderer->CaptureAll(data, &reason), "capture PBR alpha views") && ok;
                ok = Check(data.HasChannel(ImpostorChannel::ShadedColor), "pbr shaded channel") && ok;
                ok = Check(data.HasChannel(ImpostorChannel::BaseColor), "pbr base channel") && ok;
                ok = Check(data.HasChannel(ImpostorChannel::Normal), "pbr normal channel") && ok;
                ok = Check(data.HasChannel(ImpostorChannel::Material), "pbr material channel") && ok;
                ok = Check(data.HasChannel(ImpostorChannel::Emissive), "pbr emissive channel") && ok;
                ok = Check(data.HasChannel(ImpostorChannel::Depth), "pbr depth channel") && ok;

                bool found_lower_normal = false;
                bool found_alpha_hole = false;
                uint32_t total_covered = 0u;
                const int view_count = data.GetViewCount();
                for (int l = 0; l < view_count && ok; ++l)
                {
                    const auto *shaded = data.GetChannel(ImpostorChannel::ShadedColor, l);
                    const auto *base = data.GetChannel(ImpostorChannel::BaseColor, l);
                    const auto *normal = data.GetChannel(ImpostorChannel::Normal, l);
                    const auto *material = data.GetChannel(ImpostorChannel::Material, l);
                    const auto *emissive = data.GetChannel(ImpostorChannel::Emissive, l);
                    const auto *depth = data.GetChannel(ImpostorChannel::Depth, l);
                    uint32_t covered = 0u;
                    ok = Check(CountCoverage(base, normal, shaded, emissive, covered), "channel coverage matches") && ok;
                    total_covered += covered;
                    for (int i = 0; i < base->rgba.GetCount() && ok; i += 4)
                    {
                        const bool c = base->rgba[i + 3] != 0u;
                        if (material->rgba[i + 3] != 255u)
                        {
                            ok = Check(false, "material alpha is constant 1") && ok;
                            break;
                        }
                        if (depth->rgba[i + 3] != 255u || depth->rgba[i + 2] != 0u)
                        {
                            ok = Check(false, "depth B/A contract") && ok;
                            break;
                        }
                        if (!c)
                        {
                            if (depth->rgba[i + 1] != 0u || depth->rgba[i] != 0u)
                            {
                                ok = Check(false, "depth invalid on background") && ok;
                                break;
                            }
                            continue;
                        }
                        if (depth->rgba[i + 1] != 255u)
                        {
                            ok = Check(false, "depth coverage on covered pixel") && ok;
                            break;
                        }
                        if (base->rgba[i] < 90u || base->rgba[i] > 110u ||
                            base->rgba[i + 1] < 90u || base->rgba[i + 1] > 110u ||
                            base->rgba[i + 2] < 30u || base->rgba[i + 2] > 50u)
                        {
                            ok = Check(false, "base color matches texture * factor") && ok;
                            break;
                        }
                        if (material->rgba[i] < 45u || material->rgba[i] > 57u ||
                            material->rgba[i + 1] < 90u || material->rgba[i + 1] > 102u ||
                            material->rgba[i + 2] < 122u || material->rgba[i + 2] > 134u)
                        {
                            ok = Check(false, "material ORM factors match") && ok;
                            break;
                        }
                        if (emissive->rgba[i] < 15u || emissive->rgba[i] > 25u ||
                            emissive->rgba[i + 1] < 35u || emissive->rgba[i + 1] > 45u ||
                            emissive->rgba[i + 2] < 55u || emissive->rgba[i + 2] > 65u)
                        {
                            ok = Check(false, "emissive matches texture") && ok;
                            break;
                        }
                        if (emissive->rgba[i + 3] < 60u || emissive->rgba[i + 3] > 68u)
                        {
                            ok = Check(false, "fresnel encodes in emissive alpha") && ok;
                            break;
                        }
                        const glm::vec3 n((normal->rgba[i] / 255.0f) * 2.0f - 1.0f,
                                          (normal->rgba[i + 1] / 255.0f) * 2.0f - 1.0f,
                                          (normal->rgba[i + 2] / 255.0f) * 2.0f - 1.0f);
                        if (glm::abs(glm::length(n) - 1.0f) > 0.08f)
                        {
                            ok = Check(false, "normal is unit length") && ok;
                            break;
                        }
                        if (n.z < -0.5f) found_lower_normal = true;
                    }
                }
                ok = Check(total_covered > 128u, "alpha synthetic capture has coverage") && ok;
                ok = Check(found_lower_normal, "normal keeps negative Z sign") && ok;

                AutoDelete<ImpostorCaptureRenderer> opaque_renderer(new ImpostorCaptureRenderer(gc));
                ImpostorStatusReason opaque_reason = ImpostorStatusReason::None;
                ok = Check(opaque_renderer->Initialize(spec, AnsiString(kOpaqueModel), &opaque_reason), "initialize opaque fixture") && ok;
                if (ok)
                {
                    ImpostorCaptureData opaque;
                    ok = Check(opaque_renderer->CaptureAll(opaque, &opaque_reason), "capture opaque fixture") && ok;
                    if (ok)
                    {
                        const int vc = data.GetViewCount() < opaque.GetViewCount() ? data.GetViewCount() : opaque.GetViewCount();
                        uint32_t opaque_total = 0u, alpha_total = 0u;
                        for (int l = 0; l < vc; ++l)
                        {
                            const auto *ab = data.GetChannel(ImpostorChannel::BaseColor, l);
                            const auto *ob = opaque.GetChannel(ImpostorChannel::BaseColor, l);
                            for (int i = 0; i < ab->rgba.GetCount(); i += 4)
                            {
                                const bool ac = ab->rgba[i + 3] != 0u;
                                const bool oc = ob->rgba[i + 3] != 0u;
                                if (ac) ++alpha_total;
                                if (oc) ++opaque_total;
                                if (ac && !oc)
                                {
                                    ok = Check(false, "alpha test cannot add coverage") && ok;
                                    break;
                                }
                                if (!ac && oc)
                                {
                                    found_alpha_hole = true;
                                    const auto *ad = data.GetChannel(ImpostorChannel::Depth, l);
                                    if (ad->rgba[i + 1] != 0u)
                                    {
                                        ok = Check(false, "alpha-tested hole has invalid depth") && ok;
                                        break;
                                    }
                                }
                            }
                        }
                        ok = Check(alpha_total > 64u && opaque_total > alpha_total, "alpha mask removes covered pixels") && ok;
                        ok = Check(found_alpha_hole, "alpha test produces hollow pixels") && ok;
                    }
                }

                ImpostorGenerateSpec lit = spec;
                lit.depth = ImpostorDepthEncoding::None;
                lit.light_color[0] = 0.2f; lit.light_color[1] = 0.4f; lit.light_color[2] = 1.0f;
                AutoDelete<ImpostorCaptureRenderer> lit_renderer(new ImpostorCaptureRenderer(gc));
                ImpostorStatusReason lit_reason = ImpostorStatusReason::None;
                ok = Check(lit_renderer->Initialize(lit, AnsiString(kAlphaModel), &lit_reason), "initialize lit PBR capture") && ok;
                if (ok)
                {
                    ImpostorCaptureData lit_data;
                    ok = Check(lit_renderer->CaptureAll(lit_data, &lit_reason), "capture lit PBR") && ok;
                    ok = Check(!lit_data.HasChannel(ImpostorChannel::Depth), "PBR depth optional off") && ok;
                    uint64_t shaded_diff = 0u;
                    bool base_same = true;
                    bool normal_same = true;
                    const int lit_views = data.GetViewCount() < lit_data.GetViewCount()
                                        ? data.GetViewCount() : lit_data.GetViewCount();
                    for (int l = 0; l < lit_views; ++l)
                    {
                        const uint64_t layer_diff = DiffImageBytes(
                            data.GetChannel(ImpostorChannel::ShadedColor, l),
                            lit_data.GetChannel(ImpostorChannel::ShadedColor, l));
                        shaded_diff += layer_diff;
                        if (DiffImageBytes(data.GetChannel(ImpostorChannel::BaseColor, l),
                                           lit_data.GetChannel(ImpostorChannel::BaseColor, l)) != 0)
                            base_same = false;
                        if (DiffImageBytes(data.GetChannel(ImpostorChannel::Normal, l),
                                           lit_data.GetChannel(ImpostorChannel::Normal, l)) != 0)
                            normal_same = false;
                    }
                    GLogInfo("[ImpostorPbrCaptureGPU] lit shaded diff across %d views = %llu",
                             lit_views, static_cast<unsigned long long>(shaded_diff));
                    ok = Check(shaded_diff > 16u, "PBR shaded responds to light") && ok;
                    ok = Check(base_same, "PBR base unaffected by capture light") && ok;
                    ok = Check(normal_same, "PBR normal unaffected by capture light") && ok;
                }
            }

            if (ok)
            {
                AutoDelete<ImpostorCaptureRenderer> blend_renderer(new ImpostorCaptureRenderer(gc));
                ImpostorStatusReason blend_reason = ImpostorStatusReason::None;
                ok = !blend_renderer->Initialize(spec, AnsiString("build/impostor_test_fixture/SyntheticBlend.model"), &blend_reason) && ok;
                ok = Check(blend_reason == ImpostorStatusReason::UnsupportedMaterial, "alpha blend rejected with reason") && ok;

                AutoDelete<ImpostorCaptureRenderer> dither_renderer(new ImpostorCaptureRenderer(gc));
                ImpostorStatusReason dither_reason = ImpostorStatusReason::None;
                ok = !dither_renderer->Initialize(spec, AnsiString("build/impostor_test_fixture/SyntheticDither.model"), &dither_reason) && ok;
                ok = Check(dither_reason == ImpostorStatusReason::UnsupportedMaterial, "dither rejected with reason") && ok;

                // I36: advanced PBR fields are rejected by strict policy and only accepted
                // when explicit_approximate is selected; the published channel still encodes
                // the base PBR scalars with valid coverage.
                ImpostorStatusReason adv_strict_reason = ImpostorStatusReason::None;
                AutoDelete<ImpostorCaptureRenderer> adv_strict(new ImpostorCaptureRenderer(gc));
                ok = !adv_strict->Initialize(spec, AnsiString("build/impostor_test_fixture/SyntheticAdvanced.model"), &adv_strict_reason) && ok;
                ok = Check(adv_strict_reason == ImpostorStatusReason::UnsupportedMaterial,
                           "advanced PBR strict policy rejects approximation") && ok;

                ImpostorGenerateSpec adv_spec = spec;
                adv_spec.material_policy = ImpostorMaterialPolicy::ExplicitApproximate;
                ImpostorStatusReason adv_reason = ImpostorStatusReason::None;
                AutoDelete<ImpostorCaptureRenderer> adv_renderer(new ImpostorCaptureRenderer(gc));
                ok = Check(adv_renderer->Initialize(adv_spec, AnsiString("build/impostor_test_fixture/SyntheticAdvanced.model"), &adv_reason),
                           "advanced PBR explicit_approximate initializes") && ok;
                if (ok)
                {
                    ImpostorCaptureData adv_data;
                    ok = Check(adv_renderer->CaptureAll(adv_data, &adv_reason), "advanced PBR capture completes") && ok;
                    uint32_t adv_covered = 0u;
                    const auto *ab = adv_data.GetChannel(ImpostorChannel::BaseColor, 0);
                    const auto *am = adv_data.GetChannel(ImpostorChannel::Material, 0);
                    if (ab && am)
                    {
                        for (int i = 0; i < ab->rgba.GetCount(); i += 4)
                        {
                            if (ab->rgba[i + 3] == 0u)
                                continue;
                            ++adv_covered;
                            if (am->rgba[i + 3] != 255u)
                            {
                                ok = Check(false, "advanced approximates material alpha constant") && ok;
                                break;
                            }
                        }
                    }
                    ok = Check(adv_covered > 64u, "advanced PBR explicit_approximate keeps coverage") && ok;
                }
            }

            if (ok)
            {
                ImpostorGenerateSpec flight = spec;
                flight.name = "FlightHelmetPBR";
                flight.views.distribution = ImpostorViewDistribution::UpperHemisphere;
                flight.views.azimuth_count = 4u;
                flight.views.elevation_count = 2u;
                flight.width = 64u;
                flight.height = 64u;
                flight.depth = ImpostorDepthEncoding::Unorm8;
                AutoDelete<ImpostorCaptureRenderer> flight_renderer(new ImpostorCaptureRenderer(gc));
                ImpostorStatusReason flight_reason = ImpostorStatusReason::None;
                ok = Check(flight_renderer->Initialize(flight, AnsiString("pack(res):FlightHelmet.ModelAsset/FlightHelmet.model"), &flight_reason),
                           "initialize FlightHelmet PBR capture") && ok;
                if (ok)
                {
                    ImpostorCaptureData flight_data;
                    ok = Check(flight_renderer->CaptureAll(flight_data, &flight_reason), "capture FlightHelmet PBR") && ok;
                    ok = Check(flight_data.HasChannel(ImpostorChannel::BaseColor) &&
                               flight_data.HasChannel(ImpostorChannel::Normal) &&
                               flight_data.HasChannel(ImpostorChannel::Material) &&
                               flight_data.HasChannel(ImpostorChannel::Emissive) &&
                               flight_data.HasChannel(ImpostorChannel::Depth), "FlightHelmet PBR channels present") && ok;
                    uint32_t covered = 0u;
                    const auto *b = flight_data.GetChannel(ImpostorChannel::BaseColor, 0);
                    if (b) for (int i = 3; i < b->rgba.GetCount(); i += 4) if (b->rgba[i] != 0u) ++covered;
                    ok = Check(covered > 64u, "FlightHelmet PBR coverage") && ok;
                }
            }
        }

        UnmountAssetSource(AnsiString(kSourceName));
    }

    ok = Check(app.Close().IsTerminalSuccess(), "application close") && ok;
    GLogInfo(u8"[ImpostorPbrCaptureGPU] %s", ok ? u8"PASSED" : u8"FAILED");
    return ok ? 0 : 1;
}

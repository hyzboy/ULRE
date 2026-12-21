// TestModelDependencyExtractor — MDL4 判据：从二进制模型包抽取 AssetID 依赖
//
// 全部用内存里现搓的 MDL4 包与配方文本，不读盘、不建设备。

#include <hgl/scene/vulkan/assets/AssetLoadGraph.h>
#include <hgl/scene/vulkan/assets/ModelDependencyExtractor.h>
#include <hgl/scene/mesh/ModelPackFormat.h>
#include <hgl/scene/mesh/ModelPackView.h>
#include <hgl/scene/mesh/ModelPackWriter.h>
#include <hgl/math/geometry/BoundingVolumes.h>
#include <hgl/asset/generated/MaterialRecipeSerialize.gen.h>
#include <hgl/serialize/FlatCodec.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstring>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::asset;
using namespace hgl::mtl;
using namespace hgl::scene;
using namespace hgl::scene::modelpack;

namespace
{
    /// 按 MDL4 布局把若干表串成 payload，并在末尾追加表目录
    struct PayloadBuilder
    {
        ValueArray<uint8_t>        bytes;
        ValueArray<ModelTableDesc> dir;

        void AddTable(ModelTableType type, const void *data, uint32_t size, uint32_t stride = 0)
        {
            while(bytes.GetCount() % 8)
                bytes.Add(static_cast<uint8_t>(0));

            ModelTableDesc desc;
            desc.type   = static_cast<uint32_t>(type);
            desc.offset = static_cast<uint32_t>(bytes.GetCount());
            desc.size   = size;
            desc.stride = stride;

            if (size > 0)
                bytes.Add(reinterpret_cast<const uint8_t *>(data), static_cast<int>(size));
            dir.Add(desc);
        }

        /// 追加目录，填好包头里与目录相关的三个字段
        void Finish(ModelPackHeader &header)
        {
            while (bytes.GetCount() % 4)
                bytes.Add(static_cast<uint8_t>(0));
            header.dir_offset = static_cast<uint32_t>(bytes.GetCount());
            header.dir_count  = static_cast<uint32_t>(dir.GetCount());

            bytes.Add(reinterpret_cast<const uint8_t *>(dir.GetData()),
                      static_cast<int>(dir.GetCount() * static_cast<int>(sizeof(ModelTableDesc))));

            header.payload_size = static_cast<uint32_t>(bytes.GetCount());
        }

        const void *Data() const { return bytes.GetData(); }
        uint32_t    Size() const { return static_cast<uint32_t>(bytes.GetCount()); }
    };

    void InitHeader(ModelPackHeader &header, uint32_t materials, uint32_t primitives)
    {
        std::memset(&header, 0, sizeof(header));
        header.magic          = kModelPackV4Magic;
        header.version_major  = kModelPackVersionMajor;
        header.version_minor  = kModelPackVersionMinor;
        header.flags          = kModelPackFlagLittleEndian;
        header.model_name_index = -1;
        header.material_count = materials;
        header.primitive_count = primitives;
        header.node_count = 1;
        header.root_count = 1;
        header.geometry_count = 1;
    }

    AssetID TestID(const char *text)
    {
        AssetID id;
        AssetID::Parse(text, id);
        return id;
    }

    /// 完整合法的 MDL4 最小包：2 材质 + 2 图元共享 1 几何。
    bool BuildModelPack(PayloadBuilder &builder, ModelPackHeader &header,
                        bool with_skin_anim_refs = false)
    {
        PackedMaterial mats[2];
        std::memset(mats, 0, sizeof(mats));
        mats[0].original_index = 0; mats[0].name_index = -1;
        mats[0].recipe_id = PackAssetID(TestID("11111111111171118000000000000001"));
        mats[0].data_id = PackAssetID(TestID("22222222222272228000000000000002"));
        mats[0].data_row = 0;
        mats[1].original_index = 1; mats[1].name_index = -1;
        mats[1].recipe_id = PackAssetID(TestID("33333333333373338000000000000003"));
        mats[1].data_id = PackAssetID(TestID("22222222222272228000000000000002"));
        mats[1].data_row = 1;

        PackedPrimitive prims[2];
        std::memset(prims, 0, sizeof(prims));
        prims[0].geometry_index = 0; prims[0].material_index = 0;
        prims[1].geometry_index = 0; prims[1].material_index = 1;

        PackedGeometry geo{};
        geo.original_index = 0;
        geo.geometry_id = PackAssetID(TestID("44444444444474448000000000000004"));

        uint8_t name_table[4] = {};
        PackedNode node{};
        node.name_index = -1; node.trs_index = -1; node.bounds_index = -1;
        node.primitive_count = 2;
        int32_t node_prim[2] = { 0, 1 };
        int32_t root = 0;

        InitHeader(header, 2, 2);
        builder.AddTable(ModelTableType::NameTable, name_table, sizeof(name_table));
        builder.AddTable(ModelTableType::NodeTable, &node, sizeof(node), sizeof(PackedNode));
        builder.AddTable(ModelTableType::NodePrimIndex, node_prim, sizeof(node_prim), sizeof(int32_t));
        builder.AddTable(ModelTableType::NodeChildIndex, nullptr, 0, sizeof(int32_t));
        builder.AddTable(ModelTableType::RootIndex, &root, sizeof(root), sizeof(int32_t));
        builder.AddTable(ModelTableType::TRSTable, nullptr, 0, sizeof(PackedTRS));
        builder.AddTable(ModelTableType::BoundsTable, nullptr, 0, sizeof(hgl::math::BoundingVolumesData));
        builder.AddTable(ModelTableType::MaterialTable, mats, sizeof(mats), sizeof(PackedMaterial));
        builder.AddTable(ModelTableType::PrimitiveTable, prims, sizeof(prims), sizeof(PackedPrimitive));
        builder.AddTable(ModelTableType::GeometryTable, &geo, sizeof(geo), sizeof(PackedGeometry));
        builder.AddTable(ModelTableType::StringPool, nullptr, 0, 1);
        if (with_skin_anim_refs)
        {
            PackedSkeletonRef skel{};
            skel.name_index = -1;
            skel.skeleton_root_node = 0;
            skel.skeleton_id = PackAssetID(TestID("55555555555575558000000000000005"));
            PackedAnimRef anim{};
            anim.name_index = -1;
            anim.flags = 0;
            anim.anim_id = PackAssetID(TestID("66666666666676668000000000000006"));
            builder.AddTable(ModelTableType::SkeletonAssetTable, &skel, sizeof(skel), sizeof(PackedSkeletonRef));
            builder.AddTable(ModelTableType::AnimAssetTable, &anim, sizeof(anim), sizeof(PackedAnimRef));
        }
        builder.Finish(header);
        return true;
    }

    bool TestModelPackWriter()
    {
        ModelPackWriter writer;
        const uint32_t empty_name_table = 0;
        if (!writer.AddTable(ModelTableType::NameTable, &empty_name_table, sizeof(empty_name_table), 0)
            || !writer.AddTable(ModelTableType::NodeTable, nullptr, 0, sizeof(PackedNode))
            || !writer.AddTable(ModelTableType::NodePrimIndex, nullptr, 0, sizeof(int32_t))
            || !writer.AddTable(ModelTableType::NodeChildIndex, nullptr, 0, sizeof(int32_t))
            || !writer.AddTable(ModelTableType::RootIndex, nullptr, 0, sizeof(int32_t))
            || !writer.AddTable(ModelTableType::TRSTable, nullptr, 0, sizeof(PackedTRS))
            || !writer.AddTable(ModelTableType::BoundsTable, nullptr, 0, sizeof(hgl::math::BoundingVolumesData))
            || !writer.AddTable(ModelTableType::PrimitiveTable, nullptr, 0, sizeof(PackedPrimitive))
            || !writer.AddTable(ModelTableType::MaterialTable, nullptr, 0, sizeof(PackedMaterial))
            || !writer.AddTable(ModelTableType::GeometryTable, nullptr, 0, sizeof(PackedGeometry))
            || !writer.AddTable(ModelTableType::StringPool, nullptr, 0, 1))
            return false;

        ModelPackHeader header{};
        ValueArray<uint8_t> payload;
        AnsiString error;
        if (!writer.Build(ModelPackWriteInfo{}, header, payload, &error))
        {
            GLogError(u8"ModelPackWriter 构建失败: %s", error.c_str());
            return false;
        }

        ModelPackView view;
        ModelPackDiagnostic diag;
        if (!ParseModelPack(&header, sizeof(header), payload.GetData(),
                            static_cast<uint32_t>(payload.GetCount()), view, &diag))
        {
            GLogError(u8"ModelPackWriter 产物解析失败: %s", GetModelPackErrorName(diag.code));
            return false;
        }
        if (view.header.magic != kModelPackV4Magic
            || sizeof(PackedGeometry) != 20
            || sizeof(PackedMaterial) != 44)
            return false;

        ModelPackWriter incomplete;
        if (incomplete.Build(ModelPackWriteInfo{}, header, payload, &error))
            return false;
        ModelPackWriter duplicate;
        if (!duplicate.AddTable(ModelTableType::NameTable, &empty_name_table,
                                sizeof(empty_name_table), 0)
            || duplicate.AddTable(ModelTableType::NameTable, &empty_name_table,
                                  sizeof(empty_name_table), 0))
            return false;
        return true;
    }

    int CountKind(const AssetLoadGraph &graph, const AssetDepKey &root, AssetDepKind kind)
    {
        int count = 0;
        const AssetDepEdge *edges = graph.GetDependencies(root);

        if(!edges)
            return 0;

        const int total = graph.GetDependencyCount(root);

        for(int i = 0; i < total; i++)
            if(edges[i].kind == kind)
                count++;

        return count;
    }

    bool TestModelIDDependencies()
    {
        PayloadBuilder  builder;
        ModelPackHeader header;

        if(!BuildModelPack(builder, header))
            return false;

        AssetLoadGraph graph;
        int edges = -1;
        ManagedArray<ModelMaterialEntry> materials;

        if(!ExtractModelDependencies(&header, sizeof(header), builder.Data(), builder.Size(),
                                     AnsiString("ABeautifulGame.ModelAsset/"),
                                     AnsiString("ABeautifulGame.ModelAsset/ABeautifulGame.model"),
                                     graph, &edges, &materials))
        {
            GLogError(u8"提取依赖失败");
            return false;
        }

        // 1 geometry + 2 recipe + 1 shared material_data block.
        if(edges != 4 || materials.GetCount() != 2)
        {
            GLogError(u8"边数/材质行数不符：edges=%d materials=%d", edges, materials.GetCount());
            return false;
        }

        AssetDepKey root;
        NormalizeAssetRef(AnsiString("ABeautifulGame.ModelAsset/ABeautifulGame.model"),
                          asset::AssetType::Model, root);

        if(CountKind(graph, root, AssetDepKind::MaterialRecipe) != 2
           || CountKind(graph, root, AssetDepKind::Geometry) != 1
           || CountKind(graph, root, AssetDepKind::MaterialData) != 1)
        {
            GLogError(u8"依赖种类分布不符");
            return false;
        }

        const AssetDepEdge *list = graph.GetDependencies(root);
        bool found_lit = false;
        for(int i = 0; i < edges; ++i)
            if(list[i].kind == AssetDepKind::MaterialRecipe
             && std::strcmp(list[i].target.path, "11111111111171118000000000000001") == 0)
                found_lit = true;
        if(!found_lit)
        {
            GLogError(u8"显式 recipe 依赖身份不符");
            return false;
        }

        const ModelMaterialEntry *m0 = materials[0];
        const ModelMaterialEntry *m1 = materials[1];
        if(!m0 || !m1 || m0->recipe_id.ToString() != "11111111111171118000000000000001"
         || m1->recipe_id.ToString() != "33333333333373338000000000000003"
         || m0->data_id.ToString() != "22222222222272228000000000000002"
         || m0->data_row != 0 || m1->data_row != 1)
        {
            GLogError(u8"显式材质绑定信息不符");
            return false;
        }

        if(!ExtractModelDependencies(&header, sizeof(header), builder.Data(), builder.Size(),
                                     AnsiString("ABeautifulGame.ModelAsset/"),
                                     AnsiString("ABeautifulGame.ModelAsset/ABeautifulGame.model"),
                                     graph, &edges)
           || edges != 4 || graph.GetDependencyCount(root) != 4)
        {
            GLogError(u8"重复提取导致依赖累加");
            return false;
        }

        return true;
    }

    bool TestSkeletonAnimationAssetRefs()
    {
        PayloadBuilder builder;
        ModelPackHeader header;
        if (!BuildModelPack(builder, header, true))
            return false;

        ModelPackView view;
        ModelPackDiagnostic diag;
        if (!ParseModelPack(&header, sizeof(header), builder.Data(), builder.Size(), view, &diag))
        {
            GLogError(u8"表 55/56 合法包解析失败: %s", GetModelPackErrorName(diag.code));
            return false;
        }
        if (view.skeleton_ref_count != 1 || view.anim_ref_count != 1
            || !view.skeleton_refs || !view.anim_refs
            || UnpackAssetID(view.skeleton_refs[0].skeleton_id).ToString() != "55555555555575558000000000000005"
            || UnpackAssetID(view.anim_refs[0].anim_id).ToString() != "66666666666676668000000000000006")
        {
            GLogError(u8"表 55/56 引用内容不符");
            return false;
        }

        AssetLoadGraph graph;
        int edges = -1;
        if (!ExtractModelDependencies(&header, sizeof(header), builder.Data(), builder.Size(),
                                      AnsiString("m/"), AnsiString("m/model.model"),
                                      graph, &edges)
            || edges != 6)
        {
            GLogError(u8"骨架/动画依赖边提取失败 edges=%d", edges);
            return false;
        }
        AssetDepKey root;
        NormalizeAssetRef(AnsiString("m/model.model"), asset::AssetType::Model, root);
        if (CountKind(graph, root, AssetDepKind::Skeleton) != 1
            || CountKind(graph, root, AssetDepKind::Animation) != 1)
        {
            GLogError(u8"骨架/动画依赖种类不符");
            return false;
        }

        // 坏 ID / 非法 flags 必须被拒绝。
        ValueArray<uint8_t> payload;
        payload.Add(reinterpret_cast<const uint8_t *>(builder.Data()), static_cast<int>(builder.Size()));
        const ModelTableDesc *dir = FindTableDesc(
            reinterpret_cast<const ModelTableDesc *>(payload.GetData() + header.dir_offset),
            header.dir_count, ModelTableType::SkeletonAssetTable);
        if (!dir)
            return false;
        PackedSkeletonRef *skel = reinterpret_cast<PackedSkeletonRef *>(payload.GetData() + dir->offset);
        const PackedAssetID saved_skel = skel->skeleton_id;
        skel->skeleton_id = PackedAssetID{};
        if (ParseModelPack(&header, sizeof(header), payload.GetData(),
                           static_cast<uint32_t>(payload.GetCount()), view, &diag)
            || diag.code != ModelPackError::BadExtension)
            return false;
        skel->skeleton_id = saved_skel;

        const ModelTableDesc *adir = FindTableDesc(
            reinterpret_cast<const ModelTableDesc *>(payload.GetData() + header.dir_offset),
            header.dir_count, ModelTableType::AnimAssetTable);
        if (!adir)
            return false;
        PackedAnimRef *anim = reinterpret_cast<PackedAnimRef *>(payload.GetData() + adir->offset);
        const PackedAssetID saved_anim = anim->anim_id;
        anim->anim_id = PackedAssetID{};
        if (ParseModelPack(&header, sizeof(header), payload.GetData(),
                           static_cast<uint32_t>(payload.GetCount()), view, &diag)
            || diag.code != ModelPackError::BadExtension)
            return false;
        anim->anim_id = saved_anim;
        const uint32_t saved_flags = anim->flags;
        anim->flags = 1;
        if (ParseModelPack(&header, sizeof(header), payload.GetData(),
                           static_cast<uint32_t>(payload.GetCount()), view, &diag)
            || diag.code != ModelPackError::BadExtension)
            return false;
        anim->flags = saved_flags;
        return true;
    }

    bool TestMDL3Rejected()
    {
        PayloadBuilder builder;
        ModelPackHeader header;
        BuildModelPack(builder, header);

        // MDL3 packs are rejected without a compatibility reader.
        ModelPackHeader old = header;
        old.magic = 0x334C444Du;
        AssetLoadGraph graph;
        ModelPackDiagnostic diag;
        ModelPackView view;
        if(ParseModelPack(&old, sizeof(old), builder.Data(), builder.Size(), view, &diag)
         || diag.code != ModelPackError::BadMagic)
        {
            GLogError(u8"MDL3 包应返回 BadMagic");
            return false;
        }
        if(ExtractModelDependencies(&old, sizeof(old), builder.Data(), builder.Size(),
                                    AnsiString("m/"), AnsiString("m/s.model"), graph, nullptr))
            return false;

        // Reserved pre-extension table ids are invalid in MDL4.
        ValueArray<uint8_t> dummy;
        dummy.Add(static_cast<uint8_t>(0));
        PayloadBuilder bad;
        ModelPackHeader bad_header;
        InitHeader(bad_header, 0, 0);
        bad.AddTable(static_cast<ModelTableType>(12), dummy.GetData(), 1);
        bad.Finish(bad_header);
        if(ParseModelPack(&bad_header, sizeof(bad_header), bad.Data(), bad.Size(), view, &diag)
         || diag.code != ModelPackError::BadExtension)
        {
            GLogError(u8"MDL4 保留表 ID 12 应被拒绝");
            return false;
        }
        return true;
    }

    bool TestParserRejectsCorruption()
    {
        PayloadBuilder base;
        ModelPackHeader header;
        BuildModelPack(base, header);

        ValueArray<uint8_t> payload;
        payload.Add(reinterpret_cast<const uint8_t *>(base.Data()), static_cast<int>(base.Size()));
        ModelPackView view;
        ModelPackDiagnostic diag;

        auto expect_fail = [&](ModelPackError expected) -> bool
        {
            if(ParseModelPack(&header, sizeof(header), payload.GetData(),
                              static_cast<uint32_t>(payload.GetCount()), view, &diag))
                return false;
            return expected == ModelPackError::Ok || diag.code == expected;
        };

        // payload_size lie
        ModelPackHeader lie = header;
        lie.payload_size += 4;
        if(ParseModelPack(&lie, sizeof(lie), payload.GetData(), static_cast<uint32_t>(payload.GetCount()), view, &diag))
            return false;

        // directory duplicate table
        ModelTableDesc *dir = reinterpret_cast<ModelTableDesc *>(payload.GetData() + header.dir_offset);
        dir[1].type = dir[0].type;
        if(!expect_fail(ModelPackError::DuplicateTable))
            return false;
        dir[1].type = static_cast<uint32_t>(ModelTableType::NodeTable);

        // table range overflow
        const uint32_t saved_off = dir[1].offset;
        dir[1].offset = 0xFFFFFFF0u;
        if(!expect_fail(ModelPackError::BadTableRange))
            return false;
        dir[1].offset = saved_off;

        // bad stride
        const uint32_t saved_stride = dir[1].stride;
        dir[1].stride += 4;
        if(!expect_fail(ModelPackError::BadStride))
            return false;
        dir[1].stride = saved_stride;

        // primitive geometry index out of range
        const ModelTableDesc *prim_td = FindTableDesc(dir, header.dir_count, ModelTableType::PrimitiveTable);
        ModelTableDesc *mut_dir = dir;
        for(uint32_t i = 0; i < header.dir_count; ++i)
            if(mut_dir[i].type == static_cast<uint32_t>(ModelTableType::PrimitiveTable))
                prim_td = &mut_dir[i];
        PackedPrimitive *prims = reinterpret_cast<PackedPrimitive *>(payload.GetData() + prim_td->offset);
        const int32_t saved_geo = prims[0].geometry_index;
        prims[0].geometry_index = 7;
        if(!expect_fail(ModelPackError::BadIndex))
            return false;
        prims[0].geometry_index = saved_geo;

        // Geometry IDs are required and validated independently from primitive indices.
        ModelTableDesc *geo_td = nullptr;
        for(uint32_t i = 0; i < header.dir_count; ++i)
            if(mut_dir[i].type == static_cast<uint32_t>(ModelTableType::GeometryTable))
                geo_td = &mut_dir[i];
        if(!geo_td)
            return false;
        PackedGeometry *geos = reinterpret_cast<PackedGeometry *>(payload.GetData() + geo_td->offset);
        const PackedAssetID saved_geometry_id = geos[0].geometry_id;
        geos[0].geometry_id = PackedAssetID{};
        if(!expect_fail(ModelPackError::BadGeometry))
            return false;
        geos[0].geometry_id = saved_geometry_id;

        // material data row without data ID
        ModelTableDesc *mat_td = &mut_dir[0];
        for(uint32_t i = 0; i < header.dir_count; ++i)
            if(mut_dir[i].type == static_cast<uint32_t>(ModelTableType::MaterialTable))
                mat_td = &mut_dir[i];
        PackedMaterial *mats = reinterpret_cast<PackedMaterial *>(payload.GetData() + mat_td->offset);
        const PackedAssetID saved_data_id = mats[0].data_id;
        mats[0].data_id = PackedAssetID{};
        if(!expect_fail(ModelPackError::BadMaterial))
            return false;
        mats[0].data_id = saved_data_id;
        const int32_t saved_data_row = mats[0].data_row;
        mats[0].data_row = -1;
        if(!expect_fail(ModelPackError::BadMaterial))
            return false;
        mats[0].data_row = saved_data_row;

        const PackedAssetID saved_recipe_id = mats[0].recipe_id;
        mats[0].recipe_id = PackedAssetID{};
        if(!expect_fail(ModelPackError::BadMaterial))
            return false;
        mats[0].recipe_id = saved_recipe_id;

        // unknown optional extension is accepted when its range is valid
        ValueArray<ModelTableDesc> expanded;
        expanded.Add(dir, static_cast<int>(header.dir_count));
        ModelTableDesc unknown{};
        unknown.type = 99;
        unknown.offset = 0;
        unknown.size = 1;
        unknown.stride = 0;
        expanded.Add(unknown);
        ValueArray<uint8_t> with_dir = payload;
        ModelPackHeader with_header = header;
        const uint64_t old_dir_bytes = static_cast<uint64_t>(header.dir_count) * sizeof(ModelTableDesc);
        const uint32_t new_dir_bytes = static_cast<uint32_t>((header.dir_count + 1) * sizeof(ModelTableDesc));
        // Rebuild payload with an extended directory at dir_offset by shifting? Simpler append a new payload.
        // Tables remain at their old offsets; place new directory after the old payload.
        const uint32_t table_region_size = header.dir_offset;
        ValueArray<uint8_t> rebuilt;
        rebuilt.Add(payload.GetData(), static_cast<int>(table_region_size));
        while(rebuilt.GetCount() % 4) rebuilt.Add(static_cast<uint8_t>(0));
        const uint32_t new_dir_off = static_cast<uint32_t>(rebuilt.GetCount());
        rebuilt.Add(reinterpret_cast<const uint8_t *>(expanded.GetData()),
                    static_cast<int>(expanded.GetCount() * sizeof(ModelTableDesc)));
        with_header.dir_offset = new_dir_off;
        with_header.dir_count = static_cast<uint32_t>(expanded.GetCount());
        with_header.payload_size = static_cast<uint32_t>(rebuilt.GetCount());
        (void)old_dir_bytes; (void)new_dir_bytes; (void)with_dir;
        if(!ParseModelPack(&with_header, sizeof(with_header), rebuilt.GetData(),
                           static_cast<uint32_t>(rebuilt.GetCount()), view, &diag))
        {
            GLogError(u8"未知可选扩展不应被拒绝：%s", GetModelPackErrorName(diag.code));
            return false;
        }
        return true;
    }

    bool TestBrokenPackRejected()
    {
        PayloadBuilder  builder;
        ModelPackHeader header;

        // 缺 StringPool 的包不是「零依赖」，而是坏包
        PackedMaterial mat;
        std::memset(&mat, 0, sizeof(mat));

        InitHeader(header, 1, 0);
        builder.AddTable(ModelTableType::MaterialTable, &mat, sizeof(mat));
        builder.Finish(header);

        AssetLoadGraph graph;

        if(ExtractModelDependencies(&header, sizeof(header), builder.Data(), builder.Size(),
                                    AnsiString(), AnsiString("s.model"), graph, nullptr))
        {
            GLogError(u8"缺 StringPool 的包应判失败");
            return false;
        }

        // 载荷长度撒谎同样要判失败
        PayloadBuilder  builder2;
        ModelPackHeader header2;
        InitHeader(header2, 0, 0);
        builder2.Finish(header2);
        header2.payload_size += 4096;

        if(ExtractModelDependencies(&header2, sizeof(header2), builder2.Data(), builder2.Size(),
                                    AnsiString(), AnsiString("s.model"), graph, nullptr))
        {
            GLogError(u8"载荷长度越界应判失败");
            return false;
        }

        // 魔数不对
        ModelPackHeader bad;
        std::memset(&bad, 0, sizeof(bad));
        bad.magic = 0x12345678u;
        bad.version_major = 2;

        if(ExtractModelDependencies(&bad, sizeof(bad), builder2.Data(), builder2.Size(),
                                    AnsiString(), AnsiString("s.model"), graph, nullptr))
        {
            GLogError(u8"魔数不符应判失败");
            return false;
        }

        return true;
    }

    constexpr char kRecipeWithDeps[] =
        "schema = 1\n"
        "name = \"Test.Dep\"\n"
        "domain = \"UnlitTexture\"\n"
        "\n"
        "[transform]\n"
        "source = \"Vec2Position\"\n"
        "mapping = \"LiftXY_XY0\"\n"
        "orientation = \"World\"\n"
        "scale = \"World\"\n"
        "projection = \"OrthoViewport\"\n"
        "\n"
        "[[textures]]\n"
        "name = \"base_color\"\n"
        "asset = \"ABeautifulGame.Chessboard_base.Tex2D\"\n"
        "\n"
        "[[textures]]\n"
        "name = \"normal\"\n"
        "asset = \"ABeautifulGame.Chessboard_normal.Tex2D\"\n"
        "\n"
        "[[textures]]\n"
        "name = \"orm\"\n"
        "asset = \"texfile:direct/from/bytes.Tex2D\"\n";

    bool TestRecipeDependencies()
    {
        AssetLoadGraph graph;
        int edges = -1;

        if(!ExtractRecipeDependencies(kRecipeWithDeps, static_cast<int>(std::strlen(kRecipeWithDeps)),
                                      AnsiString("ABeautifulGame.ModelAsset/"),
                                      AnsiString("ABeautifulGame.ModelAsset/LoadModel.Chess.Chessboard.recipe.toml"),
                                      graph, &edges))
        {
            GLogError(u8"配方依赖提取失败");
            return false;
        }

        // 只有前两条是包内路径；`texfile:` 是运行期直接取字节的资源 ID
        if(edges != 2)
        {
            GLogError(u8"配方依赖边数不符，期望 2 实际 %d", edges);
            return false;
        }

        AssetDepKey root;
        NormalizeAssetRef(AnsiString("ABeautifulGame.ModelAsset/LoadModel.Chess.Chessboard.recipe.toml"),
                          asset::AssetType::MaterialRecipe, root);

        const AssetDepEdge *list = graph.GetDependencies(root);

        if(!list || std::strcmp(list[0].target.path,
                                "abeautifulgame.modelasset/abeautifulgame.chessboard_base") != 0
                 || list[0].kind != AssetDepKind::Texture)
        {
            GLogError(u8"配方纹理依赖身份不符");
            return false;
        }

        // 闭包：配方 → 2 张贴图，且贴图排在配方之前
        AssetDepKey scene_root;
        NormalizeAssetRef(AnsiString("ABeautifulGame.ModelAsset/ABeautifulGame.model"),
                          asset::AssetType::Model, scene_root);

        AssetDepEdge scene_edge;
        scene_edge.target = root;
        scene_edge.kind   = AssetDepKind::MaterialRecipe;
        graph.SetDependencies(scene_root, &scene_edge, 1);

        ValueArray<AssetDepKey> closure;

        if(!graph.SolveClosure(scene_root, closure) || closure.GetCount() != 3)
        {
            GLogError(u8"场景 → 配方 → 纹理 的闭包数量不符，实际 %d", closure.GetCount());
            return false;
        }

        for(int i = 0; i < closure.GetCount(); i++)
            if(closure[i].MakeId() == root.MakeId())
            {
                if(i != closure.GetCount() - 1)
                {
                    GLogError(u8"拓扑序错误：配方应排在它依赖的纹理之后");
                    return false;
                }
            }

        return true;
    }

    bool TestFlatRecipeDependencies()
    {
        MaterialRecipeSpec spec;
        spec.schema = 1;
        spec.name = "Recipe.IDs";
        spec.parent = "rcp:pack(res):id:55555555555575558000000000000005";
        RecipeTextureSpec *texture = spec.textures.Create();
        if (!texture)
            return false;
        texture->texture_name = "base_color";
        texture->resource_id.present = true;
        texture->resource_id.value = "pack(res):id:66666666666676668000000000000006";

        ValueArray<uint8> encoded;
        if (!serialize::fb::EncodeToFlatBuffers<MaterialRecipeSpec>(encoded, spec))
            return false;

        AssetLoadGraph graph;
        int edge_count = 0;
        if (!ExtractRecipeDependencies(
                reinterpret_cast<const char *>(encoded.GetData()), encoded.GetCount(),
                AnsiString(), AnsiString("rcp:pack(res):id:11111111111171118000000000000001"),
                graph, &edge_count))
            return false;

        AssetDepKey root;
        root.type = AssetType::MaterialRecipe;
        if (!root.SetPath(AnsiString("11111111111171118000000000000001")))
            return false;
        if (edge_count != 2 || graph.GetDependencyCount(root) != 2)
            return false;

        bool found_texture = false;
        bool found_parent = false;
        const AssetDepEdge *edges = graph.GetDependencies(root);
        for (int i = 0; i < edge_count; ++i)
        {
            if (edges[i].kind == AssetDepKind::Texture
                && std::strcmp(edges[i].target.path, "66666666666676668000000000000006") == 0)
                found_texture = true;
            if (edges[i].kind == AssetDepKind::MaterialRecipe
                && std::strcmp(edges[i].target.path, "55555555555575558000000000000005") == 0)
                found_parent = true;
        }
        return found_texture && found_parent;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestModelDependencyExtractor"));

    if(!TestModelIDDependencies())
    {
        GLogError(u8"TestModelIDDependencies failed");
    }
    else if(!TestSkeletonAnimationAssetRefs())
    {
        GLogError(u8"TestSkeletonAnimationAssetRefs failed");
    }
    else if(!TestMDL3Rejected())
    {
        GLogError(u8"TestMDL3Rejected failed");
    }
    else if(!TestParserRejectsCorruption())
    {
        GLogError(u8"TestParserRejectsCorruption failed");
    }
    else if(!TestBrokenPackRejected())
    {
        GLogError(u8"TestBrokenPackRejected failed");
    }
    else if(!TestModelPackWriter())
    {
        GLogError(u8"TestModelPackWriter failed");
    }
    else if(!TestRecipeDependencies())
    {
        GLogError(u8"TestRecipeDependencies failed");
    }
    else if(!TestFlatRecipeDependencies())
    {
        GLogError(u8"TestFlatRecipeDependencies failed");
    }
    else
    {
        GLogInfo(u8"=== TestModelDependencyExtractor: 全部测试通过 ===");
        return 0;
    }
    GLogError(u8"=== TestModelDependencyExtractor: 测试失败 ===");
    return 1;
}

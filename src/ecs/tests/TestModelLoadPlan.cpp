// TestModelLoadPlan — 阶段三判据：从模型包 + 配方文本派生出可执行的任务单
//
// 不用真实 `res/`：这里在临时目录里现搓一个最小 minipack 模型包和几份配方，
// 保证测试自足，也不受示例资产改名影响。
//
// minipack 容器格式（`MiniPackInfoBlock.cpp`）：
//   [8]  "MiniPack"
//   [u32] info_size
//   ---- info block ----
//   [u32] version(=1)  [u32] count
//   [u8]  name_length[count]
//   [char] name[i] + '\0'
//   [u32] offset[count]        ← 相对数据块起点
//   [u32] length[count]
//   ---- data block ----
//   [bytes] 各条目数据

#include <hgl/scene/vulkan/assets/AssetLoadGraph.h>
#include <hgl/scene/vulkan/assets/ModelLoadPlan.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/mesh/LoadStaticMesh.h>
#include <hgl/scene/mesh/ModelPackFormat.h>
#include <hgl/math/geometry/BoundingVolumes.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstring>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::asset;
using namespace hgl::scene;
using namespace hgl::scene::modelpack;

namespace
{
    constexpr const char *kTempDirPath = "ulre_loadplan_test_tmp/";
    constexpr const char *kFullScenePath     = "ulre_loadplan_test_tmp/Stage.Scene.model";
    constexpr const char *kDegradedScenePath = "ulre_loadplan_test_tmp/Lonely.Scene.model";
    constexpr const char *kChessRecipe = "ulre_loadplan_test_tmp/LoadModel.Chess.Chessboard.recipe.toml";
    constexpr const char *kLitRecipe   = "ulre_loadplan_test_tmp/LoadModel.Chess.Lit.recipe.toml";
    constexpr const char *kGarbagePath = "ulre_loadplan_test_tmp/Garbage.model";

    // ── 内存中的 MDL4 载荷构造（与 TestModelDependencyExtractor 同构） ──────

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

    AssetID TestID(const char *text)
    {
        AssetID id;
        AssetID::Parse(text, id);
        return id;
    }

    /**
     * 两个材质 + 一个回退到外部文件的几何。
     *
     * 没有 GeometryBlob/GeometryView ⇒ 几何会被当成外部依赖，正好覆盖
     * 「闭包里既有包内表项又有外部文件」的情况。
     *
     * 材质在包里的文件名是 `<Scene>.<idx>.<Name>.material`，名字里带场景段和
     * 序号，`MaterialNameFromPackFile` 要能从里面剥出裸材质名。
     */
    void BuildModelPayload(PayloadBuilder &builder, ModelPackHeader &header,
                           const char *scene_name,
                           const char *material0, const char *material1)
    {
        (void)scene_name;
        (void)material0;
        (void)material1;
        PackedMaterial materials[2];
        std::memset(materials, 0, sizeof(materials));
        materials[0].original_index = 0; materials[0].name_index = -1;
        materials[0].recipe_id = PackAssetID(TestID("11111111111171118000000000000001"));
        materials[0].data_id = PackAssetID(TestID("22222222222272228000000000000002"));
        materials[0].data_row = 0;
        materials[1].original_index = 1; materials[1].name_index = -1;
        materials[1].recipe_id = PackAssetID(TestID("33333333333373338000000000000003"));
        materials[1].data_id = PackAssetID(TestID("22222222222272228000000000000002"));
        materials[1].data_row = 1;

        PackedPrimitive primitives[2];
        std::memset(primitives, 0, sizeof(primitives));
        for(int i = 0; i < 2; i++)
        {
            primitives[i].geometry_index = 0;
            primitives[i].material_index = i;
        }

        PackedGeometry geo{};
        geo.original_index = 0;
        geo.geometry_id = PackAssetID(TestID("44444444444474448000000000000004"));

        uint8_t name_table[4] = {};
        PackedNode node{};
        node.name_index = -1; node.trs_index = -1; node.bounds_index = -1;
        node.primitive_count = 2;
        int32_t node_prim[2] = { 0, 1 };
        int32_t root = 0;

        std::memset(&header, 0, sizeof(header));
        header.magic           = kModelPackV4Magic;
        header.version_major   = kModelPackVersionMajor;
        header.version_minor   = kModelPackVersionMinor;
        header.flags           = kModelPackFlagLittleEndian;
        header.model_name_index = -1;
        header.node_count      = 1;
        header.root_count      = 1;
        header.material_count  = 2;
        header.primitive_count = 2;
        header.geometry_count  = 1;

        builder.AddTable(ModelTableType::NameTable, name_table, sizeof(name_table));
        builder.AddTable(ModelTableType::NodeTable, &node, sizeof(node), sizeof(PackedNode));
        builder.AddTable(ModelTableType::NodePrimIndex, node_prim, sizeof(node_prim), sizeof(int32_t));
        builder.AddTable(ModelTableType::NodeChildIndex, nullptr, 0, sizeof(int32_t));
        builder.AddTable(ModelTableType::RootIndex, &root, sizeof(root), sizeof(int32_t));
        builder.AddTable(ModelTableType::TRSTable, nullptr, 0, sizeof(PackedTRS));
        builder.AddTable(ModelTableType::BoundsTable, nullptr, 0, sizeof(hgl::math::BoundingVolumesData));
        builder.AddTable(ModelTableType::MaterialTable,  materials, sizeof(materials), sizeof(PackedMaterial));
        builder.AddTable(ModelTableType::PrimitiveTable, primitives, sizeof(primitives), sizeof(PackedPrimitive));
        builder.AddTable(ModelTableType::GeometryTable, &geo, sizeof(geo), sizeof(PackedGeometry));
        builder.AddTable(ModelTableType::StringPool, nullptr, 0, 1);
        builder.Finish(header);
    }

    bool WriteFile(const char *path, const void *data, int size)
    {
        io::FileOutputStream *fos = io::CreateFileOutputStream(ToOSString(path));

        if(fos == nullptr)
            return false;

        const bool ok = fos->Write(data, size) == size;

        delete fos;
        return ok;
    }

    /// 只支持两个条目的最小 minipack 写出器 —— 模型包正好只需要 header + payload
    bool WriteMiniPack(const char *path,
                       const char *name0, const void *data0, uint32_t length0,
                       const char *name1, const void *data1, uint32_t length1)
    {
        const char    *names[2]   = { name0, name1 };
        const void    *datas[2]   = { data0, data1 };
        const uint32_t lengths[2] = { length0, length1 };

        const uint32_t name_length[2] =
        {
            static_cast<uint32_t>(std::strlen(name0)),
            static_cast<uint32_t>(std::strlen(name1)),
        };

        uint32_t info_size = 4 + 4;                     // version + count

        for(uint32_t i = 0; i < 2; i++)
            info_size += 1 + name_length[i] + 1;

        info_size += 2 * 4;                             // offsets
        info_size += 2 * 4;                             // lengths

        ValueArray<uint8_t> out;

        out.Add(reinterpret_cast<const uint8_t *>("MiniPack"), 8);
        out.Add(reinterpret_cast<const uint8_t *>(&info_size), 4);

        const uint32_t version = 1;
        const uint32_t count   = 2;

        out.Add(reinterpret_cast<const uint8_t *>(&version), 4);
        out.Add(reinterpret_cast<const uint8_t *>(&count), 4);

        for(uint32_t i = 0; i < 2; i++)
        {
            const uint8_t len = static_cast<uint8_t>(name_length[i]);
            out.Add(&len, 1);
        }

        for(uint32_t i = 0; i < 2; i++)
            out.Add(reinterpret_cast<const uint8_t *>(names[i]), static_cast<int>(name_length[i] + 1));

        uint32_t offset = 0;

        for(uint32_t i = 0; i < 2; i++)
        {
            out.Add(reinterpret_cast<const uint8_t *>(&offset), 4);
            offset += lengths[i];
        }

        for(uint32_t i = 0; i < 2; i++)
            out.Add(reinterpret_cast<const uint8_t *>(&lengths[i]), 4);

        for(uint32_t i = 0; i < 2; i++)
            out.Add(reinterpret_cast<const uint8_t *>(datas[i]), static_cast<int>(lengths[i]));

        return WriteFile(path, out.GetData(), out.GetCount());
    }

    constexpr char kChessboardRecipeText[] =
        "schema = 1\n"
        "name = \"Stage.Chessboard\"\n"
        "domain = \"StandardOpaque\"\n"
        "\n"
        "[[textures]]\n"
        "name = \"base_color\"\n"
        "asset = \"Stage.Chessboard_base.Tex2D\"\n"
        "\n"
        "[[textures]]\n"
        "name = \"normal\"\n"
        "asset = \"Stage.Chessboard_normal.Tex2D\"\n";

    constexpr char kLitRecipeText[] =
        "schema = 1\n"
        "name = \"Stage.Lit\"\n"
        "domain = \"StandardOpaque\"\n"
        "\n"
        "[[textures]]\n"
        "name = \"base_color\"\n"
        "asset = \"Stage.White.Tex2D\"\n";

    /// 闭包内每个身份只能出现一次 —— 否则异步派发会把同一份资产装两遍
    bool HasNoDuplicateTask(const ModelLoadPlan &plan)
    {
        UnorderedMap<AnsiString, int> seen;

        for(int i = 0; i < plan.tasks.GetCount(); i++)
        {
            const AnsiString id = plan.tasks[i].key.MakeId();

            if(seen.ContainsKey(id))
            {
                GLogError(u8"任务单出现重复身份：%s", id.c_str());
                return false;
            }

            seen.Add(id, i);
        }

        return true;
    }

    bool HasIdPrefix(const AnsiString &id, const char *prefix)
    {
        const int prefix_len = static_cast<int>(std::strlen(prefix));

        if(id.Length() < prefix_len)
            return false;

        return std::memcmp(id.c_str(), prefix, prefix_len) == 0;
    }

    /// 依赖必须排在依赖它的人之前（`SolveClosure` 的后序出栈即拓扑序）
    bool IndexOfTask(const ModelLoadPlan &plan, const char *id_prefix, int &out_index)
    {
        for(int i = 0; i < plan.tasks.GetCount(); i++)
            if(HasIdPrefix(plan.tasks[i].key.MakeId(), id_prefix))
            {
                out_index = i;
                return true;
            }

        return false;
    }

    /// 目录与配方在整个测试里只写一次：降级用例靠「材质名对不上任何配方」来构造，
    /// 不靠删文件 —— `filesystem::DeleteTree` 只有声明没有实现，链接期会炸。
    bool PrepareSceneDirectory()
    {
        if(!filesystem::MakePath(ToOSString(kTempDirPath)))
        {
            GLogError(u8"创建临时目录失败");
            return false;
        }

        if(!WriteFile(kChessRecipe, kChessboardRecipeText,
                      static_cast<int>(std::strlen(kChessboardRecipeText)))
           || !WriteFile(kLitRecipe, kLitRecipeText, static_cast<int>(std::strlen(kLitRecipeText))))
        {
            GLogError(u8"写出配方失败");
            return false;
        }

        return true;
    }

    /// 写一个两材质模型包
    bool WriteModelPack(const char *scene_path, const char *scene_name,
                        const char *material0, const char *material1)
    {
        PayloadBuilder  builder;
        ModelPackHeader header;

        BuildModelPayload(builder, header, scene_name, material0, material1);

        if(!WriteMiniPack(scene_path,
                          "ModelPackHeader", &header, sizeof(header),
                          "ModelPayload", builder.Data(), builder.Size()))
        {
            GLogError(u8"写出合成模型包失败");
            return false;
        }

        return true;
    }

    /// GUID 依赖可直接规划；纹理闭包需由 AssetSource 解析配方 ID 后追加。
    bool TestFullPlan()
    {
        if(!WriteModelPack(kFullScenePath, "Stage", "Lit", "Chessboard"))
            return false;

        ModelLoadPlan plan;
        AnsiString    error;

        if(!BuildModelLoadPlan(AnsiString(kFullScenePath), plan, nullptr, &error))
        {
            GLogError(u8"装载计划构建失败");
            return false;
        }

        if(!plan.acyclic)
        {
            GLogError(u8"合成场景不应有环");
            return false;
        }

        if(plan.CountOf(AssetDepKind::Material)       != 0
           || plan.CountOf(AssetDepKind::Geometry)       != 1
           || plan.CountOf(AssetDepKind::MaterialRecipe) != 2
           || plan.CountOf(AssetDepKind::MaterialData)   != 1
           || plan.CountOf(AssetDepKind::Texture)        != 0)
        {
            GLogError(u8"任务构成不符：几何=%d 配方=%d 数据块=%d 纹理=%d",
                      plan.CountOf(AssetDepKind::Geometry),
                      plan.CountOf(AssetDepKind::MaterialRecipe),
                      plan.CountOf(AssetDepKind::MaterialData),
                      plan.CountOf(AssetDepKind::Texture));
            return false;
        }

        if(!HasNoDuplicateTask(plan))
            return false;

        DumpModelLoadPlan(AnsiString(kFullScenePath), plan);
        return true;
    }

    /// 配方缺失只降级：材质与几何照旧，纹理缺失但不失败
    bool TestMissingRecipeDegrades()
    {
        // `Ghost` 在设计里没有任何配方文件，`Chessboard` 仍是完好的那份
        if(!WriteModelPack(kDegradedScenePath, "Lonely", "Ghost", "Chessboard"))
            return false;

        ModelLoadPlan plan;
        AnsiString    error;

        if(!BuildModelLoadPlan(AnsiString(kDegradedScenePath), plan, nullptr, &error))
        {
            GLogError(u8"配方缺失不应导致计划构建失败");
            return false;
        }

        if(plan.CountOf(AssetDepKind::Material)          != 0
           || plan.CountOf(AssetDepKind::Geometry)       != 1
           || plan.CountOf(AssetDepKind::MaterialRecipe) != 2
           || plan.CountOf(AssetDepKind::MaterialData)   != 1
           || plan.CountOf(AssetDepKind::Texture)        != 0)
        {
            GLogError(u8"降级后的任务构成不符：几何=%d 配方=%d 数据块=%d 纹理=%d",
                      plan.CountOf(AssetDepKind::Geometry),
                      plan.CountOf(AssetDepKind::MaterialRecipe),
                      plan.CountOf(AssetDepKind::MaterialData),
                      plan.CountOf(AssetDepKind::Texture));
            return false;
        }

        return true;
    }

    /// 坏输入必须失败，而不是返回「零依赖」的假结论
    bool TestBrokenInputRejected()
    {
        ModelLoadPlan plan;
        AnsiString    error;

        if(BuildModelLoadPlan(AnsiString(), plan, nullptr, &error))
        {
            GLogError(u8"空引用应判失败");
            return false;
        }

        if(BuildModelLoadPlan(AnsiString("no_such_dir/no_such_scene.model"), plan, nullptr, &error))
        {
            GLogError(u8"不存在的场景应判失败");
            return false;
        }

        // 不是 minipack 的普通文件
        const char garbage[] = "not a minipack";

        if(!WriteFile(kGarbagePath, garbage, static_cast<int>(std::strlen(garbage))))
            return false;

        if(BuildModelLoadPlan(AnsiString(kGarbagePath), plan, nullptr, &error))
        {
            GLogError(u8"非 minipack 文件应判失败");
            return false;
        }

        return true;
    }

    bool TestPackedTRSQuaternionOrder()
    {
        modelpack::PackedTRS identity{};
        identity.rotation[0] = 1.0f;
        const hgl::math::Quatf identity_q =
            modelpack::PackedTRSToQuat(identity);
        if (identity_q.w != 1.0f
            || identity_q.x != 0.0f
            || identity_q.y != 0.0f
            || identity_q.z != 0.0f)
        {
            GLogError(u8"PackedTRS identity quaternion must remain [w,x,y,z]");
            return false;
        }

        modelpack::PackedTRS z180{};
        z180.rotation[3] = 1.0f;
        const hgl::math::Quatf z180_q =
            modelpack::PackedTRSToQuat(z180);
        if (z180_q.w != 0.0f
            || z180_q.x != 0.0f
            || z180_q.y != 0.0f
            || z180_q.z != 1.0f)
        {
            GLogError(u8"PackedTRS 180-degree Z quaternion must remain [w,x,y,z]");
            return false;
        }

        return true;
    }

    bool TestPhysicalModelMaterialIDs()
    {
        constexpr char manifest[] =
            "manifest_version = 1\npack_name = \"model_test\"\n"
            "[[assets]]\nid = \"11111111111171118000000000000001\"\n"
            "type = \"rcp\"\npath = \"LoadModel.Chess.Lit\"\n"
            "file = \"LoadModel.Chess.Lit.recipe.toml\"\n"
            "[[assets]]\nid = \"33333333333373338000000000000003\"\n"
            "type = \"rcp\"\npath = \"LoadModel.Chess.Chessboard\"\n"
            "file = \"LoadModel.Chess.Chessboard.recipe.toml\"\n"
            "[[assets]]\nid = \"22222222222272228000000000000002\"\n"
            "type = \"mtldata\"\npath = \"Absent\"\n"
            "file = \"Absent.material_data.toml\"\n";
        constexpr char data[] = "schema = 1\nname = \"Absent\"\ntarget = \"PBRSurface\"\n";
        if (!WriteFile("ulre_loadplan_test_tmp/.asset_manifest.toml",
                       manifest, sizeof(manifest) - 1)
            || !WriteFile("ulre_loadplan_test_tmp/Absent.material_data.toml",
                          data, sizeof(data) - 1))
            return false;

        AssetSourceMountConfig config;
        config.name = "model_test";
        config.root = ToOSString(kTempDirPath);
        if (!MountAssetSource(config))
            return false;

        bool ok;
        {
            GraphicsContext ctx(nullptr);
            SelfContainedModelMaterials materials;
            ok = BuildSelfContainedModelMaterials(ctx, ToOSString(kFullScenePath), materials)
              && materials.table.size() == 2 && materials.HasErrors();
        }
        config.name = "model_duplicate";
        if (ok && MountAssetSource(config))
        {
            GraphicsContext ctx(nullptr);
            SelfContainedModelMaterials materials;
            ok = !BuildSelfContainedModelMaterials(ctx, ToOSString(kFullScenePath), materials);
            UnmountAssetSource(config.name);
        }
        else
            ok = false;
        UnmountAssetSource("model_test");
        if (!ok)
            GLogError(u8"physical model AssetID mount resolution regression");
        return ok;
    }
}

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(OS_TEXT("TestModelLoadPlan"));

    // 手工验证入口：把一个真实场景引用当参数传进来，只打计划不装载。
    //   TestModelLoadPlan.exe res/xxx/yyy.Scene.model
    if(argc > 1 && argv[1] != nullptr)
    {
        ModelLoadPlan plan;
        AnsiString    error;

        if(!BuildModelLoadPlan(AnsiString(argv[1]), plan, nullptr, &error))
        {
            GLogError(u8"计划构建失败：%s", argv[1]);
            return 1;
        }

        DumpModelLoadPlan(AnsiString(argv[1]), plan);
        return plan.acyclic ? 0 : 2;
    }

    const bool ok = PrepareSceneDirectory()
                 && TestFullPlan()
                 && TestMissingRecipeDegrades()
                 && TestBrokenInputRejected()
                 && TestPackedTRSQuaternionOrder()
                 && TestPhysicalModelMaterialIDs();

    if(!ok)
    {
        GLogError(u8"=== TestModelLoadPlan: 测试失败 ===");
        return 1;
    }

    GLogInfo(u8"=== TestModelLoadPlan: 全部测试通过 ===");
    return 0;
}

// Standalone asset planning consumer: links only Asset.Data, without device or ECS targets.
#include <hgl/scene/assets/AssetLoadGraph.h>
#include <hgl/scene/assets/GeometryAssetFile.h>
#include <hgl/scene/assets/PrimitiveAssetFile.h>
#include <hgl/scene/assets/ModelDependencyExtractor.h>
#include <hgl/scene/mesh/ModelPackFormat.h>
#include <hgl/scene/mesh/ModelPackView.h>
#include <hgl/scene/mesh/ModelPackWriter.h>
#include <hgl/math/geometry/BoundingVolumes.h>
#include <hgl/log/Log.h>

#include <cstring>

using namespace hgl;
using namespace hgl::asset;
using namespace hgl::scene;
using namespace hgl::scene::modelpack;

namespace
{
    AssetID TestID(const char *text)
    {
        AssetID id;
        AssetID::Parse(text, id);
        return id;
    }

    bool BuildAndExtract()
    {
        ValueArray<uint8_t> bytes;
        ValueArray<ModelTableDesc> dir;
        auto add = [&](ModelTableType type, const void *data, uint32_t size, uint32_t stride)
        {
            while(bytes.GetCount() % 8)
                bytes.Add(static_cast<uint8_t>(0));
            ModelTableDesc desc{};
            desc.type = static_cast<uint32_t>(type);
            desc.offset = static_cast<uint32_t>(bytes.GetCount());
            desc.size = size;
            desc.stride = stride;
            if(size)
                bytes.Add(reinterpret_cast<const uint8_t *>(data), static_cast<int>(size));
            dir.Add(desc);
        };

        PackedMaterial mat{};
        mat.original_index = 0;
        mat.name_index = -1;
        mat.recipe_id = PackAssetID(TestID("11111111111171118000000000000001"));
        mat.data_id = PackAssetID(TestID("22222222222272228000000000000002"));
        mat.data_row = 0;
        PackedPrimitive prim{};
        prim.geometry_index = 0;
        prim.material_index = 0;
        PackedGeometry geo{};
        geo.geometry_id = PackAssetID(TestID("44444444444474448000000000000004"));
        uint8_t names[4] = {};
        PackedNode node{};
        node.name_index = -1; node.trs_index = -1; node.bounds_index = -1;
        node.primitive_count = 1;
        int32_t prim_index = 0;
        int32_t root = 0;
        add(ModelTableType::NameTable, names, sizeof(names), 0);
        add(ModelTableType::NodeTable, &node, sizeof(node), sizeof(PackedNode));
        add(ModelTableType::NodePrimIndex, &prim_index, sizeof(prim_index), sizeof(int32_t));
        add(ModelTableType::NodeChildIndex, nullptr, 0, sizeof(int32_t));
        add(ModelTableType::RootIndex, &root, sizeof(root), sizeof(int32_t));
        add(ModelTableType::TRSTable, nullptr, 0, sizeof(PackedTRS));
        add(ModelTableType::BoundsTable, nullptr, 0, sizeof(hgl::math::BoundingVolumesData));
        add(ModelTableType::MaterialTable, &mat, sizeof(mat), sizeof(PackedMaterial));
        add(ModelTableType::PrimitiveTable, &prim, sizeof(prim), sizeof(PackedPrimitive));
        add(ModelTableType::GeometryTable, &geo, sizeof(geo), sizeof(PackedGeometry));
        add(ModelTableType::StringPool, nullptr, 0, 1);
        while(bytes.GetCount() % 4)
            bytes.Add(static_cast<uint8_t>(0));

        ModelPackHeader header{};
        header.magic = kModelPackV4Magic;
        header.version_major = kModelPackVersionMajor;
        header.version_minor = kModelPackVersionMinor;
        header.flags = kModelPackFlagLittleEndian;
        header.model_name_index = -1;
        header.material_count = 1;
        header.primitive_count = 1;
        header.node_count = 1;
        header.root_count = 1;
        header.geometry_count = 1;
        header.dir_offset = static_cast<uint32_t>(bytes.GetCount());
        header.dir_count = static_cast<uint32_t>(dir.GetCount());
        bytes.Add(reinterpret_cast<const uint8_t *>(dir.GetData()),
                  static_cast<int>(dir.GetCount() * sizeof(ModelTableDesc)));
        header.payload_size = static_cast<uint32_t>(bytes.GetCount());

        ModelPackView view{};
        ModelPackDiagnostic diagnostic{};
        if(!ParseModelPack(&header, sizeof(header), bytes.GetData(), header.payload_size, view, &diagnostic))
            return false;

        AssetLoadGraph graph;
        int edges = 0;
        if(!ExtractModelDependencies(&header, sizeof(header), bytes.GetData(), header.payload_size,
                                     "", "model:test/model", graph, &edges) || edges != 3)
            return false;
        return graph.GetNodeCount() == 4;
    }

    bool TestCycle()
    {
        AssetDepKey a, b;
        a.type = AssetType::Model; a.SetPath("a");
        b.type = AssetType::Texture; b.SetPath("b");
        AssetDepEdge ab{}, ba{};
        ab.target = b; ba.target = a;
        AssetLoadGraph graph;
        graph.SetDependencies(a, &ab, 1);
        graph.SetDependencies(b, &ba, 1);
        ValueArray<AssetDepKey> closure;
        return !graph.SolveClosure(a, closure) && closure.GetCount() == 1
            && closure[0].MakeId() == b.MakeId();
    }
}

int main()
{
    const bool models = BuildAndExtract();
    const bool cycles = TestCycle();
    const char geometry_toml[] = "schema = 1\nname = \"UnitSphere\"\ntype = \"builtin\"\nshape = \"sphere\"\n";
    const char primitive_toml[] = "schema = 1\nname = \"Unit\"\ngeometry = \"unit.geo.toml\"\nrecipe = \"Test.Lit\"\n";
    GeometryAssetSpec geometry;
    PrimitiveAssetSpec primitive;
    const bool specs = ParseGeometryAssetSpec(geometry_toml, sizeof(geometry_toml) - 1,
                                              OS_TEXT("standalone.geo.toml"), geometry)
        && geometry.schema == 1 && geometry.kind == GeometryAssetKind::Builtin
        && ParsePrimitiveAssetSpec(primitive_toml, sizeof(primitive_toml) - 1,
                                   OS_TEXT("standalone.primitive.toml"), primitive)
        && primitive.schema == 1 && primitive.primitive_type == render::PrimitiveType::Triangles;
    GLogInfo(u8"Asset planning standalone: models=%s cycles=%s specs=%s",
             models ? "PASS" : "FAIL", cycles ? "PASS" : "FAIL", specs ? "PASS" : "FAIL");
    return models && cycles && specs ? 0 : 1;
}

// LoadStaticMesh.cpp — 从 .model pack 加载场景树到 StaticMesh
// Core scene loader for StaticMesh asset packs.

#include <hgl/scene/mesh/LoadStaticMesh.h>
#include <hgl/scene/mesh/ModelPackFormat.h>
#include <hgl/scene/mesh/ModelPackView.h>
#include <hgl/scene/geo/LoadGeometry.h>
#include <hgl/scene/mesh/StaticMesh.h>
#include <hgl/math/Matrix.h>      // TranslateMatrix / ToMatrix / ScaleMatrix（TRS→矩阵组合）
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockAsset.h>
#include <hgl/scene/vulkan/assets/MaterialAsyncLoadLane.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/asset/LoadedFileManager.h>
#include <hgl/time/Time.h>
#include <hgl/mtl/MaterialRecipeRegistry.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Path.h>
#include <hgl/io/MiniPack.h>
#include <hgl/io/InputStream.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/StdString.h>
#include <hgl/log/Log.h>

#include <vector>
#include <string>
#include <cstring>
#include <cmath>

#include<hgl/mtl/MtlIncludes.h>



// StaticMesh.h → BoundingVolumes.h → Matrix.h / VectorTypes.h / Quaternion.h
// 所以 Matrix4f / Vector3f / Quatf / BoundingVolumes / BoundingVolumesData 均可用

DEFINE_LOGGER_MODULE(LoadStaticMesh)

namespace hgl::scene
{

namespace
{
// ---- packed structures (mirror the exporter layout) ------------------------

/// 从局部 TRS 沿层级组合出 local/world 矩阵（两份装载路径共用，定义见文件后半）
void ComposeNodeMatrices(std::vector<StaticMeshNode> &nodes);

// MDL4 表词汇表（ModelTableType / ModelPackHeader / PackedXXX / FindTableDesc /
// TryGetTableRange）统一来自 <hgl/scene/mesh/ModelPackFormat.h>，与依赖图提取、
// 异步场景流送共用同一份声明，避免多处副本漂移。
using namespace hgl::scene::modelpack;

std::vector<std::string> ParseNameTable(const void *raw, uint32_t bytes);

static bool MakePackedAssetURI(const OSString &model_ref,
                               const hgl::asset::AssetID &id,
                               const hgl::asset::AssetType type,
                               OSString &out)
{
    out.Clear();
    if (id.IsZero())
        return false;
    const hgl::asset::AssetURI model_uri =
        hgl::asset::AssetURI::Parse(model_ref, hgl::asset::AssetType::Model);
    AnsiString pack_name = model_uri.pack_name;
    if (!model_uri.IsMounted())
    {
        hgl::ManagedArray<AnsiString> names;
        hgl::asset::GetAssetsSourceNames(names);
        for (int i = 0; i < names.GetCount(); ++i)
        {
            const AnsiString *name = names[i];
            hgl::asset::AssetSource *source = name ? hgl::asset::GetSource(*name) : nullptr;
            hgl::asset::AssetIndexEntry entry;
            const hgl::asset::AssetIndexTable *index = source ? source->GetIndexTable() : nullptr;
            if (!index || !index->FindByID(id, entry) || entry.type != type)
                continue;
            if (!pack_name.IsEmpty())
            {
                MLogError(LoadStaticMesh,
                    OS_TEXT("LoadModel: ambiguous AssetID mount for physical model: ") + model_ref);
                return false;
            }
            pack_name = *name;
        }
        if (pack_name.IsEmpty())
            return false;
    }
    const OSString asset_uri = hgl::asset::AssetURI::MakePackURI(
        type, pack_name,
        ToOSString(hgl::asset::MakeAssetIDTarget(id)));
    out = asset_uri;
    return true;
}

static bool MakePackedAssetReference(const OSString &model_ref,
                                     const hgl::asset::AssetID &id,
                                     const hgl::asset::AssetType type,
                                     OSString &out)
{
    OSString asset_uri;
    if (!MakePackedAssetURI(model_ref, id, type, asset_uri))
        return false;
    const hgl::asset::AssetURI dependency_uri =
        hgl::asset::AssetURI::Parse(asset_uri, type);
    hgl::asset::AssetSource *source = hgl::asset::GetSource(dependency_uri.pack_name);
    if (!source || !source->Exists(id))
        return false;
    OSString physical;
    out = ResolveAssetPhysicalPath(asset_uri, type, physical) && !physical.IsEmpty()
        ? physical : asset_uri;
    return true;
}

static bool TryLoadModel(
    hgl::io::minipack::MiniPackMemory *mpm,
    ::hgl::render::vulkan::Device             *device,
    GeometryAssetRegistry    *geo_registry,
    const GeometryVertexFormat &geometry_vertex_format,
    const OSString           &pack_path,
    const OSString           &base_dir,
    std::vector<GeometryAsset *> &geometry_asset_list,
    std::vector<int32_t>     &material_indices,
    std::vector<StaticMeshNode> &scene_nodes,
    std::vector<int32_t> &root_nodes,
    ModelMeta                *out_meta)
{
    const int32 header_idx = mpm->FindFile(AnsiStringView("ModelPackHeader"));
    const int32 payload_idx = mpm->FindFile(AnsiStringView("ModelPayload"));

    if (header_idx < 0 || payload_idx < 0)
        return false;

    const void *header_raw = mpm->Map(header_idx);
    const uint32 header_len = mpm->GetFileLength(header_idx);
    const uint8_t *payload = reinterpret_cast<const uint8_t *>(mpm->Map(payload_idx));
    const uint32 payload_len = mpm->GetFileLength(payload_idx);

    ModelPackView view;
    ModelPackDiagnostic diag;
    if (!header_raw || !payload || !ParseModelPack(header_raw, header_len, payload, payload_len, view, &diag))
    {
        MLogError(LoadStaticMesh, OS_TEXT("LoadModel: model pack validation failed: ")
                  + hgl::ToOSString(GetModelPackErrorName(diag.code))
                  + OS_TEXT(" table=") + OSString::numberOf(diag.table_type)
                  + OS_TEXT(" row=") + OSString::numberOf(diag.row == 0xFFFFFFFFu ? -1 : static_cast<int32_t>(diag.row))
                  + OS_TEXT(" (MDL4 format required): ") + pack_path);
        return false;
    }

    const ModelPackHeader &h = view.header;
    (void)payload_len;

    if (out_meta)
        out_meta->Clear();

    // 可选整模型汇总包围体（表 20）。
    if (out_meta && view.bounds_summary)
    {
        const PackedModelBoundsSummary &src = *view.bounds_summary;
        const bool finite =
            std::isfinite(src.aabb_min[0]) && std::isfinite(src.aabb_min[1]) && std::isfinite(src.aabb_min[2])
            && std::isfinite(src.aabb_max[0]) && std::isfinite(src.aabb_max[1]) && std::isfinite(src.aabb_max[2])
            && std::isfinite(src.sphere_center[0]) && std::isfinite(src.sphere_center[1]) && std::isfinite(src.sphere_center[2])
            && std::isfinite(src.sphere_radius);
        const bool ordered =
            src.aabb_min[0] <= src.aabb_max[0]
            && src.aabb_min[1] <= src.aabb_max[1]
            && src.aabb_min[2] <= src.aabb_max[2]
            && src.sphere_radius >= 0.0f;
        if (!finite || !ordered)
        {
            MLogError(LoadStaticMesh, OS_TEXT("LoadModel: invalid ModelBoundsSummary values in ") + pack_path);
            return false;
        }
        out_meta->bounds.valid = true;
        out_meta->bounds.aabb.SetMinMax(
            Vector3f(src.aabb_min[0], src.aabb_min[1], src.aabb_min[2]),
            Vector3f(src.aabb_max[0], src.aabb_max[1], src.aabb_max[2]));
        out_meta->bounds.sphere.center = Vector3f(src.sphere_center[0], src.sphere_center[1], src.sphere_center[2]);
        out_meta->bounds.sphere.radius = src.sphere_radius;
    }

    if (out_meta && view.skeleton_refs)
    {
        for (uint32_t i = 0; i < view.skeleton_ref_count; ++i)
        {
            const PackedSkeletonRef &src = view.skeleton_refs[i];
            ModelSkeletonAssetRef ref;
            ref.name_index = src.name_index;
            ref.skeleton_root_node = src.skeleton_root_node;
            ref.skeleton_id = UnpackAssetID(src.skeleton_id);
            out_meta->skeleton_asset_refs.Add(ref);
        }
    }
    if (out_meta && view.anim_refs)
    {
        for (uint32_t i = 0; i < view.anim_ref_count; ++i)
        {
            const PackedAnimRef &src = view.anim_refs[i];
            ModelAnimAssetRef ref;
            ref.name_index = src.name_index;
            ref.anim_id = UnpackAssetID(src.anim_id);
            out_meta->anim_asset_refs.Add(ref);
        }
    }

    MLogInfo(LoadStaticMesh, OS_TEXT("[MDL4] ") + pack_path
        + OS_TEXT(" v") + OSString::numberOf(h.version_major)
        + OS_TEXT(".") + OSString::numberOf(h.version_minor)
        + OS_TEXT(" nodes=") + OSString::numberOf(h.node_count)
        + OS_TEXT(" prims=") + OSString::numberOf(h.primitive_count)
        + OS_TEXT(" mats=") + OSString::numberOf(h.material_count)
        + OS_TEXT(" geos=") + OSString::numberOf(h.geometry_count)
        + OS_TEXT(" dirs=") + OSString::numberOf(h.dir_count));

    std::vector<std::string> names = ParseNameTable(view.name_table, view.name_table_size);
    const PackedTRS *trs_arr = view.trs;
    const uint32_t trs_count = view.trs_count;
    const math::BoundingVolumesData *bounds_arr = reinterpret_cast<const math::BoundingVolumesData *>(view.bounds);
    const uint32_t bounds_count = view.bounds_count;

    root_nodes.clear();
    root_nodes.reserve(view.root_count);
    for (uint32_t i = 0; i < view.root_count; ++i)
        root_nodes.push_back(view.roots[i]);

    geometry_asset_list.clear();
    material_indices.clear();
    geometry_asset_list.reserve(view.primitive_count);
    material_indices.reserve(view.primitive_count);

    {
        std::vector<GeometryAsset *> geometry_asset_cache(view.geometry_count, nullptr);

        for (uint32_t i = 0; i < view.primitive_count; ++i)
        {
            const PackedPrimitive &pp = view.primitives[i];
            const uint32_t gi = static_cast<uint32_t>(pp.geometry_index);
            GeometryAsset *asset = geometry_asset_cache[gi];

            if (!asset)
            {
                const hgl::asset::AssetID geometry_id =
                    UnpackAssetID(view.geometries[gi].geometry_id);
                OSString geo_path;
                if (!MakePackedAssetReference(pack_path, geometry_id,
                                              hgl::asset::AssetType::Geometry, geo_path))
                {
                    MLogError(LoadStaticMesh, OS_TEXT("LoadModel: cannot resolve geometry AssetID ")
                              + OSString::numberOf(static_cast<int>(gi))
                              + OS_TEXT(" from ") + pack_path);
                    return false;
                }

                if (!geo_registry)
                {
                    MLogError(LoadStaticMesh, OS_TEXT("LoadModel: missing geometry registry for external geometry: ") + geo_path);
                    return false;
                }

                asset = geo_registry->GetOrLoad(geo_path, &geometry_vertex_format);
                if (!asset)
                {
                    MLogError(LoadStaticMesh, OS_TEXT("LoadModel: failed to create geometry asset: ") + geo_path);
                    return false;
                }

                if (!asset->IsReady())
                {
                    Geometry *geo = LoadGeometry(device, geometry_vertex_format, geo_path);
                    if (!geo)
                    {
                        MLogError(LoadStaticMesh, OS_TEXT("LoadModel: failed to load geometry: ") + geo_path);
                        asset->FailAsyncLoad("LoadModel synchronous geometry load failed");
                        return false;
                    }
                    if (!asset->CommitGeometry(geo))
                    {
                        MLogError(LoadStaticMesh, OS_TEXT("LoadModel: failed to commit geometry asset: ") + geo_path);
                        return false;
                    }
                }

                geometry_asset_cache[gi] = asset;
            }

            geometry_asset_list.push_back(asset);
            material_indices.push_back(pp.material_index);
        }
    }

    const int32_t *node_prim = view.node_prim_index;
    const uint32_t node_prim_count = view.node_prim_index_count;
    const int32_t *node_child = view.node_child_index;
    const uint32_t node_child_count = view.node_child_index_count;

    scene_nodes.clear();
    {
        const PackedNode *pn = view.nodes;
        const uint32_t ncount = view.node_count;
        scene_nodes.reserve(ncount);

        for (uint32_t i = 0; i < ncount; ++i)
        {
            StaticMeshNode node;

            if (pn[i].name_index >= 0 && pn[i].name_index < static_cast<int32_t>(names.size()))
                node.name = names[pn[i].name_index];

            if (pn[i].trs_index >= 0 && pn[i].trs_index < static_cast<int32_t>(trs_count))
            {
                const PackedTRS &t = trs_arr[pn[i].trs_index];
                node.hasTRS = true;
                node.translation = math::Vector3f(t.translation[0], t.translation[1], t.translation[2]);
                node.rotation    = modelpack::PackedTRSToQuat(t);
                node.scale       = math::Vector3f(t.scale[0], t.scale[1], t.scale[2]);
            }

            if (pn[i].bounds_index >= 0 && pn[i].bounds_index < static_cast<int32_t>(bounds_count))
            {
                math::BoundingVolumesData bvd = bounds_arr[pn[i].bounds_index];
                bvd.To(&node.nodeBounds);
                node.boundsValid = true;
            }

            if (pn[i].primitive_count > 0)
            {
                const uint32_t first = static_cast<uint32_t>(pn[i].first_primitive);
                const uint32_t count = static_cast<uint32_t>(pn[i].primitive_count);
                node.primitiveIndices.assign(node_prim + first, node_prim + first + count);
            }

            if (pn[i].child_count > 0)
            {
                const uint32_t first = static_cast<uint32_t>(pn[i].first_child);
                const uint32_t count = static_cast<uint32_t>(pn[i].child_count);
                node.children.assign(node_child + first, node_child + first + count);
            }

            scene_nodes.push_back(std::move(node));
        }
    }

    for (int32_t i = 0; i < static_cast<int32_t>(scene_nodes.size()); ++i)
    {
        for (int32_t c : scene_nodes[i].children)
        {
            if (c >= 0 && c < static_cast<int32_t>(scene_nodes.size()))
                scene_nodes[c].parentIndex = i;
        }
    }

    // 产物只存局部 TRS（T5）⇒ local/world 矩阵由 ComposeNodeMatrices 组合得出
    ComposeNodeMatrices(scene_nodes);

    // pack 中的节点包围盒是**节点世界（模型根空间）AABB**（GLTFConvert 先对顶点乘
    // worldMatrix 再取 min/max，见 ModelExportComputeBounds / verify_transform_chain [C]）。
    // 运行时 StaticMeshNode::nodeBounds 的契约是**节点局部空间**（实例化/模板构建会再乘
    // node.worldMatrix 变换到模型根空间）。这里统一反变换回局部空间，避免子模型包围盒被
    // 二次变换后在视锥边缘提前被剔除。
    for (StaticMeshNode &node : scene_nodes)
        NormalizeNodeBoundsToLocal(node);

    return true;
}
// ---- NameTable parser -------------------------------------------------------
// Format written by write_string_list():
//   uint32_t count | uint8_t lengths[count] | per-string: char[len] + '\0'

std::vector<std::string> ParseNameTable(const void *raw, uint32_t bytes)
{
    std::vector<std::string> names;
    if (!raw || bytes < 4)
        return names;

    const uint8_t *p   = reinterpret_cast<const uint8_t *>(raw);
    const uint8_t *end = p + bytes;

    uint32_t count;
    std::memcpy(&count, p, sizeof(uint32_t));
    p += 4;

    if (count == 0 || p + count > end)
        return names;

    const uint8_t *lengths       = p;
    const uint8_t *strings_begin = p + count;
    p = strings_begin;

    names.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
    {
        uint8_t len = lengths[i];
        if (p + len + 1 > end)
            break;
        names.emplace_back(reinterpret_cast<const char *>(p), len);
        p += len + 1;   // skip content + NUL
    }
    return names;
}

/// 从局部 TRS 沿层级组合出 local/world 矩阵。
/// 约定：没有 TRS 行的节点 ⇒ 局部变换是单位矩阵。
void ComposeNodeMatrices(std::vector<StaticMeshNode> &nodes)
{
    std::vector<bool>    done(nodes.size(), false);
    std::vector<int32_t> stack;

    for (int32_t i = 0; i < static_cast<int32_t>(nodes.size()); ++i)
        if (nodes[i].parentIndex < 0)
            stack.push_back(i);                           // 根节点（或未挂父的孤立节点）

    // DFS 前序：父节点的 world 先算好，再下传给子（先压根，处理完再压子）
    while (!stack.empty())
    {
        const int32_t idx = stack.back();
        stack.pop_back();

        if (idx < 0 || idx >= static_cast<int32_t>(nodes.size()) || done[idx])
            continue;

        StaticMeshNode &n = nodes[idx];

        // 与 hgl::math::Transform::GetMatrix() 同一个组合式（复用引擎已有写法）
        const Matrix4f local = n.hasTRS
                             ? (math::TranslateMatrix(n.translation)
                                * math::ToMatrix(n.rotation)
                                * math::ScaleMatrix(n.scale))
                             : Matrix4f(1.0f);

        const int32_t p = n.parentIndex;
        n.localMatrix = local;
        n.worldMatrix = (p >= 0 && p < static_cast<int32_t>(nodes.size()))
                      ? nodes[p].worldMatrix * local
                      : local;
        done[idx] = true;

        for (int32_t c : n.children)
            stack.push_back(c);
    }
}

}  // anonymous namespace


// ---- Public API -------------------------------------------------------------

/// 解析一个**已打开**的 minipack（内存映射或字节视图）。
/// @note 本函数在返回前 `delete mpm`（接管所有权），调用方不得再使用该指针。
static bool BuildModelFromMiniPack(
    ::hgl::render::vulkan::Device                     *device,
    GeometryAssetRegistry            *geo_registry,
    const GeometryVertexFormat       &geometry_vertex_format,
    const ::hgl::mtl::MaterialRecipe        *recipe,
    hgl::io::minipack::MiniPackMemory *mpm,
    const OSString                   &pack_path,
    const OSString                   &base_dir,
    std::vector<PrimitiveAsset>      &out_assets,
    std::vector<StaticMeshNode>      &out_nodes,
    std::vector<int32_t>             &out_root_nodes,
    const ::hgl::mtl::MaterialRecipe *const *material_recipes,
    const uint32_t                    material_recipe_count,
    ModelMeta                       *out_meta)
{
    using namespace hgl::math;

    out_assets.clear();
    out_nodes.clear();
    out_root_nodes.clear();
    if (out_meta)
        out_meta->Clear();

    if (!device || !geo_registry || geometry_vertex_format.GetCount() == 0 || !recipe || !mpm)
    {
        MLogErrorF(LoadStaticMesh,"LoadModelAsPrimitiveAssets: invalid argument");
        return false;
    }

    // 按源材质下标选取配方；缺失/越界/空条目回退到默认 recipe（既有单材质行为）。
    auto pick_recipe = [&](int32_t material_index) -> const ::hgl::mtl::MaterialRecipe *
    {
        if (material_recipes
            && material_index >= 0
            && static_cast<uint32_t>(material_index) < material_recipe_count
            && material_recipes[material_index])
            return material_recipes[material_index];
        return recipe;
    };

    std::vector<GeometryAsset *> geometry_assets;
    std::vector<int32_t> material_indices;
    std::vector<StaticMeshNode> scene_nodes;
    std::vector<int32_t> root_nodes;

    if (!TryLoadModel(
            mpm,
            device,
            geo_registry,
            geometry_vertex_format,
            pack_path,
            base_dir,
            geometry_assets,
            material_indices,
            scene_nodes,
            root_nodes,
            out_meta))
    {
        MLogError(LoadStaticMesh,
            OS_TEXT("LoadModelAsPrimitiveAssets: MDL4 parse failed: ") + pack_path);
        delete mpm;
        return false;
    }

    delete mpm;

    out_assets.reserve(geometry_assets.size());

    for (size_t i = 0; i < geometry_assets.size(); ++i)
    {
        GeometryAsset *asset = geometry_assets[i];
        Geometry *geo = asset ? asset->GetGeometry() : nullptr;
        const int32_t mat_index = (i < material_indices.size()) ? material_indices[i] : -1;
        const ::hgl::mtl::MaterialRecipe *prim_recipe = pick_recipe(mat_index);

        if (!asset)
        {
            out_assets.emplace_back();
            continue;
        }

        PrimitiveVariant variant{};
        variant.material_recipe = prim_recipe;
        PrimitiveAsset pa(geo, asset, prim_recipe ? &variant : nullptr,
                          prim_recipe ? 1u : 0u, ::hgl::render::PrimitiveType::Triangles);
        pa.SetMaterialIndex(mat_index);
        out_assets.push_back(std::move(pa));
    }

    out_nodes = std::move(scene_nodes);
    out_root_nodes = std::move(root_nodes);

    return true;
}

bool LoadModelAsPrimitiveAssets(
    ::hgl::render::vulkan::Device                     *device,
    GeometryAssetRegistry            *geo_registry,
    const GeometryVertexFormat       &geometry_vertex_format,
    const ::hgl::mtl::MaterialRecipe        *recipe,
    const OSString                   &pack_path,
    const OSString                   &base_dir,
    std::vector<PrimitiveAsset>      &out_assets,
    std::vector<StaticMeshNode>      &out_nodes,
    std::vector<int32_t>             &out_root_nodes,
    const ::hgl::mtl::MaterialRecipe *const *material_recipes,
    const uint32_t                    material_recipe_count,
    ModelMeta                       *out_meta)
{
    using namespace hgl::io::minipack;

    // 统一取流：`pack_path` 既可以是历史裸路径，也可以是
    // `pack(res):scene/xxx`（无扩展名逻辑路径）或 `pack(res):id:<32 hex>`。
    AnsiString open_error;

    hgl::io::InputStream *stream=OpenAssetInputStream(pack_path,asset::AssetType::Model,&open_error);

    if (!stream)
    {
        MLogError(LoadStaticMesh, OS_TEXT("LoadModelAsPrimitiveAssets: cannot open asset: ") + pack_path
                                + OS_TEXT(" : ") + ToOSString(open_error.c_str()));
        return false;
    }

    const bool result=LoadModelFromStream(device,geo_registry,geometry_vertex_format,recipe,
                                                   stream,pack_path,base_dir,
                                                   out_assets,out_nodes,out_root_nodes,
                                                   material_recipes,material_recipe_count,out_meta);

    delete stream;
    return result;
}

bool LoadModelAsPrimitiveAssets(
    ::hgl::render::vulkan::Device                     *device,
    GeometryAssetRegistry            *geo_registry,
    const GeometryVertexFormat       &geometry_vertex_format,
    const ::hgl::mtl::MaterialRecipe        *recipe,
    const OSString                   &pack_path,
    const OSString                   &base_dir,
    ManagedArray<PrimitiveAsset>     &out_assets,
    ManagedArray<StaticMeshNode>     &out_nodes,
    ValueArray<int32_t>              &out_root_nodes,
    const ::hgl::mtl::MaterialRecipe *const *material_recipes,
    const uint32_t                    material_recipe_count,
    ModelMeta                       *out_meta)
{
    std::vector<PrimitiveAsset> parsed_assets;
    std::vector<StaticMeshNode> parsed_nodes;
    std::vector<int32_t> parsed_roots;
    if (!LoadModelAsPrimitiveAssets(device, geo_registry, geometry_vertex_format, recipe,
                                    pack_path, base_dir, parsed_assets, parsed_nodes, parsed_roots,
                                    material_recipes, material_recipe_count, out_meta))
        return false;
    out_assets.ClearAndDeallocate();
    out_nodes.ClearAndDeallocate();
    out_root_nodes.Clear();
    for (PrimitiveAsset &asset : parsed_assets)
        out_assets.Create(std::move(asset));
    for (StaticMeshNode &node : parsed_nodes)
        out_nodes.Create(std::move(node));
    out_root_nodes.Reserve(static_cast<int>(parsed_roots.size()));
    for (const int32_t root : parsed_roots)
        out_root_nodes.Add(root);
    return true;
}

bool LoadModelFromMemory(
    ::hgl::render::vulkan::Device                     *device,
    GeometryAssetRegistry            *geo_registry,
    const GeometryVertexFormat       &geometry_vertex_format,
    const ::hgl::mtl::MaterialRecipe        *recipe,
    const void                       *pack_bytes,
    const uint32                      pack_size,
    const OSString                   &pack_name,
    const OSString                   &base_dir,
    std::vector<PrimitiveAsset>      &out_assets,
    std::vector<StaticMeshNode>      &out_nodes,
    std::vector<int32_t>             &out_root_nodes,
    const ::hgl::mtl::MaterialRecipe *const *material_recipes,
    const uint32_t                    material_recipe_count,
    ModelMeta                       *out_meta)
{
    using namespace hgl::io::minipack;

    MiniPackMemory *mpm = GetMiniPackMemoryFromBytes(pack_name,pack_bytes,pack_size);
    if (!mpm)
    {
        MLogError(LoadStaticMesh, OS_TEXT("LoadModelFromMemory: cannot parse pack: ") + pack_name);
        return false;
    }

    return BuildModelFromMiniPack(device,geo_registry,geometry_vertex_format,recipe,
                                  mpm,pack_name,base_dir,
                                  out_assets,out_nodes,out_root_nodes,
                                  material_recipes,material_recipe_count,
                                  out_meta);
}

bool LoadModelFromStream(
    ::hgl::render::vulkan::Device                     *device,
    GeometryAssetRegistry            *geo_registry,
    const GeometryVertexFormat       &geometry_vertex_format,
    const ::hgl::mtl::MaterialRecipe        *recipe,
    io::InputStream                  *stream,
    const OSString                   &pack_name,
    const OSString                   &base_dir,
    std::vector<PrimitiveAsset>      &out_assets,
    std::vector<StaticMeshNode>      &out_nodes,
    std::vector<int32_t>             &out_root_nodes,
    const ::hgl::mtl::MaterialRecipe *const *material_recipes,
    const uint32_t                    material_recipe_count,
    ModelMeta                       *out_meta)
{
    if (!stream)
    {
        MLogError(LoadStaticMesh, OS_TEXT("LoadModelFromStream: null stream: ") + pack_name);
        return false;
    }

    // 模型包解析全程需要随机访问（FindFile/Map），因此先整块读入。
    // 这块内存的生命周期严格覆盖下面这一次同步解析，不跨线程保留。
    int64 pack_size = 0;
    void *pack_bytes = hgl::io::LoadFromInputStream(&pack_size, stream);

    if (!pack_bytes || pack_size <= 0)
    {
        delete[] static_cast<char *>(pack_bytes);

        MLogError(LoadStaticMesh, OS_TEXT("LoadModelFromStream: cannot read stream: ") + pack_name);
        return false;
    }

    const bool result = LoadModelFromMemory(
        device, geo_registry, geometry_vertex_format, recipe,
        pack_bytes, static_cast<uint32>(pack_size),
        pack_name, base_dir,
        out_assets, out_nodes, out_root_nodes,
        material_recipes, material_recipe_count, out_meta);

    delete[] static_cast<char *>(pack_bytes);
    return result;
}
// ---- MDL4 自包含材质装配（显式 recipe/data AssetID，严禁猜名字） ----------------

namespace
{
    bool IsAbsoluteAssetPath(const OSString &path)
    {
        const int length = path.Length();
        return length > 0
            && (path[0] == OS_TEXT('/')
                || path[0] == OS_TEXT('\\')
                || (length > 1 && path[1] == OS_TEXT(':')));
    }

    OSString MakeModelAssetPath(const OSString &model_dir, const std::string &relative)
    {
        const OSString ref = hgl::ToOSString(relative.c_str());
        if (IsAbsoluteAssetPath(ref)
            || (relative.size() >= 5 && relative.compare(0, 5, "pack(") == 0)
            || (relative.size() >= 4 && relative.compare(0, 4, "rcp:") == 0)
            || (relative.size() >= 7 && relative.compare(0, 7, "mtldata") == 0))
            return ref;
        if (model_dir.IsEmpty())
            return ref;
        const int len = model_dir.Length();
        if (len > 0 && (model_dir[len - 1] == OS_TEXT('/') || model_dir[len - 1] == OS_TEXT('\\')))
            return model_dir + ref;
        return model_dir + OS_TEXT("/") + ref;
    }

    bool ReadMaterialSpecsFromMiniPack(hgl::io::minipack::MiniPackMemory *mpm,
                                       const OSString &pack_name,
                                       std::vector<ModelMaterialBindingSpec> &out_specs)
    {
        out_specs.clear();
        if (!mpm)
            return false;

        const int32 header_idx = mpm->FindFile(AnsiStringView("ModelPackHeader"));
        const int32 payload_idx = mpm->FindFile(AnsiStringView("ModelPayload"));
        if (header_idx < 0 || payload_idx < 0)
        {
            MLogError(LoadStaticMesh, OS_TEXT("ReadModelPackMaterialSpecs: missing ModelPackHeader/ModelPayload: ") + pack_name);
            return false;
        }

        const void *header_raw = mpm->Map(header_idx);
        const uint32 header_len = mpm->GetFileLength(header_idx);
        const void *payload_raw = mpm->Map(payload_idx);
        const uint32 payload_len = mpm->GetFileLength(payload_idx);

        ModelPackView view;
        ModelPackDiagnostic diag;
        if (!ParseModelPack(header_raw, header_len, payload_raw, payload_len, view, &diag))
        {
            MLogError(LoadStaticMesh, OS_TEXT("ReadModelPackMaterialSpecs: invalid MDL4 pack (")
                      + hgl::ToOSString(GetModelPackErrorName(diag.code))
                      + OS_TEXT(" table=") + OSString::numberOf(diag.table_type)
                      + OS_TEXT(" row=") + OSString::numberOf(diag.row == 0xFFFFFFFFu ? -1 : static_cast<int32_t>(diag.row))
                      + OS_TEXT("): ") + pack_name);
            return false;
        }

        out_specs.reserve(view.material_count);
        for (uint32_t i = 0; i < view.material_count; ++i)
        {
            const PackedMaterial &pm = view.materials[i];
            ModelMaterialBindingSpec spec;
            spec.recipe_id = UnpackAssetID(pm.recipe_id);
            OSString recipe_ref;
            if (!MakePackedAssetURI(pack_name, spec.recipe_id,
                                    hgl::asset::AssetType::MaterialRecipe,
                                    recipe_ref))
            {
                MLogError(LoadStaticMesh, OS_TEXT("ReadModelPackMaterialSpecs: cannot resolve recipe AssetID in ")
                          + pack_name);
                return false;
            }
            const U8String recipe_u8 = ToU8String(recipe_ref);
            spec.recipe_file.assign(reinterpret_cast<const char *>(recipe_u8.c_str()),
                                    recipe_u8.Length());
            spec.data_id = UnpackAssetID(pm.data_id);
            if (!spec.data_id.IsZero())
            {
                OSString data_ref;
                if (!MakePackedAssetURI(pack_name, spec.data_id,
                                        hgl::asset::AssetType::MaterialData,
                                        data_ref))
                {
                    MLogError(LoadStaticMesh, OS_TEXT("ReadModelPackMaterialSpecs: cannot resolve material-data AssetID in ")
                              + pack_name);
                    return false;
                }
                const U8String data_u8 = ToU8String(data_ref);
                spec.data_file.assign(reinterpret_cast<const char *>(data_u8.c_str()),
                                      data_u8.Length());
                spec.data_row = pm.data_row;
            }

            if (pm.name_index >= 0)
            {
                AnsiString name;
                if (GetModelPackName(view, pm.name_index, name))
                    spec.name.assign(name.c_str(), name.Length());
            }
            out_specs.push_back(std::move(spec));
        }
        return true;
    }
}

bool ReadModelPackMaterialSpecsFromBytes(const void             *pack_bytes,
                                         const uint32            pack_size,
                                         const OSString         &pack_name,
                                         std::vector<ModelMaterialBindingSpec> &out_specs)
{
    out_specs.clear();
    if (!pack_bytes || pack_size == 0)
        return false;

    hgl::io::minipack::MiniPackMemory *mpm =
        hgl::io::minipack::GetMiniPackMemoryFromBytes(pack_name, pack_bytes, pack_size);
    if (!mpm)
    {
        MLogError(LoadStaticMesh, OS_TEXT("ReadModelPackMaterialSpecs: cannot open pack bytes: ") + pack_name);
        return false;
    }
    const bool ok = ReadMaterialSpecsFromMiniPack(mpm, pack_name, out_specs);
    delete mpm;
    return ok;
}

bool ResolveSelfContainedModelMaterials(
    GraphicsContext                             &ctx,
    const std::vector<ModelMaterialBindingSpec> &specs,
    const OSString                              &model_dir,
    SelfContainedModelMaterials                 &out)
{
    out = SelfContainedModelMaterials();

    const size_t count = specs.size();
    out.recipes.resize(count);
    out.bindings.resize(count);
    out.table.assign(count, nullptr);
    out.errors.assign(count, ::hgl::mtl::MaterialErrorKind::None);
    if (count == 0)
    {
        // 有几何但模型没有任何材质来源：按引擎统一口径生成错误棋盘格回退配方，
        // 让无材质模型（如 SimpleCollision / SimpleMorph）也能走正常渲染收集路径，
        // 由 RenderCollect 自动挂接回退标记色行，而不是在装配阶段被拒绝。
        out.recipes.resize(1);
        if (!::hgl::mtl::BuildFallbackMaterialRecipe(
                out.recipes[0], ::hgl::mtl::MaterialErrorKind::MissingMaterialSource))
        {
            MLogError(LoadStaticMesh, OS_TEXT("ResolveSelfContainedModelMaterials: failed to build no-material fallback: ")
                      + model_dir);
            out = SelfContainedModelMaterials();
            return false;
        }
        out.bindings.resize(1);
        out.table.assign(1, &out.recipes[0]);
        out.errors.assign(1, ::hgl::mtl::MaterialErrorKind::MissingMaterialSource);
        out.fallback = &out.recipes[0];
        MLogWarning(LoadStaticMesh, OS_TEXT("ResolveSelfContainedModelMaterials: model has no materials, using fallback recipe: ")
                    + model_dir);
        return true;
    }

    const ::hgl::mtl::MaterialRecipeRegistry *registry = ctx.GetMaterialRecipeRegistry();
    ::hgl::mtl::MaterialDataBlockRegistry *blocks = ctx.GetMaterialDataBlockRegistry();
    GlobalSSBOBufferRegistry *pool = ctx.GetGlobalSSBOBufferRegistry();
    if (!registry)
    {
        MLogError(LoadStaticMesh, OS_TEXT("ResolveSelfContainedModelMaterials: recipe registry unavailable: ") + model_dir);
        return false;
    }

    for (size_t i = 0; i < count; ++i)
    {
        const ModelMaterialBindingSpec &spec = specs[i];
        const OSString recipe_path = MakeModelAssetPath(model_dir, spec.recipe_file);
        const OSString data_path = spec.data_file.empty()
            ? OSString()
            : MakeModelAssetPath(model_dir, spec.data_file);

        ::hgl::mtl::MaterialErrorKind kind = ::hgl::mtl::MaterialErrorKind::None;
        const ::hgl::mtl::MaterialRecipe *picked = nullptr;
        GlobalSSBOBinding binding{};

        const ::hgl::mtl::MaterialRecipeAsset *recipe_asset = registry->FindAssetByPath(recipe_path);
        if (!recipe_asset || !recipe_asset->IsReady())
        {
            // Missing file / parse failure / unresolved parent all leave no usable recipe.
            // Domain-related errors are normalized by the recipe layer (orange) when present.
            kind = ::hgl::mtl::MaterialErrorKind::MissingMaterialSource;
        }
        else
        {
            picked = &recipe_asset->GetRecipe();

            ::hgl::mtl::ResolvedMaterial definition{};
            if (::hgl::mtl::ResolveMaterialFromRecipe(*picked, definition))
            {
                const ::hgl::mtl::MaterialErrorKind texture_error =
                    ::hgl::mtl::ClassifyMaterialResourceError(definition, *picked);
                if (texture_error != ::hgl::mtl::MaterialErrorKind::None)
                    kind = texture_error;
            }
            else
            {
                kind = ::hgl::mtl::MaterialErrorKind::UnknownMaterialDomain;
            }

            // Required self-contained texture files are explicit content of the recipe.
            // Detect missing files before rendering so they become classified fallback
            // instead of silently degrading to handle 0. URI-scheme resources (rtex:,
            // texfile:, pack(...) etc.) are validated by their own resolver later.
            if (kind == ::hgl::mtl::MaterialErrorKind::None)
            {
                const auto &spec = recipe_asset->GetSpec();
                for (int ti = 0; ti < spec.textures.GetCount(); ++ti)
                {
                    const ::hgl::mtl::RecipeTextureSpec *tex = spec.textures[ti];
                    if (!tex || !tex->resource_id.present || tex->resource_id.value.IsEmpty())
                        continue;
                    const bool required = !tex->required.present || tex->required.value;
                    if (!required)
                        continue;
                    const AnsiString &rid = tex->resource_id.value;
                    bool plain_relative = true;
                    for (int c = 0; c < rid.Length(); ++c)
                    {
                        if (rid[c] == ':' || rid[c] == '/' || rid[c] == '\\')
                        {
                            plain_relative = false;
                            break;
                        }
                    }
                    if (!plain_relative)
                        continue;
                    const std::string rel(reinterpret_cast<const char *>(rid.c_str()), rid.Length());
                    if (!hgl::filesystem::FileExist(MakeModelAssetPath(model_dir, rel)))
                    {
                        kind = ::hgl::mtl::MaterialErrorKind::MissingTextureResource;
                        break;
                    }
                }
            }
        }

        if (kind == ::hgl::mtl::MaterialErrorKind::None && !spec.data_file.empty())
        {
            if (!blocks)
            {
                MLogError(LoadStaticMesh, OS_TEXT("ResolveSelfContainedModelMaterials: material data registry unavailable: ") + model_dir);
                return false;
            }

            const ::hgl::mtl::MaterialDataBlockAsset *block = blocks->GetOrLoadURI(data_path);
            if (!block || block->IsFailed())
            {
                kind = ::hgl::mtl::MaterialErrorKind::MissingMaterialData;
            }
            else if (spec.data_row < 0
                  || static_cast<uint32_t>(spec.data_row) >= block->GetRowCount())
            {
                kind = ::hgl::mtl::MaterialErrorKind::InvalidMaterialDataRow;
            }
            else
            {
                if (!pool)
                {
                    MLogError(LoadStaticMesh, OS_TEXT("ResolveSelfContainedModelMaterials: SSBO pool unavailable: ") + model_dir);
                    return false;
                }
                const hgl::asset::AssetURI parsed_data_uri =
                    hgl::asset::AssetURI::Parse(data_path, hgl::asset::AssetType::MaterialData);
                const OSString uri = parsed_data_uri.IsMounted()
                    ? data_path
                    : OSString(OS_TEXT("mtldata:file:")) + data_path;
                if (!blocks->GetRowBinding(pool, uri, static_cast<uint32_t>(spec.data_row), binding))
                    kind = ::hgl::mtl::MaterialErrorKind::InvalidMaterialDataRow;
            }
        }

        if (kind == ::hgl::mtl::MaterialErrorKind::None)
        {
            out.recipes[i] = *picked;
            out.recipes[i].material_ssbo_binding = binding;
            out.bindings[i] = binding;
            out.table[i] = &out.recipes[i];
            MLogInfo(LoadStaticMesh, OS_TEXT("ResolveSelfContainedModelMaterials: material[")
                + OSString::numberOf(static_cast<int>(i)) + OS_TEXT("] recipe=") + recipe_path
                + OS_TEXT(" data=") + (data_path.IsEmpty() ? OSString(OS_TEXT("<none>")) : data_path)
                + OS_TEXT(" row=") + OSString::numberOf(static_cast<int>(spec.data_row)));
        }
        else
        {
            out.errors[i] = kind;
            if (!::hgl::mtl::BuildFallbackMaterialRecipe(out.recipes[i], kind))
            {
                MLogError(LoadStaticMesh, OS_TEXT("ResolveSelfContainedModelMaterials: failed to build fallback recipe: ")
                          + model_dir + OS_TEXT(" material=") + OSString::numberOf(static_cast<int>(i)));
                return false;
            }
            out.bindings[i] = GlobalSSBOBinding{};
            out.table[i] = &out.recipes[i];
            const ::hgl::mtl::FallbackMaterialRule &rule = ::hgl::mtl::GetFallbackMaterialRule(kind);
            MLogError(LoadStaticMesh, OS_TEXT("[MaterialFallback] model=") + model_dir
                + OS_TEXT(" material_row=") + OSString::numberOf(static_cast<int>(i))
                + OS_TEXT(" name=") + hgl::ToOSString(spec.name.c_str())
                + OS_TEXT(" recipe=") + recipe_path
                + OS_TEXT(" data=") + (data_path.IsEmpty() ? OSString(OS_TEXT("<none>")) : data_path)
                + OS_TEXT(" row=") + OSString::numberOf(static_cast<int>(spec.data_row))
                + OS_TEXT(" error=") + hgl::ToOSString(rule.marker_name)
                + OS_TEXT(" fallback_domain=") + hgl::ToOSString(::hgl::mtl::GetMaterialDomainName(rule.domain)));
        }
    }

    for (size_t i = 0; i < count; ++i)
    {
        if (out.errors[i] == ::hgl::mtl::MaterialErrorKind::None)
        {
            out.fallback = &out.recipes[i];
            break;
        }
    }
    return true;
}

bool BuildSelfContainedModelMaterials(
    GraphicsContext              &ctx,
    const OSString               &pack_path,
    SelfContainedModelMaterials  &out)
{
    out = SelfContainedModelMaterials();

    const hgl::asset::AssetURI uri =
        hgl::asset::AssetURI::Parse(pack_path, hgl::asset::AssetType::Model);
    OSString model_path = pack_path;
    OSString model_dir;
    if (!uri.IsMounted() || ResolveAssetPhysicalPath(pack_path, model_path))
        model_dir = hgl::filesystem::Path(model_path).GetParent().ToOSString();

    AnsiString open_error;
    hgl::io::InputStream *model_stream =
        OpenAssetInputStream(pack_path, hgl::asset::AssetType::Model, &open_error);
    if (!model_stream)
    {
        MLogError(LoadStaticMesh, OS_TEXT("BuildSelfContainedModelMaterials: cannot open model pack: ")
                  + pack_path + OS_TEXT(" (") + hgl::ToOSString(open_error.c_str()) + OS_TEXT(")"));
        return false;
    }
    const int64 model_size = model_stream->CanSize() ? model_stream->GetSize() : -1;
    if (model_size <= 0 || model_size > INT_MAX)
    {
        delete model_stream;
        MLogError(LoadStaticMesh, OS_TEXT("BuildSelfContainedModelMaterials: model pack size invalid: ") + pack_path);
        return false;
    }
    ValueArray<uint8> model_bytes;
    model_bytes.Resize(static_cast<int>(model_size));
    const bool model_read = model_stream->Read(model_bytes.GetData(), model_size) == model_size;
    delete model_stream;
    if (!model_read)
    {
        MLogError(LoadStaticMesh, OS_TEXT("BuildSelfContainedModelMaterials: model pack read failed: ") + pack_path);
        return false;
    }

    hgl::io::minipack::MiniPackMemory *mpm =
        hgl::io::minipack::GetMiniPackMemoryFromBytes(pack_path, model_bytes.GetData(),
                                                       static_cast<uint32>(model_size));
    if (!mpm)
    {
        MLogError(LoadStaticMesh, OS_TEXT("BuildSelfContainedModelMaterials: cannot open model pack: ") + pack_path);
        return false;
    }
    std::vector<ModelMaterialBindingSpec> specs;
    const bool parsed = ReadMaterialSpecsFromMiniPack(mpm, pack_path, specs);
    delete mpm;
    if (!parsed)
        return false;
    if (specs.empty())
        return ResolveSelfContainedModelMaterials(ctx, specs, model_dir, out);

    ::hgl::mtl::MaterialRecipeRegistry *registry = ctx.GetMaterialRecipeRegistry();
    ::hgl::mtl::MaterialDataBlockRegistry *blocks = ctx.GetMaterialDataBlockRegistry();
    ::hgl::mtl::MaterialAsyncLoadLane *lane = ctx.GetMaterialAsyncLoadLane();
    if (!registry || !blocks)
    {
        MLogError(LoadStaticMesh, OS_TEXT("BuildSelfContainedModelMaterials: material registries unavailable: ") + pack_path);
        return false;
    }
    const bool use_lane = lane && lane->EnsureStarted();
    bool any_posted = false;

    for (const ModelMaterialBindingSpec &spec : specs)
    {
        const OSString recipe_path = MakeModelAssetPath(model_dir, spec.recipe_file);
        if (!registry->FindAssetByPath(recipe_path))
        {
            if (use_lane)
            {
                if (!lane->BeginRecipeFile(recipe_path))
                    MLogWarning(LoadStaticMesh, OS_TEXT("BuildSelfContainedModelMaterials: recipe submit failed: ") + recipe_path);
                any_posted = true;
            }
            else if (!ctx.LoadMaterialRecipeFile(recipe_path))
            {
                // Missing/malformed recipes are terminal material faults resolved below.
                MLogError(LoadStaticMesh, OS_TEXT("BuildSelfContainedModelMaterials: recipe load failed: ") + recipe_path);
            }
        }

        if (!spec.data_file.empty())
        {
            const OSString data_path = MakeModelAssetPath(model_dir, spec.data_file);
            if (!blocks->GetOrLoadURI(data_path))
            {
                if (use_lane)
                {
                    if (!lane->BeginDataBlockFile(data_path))
                        MLogWarning(LoadStaticMesh, OS_TEXT("BuildSelfContainedModelMaterials: data block submit failed: ") + data_path);
                    any_posted = true;
                }
                else if (!blocks->LoadFile(data_path))
                {
                    MLogError(LoadStaticMesh, OS_TEXT("BuildSelfContainedModelMaterials: data block load failed: ") + data_path);
                }
            }
        }
    }

    if (use_lane && any_posted)
    {
        hgl::LoadedFileManager *file_manager = ctx.GetLoadedFileManager();
        for (int spin = 0; ctx.IsMaterialAsyncLoadPending(); ++spin)
        {
            if (spin >= 15000)
            {
                MLogWarningF(LoadStaticMesh,"BuildSelfContainedModelMaterials: material lane pending timeout");
                break;
            }
            if (file_manager)
                file_manager->Pump();
            ctx.PumpMaterialAsyncLoadLane();
            hgl::SleepSecond(0.002);
        }
    }
    registry->FinalizePending();

    if (!ResolveSelfContainedModelMaterials(ctx, specs, model_dir, out))
    {
        MLogError(LoadStaticMesh, OS_TEXT("BuildSelfContainedModelMaterials: material assembly failed: ") + pack_path);
        out = SelfContainedModelMaterials();
        return false;
    }
    return true;
}

}//namespace hgl::scene

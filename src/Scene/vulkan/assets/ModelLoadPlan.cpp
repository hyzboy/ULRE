#include <hgl/scene/vulkan/assets/ModelLoadPlan.h>

#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/scene/vulkan/assets/ModelDependencyExtractor.h>
#include <hgl/scene/mesh/ModelPackFormat.h>
#include <hgl/asset/AssetSource.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/io/InputStream.h>
#include <hgl/io/MiniPack.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>

#include <cstring>

using namespace hgl::asset;
using namespace hgl::scene::modelpack;

DEFINE_LOGGER_MODULE(ModelPlan)
USE_MODULE_LOGGER(ModelPlan)

namespace hgl::scene
{
    namespace
    {
        inline AnsiString ToAnsi(const U8String &str)
        {
            return AnsiString(reinterpret_cast<const char *>(str.c_str()), str.Length());
        }

        AnsiString AnsiFromOS(const os_char *str)
        {
            if(str == nullptr)
                return AnsiString();
            return ToAnsi(ToU8String(OSString(str)));
        }

        int LastSeparator(const AnsiString &str)
        {
            const int len = str.Length();
            int       res = -1;

            for(int i = 0; i < len; i++)
                if(str[i] == '/' || str[i] == '\\')
                    res = i;

            return res;
        }

        /// 取目录部分（不含末尾分隔符）。没有分隔符时返回空串。
        AnsiString DirNameOf(const AnsiString &path)
        {
            const int sep = LastSeparator(path);

            if(sep <= 0)
                return AnsiString();

            return path.SubString(0, sep);
        }

        AssetDepKind KindFromType(asset::AssetType type)
        {
            switch(type)
            {
                case AssetType::Geometry:        return AssetDepKind::Geometry;
                case AssetType::Texture:         return AssetDepKind::Texture;
                case AssetType::MaterialRecipe:  return AssetDepKind::MaterialRecipe;
                case AssetType::MaterialData:    return AssetDepKind::MaterialData;
                case AssetType::Model:           return AssetDepKind::Model;
                case AssetType::Primitive:       return AssetDepKind::Primitive;
                case AssetType::Environment:     return AssetDepKind::Environment;
                case AssetType::Skeleton:        return AssetDepKind::Skeleton;
                case AssetType::Animation:       return AssetDepKind::Animation;
                default:                         return AssetDepKind::Material;
            }
        }

        /// 读一个资产的全部字节（调用方负责 delete[]）。
        void *ReadAllBytes(const AnsiString &ref, int64 &out_size, AnsiString &out_error)
        {
            out_size = 0;

            io::InputStream *stream = OpenAssetInputStream(ToOSString(ref.c_str()),
                                                          AssetType::Unknown, &out_error);

            if(stream == nullptr)
                return nullptr;

            void *bytes = io::LoadFromInputStream(&out_size, stream);

            delete stream;

            if(bytes && out_size <= 0)
            {
                delete[] static_cast<char *>(bytes);
                bytes = nullptr;
            }

            return bytes;
        }
    }//anonymous namespace

    int ModelLoadPlan::CountOf(AssetDepKind kind) const
    {
        int count = 0;

        for(int i = 0; i < tasks.GetCount(); i++)
            if(tasks[i].kind == kind)
                count++;

        return count;
    }

    namespace
    {
        /**
         * 计划单构建的共用主体。
         *
         * 字节由调用方提供：本函数**不读盘、不释放字节**。异步流送里同一份
         * 字节要同时喂给「依赖提取」与「场景解析」，重复读盘是纯浪费。
         */
        bool BuildPlanFromBytes(const AnsiString &scene_ref,
                                const void *pack_bytes,
                                const uint32 pack_size,
                                ModelLoadPlan &out,
                                AssetLoadGraph *out_graph,
                                AnsiString *out_error)
        {
            const OSString        model_os = ToOSString(scene_ref.c_str());
            const asset::AssetURI uri      = asset::AssetURI::Parse(model_os, AssetType::Model);

            io::minipack::MiniPackMemory *mpm =
                io::minipack::GetMiniPackMemoryFromBytes(model_os, pack_bytes, pack_size);

            if (mpm == nullptr)
            {
                if(out_error)
                    *out_error = "cannot parse model pack";

                FLogErrorF("构建装载计划失败：模型包无法解析 {}", scene_ref.c_str());
                return false;
            }

        // 依赖提取与配方匹配共用的图。调用方不需要时也必须有实体。
        AssetLoadGraph local_graph;
        AssetLoadGraph &graph = (out_graph ? *out_graph : local_graph);

        graph.Clear();

        AnsiString base_dir;

        if(uri.IsMounted())
            base_dir = DirNameOf(AnsiFromOS(uri.target.c_str()));
        else
            base_dir = DirNameOf(scene_ref);

        bool ok = false;

        const int32 header_idx  = mpm->FindFile(AnsiStringView("ModelPackHeader"));
        const int32 payload_idx = mpm->FindFile(AnsiStringView("ModelPayload"));

        if(header_idx >= 0 && payload_idx >= 0)
        {
            const void  *header_raw  = mpm->Map(header_idx);
            const uint32 header_len  = mpm->GetFileLength(header_idx);
            const void  *payload_raw = mpm->Map(payload_idx);
            const uint32 payload_len = mpm->GetFileLength(payload_idx);

            if(header_raw && payload_raw && header_len > 0 && payload_len > 0)
            {
                ManagedArray<ModelMaterialEntry> materials;

                int edge_count = 0;

                ok = ExtractModelDependencies(header_raw, header_len,
                                              payload_raw, payload_len,
                                              base_dir, scene_ref,
                                              graph, &edge_count, &materials);

                if(ok)
                {
                    // 模型包已显式给出每行材质的 recipe/data 引用；此处只解析这些
                    // 确切配方里的纹理引用，不再按目录或名称猜配方身份。
                    for(int i = 0; i < materials.GetCount(); i++)
                    {
                        const ModelMaterialEntry *mat = materials[i];

                        if(mat == nullptr)
                            continue;

                        const asset::AssetURI recipe_uri =
                            asset::AssetURI::Parse(ToOSString(mat->recipe_open_ref.c_str()),
                                                   AssetType::MaterialRecipe);
                        AssetID recipe_id;
                        const bool recipe_uses_id = recipe_uri.GetIDTarget(recipe_id)
                            || asset::ParseAssetIDTarget(ToU8String(mat->recipe_open_ref),
                                                         recipe_id);
                        const AnsiString recipe_identity_ref = recipe_uses_id
                            ? mat->recipe_open_ref
                            : JoinAssetRef(base_dir, mat->recipe_ref);
                        const AnsiString recipe_open_ref = recipe_uses_id
                            ? mat->recipe_open_ref
                            : (uri.IsMounted()
                                ? (MakePackSegment(uri.pack_name) + ':' + recipe_identity_ref)
                                : mat->recipe_open_ref);

                        int       recipe_edges = 0;
                        int64     content_size = 0;
                        AnsiString recipe_error;
                        void     *content = ReadAllBytes(recipe_open_ref, content_size, recipe_error);

                        if(content)
                        {
                            ExtractRecipeDependencies(static_cast<const char *>(content),
                                                      (int)content_size,
                                                      base_dir, recipe_identity_ref,
                                                      graph, &recipe_edges);
                            delete[] static_cast<char *>(content);
                        }
                        else
                        {
                            // 配方缺失/解析失败属于材质资源故障：计划仍可装载几何、
                            // 数据块和其他健康材质，由装配阶段报告分类回退。
                            FLogWarningF("配方读取失败，纹理依赖缺失：{} ({})",
                                        recipe_open_ref.c_str(), recipe_error.c_str());
                        }
                    }
                }
            }
            else
            {
                FLogErrorF("构建装载计划失败：ModelPackHeader/ModelPayload 为空 {}",
                          scene_ref.c_str());
            }
        }
        else
        {
            FLogErrorF("构建装载计划失败：缺少 ModelPackHeader/ModelPayload 条目 {}",
                      scene_ref.c_str());
        }

        delete mpm;

        if(!ok)
        {
            if(out_error && out_error->IsEmpty())
                *out_error = "scene dependency extraction failed";
            return false;
        }

        // ── 闭包 → 任务单 ────────────────────────────────────────────────────
        AssetDepKey root;

        if(!NormalizeAssetRef(scene_ref, AssetType::Model, root))
        {
            if(out_error)
                *out_error = "scene ref cannot be normalized";
            return false;
        }

        ValueArray<AssetDepKey> closure;

        out.acyclic = graph.SolveClosure(root, closure);

        // 节点的派发种类只存在于「边」上（`AssetDepKey` 不冗余存 kind）。
        // 先把全图边扫一遍建索引，闭包里的每个节点都能查到自己的种类。
        UnorderedMap<AnsiString, int> kind_index;

        for(int i = 0; i < graph.GetNodeCount(); i++)
        {
            const AssetDepKey *node = graph.GetNodeAt(i);

            if(node == nullptr)
                continue;

            int                 edge_count = 0;
            const AssetDepEdge *edges      = graph.GetDependencies(*node, &edge_count);

            for(int e = 0; e < edge_count; e++)
            {
                const AnsiString id = edges[e].target.MakeId();

                if(!kind_index.ContainsKey(id))
                    kind_index.Add(id, (int)edges[e].kind);
            }
        }

        for(int i = 0; i < closure.GetCount(); i++)
        {
            ModelLoadTask task;

            task.key       = closure[i];
            task.ref_count = graph.GetRefCount(task.key);

            int kind = 0;

            if(kind_index.Get(task.key.MakeId(), kind))
                task.kind = (AssetDepKind)kind;
            else
                task.kind = KindFromType(task.key.type);

            out.tasks.Add(task);
        }

        if(!out.acyclic)
            FLogWarningF("场景依赖图有环，装载顺序不再是严格拓扑序：{}", scene_ref.c_str());

        return true;
    }
    }//anonymous namespace

    namespace
    {
        /// 两个入口共用的前置校验与字段复位。
        bool PreparePlan(const AnsiString &scene_ref, ModelLoadPlan &out, AnsiString *out_error)
        {
            out.tasks.Clear();
            out.acyclic = true;

            if(out_error)
                out_error->Clear();

            if(scene_ref.IsEmpty())
            {
                if(out_error)
                    *out_error = "scene ref is empty";
                return false;
            }

            return true;
        }
    }//anonymous namespace

    bool BuildModelLoadPlanFromBytes(const AnsiString &scene_ref,
                                     const void *pack_bytes,
                                     const uint32 pack_size,
                                     ModelLoadPlan &out,
                                     AssetLoadGraph *out_graph,
                                     AnsiString *out_error)
    {
        if(!PreparePlan(scene_ref, out, out_error))
            return false;

        if(pack_bytes == nullptr || pack_size == 0)
        {
            if(out_error)
                *out_error = "model pack bytes is empty";

            FLogErrorF("构建装载计划失败：模型包字节为空 {}", scene_ref.c_str());
            return false;
        }

        return BuildPlanFromBytes(scene_ref, pack_bytes, pack_size, out, out_graph, out_error);
    }

    bool BuildModelLoadPlan(const AnsiString &scene_ref,
                            ModelLoadPlan &out,
                            AssetLoadGraph *out_graph,
                            AnsiString *out_error)
    {
        if(!PreparePlan(scene_ref, out, out_error))
            return false;

        int64      pack_size  = 0;
        AnsiString open_error;
        void      *pack_bytes = ReadAllBytes(scene_ref, pack_size, open_error);

        if(pack_bytes == nullptr)
        {
            if(out_error)
                *out_error = open_error.IsEmpty() ? AnsiString("cannot read scene") : open_error;

            FLogErrorF("构建装载计划失败：读不到场景 {}", scene_ref.c_str());
            return false;
        }

        const bool ok = BuildPlanFromBytes(scene_ref, pack_bytes, (uint32)pack_size,
                                           out, out_graph, out_error);

        delete[] static_cast<char *>(pack_bytes);

        return ok;
    }

    void DumpModelLoadPlan(const AnsiString &scene_ref, const ModelLoadPlan &plan)
    {
        FLogInfoF("装载计划：{} 任务={} 几何={} 配方={} 数据块={} 纹理={} 无环={}",
                 scene_ref.c_str(),
                 plan.TotalCount(),
                 plan.CountOf(AssetDepKind::Geometry),
                 plan.CountOf(AssetDepKind::MaterialRecipe),
                 plan.CountOf(AssetDepKind::MaterialData),
                 plan.CountOf(AssetDepKind::Texture),
                 plan.acyclic ? 1 : 0);

        for(int i = 0; i < plan.tasks.GetCount(); i++)
        {
            const ModelLoadTask &task = plan.tasks[i];

            FLogInfoF("  [{}] {} {} ref={}",
                     i,
                     GetAssetDepKindName(task.kind),
                     task.key.MakeId().c_str(),
                     task.ref_count);
        }
    }
}//namespace hgl::scene

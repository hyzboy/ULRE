#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/mesh/StaticMesh.h>
#include <hgl/type/String.h>
#include <vector>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{

    class GeometryAssetRegistry;
    class GeometryVertexFormat;
    enum class ModelStreamingState : uint8
    {
        Idle = 0,       ///<尚未发起
        Loading,        ///<后台读盘在途
        Ready,          ///<字节已就绪，可 `Build()`
        Failed,         ///<读盘失败（不自动重试）
        Built,          ///<已解析成资产/节点（结果被取走）
    };

    /**
     * 单个世界持有的模型包字节与主线程构建入口。
     * 读盘由共享的 AssetReadService 完成；本类只接收就绪字节并解析／建 GPU 资源。
     */
    class ModelStreamingRequest final
    {
    private:

        OSString        pack_path;
        ModelStreamingState state = ModelStreamingState::Idle;

        /// 读盘完成后由回调填入（自有缓冲：`LoadedFile` 只在回调期间有效）。
        void *          pack_bytes = nullptr;
        uint32          pack_size  = 0;

    private:

        void ReleaseBytes();

    public:

        ModelStreamingRequest()=default;
        ~ModelStreamingRequest();

        ModelStreamingRequest(const ModelStreamingRequest &)=delete;
        ModelStreamingRequest &operator=(const ModelStreamingRequest &)=delete;

    public:

        /// 丢弃本世界持有的字节，状态回到 `Idle`。不会取消其他世界的共享读取。
        void Cancel();

        /**
         * @brief 灌入调用方已经读到的字节（`pack(...)` URI 的兜底路径）。
         *
         * `LoadedFileManager::Submit` 只接受**物理路径**；包裹内路径
         * （`pack(res):xxx/yyy`）只能由上层经 `OpenAssetInputStream` 取流。
         * 取到的字节交给这里后状态直接置 `Ready`，后续 `Build()` 与异步路径
         * 完全一致 —— 上层不必为两种来源各写一套解析。
         *
         * 字节会被**拷进自有缓冲**，调用方在返回后即可释放自己的副本。
         */
        bool SetPackBytes(const void *data, uint32 size, const OSString &path);

        /// `Ready` 期间的有效字节；`Build()`/`Cancel()` 之后为 nullptr
        const void *GetPackBytes()const { return pack_bytes; }
        uint32      GetPackSize ()const { return pack_size; }

    public:     // 观察

        ModelStreamingState GetState()const{return state;}
        bool IsLoading()const{return state==ModelStreamingState::Loading;}
        bool IsReady()const{return state==ModelStreamingState::Ready;}
        bool HasFailed()const{return state==ModelStreamingState::Failed;}
        bool IsFinished()const{return state==ModelStreamingState::Built;}

        const OSString &GetPackPath()const{return pack_path;}

    public:

        /**
         * @brief 主线程解析已就绪的字节，得到图元资产与场景节点树。
         *
         * 与同步入口 `LoadModelAsPrimitiveAssets` 走同一段解析代码。
         * 成功返回 true 并置状态为 `Built`（字节随之释放）。
         *
         * @param base_dir 模型包内几何文件的基准目录（通常是包的父目录）
         * @param material_recipes 按源场景材质下标索引的配方表；为空则整场景共用
         *        `recipe`（多材质场景必须传，否则只有第 0 号材质正确）
         */
        bool Build(::hgl::render::vulkan::Device *device,
                   GeometryAssetRegistry *geo_registry,
                   const GeometryVertexFormat &geometry_vertex_format,
                   const ::hgl::mtl::MaterialRecipe *recipe,
                   const OSString &base_dir,
                   std::vector<PrimitiveAsset> &out_assets,
                   std::vector<StaticMeshNode> &out_nodes,
                   std::vector<int32_t>        &out_root_nodes,
                   const ::hgl::mtl::MaterialRecipe *const *material_recipes = nullptr,
                   const uint32_t material_recipe_count = 0,
                   ModelMeta *out_meta = nullptr);
    };//class ModelStreamingRequest
}//namespace hgl::scene

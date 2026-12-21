#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/asset/LoadedFileHandler.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/mesh/StaticMesh.h>
#include <hgl/type/String.h>
#include <vector>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl
{
    class LoadedFileManager;

    namespace io
    {
        class AsyncFileByteSource;
    }//namespace io
}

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
     * 异步场景加载请求 —— 把 `.model` 包的**读盘**搬到后台 IO 线程。
     *
     * 为什么只搬读盘：`.model` 里的几何体会在解析期建 GPU buffer，那必须留在主线程。
     * 但读盘本身（动辄几十 MB 的包）不该卡住主线程，因此拆成两段：
     *
     * ```
     * Begin(lfm, path)    → 提交读盘（状态 Loading）
     * 引擎每帧 Pump()     → OnFileLoaded 把字节拷进请求自己持有的缓冲（状态 Ready）
     * Build(...)          → 主线程解析 + 建 GPU 资源（状态 Built）
     * ```
     *
     * 「引擎每帧 Pump()」不需要额外驱动：`TextureStreamingSystem` /
     * `GeometryStreamingSystem` 已经在 `RenderPreBeginFrame` 调 `Pump()`，
     * 它派发的是**所有**完成的请求，本请求自然被覆盖。
     *
     * 生命周期：本对象必须比它的读盘请求活得久（`LoadedFileManager` 只持裸指针）。
     * 典型用法是把它作为 App 的成员，`Build()` 之后也保留到退出。
     */
    class ModelStreamingRequest final : public hgl::LoadedFileHandler
    {
    private:

        hgl::LoadedFileManager *load_manager = nullptr;

        OSString        pack_path;
        FileLoadId      request_id = 0;
        ModelStreamingState state = ModelStreamingState::Idle;

        /// 读盘完成后由回调填入（自有缓冲：`LoadedFile` 只在回调期间有效）。
        void *          pack_bytes = nullptr;
        uint32          pack_size  = 0;

    private:

        void ReleaseBytes();

    public:

        ModelStreamingRequest()=default;
        ~ModelStreamingRequest() override;

        ModelStreamingRequest(const ModelStreamingRequest &)=delete;
        ModelStreamingRequest &operator=(const ModelStreamingRequest &)=delete;

    public:

        /**
         * 发起异步读取（重复调用同一次加载是幂等的）。
         *
         * `source` 非空时字节改由字节源提供（归档型包裹、`id:` 身份寻址、
         * `builtin`/`rt` 这类折不成裸路径的引用）；`path` 此时只是查表键，
         * 需要全局唯一且不与真实文件路径撞车 —— URI 原文（`pack(x):...`）
         * 正合适。**所有权立即移交给 `LoadedFileManager`**（成功、失败、
         * 缓存命中、合并在途都算接管，由管理器负责删除），调用方不再持有。
         *
         * `callback_handler` 非空时，回调由它接收（再自行转发给本请求）：
         * 适合「请求对象可能比在途读盘先死」的宿主，用一个引用计数稳定的
         * 中继挡住悬垂回调。为空时本请求自己充当回调接收者。
         */
        bool Begin(hgl::LoadedFileManager *lfm,const OSString &path,
                   io::AsyncFileByteSource *source=nullptr,
                   hgl::LoadedFileHandler *callback_handler=nullptr);

        /// 取消在途请求（状态回到 `Idle`，缓存的字节被释放）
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
        bool SetPackBytes(const void *data, uint32 size);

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

        /// 在途读盘请求号（0 表示没有在途请求）；用于把回调反查回句柄
        FileLoadId GetRequestID()const{return request_id;}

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

    public:     // LoadedFileHandler

        void OnFileLoaded   (const FileLoadTicket &ticket,LoadedFile *file) override;
        void OnFileFailed   (const FileLoadTicket &ticket,io::AsyncFileLoadError error) override;
        void OnFileCancelled(const FileLoadTicket &ticket) override;
    };//class ModelStreamingRequest
}//namespace hgl::scene

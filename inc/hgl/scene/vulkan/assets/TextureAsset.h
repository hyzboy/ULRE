#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/scene/assets/TextureArraySpec.h>
#include<hgl/scene/assets/TextureArrayLoad.h>
#include<hgl/scene/assets/TextureURI.h>
#include<hgl/scene/texture/TextureMipStreaming.h>
#include<hgl/type/ValueArray.h>
#include<hgl/object/MetaObject.h>
#include<hgl/object/RefObject.h>
#include<hgl/type/String.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{

    class TextureManager;

    /**
     * 纹理资源**统一句柄**（`MetaObject` 派生）。
     *
     * 为什么存在：材质系统原先有两条互不相干的入口 —— `SetTextureResource(name,Texture*,Sampler*)`
     * 要求调用方**先自己同步加载**，异步路径则只能先在别处读盘再回填。两者行为不一致，
     * 而且「文件还没读」这件事在材质侧无法表达。
     *
     * 现在材质只认这一个类型，句柄自身携带两种合法状态：
     *
     * | PayloadState | 含义 | 材质侧可见 |
     * |--------------|------|-----------|
     * | `MetaOnly`   | 只有来源（文件名 / RT 名），尚无显存资源 | `GetTexture()==nullptr` |
     * | `Loading`    | 已被 `TextureStreamingSystem` 接管，异步读取/上传在途 | `GetTexture()==nullptr` |
     * | `Resident`   | 纹理已可绑定 | `GetTexture()!=nullptr` |
     * | `LoadFailed` | 读取或上传失败（可重试） | `GetTexture()==nullptr` |
     *
     * `Resident` 只表示**容器**（VkImage/VkImageView）已存在，不等于**内容**已有意义：
     * - 文件来源：读盘 + 上传完成 = 内容就绪，两者同一时刻发生；
     * - RT 来源：附件纹理在 RT 创建瞬间就存在，但此刻还没画过任何东西。若把
     *   `Resident` 直接当成"可以采样"，第一帧就会把清屏色当内容采样，而且**永远**
     *   不会重画（下游认为已就绪）。因此 RT 句柄额外带一个内容就绪位：
     *   `BindRenderTargetTexture()` 只推 `Resident`（容器就绪），内容就绪由生产方
     *   （`OffscreenWorld` 完成一次有效绘制后）调用 `MarkContentReady()` 置位。
     *   `IsReady()` = 容器就绪 **且** 内容就绪 ⇒ `CanRender` 门禁对两者一视同仁。
     *
     * 因此**不需要两套接口**：作者创建一个句柄（给文件名、给 RT 名、或给现成纹理），材质直接收下；
     * 是否已加载由 ECS 侧判断并自动驱动，加载完成后再让图元进入可渲染状态。
     *
     * 来源有两种（`TextureURIKind`）：
     * - `File`（`file:<path>` 或裸路径）：由 `TextureStreamingSystem` 驱动异步读盘上传。
     * - `RenderTarget`（`rt:<target>[:<attachment>]`）：不读盘，由 `RenderTargetManager`
     *   在附件纹理创建/重建时自动绑定，销毁时自动解绑。这使离屏输出可以直接被材质引用，
     *   无需调用方手动 `GetColorTexture()` 再包装。
     *
     * 生命周期：句柄由 `TextureManager` 的句柄表**拥有并销毁**（`TextureManager` 比任何
     * 世界/材质都活得久），材质侧只持有裸观察指针 ⇒ 不存在引用计数竞态，也不会出现
     * 「材质先释放把句柄带走、后台表还指向它」的悬垂。
     *
     * T1 契约（`rh4-texture-owner`，消费方必须遵守）：
     * - 观察指针只可读取：不得 `AddRef`/`Release` 来延长寿命，不得 `delete`，
     *   不得交给任何智能指针托管；跨帧持有请改持 `TextureHandle` 并按解析结果 fail-closed。
     * - 唯一的"在途"判据是 `IsAsyncRequested()`（等价于 `GetPayloadState()==Loading`
     *   且 `GetAsyncRequestID()` 有效）。为真表示仍有一次回调会回到这枚壳体：
     *   读盘侧经 `FindAssetByRequest()` 重新解析（表已失效 ⇒ 自然落空），
     *   **上传侧的 `GpuUploadQueueTask::user_data` 则是壳体裸指针且不再解析**。
     *   因此任何释放路径都不得销毁在途壳体（见 `TextureAssetTable::ReleaseAll()`）。
     * - 关机顺序由 `TextureManager::Release()` 保证：先排空上传队列，再释放句柄表。
     */
    class TextureAsset : public hgl::MetaObject
    {
    public:

        HGL_OBJECT(TextureAsset,hgl::MetaObject)

    private:

        TextureManager *    tex_manager     = nullptr;      ///<纹理管理器(不拥有)
        ::hgl::render::vulkan::Texture *           texture         = nullptr;      ///<Resident 状态下的实际纹理
        bool                auto_mipmaps    = false;        ///<源无 mip 链时是否自动生成
        bool                async_requested = false;        ///<异步读取已提交(防重复提交)
        uint64              async_request_id= 0;            ///<异步读取请求号(诊断用)

        TextureURIKind      source_kind     = TextureURIKind::File;
        OSString            rt_target;                      ///<RenderTarget 来源：目标名
        OSString            rt_attachment;                  ///<RenderTarget 来源：附件名
        OSString            array_uri;                      ///<TextureArray 来源：规范化 URI（身份用）
        ValueArray<TextureArrayLayerState> array_layers;    ///<TextureArray 逐层进度（由流送系统/上传回调写）
        bool                content_ready = false;
        uint32              mip_max_dimension = 0;       ///< 0=传统非流送
        uint32              mip_initial_limit = 64;          ///<内容就绪(RT:已按此目标画过一帧)

    protected:  // MetaObject 双层契约

        bool OnInitMeta() override;
        void OnReleaseMeta() override;
        bool OnLoadPayload() override;                      ///<同步兜底路径(工具/测试)
        void OnUnloadPayload() override;

    public:

        explicit TextureAsset(TextureManager *tm);
        ~TextureAsset() override = default;

    public:     // 构造入口（只在创建期调用一次）

        /** @brief 只给文件名：句柄停在 `MetaOnly`，等 ECS 侧驱动异步加载。 */
        bool SetupFromFilename(const OSString &filename,bool auto_mipmaps=false);

        /** @brief 给一张已就绪的纹理：句柄直接进入 `Resident`（包装语义，不接管所有权）。 */
        bool SetupFromTexture(::hgl::render::vulkan::Texture *tex);

        /**
         * @brief 绑定到某个 RenderTarget 的附件：句柄停在 `MetaOnly`，
         *        等 `RenderTargetManager` 创建附件后调用 `BindRenderTargetTexture` 转正。
         */
        bool SetupFromRenderTarget(const OSString &target,const OSString &attachment);

        /**
         * @brief 按层装配规约建一张 2D 数组。
         *
         * 与文件来源不同，数组**不是一张文件贴图**：它由 N 张文件按顺序拼成一列，
         * 必须在创建时一次性装配完成（层内容之后不再改写），因此这里直接完成装配并
         * 把句柄推进 `Resident`。装配失败 ⇒ `LoadFailed`，`GetTexture()==nullptr`。
         *
         * @param spec     已解析成功的规约（层数/层 URI/可选 mip 覆盖）
         * @param uri_text 规范化 URI 文本（`texarray:@name` 或 `texarray:file:path`），作句柄身份
         */
        bool SetupFromTextureArray(const TextureArraySpec &spec,const OSString &uri_text);

        /// 仅登记数组 URI 与规约路径，停在 MetaOnly 等待 TextureStreamingSystem 异步读取规约/层。
        bool SetupFromTextureArrayURI(const OSString &uri_text);

    public:     // 只读观察

        TextureManager * GetTextureManager()const{return tex_manager;}
        const OSString & GetFilename      ()const{return GetMeta().source_path;}
        ::hgl::render::vulkan::Texture *        GetTexture       ()const{return texture;}
        bool             IsReady          ()const{return texture!=nullptr && content_ready;}
        bool             IsContentReady   ()const{return content_ready;}
        bool             GetAutoMipmaps   ()const{return auto_mipmaps;}
        bool HasMipStreaming()const{return mip_max_dimension!=0;}
        uint32 GetMipMaxDimension()const{return mip_max_dimension;}
        uint32 GetMipInitialLimit()const{return mip_initial_limit;}
        void SetMipStreamingPolicy(const TextureMipPolicy &policy)
        {
            mip_max_dimension=policy.max_dimension;
            mip_initial_limit=policy.initial_mip_limit;
            if(mip_max_dimension) auto_mipmaps=false;
        }

        TextureURIKind   GetSourceKind    ()const{return source_kind;}
        bool             IsRenderTarget   ()const{return source_kind==TextureURIKind::RenderTarget;}
        bool             IsTextureArray   ()const{return source_kind==TextureURIKind::TextureArray;}
        const OSString & GetRenderTargetName()const{return rt_target;}
        const OSString & GetRenderTargetAttachment()const{return rt_attachment;}

        /// TextureArray 来源的规范化 URI 文本
        const OSString & GetTextureArrayURI()const{return array_uri;}

        // ── TextureArray 异步逐层进度 ───────────────────────────────────────
        void BeginTextureArrayLayers(uint32 layer_count);
        void SetTextureArrayLayerState(uint32 layer,TextureArrayLayerState state);
        TextureArrayLayerState GetTextureArrayLayerState(uint32 layer)const;
        uint32 GetTextureArrayLayerCount()const{return static_cast<uint32>(array_layers.GetCount());}
        uint32 GetTextureArrayReadyCount()const;
        /// 显式逐层模式：数组容器建好后可见（IsReady 仍为 false，直到整组完成）。
        void BindPendingArrayTexture(::hgl::render::vulkan::Texture2DArray *array);
        void AbandonPendingArrayTexture() { texture=nullptr; content_ready=false; }
        bool IsTextureArrayLayerReady(uint32 layer)const
        {
            return layer<static_cast<uint32>(array_layers.GetCount())
                && array_layers[layer]==TextureArrayLayerState::Ready;
        }

        /**
         * @brief 资源**身份**（材质配方绑定 / bindless 去重键的唯一来源）。
         *
         * | 来源 | 身份 | 为什么不换别的 |
         * |------|------|----------------|
         * | 文件 | 类型、mipmap 设置及路径 | **就绪前后同一值**，加载选项不同不能归并 |
         * | RT   | `rtex:<target>:<attachment>` | 附件名必须参与（同一 RT 的 color0 与 depth 是两张纹理）；不能用纹理 ID（RT 重建后 ID 会变） |
         * | 仅包装现成纹理 | `texid:<id>` | 没有来源可作身份，退回纹理 ID（与句柄化之前的推导完全一致）；恒非空 ⇒ 配方可直接绑定 |
         */
        U8String GetResourceId()const;

    public:     // 异步状态机（只由 TextureStreamingSystem 写）

        bool IsAsyncRequested()const{return async_requested;}
        uint64 GetAsyncRequestID()const{return async_request_id;}

        /// 标记已提交异步读取；`MetaOnly`/`LoadFailed` ⇒ `Loading`
        void MarkAsyncRequested(uint64 request_id);

        /// 撤销「已提交」标记（失败或取消）；`Loading` / `LoadFailed` ⇒ `MetaOnly`
        void ClearAsyncRequest();

        /// 上传完成：句柄转入 `Resident`
        bool CommitAsyncTexture(::hgl::render::vulkan::Texture *tex);

        /// 普通数组部分失败：整组标 LoadFailed，但保留失败前已可见层的
        /// 共享纹理与 Ready 快照供显式逐层消费者使用。只能由管理操作调用。
        void FailAsyncLoadPreservingTexture(const char *reason);

        /// 读取/上传失败：句柄转入 `LoadFailed`
        void FailAsyncLoad(const char *reason);

    public:     // RenderTarget 绑定（只由 RenderTargetManager 写）

        /// 附件纹理已创建/重建：句柄转入 `Resident`
        bool BindRenderTargetTexture(::hgl::render::vulkan::Texture *tex);

        /// 附件纹理即将销毁：句柄退回 `MetaOnly`（保留句柄本身，等待重建）
        void UnbindRenderTargetTexture(const char *reason);

        /**
         * @brief 生产方声明「本句柄背后的内容已经画出来了」。
         *
         * 只对 RT 来源有意义：容器早就在，内容要靠离屏 pass 真正绘制一次。
         * 由 `OffscreenWorld` 在其内部图元全部就绪并完成一次绘制后调用。
         */
        void MarkContentReady();
    };//class TextureAsset
}//namespace hgl::scene

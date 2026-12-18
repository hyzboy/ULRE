#include<hgl/log/LogModules.h>
#include<hgl/ecs/systems/render/streaming/TextureStreamingSystem.h>
#include <hgl/scene/module/detail/TextureLifecycleAccess.h>
#include <hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/ecs/support/render/WorldRenderData.h>
#include<hgl/asset/LoadedFileManager.h>
#include<hgl/asset/LoadedFileHandler.h>
#include<hgl/asset/AssetByteSource.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/asset/TextureAsset.h>
#include<hgl/scene/asset/TextureArrayLayout.h>
#include<hgl/scene/asset/TextureArraySpec.h>
#include<hgl/scene/asset/TextureURI.h>
#include<hgl/scene/asset/AssetSourceMount.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/TextureMipStreamer.h>
#include<hgl/scene/module/GpuUploadTask.h>
#include<hgl/scene/texture/TextureLoader.h>
#include<hgl/scene/texture/TextureMemoryLoader.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/type/ValueArray.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/utf.h>



namespace hgl::ecs
{
    namespace
    {
        /// 单帧最多发起几次读盘。IO 侧本来就是单线程串行，这里再限流的意义在于
        /// 压住"一帧内解析+建纹理+提交上传"的瞬时峰值，避免切换/启动首帧掉帧。
        constexpr int kMaxSubmitPerFrame = 2;

        /// Direct-to-Staging 前置：查询**已折叠真实路径**的字节数(含 .Tex2D 文件头)。
        /// 调用方先把 URI 折成物理路径再送来；不存在/非文件返回 0 ⇒ 退回经典 Submit 通道
        /// （归档型包裹的 URI 折不成路径，本来也就该走 AssetURIByteSource 取流）。
        uint64 QueryPayloadBytes(const OSString &path)
        {
            filesystem::FileInfo fi;

            if (!filesystem::GetFileInfo(path.c_str(), fi) || !fi.is_file)
                return 0;

            return fi.size;
        }

        /// GPU 上传完成回调：句柄的唯一"转正"点。
        ///
        /// T4：`user_data` 只放 `TextureManager*`（比任何世界都活得久），上传任务本身
        /// 只带 `task_id`。回填目标按 id 回表取**句柄**再解析成临时借用 ——
        /// 回调**不持裸壳体指针**，因此 `ReleaseAll()` 让身份失效后，这里解析失败，
        /// 直接销毁这趟上传的结果（否则就是真实 GPU 纹理泄漏），绝不触碰旧对象。
        void OnTextureUploadFinished(scene::GpuUploadTask *task, void *user_data)
        {
            auto *tm = static_cast<scene::TextureManager *>(user_data);

            if (!task || !tm)
                return;

            const hgl::TextureHandle handle = tm->TakeTextureUploadHandle(task->task_id);
            scene::TextureAsset *asset = handle.IsValid()
                ? tm->ResolveTextureAsset(handle)
                : nullptr;

            if (!asset)
            {
                // 表已 ReleaseAll / 设备换代：没有壳体接收这趟上传。
                // 目标纹理已由上传队列创建并归本管理器记账，必须显式销毁。
                if (task->target_texture)
                {
                    scene::TextureLifecycleAccess::DiscardUnpublished(*tm, task->target_texture);
                    task->target_texture = nullptr;

                    MLogWarningF(ECSRenderSystems,"[TextureStreaming] 上传完成但句柄已失效，丢弃目标纹理（task={}）",
                                static_cast<unsigned long long>(task->task_id));
                }
                return;
            }

            if (task->state != scene::UploadTaskState::Completed || !task->target_texture)
            {
                // 取消/丢弃/失败同为终态：这趟上传的目标纹理尚未登记 filename
                // 缓存，必须显式销毁，否则是真实 GPU 纹理泄漏。失败不自动重试
                // （与 FailTask 口径一致），避免坏任务每帧重提刷屏。
                if (task->target_texture)
                {
                    scene::TextureLifecycleAccess::DiscardUnpublished(*tm, task->target_texture);
                    task->target_texture = nullptr;
                }

                asset->FailAsyncLoad("GPU 上传未完成");
                return;
            }

            const bool is_cube = (asset->GetSourceKind() == scene::TextureURIKind::CubeFile);
            vk::Texture *resolved = is_cube
                ? tm->FindCubeTextureByFilename(asset->GetFilename(), asset->GetAutoMipmaps())
                : tm->FindTextureByFilename(asset->GetFilename(), asset->GetAutoMipmaps());
            if (resolved && resolved != task->target_texture)
            {
                // This upload completed but was never published; a synchronous load won the race.
                scene::TextureLifecycleAccess::DiscardUnpublished(*tm, task->target_texture);
                task->target_texture = resolved;
            }
            else if (!resolved && !(is_cube
                ? tm->RegisterCubeTextureFilename(asset->GetFilename(), task->target_texture, asset->GetAutoMipmaps())
                : tm->RegisterTextureFilename(asset->GetFilename(), task->target_texture, asset->GetAutoMipmaps())))
            {
                scene::TextureLifecycleAccess::DiscardUnpublished(*tm, task->target_texture);
                task->target_texture = nullptr;
                asset->FailAsyncLoad("纹理缓存登记失败");
                return;
            }

            if (!asset->CommitAsyncTexture(task->target_texture))
                return;

            const U8String u8_filename = ToU8String(asset->GetFilename());

            MLogDebugF(ECSRenderSystems,"[TextureStreaming] 就绪：{}（tex={:p}）",
                      reinterpret_cast<const char *>(u8_filename.c_str()),
                      static_cast<void *>(task->target_texture));
        }
        void OnArrayLayerUploadFinished(scene::GpuUploadTask *task, void *user_data)
        {
            auto *tm = static_cast<scene::TextureManager *>(user_data);
            if (!task || !tm)
                return;

            const hgl::TextureHandle handle = tm->TakeTextureUploadHandle(task->task_id);
            scene::TextureAsset *asset = handle.IsValid() ? tm->ResolveTextureAsset(handle) : nullptr;
            const uint32 layer = task->target_base_layer;
            auto cleanup_shared = [&]()
            {
                if (!task->target_texture
                    || tm->CountPendingUploadsForTexture(task->target_texture) != 0)
                    return;
                if (asset && asset->GetTexture() == task->target_texture)
                    asset->AbandonPendingArrayTexture();
                if (scene::TextureLifecycleAccess::DiscardUnpublished(*tm, task->target_texture))
                    task->target_texture = nullptr;
            };

            if (!asset || asset->GetPayloadState() == PayloadState::LoadFailed)
            {
                cleanup_shared();
                return;
            }

            if (task->state == scene::UploadTaskState::Completed && task->target_texture)
            {
                asset->SetTextureArrayLayerState(layer, scene::TextureArrayLayerState::Ready);
                if (asset->GetTextureArrayLayerCount() > 0
                 && asset->GetTextureArrayReadyCount() >= asset->GetTextureArrayLayerCount())
                {
                    if (!asset->CommitAsyncTexture(task->target_texture))
                        asset->FailAsyncLoad("数组整组发布失败");
                }
                return;
            }

            asset->SetTextureArrayLayerState(layer, scene::TextureArrayLayerState::Failed);
            asset->FailAsyncLoad("数组层 GPU 上传未完成");
            cleanup_shared();
        }

        bool ResolveArrayLayerSource(const OSString &uri, OSString &out_key, io::AsyncFileByteSource *&out_source)
        {
            out_source = nullptr;
            const scene::TextureURI parsed = scene::TextureURI::Parse(uri);
            const OSString path = (parsed.IsValid() && !parsed.path.IsEmpty()) ? parsed.path : uri;

            OSString physical;
            if (scene::ResolveAssetPhysicalPath(path, physical))
            {
                out_key = physical;
                return true;
            }

            const asset::AssetURI auri = asset::AssetURI::Parse(parsed.IsValid() ? parsed.raw : uri);
            if (auri.IsMounted())
            {
                OSString root;
                scene::GetAssetMountRoot(auri.pack_name, root);
                out_source = new asset::AssetURIByteSource(root, auri);
                out_key = uri;
                return true;
            }

            out_key = path;
            return true;
        }
    }//namespace

    struct TextureStreamingSystem::ArrayOperation
    {
        hgl::TextureHandle handle;
        OSString spec_path;
        scene::TextureArraySpec *spec = nullptr;
        scene::TextureArrayLayout layout;
        vk::Texture2DArray *array = nullptr;
        ValueArray<uint8> layer_state;   // 0 queued / 1 reading / 2 upload pending / 3 ready / 4 failed / 5 cancelled
        int next_layer = 0;
        bool spec_loaded = false;
        bool failed = false;
        bool cancelled = false;
    };

    /**
     * 读盘回调接收者。
     *
     * 生命周期比系统长：`LoadedFileManager` 手里只有裸指针，而回调可能在系统析构
     * 之后才被 `Stop()` 派发（`GraphicsContext::Shutdown` 的 `Stop(Drain)` 会同步
     * 派发所有取消回调）。所以这里用「一次 Submit 一次引用」的自持计数，
     * 系统析构时只 `DetachOwner()` + 放掉自己那一份 ⇒ 晚到的回调安全地发现
     * `owner == nullptr`，仅做计数收尾。
     *
     * 计数不需要原子：`Submit/Pump/Collect/Stop` 与三个回调都只会在主线程上发生。
     */
    class TextureStreamingSystem::StreamHandler final : public LoadedFileHandler
    {
    private:

        TextureStreamingSystem *owner = nullptr;
        int ref_count = 1;

        // ── Direct-to-Staging 登记表：请求编号 -> 发起时预分配的映射 staging 缓冲 ──
        // IO 线程只负责往 Map 指针写字节；缓冲的最终去向(转交上传/作废回收)永远发生在
        // Pump 线程的回调里，所以这里和三个回调一样无需加锁。
        UnorderedMap<uint64, vk::Buffer *> direct_buffers;
        ValueArray<vk::Buffer *>           direct_all;   ///< 未取走的缓冲(供析构兜底遍历)
        uint64 direct_bytes = 0;                                  ///< 在途直写 staging 总字节，预算门控用

    public:

        explicit StreamHandler(TextureStreamingSystem *o) : owner(o) {}

        ~StreamHandler() override
        {
            if (direct_all.IsEmpty())
                return;

            // 理论上不可达：LoadedFileManager 保证所有请求在销毁前派发终态回调。
            // 兜底回收在途缓冲，避免泄漏 host-visible 映射内存。
            MLogErrorF(ECSRenderSystems,"[TextureStreaming] {} in-flight staging buffer(s) reclaimed at handler teardown",
                      direct_all.GetCount());

            vk::Buffer **bufs = direct_all.GetData();

            for (int i = 0; i < direct_all.GetCount(); ++i)
            {
                bufs[i]->Unmap();
                hgl::vk::BufferLifecycleAccess::Destroy(bufs[i]);
            }
        }

        void AddRef() { ++ref_count; }
        void Release() { if (--ref_count <= 0) delete this; }
        void DetachOwner() { owner = nullptr; }

        /** @brief CN: 当前在途直写 staging 占用的字节数(预算门控)。 EN: Bytes of staging buffers still awaiting their callback. */
        uint64 GetPendingDirectBytes()const{return direct_bytes;}

        /** @brief CN: 记下"编号 id 的请求要把字节写进 buf"。 EN: Record that request `id` writes bytes into `buf`. */
        void RegisterDirectBuffer(uint64 id, vk::Buffer *buf, uint64 bytes)
        {
            direct_buffers.Add(id, buf);
            direct_all.Add(buf);
            direct_bytes += bytes;
        }

        /** @brief CN: 取走(并注销)编号对应的 staging；不是直写请求就返回 nullptr。 EN: Take (and unregister) the staging for `id`; nullptr if not a direct request. */
        vk::Buffer *TakeDirectBuffer(uint64 id)
        {
            vk::Buffer **p = direct_buffers.GetValuePointer(id);

            if (!p)
                return nullptr;

            const vk::Buffer *found = *p;

            direct_buffers.DeleteByKey(id);
            direct_all.Remove(const_cast<vk::Buffer*>(found));
            direct_bytes -= found->GetSize();

            return const_cast<vk::Buffer*>(found);
        }

        void OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file) override;
        void OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error) override;
        void OnFileCancelled(const FileLoadTicket &ticket) override;
    };

    void TextureStreamingSystem::StreamHandler::OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file)
    {
        if (owner && owner->OnArrayRequestLoaded(ticket.id, file))
        {
            Release();
            return;
        }

        if (owner)
            owner->ForgetRequest(ticket.id);

        vk::Buffer *staging = TakeDirectBuffer(ticket.id);

        // T3c：按 request_id 反查句柄，指针只在本次回调内借用。
        const hgl::TextureHandle handle = (owner && file)
            ? owner->FindHandleByRequest(ticket.id)
            : hgl::TextureHandle();
        scene::TextureAsset *asset = (handle.IsValid() && owner->tex_manager)
            ? owner->tex_manager->ResolveTextureAsset(handle)
            : nullptr;

        if (asset)
        {
            // T4：user_data 只放管理器（活得比任何世界都久），回填目标靠 task_id 回表取句柄。
            const bool is_cube = (asset->GetSourceKind() == scene::TextureURIKind::CubeFile);
            const uint64 task_id = is_cube
                ? (staging
                    ? owner->committer.CommitTextureCubeDirect(file, staging, asset->GetAutoMipmaps(),
                                                               scene::UploadPriority::Normal, 0,
                                                               OnTextureUploadFinished, owner->tex_manager)
                    : owner->committer.CommitTextureCube(file, asset->GetAutoMipmaps(),
                                                         scene::UploadPriority::Normal, 0,
                                                         OnTextureUploadFinished, owner->tex_manager))
                : (staging
                    ? owner->committer.CommitTexture2DDirect(file, staging, asset->GetAutoMipmaps(),
                                                             scene::UploadPriority::Normal, 0,
                                                             OnTextureUploadFinished, owner->tex_manager)
                    : owner->committer.CommitTexture2D(file, asset->GetAutoMipmaps(),
                                                       scene::UploadPriority::Normal, 0,
                                                       OnTextureUploadFinished, owner->tex_manager));
            if (task_id == 0)
            {
                if (staging)
                    hgl::vk::BufferLifecycleAccess::Destroy(staging);     ///< CommitTexture2DDirect 各口径都已内部 Unmap，这里只回收内存

                asset->FailAsyncLoad("GPU 上传任务提交失败");
            }
            else if (!owner->tex_manager->RegisterTextureUploadTask(task_id, handle))
            {
                // 索引写不进 ⇒ 回调会判「句柄已失效」并销毁上传结果，这里同步把资产
                // 退回可重试态，避免它永远停在 Loading。
                asset->ClearAsyncRequest();
            }
        }
        else if (staging)
        {
            // 句柄已消失或 owner 已脱钩：直写进来的字节随之作废。
            // 这副缓冲还没走过 loader，仍处于映射态，先解映射再释放。
            staging->Unmap();
            hgl::vk::BufferLifecycleAccess::Destroy(staging);
        }

        Release();      ///< 此后不得再访问成员
    }

    void TextureStreamingSystem::StreamHandler::OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error)
    {
        if (owner && owner->OnArrayRequestFailed(ticket.id, error))
        {
            Release();
            return;
        }

        if (owner)
            owner->ForgetRequest(ticket.id);

        if (vk::Buffer *staging = TakeDirectBuffer(ticket.id))
        {
            // IO 线程只写了(或没写完)字节，映射始终由发起方在这里关闭
            staging->Unmap();
            hgl::vk::BufferLifecycleAccess::Destroy(staging);
        }

        if (owner && owner->tex_manager)
        {
            if (const hgl::TextureHandle handle = owner->FindHandleByRequest(ticket.id);
                handle.IsValid())
            {
                if (error == io::AsyncFileLoadError::BufferTooSmall)
                {
                    // 查询大小之后文件变大了：临时且可恢复，退回待办集合，下帧重新查尺寸再提交
                    owner->tex_manager->ClearTextureAssetAsyncRequest(handle);
                }
                else if (scene::TextureAsset *asset =
                            owner->tex_manager->ResolveTextureAsset(handle))
                {
                    const AnsiString reason = AnsiString("文件读取失败(AsyncFileLoadError=")
                                            + AnsiString::numberOf(static_cast<int>(error))
                                            + ")";

                    // 失败是终态：直接置 `LoadFailed`。索引项随之陈旧，
                    // 下次反查按「资产已不在此请求上」判假，不会误命中。
                    asset->FailAsyncLoad(reason.c_str());
                }
            }
        }

        Release();
    }

    void TextureStreamingSystem::StreamHandler::OnFileCancelled(const FileLoadTicket &ticket)
    {
        if (owner && owner->OnArrayRequestCancelled(ticket.id))
        {
            Release();
            return;
        }

        if (owner)
            owner->ForgetRequest(ticket.id);

        if (vk::Buffer *staging = TakeDirectBuffer(ticket.id))
        {
            staging->Unmap();
            hgl::vk::BufferLifecycleAccess::Destroy(staging);
        }

        if (owner && owner->tex_manager)
        {
            // 取消只回退"已提交"标记（Loading ⇒ MetaOnly），句柄留在待办集合里，
            // 下一帧重新排队 —— 取消不该把资源变成永久不可用。
            if (const hgl::TextureHandle handle = owner->FindHandleByRequest(ticket.id);
                handle.IsValid())
                owner->tex_manager->ClearTextureAssetAsyncRequest(handle);
        }

        Release();
    }

    TextureStreamingSystem::TextureStreamingSystem()
        :RenderSystem("TextureStreamingSystem")
    {
        // 必须早于引擎自己的 UpdateUploadQueue（见头文件说明）。
        SetExecutionPhase(ExecutionPhase::RenderPreBeginFrame);

        handler = new StreamHandler(this);
    }

    TextureStreamingSystem::~TextureStreamingSystem()
    {
        Shutdown();
    }

    void TextureStreamingSystem::Shutdown()
    {
        /* ── 关闭准入 ────────────────────────────────────────────────────────
         * clean-exit 请求之后 `Update → AcquireOneFrame` 仍会提交新的读盘请求
         * （实测日志：定帧退出之后又提交了 #22/#23）。先关准入，避免一边排空
         * 一边又有新请求进场。 */
        shutting_down = true;

        /* ── 在途读盘：取消 → 派发终态 → 有界排空（c20-staging-io）────────────
         *
         * 必须在 `load_manager` / `tex_manager` 仍然有效时做：
         *  - 在途请求各持一份 handler 引用，直接 `Release()` 不会销毁 handler，
         *    `direct_all` 的析构兜底没有机会执行；
         *  - 读盘管理器随后被丢弃时**不**派发 `OnFileCancelled` ⇒ 每副
         *    Direct-to-Staging 映射缓冲（`VkBuffer` + `VkDeviceMemory`）永远没有终态。
         *
         * 所以这里逐个 `Cancel`，再由 `Pump` 同步派发 `OnFileCancelled`
         * （直写缓冲解映射并释放、资产退回可重试态），最后有界自旋把「刚刚好
         * 读完」的那批也派发掉——与 `GeometryStreamingSystem::Shutdown` 同款口径。 */
        if (tex_manager && load_manager)
            tex_manager->ShutdownMipStreamer(load_manager);

        if (handler && load_manager)
        {
            const int pending_before = load_manager->GetPendingJobCount();

            // Cancel 会改内部表，先取副本再取消，避免遍历期被回调改写。
            ValueArray<uint64> ids = in_flight_requests;
            in_flight_requests.Clear();

            int cancelled = 0;

            for (int i = 0; i < ids.GetCount(); ++i)
            {
                if (load_manager->Cancel(ids[i]))
                    ++cancelled;
            }

            if (cancelled > 0 || pending_before > 0)
                load_manager->Pump();

            constexpr int kMaxDrainSpin = 3000;
            int spins = 0;

            while (load_manager->GetPendingJobCount() > 0 && spins < kMaxDrainSpin)
            {
                load_manager->Pump();
                ++spins;
            }

            const int residual = load_manager->GetPendingJobCount();

            if (residual != 0)
            {
                // 兜底留给 handler 析构（那时设备仍然活着）。如实报出，不假装收敛。
                LogErrorF("[TextureStreaming] 关闭时仍有 {} 个读盘请求未达终态（取消={} 自旋={} 初始={}）：staging 将由 handler 析构兜底回收",
                         residual, cancelled, spins, pending_before);
            }
            else if (cancelled > 0)
            {
                LogVerboseF("[TextureStreaming] 关闭排空：取消 {} 个在途读盘请求，终态回调已全部派发", cancelled);
            }
        }

        if (handler)
        {
            handler->DetachOwner();
            handler->Release();
            handler = nullptr;
        }

        CleanupArrayOperations();

        committer.SetTextureManager(nullptr);

        load_manager = nullptr;
        tex_manager  = nullptr;
    }

    void TextureStreamingSystem::TrackRequest(uint64 request_id)
    {
        if (request_id != 0)
            in_flight_requests.Add(request_id);
    }

    void TextureStreamingSystem::ForgetRequest(uint64 request_id)
    {
        if (request_id != 0)
            in_flight_requests.Remove(request_id);
    }

    bool TextureStreamingSystem::EnsureManagers()
    {
        if (load_manager && tex_manager)
            return true;

        if (!context)
            return false;

        scene::GraphicsContext *gc = context->Environment().GetGraphicsContext();

        if (!gc)
            return false;

        // 惰性抓取：系统在 InstallPrimitiveGroup 时注册，那一刻设备/纹理管理器可能还没建。
        if (!load_manager)
            load_manager = gc->GetLoadedFileManager();

        if (!tex_manager)
        {
            tex_manager = gc->GetTextureManager();

            if (tex_manager)
            {
                committer.SetTextureManager(tex_manager);
                if (auto *streamer = tex_manager->GetMipStreamer())
                    streamer->SetBindless(gc->GetBindlessTextureManager());
            }
        }

        return load_manager && tex_manager;
    }

    hgl::TextureHandle TextureStreamingSystem::FindHandleByRequest(const uint64 request_id)const
    {
        if (!tex_manager || request_id == 0)
            return hgl::TextureHandle();

        // T3c：表侧按 request_id 反查（O(1)），不再快照整表逐条解析。
        return tex_manager->FindTextureAssetByRequest(request_id);
    }

    void TextureStreamingSystem::AcquireOneFrame()
    {
        // T3c：表交出**只读句柄视图**（不拷贝、不分配）。逐条解析是 O(1)，
        // 解析结果只是临时借用，绝不存进任何跨帧字段。
        const hgl::ValueArray<hgl::TextureHandle> &handle_table =
            tex_manager->GetTextureAssetHandlesView();

        int submitted = 0;
        int scanned   = 0;   ///< 句柄表里有效的句柄数
        int ready     = 0;   ///< 已 Resident
        int in_flight = 0;   ///< 读取/上传在途
        int no_payload= 0;   ///< RT 来源 / 无文件名：本系统绝不读盘
        int failed    = 0;   ///< LoadFailed / Disposed：不自动重试
        int claimed   = 0;   ///< 同步路径已加载过 ⇒ 直接认领
        int throttled = 0;   ///< 待办但本轮被限流挡下（下一帧继续）

        for (int handle_index = 0; handle_index < handle_table.GetCount(); ++handle_index)
        {
            scene::TextureAsset *asset = tex_manager->ResolveTextureAsset(handle_table[handle_index]);

            if (!asset)
                continue;
            ++scanned;

            if (asset->IsReady())
            {
                ++ready;
                continue;
            }

            if (asset->IsAsyncRequested())
            {
                ++in_flight;
                continue;
            }

            if (submitted >= kMaxSubmitPerFrame)
            {
                ++throttled;
                continue;
            }

            // RenderTarget 来源的句柄没有磁盘负载：它的就绪由 RenderTargetManager
            // 在附件创建/重建时直接绑定，绝不能被当成文件名送去读盘。
            if (asset->IsRenderTarget())
            {
                ++no_payload;
                continue;
            }

            if (asset->HasMipStreaming())
                continue; // 由独立的全局 Mip 流送驱动处理，禁止整纹理同步/异步兜底

            // TextureArray 由 SubmitArraySpecs/SubmitArrayLayers 走独立的规格+逐层多请求链，
            // 不进入下面的单文件 2D/Cube 读取分支。
            if (asset->IsTextureArray())
                continue;

            const PayloadState state = asset->GetPayloadState();

            // 失败/已销毁的句柄不自动重试：坏文件每帧重读磁盘只会刷屏，
            // 而且它对应的图元本来就因为未就绪而不渲染，不会画错。
            if (state == PayloadState::LoadFailed || state == PayloadState::Disposed)
            {
                ++failed;
                continue;
            }

            const OSString &filename = asset->GetFilename();

            if (filename.IsEmpty())
            {
                ++no_payload;
                continue;           ///< 包装现成纹理的句柄：没有文件可读
            }

            // 收敛捷径：同步路径已经加载过这个文件 ⇒ 直接认领那张纹理，不重复读盘建纹理。
            vk::Texture *ready = (asset->GetSourceKind() == scene::TextureURIKind::CubeFile)
                ? tex_manager->FindCubeTextureByFilename(filename, asset->GetAutoMipmaps())
                : tex_manager->FindTextureByFilename(filename, asset->GetAutoMipmaps());
            if (ready)
            {
                asset->CommitAsyncTexture(ready);
                ++claimed;

                const U8String u8_claimed = ToU8String(filename);

                MLogVerboseF(ECSRenderSystems,"[TextureStreaming] 句柄#{} 认领同步纹理（不读盘）：{}",
                          handle_index,
                          reinterpret_cast<const char *>(u8_claimed.c_str()));
                continue;
            }

            // 读盘通道统一（口径同 ModelStreamingSystem）：能折成物理路径的
            // （裸路径、pack(dir) 目录包裹）按真实路径读；折不成的 pack URI
            // （归档型包裹）按 URI 原文作查表键，字节改由 AssetURIByteSource
            // 在 IO 线程经 OpenAssetStream 分派取流，主线程不同步读整包。
            OSString physical_path;

            const bool foldable = scene::ResolveAssetPhysicalPath(filename, physical_path);

            OSString key_path = filename;
            io::AsyncFileByteSource *source = nullptr;

            if (foldable)
                key_path = physical_path;
            else
            {
                const asset::AssetURI uri = asset::AssetURI::Parse(filename);

                if (uri.IsMounted())
                {
                    OSString route;                 // 挂载根只用于选物理盘；取不到
                    scene::GetAssetMountRoot(uri.pack_name, route);     // 就退回默认通道

                    source = new asset::AssetURIByteSource(route, uri);
                }
            }

            // 优先 Direct-to-Staging：先分配一副映射 staging，让 IO 线程把字节直接写进去，
            // 主线程之后只解析 32B 头并把缓冲挂进上传任务，全程零 CPU 拷贝。
            // 文件解析不到物理路径、预算不够或缓冲创建失败时，自动退回经典 Submit 路径。
            vk::Buffer *staging = nullptr;
            void *map_ptr = nullptr;
            uint64 payload = 0;

            if (scene::GpuUploadQueue *queue = tex_manager->GetUploadQueue())
            {
                payload = QueryPayloadBytes(key_path);

                if (payload >= scene::TextureFileHeaderLength &&
                    handler->GetPendingDirectBytes() + payload <=
                        static_cast<uint64>(queue->GetMaxStagingMemory()))
                {
                    staging = tex_manager->CreateTransferSourceBuffer(static_cast<VkDeviceSize>(payload));

                    if (staging)
                    {
                        map_ptr = staging->Map(0, staging->GetSize());

                        if (!map_ptr)
                        {
                            hgl::vk::BufferLifecycleAccess::Destroy(staging);       ///< 映射未建立，无需 Unmap
                            staging = nullptr;
                        }
                    }
                }
            }

            handler->AddRef();

            // map_ptr 只在 foldable（有物理路径）时建立，此时 source 必为空；
            // 经典通道则可能带 AssetURIByteSource（归档包裹按 URI 取字节）。
            const FileLoadId id = map_ptr
                ? load_manager->SubmitDirect(key_path,
                                             map_ptr,
                                             static_cast<int64>(payload),
                                             handler,
                                             io::AsyncFilePriority::Normal,
                                             nullptr,
                                             nullptr,
                                             nullptr,
                                             payload)
                : load_manager->Submit(key_path, handler, io::AsyncFilePriority::Normal,
                                       nullptr, source);

            if (id == 0)
            {
                handler->Release();     ///< 提交失败：不标记，下一帧自然重试

                if (staging)
                {
                    staging->Unmap();
                    hgl::vk::BufferLifecycleAccess::Destroy(staging);
                }

                continue;
            }

            if (staging)
                handler->RegisterDirectBuffer(id, staging, payload);

            // T3c：状态与索引一起经表写入，保证 request_id → 句柄 可反查。
            // 索引写失败：不标在途，资产留 MetaOnly 下帧重试；这趟 IO 回调因
            // 反查不到句柄会自行丢弃 staging 结果（收敛，无泄漏）。
            if (!tex_manager->MarkTextureAssetAsyncRequested(handle_table[handle_index], id))
            {
                LogWarningF("[TextureStreaming] 异步请求索引写入失败，下帧重试（request={}）",
                           static_cast<unsigned long long>(id));
                continue;
            }

            // 只有「索引写成功、请求确实在途」才登记；关闭时按此清单取消。
            TrackRequest(id);

            ++submitted;

            const U8String u8_filename = ToU8String(filename);
            const U8String u8_key      = ToU8String(key_path);

            LogDebugF("[TextureStreaming] 提交读取：句柄#{} uri={} 读盘键={}（request={}，direct={}，state={}，句柄表={}）",
                     handle_index,
                     reinterpret_cast<const char *>(u8_filename.c_str()),
                     reinterpret_cast<const char *>(u8_key.c_str()),
                     static_cast<unsigned long long>(id),
                     map_ptr ? 1 : 0,
                     static_cast<int>(state),
                     handle_table.GetCount());
        }

        SubmitArraySpecs(submitted);
        SubmitArrayLayers(submitted);

        // 摘要：本系统的工作集是**整张句柄表**，与场景里有没有人用这张纹理无关。
        // 看到"不该读的文件"时，先在这里确认句柄表规模，再回看是谁把句柄建进表的。
        if (submitted > 0 || !first_scan_logged)
        {
            first_scan_logged = true;

            LogVerboseF("[TextureStreaming] 句柄表扫描：total={} ready={} in_flight={} claimed={} no_payload={} failed={} submitted={} throttled={}",
                     scanned, ready, in_flight, claimed, no_payload, failed, submitted, throttled);
        }
    }

    TextureStreamingSystem::ArrayOperation *
        TextureStreamingSystem::FindArrayOperation(const hgl::TextureHandle &handle) const
    {
        for (int i = 0; i < array_operations.GetCount(); ++i)
            if (array_operations[i] && array_operations[i]->handle == handle)
                return array_operations[i];
        return nullptr;
    }

    TextureStreamingSystem::ArrayRequestRoute *
        TextureStreamingSystem::FindArrayRoute(const uint64 request_id)
    {
        for (int i = 0; i < array_request_routes.GetCount(); ++i)
            if (array_request_routes[i].request_id == request_id)
                return &array_request_routes[i];
        return nullptr;
    }

    void TextureStreamingSystem::SubmitArraySpecs(int &submitted)
    {
        if (!tex_manager || !load_manager || !handler)
            return;

        const hgl::ValueArray<hgl::TextureHandle> &handle_table =
            tex_manager->GetTextureAssetHandlesView();

        for (int i = 0; i < handle_table.GetCount() && submitted < kMaxSubmitPerFrame; ++i)
        {
            const hgl::TextureHandle handle = handle_table[i];
            scene::TextureAsset *asset = tex_manager->ResolveTextureAsset(handle);
            if (!asset || !asset->IsTextureArray() || asset->HasMipStreaming()
                || asset->IsReady() || asset->IsAsyncRequested())
                continue;

            const PayloadState state = asset->GetPayloadState();
            if (state == PayloadState::LoadFailed || state == PayloadState::Disposed)
                continue;

            ArrayOperation *op = FindArrayOperation(handle);
            if (!op)
            {
                op = new ArrayOperation();
                op->handle = handle;
                op->spec_path = asset->GetFilename();
                array_operations.Add(op);
            }
            else if (op->spec_loaded || op->failed || op->cancelled)
                continue;

            if (op->spec_path.IsEmpty())
            {
                asset->FailAsyncLoad("数组规约路径为空");
                op->failed = true;
                continue;
            }

            OSString key_path;
            io::AsyncFileByteSource *source = nullptr;
            ResolveArrayLayerSource(op->spec_path, key_path, source);

            handler->AddRef();
            const FileLoadId id = load_manager->Submit(key_path, handler, io::AsyncFilePriority::Normal,
                                                       nullptr, source);
            if (id == 0)
            {
                handler->Release();
                continue;
            }

            ArrayRequestRoute route;
            route.request_id = id;
            route.op_index = array_operations.Find(op);
            route.layer = -1;
            route.is_spec = true;
            array_request_routes.Add(route);

            if (!tex_manager->MarkTextureAssetAsyncRequested(handle, id))
            {
                array_request_routes.Delete(array_request_routes.GetCount() - 1);
                load_manager->Cancel(id);
                continue;
            }

            TrackRequest(id);
            ++submitted;
        }
    }

    void TextureStreamingSystem::SubmitArrayLayers(int &submitted)
    {
        if (!tex_manager || !load_manager || !handler)
            return;

        for (int op_index = 0; op_index < array_operations.GetCount() && submitted < kMaxSubmitPerFrame; ++op_index)
        {
            ArrayOperation *op = array_operations[op_index];
            if (!op || !op->spec_loaded || !op->spec || !op->array || op->failed || op->cancelled)
                continue;

            scene::TextureAsset *asset = tex_manager->ResolveTextureAsset(op->handle);
            if (!asset || asset->HasMipStreaming() || asset->IsReady()
                || asset->GetPayloadState() == PayloadState::LoadFailed)
                continue;

            // 每数组最多同时保留少量层在「读取/待上传」中：读取回调会立刻建 staging
            // 并提交上传任务，限制在途层数即为已读待上传内存提供背压。
            constexpr int kMaxInflightArrayLayers = 2;
            int inflight_layers = 0;
            for (int i = 0; i < op->layer_state.GetCount(); ++i)
            {
                // 上传完成由静态 GPU 回调写入资产逐层状态；这里同步回操作表，
                // 释放在途名额并让失败层停止继续提交。
                if (op->layer_state[i] == 2
                    && asset->GetTextureArrayLayerState(static_cast<uint32>(i)) != scene::TextureArrayLayerState::UploadPending)
                {
                    op->layer_state[i] = (asset->GetTextureArrayLayerState(static_cast<uint32>(i)) == scene::TextureArrayLayerState::Ready)
                        ? static_cast<uint8>(3) : static_cast<uint8>(4);
                }
                if (op->layer_state[i] == 1 || op->layer_state[i] == 2)
                    ++inflight_layers;
            }
            if (inflight_layers >= kMaxInflightArrayLayers)
                continue;

            const int layer_count = op->spec->layers.GetCount();
            for (int layer = 0; layer < layer_count && submitted < kMaxSubmitPerFrame; ++layer)
            {
                if (layer >= op->layer_state.GetCount() || op->layer_state[layer] != 0)
                    continue;
                if (inflight_layers >= kMaxInflightArrayLayers)
                    break;
                if (!op->spec->layers[layer])
                    continue;

                OSString key_path;
                io::AsyncFileByteSource *source = nullptr;
                ResolveArrayLayerSource(op->spec->layers[layer]->uri, key_path, source);

                handler->AddRef();
                const FileLoadId id = load_manager->Submit(key_path, handler, io::AsyncFilePriority::Normal,
                                                           nullptr, source);
                if (id == 0)
                {
                    handler->Release();
                    continue;
                }

                ArrayRequestRoute route;
                route.request_id = id;
                route.op_index = op_index;
                route.layer = layer;
                route.is_spec = false;
                array_request_routes.Add(route);

                op->layer_state[layer] = 1;
                ++inflight_layers;
                asset->SetTextureArrayLayerState(static_cast<uint32>(layer), scene::TextureArrayLayerState::Reading);
                TrackRequest(id);
                ++submitted;
            }
        }
    }

    bool TextureStreamingSystem::OnArrayRequestLoaded(const uint64 request_id, LoadedFile *file)
    {
        int route_index = -1;
        for (int i = 0; i < array_request_routes.GetCount(); ++i)
            if (array_request_routes[i].request_id == request_id)
            {
                route_index = i;
                break;
            }

        if (route_index < 0)
            return false;

        const ArrayRequestRoute route = array_request_routes[route_index];
        array_request_routes.Delete(route_index);
        ForgetRequest(request_id);

        if (route.op_index < 0 || route.op_index >= array_operations.GetCount())
            return true;

        ArrayOperation *op = array_operations[route.op_index];
        if (!op || op->failed || op->cancelled)
            return true;

        scene::TextureAsset *asset = tex_manager ? tex_manager->ResolveTextureAsset(op->handle) : nullptr;
        if (!file || !asset || !tex_manager)
        {
            if (asset)
                asset->FailAsyncLoad("数组读取结果或句柄已失效");
            if (op)
                op->failed = true;
            return true;
        }

        if (route.is_spec)
        {
            const scene::TextureURI uri = scene::TextureURI::Parse(asset->GetTextureArrayURI());
            const bool is_flatbuffer = op->spec_path.EndsWithIgnoreCase(OS_TEXT(".fb"));
            scene::TextureArraySpec *spec = new scene::TextureArraySpec();
            scene::TextureArraySpecParseError spec_error;

            if (!scene::ParseTextureArraySpecBytes(uri, file->GetData(), file->GetSize(),
                                                   is_flatbuffer, *spec, &spec_error))
            {
                MLogErrorF(ECSRenderSystems, "[TextureStreaming] 数组规约解析失败：{}（{}）",
                           ToU8String(op->spec_path).c_str(), spec_error.Format().c_str());
                delete spec;
                op->failed = true;
                asset->FailAsyncLoad("数组规约解析失败");
                return true;
            }

            scene::TextureArrayLayout layout;
            AnsiString layout_error;
            if (!scene::MakeTextureArrayLayout(*spec, layout, &layout_error))
            {
                delete spec;
                op->failed = true;
                asset->FailAsyncLoad("数组契约非法");
                return true;
            }

            const int layer_count = spec->layers.GetCount();
            vk::Texture2DArray *array = tex_manager->CreateTexture2DArray(
                spec->name, layout.width, layout.height, static_cast<uint32>(layer_count),
                layout.format, layout.mipmaps);
            if (!array)
            {
                delete spec;
                op->failed = true;
                asset->FailAsyncLoad("数组空纹理创建失败");
                return true;
            }

            op->spec = spec;
            op->layout = layout;
            op->array = array;
            op->spec_loaded = true;
            op->layer_state.Clear();
            for (int i = 0; i < layer_count; ++i)
                op->layer_state.Add(static_cast<uint8>(0));
            asset->BeginTextureArrayLayers(static_cast<uint32>(layer_count));
            // 容器先挂到句柄上供显式逐层模式绑定；IsReady 仍为 false，普通材质继续等待整组。
            asset->BindPendingArrayTexture(array);
        }
        else
        {
            if (!op->array || route.layer < 0 || route.layer >= op->layer_state.GetCount())
            {
                op->failed = true;
                asset->FailAsyncLoad("数组层状态非法");
                return true;
            }

            const uint64 task_id = scene::CreateTexture2DArrayLayerFromMemoryAsync(
                tex_manager, op->array, static_cast<uint32>(route.layer),
                file->GetData(), file->GetSize(), op->layout.policy,
                scene::UploadPriority::Normal, OnArrayLayerUploadFinished, tex_manager,
                file->GetFilename());

            if (task_id == 0)
            {
                op->failed = true;
                asset->SetTextureArrayLayerState(static_cast<uint32>(route.layer),
                                                scene::TextureArrayLayerState::Failed);
                asset->FailAsyncLoad("数组层上传任务提交失败");
                if (op->array && tex_manager->CountPendingUploadsForTexture(op->array) == 0)
                {
                    asset->AbandonPendingArrayTexture();
                    scene::TextureLifecycleAccess::DiscardUnpublished(*tex_manager, op->array);
                    op->array = nullptr;
                }
                return true;
            }

            if (!tex_manager->RegisterTextureUploadTask(task_id, op->handle))
            {
                tex_manager->CancelUpload(task_id);
                op->failed = true;
                asset->FailAsyncLoad("数组上传任务索引写入失败");
                return true;
            }

            op->layer_state[route.layer] = static_cast<uint8>(2);
            asset->SetTextureArrayLayerState(static_cast<uint32>(route.layer),
                                             scene::TextureArrayLayerState::UploadPending);
        }

        return true;
    }

    bool TextureStreamingSystem::OnArrayRequestFailed(const uint64 request_id,
                                                      const io::AsyncFileLoadError)
    {
        int route_index = -1;
        for (int i = 0; i < array_request_routes.GetCount(); ++i)
            if (array_request_routes[i].request_id == request_id)
            {
                route_index = i;
                break;
            }

        if (route_index < 0)
            return false;

        const ArrayRequestRoute route = array_request_routes[route_index];
        array_request_routes.Delete(route_index);
        ForgetRequest(request_id);

        if (route.op_index >= 0 && route.op_index < array_operations.GetCount())
        {
            ArrayOperation *op = array_operations[route.op_index];
            if (op && !op->failed)
            {
                op->failed = true;
                if (tex_manager)
                {
                    if (scene::TextureAsset *asset = tex_manager->ResolveTextureAsset(op->handle))
                        asset->FailAsyncLoad(route.is_spec ? "数组规约读取失败" : "数组层读取失败");

                    if (op->array && tex_manager->CountPendingUploadsForTexture(op->array) == 0)
                    {
                        if (scene::TextureAsset *asset = tex_manager->ResolveTextureAsset(op->handle))
                            if (asset->GetTexture() == op->array)
                                asset->AbandonPendingArrayTexture();
                        scene::TextureLifecycleAccess::DiscardUnpublished(*tex_manager, op->array);
                        op->array = nullptr;
                    }
                }
            }
        }

        return true;
    }

    bool TextureStreamingSystem::OnArrayRequestCancelled(const uint64 request_id)
    {
        int route_index = -1;
        for (int i = 0; i < array_request_routes.GetCount(); ++i)
            if (array_request_routes[i].request_id == request_id)
            {
                route_index = i;
                break;
            }

        if (route_index < 0)
            return false;

        const ArrayRequestRoute route = array_request_routes[route_index];
        array_request_routes.Delete(route_index);
        ForgetRequest(request_id);

        if (route.op_index >= 0 && route.op_index < array_operations.GetCount())
        {
            ArrayOperation *op = array_operations[route.op_index];
            if (op && tex_manager)
            {
                if (scene::TextureAsset *asset = tex_manager->ResolveTextureAsset(op->handle))
                {
                    if (!route.is_spec && route.layer >= 0 && route.layer < op->layer_state.GetCount())
                    {
                        op->layer_state[route.layer] = static_cast<uint8>(0);
                        asset->SetTextureArrayLayerState(static_cast<uint32>(route.layer),
                                                         scene::TextureArrayLayerState::Queued);
                    }
                    if (shutting_down || !op->spec_loaded)
                        asset->ClearAsyncRequest();
                }
            }
        }

        return true;
    }

    void TextureStreamingSystem::CleanupArrayOperations()
    {
        for (int i = 0; i < array_operations.GetCount(); ++i)
        {
            ArrayOperation *op = array_operations[i];
            if (!op)
                continue;

            if (tex_manager && op->array)
            {
                scene::TextureAsset *asset = tex_manager->ResolveTextureAsset(op->handle);
                const bool published = asset && asset->IsReady() && asset->GetTexture() == op->array;

                const bool any_uploading = tex_manager->CountPendingUploadsForTexture(op->array) != 0;
                if (!published && !any_uploading)
                {
                    if (asset && asset->GetTexture() == op->array)
                        asset->AbandonPendingArrayTexture();
                    scene::TextureLifecycleAccess::DiscardUnpublished(*tex_manager, op->array);
                }
            }

            delete op->spec;
            delete op;
        }

        array_operations.Clear();
        array_request_routes.Clear();
    }

    void TextureStreamingSystem::Update(float delta_time)
    {
        (void)delta_time;

        if (shutting_down)
            return;

        if (!EnsureManagers())
            return;

        if (auto *mip_streamer = tex_manager->GetMipStreamer())
        {
            // 自动需求先聚合到每个纹理的最大值，再统一提交；缺席候选会清除上一帧遗留的自动需求。
            mip_streamer->BeginAutoDemand();
            if (context)
            {
                auto camera_system = context->GetSystem<CameraSystem>();
                WorldRenderData &rd = context->RenderData();
                MaterialAuthoringSideTable *authoring = rd.AuthoringMaterials();
                if (camera_system && authoring)
                {
                    auto cameras = camera_system->GetSceneCameras();
                    CameraComponent *main_camera = camera_system->GetMainCameraComponent();
                    if (main_camera)
                    {
                        bool has_main = false;
                        for (CameraComponent *c : cameras)
                            if (c == main_camera) { has_main = true; break; }
                        if (!has_main) cameras.push_back(main_camera);
                    }
                    const auto &entries = authoring->GetEntries();
                    for (CameraComponent *camera : cameras)
                    {
                        if (!camera) continue;
                        const float fov_deg = camera->fov > 1.0f && camera->fov < 179.0f ? camera->fov : 60.0f;
                        const float fov_rad = fov_deg * 3.14159265358979323846f / 180.0f;
                        const auto *vp = camera->viewport_info ? camera->viewport_info : camera_system->GetViewportInfo();
                        const uint32 vh = (vp && vp->GetViewportHeight() > 0) ? static_cast<uint32>(vp->GetViewportHeight()) : 720u;
                        const glm::vec3 cam_pos(camera->position.x, camera->position.y, camera->position.z);
                        glm::vec3 forward(camera->target.x - camera->position.x,
                                          camera->target.y - camera->position.y,
                                          camera->target.z - camera->position.z);
                        const float fl = glm::length(forward);
                        forward = fl > 1e-4f ? forward / fl : glm::vec3(0.0f, 0.0f, -1.0f);
                        for (const auto &entry : entries)
                        {
                            const EntityID eid = entry.first;
                            const MaterialData &md = entry.second;
                            glm::vec3 center(0.0f);
                            float radius = 0.5f;
                            const glm::mat4 m = context->Spatial().GetTransformByEntity(eid).GetWorldMatrix();
                            center = glm::vec3(m[3]);
                            if (auto *gd = context->GetGeometryData(eid))
                            {
                                radius = gd->GetBoundingRadius();
                                float ms = 1.0f;
                                for (int c = 0; c < 3; ++c)
                                {
                                    const float sc = glm::length(glm::vec3(m[c]));
                                    if (sc > ms) ms = sc;
                                }
                                radius *= ms;
                            }
                            const glm::vec3 delta = center - cam_pos;
                            const float dist = glm::length(delta);
                            const bool in_front = dist < radius || glm::dot(delta, forward) >= -radius;
                            const bool active = in_front && (camera->far_plane <= 0.0f || dist - radius <= camera->far_plane);
                            const float demand_distance = dist > radius ? dist - radius : 0.01f;
                            for (const auto &res : md.named_texture_resources)
                            {
                                if (!res.second.texture.IsValid()) continue;
                                const uint32 dim = active
                                    ? scene::EstimateTextureDemandDimension(radius * 2.0f, demand_distance,
                                        fov_rad, vh, 1.0f, UINT32_MAX)
                                    : 0u;
                                mip_streamer->AccumulateAutoDemand(res.second.texture, dim, active);
                            }
                        }
                    }
                }
            }
            mip_streamer->CommitAutoDemand();
            mip_streamer->Update(load_manager);
        }
        load_manager->Pump();       ///< ① 派发读盘完成回调（内部会提交 GPU 上传）
        AcquireOneFrame();          ///< ② 提交本帧该发起的读取
        load_manager->Collect();    ///< ③ 回收已归零的文件引用
    }

    int TextureStreamingSystem::GetPendingRequestCount()const
    {
        if (!tex_manager)
            return 0;

        // T3c：在途计数由表给出（回表核验后的真实数量，O(在途数)），
        // 不再为了一次计数快照整表。
        return tex_manager->GetTextureAssetAsyncRequestCount();
    }
}//namespace hgl::ecs

#include<hgl/ecs/systems/render/streaming/TextureStreamingSystem.h>
#include <hgl/graph/module/detail/TextureLifecycleAccess.h>
#include <hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/asset/LoadedFileManager.h>
#include<hgl/asset/LoadedFileHandler.h>
#include<hgl/asset/AssetByteSource.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/graph/core/GraphicsContext.h>
#include<hgl/graph/asset/TextureAsset.h>
#include<hgl/graph/asset/AssetSourceMount.h>
#include<hgl/graph/module/TextureManager.h>
#include<hgl/graph/module/GpuUploadTask.h>
#include<hgl/graph/texture/TextureLoader.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/type/ValueArray.h>
#include<hgl/vk/buffer/DeviceBuffer.h>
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
        void OnTextureUploadFinished(graph::GpuUploadTask *task, void *user_data)
        {
            auto *tm = static_cast<graph::TextureManager *>(user_data);

            if (!task || !tm)
                return;

            const hgl::TextureHandle handle = tm->TakeTextureUploadHandle(task->task_id);
            graph::TextureAsset *asset = handle.IsValid()
                ? tm->ResolveTextureAsset(handle)
                : nullptr;

            if (!asset)
            {
                // 表已 ReleaseAll / 设备换代：没有壳体接收这趟上传。
                // 目标纹理已由上传队列创建并归本管理器记账，必须显式销毁。
                if (task->target_texture)
                {
                    graph::TextureLifecycleAccess::DiscardUnpublished(*tm, task->target_texture);
                    task->target_texture = nullptr;

                    GLogWarning(u8"[TextureStreaming] 上传完成但句柄已失效，丢弃目标纹理（task=%llu）",
                                static_cast<unsigned long long>(task->task_id));
                }
                return;
            }

            if (task->state != graph::UploadTaskState::Completed || !task->target_texture)
            {
                // 取消/丢弃/失败同为终态：这趟上传的目标纹理尚未登记 filename
                // 缓存，必须显式销毁，否则是真实 GPU 纹理泄漏。失败不自动重试
                // （与 FailTask 口径一致），避免坏任务每帧重提刷屏。
                if (task->target_texture)
                {
                    graph::TextureLifecycleAccess::DiscardUnpublished(*tm, task->target_texture);
                    task->target_texture = nullptr;
                }

                asset->FailAsyncLoad("GPU 上传未完成");
                return;
            }

            graph::Texture *resolved = tm->FindTextureByFilename(asset->GetFilename(),
                                                                 asset->GetAutoMipmaps());
            if (resolved && resolved != task->target_texture)
            {
                // This upload completed but was never published; a synchronous load won the race.
                graph::TextureLifecycleAccess::DiscardUnpublished(*tm, task->target_texture);
                task->target_texture = resolved;
            }
            else if (!resolved && !tm->RegisterTextureFilename(asset->GetFilename(), task->target_texture,
                                                                asset->GetAutoMipmaps()))
            {
                graph::TextureLifecycleAccess::DiscardUnpublished(*tm, task->target_texture);
                task->target_texture = nullptr;
                asset->FailAsyncLoad("纹理缓存登记失败");
                return;
            }

            if (!asset->CommitAsyncTexture(task->target_texture))
                return;

            const U8String u8_filename = ToU8String(asset->GetFilename());

            GLogDebug(u8"[TextureStreaming] 就绪：%s（tex=%p）",
                      reinterpret_cast<const char *>(u8_filename.c_str()),
                      static_cast<void *>(task->target_texture));
        }
    }//namespace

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
        UnorderedMap<uint64, graph::DeviceBuffer *> direct_buffers;
        ValueArray<graph::DeviceBuffer *>           direct_all;   ///< 未取走的缓冲(供析构兜底遍历)
        uint64 direct_bytes = 0;                                  ///< 在途直写 staging 总字节，预算门控用

    public:

        explicit StreamHandler(TextureStreamingSystem *o) : owner(o) {}

        ~StreamHandler() override
        {
            if (direct_all.IsEmpty())
                return;

            // 理论上不可达：LoadedFileManager 保证所有请求在销毁前派发终态回调。
            // 兜底回收在途缓冲，避免泄漏 host-visible 映射内存。
            GLogError(u8"[TextureStreaming] %d in-flight staging buffer(s) reclaimed at handler teardown",
                      direct_all.GetCount());

            graph::DeviceBuffer **bufs = direct_all.GetData();

            for (int i = 0; i < direct_all.GetCount(); ++i)
            {
                bufs[i]->Unmap();
                hgl::graph::BufferLifecycleAccess::Destroy(bufs[i]);
            }
        }

        void AddRef() { ++ref_count; }
        void Release() { if (--ref_count <= 0) delete this; }
        void DetachOwner() { owner = nullptr; }

        /** @brief CN: 当前在途直写 staging 占用的字节数(预算门控)。 EN: Bytes of staging buffers still awaiting their callback. */
        uint64 GetPendingDirectBytes()const{return direct_bytes;}

        /** @brief CN: 记下"编号 id 的请求要把字节写进 buf"。 EN: Record that request `id` writes bytes into `buf`. */
        void RegisterDirectBuffer(uint64 id, graph::DeviceBuffer *buf, uint64 bytes)
        {
            direct_buffers.Add(id, buf);
            direct_all.Add(buf);
            direct_bytes += bytes;
        }

        /** @brief CN: 取走(并注销)编号对应的 staging；不是直写请求就返回 nullptr。 EN: Take (and unregister) the staging for `id`; nullptr if not a direct request. */
        graph::DeviceBuffer *TakeDirectBuffer(uint64 id)
        {
            graph::DeviceBuffer **p = direct_buffers.GetValuePointer(id);

            if (!p)
                return nullptr;

            const graph::DeviceBuffer *found = *p;

            direct_buffers.DeleteByKey(id);
            direct_all.Remove(const_cast<graph::DeviceBuffer*>(found));
            direct_bytes -= found->GetSize();

            return const_cast<graph::DeviceBuffer*>(found);
        }

        void OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file) override;
        void OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error) override;
        void OnFileCancelled(const FileLoadTicket &ticket) override;
    };

    void TextureStreamingSystem::StreamHandler::OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file)
    {
        if (owner)
            owner->ForgetRequest(ticket.id);

        graph::DeviceBuffer *staging = TakeDirectBuffer(ticket.id);

        // T3c：按 request_id 反查句柄，指针只在本次回调内借用。
        const hgl::TextureHandle handle = (owner && file)
            ? owner->FindHandleByRequest(ticket.id)
            : hgl::TextureHandle();
        graph::TextureAsset *asset = (handle.IsValid() && owner->tex_manager)
            ? owner->tex_manager->ResolveTextureAsset(handle)
            : nullptr;

        if (asset)
        {
            // T4：user_data 只放管理器（活得比任何世界都久），回填目标靠 task_id 回表取句柄。
            const uint64 task_id = staging
                ? owner->committer.CommitTexture2DDirect(file,
                                                         staging,
                                                         asset->GetAutoMipmaps(),
                                                         graph::UploadPriority::Normal,
                                                         0,
                                                         OnTextureUploadFinished,
                                                         owner->tex_manager)
                : owner->committer.CommitTexture2D(file,
                                                   asset->GetAutoMipmaps(),
                                                   graph::UploadPriority::Normal,
                                                   0,
                                                   OnTextureUploadFinished,
                                                   owner->tex_manager);
            if (task_id == 0)
            {
                if (staging)
                    hgl::graph::BufferLifecycleAccess::Destroy(staging);     ///< CommitTexture2DDirect 各口径都已内部 Unmap，这里只回收内存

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
            hgl::graph::BufferLifecycleAccess::Destroy(staging);
        }

        Release();      ///< 此后不得再访问成员
    }

    void TextureStreamingSystem::StreamHandler::OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error)
    {
        if (owner)
            owner->ForgetRequest(ticket.id);

        if (graph::DeviceBuffer *staging = TakeDirectBuffer(ticket.id))
        {
            // IO 线程只写了(或没写完)字节，映射始终由发起方在这里关闭
            staging->Unmap();
            hgl::graph::BufferLifecycleAccess::Destroy(staging);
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
                else if (graph::TextureAsset *asset =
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
        if (owner)
            owner->ForgetRequest(ticket.id);

        if (graph::DeviceBuffer *staging = TakeDirectBuffer(ticket.id))
        {
            staging->Unmap();
            hgl::graph::BufferLifecycleAccess::Destroy(staging);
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
                LogError(u8"[TextureStreaming] 关闭时仍有 %d 个读盘请求未达终态"
                         u8"（取消=%d 自旋=%d 初始=%d）：staging 将由 handler 析构兜底回收",
                         residual, cancelled, spins, pending_before);
            }
            else if (cancelled > 0)
            {
                LogVerbose(u8"[TextureStreaming] 关闭排空：取消 %d 个在途读盘请求，"
                           u8"终态回调已全部派发", cancelled);
            }
        }

        if (handler)
        {
            handler->DetachOwner();
            handler->Release();
            handler = nullptr;
        }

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

        graph::GraphicsContext *gc = context->Environment().GetGraphicsContext();

        if (!gc)
            return false;

        // 惰性抓取：系统在 InstallPrimitiveGroup 时注册，那一刻设备/纹理管理器可能还没建。
        if (!load_manager)
            load_manager = gc->GetLoadedFileManager();

        if (!tex_manager)
        {
            tex_manager = gc->GetTextureManager();

            if (tex_manager)
                committer.SetTextureManager(tex_manager);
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
            graph::TextureAsset *asset = tex_manager->ResolveTextureAsset(handle_table[handle_index]);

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
            if (graph::Texture *ready = tex_manager->FindTextureByFilename(filename, asset->GetAutoMipmaps()))
            {
                asset->CommitAsyncTexture(ready);
                ++claimed;

                const U8String u8_claimed = ToU8String(filename);

                GLogVerbose(u8"[TextureStreaming] 句柄#%d 认领同步纹理（不读盘）：%s",
                          handle_index,
                          reinterpret_cast<const char *>(u8_claimed.c_str()));
                continue;
            }

            // 读盘通道统一（口径同 ModelStreamingSystem）：能折成物理路径的
            // （裸路径、pack(dir) 目录包裹）按真实路径读；折不成的 pack URI
            // （归档型包裹）按 URI 原文作查表键，字节改由 AssetURIByteSource
            // 在 IO 线程经 OpenAssetStream 分派取流，主线程不同步读整包。
            OSString physical_path;

            const bool foldable = graph::ResolveAssetPhysicalPath(filename, physical_path);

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
                    graph::GetAssetMountRoot(uri.pack_name, route);     // 就退回默认通道

                    source = new asset::AssetURIByteSource(route, uri);
                }
            }

            // 优先 Direct-to-Staging：先分配一副映射 staging，让 IO 线程把字节直接写进去，
            // 主线程之后只解析 32B 头并把缓冲挂进上传任务，全程零 CPU 拷贝。
            // 文件解析不到物理路径、预算不够或缓冲创建失败时，自动退回经典 Submit 路径。
            graph::DeviceBuffer *staging = nullptr;
            void *map_ptr = nullptr;
            uint64 payload = 0;

            if (graph::GpuUploadQueue *queue = tex_manager->GetUploadQueue())
            {
                payload = QueryPayloadBytes(key_path);

                if (payload >= graph::TextureFileHeaderLength &&
                    handler->GetPendingDirectBytes() + payload <=
                        static_cast<uint64>(queue->GetMaxStagingMemory()))
                {
                    staging = tex_manager->CreateTransferSourceBuffer(static_cast<VkDeviceSize>(payload));

                    if (staging)
                    {
                        map_ptr = staging->Map(0, staging->GetSize());

                        if (!map_ptr)
                        {
                            hgl::graph::BufferLifecycleAccess::Destroy(staging);       ///< 映射未建立，无需 Unmap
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
                    hgl::graph::BufferLifecycleAccess::Destroy(staging);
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
                LogWarning(u8"[TextureStreaming] 异步请求索引写入失败，下帧重试（request=%llu）",
                           static_cast<unsigned long long>(id));
                continue;
            }

            // 只有「索引写成功、请求确实在途」才登记；关闭时按此清单取消。
            TrackRequest(id);

            ++submitted;

            const U8String u8_filename = ToU8String(filename);
            const U8String u8_key      = ToU8String(key_path);

            LogDebug(u8"[TextureStreaming] 提交读取：句柄#%d uri=%s 读盘键=%s"
                     u8"（request=%llu，direct=%d，state=%d，句柄表=%d）",
                     handle_index,
                     reinterpret_cast<const char *>(u8_filename.c_str()),
                     reinterpret_cast<const char *>(u8_key.c_str()),
                     static_cast<unsigned long long>(id),
                     map_ptr ? 1 : 0,
                     static_cast<int>(state),
                     handle_table.GetCount());
        }

        // 摘要：本系统的工作集是**整张句柄表**，与场景里有没有人用这张纹理无关。
        // 看到"不该读的文件"时，先在这里确认句柄表规模，再回看是谁把句柄建进表的。
        if (submitted > 0 || !first_scan_logged)
        {
            first_scan_logged = true;

            LogVerbose(u8"[TextureStreaming] 句柄表扫描：total=%d ready=%d in_flight=%d claimed=%d "
                       u8"no_payload=%d failed=%d submitted=%d throttled=%d",
                     scanned, ready, in_flight, claimed, no_payload, failed, submitted, throttled);
        }
    }

    void TextureStreamingSystem::Update(float delta_time)
    {
        (void)delta_time;

        if (shutting_down)
            return;

        if (!EnsureManagers())
            return;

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

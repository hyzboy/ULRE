#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/log/LogModules.h>
#include<hgl/ecs/systems/render/streaming/GeometryStreamingSystem.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/asset/LoadedFileManager.h>
#include<hgl/asset/LoadedFileHandler.h>
#include<hgl/asset/AssetByteSource.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/vulkan/assets/GeometryAsset.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/vulkan/assets/GeometryAssetFile.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/GpuUploadQueue.h>
#include<hgl/scene/geo/LoadGeometry.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/type/ValueArray.h>
#include<hgl/time/Time.h>
#include<hgl/utf.h>



namespace hgl::ecs
{
    namespace
    {
        /// 单帧最多发起几次读盘。几何文件通常比纹理大，一次读盘的峰值更重，
        /// 因此这里比纹理流送更保守：压住"一帧内解包+建 buffer"的瞬时峰值。
        constexpr int kMaxSubmitPerFrame = 1;

        /// Direct-to-Staging 前置：查询**已折叠真实路径**的字节数。
        /// 调用方先把 URI 折成物理路径再送来；不存在/非文件返回 0 ⇒ 退回经典 Submit 通道。
        /// 与 `TextureStreamingSystem` 同名辅助函数同构（口径一致，便于统一治理）。
        uint64 QueryPayloadBytes(const OSString &path)
        {
            filesystem::FileInfo fi;

            if (!filesystem::GetFileInfo(path.c_str(), fi) || !fi.is_file)
                return 0;

            return fi.size;
        }
    }//namespace

    /**
     * 读盘回调接收者（与 `TextureStreamingSystem::StreamHandler` 同构）。
     *
     * 生命周期比系统长：`LoadedFileManager` 手里只有裸指针，而回调可能在系统析构
     * 之后才被 `Stop()` 派发（`GraphicsContext::Shutdown` 的 `Stop(Drain)` 会同步
     * 派发所有取消回调）。所以这里用「一次 Submit 一次引用」的自持计数，系统析构时
     * 只 `DetachOwner()` + 放掉自己那一份 ⇒ 晚到的回调安全地发现 `owner == nullptr`。
     *
     * 计数不需要原子：`Submit/Pump/Collect/Stop` 与三个回调都只会在主线程发生。
     */
    class GeometryStreamingSystem::StreamHandler final : public LoadedFileHandler
    {
    private:

        GeometryStreamingSystem *owner = nullptr;
        int ref_count = 1;

        // ── Direct-to-Staging 登记表：请求编号 -> 发起时预分配的映射 staging 缓冲 ──
        // IO 线程只负责往 Map 指针写字节；缓冲的最终去向(转交异步装载器/作废回收)永远
        // 发生在 Pump 线程的回调里，所以这里和三个回调一样无需加锁。
        UnorderedMap<uint64, ::hgl::render::vulkan::Buffer *> direct_buffers;
        ValueArray<::hgl::render::vulkan::Buffer *>           direct_all;   ///< 未取走的缓冲(供析构兜底遍历)
        uint64 direct_bytes = 0;                                  ///< 在途直写 staging 总字节，预算门控用

        int upload_jobs = 0;      ///< 已转交异步装载器、尚未收到上传完成回调的作业数

        /// 挂进上传队列时随 user_data 传递的发起方上下文；装载完成回调里释放。
        struct UploadCtx
        {
            StreamHandler *handler;
            uint64         request_id;
        };

    public:

        explicit StreamHandler(GeometryStreamingSystem *o) : owner(o) {}

        ~StreamHandler() override
        {
            if (direct_all.IsEmpty())
                return;

            // 理论上不可达：LoadedFileManager 保证所有请求在销毁前派发终态回调。
            // 兜底回收在途缓冲，避免泄漏 host-visible 映射内存。
            MLogErrorF(ECSRenderSystems,"[GeometryStreaming] {} in-flight staging buffer(s) reclaimed at handler teardown",
                      direct_all.GetCount());

            ::hgl::render::vulkan::Buffer **bufs = direct_all.GetData();

            for (int i = 0; i < direct_all.GetCount(); ++i)
            {
                bufs[i]->Unmap();
                hgl::render::vulkan::BufferLifecycleAccess::Destroy(bufs[i]);
            }
        }

        void AddRef() { ++ref_count; }
        void Release() { if (--ref_count <= 0) delete this; }
        void DetachOwner() { owner = nullptr; }

        /** @brief CN: 当前在途直写 staging 占用的字节数(预算门控)。 EN: Bytes of staging buffers still awaiting their callback. */
        uint64 GetPendingDirectBytes()const{return direct_bytes;}

        /** @brief CN: 尚未收到上传完成回调的异步装载作业数(关机排空判据)。 */
        int GetInFlightUploadJobs()const{return upload_jobs;}

        /** @brief CN: 记下"编号 id 的请求要把字节写进 buf"。 EN: Record that request `id` writes bytes into `buf`. */
        void RegisterDirectBuffer(uint64 id, ::hgl::render::vulkan::Buffer *buf, uint64 bytes)
        {
            direct_buffers.Add(id, buf);
            direct_all.Add(buf);
            direct_bytes += bytes;
        }

        /** @brief CN: 取走(并注销)编号对应的 staging；不是直写请求就返回 nullptr。 EN: Take (and unregister) the staging for `id`; nullptr if not a direct request. */
        ::hgl::render::vulkan::Buffer *TakeDirectBuffer(uint64 id)
        {
            ::hgl::render::vulkan::Buffer **p = direct_buffers.GetValuePointer(id);

            if (!p)
                return nullptr;

            const ::hgl::render::vulkan::Buffer *found = *p;

            direct_buffers.DeleteByKey(id);
            direct_all.Remove(const_cast<::hgl::render::vulkan::Buffer*>(found));
            direct_bytes -= found->GetSize();

            return const_cast<::hgl::render::vulkan::Buffer*>(found);
        }

        void OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file) override;
        void OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error) override;
        void OnFileCancelled(const FileLoadTicket &ticket) override;

    private:

        /// DMA 上传(或同步回退)全部落定后的唯一收尾点：转正句柄、注销作业计数、放引用。
        static void OnGeometryUploadDone(scene::Geometry *geometry, bool success, void *user_data);
    };

    void GeometryStreamingSystem::StreamHandler::OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file)
    {
        ::hgl::render::vulkan::Buffer *staging = TakeDirectBuffer(ticket.id);

        scene::GeometryAsset *asset = (owner && file) ? owner->FindAssetByRequest(ticket.id) : nullptr;

        if (asset)
        {
            if (staging)
            {
                // Direct-to-Staging：字节已由 IO 线程直写进映射缓冲；解析、建
                // device-local VertexAttribBuffer/IBO 并挂 BufferToBuffer 上传任务，收尾走
                // OnGeometryUploadDone（同步回退路径也会当场回调一次）。
                // staging 所有权移交装载器；本引用活到上传完成回调。
                void *map_ptr = staging->Map(0, staging->GetSize());

                if (map_ptr)
                {
                    UploadCtx *ctx = new UploadCtx{ this, ticket.id };

                    ++upload_jobs;
                    AddRef();     ///< 装载作业的引用挂到完成回调上

                    scene::LoadGeometryFromStagingAsync(asset->GetDevice(),
                                                        asset->GetVertexFormat(),
                                                        owner->upload_queue,
                                                        staging,
                                                        map_ptr,
                                                        static_cast<uint32>(staging->GetSize()),
                                                        file->GetFilename(),
                                                        OnGeometryUploadDone,
                                                        ctx,
                                                        owner->upload_owner_tag);
                }
                else
                {
                    staging->Unmap();
                    hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
                    asset->FailAsyncLoad("staging 映射失效");
                }
            }
            else
            {
                // 经典路径：`file` 只在回调期间有效，主线程同步解析 Minipack 并建 GPU buffer。
                scene::Geometry *geometry = scene::LoadGeometryFromMiniPackBytes(
                    asset->GetDevice(),
                    asset->GetVertexFormat(),
                    file->GetData(),
                    static_cast<uint32>(file->GetSize()),
                    file->GetFilename());

                if (!geometry)
                    asset->FailAsyncLoad("Minipack 解析失败");
                else
                {
                    // 所有权在调用返回后完全归句柄（或已按其关闭状态处置）。
                    if (asset->CommitGeometry(geometry))
                    {
                        const U8String u8_name = ToU8String(file->GetFilename());

                        MLogDebugF(ECSRenderSystems,"[GeometryStreaming] 就绪：{}（geo={:p}）",
                                  reinterpret_cast<const char *>(u8_name.c_str()),
                                  static_cast<void *>(geometry));
                    }
                    // 失败分支已由 CommitGeometry 销毁或保活上报，此处不得再 delete。
                }
            }
        }
        else if (staging)
        {
            // 句柄已消失或 owner 已脱钩：直写进来的字节随之作废。
            staging->Unmap();
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
        }

        Release();      ///< 此后不得再访问成员
    }

    void GeometryStreamingSystem::StreamHandler::OnGeometryUploadDone(scene::Geometry *geometry, bool success, void *user_data)
    {
        UploadCtx *ctx = static_cast<UploadCtx *>(user_data);
        StreamHandler *handler = ctx->handler;

        scene::Geometry *owned = (success ? geometry : nullptr);

        if (handler->owner && handler->owner->geometry_registry && owned)
        {
            scene::GeometryAsset *asset = handler->owner->FindAssetByRequest(ctx->request_id);

            if (asset)
            {
                // 所有权在调用返回后完全归句柄（或已按其关闭状态处置）。
                if (asset->CommitGeometry(owned))
                {
                    MLogDebugF(ECSRenderSystems,"[GeometryStreaming] DMA 就绪：geo={:p}", static_cast<void *>(owned));
                }
            }
            else
            {
                scene::GeometryFactoryInternal::Destroy(owned);   ///< 句柄已消失：未发布的几何就地销毁
            }
        }
        else if (owned)
        {
            scene::GeometryFactoryInternal::Destroy(owned);
        }

        if (handler->owner && handler->owner->geometry_registry && !owned)
        {
            if (scene::GeometryAsset *asset = handler->owner->FindAssetByRequest(ctx->request_id))
                asset->FailAsyncLoad("几何 Direct-to-Staging 装载失败");
            // 句柄已消失 ⇒ 无处标记；下一轮扫描自然不会再见到它。
        }

        delete ctx;
        --handler->upload_jobs;
        handler->Release();   ///< 此后不得再访问 handler
    }

    void GeometryStreamingSystem::StreamHandler::OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error)
    {
        if (::hgl::render::vulkan::Buffer *staging = TakeDirectBuffer(ticket.id))
        {
            // IO 线程只写了(或没写完)字节，映射始终由发起方在这里关闭
            staging->Unmap();
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
        }

        if (owner && owner->geometry_registry)
        {
            if (scene::GeometryAsset *asset = owner->FindAssetByRequest(ticket.id))
            {
                if (error == io::AsyncFileLoadError::BufferTooSmall)
                {
                    // 查询大小之后文件变大了：临时且可恢复，退回待办集合，下帧重新查尺寸再提交
                    asset->ClearAsyncRequest();
                }
                else
                {
                    const AnsiString reason = AnsiString("文件读取失败(AsyncFileLoadError=")
                                            + AnsiString::numberOf(static_cast<int>(error))
                                            + ")";

                    asset->FailAsyncLoad(reason.c_str());
                }
            }
        }

        Release();
    }

    void GeometryStreamingSystem::StreamHandler::OnFileCancelled(const FileLoadTicket &ticket)
    {
        if (::hgl::render::vulkan::Buffer *staging = TakeDirectBuffer(ticket.id))
        {
            staging->Unmap();
            hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
        }

        if (owner && owner->geometry_registry)
        {
            // 取消只回退「已提交」标记（Loading ⇒ MetaOnly），句柄留在待办集合里，
            // 下一帧重新排队 —— 取消不该把资源变成永久不可用。
            if (scene::GeometryAsset *asset = owner->FindAssetByRequest(ticket.id))
                asset->ClearAsyncRequest();
        }

        Release();
    }

    GeometryStreamingSystem::GeometryStreamingSystem()
        :RenderSystem("GeometryStreamingSystem")
    {
        // 必须早于渲染收集（见头文件说明）。
        SetExecutionPhase(ExecutionPhase::RenderPreBeginFrame);

        // 每个实例一个非零归属标记；0 保留给「未标注」（只有全队列关闭覆盖）。
        static hgl::atom_uint32 next_owner_tag{1};
        upload_owner_tag = next_owner_tag.fetch_add(1);
        if (upload_owner_tag == 0)
            upload_owner_tag = next_owner_tag.fetch_add(1);

        handler = new StreamHandler(this);
    }

    GeometryStreamingSystem::~GeometryStreamingSystem()
    {
        Shutdown();
    }

    void GeometryStreamingSystem::Shutdown()
    {
        // Direct-to-Staging 在途作业要先排空：借助仍存活的设备把队列跑到空
        // （上限兜底防死循环）。超时残留的作业不会丢 —— GpuUploadQueue 析构时
        // 会以 Cancelled 状态对每个未终态任务派发一次 on_complete，
        // 由 OnGeometryUploadDone 收回 staging/几何并释放 handler 引用。
        if (upload_queue && handler)
        {
            for (int spin = 0; spin < 3000 && handler->GetInFlightUploadJobs() > 0; ++spin)
            {
                upload_queue->Update();
                hgl::SleepSecond(0.001);
            }

            if (handler->GetInFlightUploadJobs() > 0)
            {
                MLogWarningF(ECSRenderSystems,"[GeometryStreaming] {} upload job(s) still in flight at shutdown; proving device idle before reporting them as cancelled",
                            handler->GetInFlightUploadJobs());

                // 不可判定（Unknown）提交不会在 Update 里提前发终态：GPU 可能仍在读
                // 共享 staging，提前通知会让作业在证据缺失时回收源与目标。这里用
                // 设备级完成证明，再让队列结算**本系统**的任务 —— 不波及同一队列上
                // 其他 owner 正在进行的上传。
                const auto outcome = upload_queue->QuiesceOwner(upload_owner_tag);
                if (outcome != scene::GpuUploadQueue::QuiesceOutcome::Quiesced
                 && outcome != scene::GpuUploadQueue::QuiesceOutcome::DeviceLostFinalized
                 && outcome != scene::GpuUploadQueue::QuiesceOutcome::Empty)
                {
                    MLogErrorF(ECSRenderSystems,"[GeometryStreaming] upload queue could not prove device idle; {} job(s) stay in flight and keep their staging",
                              handler->GetInFlightUploadJobs());
                }
            }
        }

        if (handler)
        {
            handler->DetachOwner();
            handler->Release();
            handler = nullptr;
        }

        load_manager      = nullptr;
        geometry_registry = nullptr;
        upload_queue      = nullptr;
        tex_manager       = nullptr;
    }

    bool GeometryStreamingSystem::EnsureManagers()
    {
        if (load_manager && geometry_registry)
            return true;

        if (!context)
            return false;

        scene::GraphicsContext *gc = context->Environment().GetGraphicsContext();

        if (!gc)
            return false;

        // 惰性抓取：系统在 InstallPrimitiveGroup 时注册，那一刻设备/管理器可能还没建。
        if (!load_manager)
            load_manager = gc->GetLoadedFileManager();

        if (!geometry_registry)
            geometry_registry = gc->GetGeometryAssetRegistry();

        // 上传队列与 staging 池寄生在 TextureManager 上（它拥有 GpuUploadQueue）。
        // 拿不到也不影响经典路径，只是永远退回 Submit 直读。
        if (!tex_manager)
            tex_manager = gc->GetTextureManager();

        if (tex_manager && !upload_queue)
            upload_queue = tex_manager->GetUploadQueue();

        return load_manager && geometry_registry;
    }

    scene::GeometryAsset *GeometryStreamingSystem::FindAssetByRequest(const uint64 request_id)const
    {
        if (!geometry_registry || request_id == 0)
            return nullptr;

        for (scene::GeometryAsset *asset : geometry_registry->GetAssets())
        {
            if (asset && asset->IsAsyncRequested() && asset->GetAsyncRequestID() == request_id)
                return asset;
        }

        return nullptr;
    }

    void GeometryStreamingSystem::AcquireOneFrame()
    {
        int submitted = 0;

        for (scene::GeometryAsset *asset : geometry_registry->GetAssets())
        {
            if (submitted >= kMaxSubmitPerFrame)
                break;

            if (!asset || asset->IsReady() || asset->IsAsyncRequested())
                continue;

            // 内置几何体在创建期就 Resident 了；万一没建成功（LoadFailed），
            // 它没有磁盘负载可读，绝不能把形状名当文件名送去读盘。
            if (!asset->NeedsFileLoad())
                continue;

            const PayloadState state = asset->GetPayloadState();

            // 失败/已销毁的句柄不自动重试：坏文件每帧重读磁盘只会刷屏，
            // 而且它对应的图元本来就因为未就绪而不渲染，不会画错。
            if (state == PayloadState::LoadFailed || state == PayloadState::Disposed)
                continue;

            const OSString &filename = asset->GetSpec().file_path;

            if (filename.IsEmpty())
                continue;

            handler->AddRef();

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
                    OSString route;             // 挂载根只用于选物理盘；取不到
                    scene::GetAssetMountRoot(uri.pack_name, route);     // 就退回默认通道

                    source = new asset::AssetURIByteSource(route, uri);
                }
            }

            // Direct-to-Staging：能解析物理文件、且在 staging 预算内时，预先分配
            // 映射缓冲并让 IO 线程直写其中；否则退回经典 Submit(内存副本)路径。
            // 预算门控与 TextureStreamingSystem 同口径：全部在途直写 staging 之和
            // 不得超过队列的 staging 上限，超限自然回退，不阻塞不重试风暴。
            ::hgl::render::vulkan::Buffer *staging = nullptr;
            void *map_ptr = nullptr;
            uint64 payload = 0;

            if (upload_queue && tex_manager)
            {
                payload = QueryPayloadBytes(key_path);

                if (payload > 0 &&
                    handler->GetPendingDirectBytes() + payload <= (uint64)upload_queue->GetMaxStagingMemory())
                {
                    staging = tex_manager->CreateTransferSourceBuffer(static_cast<VkDeviceSize>(payload));

                    if (staging)
                    {
                        map_ptr = staging->Map(0, staging->GetSize());

                        if (!map_ptr)
                        {
                            staging->Unmap();
                            hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
                            staging = nullptr;
                        }
                    }
                }
            }

            // map_ptr 只在 foldable（有物理路径）时建立，此时 source 必为空；
            // 经典通道则可能带 AssetURIByteSource（归档包裹按 URI 取字节）。
            FileLoadId id;

            if (map_ptr)
            {
                id = load_manager->SubmitDirect(key_path, map_ptr, static_cast<int64>(payload),
                                                handler, io::AsyncFilePriority::Normal,
                                                nullptr, nullptr, nullptr, payload);
            }
            else
            {
                id = load_manager->Submit(key_path, handler, io::AsyncFilePriority::Normal,
                                          nullptr, source);
            }

            if (id == 0)
            {
                handler->Release();     ///< 提交失败：不标记，下一帧自然重试

                if (staging)
                {
                    staging->Unmap();
                    hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
                }

                continue;
            }

            if (staging)
                handler->RegisterDirectBuffer(id, staging, payload);

            asset->MarkAsyncRequested(id);
            ++submitted;

            const U8String u8_filename = ToU8String(filename);

            LogDebugF("[GeometryStreaming] 提交读取：{}（request={}）",
                     reinterpret_cast<const char *>(u8_filename.c_str()),
                     static_cast<unsigned long long>(id));
        }
    }

    void GeometryStreamingSystem::Update(float delta_time)
    {
        (void)delta_time;

        if (!EnsureManagers())
            return;

        load_manager->Pump();       ///< ① 派发读盘完成回调（内部解析并建 buffer）
        AcquireOneFrame();          ///< ② 提交本帧该发起的读取
        load_manager->Collect();    ///< ③ 回收已归零的文件引用
    }

    int GeometryStreamingSystem::GetPendingRequestCount()const
    {
        if (!geometry_registry)
            return 0;

        int count = 0;

        for (scene::GeometryAsset *asset : geometry_registry->GetAssets())
        {
            if (asset && asset->IsAsyncRequested())
                ++count;
        }

        return count;
    }
}//namespace hgl::ecs

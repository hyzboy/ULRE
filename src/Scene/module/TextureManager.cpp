#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/core/ResourceDomain.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/VKImageCreateInfo.h>
#include<hgl/render/vulkan/VKImageView.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/VKBindlessTextureManager.h>
#include<hgl/scene/module/RenderPassManager.h>
#include<hgl/scene/module/TextureMipStreamer.h>
#include<hgl/asset/LoadedFileManager.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/module/SSBOBufferRegistry.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/vulkan/assets/RenderTargetAsset.h>
#include<hgl/scene/vulkan/assets/TextureArrayLayout.h>
#include<hgl/scene/assets/TextureArraySpec.h>
#include<hgl/scene/texture/TextureMemoryLoader.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/asset/LoadedFile.h>
#include<hgl/utf.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>



namespace hgl::scene{
const VkFormatProperties TextureManager::GetFormatProperties(const VkFormat format) const
{
    return GetPhyDevice()->GetFormatProperties(format);
}

GRAPH_MODULE_CONSTRUCT(TextureManager)
{
    EnsureTransferResources();
    if (GetDevice())
        upload_queue = new GpuUploadQueue(GetDevice());

    // 构造期通常拿不到上下文（见 OnGraphicsContextChanged 注释），两处尝试。
    AcquireDeviceAttrLifetime();
}

void TextureManager::AcquireDeviceAttrLifetime()
{
    if (!dev_attr_lifetime)
    {
        if (::hgl::render::vulkan::Device *dev = GetDevice())
            dev_attr_lifetime = ::hgl::render::vulkan::DeviceRuntimeLease(dev->GetDevAttr());
    }

    texture_asset_table.SetUseIndexProvider(this, &TextureManager::UseIndexProviderThunk);
}

::hgl::render::vulkan::ResourceUseIndexAccess TextureManager::UseIndexProviderThunk(void *user) noexcept
{
    TextureManager *const self = static_cast<TextureManager *>(user);

    if (!self || !self->dev_attr_lifetime)
        return ::hgl::render::vulkan::ResourceUseIndexAccess();

    // 退休侧访问：外部准入关闭后仍可查询。租约由调用方（`HasUnprovenUses`）
    // 在本次查询期间持有，因此索引不会在查询途中被销毁。
    return self->dev_attr_lifetime->AcquireUseIndexForRetirement();
}

    struct TextureManager::TextureArrayOperation
    {
        TextureManager *manager = nullptr;
        uint64 id = 0;
        TextureHandle handle;
        OSString spec_path;
        TextureArraySpec *spec = nullptr;
        TextureArrayLayout layout;
        ::hgl::render::vulkan::Texture2DArray *array = nullptr;
        ValueArray<TextureArrayLayerState> layers;
        ValueArray<uint64> layer_requests;
        ValueArray<uint64> layer_tasks;
        uint64 spec_request = 0;
        uint32 active_io = 0;
        uint32 active_gpu = 0;
        bool spec_loaded = false;
        bool terminating = false;
        bool failed = false;
        bool had_ready = false;
    };

    TextureManager::TextureArrayOperation *TextureManager::FindArrayOperation(const uint64 operation_id) const
    {
        if (operation_id == 0)
            return nullptr;
        for (int i = 0; i < array_operations_.GetCount(); ++i)
            if (array_operations_[i] && array_operations_[i]->id == operation_id)
                return array_operations_[i];
        return nullptr;
    }

    TextureManager::TextureArrayOperation *TextureManager::FindActiveArrayOperation(const TextureHandle &handle) const
    {
        if (!handle.IsValid())
            return nullptr;
        for (int i = 0; i < array_operations_.GetCount(); ++i)
        {
            TextureArrayOperation *op = array_operations_[i];
            if (op && !op->terminating && op->handle == handle)
                return op;
        }
        return nullptr;
    }

    void TextureManager::SyncArrayAssetLayerStates(TextureArrayOperation &op)
    {
        TextureAsset *asset = ResolveTextureAsset(op.handle);
        if (!asset)
            return;
        for (int i = 0; i < op.layers.GetCount(); ++i)
            asset->SetTextureArrayLayerState(static_cast<uint32>(i), op.layers[i]);
    }

    void TextureManager::DestroyArrayOperation(TextureArrayOperation *op)
    {
        if (!op)
            return;
        for (int i = 0; i < array_operations_.GetCount(); ++i)
        {
            if (array_operations_[i] == op)
            {
                array_operations_.Delete(i);
                break;
            }
        }
        delete op->spec;
        op->spec = nullptr;
        delete op;
    }

    void TextureManager::FailArrayOperation(TextureArrayOperation &op, const char *reason)
    {
        if (op.terminating)
            return;

        op.terminating = true;
        op.failed = true;
        for (int i = 0; i < op.layers.GetCount(); ++i)
            if (op.layers[i] != TextureArrayLayerState::Ready)
                op.layers[i] = TextureArrayLayerState::Failed;

        TextureAsset *asset = ResolveTextureAsset(op.handle);
        if (asset)
        {
            SyncArrayAssetLayerStates(op);
            if (op.had_ready)
                asset->FailAsyncLoadPreservingTexture(reason);
            else
                asset->FailAsyncLoad(reason);
        }
        else
        {
            // 壳体已失效：没有显式消费者能观察任何层，全部按未发布清理。
            op.had_ready = false;
        }

        // 停止队列中的后续层；在飞任务由队列各自收敛并回调本操作。
        for (int i = 0; i < op.layer_tasks.GetCount(); ++i)
        {
            const uint64 task_id = op.layer_tasks[i];
            if (task_id != 0)
                CancelUpload(task_id);
        }
        SettleArrayFinalize(op);
    }

    void TextureManager::SettleArrayFinalize(TextureArrayOperation &op)
    {
        if (!op.terminating || op.active_io != 0 || op.active_gpu != 0)
            return;

        if (op.array)
        {
            TextureAsset *asset = ResolveTextureAsset(op.handle);
            if (!op.had_ready)
            {
                if (asset && asset->GetTexture() == op.array)
                    asset->AbandonPendingArrayTexture();
                if (!DiscardUnpublishedTexture(op.array))
                    MLogErrorF(SceneModule,"[TextureManager] 数组未发布图像退休被拒（仅由管理侧保留）");
            }
            // had_ready：本体已经交给资产壳体继续持有，等待正常消费者证据退休。
            op.array = nullptr;
        }
        DestroyArrayOperation(&op);
    }

    void TextureManager::OnArrayUploadTask(GpuUploadTask *task, void *user_data)
    {
        TextureArrayOperation *op = static_cast<TextureArrayOperation *>(user_data);
        if (!task || !op || !op->manager)
            return;
        TextureManager *self = op->manager;
        if (self->FindArrayOperation(op->id) != op)
            return;

        int layer = -1;
        for (int i = 0; i < op->layer_tasks.GetCount(); ++i)
        {
            if (op->layer_tasks[i] != 0 && op->layer_tasks[i] == task->task_id)
            {
                layer = i;
                break;
            }
        }
        if (layer < 0)
            return; // 迟到、重复或未登记的拒绝回调

        op->layer_tasks[layer] = 0;
        if (op->active_gpu > 0)
            --op->active_gpu;

        if (op->terminating)
        {
            self->SettleArrayFinalize(*op);
            return;
        }

        if (task->state != UploadTaskState::Completed)
        {
            op->layers[layer] = TextureArrayLayerState::Failed;
            self->SyncArrayAssetLayerStates(*op);
            self->FailArrayOperation(*op, "数组层 GPU 上传未完成");
            return;
        }

        TextureAsset *asset = self->ResolveTextureAsset(op->handle);
        if (!asset)
        {
            op->layers[layer] = TextureArrayLayerState::Failed;
            op->had_ready = false;
            self->FailArrayOperation(*op, "数组资产句柄已失效");
            return;
        }

        op->layers[layer] = TextureArrayLayerState::Ready;
        op->had_ready = true;
        asset->SetTextureArrayLayerState(static_cast<uint32>(layer), TextureArrayLayerState::Ready);

        bool all_ready = true;
        for (int i = 0; i < op->layers.GetCount(); ++i)
            if (op->layers[i] != TextureArrayLayerState::Ready)
            {
                all_ready = false;
                break;
            }
        if (!all_ready)
            return;

        if (!asset->CommitAsyncTexture(op->array))
        {
            self->FailArrayOperation(*op, "数组整组发布失败");
            return;
        }
        op->array = nullptr;
        op->terminating = true;
        self->DestroyArrayOperation(op);
    }

    uint64 TextureManager::StartTextureArrayOperation(const TextureHandle handle,const OSString &spec_path)
    {
        TextureAsset *asset = ResolveTextureAsset(handle);
        if (!asset || !asset->IsTextureArray() || asset->HasMipStreaming())
            return 0;
        if (TextureArrayOperation *existing = FindActiveArrayOperation(handle))
            return existing->id;

        TextureArrayOperation *op = new TextureArrayOperation();
        op->manager = this;
        op->id = next_array_operation_id_++;
        op->handle = handle;
        op->spec_path = spec_path;
        array_operations_.Add(op);
        return op->id;
    }

    bool TextureManager::GetActiveTextureArrayOperation(const TextureHandle handle,uint64 &out_id) const
    {
        out_id = 0;
        TextureArrayOperation *op = FindActiveArrayOperation(handle);
        if (!op)
            return false;
        out_id = op->id;
        return true;
    }

    bool TextureManager::BindTextureArraySpecRequest(const uint64 operation_id,const uint64 request_id)
    {
        TextureArrayOperation *op = FindArrayOperation(operation_id);
        if (!op || op->terminating || request_id == 0 || op->spec_request != 0)
            return false;
        op->spec_request = request_id;
        ++op->active_io;
        return true;
    }

    bool TextureManager::OnTextureArraySpecLoaded(const uint64 operation_id,const uint64 request_id,
                                                  const void *data,int64 size)
    {
        TextureArrayOperation *op = FindArrayOperation(operation_id);
        if (!op || op->spec_request != request_id || request_id == 0)
            return false;
        op->spec_request = 0;
        if (op->active_io > 0)
            --op->active_io;
        if (op->terminating)
        {
            SettleArrayFinalize(*op);
            return false;
        }
        if (!data || size <= 0)
        {
            FailArrayOperation(*op, "数组规约读取结果为空");
            return false;
        }

        TextureAsset *asset = ResolveTextureAsset(op->handle);
        if (!asset)
        {
            op->had_ready = false;
            FailArrayOperation(*op, "数组资产句柄已失效");
            return false;
        }

        TextureArraySpec *spec = new TextureArraySpec();
        TextureArraySpecParseError parse_error;
        const bool flat = op->spec_path.EndsWithIgnoreCase(OS_TEXT(".fb"));
        const TextureURI uri = TextureURI::Parse(asset->GetTextureArrayURI());
        if (!ParseTextureArraySpecBytes(uri, data, size, flat, *spec, &parse_error))
        {
            delete spec;
            FailArrayOperation(*op, "数组规约解析失败");
            return false;
        }

        TextureArrayLayout layout;
        AnsiString layout_error;
        if (!MakeTextureArrayLayout(*spec, layout, &layout_error) || spec->layers.GetCount() <= 0)
        {
            delete spec;
            FailArrayOperation(*op, "数组契约非法");
            return false;
        }

        const int layer_count = spec->layers.GetCount();
        ::hgl::render::vulkan::Texture2DArray *array = CreateTexture2DArray(spec->name, layout.width, layout.height,
            static_cast<uint32>(layer_count), layout.format, layout.mipmaps);
        if (!array)
        {
            delete spec;
            FailArrayOperation(*op, "数组空纹理创建失败");
            return false;
        }

        op->spec = spec;
        op->layout = layout;
        op->array = array;
        op->spec_loaded = true;
        op->layers.Clear();
        op->layer_requests.Clear();
        op->layer_tasks.Clear();
        for (int i = 0; i < layer_count; ++i)
        {
            op->layers.Add(TextureArrayLayerState::Queued);
            op->layer_requests.Add(0);
            op->layer_tasks.Add(0);
        }
        asset->BeginTextureArrayLayers(static_cast<uint32>(layer_count));
        asset->BindPendingArrayTexture(array);
        return true;
    }

    bool TextureManager::AcquireTextureArrayLayer(const uint64 operation_id,const uint32 max_busy_layers,
                                                  uint32 &out_layer,OSString &out_uri)
    {
        TextureArrayOperation *op = FindArrayOperation(operation_id);
        if (!op || op->terminating || !op->spec_loaded || max_busy_layers == 0)
            return false;
        if (!ResolveTextureAsset(op->handle))
            return false;

        uint32 busy = 0;
        for (int i = 0; i < op->layers.GetCount(); ++i)
        {
            const TextureArrayLayerState s = op->layers[i];
            if (s == TextureArrayLayerState::Reading
             || s == TextureArrayLayerState::UploadPending
             || s == TextureArrayLayerState::GpuPending)
                ++busy;
        }
        if (busy >= max_busy_layers)
            return false;

        for (int i = 0; i < op->layers.GetCount(); ++i)
        {
            if (op->layers[i] != TextureArrayLayerState::Queued || !op->spec->layers[i])
                continue;
            op->layers[i] = TextureArrayLayerState::Reading;
            ++op->active_io;
            out_layer = static_cast<uint32>(i);
            out_uri = op->spec->layers[i]->uri;
            SyncArrayAssetLayerStates(*op);
            return true;
        }
        return false;
    }

    void TextureManager::BindTextureArrayLayerRequest(const uint64 operation_id,const uint32 layer,const uint64 request_id)
    {
        TextureArrayOperation *op = FindArrayOperation(operation_id);
        if (!op || request_id == 0 || layer >= static_cast<uint32>(op->layers.GetCount()))
            return;
        if (op->layers[layer] == TextureArrayLayerState::Reading && op->layer_requests[layer] == 0)
            op->layer_requests[layer] = request_id;
    }

    void TextureManager::OnTextureArrayLayerRequestRefused(const uint64 operation_id,const uint32 layer)
    {
        TextureArrayOperation *op = FindArrayOperation(operation_id);
        if (!op || layer >= static_cast<uint32>(op->layers.GetCount()))
            return;
        if (op->layers[layer] != TextureArrayLayerState::Reading || op->layer_requests[layer] != 0)
            return;
        if (op->active_io > 0)
            --op->active_io;
        if (!op->terminating)
        {
            op->layers[layer] = TextureArrayLayerState::Queued;
            SyncArrayAssetLayerStates(*op);
        }
        SettleArrayFinalize(*op);
    }

    bool TextureManager::OnTextureArrayLayerLoaded(const uint64 operation_id,const uint32 layer,
                                                   const uint64 request_id,const void *data,int64 size)
    {
        TextureArrayOperation *op = FindArrayOperation(operation_id);
        if (!op || layer >= static_cast<uint32>(op->layers.GetCount())
            || request_id == 0 || op->layer_requests[layer] != request_id)
            return false;

        op->layer_requests[layer] = 0;
        if (op->active_io > 0)
            --op->active_io;
        if (op->terminating)
        {
            SettleArrayFinalize(*op);
            return false;
        }
        if (!data || size <= 0 || !op->array)
        {
            op->layers[layer] = TextureArrayLayerState::Failed;
            SyncArrayAssetLayerStates(*op);
            FailArrayOperation(*op, "数组层读取结果为空");
            return false;
        }

        const uint64 task_id = CreateTexture2DArrayLayerFromMemoryAsync(this, op->array, layer,
            data, size, op->layout.policy, UploadPriority::Normal, &TextureManager::OnArrayUploadTask,
            op, op->spec_path);
        if (task_id == 0)
        {
            op->layers[layer] = TextureArrayLayerState::Failed;
            SyncArrayAssetLayerStates(*op);
            FailArrayOperation(*op, "数组层上传任务提交失败");
            return false;
        }

        op->layer_tasks[layer] = task_id;
        ++op->active_gpu;
        op->layers[layer] = TextureArrayLayerState::UploadPending;
        SyncArrayAssetLayerStates(*op);
        return true;
    }

    void TextureManager::OnTextureArrayRequestFailed(const uint64 operation_id,const uint64 request_id,
                                                     const uint32 layer,const bool is_spec)
    {
        TextureArrayOperation *op = FindArrayOperation(operation_id);
        if (!op)
            return;
        if (is_spec)
        {
            if (op->spec_request != request_id || request_id == 0)
                return;
            op->spec_request = 0;
            if (op->active_io > 0)
                --op->active_io;
            FailArrayOperation(*op, "数组规约读取失败");
            return;
        }

        if (layer >= static_cast<uint32>(op->layers.GetCount())
            || op->layer_requests[layer] != request_id || request_id == 0)
            return;
        op->layer_requests[layer] = 0;
        if (op->active_io > 0)
            --op->active_io;
        if (!op->terminating)
        {
            op->layers[layer] = TextureArrayLayerState::Failed;
            SyncArrayAssetLayerStates(*op);
            FailArrayOperation(*op, "数组层读取失败");
            return;
        }
        SettleArrayFinalize(*op);
    }

    void TextureManager::OnTextureArrayRequestCancelled(const uint64 operation_id,const uint64 request_id,
                                                        const bool is_spec)
    {
        TextureArrayOperation *op = FindArrayOperation(operation_id);
        if (!op || request_id == 0)
            return;
        if (is_spec)
        {
            if (op->spec_request != request_id)
                return;
            op->spec_request = 0;
            if (op->active_io > 0)
                --op->active_io;
            if (!op->terminating)
            {
                if (TextureAsset *asset = ResolveTextureAsset(op->handle))
                    asset->ClearAsyncRequest();
            }
            else
                SettleArrayFinalize(*op);
            return;
        }

        int found = -1;
        for (int i = 0; i < op->layer_requests.GetCount(); ++i)
            if (op->layer_requests[i] == request_id)
            {
                found = i;
                break;
            }
        if (found < 0)
            return;
        op->layer_requests[found] = 0;
        if (op->active_io > 0)
            --op->active_io;
        if (!op->terminating)
        {
            op->layers[found] = TextureArrayLayerState::Queued;
            SyncArrayAssetLayerStates(*op);
        }
        SettleArrayFinalize(*op);
    }

    uint64 TextureManager::GetTextureArrayLayerTask(const uint64 operation_id,const uint32 layer) const
    {
        const TextureArrayOperation *op = FindArrayOperation(operation_id);
        if (!op || layer >= static_cast<uint32>(op->layer_tasks.GetCount()))
            return 0;
        return op->layer_tasks[layer];
    }

    void TextureManager::StopTextureArrayOperations()
    {
        for (int i = array_operations_.GetCount() - 1; i >= 0; --i)
        {
            if (i >= array_operations_.GetCount())
                continue;
            TextureArrayOperation *op = array_operations_[i];
            if (!op)
                continue;
            if (!op->terminating)
                FailArrayOperation(*op, "纹理数组加载因关闭中止");
            else
                SettleArrayFinalize(*op);
        }
    }

TextureManager::~TextureManager()
{
    // R2-C：析构是 `Release()` 之外的第二条销毁路径（D2 形态）。退休位未放行时
    // 只摘引用不删除：对象按 leak_and_report 计入残留，比在状态未证明的设备上
    // 销毁 fence / 队列安全。
    //
    // 先解绑退休时钟：它指向渲染目标持有的 Queue，目标随世界关闭先行销毁。
    // `~GpuUploadQueue` 会给在途任务补发 on_complete，回调经
    // `TextureManager::Destory → GetRetireSubmitSerial` 读该队列；指针非空但目标
    // 已释放 ⇒ 判空无效，直接 AV（实测 MutexLock @ 0xFEEEFEEE）。
    retire_clock_queue = nullptr;

    if(RetireAllowed("TextureManager::~TextureManager"))
    {
        StopTextureArrayOperations();
        ReleaseAllCandidateUploads("TextureManager::~TextureManager");
        // R1-a：析构只能**提交**关闭请求，不能在此完成不可失败的清理。
        // 静默未证明 ⇒ 保留队列、命令缓冲、传输环与在飞任务/staging，只断引用
        // （O1 = leak_and_report）。删掉它们等于在 GPU 仍引用时释放。
        if (upload_queue)
        {
            if (upload_queue->Close() == GpuUploadQueue::CloseResult::BlockedNotProven)
            {
                MLogErrorF(SceneModule,"[TextureManager] 析构期上传队列关闭未证明静默：队列与在飞 staging 按残留保留（不释放）");
                upload_queue = nullptr;
                mip_streamer = nullptr;
            }
            else
            {
                SAFE_CLEAR(upload_queue);
                SAFE_CLEAR(mip_streamer);
            }
        }
        // 队列关闭已给所有 GPU 任务终态；剩余仅有 IO 路由的操作随管理器销毁，
        // 其图像若仍登记在 texture_set 由下方统一处理。
        while (!array_operations_.IsEmpty())
            DestroyArrayOperation(array_operations_[array_operations_.GetCount() - 1]);

        SAFE_CLEAR(texture_queue);
        SAFE_CLEAR(texture_cmd_buf);
    }
    else
    {
        while (!array_operations_.IsEmpty())
            DestroyArrayOperation(array_operations_[array_operations_.GetCount() - 1]);
        upload_queue    =nullptr;
        texture_queue   =nullptr;
        texture_cmd_buf =nullptr;
    }
}

bool TextureManager::AdmissionsAllowed(const char *what)
{
    GraphicsContext *gc=GetGraphicsContext();
    return !gc || gc->AdmissionsAllowed(what);
}

bool TextureManager::RetireAllowed(const char *what)
{
    GraphicsContext *gc=GetGraphicsContext();
    return !gc || gc->RetireAllowed(what);
}

GpuUploadQueue::CloseResult TextureManager::CloseUploadQueueForShutdown()
{
    if (!upload_queue)
    {
        upload_close_blocked = false;
        return GpuUploadQueue::CloseResult::AlreadyClosed;
    }

    const GpuUploadQueue::CloseResult result = upload_queue->Close();

    upload_close_blocked = (result == GpuUploadQueue::CloseResult::BlockedNotProven);

    if (upload_close_blocked)
    {
        // 不 delete、不清指针：责任仍在该队列上。调用方（Release / 上下文关闭）
        // 必须据此阻塞，等取得设备静默证明后重试，而不是往下销毁纹理。
        MLogErrorF(SceneModule,"[TextureManager] 上传队列关闭未证明静默：保留队列与其在飞 staging，纹理清理中止（可重试）");
        return result;
    }

    SAFE_CLEAR(upload_queue);
    return result;
}

void TextureManager::Release()
{
    // 退休时钟是渲染目标队列的**裸借用**（WorldRenderRunner 每帧幂等绑定）。
    // 世界的渲染目标先于图形模块关闭，此指针在模块释放阶段通常已经悬垂；
    // 下面的 `~GpuUploadQueue` 会给在途上传补发 on_complete，回调会经
    // `Destory → GetRetireSubmitSerial` 解引用它。必须先解绑，让阈值计算退化为 0
    // （fail-closed：不声称任何提交已完成），而不是读已释放的队列。
    retire_clock_queue = nullptr;

    // R2-C：纹理本体、fence、上传队列都是 GPU 依赖对象。设备的退休条件由上下文
    // 从 SubmissionTracker 取证后写入闸门；未放行时整体保留并计入残留（O1=leak_and_report），
    // 各映射表只存观测指针，随本管理器析构消失，不会二次访问。
    if(!RetireAllowed("TextureManager::Release"))
        return;

    // R2-b：整体关闭与单条退休必须共用同一份额门。仍有消费者在世 ⇒ 什么都不动
    // （纹理、句柄表、上传队列、池都保留），由上下文关闭如实阻塞并可重试。
    {
        const uint32 live_texture_shares = GetTextureLiveShareCount();

        if (live_texture_shares != 0)
        {
            MLogErrorF(SceneModule,"[TextureManager] Release 被拒绝：仍有 {} 份纹理消费者份额在世（保留纹理与上传队列，待归还后重试）", live_texture_shares);
            return;
        }
    }

    // 关闭期：视图借用必须已清零（借用是 CPU 端 RAII，帧已结束）。
    // 仍有借用 ⇒ 该纹理的图像本体保留（fail-closed：不 UAF），并如实上报。
    ValueArray<::hgl::render::vulkan::Texture *> view_blocked;
    auto destroy_pending = [this, &view_blocked](::hgl::render::vulkan::Texture *tex)
    {
        if (!tex)
            return;

        if (BorrowedViewCountOf(tex) != 0)
        {
            view_blocked.Add(tex);
            return;
        }

        ReleaseTextureIdentity(tex);
        delete tex;
    };

    for(int i=0;i<pending_texture_deletes_.GetCount();++i)
        destroy_pending(pending_texture_deletes_[i].texture);
    pending_texture_deletes_.Clear();

    // T1（rh4-texture-owner）：顺序必须是「先排空上传队列，后释放句柄表」。
    // T4 起上传回调不再持裸壳体指针（user_data 只放本管理器，回填目标按 task_id
    // 回表取句柄再解析），但队列关闭仍会给在途任务补发一次 on_complete：
    // 若先 ReleaseAll，回调会因句柄失效而销毁这趟上传结果 —— 结果不丢，但白白丢掉
    // 一次已完成的 GPU 上传。先关闭队列可把在途数压到 0，避免这批无谓重传。
    // 注意：上传队列不拥有纹理本体（纹理由下方 texture_set 循环销毁），本行仍在
    // texture_set 清理之前，故「OnUnloadPayload 必须跑在纹理仍有效时」的既有不变式不变。
    //
    // R1-a：关闭是**可失败**操作。静默未证明时队列连同命令缓冲/传输环/在飞任务/
    // staging 全部保留，纹理销毁必须一起中止 —— 在飞上传仍可能引用共享 staging
    // 与目标纹理，此时继续 delete 纹理就是把在飞资源砸在 GPU 手上。
    StopTextureArrayOperations();
    if (CloseUploadQueueForShutdown() == GpuUploadQueue::CloseResult::BlockedNotProven)
        return;

    // 候选上传事务的候选图/staging/命令缓冲同样只有在设备静默已证明后
    // （RetireAllowed 已放行）才允许释放；未知完成记录不得在此猜测回收。
    ReleaseAllCandidateUploads("TextureManager::Release");

    // Close 已同步派发终态；没有 IO 宿主的残留操作在这里只释放管理记录。
    while (!array_operations_.IsEmpty())
        DestroyArrayOperation(array_operations_[array_operations_.GetCount() - 1]);

    // 取消回调会在上面这一步把被取消的上传结果追加进 pending_texture_deletes_，
    // 且此时退休时钟已解绑（ready_epoch=0 ⇒ 永远“未证明”）。若不在本函数内补一次
    // 排空，这些纹理会跨过设备销毁成为终态泄漏（实测 leaked objects=2）。
    // 走到这里说明退休闸门已放行，直接物理销毁是安全的。
    for(int i=0;i<pending_texture_deletes_.GetCount();++i)
        destroy_pending(pending_texture_deletes_[i].texture);
    pending_texture_deletes_.Clear();

    // 纹理句柄表归本管理器所有：先按稳定快照逐个 Release + delete，再动纹理本体，
    // 这样句柄的 OnUnloadPayload 一定跑在纹理对象仍然有效的时候。
    texture_asset_table.ReleaseAll();

    // Delete using a stable snapshot so destructor-side unregister is safe.
    if (texture_set.GetCount() > 0)
    {
        ValueArray<::hgl::render::vulkan::Texture *> to_delete;
        for (auto *tex : texture_set)
            to_delete.Add(tex);

        for (int i = 0; i < to_delete.GetCount(); ++i)
            destroy_pending(to_delete[i]);

        texture_set.Clear();
    }

    if(!view_blocked.IsEmpty())
    {
        MLogErrorF(SceneModule,"[TextureManager] 关闭时仍有 {} 个纹理的图像视图借用未归还；这些图像本体按 fail-closed 保留（不 UAF，仅关停期泄漏）",
                  view_blocked.GetCount());
    }

    // 视图身份域收尾：收割已归还的推迟视图后关闭域，残留视为违约收尾。
    DrainDeferredImageViews();

    if(image_view_slots.GetDomain()!=0)
    {
        const uint32 borrowed=image_view_slots.BorrowedSlotCount();

        if(borrowed!=0)
            MLogErrorF(SceneModule,"[TextureManager] 关闭时仍有 {} 个图像视图被借用",borrowed);

        image_view_slots.CloseDomain();
    }

    if (image_set.GetCount() > 0)
        image_set.Clear();

    if (texture_by_id.GetCount() > 0)
        texture_by_id.Clear();

    for (auto &cache : texture_by_filename)
        cache.Clear();
    for (auto &cache : texture_cube_by_filename)
        cache.Clear();

    // Clean up texture transfer resources (queue holds fences that need cleanup)
    SAFE_CLEAR(texture_queue);
    SAFE_CLEAR(texture_cmd_buf);

    // 关闭本体身份域：此后任何遗留的 TextureObjectHandle 都必须确定解析失败，
    // 而不是读到已释放槽位（同 `TextureAssetTable` 的关闭纪律）。
    texture_object_slots.CloseDomain();
}

void TextureManager::OnGraphicsContextChanged(GraphicsContext *)
{
    // 构造期上下文为空（见 AcquireDeviceAttrLifetime 注释），真正的取得点在这里。
    AcquireDeviceAttrLifetime();
    EnsureTransferResources();
}

void TextureManager::EnsureTransferResources()
{

    auto dev=GetDevice();
    auto phy_device=GetPhyDevice();

    if(!dev || !phy_device)
        return;

    if(!upload_queue)
        upload_queue=new GpuUploadQueue(dev);

    if(texture_cmd_buf && texture_queue)
        return;

    if(!texture_cmd_buf)
        texture_cmd_buf=dev->CreateTextureCommandBuffer("TextureManager");

    if(!texture_queue)
        texture_queue=dev->CreateQueue("TextureManager");

    if(texture_cmd_buf && texture_queue)
        texture_serial=0;
}

void TextureManager::OnTextureDestroying(::hgl::render::vulkan::Texture *tex)
{
    if(!tex)
        return;

    if(auto *gc=GetGraphicsContext())
    {
        if(auto *bindless=gc->GetBindlessTextureManager())
            bindless->NotifyTextureDestroyed(tex->GetUniqueID());
    }

    Release(tex);
}

::hgl::render::vulkan::UploadLaneSignal TextureManager::GetUploadLaneSignal() const
{
    ::hgl::render::vulkan::UploadLaneSignal lane;

    if(!upload_queue)
        return lane;

    lane.semaphore = upload_queue->GetUploadLane();
    lane.value     = upload_queue->GetUploadLaneValue();
    return lane;
}

TextureObjectHandle TextureManager::RegisterTextureIdentity(::hgl::render::vulkan::Texture *tex)
{
    if(!tex)
        return TextureObjectHandle();

    // 本表的域只在第一次登记时分配；此后所有纹理共享同一注册域。
    if(texture_object_slots.GetDomain()==0)
    {
        ResourceDomainRegistry &domains=GetResourceDomainRegistry();

        const ResourceDomainId domain=
            domains.Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture));

        if(domain==0)
            return TextureObjectHandle();

        // IdentityOnly：本表只发身份，不向可跨线程的活目录暴露槽位读入口。
        if(!texture_object_slots.BindDomain(domain,TextureObjectSlotMap::AuthorityMode::IdentityOnly))
        {
            // 分配成功但绑定失败：让域名录条目可回收，不能当成初始化成功。
            domains.BeginClose(domain);
            domains.MarkClosed(domain);
            return TextureObjectHandle();
        }
    }

    if(!texture_object_slots.ReserveSlotCapacityForRegistration())
        return TextureObjectHandle();

    const TextureObjectSlotMap::RegistrationReservation reservation=
        texture_object_slots.ReserveRegistration(tex);

    if(!reservation.valid)
        return TextureObjectHandle();

    const TextureObjectHandle handle=texture_object_slots.CommitRegistration(reservation);

    if(!handle.IsValid())
    {
        texture_object_slots.CancelRegistration(reservation);
        return TextureObjectHandle();
    }

    if(!tex->BindHandle(handle))
    {
        // 载荷已绑定过别的句柄：不允许换绑，撤销本次登记，身份保持原值。
        ::hgl::render::vulkan::Texture *released=nullptr;
        texture_object_slots.ReleaseSlotGuaranteed(handle,released);
        return TextureObjectHandle();
    }

    // c24a-texture-use-reg / c24d-material-texture-uses：这里**永远不**声明「覆盖完整」。
    //
    // 已登记的纹理用途：渲染目标附件（`MakeAttachmentResourceIdentity`）、回读、
    // compute/文本等自持纹理站点。**bindless 材质采样不可能逐次登记**：着色器按材质
    // 纹理行号间接寻址，CPU 在录制期不知道某次 draw 采了哪几张图；而且命令单元的
    // 用途槽是编译期内联数组（硬上限 48），真实场景的采样纹理数远超此数。
    //
    // 所以材质采样的证据放在**行可达性**上
    // （`HasLiveMaterialTextureReferences` → `SSBOBufferRegistry::IsTextureHandleReferenced`
    // → `MaterialTextureReferencePool::ReferencesTextureHandle`），与用途索引取并集。
    // 声明覆盖会把「索引里没有 ⇒ 没被采样」这条不成立的推断写成契约，一旦收紧退休门
    // 就会在着色器仍在采样时销毁纹理。
    return handle;
}

ImageViewHandle TextureManager::RegisterImageView(::hgl::render::vulkan::ImageView *view)
{
    if(!view)
        return ImageViewHandle();

    // 视图身份表与纹理本体表共用「同类不同域」的手法：视图是独立一层，
    // 生命周期比纹理壳体短（伴生视图惰性创建），不能与本体句柄互相冒充。
    if(image_view_slots.GetDomain()==0)
    {
        ResourceDomainRegistry &domains=GetResourceDomainRegistry();

        const ResourceDomainId domain=
            domains.Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Texture));

        if(domain==0)
            return ImageViewHandle();

        // 默认（Resolvable）：视图需要借用语义（描述符写入期间不得销毁）。
        if(!image_view_slots.BindDomain(domain))
        {
            domains.BeginClose(domain);
            domains.MarkClosed(domain);
            return ImageViewHandle();
        }
    }

    const ImageViewHandle handle=image_view_slots.Acquire(view);

    if(!handle.IsValid())
        MLogErrorF(SceneModule,"[TextureManager] 视图身份登记失败（域已关闭/容量耗尽）：ImageView={:p}",
                  static_cast<void *>(view));

    return handle;
}

bool TextureManager::ReleaseImageView(::hgl::render::vulkan::ImageView *view)
{
    if(!view)
        return false;

    const ImageViewHandle handle=image_view_slots.FindHandle(view);

    // 未登记（离线工具/测试自建）：由调用方直接销毁，保持接线前行为。
    if(!handle.IsValid())
        return false;

    ::hgl::render::vulkan::ImageView *payload=nullptr;

    switch(image_view_slots.ReleaseSlot(handle,payload))
    {
        case ::hgl::render::vulkan::ImageViewSlotMap::ReleaseResult::Released:
            delete payload;
            return true;

        case ::hgl::render::vulkan::ImageViewSlotMap::ReleaseResult::DeferredUses:
            // 借用中：身份已失效，载荷等最后一个归还者交回后由
            // DrainDeferredImageViews 收割。图像本体此时也还不能销毁。
            return true;

        default:
            return false;
    }
}

uint32 TextureManager::BorrowedViewCountOf(const ::hgl::render::vulkan::Texture *tex) const
{
    if(!tex)
        return 0;

    uint32 count=image_view_slots.BorrowCountOf(tex->GetMainViewHandle());
    count+=image_view_slots.BorrowCountOf(tex->GetArrayViewHandle());

    return count;
}

void TextureManager::DrainDeferredImageViews()
{
    ValueArray<::hgl::render::vulkan::ImageView *> pending;

    image_view_slots.TakePendingReleased(pending);

    for(int i=0;i<pending.GetCount();++i)
        delete pending[i];
}

void TextureManager::ReleaseTextureIdentity(::hgl::render::vulkan::Texture *tex){
    if(!tex||!tex->HasHandle())
        return;

    // C03：身份即将失效 ⇒ 先摘除用途索引里的登记，否则每个被销毁的纹理都会把
    // 索引键永久占住（容量 1024，跨类别共享），最终让全类别退休退化成 Unindexed。
    if(dev_attr_lifetime)
    {
        ::hgl::render::vulkan::ResourceUseIndexAccess index_access =
            dev_attr_lifetime->AcquireUseIndexForRetirement();
        ::hgl::render::vulkan::ResourceUseIndex *const index = index_access.Get();

        if(index)
        {
            const ::hgl::render::vulkan::ResourceIdentity identity = ::hgl::render::vulkan::MakeResourceIdentity(tex->GetHandle());

            if(::hgl::render::vulkan::IsUsableResourceIdentity(identity))
                index->Forget(identity);
        }
    }

    // 不分配、不失败地让身份失效：空闲表收不下时封存槽位，绝不留下
    // 「纹理已销毁、身份仍存活」的悬空槽位。DeferredUses 表示仍有借用，
    // 此时调用方不得销毁纹理 —— 如实记日志，由残留清单处置。
    ::hgl::render::vulkan::Texture *released=nullptr;
    const SlotReleaseResult result=
        texture_object_slots.ReleaseSlotGuaranteed(tex->GetHandle(),released);

    if(result==SlotReleaseResult::DeferredUses)
        MLogErrorF(SceneModule,"[TextureManager] 纹理身份释放被借用推迟（不得销毁，id={}）",tex->GetID());
}

bool TextureManager::HasLiveMaterialTextureReferences(const ::hgl::render::vulkan::Texture *tex) const
{
    if(!tex)
        return false;

    GraphicsContext *gc=GetGraphicsContext();

    if(!gc)
        return false;

    ::hgl::render::vulkan::BindlessTextureManager *bindless=gc->GetBindlessTextureManager();

    if(!bindless)
        return false;

    // 行里只存 bindless 句柄 ⇒ 先由本体正向取句柄（唯一权威 `tex_cache_`）。
    // 句柄为 0（未注册 / 已被顶替）⇒ 任何行都不可能在引用这张本体。
    const uint32_t tex_handle=bindless->GetTextureHandle(tex->GetUniqueID());

    if(tex_handle==0)
        return false;

    SSBOBufferRegistry *ssbo=gc->GetSSBOBufferRegistry();

    if(!ssbo)
        return false;

    return ssbo->IsTextureHandleReferenced(tex_handle);
}

bool TextureManager::TextureLastShareReturnThunk(void *user,TextureHandle handle)
{
    TextureManager *const self=static_cast<TextureManager *>(user);

    if(!self||!handle.IsValid())
        return false;

    // 只**受理**退休请求，不在这里泵动：本函数可能在某个份额的析构调用栈里，
    // 泵动会重入执行器自己。真正推进仍由既有归还/帧边界/关闭路径触发。
    if(!self->credential_retire_book)
        return false;   // 无请求簿 ⇒ 责任留在注册表，等关闭路径整体收敛

    return self->credential_retire_book->ParkTextureAsset(handle);
}

bool TextureManager::AcquireTextureShare(const TextureHandle handle,
                                        ResourceHolderShare<TextureAssetTag> &out_share)
{
    if(!texture_holders)
        return false;

    return texture_asset_table.AcquireShare(handle,out_share);
}

void TextureManager::SetTextureHolders(ResourceHolderRegistry<TextureAssetTag> *registry)
{
    texture_holders=registry;

    if(texture_holders)
    {
        // 「最后一份归还」同步交接：归还线程上直接把退休请求交给请求簿，
        // 消除「已归还但还没人重试退休」的窗口。钩子里只受理、不泵动。
        texture_holders->SetLastReturnHook(&TextureManager::TextureLastShareReturnThunk,this);
    }

    texture_asset_table.SetHolders(registry);
}

bool TextureManager::HasTextureShares(const TextureHandle handle) const
{
    return texture_asset_table.HasShares(handle);
}

uint32 TextureManager::GetTextureLiveShareCount() const
{
    return texture_holders ? texture_holders->LiveShareCount() : 0u;
}

const ::hgl::render::vulkan::TextureID TextureManager::Add(::hgl::render::vulkan::Texture *tex)
{
    if(!tex)
        return(-1);

    if(tex->GetOwner()!=this)
        return(-2);

    if(texture_set.Contains(tex))
        return tex->GetID();

    // 本体身份必须在**任何发布动作之前**建立：无法登记 ⇒ 这张纹理永远无法被用途
    // 账本接受，返回一个「看似成功但没有身份」的纹理只会把失败推迟到首帧渲染。
    // 因此先做可失败步骤，成功后才写入集合/ID 映射/设备追踪。
    if(!RegisterTextureIdentity(tex).IsValid())
    {
        MLogErrorF(SceneModule,"[TextureManager] 纹理本体身份登记失败，拒绝发布（id={}）",tex->GetID());
        return(-3);
    }

    texture_set.Add(tex);
    texture_by_id.Add(tex->GetID(),tex);

    ::hgl::render::vulkan::Device *dev = GetDevice();
    if (dev)
    {
        AnsiString name = "Texture_" + AnsiString::numberOf(static_cast<int>(tex->GetID()));
        dev->TrackTexture(tex, name);
    }

    return tex->GetID();
}

const ::hgl::render::vulkan::TextureID TextureManager::Add(::hgl::render::vulkan::Texture *tex,const OSString &tn,bool auto_mipmaps)
{
    ::hgl::render::vulkan::TextureID id=Add(tex);

    if(id<0)
        return id;

    if(!tn.IsEmpty())
        texture_by_filename[auto_mipmaps ? 1 : 0].Add(tn,tex);

    return id;
}

void TextureManager::Release(::hgl::render::vulkan::Texture *tex)
{
    if(!tex)
        return;

    if(!texture_set.Contains(tex))
        return;

    if(::hgl::render::vulkan::Texture2DArray *array = dynamic_cast<::hgl::render::vulkan::Texture2DArray *>(tex))
        ReleaseProgramTextureArray(array);

    texture_set.Delete(tex);
    texture_by_id.RemoveByValue(tex);          ///<从ID映射删除
    for (auto &cache : texture_by_filename)
        cache.RemoveByValue(tex);
    for (auto &cache : texture_cube_by_filename)
        cache.RemoveByValue(tex);
}

void TextureManager::Destory(::hgl::render::vulkan::Texture *tex)
{
    if(!tex)
        return;

    // 阈值只算一次：bindless 槽与纹理本体是同一所有权切片，必须共用同一个凭据。
    const uint64_t ready_epoch=::hgl::render::vulkan::TextureRetireEpochFromSubmit(GetRetireSubmitSerial());

    if(auto *gc=GetGraphicsContext())
    {
        if(auto *bindless=gc->GetBindlessTextureManager())
            bindless->UnregisterTexture(tex->GetUniqueID(),ready_epoch);
    }

    PendingTextureDelete pending;
    pending.texture=tex;
    pending.ready_epoch=ready_epoch;
    pending_texture_deletes_.Add(pending);

    // rh7-production-retire-wiring：本体卸载的同时把**壳体**交进凭据退休请求簿。
    // 此前壳体唯一出口是 ReleaseAll()（整体关闭语义），运行期表只增不减。
    // 反查不到句柄（本体不由资产持有）/ 未挂簿 ⇒ 不做任何事，与接线前一致。
    if(credential_retire_book)
    {
        const TextureHandle asset_handle=texture_asset_table.FindHandleByTexture(tex);

        if(asset_handle.IsValid())
            credential_retire_book->ParkTextureAsset(asset_handle);
    }

    Release(tex);    ///<从文件名映射删除
}

bool TextureManager::DestroyOwnedTexture(::hgl::render::vulkan::Texture *tex)
{
    // 只受理本管理器在册的纹理：外部自建/已注销的指针一律拒绝，交给调用方按
    // 原行为处理，避免这里对着野指针做退休。
    if(!tex||!texture_set.Contains(tex))
        return(false);

    Destory(tex);
    return(true);
}

bool TextureManager::DestroyOwnedTextureOnShutdown(::hgl::render::vulkan::Texture *tex)
{
    if(!tex||!texture_set.Contains(tex))
        return(false);

    // T-3：关闭期唯一合法依据是「设备静默已证明」。没有该事实就不得物理销毁
    // —— 那等于用「关闭流程走到这里了」冒充完成证明。拒绝并记账（可见的泄漏），
    // 绝不放行一次可能仍在飞的删除。
    ::hgl::render::vulkan::Device *device=GetDevice();

    if(!device||!device->IsQuiesceProven())
    {
        ++shutdown_texture_refusals_;

        MLogErrorF(SceneModule,"[TextureManager] 关闭期销毁纹理被拒：设备静默未证明（tex={:p}，累计拒绝={}）",
                  static_cast<void *>(tex),
                  static_cast<uint32>(shutdown_texture_refusals_));
        return(false);
    }

    // 关闭期不需要（也不允许）读取提交凭据：时钟借用已经随世界渲染目标失效。
    // ready_epoch=0 只表示「本记录不声称任何提交已完成」，物理删除由 `Release()`
    // 在队列静默后统一执行。
    PendingTextureDelete pending;
    pending.texture=tex;
    pending.ready_epoch=0;
    pending_texture_deletes_.Add(pending);

    Release(tex);
    return(true);
}

bool TextureManager::DiscardUnpublishedTexture(::hgl::render::vulkan::Texture *tex)
{
    if(!tex||!texture_set.Contains(tex))
        return(false);

    // 已登记 filename 缓存 ⇒ 已对业务层发布：必须走句柄退休，不能在这里砸掉。
    OSString cached_name;

    for(auto &cache:texture_by_filename)
        if(cache.GetByValue(tex,cached_name))
            return(false);

    for(auto &cache:texture_cube_by_filename)
        if(cache.GetByValue(tex,cached_name))
            return(false);

    // 有壳体征召 ⇒ 已交给资产（份额/退休簿都在管）：同样只能走退休。
    if(texture_asset_table.FindHandleByTexture(tex).IsValid())
        return(false);

    Destory(tex);
    return(true);
}

::hgl::render::vulkan::Texture *TextureManager::FindTextureByFilename(const OSString &filename,bool auto_mipmaps)const
{
    if(filename.IsEmpty())
        return(nullptr);

    ::hgl::render::vulkan::Texture *tex=nullptr;

    if(!texture_by_filename[auto_mipmaps ? 1 : 0].Get(filename,tex))
        return(nullptr);

    return tex;
}

bool TextureManager::RegisterTextureFilename(const OSString &filename,::hgl::render::vulkan::Texture *texture,bool auto_mipmaps)
{
    if(filename.IsEmpty()||!texture)
        return(false);

    if(!dynamic_cast<::hgl::render::vulkan::Texture2D *>(texture))
    {
        MLogErrorF(SceneModule,"[TextureManager] Cannot register a non-2D texture in the 2D filename cache");
        return(false);
    }

    // 只登记本管理器名下的纹理：否则 Release(tex) 的 RemoveByValue 清不掉这条映射，
    // 会留下指向已销毁纹理的悬垂条目。
    if(!texture_set.Contains(texture))
        return(false);

    ::hgl::render::vulkan::Texture *existing=nullptr;

    auto &cache=texture_by_filename[auto_mipmaps ? 1 : 0];
    if(cache.Get(filename,existing))
        return(existing==texture);

    cache.Add(filename,texture);

    return(true);
}

::hgl::render::vulkan::Texture *TextureManager::FindCubeTextureByFilename(const OSString &filename,bool auto_mipmaps)const
{
    if(filename.IsEmpty())
        return(nullptr);

    ::hgl::render::vulkan::Texture *tex=nullptr;
    if(!texture_cube_by_filename[auto_mipmaps ? 1 : 0].Get(filename,tex))
        return(nullptr);
    return tex;
}

bool TextureManager::RegisterCubeTextureFilename(const OSString &filename,::hgl::render::vulkan::Texture *texture,bool auto_mipmaps)
{
    if(filename.IsEmpty()||!texture)
        return(false);

    if(!dynamic_cast<::hgl::render::vulkan::TextureCube *>(texture))
    {
        MLogErrorF(SceneModule,"[TextureManager] Cannot register a non-cube texture in the cube filename cache");
        return(false);
    }

    if(!texture_set.Contains(texture))
        return(false);

    ::hgl::render::vulkan::Texture *existing=nullptr;
    auto &cache=texture_cube_by_filename[auto_mipmaps ? 1 : 0];
    if(cache.Get(filename,existing))
        return(existing==texture);

    cache.Add(filename,texture);
    return(true);
}

::hgl::render::vulkan::Texture2D *CreateTexture2DFromFile(TextureManager *tm,const OSString &filename,bool auto_mipmaps);
uint64_t CreateTexture2DFromFileAsync(TextureManager *tm,
                                     const OSString &filename,
                                     bool auto_mipmaps,
                                     UploadPriority priority,
                                     uint32_t bindless_handle,
                                     void (*callback)(GpuUploadTask *, void *),
                                     void *user_data);

::hgl::render::vulkan::Texture2D *TextureManager::LoadTexture2D(const OSString &filename,bool auto_mipmaps)
{
    // 无扩展名写法先探测补全（`x` → `x.Tex2D` 等），补全后的名字同时作缓存键，
    // 让 `tex2d:x`、`file:x`、`x.Tex2D` 收敛到同一张纹理。
    const OSString probed=ProbeTextureURI(filename);

    ::hgl::render::vulkan::Texture *cached=nullptr;
    if(texture_by_filename[auto_mipmaps ? 1 : 0].Get(probed,cached))
        return static_cast<::hgl::render::vulkan::Texture2D *>(cached);

    ::hgl::render::vulkan::Texture2D *tex=CreateTexture2DFromFile(this,probed,auto_mipmaps);

    if(tex)
    {
        Add(tex,probed,auto_mipmaps);

    //#ifdef _DEBUG
    //    DebugUtils *du=device->GetDebugUtils();

    //    if(du)
    //    {
    //        const U8String name=U8_TEXT("Tex2D:")+ToUTF8String(filename);
    //
    //        du->SetImage(tex->GetImage(),(char *)(name.c_str()));
    //    }
    //#endif//_DEBUG
    }

    return tex;
}

uint64_t TextureManager::LoadTexture2DAsync(const OSString &filename,
                                            bool auto_mipmaps,
                                            UploadPriority priority,
                                            uint32_t bindless_handle,
                                            void (*callback)(GpuUploadTask *, void *),
                                            void *user_data)
{
    // R2-C：异步上传同样算新建（返回 0 = 未投递，与既有失败约定一致）。
    if(!AdmissionsAllowed("TextureManager::LoadTexture2DAsync"))
        return 0;

    return CreateTexture2DFromFileAsync(this, ProbeTextureURI(filename), auto_mipmaps, priority, bindless_handle, callback, user_data);
}

::hgl::render::vulkan::Texture2DArray *TextureManager::CreateTexture2DArray(const AnsiString &name,const uint32_t width,const uint32_t height,const uint32_t layer,const VkFormat &fmt,const uint32_t mip_levels)
{
    ::hgl::render::vulkan::Texture2DArray *ta=CreateTexture2DArray(width,height,layer,fmt,mip_levels);

    if(ta)
        Add(ta);
    else
        return nullptr;

    MLogInfoF(SceneModule,"[Texture2DArray] create name={} {}x{} layers={} fmt={} mip_levels={}",
             name.c_str(),
             width,height,layer,
             ::hgl::render::vulkan::GetVulkanFormatName(fmt)?::hgl::render::vulkan::GetVulkanFormatName(fmt):"unknown",
             ta->GetMipLevel());

    //#ifdef _DEBUG
    //    DebugUtils *du=device->GetDebugUtils();
    //
    //    if(du)
    //    {
    //        du->SetImage(ta->GetImage(),"Tex2DArrayImage:"+name);
    //        du->SetImageView(ta->GetVulkanImageView(),"Tex2DArrayImageView:"+name);
    //        du->SetDeviceMemory(ta->GetDeviceMemory(),"Tex2DArrayMemory:"+name);
    //    }
    //#endif//_DEBUG

    return ta;
}

bool LoadTexture2DLayerFromFile(TextureManager *tm,::hgl::render::vulkan::Texture2DArray *t2d,const uint32_t layer,const OSString &filename,const TextureArrayMipPolicy policy);

bool TextureManager::LoadTexture2DArray(::hgl::render::vulkan::Texture2DArray *ta,const uint32_t layer,const OSString &filename)
{
    if(!ta)return(false);

    if(!LoadTexture2DLayerFromFile(this,ta,layer,filename,TextureArrayMipPolicy::Source))
        return(false);

    return(true);
}

    namespace
    {
        /**
         * 层 URI 允许写成 `file:<path>`，也允许直接写裸路径；真正打开文件前统一取解析后的
         * `path`。（`rt:` 与嵌套数组在规约解析阶段就已经被拒绝了，这里不会再出现。）
         */
        OSString ResolveTextureArrayLayerFilename(const OSString &uri)
        {
            const TextureURI parsed=TextureURI::Parse(uri);

            if(parsed.IsValid()&&!parsed.path.IsEmpty())
            {
                if(parsed.IsPackURI())
                {
                    OSString physical;
                    if(ResolveAssetPhysicalPath(parsed.path,hgl::asset::AssetType::Texture,physical))
                        return physical;
                }
                return parsed.path;
            }

            return uri;
        }
    }//namespace

    ::hgl::render::vulkan::Texture2DArray *TextureManager::BuildTextureArray(const TextureArraySpec &spec)
{
    const int layer_count=spec.layers.GetCount();

    if(layer_count<=0)
    {
        MLogErrorF(SceneModule,"[TextureManager] BuildTextureArray 规约为空：{}",spec.name.c_str());
        return(nullptr);
    }

    TextureArrayLayout layout;
    AnsiString layout_error;

    if(!MakeTextureArrayLayout(spec,layout,&layout_error))
    {
        MLogErrorF(SceneModule,"[TextureManager] BuildTextureArray 契约非法：{} ({})",
                  spec.name.c_str(),layout_error.c_str());
        return(nullptr);
    }

    ::hgl::render::vulkan::Texture2DArray *array=CreateTexture2DArray(spec.name,
                                               layout.width,layout.height,
                                               static_cast<uint32_t>(layer_count),
                                               layout.format,layout.mipmaps);

    if(!array)
    {
        MLogErrorF(SceneModule,"[TextureManager] BuildTextureArray 建数组失败：{} {}x{} layers={}",
                  spec.name.c_str(),layout.width,layout.height,layer_count);
        return(nullptr);
    }

    for(int i=0;i<layer_count;i++)
    {
        if(LoadTexture2DLayerFromFile(this,array,static_cast<uint32_t>(i),
                                      ResolveTextureArrayLayerFilename(spec.layers[i]->uri),
                                      layout.policy))
            continue;

        // 层失败没有「部分可用」的说法：尺寸/格式已经定死，缺层的数组采样结果不可信。
        MLogErrorF(SceneModule,"[TextureManager] BuildTextureArray 第 {}/{} 层加载失败：{} ({})",
                  i,layer_count,spec.name.c_str(),spec.layers[i]->uri.c_str());
        if(!DiscardUnpublishedTexture(array))
            MLogErrorF(SceneModule,"[TextureManager] 卸载未发布的失败数组失败：{}",spec.name.c_str());
        return(nullptr);
    }

    MLogInfoF(SceneModule,"[TextureManager] 纹理数组装配完成：{} {}x{} layers={} mip_levels={}",
             spec.name.c_str(),layout.width,layout.height,layer_count,array->GetMipLevel());

    return(array);
}

::hgl::render::vulkan::TextureCube *CreateTextureCubeFromFile(TextureManager *tm,const OSString &filename,bool auto_mipmaps);

::hgl::render::vulkan::TextureCube *TextureManager::LoadTextureCube(const OSString &filename,bool auto_mipmaps)
{
    // 裸路径无扩展名时按立方体候选探测（`.TexCube` 优先）；带 `cubefile:/texcube:`
    // 前缀的由 scheme 定形态。
    const OSString probed=ProbeTextureURI(filename,TextureURIKind::CubeFile);

    ::hgl::render::vulkan::Texture *cached=nullptr;
    if(texture_cube_by_filename[auto_mipmaps ? 1 : 0].Get(probed,cached))
        return static_cast<::hgl::render::vulkan::TextureCube *>(cached);

    ::hgl::render::vulkan::TextureCube *tex=CreateTextureCubeFromFile(this,probed,auto_mipmaps);

    if(tex)
    {
        Add(tex);
        texture_cube_by_filename[auto_mipmaps ? 1 : 0].Add(probed,tex);
    }

    return tex;
}

::hgl::render::vulkan::Texture2D *TextureManager::CreateStreamingTexture2D(const U8String &name,uint32 width,uint32 height,
                                                           VkFormat format,uint32 mip_count)
{
    if(!width||!height||!mip_count||!AdmissionsAllowed("TextureManager::CreateStreamingTexture2D"))
        return nullptr;
    ::hgl::render::vulkan::TextureCreateInfo *tci=new ::hgl::render::vulkan::TextureCreateInfo(format,name);
    tci->extent={width,height,1};
    tci->target_mipmaps=mip_count;
    tci->origin_mipmaps=mip_count;
    tci->tiling=::hgl::render::vulkan::ImageTiling::Optimal;
    tci->image_layout=VK_IMAGE_LAYOUT_UNDEFINED;
    tci->usage=::hgl::render::vulkan::ImageUsageFlagBits::eTransferDst|::hgl::render::vulkan::ImageUsageFlagBits::eSampled;
    return CreateTexture2D(tci);
}

::hgl::render::vulkan::TextureCube *TextureManager::CreateStreamingTextureCube(const U8String &name,uint32 width,uint32 height,
                                                             VkFormat format,uint32 mip_count)
{
    if(!width||!height||!mip_count||!AdmissionsAllowed("TextureManager::CreateStreamingTextureCube"))
        return nullptr;
    ::hgl::render::vulkan::TextureCreateInfo *tci=new ::hgl::render::vulkan::TextureCreateInfo(format,name);
    tci->extent={width,height,1};
    tci->target_mipmaps=mip_count;
    tci->origin_mipmaps=mip_count;
    tci->tiling=::hgl::render::vulkan::ImageTiling::Optimal;
    tci->image_layout=VK_IMAGE_LAYOUT_UNDEFINED;
    tci->usage=::hgl::render::vulkan::ImageUsageFlagBits::eTransferDst|::hgl::render::vulkan::ImageUsageFlagBits::eSampled;
    if(!AdmissionsAllowed("TextureManager::CreateStreamingTextureCube"))
    { delete tci; return nullptr; }
    ::hgl::render::vulkan::ImageCubeCreateInfo ici(tci->usage,tci->tiling,tci->format,tci->extent,tci->target_mipmaps);
    tci->image=CreateImage(&ici);
    if(!tci->image){delete tci;return nullptr;}
    tci->memory=GetDevice()->CreateMemory(tci->image,::hgl::render::vulkan::MemoryPropertyFlagBits::eDeviceLocal,::hgl::render::vulkan::ObjectNameBuilder("StreamingCube"));
    tci->image_view=::hgl::render::vulkan::CreateImageViewCube(GetVkDevice(),tci->format,tci->extent,tci->target_mipmaps,tci->aspect,tci->image);
    ::hgl::render::vulkan::TextureCube *tex=CreateTextureCube(new ::hgl::render::vulkan::TextureData(tci));
    if(!tex){Clear(tci);return nullptr;}
    return tex;
}

TextureMipStreamer *TextureManager::GetMipStreamer()
{
    if(!mip_streamer)
        mip_streamer=new TextureMipStreamer(this);
    return mip_streamer;
}

void TextureManager::ShutdownMipStreamer(LoadedFileManager *load_manager)
{
    if(mip_streamer)
        mip_streamer->Shutdown(load_manager);
}

uint64 TextureManager::UploadTextureMipRange(::hgl::render::vulkan::Texture *texture,const void *pixels,uint64 bytes,
                                             uint32 base_mip,uint32 mip_count,UploadPriority priority,
                                             void (*callback)(GpuUploadTask *,void *),void *user_data,
                                             uint32 source_width,uint32 source_height,
                                             uint32 source_first_level_bytes,uint32 layer_base,uint32 layer_count,
                                             uint32 upload_offset_y,uint32 upload_width,uint32 upload_height)
{
    if(!texture||!pixels||!bytes||!upload_queue||!AdmissionsAllowed("TextureManager::UploadTextureMipRange"))
        return 0;
    if(base_mip+mip_count>texture->GetMipLevel())
        return 0;
    ::hgl::render::vulkan::Buffer *staging=CreateTransferSourceBuffer(static_cast<VkDeviceSize>(bytes));
    if(!staging)
        return 0;
    void *dst=staging->Map();
    if(!dst)
    {
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
        return 0;
    }
    memcpy(dst,pixels,(size_t)bytes);
    staging->Unmap();
    ::hgl::render::vulkan::TextureCreateInfo *tci=new ::hgl::render::vulkan::TextureCreateInfo(texture->GetFormat(),hgl::U8String((const u8char*)u8"MipRange"));
    tci->buffer=staging;
    tci->total_bytes=bytes;
    tci->data_offset=0;
    tci->extent={source_width?source_width:texture->GetExtent()->width,
                  source_height?source_height:texture->GetExtent()->height,1};
    tci->target_mipmaps=texture->GetMipLevel();
    tci->origin_mipmaps=texture->GetMipLevel();
    tci->mipmap_zero_total_bytes=source_first_level_bytes;
    GpuUploadTask *task=new GpuUploadTask();
    task->priority=priority;
    task->backend=UploadBackendType::GpuGraphicsDma;
    task->target_texture=texture;
    task->owns_target_texture=false;
    task->tci=tci;
    task->target_base_mip=base_mip;
    task->target_mip_count=mip_count;
    task->source_extent={tci->extent.width,tci->extent.height};
    task->source_level_bytes=source_first_level_bytes;
    task->require_submission_proof=true;
    task->target_base_layer=layer_base;
    task->target_layer_count=layer_count;
    task->upload_offset_y=upload_offset_y;
    task->upload_region={upload_width,upload_height};
    task->staging_bytes=bytes;
    task->on_complete=callback;
    task->user_data=user_data;
    task->staging_reclaimed_by_caller_on_reject=false;
    // Enqueue consumes the non-null task even when it rejects it (returns 0).
    // The queue owns its staging/tci cleanup on that path; never delete it here again.
    return upload_queue->Enqueue(task);
}

uint64_t TextureManager::CreateTexture2DAsync(::hgl::render::vulkan::TextureCreateInfo *tci,
                                             UploadPriority priority,
                                             uint32_t bindless_handle,
                                             void (*callback)(GpuUploadTask *, void *),
                                             void *user_data,
                                             bool staging_reclaimed_by_caller)
{
    if (!tci)
        return 0;

    // R2-C：准入已关 ⇒ 不投递上传任务（`tci` 归本函数所有，与既有失败分支同约定）。
    if (!AdmissionsAllowed("TextureManager::CreateTexture2DAsync"))
    {
        Clear(tci);
        return 0;
    }

    if (!upload_queue)
    {
        Clear(tci);
        return 0;
    }

    if (tci->extent.width * tci->extent.height <= 0)
    {
        Clear(tci);
        return 0;
    }

    if (tci->target_mipmaps == 0)
        tci->target_mipmaps = (tci->origin_mipmaps > 1 ? tci->origin_mipmaps : 1);

    if (!tci->image)
    {
        ::hgl::render::vulkan::Image2DCreateInfo ici(tci->usage, tci->tiling, tci->format, tci->extent, tci->target_mipmaps);

        uint32_t queue_families[2] = {
            GetDevice()->GetGraphicsFamilyIndex(),
            GetDevice()->GetTransferFamilyIndex()
        };
        if (queue_families[0] != queue_families[1] && queue_families[1] != VK_QUEUE_FAMILY_IGNORED)
        {
            ici.sharingMode = VK_SHARING_MODE_CONCURRENT;
            ici.queueFamilyIndexCount = 2;
            ici.pQueueFamilyIndices = queue_families;
        }

        tci->image = CreateImage(&ici);
        if (!tci->image)
        {
            Clear(tci);
            return 0;
        }

        tci->memory = GetDevice()->CreateMemory(tci->image, ::hgl::render::vulkan::MemoryPropertyFlagBits::eDeviceLocal,
            ::hgl::render::vulkan::ObjectNameBuilder(tci->name.IsEmpty() ? "AsyncTexture2DMemory" : (const char *)tci->name.c_str()));
    }

    if (!tci->image_view)
        tci->image_view = ::hgl::render::vulkan::CreateImageView2D(GetVkDevice(), tci->format, tci->extent, tci->target_mipmaps, tci->aspect, tci->image);

    ::hgl::render::vulkan::Texture2D *tex = CreateTexture2D(new ::hgl::render::vulkan::TextureData(tci));
    if (!tex)
    {
        Clear(tci);
        return 0;
    }

    GpuUploadTask *task = new GpuUploadTask();
    task->priority = priority;
    task->target_texture = tex;
    task->tci = tci;
    task->bindless_handle = bindless_handle;
    task->auto_mipmaps = (tci->target_mipmaps > 1 && tci->origin_mipmaps <= 1);
    task->staging_bytes = tci->total_bytes > 0 ? tci->total_bytes : (tci->buffer ? tci->buffer->GetSize() : 0);
    task->on_complete = callback;
    task->user_data = user_data;
    task->staging_reclaimed_by_caller_on_reject = staging_reclaimed_by_caller;

    return upload_queue->Enqueue(task);
}

uint64_t TextureManager::CreateTextureCubeAsync(::hgl::render::vulkan::TextureCreateInfo *tci,
                                                UploadPriority priority,
                                                uint32_t bindless_handle,
                                                void (*callback)(GpuUploadTask *, void *),
                                                void *user_data,
                                                bool staging_reclaimed_by_caller)
{
    if (!tci)
        return 0;

    if (!AdmissionsAllowed("TextureManager::CreateTextureCubeAsync"))
    {
        Clear(tci);
        return 0;
    }

    if (!upload_queue)
    {
        Clear(tci);
        return 0;
    }

    if (tci->extent.width == 0 || tci->extent.height == 0)
    {
        Clear(tci);
        return 0;
    }

    if (tci->target_mipmaps == 0)
        tci->target_mipmaps = (tci->origin_mipmaps > 1 ? tci->origin_mipmaps : 1);

    if (!tci->image)
    {
        ::hgl::render::vulkan::ImageCubeCreateInfo ici(tci->usage, tci->tiling, tci->format, tci->extent, tci->target_mipmaps);
        tci->image = CreateImage(&ici);
        if (!tci->image)
        {
            Clear(tci);
            return 0;
        }

        tci->memory = GetDevice()->CreateMemory(tci->image, ::hgl::render::vulkan::MemoryPropertyFlagBits::eDeviceLocal,
            ::hgl::render::vulkan::ObjectNameBuilder(tci->name.IsEmpty() ? "AsyncTextureCubeMemory" : (const char *)tci->name.c_str()));
    }

    if (!tci->image_view)
        tci->image_view = ::hgl::render::vulkan::CreateImageViewCube(GetVkDevice(), tci->format, tci->extent, tci->target_mipmaps, tci->aspect, tci->image);

    ::hgl::render::vulkan::TextureCube *tex = CreateTextureCube(new ::hgl::render::vulkan::TextureData(tci));
    if (!tex)
    {
        Clear(tci);
        return 0;
    }

    GpuUploadTask *task = new GpuUploadTask();
    task->priority = priority;
    task->target_texture = tex;
    task->tci = tci;
    task->bindless_handle = bindless_handle;
    task->target_base_layer = 0;
    task->target_layer_count = 6;
    task->cube_mip_major = true;
    task->auto_mipmaps = (tci->target_mipmaps > 1 && tci->origin_mipmaps <= 1);
    task->staging_bytes = tci->total_bytes > 0 ? tci->total_bytes : (tci->buffer ? tci->buffer->GetSize() : 0);
    task->on_complete = callback;
    task->user_data = user_data;
    task->staging_reclaimed_by_caller_on_reject = staging_reclaimed_by_caller;

    return upload_queue->Enqueue(task);
}

uint64_t TextureManager::CreateTexture2DArrayLayerAsync(::hgl::render::vulkan::Texture2DArray *array,
                                                        uint32_t layer,
                                                        ::hgl::render::vulkan::TextureCreateInfo *tci,
                                                        UploadPriority priority,
                                                        void (*callback)(GpuUploadTask *, void *),
                                                        void *user_data,
                                                        bool staging_reclaimed_by_caller)
{
    if (!array || !tci || layer >= array->GetLayer())
        return 0;

    if (!AdmissionsAllowed("TextureManager::CreateTexture2DArrayLayerAsync"))
    {
        Clear(tci);
        return 0;
    }

    if (!upload_queue)
    {
        Clear(tci);
        return 0;
    }

    if (tci->extent.width == 0 || tci->extent.height == 0)
    {
        Clear(tci);
        return 0;
    }

    if (tci->target_mipmaps == 0)
        tci->target_mipmaps = array->GetMipLevel();

    GpuUploadTask *task = new GpuUploadTask();
    task->priority = priority;
    task->target_texture = array;
    task->owns_target_texture = false;
    task->require_submission_proof = true;
    task->tci = tci;
    task->target_base_layer = layer;
    task->target_layer_count = 1;
    task->cube_mip_major = false;
    task->auto_mipmaps = (tci->target_mipmaps > 1 && tci->origin_mipmaps <= 1);
    task->staging_bytes = tci->total_bytes > 0 ? tci->total_bytes : (tci->buffer ? tci->buffer->GetSize() : 0);
    task->on_complete = callback;
    task->user_data = user_data;
    task->staging_reclaimed_by_caller_on_reject = staging_reclaimed_by_caller;

    return upload_queue->Enqueue(task);
}

bool TextureManager::CancelUpload(uint64_t task_id)
{
    return upload_queue ? upload_queue->CancelUpload(task_id) : false;
}

UploadTaskState TextureManager::GetUploadState(uint64_t task_id)
{
    return upload_queue ? upload_queue->GetTaskState(task_id) : UploadTaskState::Cancelled;
}

void TextureManager::WaitUpload(uint64_t task_id)
{
    if (upload_queue)
        upload_queue->WaitTask(task_id);
}

uint64_t TextureManager::GetRetireSubmitSerial()const
{
    return retire_clock_queue?retire_clock_queue->GetSubmitCount():0ull;
}

uint64_t TextureManager::GetProvenCompletedEpoch()const
{
    // 未绑定时返回 0：调用方据此退回「一个都不收」，而不是把 0 当成一个真实水位
    //（0 会让所有有限阈值都显得「已完成」）。纹理仍由 Release() 在关闭静默点统一清。
    return retire_clock_queue?retire_clock_queue->GetProvenCompletedSerial():0ull;
}

void TextureManager::UpdateUploadQueue(::hgl::render::vulkan::BindlessTextureManager *bindless_mgr)
{
    PollTextureCandidateUploads();

    const uint64_t proven_epoch=GetProvenCompletedEpoch();

    if(bindless_mgr)
    {
        bindless_mgr->ReclaimRetiredDescriptorBuffers(proven_epoch);
        bindless_mgr->ReclaimRetiredSlots(proven_epoch);
    }

    // c24c-texture-shares：份额注册表的每次泵动都要收割「异线程析构写进交接邮箱」
    // 的责任，并清掉身份已死的待交接记录 —— 否则长时间运行后份额容量会被历史条目
    // 耗尽（与 Buffer 域同口径）。
    if(texture_holders)
    {
        texture_holders->DrainOrphans();
        texture_holders->ReapStalePendingReturns();
    }

    ValueArray<PendingTextureDelete> remain;
    for(int i=0;i<pending_texture_deletes_.GetCount();++i)
    {
        PendingTextureDelete pending=pending_texture_deletes_[i];
        if(::hgl::render::vulkan::TextureRetireEpochProven(pending.ready_epoch,proven_epoch))
        {
            // c21-images：视图借用未清零 ⇒ 图像本体不得销毁（借用方仍可能解引用
            // 该视图，而视图共享这块 VkImage）。留在待删表里下一帧重试。
            if(pending.texture && BorrowedViewCountOf(pending.texture)!=0)
            {
                remain.Add(pending);
                continue;
            }

            if(pending.texture)
                { ReleaseTextureIdentity(pending.texture); delete pending.texture; }
        }
        else
        {
            remain.Add(pending);
        }
    }
    pending_texture_deletes_=remain;

    if (!upload_queue)
        return;

    upload_queue->Update();

    ValueArray<GpuUploadTask *> completed;
    upload_queue->ExtractCompletedTasks(completed);

    for (int i = 0; i < completed.GetCount(); ++i)
    {
        GpuUploadTask *task = completed[i];
        if (task->state == UploadTaskState::Completed)
        {
            if (bindless_mgr && task->bindless_handle > 0 && task->target_texture)
            {
                // 槽位已因占位纹理销毁而退休/回收 ⇒ 回写被拒绝：目标纹理按
                // Discarded 同宽限路径销毁，绝不静默丢弃（否则纹理常驻却永不注册）。
                if (!bindless_mgr->UpdateTextureHandle(task->bindless_handle, task->target_texture))
                {
                    MLogWarningF(SceneModule,"TextureManager: 上传完成但 bindless 句柄 {} 已失效，目标纹理改走销毁宽限",
                                task->bindless_handle);
                    Destory(task->target_texture);
                    task->target_texture = nullptr;
                }
            }
        }
        else if (task->state == UploadTaskState::Discarded)
        {
            // 只有拥有新建目标的独占任务可在这里走宽限销毁。借用共享数组/
            // 流式目标的 Discarded 由数组/流式协调器在所有引用结清后处理，
            // 单个任务的取消不能砸掉其他层或仍在采样中的图像。
            if (task->target_texture && task->owns_target_texture)
                Destory(task->target_texture);
            task->target_texture = nullptr;
        }
        delete task;
    }
}

// ── TextureAsset：材质侧统一纹理句柄 ──────────────────────────────────────────

TextureHandle TextureManager::CreateMipStreamingTextureAsset(const OSString &filename,const TextureMipPolicy &policy)
{
    return texture_asset_table.CreateMipStreamingFromFilename(filename,policy);
}

TextureHandle TextureManager::CreateTextureAsset(const OSString &filename,bool auto_mipmaps)
{
    return texture_asset_table.CreateFromFilename(filename,auto_mipmaps);
}

TextureHandle TextureManager::GetOrCreateTextureArrayAsset(const TextureURI &uri)
{
    return texture_asset_table.GetOrCreateTextureArray(uri);
}

TextureHandle TextureManager::FindRenderTargetAsset(const OSString &target,const OSString &attachment)const
{
    return texture_asset_table.FindRenderTarget(target,attachment);
}

TextureHandle TextureManager::GetOrCreateRenderTargetAsset(const OSString &target,const OSString &attachment)
{
    return texture_asset_table.GetOrCreateRenderTarget(target,attachment);
}

int TextureManager::BindRenderTargetTextures(const OSString &target,::hgl::render::vulkan::Texture *texture,const OSString &attachment)
{
    const int count = texture_asset_table.BindRenderTarget(target,texture,attachment);

    if(count>0)
        ++render_target_binding_revision;

    return count;
}

void TextureManager::UnbindRenderTargetTextures(const OSString &target)
{
    if(target.IsEmpty())
        return;

    texture_asset_table.UnbindRenderTarget(target);
    ++render_target_binding_revision;
}

int TextureManager::MarkRenderTargetContentReady(const OSString &target)
{
    return texture_asset_table.MarkRenderTargetContentReady(target);
}

TextureHandle TextureManager::WrapTextureAsset(::hgl::render::vulkan::Texture *texture)
{
    return texture_asset_table.WrapTexture(texture);
}

TextureHandle TextureManager::GetTextureHandle(const TextureAsset *asset) const
{
    return texture_asset_table.HandleOf(asset);
}

TextureAsset *TextureManager::ResolveTextureAsset(const TextureHandle handle) const
{
    return texture_asset_table.ResolveAsset(handle);
}

TextureHandle TextureManager::FindTextureAssetHandleByResourceId(const U8String &resource_id) const
{
    return texture_asset_table.FindHandleByResourceId(resource_id);
}

TextureHandle TextureManager::FindTextureAssetHandleByResourceId(const char *resource_id_utf8) const
{
    if (!resource_id_utf8 || !resource_id_utf8[0])
        return TextureHandle();

    return FindTextureAssetHandleByResourceId(ToU8String(AnsiString(resource_id_utf8)));
}

TextureAsset *TextureManager::ResolveTextureAssetByResourceId(const U8String &resource_id) const
{
    return ResolveTextureAsset(FindTextureAssetHandleByResourceId(resource_id));
}

TextureAsset *TextureManager::ResolveTextureAssetByResourceId(const char *resource_id_utf8) const
{
    return ResolveTextureAsset(FindTextureAssetHandleByResourceId(resource_id_utf8));
}

GenerationalSlotMap<TextureAssetTag, TextureAsset>::Stats
    TextureManager::GetTextureHandleStats() const
{
    return texture_asset_table.GetHandleStats();
}

bool TextureManager::MarkTextureAssetAsyncRequested(const TextureHandle handle,
                                                   const uint64_t request_id)
{
    return texture_asset_table.MarkAsyncRequested(handle, request_id);
}

bool TextureManager::ClearTextureAssetAsyncRequest(const TextureHandle handle)
{
    return texture_asset_table.ClearAsyncRequest(handle);
}

TextureHandle TextureManager::FindTextureAssetByRequest(const uint64_t request_id) const
{
    return texture_asset_table.FindHandleByRequest(request_id);
}

int TextureManager::GetTextureAssetAsyncRequestCount() const
{
    return texture_asset_table.GetAsyncRequestCount();
}

bool TextureManager::RegisterTextureUploadTask(const uint64_t task_id, const TextureHandle handle)
{
    return texture_asset_table.RegisterUploadTask(task_id, handle);
}

TextureHandle TextureManager::TakeTextureUploadHandle(const uint64_t task_id)
{
    return texture_asset_table.TakeUploadHandle(task_id);
}

uint32 TextureManager::CountPendingUploadsForTexture(const ::hgl::render::vulkan::Texture *texture) const
{
    return upload_queue ? upload_queue->CountUnfinishedTextureUploads(texture) : 0;
}

bool TextureManager::RetireTextureAsset(const TextureHandle handle, const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                        const char *reason)
{
    return texture_asset_table.RetireTextureAsset(handle, token, reason);
}

bool TextureManager::RetireTextureAssetOnQuiesce(const TextureHandle handle, const bool quiesce_proven,
                                                 const char *reason)
{
    return texture_asset_table.RetireTextureAssetOnQuiesce(handle, quiesce_proven, reason);
}

int TextureManager::PumpTextureRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle)
{
    return texture_asset_table.PumpTextureRetirement(oracle);
}

uint32 TextureManager::PendingTextureRetirementCount() const
{
    return texture_asset_table.PendingTextureRetirementCount();
}

::hgl::render::vulkan::DeferredRetirementQueue::Stats TextureManager::GetTextureRetirementStats() const
{
    return texture_asset_table.GetTextureRetirementStats();
}

}//namespace hgl::scene
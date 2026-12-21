#include <hgl/scene/module/TextureMipStreamer.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/module/detail/TextureLifecycleAccess.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/scene/assets/TextureArraySpec.h>
#include <hgl/scene/vulkan/assets/TextureArrayLayout.h>
#include <hgl/asset/LoadedFile.h>
#include <hgl/asset/AssetByteSource.h>
#include <hgl/render/vulkan/VKBindlessTextureManager.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <hgl/utf.h>

namespace hgl::scene
{
    struct TextureMipStreamer::Route
    {
        FileLoadId id = 0;
        Op *op = nullptr;
        uint8 kind = 0; // 0=header 1=initial tail 2=refinement mip 3=array spec
        uint64 expected = 0;
        uint32 layer = 0;
        uint64 reserved = 0;
    };

    struct TextureMipStreamer::Op
    {
        hgl::TextureHandle handle;
        TextureMipPolicy policy;
        TextureMipLayout layout;
        TextureMipPlan plan;
        TextureMipStreamPhase phase = TextureMipStreamPhase::HeaderQueued;
        TextureMipError error = TextureMipError::None;
        ::hgl::render::vulkan::Texture *texture = nullptr;
        ::hgl::render::vulkan::Texture2D *texture2d = nullptr;
        ::hgl::render::vulkan::TextureCube *texture_cube = nullptr;
        bool discovered = false;
        bool active = false;
        bool auto_active = false;
        uint32 auto_dimension = 0;
        uint32 desired_dimension = 0;
        float priority = 1.0f;
        uint32 resident_base = 0;
        bool sampleable = false;
        bool payload_ready = false;
        ValueArray<uint8> payload;
        uint64 pending_bytes = 0;
        uint64 reserved_bytes = 0;
        uint64 io_bytes = 0;
        uint64 uploaded_bytes = 0;
        uint64 task_id = 0;
        uint32 upload_base_mip = 0;
        uint32 upload_mip_count = 0;
        uint64 upload_bytes = 0;
        uint32 upload_window_y = 0;
        uint32 upload_window_width = 0;
        uint32 upload_window_height = 0;
        uint32 upload_face = 0;
        bool upload_is_chunk = false;
        uint32 round_target_mip = 0;
        uint32 round_next_y = 0;
        uint32 round_face = 0;
        uint32 round_expected_chunks = 0;
        uint32 round_completed_chunks = 0;
        uint32 round_budget = 0;
        bool round_active = false;
        uint32 reading_target_mip = 0;
        uint32 reading_y = 0;
        uint32 reading_w = 0;
        uint32 reading_h = 0;
        uint32 reading_face = 0;
        bool reading_is_chunk = false;
        bool needs_refresh = false;
        bool lost = false;
        /// 可重试细化失败后保持暂停，直到显式重新请求或自动需求出现一次缺席
        /// 再回来形成新周期；避免自动采样的持续可见把失败变成逐帧重试。
        bool refinement_failed = false;
        bool is_array = false;
        TextureArraySpec *array_spec = nullptr;
        ::hgl::render::vulkan::Texture2DArray *array_texture = nullptr;
        uint32 array_layers = 0;
        uint32 array_layer = 0;
        uint32 array_batch_base = 0;
        uint32 array_batch_count = 0;
        uint32 array_layers_done = 0;
        bool array_header_done = false;
        bool explicit_override = false;
        bool array_chunked = false;
        uint32 array_chunk_next_y = 0;
        uint32 array_chunk_budget = 0;
        uint32 array_chunk_expected = 0;
        uint32 array_chunk_done = 0;
        OSString array_spec_path;
        OSString array_layer_file;
        ~Op() { delete array_spec; }
    };

    TextureMipStreamer::TextureMipStreamer(TextureManager *tm) : manager(tm)
    {
    }

    TextureMipStreamer::~TextureMipStreamer()
    {
        for (int i = 0; i < operations.GetCount(); ++i)
            delete operations[i];
        for (int i = 0; i < routes.GetCount(); ++i)
            delete routes[i];
    }

    TextureMipStreamer::Op *TextureMipStreamer::FindOp(const hgl::TextureHandle &handle) const
    {
        for (int i = 0; i < operations.GetCount(); ++i)
            if (operations[i]->handle == handle)
                return operations[i];
        return nullptr;
    }

    TextureMipStreamer::Op *TextureMipStreamer::FindOpByTask(uint64 task_id) const
    {
        if (!task_id) return nullptr;
        for (int i = 0; i < operations.GetCount(); ++i)
            if (operations[i]->task_id == task_id)
                return operations[i];
        return nullptr;
    }

    TextureMipStreamer::Route *TextureMipStreamer::FindRoute(FileLoadId id) const
    {
        for (int i = 0; i < routes.GetCount(); ++i)
            if (routes[i]->id == id)
                return routes[i];
        return nullptr;
    }

    namespace
    {
        TextureMipError MapIOError(io::AsyncFileLoadError error)
        {
            switch (error)
            {
                case io::AsyncFileLoadError::UnsupportedRange:
                    return TextureMipError::UnsupportedSourceRange;
                case io::AsyncFileLoadError::RangeOutOfBounds:
                    return TextureMipError::RangeOutOfBounds;
                case io::AsyncFileLoadError::BufferTooSmall:
                    return TextureMipError::TruncatedSource;
                default:
                    return TextureMipError::TruncatedSource;
            }
        }

        AnsiString ErrorDetail(const char *prefix, TextureMipError error)
        {
            AnsiString out(prefix);
            out += " (";
            out += GetTextureMipErrorName(error);
            out += ")";
            return out;
        }
    }

    TextureMipStreamer::Op *TextureMipStreamer::EnsureOp(const hgl::TextureHandle &handle)
    {
        Op *op = FindOp(handle);
        if (op) return op;
        TextureAsset *asset = manager ? manager->ResolveTextureAsset(handle) : nullptr;
        if (!asset || !asset->HasMipStreaming()) return nullptr;
        op = new Op;
        op->handle = handle;
        op->policy.max_dimension = asset->GetMipMaxDimension();
        op->policy.initial_mip_limit = asset->GetMipInitialLimit();
        op->desired_dimension = op->policy.max_dimension;
        op->is_array = asset->IsTextureArray();
        operations.Add(op);
        return op;
    }

    void TextureMipStreamer::ReleaseOp(Op *op)
    {
        if (!op) return;
        for (int i = routes.GetCount() - 1; i >= 0; --i)
            if (routes[i]->op == op) { delete routes[i]; routes.Delete(i,1); }
        operations.Remove(op);
        delete op;
    }

    void TextureMipStreamer::FailAsset(Op *op, TextureMipError error, const char *detail)
    {
        if (!op || op->phase == TextureMipStreamPhase::Failed) return;
        op->phase = TextureMipStreamPhase::Failed;
        op->error = error;
        op->active = false;
        ++stats.strict_errors;

        // 取消尚未完成的 IO 并回收其预留；路由先摘再取消，迟到取消回调不再处理。
        LoadedFileManager *loader = manager->GetGraphicsContext()
            ? manager->GetGraphicsContext()->GetLoadedFileManager() : nullptr;
        for (int i = routes.GetCount() - 1; i >= 0; --i)
        {
            Route *route = routes[i];
            if (!route || route->op != op) continue;
            const FileLoadId id = route->id;
            const uint64 reserved = route->reserved;
            delete route;
            routes.Delete(i, 1);
            if (loader) loader->Cancel(id);
            stats.reserved_bytes = stats.reserved_bytes > reserved ? stats.reserved_bytes - reserved : 0;
            op->reserved_bytes = op->reserved_bytes > reserved ? op->reserved_bytes - reserved : 0;
        }
        op->payload.Clear();
        op->payload_ready = false;
        if (op->pending_bytes)
        {
            stats.reserved_bytes = stats.reserved_bytes > op->pending_bytes ? stats.reserved_bytes - op->pending_bytes : 0;
            op->reserved_bytes = op->reserved_bytes > op->pending_bytes ? op->reserved_bytes - op->pending_bytes : 0;
            op->pending_bytes = 0;
        }

        // 已提交的 GPU 任务可能仍引用目标图像：保留失败操作直到它的终态回调，
        // 届时再 DiscardUnpublished 并释放 op；不能清零 task_id 后遗忘回调。
        if (op->task_id && !manager->CancelUpload(op->task_id))
            op->task_id = 0;

        TextureAsset *asset = manager->ResolveTextureAsset(op->handle);
        const U8String path = asset ? ToU8String(asset->GetFilename()) : U8String();
        MLogErrorF(SceneModule, "[TextureMipStreaming] {} source={} detail={}",
                  GetTextureMipErrorName(error),
                  reinterpret_cast<const char *>(path.c_str()),
                  detail ? detail : "");
        if (asset)
        {
            if (op->is_array)
                for (uint32 i = 0; i < op->array_layers; ++i)
                    asset->SetTextureArrayLayerState(i, TextureArrayLayerState::Failed);
            AnsiString reason = ErrorDetail("Mip streaming strict asset error", error);
            asset->FailAsyncLoad(reason.c_str());
        }
    }

    bool TextureMipStreamer::SubmitRangeForFile(Op *op, const OSString &filename, uint64 offset,
                                                uint64 length, uint64 reserved_bytes, uint8 kind, uint32 layer)
    {
        if (!op || !length || !manager || filename.IsEmpty()) return false;
        LoadedFileManager *loader = manager->GetGraphicsContext()
            ? manager->GetGraphicsContext()->GetLoadedFileManager() : nullptr;
        if (!loader) return false;
        OSString physical;
        OSString key = filename;
        io::AsyncFileByteSource *source = nullptr;
        if (ResolveAssetPhysicalPath(filename, physical))
            key = physical;
        else
        {
            const asset::AssetURI uri = asset::AssetURI::Parse(filename);
            if (uri.IsMounted())
            {
                OSString route;
                GetAssetMountRoot(uri.pack_name, route);
                source = new asset::AssetURIByteSource(route, uri);
            }
        }
        const FileLoadId id = loader->SubmitRange(key, offset, length, this,
                                                  op->priority <= 0.5f ? io::AsyncFilePriority::High : io::AsyncFilePriority::Normal,
                                                  source, nullptr, length);
        if (!id) return false;
        Route *route = new Route;
        route->id = id; route->op = op; route->kind = kind; route->layer = layer;
        route->expected = length; route->reserved = reserved_bytes;
        routes.Add(route);
        op->reserved_bytes += reserved_bytes;
        stats.reserved_bytes += reserved_bytes;
        ++stats.io_requests;
        return true;
    }

    bool TextureMipStreamer::SubmitRange(Op *op, uint64 offset, uint64 length, uint64 reserved_bytes, uint8 kind)
    {
        TextureAsset *asset = manager ? manager->ResolveTextureAsset(op ? op->handle : TextureHandle()) : nullptr;
        return asset && SubmitRangeForFile(op, asset->GetFilename(), offset, length, reserved_bytes, kind, 0);
    }

    bool TextureMipStreamer::SubmitWholeForFile(Op *op, const OSString &filename, uint8 kind, uint32 layer)
    {
        if (!op || !manager || filename.IsEmpty()) return false;
        LoadedFileManager *loader = manager->GetGraphicsContext()
            ? manager->GetGraphicsContext()->GetLoadedFileManager() : nullptr;
        if (!loader) return false;
        OSString physical; OSString key = filename; io::AsyncFileByteSource *source = nullptr;
        if (ResolveAssetPhysicalPath(filename, physical)) key = physical;
        else
        {
            const asset::AssetURI uri = asset::AssetURI::Parse(filename);
            if (uri.IsMounted())
            {
                OSString route; GetAssetMountRoot(uri.pack_name, route);
                source = new asset::AssetURIByteSource(route, uri);
            }
        }
        const FileLoadId id = loader->Submit(key, this, io::AsyncFilePriority::Normal, nullptr, source, nullptr, 0);
        if (!id) return false;
        Route *route = new Route;
        route->id = id; route->op = op; route->kind = kind; route->layer = layer; route->reserved = 0;
        routes.Add(route);
        ++stats.io_requests;
        return true;
    }

    bool TextureMipStreamer::ResolveLayerFile(Op *op, uint32 layer, OSString &out)
    {
        if (!op || !op->array_spec || layer >= op->array_layers) return false;
        const TextureArrayLayerSpec *ls = op->array_spec->layers[(int)layer];
        if (!ls) return false;
        out = TextureURI::Parse(ls->uri).path;
        return !out.IsEmpty();
    }

    void TextureMipStreamer::OnArraySpecLoaded(Op *op, const LoadedFile *file)
    {
        TextureAsset *asset = manager->ResolveTextureAsset(op->handle);
        if (!asset || !file || !file->GetData() || file->GetSize() == 0)
        { FailAsset(op, TextureMipError::InvalidHeader, "array spec read failed"); return; }
        const TextureURI uri = TextureURI::Parse(asset->GetTextureArrayURI());
        const bool is_flatbuffer = op->array_spec_path.EndsWithIgnoreCase(OS_TEXT(".fb"));
        TextureArraySpec *spec = new TextureArraySpec();
        TextureArraySpecParseError se;
        if (!ParseTextureArraySpecBytes(uri, file->GetData(), file->GetSize(), is_flatbuffer, *spec, &se) || spec->layers.GetCount() <= 0)
        { delete spec; FailAsset(op, TextureMipError::InvalidHeader, "array spec parse rejected"); return; }
        TextureArrayLayout al; AnsiString le;
        if (!MakeTextureArrayLayout(*spec, al, &le))
        { delete spec; FailAsset(op, TextureMipError::InvalidHeader, "array contract invalid"); return; }
        TextureFileHeader h{}; h.width = al.width; h.height = al.height; h.depth = 1; h.mipmaps = (uint8)al.mipmaps; h.pixel_format = al.pixel_format;
        TextureMipError e = TextureMipError::None; TextureMipLayout lay{};
        if (!BuildTextureMipLayout(h, al.format, lay, &e))
        { delete spec; FailAsset(op, e, "array source chain must be complete"); return; }
        if (!PlanTextureMipAllocation(lay, op->policy.max_dimension, op->policy.initial_mip_limit, 1, op->plan, &e))
        { delete spec; FailAsset(op, e, "array allocation invalid"); return; }
        op->layout = lay; op->array_spec = spec; op->array_layers = (uint32)spec->layers.GetCount();
        uint64 cap = budget.io_bytes_per_frame;
        if (budget.max_inflight_bytes < cap) cap = budget.max_inflight_bytes;
        if (budget.upload_bytes_per_frame < cap) cap = budget.upload_bytes_per_frame;
        if (cap > UINT64_MAX / op->array_layers
            || !FitInitialTailToBudget(op, cap * op->array_layers, op->array_layers))
        { delete spec; op->array_spec=nullptr; FailAsset(op, TextureMipError::InvalidBudget, "array initial tail exceeds hard byte budget"); return; }
        uint64 total = 0;
        for (int i = op->plan.base_source_mip; i < op->layout.levels.GetCount(); ++i)
            total += op->layout.levels[i].face_bytes * op->array_layers;
        op->plan.allocated_bytes = total;
        op->phase = TextureMipStreamPhase::WaitingAllocation;
    }

    void TextureMipStreamer::OnArrayHeaderLoaded(Op *op, const LoadedFile *file, uint32 layer)
    {
        if (!file || !file->GetData() || file->GetSize() != TextureFileHeaderLength)
        { FailAsset(op, TextureMipError::InvalidHeader, "array layer header invalid"); return; }
        TextureFileHeader h{}; memcpy(&h, file->GetData(), sizeof(h));
        VkFormat fmt = VK_FORMAT_UNDEFINED; uint32 z = 0, t = 0;
        if (!DecodeTexture2DFromHeaderBytes(h, fmt, z, t))
        { FailAsset(op, TextureMipError::InvalidHeader, "array layer header format invalid"); return; }
        TextureMipLayout ll; TextureMipError e = TextureMipError::None;
        if (!BuildTextureMipLayout(h, fmt, ll, &e))
        { FailAsset(op, e, "array layer missing required full mip chain"); return; }
        if (ll.source_width != op->layout.source_width || ll.source_height != op->layout.source_height
            || ll.source_mipmaps != op->layout.source_mipmaps || ll.format != op->layout.format)
        { FailAsset(op, TextureMipError::InvalidFormat, "array layer dimensions/format/mips mismatch contract"); return; }
        op->array_header_done = true; (void)layer;
    }

    void TextureMipStreamer::OnHeaderLoaded(Op *op, const LoadedFile *file)
    {
        TextureAsset *asset = manager->ResolveTextureAsset(op->handle);
        if (!asset) { op->phase = TextureMipStreamPhase::Paused; op->error = TextureMipError::InvalidHeader; return; }
        if (!file || !file->GetData() || file->GetSize() != TextureFileHeaderLength)
        {
            FailAsset(op, TextureMipError::InvalidHeader, "header length mismatch");
            return;
        }
        TextureFileHeader header{};
        memcpy(&header, file->GetData(), sizeof(header));
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32 zero = 0, total = 0;
        if (!DecodeTexture2DFromHeaderBytes(header, format, zero, total))
        {
            FailAsset(op, TextureMipError::InvalidHeader, "header/format rejected");
            return;
        }
        TextureMipError error = TextureMipError::None;
        if (!BuildTextureMipLayout(header, format, op->layout, &error))
        {
            FailAsset(op, error, "required mip chain missing or invalid");
            return;
        }
        if (asset->GetSourceKind() == TextureURIKind::CubeFile)
        {
            if (op->layout.faces != 1) { FailAsset(op, TextureMipError::InvalidHeader, "duplicate cube faces"); return; }
            op->layout.faces = 6;
            uint64 offset = TextureFileHeaderLength;
            uint64 payload = 0;
            for (int i = 0; i < op->layout.levels.GetCount(); ++i)
            {
                TextureMipLevel &level = op->layout.levels[i];
                if (level.face_bytes > UINT64_MAX / 6) { FailAsset(op, TextureMipError::RangeOutOfBounds, "cube bytes"); return; }
                level.stored_bytes = level.face_bytes * 6;
                level.file_offset = offset;
                offset += level.stored_bytes;
                payload += level.stored_bytes;
            }
            op->layout.payload_bytes = payload;
            if (!ValidateTextureMipLayout(op->layout, 0, &error))
            {
                FailAsset(op, error, "cube mip layout invalid");
                return;
            }
        }
        if (!PlanTextureMipAllocation(op->layout, op->policy.max_dimension, op->policy.initial_mip_limit,
                                      1, op->plan, &error))
        {
            FailAsset(op, error, "allocation level or initial tail invalid");
            return;
        }
        op->phase = TextureMipStreamPhase::WaitingAllocation;
        ++stats.header_reads;
    }

    void TextureMipStreamer::OnPayloadLoaded(Op *op, const LoadedFile *file, uint8 kind)
    {
        if (!file || !file->GetData() || file->GetSize() == 0)
        {
            if (op->sampleable) { op->phase = TextureMipStreamPhase::Paused; op->error = TextureMipError::TruncatedSource; }
            else FailAsset(op, TextureMipError::TruncatedSource, "empty payload");
            return;
        }
        op->payload.Resize((int)file->GetSize());
        memcpy(op->payload.GetData(), file->GetData(), (size_t)file->GetSize());
        op->payload_ready = true;
        op->pending_bytes = file->GetSize();
        op->phase = (kind == 1) ? TextureMipStreamPhase::TailUpload : TextureMipStreamPhase::Refining;
    }

    void TextureMipStreamer::OnFileLoaded(const FileLoadTicket &ticket, LoadedFile *file)
    {
        Route *route = FindRoute(ticket.id);
        if (!route || !route->op)
            return;
        Op *op = route->op;
        const uint8 kind = route->kind;
        const uint32 route_layer = route->layer;
        const uint64 reserved = route->reserved;
        for (int ri = routes.GetCount() - 1; ri >= 0; --ri) if (routes[ri] == route) { routes.Delete(ri,1); break; }
        delete route;
        if (kind == 0)
        {
            op->reserved_bytes = op->reserved_bytes > reserved ? op->reserved_bytes - reserved : 0;
            stats.reserved_bytes = stats.reserved_bytes > reserved ? stats.reserved_bytes - reserved : 0;
        }
        if (stopping) return;
        if (op->phase == TextureMipStreamPhase::Failed) return;
        if (!manager->ResolveTextureAsset(op->handle)) { CleanupLostOp(op); return; }
        if (kind == 3) { OnArraySpecLoaded(op, file); return; }
        if (kind == 0) { if (op->is_array) OnArrayHeaderLoaded(op, file, route_layer); else OnHeaderLoaded(op, file); }
        else
        {
            op->io_bytes += file->GetSize();
            stats.io_bytes += file->GetSize();
            OnPayloadLoaded(op, file, kind);
        }
    }

    void TextureMipStreamer::OnFileFailed(const FileLoadTicket &ticket, io::AsyncFileLoadError error)
    {
        Route *route = FindRoute(ticket.id);
        if (!route || !route->op) return;
        Op *op = route->op;
        const uint8 kind = route->kind;
        const uint64 reserved = route->reserved;
        for (int ri = routes.GetCount() - 1; ri >= 0; --ri) if (routes[ri] == route) { routes.Delete(ri,1); break; }
        delete route;
        op->reserved_bytes = op->reserved_bytes > reserved ? op->reserved_bytes - reserved : 0;
        stats.reserved_bytes = stats.reserved_bytes > reserved ? stats.reserved_bytes - reserved : 0;
        const TextureMipError e = MapIOError(error);
        if (stopping) return;
        if (op->phase == TextureMipStreamPhase::Failed) return;
        if (!manager->ResolveTextureAsset(op->handle)) { CleanupLostOp(op); return; }
        if (kind == 0 || !op->sampleable)
            FailAsset(op, e, "ranged read rejected or source unsupported");
        else
        {
            op->active = false;
            op->refinement_failed = true;
            op->phase = TextureMipStreamPhase::Paused;
            op->error = e; // 保留此前可采样内容，细化失败不隐藏纹理，不每帧自动重试
            MLogWarningF(SceneModule, "[TextureMipStreaming] refinement read failed code={} kept published mip base={}", (int)e, op->resident_base);
        }
    }

    void TextureMipStreamer::OnFileCancelled(const FileLoadTicket &ticket)
    {
        Route *route = FindRoute(ticket.id);
        if (!route || !route->op) return;
        Op *op = route->op;
        const uint8 kind = route->kind;
        const uint64 reserved = route->reserved;
        for (int ri = routes.GetCount() - 1; ri >= 0; --ri) if (routes[ri] == route) { routes.Delete(ri,1); break; }
        delete route;
        op->reserved_bytes = op->reserved_bytes > reserved ? op->reserved_bytes - reserved : 0;
        stats.reserved_bytes = stats.reserved_bytes > reserved ? stats.reserved_bytes - reserved : 0;
        if (stopping) return;
        if (op->phase == TextureMipStreamPhase::Failed) return;
        if (!manager->ResolveTextureAsset(op->handle)) { CleanupLostOp(op); return; }
        if (kind == 0) op->phase = TextureMipStreamPhase::HeaderQueued;
        else if (!op->sampleable) op->phase = TextureMipStreamPhase::WaitingAllocation;
        else op->phase = TextureMipStreamPhase::Paused;
    }

    bool TextureMipStreamer::FitInitialTailToBudget(Op *op, uint64 hard_cap, uint32 layers)
    {
        if (!op || !hard_cap) return false;
        if (op->plan.initial_payload_bytes <= hard_cap) return true;
        const uint32 tail_src = op->plan.base_source_mip + op->plan.initial_tail_mip;
        if (tail_src >= (uint32)op->layout.levels.GetCount()) return false;
        uint32 limit = op->layout.levels[tail_src].width > op->layout.levels[tail_src].height
            ? op->layout.levels[tail_src].width : op->layout.levels[tail_src].height;
        if (!limit) limit = 1;
        TextureMipError e = TextureMipError::None;
        for (;;)
        {
            TextureMipPlan trial;
            if (PlanTextureMipAllocation(op->layout, op->policy.max_dimension, limit, layers, trial, &e)
                && trial.initial_payload_bytes <= hard_cap)
            {
                op->plan = trial;
                return true;
            }
            if (limit <= 1) break;
            limit >>= 1;
        }
        return false;
    }

    void TextureMipStreamer::CleanupLostOp(Op *op)
    {
        if (!op || !manager) return;
        if (op->task_id)
        {
            op->lost = true;
            op->active = false;
            op->payload.Clear();
            op->payload_ready = false;
            if (op->pending_bytes)
            {
                stats.reserved_bytes = stats.reserved_bytes > op->pending_bytes ? stats.reserved_bytes - op->pending_bytes : 0;
                op->reserved_bytes = op->reserved_bytes > op->pending_bytes ? op->reserved_bytes - op->pending_bytes : 0;
                op->pending_bytes = 0;
            }
            manager->CancelUpload(op->task_id);
            return;
        }
        LoadedFileManager *loader = manager->GetGraphicsContext()
            ? manager->GetGraphicsContext()->GetLoadedFileManager() : nullptr;
        for (int i = routes.GetCount() - 1; i >= 0; --i)
        {
            if (routes[i]->op != op) continue;
            const FileLoadId id = routes[i]->id;
            const uint64 reserved = routes[i]->reserved;
            delete routes[i];
            routes.Delete(i, 1);
            if (loader) loader->Cancel(id);
            stats.reserved_bytes = stats.reserved_bytes > reserved ? stats.reserved_bytes - reserved : 0;
            op->reserved_bytes = op->reserved_bytes > reserved ? op->reserved_bytes - reserved : 0;
        }
        if (op->texture)
        {
            TextureLifecycleAccess::DiscardUnpublished(*manager, op->texture);
            op->texture = nullptr;
            op->texture2d = nullptr;
            op->texture_cube = nullptr;
            op->array_texture = nullptr;
        }
        op->payload.Clear();
        op->payload_ready = false;
        op->pending_bytes = 0;
        ReleaseOp(op);
    }

    void TextureMipStreamer::PublishView(Op *op, uint32 base_mip)
    {
        if (!op || !op->texture) return;
        op->texture->PublishMipRange(base_mip, op->texture->GetMipLevel() - base_mip);
        op->resident_base = base_mip;
        op->needs_refresh = true;
    }

    void TextureMipStreamer::OnUploadFinished(GpuUploadTask *task, void *user_data)
    {
        TextureMipStreamer *self = static_cast<TextureMipStreamer *>(user_data);
        if (!self || !task) return;
        Op *op = self->FindOpByTask(task->task_id);
        if (!op) return;
        const bool ok = task->state == UploadTaskState::Completed;
        const uint32 base = op->upload_base_mip;
        const uint32 count = op->upload_mip_count;
        const uint64 bytes = op->upload_bytes;
        op->task_id = 0;
        ++self->stats.upload_tasks;
        if (self->stopping)
            return;
        if (op->lost || op->phase == TextureMipStreamPhase::Failed)
        {
            self->CleanupLostOp(op);
            return;
        }
        if (!ok)
        {
            TextureMipError e = TextureMipError::InvalidChunk;
            if (op->is_array && op->upload_is_chunk)
                op->array_chunk_next_y = op->upload_window_y;
            if (!op->sampleable)
                self->FailAsset(op, e, "GPU mip upload failed/cancelled");
            else
            {
                if (op->upload_is_chunk)
                {
                    op->round_next_y = op->upload_window_y;
                    op->round_face = op->upload_face;
                }
                op->active = false;
                op->refinement_failed = true;
                op->phase = TextureMipStreamPhase::Paused;
                op->error = e;
                MLogWarningF(SceneModule, "[TextureMipStreaming] refinement GPU upload failed base={} keeping existing sampleable mips", base);
            }
            return;
        }
        self->stats.uploaded_bytes += bytes;
        op->uploaded_bytes += bytes;
        bool initial = !op->sampleable;
        if (op->is_array)
        {
            TextureAsset *asset = self->manager->ResolveTextureAsset(op->handle);
            if (op->upload_is_chunk)
            {
                ++op->array_chunk_done;
                if (op->array_chunk_done < op->array_chunk_expected)
                { op->phase = TextureMipStreamPhase::Refining; return; }
                op->array_chunked = false;
                op->array_chunk_done = 0; op->array_chunk_expected = 0; op->array_chunk_next_y = 0;
            }
            ++op->array_layers_done;
            if (op->array_layers_done >= op->array_layers)
            {
                // 流式数组只有全部层共同完成同一批 Mip 后才可采样；
                // 不能把先完成的单层提前标为 Ready 暴露给显式逐层查询。
                if (asset)
                    for (uint32 i = 0; i < op->array_layers; ++i)
                        asset->SetTextureArrayLayerState(i, TextureArrayLayerState::Ready);
                const uint32 published = op->array_batch_base;
                self->PublishView(op, published);
                if (initial) { op->sampleable = true; if (asset) asset->CommitAsyncTexture(op->texture); }
                op->array_layer = 0; op->array_layers_done = 0; op->array_header_done = false; op->array_chunked = false;
                op->phase = (published == 0 && op->sampleable) ? TextureMipStreamPhase::Complete : TextureMipStreamPhase::Refining;
            }
            else { ++op->array_layer; op->array_header_done = false; op->phase = TextureMipStreamPhase::Refining; }
            return;
        }
        if (op->upload_is_chunk)
        {
            ++op->round_completed_chunks;
            if (op->round_completed_chunks < op->round_expected_chunks)
            {
                op->phase = TextureMipStreamPhase::Refining;
                return;
            }
            op->round_active = false;
            self->PublishView(op, base);
            op->phase = base == 0 ? TextureMipStreamPhase::Complete : TextureMipStreamPhase::Refining;
            return;
        }
        self->PublishView(op, base);
        if (initial)
        {
            op->sampleable = true;
            TextureAsset *asset = self->manager->ResolveTextureAsset(op->handle);
            if (asset) asset->CommitAsyncTexture(op->texture);
            op->phase = base == 0 ? TextureMipStreamPhase::Complete : TextureMipStreamPhase::Refining;
        }
        else
            op->phase = base == 0 ? TextureMipStreamPhase::Complete : TextureMipStreamPhase::Refining;
        (void)count;
    }

    bool TextureMipStreamer::SetDemand(const hgl::TextureHandle &handle, uint32 desired_dimension, bool active)
    {
        Op *op = EnsureOp(handle);
        if (!op) return false;
        if (active) op->refinement_failed = false;
        op->desired_dimension = desired_dimension ? desired_dimension : op->policy.max_dimension;
        if (op->desired_dimension > op->policy.max_dimension)
            op->desired_dimension = op->policy.max_dimension;
        op->active = active;
        op->explicit_override = true;
        return true;
    }

    bool TextureMipStreamer::SetScreenDemand(const hgl::TextureHandle &handle,float world_size,float distance_to_camera,
                                             float vertical_fov_radians,uint32 viewport_height,float texels_per_screen_pixel,
                                             bool active,bool explicit_override)
    {
        Op *op = EnsureOp(handle);
        if (!op) return false;
        if (!explicit_override && op->explicit_override) return false;
        const uint32 dim = EstimateTextureDemandDimension(world_size,distance_to_camera,
            vertical_fov_radians,viewport_height,texels_per_screen_pixel,op->policy.max_dimension);
        if (active && explicit_override) op->refinement_failed = false;
        op->desired_dimension = dim;
        op->active = active;
        op->explicit_override = explicit_override;
        return true;
    }

    bool TextureMipStreamer::ClearDemand(const hgl::TextureHandle &handle)
    {
        Op *op = EnsureOp(handle);
        if (!op) return false;
        op->active = false;
        op->explicit_override = true;
        return true;
    }

    void TextureMipStreamer::BeginAutoDemand()
    {
        for (int i = 0; i < operations.GetCount(); ++i)
        {
            Op *op = operations[i];
            if (!op) continue;
            op->auto_active = false;
            op->auto_dimension = 0;
        }
    }

    void TextureMipStreamer::AccumulateAutoDemand(const hgl::TextureHandle &handle, uint32 desired_dimension, bool active)
    {
        Op *op = EnsureOp(handle);
        if (!op || op->explicit_override) return;
        if (active)
        {
            op->auto_active = true;
            if (desired_dimension > op->policy.max_dimension) desired_dimension = op->policy.max_dimension;
            if (desired_dimension && desired_dimension > op->auto_dimension)
                op->auto_dimension = desired_dimension;
        }
    }

    void TextureMipStreamer::CommitAutoDemand()
    {
        for (int i = 0; i < operations.GetCount(); ++i)
        {
            Op *op = operations[i];
            if (!op || op->explicit_override) continue;
            if (op->auto_active)
            {
                if (op->refinement_failed)
                {
                    // 连续可见的自动需求不构成重试周期；保留失败暂停与错误。
                    op->active = false;
                    if (op->auto_dimension) op->desired_dimension = op->auto_dimension;
                    continue;
                }
                op->active = true;
                if (op->auto_dimension) op->desired_dimension = op->auto_dimension;
            }
            else
            {
                // 观察者/需求消失一次，允许下一次重新出现时从失败单元继续。
                op->refinement_failed = false;
                op->active = false;
                op->desired_dimension = 0;
            }
        }
    }

    bool TextureMipStreamer::IsDemandActive(const hgl::TextureHandle &handle) const
    {
        Op *op = FindOp(handle);
        return op && op->active;
    }

    bool TextureMipStreamer::GetStreamStatus(const hgl::TextureHandle &handle, TextureMipStreamStatus &result) const
    {
        Op *op = FindOp(handle);
        if (!op) return false;
        result = TextureMipStreamStatus{};
        result.phase = op->phase;
        result.error = op->error;
        result.allocated_width = op->plan.allocated_width;
        result.allocated_height = op->plan.allocated_height;
        result.allocated_mipmaps = op->plan.allocated_mipmaps;
        result.published_base_mip = op->resident_base;
        result.published_mip_count = op->sampleable && op->texture
            ? op->texture->GetMipLevel() - op->resident_base : 0;
        result.desired_dimension = op->desired_dimension;
        uint32 target_mip = 0;
        uint32 target_dim = op->plan.allocated_width > op->plan.allocated_height
            ? op->plan.allocated_width : op->plan.allocated_height;
        while (op->desired_dimension && target_dim > op->desired_dimension
               && target_mip + 1 < op->plan.allocated_mipmaps)
        { target_dim >>= 1; ++target_mip; }
        result.desired_target_mip = target_mip;
        result.io_bytes = op->io_bytes;
        result.uploaded_bytes = op->uploaded_bytes;
        result.active = op->active;
        return true;
    }

    void TextureMipStreamer::ScheduleArray(Op *op, uint32 &submitted_requests, uint32 &submitted_uploads)
    {
        auto has_route = [this](const Op *o) -> bool {
            for (int r = 0; r < routes.GetCount(); ++r) if (routes[r]->op == o) return true;
            return false;
        };
        const bool has_io = has_route(op);
        if (!op->active)
        {
            if (op->payload_ready)
            {
                op->payload.Clear(); op->payload_ready = false;
                stats.reserved_bytes = stats.reserved_bytes > op->pending_bytes ? stats.reserved_bytes - op->pending_bytes : 0;
                op->reserved_bytes = op->reserved_bytes > op->pending_bytes ? op->reserved_bytes - op->pending_bytes : 0;
                op->pending_bytes = 0;
            }
            if (!op->sampleable || op->resident_base > 0) op->phase = TextureMipStreamPhase::Paused;
            return;
        }
        if (op->phase == TextureMipStreamPhase::Paused && !op->sampleable)
            op->phase = op->texture ? TextureMipStreamPhase::WaitingAllocation : TextureMipStreamPhase::HeaderQueued;
        if (op->phase == TextureMipStreamPhase::HeaderQueued)
        {
            if (submitted_requests >= budget.max_requests_per_frame) return;
            TextureAsset *asset = manager->ResolveTextureAsset(op->handle);
            if (!asset) return;
            op->array_spec_path = asset->GetFilename();
            if (SubmitWholeForFile(op, op->array_spec_path, 3, 0))
            { ++submitted_requests; op->phase = TextureMipStreamPhase::HeaderReading; }
            else FailAsset(op, TextureMipError::UnsupportedSourceRange, "array spec read rejected");
            return;
        }
        if (op->phase == TextureMipStreamPhase::HeaderReading || !op->array_spec) return;
        if (op->phase == TextureMipStreamPhase::WaitingAllocation)
        {
            if (!op->array_texture)
            {
                TextureAsset *asset = manager->ResolveTextureAsset(op->handle);
                op->array_texture = manager->CreateTexture2DArray(op->array_spec->name,
                    op->plan.allocated_width, op->plan.allocated_height, op->array_layers,
                    op->layout.format, op->plan.allocated_mipmaps);
                op->texture = op->array_texture;
                if (!op->texture) { FailAsset(op, TextureMipError::InvalidDimensions, "array allocation failed"); return; }
                if (asset) asset->BeginTextureArrayLayers(op->array_layers);
                op->array_layer = 0; op->array_layers_done = 0; op->array_header_done = false;
                op->array_batch_base = op->plan.initial_tail_mip;
                op->array_batch_count = op->plan.allocated_mipmaps - op->array_batch_base;
                op->phase = TextureMipStreamPhase::Refining;
            }
        }
        if (op->payload_ready)
        {
            if (submitted_uploads >= budget.max_upload_tasks_per_frame || op->task_id) return;
            const uint64 bytes = op->payload.GetCount();
            if (stats.frame_upload_bytes + bytes > budget.upload_bytes_per_frame) return;
            const uint32 base = op->array_batch_base;
            const uint32 src = op->plan.base_source_mip + base;
            const uint32 sw = op->layout.levels[src].width;
            const uint32 sh = op->layout.levels[src].height;
            const uint32 face = (uint32)op->layout.levels[src].face_bytes;
            const bool chunk = op->reading_is_chunk;
            op->upload_base_mip = base; op->upload_mip_count = chunk ? 1 : op->array_batch_count;
            op->upload_bytes = bytes; op->upload_is_chunk = chunk;
            op->upload_window_y = chunk ? op->reading_y : 0; op->upload_window_width = chunk ? op->reading_w : 0; op->upload_window_height = chunk ? op->reading_h : 0;
            const uint64 id = manager->UploadTextureMipRange(op->array_texture, op->payload.GetData(), bytes,
                base, op->upload_mip_count, UploadPriority::Normal, &TextureMipStreamer::OnUploadFinished, this,
                sw, sh, face, op->array_layer, 1, op->upload_window_y, op->upload_window_width, op->upload_window_height);
            if (id && chunk)
            {
                op->array_chunk_next_y = op->reading_y + op->reading_h;
            }
            if (!id)
            {
                if (!op->sampleable) FailAsset(op, TextureMipError::InvalidChunk, "array layer upload refused");
                else { op->active = false; op->refinement_failed = true; op->phase = TextureMipStreamPhase::Paused; op->error = TextureMipError::InvalidChunk; }
                op->payload.Clear(); op->payload_ready = false; return;
            }
            op->task_id = id; op->payload.Clear(); op->payload_ready = false;
            stats.reserved_bytes = stats.reserved_bytes > op->pending_bytes ? stats.reserved_bytes - op->pending_bytes : 0;
            op->reserved_bytes = op->reserved_bytes > op->pending_bytes ? op->reserved_bytes - op->pending_bytes : 0;
            op->pending_bytes = 0;
            stats.frame_upload_bytes += bytes; ++submitted_uploads;
            return;
        }
        if (has_io || op->task_id) return;

        if (op->sampleable)
        {
            if (op->resident_base == 0) { op->phase = TextureMipStreamPhase::Complete; return; }
            uint32 desired_idx = 0;
            uint32 dim = op->plan.allocated_width > op->plan.allocated_height ? op->plan.allocated_width : op->plan.allocated_height;
            while (dim > op->desired_dimension && desired_idx + 1 < op->plan.allocated_mipmaps) { dim >>= 1; ++desired_idx; }
            if (op->resident_base <= desired_idx) { op->phase = TextureMipStreamPhase::Sampleable; return; }
            op->array_batch_base = op->resident_base - 1; op->array_batch_count = 1;
        }
        else
        {
            op->array_batch_base = op->plan.initial_tail_mip;
            op->array_batch_count = op->plan.allocated_mipmaps - op->array_batch_base;
        }
        OSString layer_file;
        if (!ResolveLayerFile(op, op->array_layer, layer_file))
        { FailAsset(op, TextureMipError::InvalidHeader, "array layer URI invalid"); return; }
        if (!op->array_header_done)
        {
            if (submitted_requests >= budget.max_requests_per_frame) return;
            if (stats.frame_io_bytes + TextureFileHeaderLength > budget.io_bytes_per_frame
                || stats.reserved_bytes + TextureFileHeaderLength > budget.max_inflight_bytes) return;
            if (!SubmitRangeForFile(op, layer_file, 0, TextureFileHeaderLength, TextureFileHeaderLength, 0, op->array_layer))
            { FailAsset(op, TextureMipError::UnsupportedSourceRange, "array layer header rejected"); return; }
            stats.frame_io_bytes += TextureFileHeaderLength; ++submitted_requests;
            return;
        }
        const uint32 src = op->plan.base_source_mip + op->array_batch_base;
        uint32 level_h = op->layout.levels[src].height;
        const uint64 layer_level_bytes = op->layout.levels[src].face_bytes;
        const uint64 cap_u = budget.io_bytes_per_frame < budget.upload_bytes_per_frame
            ? budget.io_bytes_per_frame : budget.upload_bytes_per_frame;
        const uint64 cap2 = cap_u < budget.max_inflight_bytes ? cap_u : budget.max_inflight_bytes;
        if (op->sampleable && op->array_batch_count == 1 && layer_level_bytes > cap2)
        {
            if (cap2 == 0 || cap2 > 0x7fffffffu)
            { op->active = false; op->phase = TextureMipStreamPhase::Paused; op->error = TextureMipError::InvalidBudget; return; }
            if (!op->array_chunked)
            {
                op->array_chunk_budget = (uint32)cap2;
                op->array_chunk_next_y = 0; op->array_chunk_done = 0; op->array_chunk_expected = 0;
                uint32 y = 0; TextureMipChunk scan{}; TextureMipError pe = TextureMipError::None;
                while (y < level_h)
                {
                    if (!PlanTextureMipChunk(op->layout, op->plan, op->array_batch_base, y, level_h, op->array_chunk_budget, scan, &pe))
                    { op->array_chunk_expected = 0; break; }
                    y += scan.height; ++op->array_chunk_expected;
                }
                if (!op->array_chunk_expected)
                { op->active = false; op->phase = TextureMipStreamPhase::Paused; op->error = pe == TextureMipError::None ? TextureMipError::InvalidBudget : pe; return; }
                op->array_chunked = true;
            }
            if (op->array_chunk_next_y >= level_h) return;
            TextureMipChunk chunk{}; TextureMipError ce = TextureMipError::None;
            if (!PlanTextureMipChunk(op->layout, op->plan, op->array_batch_base, op->array_chunk_next_y, level_h, op->array_chunk_budget, chunk, &ce))
            { op->active = false; op->phase = TextureMipStreamPhase::Paused; op->error = ce; return; }
            const uint64 bytes = chunk.payload_bytes;
            if (stats.frame_io_bytes + bytes > budget.io_bytes_per_frame || stats.reserved_bytes + bytes > budget.max_inflight_bytes || submitted_requests >= budget.max_requests_per_frame)
                return;
            op->reading_target_mip = op->array_batch_base;
            op->reading_y = chunk.y; op->reading_w = chunk.width; op->reading_h = chunk.height; op->reading_is_chunk = true;
            if (SubmitRangeForFile(op, layer_file, chunk.source_offset, bytes, bytes, 2, op->array_layer))
            { stats.frame_io_bytes += bytes; ++submitted_requests; op->phase = TextureMipStreamPhase::Refining; }
            else FailAsset(op, TextureMipError::UnsupportedSourceRange, "array layer chunk rejected");
            return;
        }
        uint64 bytes = 0;
        for (uint32 l = 0; l < op->array_batch_count; ++l)
            bytes += op->layout.levels[src + l].face_bytes;
        if (bytes > budget.io_bytes_per_frame || bytes > budget.max_inflight_bytes || bytes > budget.upload_bytes_per_frame)
        {
            op->active = false; op->phase = TextureMipStreamPhase::Paused; op->error = TextureMipError::InvalidBudget;
            MLogWarningF(SceneModule, "[TextureMipStreaming] array layer mip batch exceeds hard budget; refinement paused");
            return;
        }
        if (stats.frame_io_bytes + bytes > budget.io_bytes_per_frame
            || stats.reserved_bytes + bytes > budget.max_inflight_bytes
            || submitted_requests >= budget.max_requests_per_frame) return;
        op->reading_target_mip = op->array_batch_base; op->reading_y = 0; op->reading_w = 0; op->reading_h = 0; op->reading_is_chunk = false;
        if (SubmitRangeForFile(op, layer_file, op->layout.levels[src].file_offset, bytes, bytes, 2, op->array_layer))
        { stats.frame_io_bytes += bytes; ++submitted_requests; op->phase = TextureMipStreamPhase::Refining; }
        else FailAsset(op, TextureMipError::UnsupportedSourceRange, "array layer range rejected");
    }

    void TextureMipStreamer::Schedule()
    {
        // 1. 仅对已证明上一帧 GPU 完成的视图发布描述符，不在录制中修改在飞视图。
        const uint64 serial = manager->GetRetireSubmitSerial();
        for (int i = 0; i < operations.GetCount(); ++i)
        {
            Op *op = operations[i];
            if (!op->needs_refresh || !op->texture) continue;
            if (!bindless)
            {
                op->needs_refresh = false;
                continue;
            }
            if (!bindless->GetTextureHandle(op->texture->GetUniqueID()))
            {
                op->needs_refresh = false;
                continue;
            }
            if (bindless->RefreshRegisteredTexture(op->texture, serial))
                op->needs_refresh = false;
        }

        // 失败且已无在飞 GPU 的任务在这里统一回收图像与预留（不持删除中的 op 指针）。
        for (int i = operations.GetCount() - 1; i >= 0; --i)
        {
            Op *failed = operations[i];
            if (failed && failed->phase == TextureMipStreamPhase::Failed && failed->task_id == 0)
                CleanupLostOp(failed);
        }

        auto has_route = [this](const Op *op) -> bool
        {
            for (int r = 0; r < routes.GetCount(); ++r)
                if (routes[r]->op == op) return true;
            return false;
        };
        uint32 submitted_requests = 0;
        uint32 submitted_uploads = 0;
        for (int i = 0; i < operations.GetCount(); ++i)
            if (has_route(operations[i])) ++submitted_requests;

        ValueArray<Op *> order;
        const int op_count = operations.GetCount();
        for (int pass = 0; pass < 3; ++pass)
        {
            for (int step = 0; step < op_count; ++step)
            {
                const int idx = (schedule_cursor + step) % op_count;
                Op *op = operations[idx];
                if (!op || op->phase == TextureMipStreamPhase::Failed) continue;
                const int prio = !op->active ? 1 : (!op->sampleable ? 0 : 2);
                if (prio == pass) order.Add(op);
            }
        }
        if (op_count > 0) schedule_cursor = (schedule_cursor + 1) % op_count;

        for (int oi = 0; oi < order.GetCount(); ++oi)
        {
            Op *op = order[oi];
            if (!manager->ResolveTextureAsset(op->handle))
            { CleanupLostOp(op); continue; }
            const bool has_io = has_route(op);
            if (op->is_array)
            {
                ScheduleArray(op, submitted_requests, submitted_uploads);
                continue;
            }

            if (!op->active)
            {
                if (op->payload_ready)
                {
                    op->payload.Clear(); op->payload_ready = false;
                    stats.reserved_bytes = stats.reserved_bytes > op->pending_bytes ? stats.reserved_bytes - op->pending_bytes : 0;
                    op->pending_bytes = 0;
                }
                if (!has_io) { if (!op->sampleable) op->phase = TextureMipStreamPhase::Paused; else if (op->resident_base > 0) op->phase = TextureMipStreamPhase::Paused; }
                continue;
            }

            if (op->phase == TextureMipStreamPhase::Paused && !op->sampleable)
                op->phase = op->texture ? TextureMipStreamPhase::WaitingAllocation : TextureMipStreamPhase::HeaderQueued;

            if (op->phase == TextureMipStreamPhase::HeaderQueued)
            {
                if (stats.frame_io_bytes + TextureFileHeaderLength > budget.io_bytes_per_frame
                    || stats.reserved_bytes + TextureFileHeaderLength > budget.max_inflight_bytes
                    || submitted_requests >= budget.max_requests_per_frame)
                    continue;
                ++submitted_requests;
                if (SubmitRange(op, 0, TextureFileHeaderLength, TextureFileHeaderLength, 0))
                {
                    stats.frame_io_bytes += TextureFileHeaderLength;
                    op->phase = TextureMipStreamPhase::HeaderReading;
                }
                continue;
            }

            if (op->phase == TextureMipStreamPhase::WaitingAllocation)
            {
                uint64 tail_cap = budget.io_bytes_per_frame;
                if (budget.max_inflight_bytes < tail_cap) tail_cap = budget.max_inflight_bytes;
                if (budget.upload_bytes_per_frame < tail_cap) tail_cap = budget.upload_bytes_per_frame;
                if (!FitInitialTailToBudget(op, tail_cap, 1))
                { FailAsset(op, TextureMipError::InvalidBudget, "initial tail cannot fit any legal level in hard byte budget"); continue; }
                if (!op->texture)
                {
                    TextureAsset *asset = manager->ResolveTextureAsset(op->handle);
                    const U8String name = ToU8String(asset ? asset->GetFilename() : OSString());
                    if (asset && asset->GetSourceKind() == TextureURIKind::CubeFile)
                    {
                        op->texture_cube = manager->CreateStreamingTextureCube(name, op->plan.allocated_width,
                            op->plan.allocated_height, op->layout.format, op->plan.allocated_mipmaps);
                        op->texture = op->texture_cube;
                    }
                    else
                    {
                        op->texture2d = manager->CreateStreamingTexture2D(name, op->plan.allocated_width,
                            op->plan.allocated_height, op->layout.format, op->plan.allocated_mipmaps);
                        op->texture = op->texture2d;
                    }
                    if (!op->texture) { FailAsset(op, TextureMipError::InvalidDimensions, "fixed allocation failed"); continue; }
                }
                const uint32 src_tail = op->plan.base_source_mip + op->plan.initial_tail_mip;
                if (src_tail >= (uint32)op->layout.levels.GetCount())
                { FailAsset(op, TextureMipError::InvalidInitialTail, "tail out of source range"); continue; }
                const uint64 tail_offset = op->layout.levels[src_tail].file_offset;
                const uint64 tail_bytes = op->layout.levels[src_tail].stored_bytes;
                if (op->layout.faces == 1)
                {
                    uint64 sum = 0;
                    for (int l = src_tail; l < op->layout.levels.GetCount(); ++l) sum += op->layout.levels[l].stored_bytes;
                    if (sum != op->plan.initial_payload_bytes)
                    { FailAsset(op, TextureMipError::InvalidInitialTail, "tail byte sum"); continue; }
                }
                if (stats.frame_io_bytes + op->plan.initial_payload_bytes > budget.io_bytes_per_frame
                    || stats.frame_upload_bytes + op->plan.initial_payload_bytes > budget.upload_bytes_per_frame
                    || stats.reserved_bytes + op->plan.initial_payload_bytes > budget.max_inflight_bytes
                    || submitted_requests >= budget.max_requests_per_frame)
                { continue; }
                if (SubmitRange(op, tail_offset, op->plan.initial_payload_bytes, op->plan.initial_payload_bytes, 1))
                {
                    stats.frame_io_bytes += op->plan.initial_payload_bytes;
                    ++submitted_requests;
                    op->phase = TextureMipStreamPhase::TailReading;
                }
                else
                    FailAsset(op, TextureMipError::UnsupportedSourceRange, "initial range rejected");
                continue;
            }

            if (op->payload_ready)
            {
                const uint64 bytes = op->payload.GetCount();
                if (submitted_uploads >= budget.max_upload_tasks_per_frame
                    || stats.frame_upload_bytes + bytes > budget.upload_bytes_per_frame)
                    continue;
                uint32 base = 0, count = 0, sw = 0, sh = 0, face_bytes = 0;
                uint32 region_y = 0, region_w = 0, region_h = 0, region_face = 0;
                bool chunk_upload = false;
                if (!op->sampleable)
                {
                    base = op->plan.initial_tail_mip;
                    count = op->plan.allocated_mipmaps - base;
                    const uint32 src = op->plan.base_source_mip + base;
                    sw = op->layout.levels[src].width;
                    sh = op->layout.levels[src].height;
                    face_bytes = (uint32)op->layout.levels[src].face_bytes;
                }
                else
                {
                    base = op->reading_target_mip;
                    count = 1;
                    const uint32 src = op->plan.base_source_mip + base;
                    sw = op->layout.levels[src].width;
                    sh = op->layout.levels[src].height;
                    face_bytes = (uint32)op->layout.levels[src].face_bytes;
                    region_y = op->reading_y;
                    region_w = op->reading_w;
                    region_h = op->reading_h;
                    chunk_upload = op->reading_is_chunk;
                    region_face = op->reading_face;
                }
                op->upload_base_mip = base;
                op->upload_mip_count = count;
                op->upload_bytes = bytes;
                op->upload_window_y = region_y;
                op->upload_window_width = region_w;
                op->upload_window_height = region_h;
                op->upload_face = region_face;
                op->upload_is_chunk = chunk_upload;
                const uint64 id = manager->UploadTextureMipRange(op->texture, op->payload.GetData(), bytes,
                    base, count, op->priority <= 0.5f ? UploadPriority::High : UploadPriority::Normal,
                    &TextureMipStreamer::OnUploadFinished, this, sw, sh, face_bytes,
                    chunk_upload ? region_face : 0, chunk_upload ? 1 : op->layout.faces, region_y, region_w, region_h);
                if (!id)
                {
                    if (!op->sampleable) FailAsset(op, TextureMipError::InvalidChunk, "GPU mip upload refused");
                    else { op->active = false; op->refinement_failed = true; op->phase = TextureMipStreamPhase::Paused; op->error = TextureMipError::InvalidChunk; }
                    op->payload.Clear(); op->payload_ready = false;
                    continue;
                }
                if (chunk_upload)
                {
                    op->round_next_y = region_y + region_h;
                    if (op->round_next_y >= sh)
                    { op->round_next_y = 0; ++op->round_face; }
                }
                op->task_id = id;
                op->payload.Clear();
                op->payload_ready = false;
                stats.reserved_bytes = stats.reserved_bytes > op->pending_bytes ? stats.reserved_bytes - op->pending_bytes : 0;
                op->reserved_bytes = op->reserved_bytes > op->pending_bytes ? op->reserved_bytes - op->pending_bytes : 0;
                op->pending_bytes = 0;
                stats.frame_upload_bytes += bytes;
                ++submitted_uploads;
                op->phase = op->sampleable ? TextureMipStreamPhase::Refining : TextureMipStreamPhase::TailUpload;
                continue;
            }

            if (!op->sampleable) continue;
            if (has_io || op->task_id) continue;
            if (op->resident_base == 0)
            {
                if (op->phase != TextureMipStreamPhase::Complete) op->phase = TextureMipStreamPhase::Complete;
                continue;
            }

            // 将当前需求映射到分配链中的目标 Mip；只细化到目标，不越界。
            uint32 desired_idx = 0;
            uint32 dim = op->plan.allocated_width > op->plan.allocated_height ? op->plan.allocated_width : op->plan.allocated_height;
            while (dim > op->desired_dimension && desired_idx + 1 < op->plan.allocated_mipmaps)
            { dim >>= 1; ++desired_idx; }
            if (op->resident_base <= desired_idx)
            {
                op->phase = op->resident_base == 0 ? TextureMipStreamPhase::Complete : TextureMipStreamPhase::Sampleable;
                continue;
            }
            if (!op->round_active)
            {
                op->round_target_mip = op->resident_base - 1;
                const uint32 src = op->plan.base_source_mip + op->round_target_mip;
                const uint64 level_bytes = op->layout.levels[src].stored_bytes;
                const uint64 fit = budget.io_bytes_per_frame < budget.max_inflight_bytes
                    ? budget.io_bytes_per_frame : budget.max_inflight_bytes;
                const uint64 cap = fit < budget.upload_bytes_per_frame ? fit : budget.upload_bytes_per_frame;
                if (level_bytes > cap)
                {
                    if (cap == 0 || cap > 0x7fffffffu)
                    {
                        op->active = false; op->phase = TextureMipStreamPhase::Paused;
                        op->error = TextureMipError::InvalidBudget; continue;
                    }
                    op->round_budget = (uint32)cap;
                    op->round_next_y = 0; op->round_face = 0;
                    op->round_completed_chunks = 0; op->round_expected_chunks = 0;
                    TextureMipChunk scan{};
                    TextureMipError pe = TextureMipError::None;
                    const uint32 faces = op->layout.faces == 6 ? 6u : 1u;
                    for (uint32 f = 0; f < faces; ++f)
                    {
                        uint32 y = 0;
                        while (y < op->layout.levels[src].height)
                        {
                            if (!PlanTextureMipChunk(op->layout, op->plan, op->round_target_mip, y,
                                                     op->layout.levels[src].height, op->round_budget, scan, &pe, f))
                            { op->round_expected_chunks = 0; break; }
                            y += scan.height;
                            ++op->round_expected_chunks;
                        }
                        if (!op->round_expected_chunks) break;
                    }
                    if (!op->round_expected_chunks)
                    {
                        op->active = false; op->phase = TextureMipStreamPhase::Paused;
                        op->error = pe == TextureMipError::None ? TextureMipError::InvalidBudget : pe;
                        continue;
                    }
                    op->round_active = true;
                    op->reading_is_chunk = true;
                }
                else
                {
                    op->reading_target_mip = op->round_target_mip;
                    op->reading_y = 0; op->reading_w = 0; op->reading_h = 0;
                    op->reading_is_chunk = false;
                    if (stats.frame_io_bytes + level_bytes > budget.io_bytes_per_frame
                        || stats.reserved_bytes + level_bytes > budget.max_inflight_bytes
                        || submitted_requests >= budget.max_requests_per_frame)
                    { op->phase = TextureMipStreamPhase::Refining; continue; }
                    ++submitted_requests;
                    if (SubmitRange(op, op->layout.levels[src].file_offset, level_bytes, level_bytes, 2))
                    {
                        stats.frame_io_bytes += level_bytes;
                        op->phase = TextureMipStreamPhase::Refining;
                    }
                    else
                    {
                        op->phase = TextureMipStreamPhase::Paused;
                        op->error = TextureMipError::UnsupportedSourceRange;
                        MLogWarningF(SceneModule, "[TextureMipStreaming] refinement range rejected; kept sampleable mip base={}", op->resident_base);
                    }
                    continue;
                }
            }

            if (op->round_active)
            {
                const uint32 src = op->plan.base_source_mip + op->round_target_mip;
                const uint32 faces = op->layout.faces == 6 ? 6u : 1u;
                if (op->round_next_y >= op->layout.levels[src].height)
                { op->round_next_y = 0; ++op->round_face; }
                if (op->round_face >= faces)
                    continue;
                TextureMipChunk chunk{};
                TextureMipError ce = TextureMipError::None;
                if (!PlanTextureMipChunk(op->layout, op->plan, op->round_target_mip, op->round_next_y,
                                         op->layout.levels[src].height, op->round_budget, chunk, &ce, op->round_face))
                {
                    op->active = false; op->phase = TextureMipStreamPhase::Paused; op->error = ce;
                    continue;
                }
                const uint64 bytes = chunk.payload_bytes;
                if (stats.frame_io_bytes + bytes > budget.io_bytes_per_frame
                    || stats.reserved_bytes + bytes > budget.max_inflight_bytes
                    || submitted_requests >= budget.max_requests_per_frame)
                { op->phase = TextureMipStreamPhase::Refining; continue; }
                op->reading_target_mip = op->round_target_mip;
                op->reading_y = chunk.y;
                op->reading_w = chunk.width;
                op->reading_h = chunk.height;
                op->reading_face = chunk.face;
                op->reading_is_chunk = true;
                ++submitted_requests;
                if (SubmitRange(op, chunk.source_offset, bytes, bytes, 2))
                {
                    stats.frame_io_bytes += bytes;
                    op->phase = TextureMipStreamPhase::Refining;
                }
                else
                {
                    op->phase = TextureMipStreamPhase::Paused;
                    op->active = false;
                    op->error = TextureMipError::UnsupportedSourceRange;
                }
                continue;
            }
        }
    }

    void TextureMipStreamer::Update(LoadedFileManager *load_manager)
    {
        if (stopping || !manager || !load_manager) return;
        stats.frame_io_bytes = 0;
        stats.frame_upload_bytes = 0;
        const ValueArray<hgl::TextureHandle> &handles = manager->GetTextureAssetHandlesView();
        for (int i = 0; i < handles.GetCount(); ++i)
        {
            TextureAsset *asset = manager->ResolveTextureAsset(handles[i]);
            if (!asset || !asset->HasMipStreaming()) continue;
            Op *op = EnsureOp(handles[i]);
            if (op) op->discovered = true;
        }
        Schedule();
    }

    void TextureMipStreamer::Shutdown(LoadedFileManager *load_manager)
    {
        if (stopping) return;
        stopping = true;
        if (load_manager)
        {
            ValueArray<FileLoadId> ids;
            for (int i = 0; i < routes.GetCount(); ++i)
                ids.Add(routes[i]->id);
            for (int i = 0; i < ids.GetCount(); ++i)
                load_manager->Cancel(ids[i]);
        }
        for (int i = operations.GetCount() - 1; i >= 0; --i)
        {
            Op *op = operations[i];
            if (!op) continue;
            if (op->phase == TextureMipStreamPhase::Failed && op->task_id == 0)
            {
                CleanupLostOp(op);
                continue;
            }
            op->payload.Clear();
            op->payload_ready = false;
            op->pending_bytes = 0;
            op->needs_refresh = false;
        }
        stats.reserved_bytes = 0;
    }
}

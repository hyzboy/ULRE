#include <hgl/scene/module/TextureMipStreamer.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/core/GraphicsContext.h>
#include <hgl/scene/asset/TextureAsset.h>
#include <hgl/scene/asset/AssetSourceMount.h>
#include <hgl/asset/LoadedFile.h>
#include <hgl/asset/AssetByteSource.h>
#include <hgl/vk/VKBindlessTextureManager.h>
#include <hgl/vk/VKTexture.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <hgl/utf.h>

namespace hgl::scene
{
    struct TextureMipStreamer::Route
    {
        FileLoadId id = 0;
        Op *op = nullptr;
        uint8 kind = 0; // 0=header 1=initial tail 2=refinement mip
        uint64 expected = 0;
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
        vk::Texture *texture = nullptr;
        vk::Texture2D *texture2d = nullptr;
        vk::TextureCube *texture_cube = nullptr;
        bool discovered = false;
        bool active = true;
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
        bool needs_refresh = false;
        bool lost = false;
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
        if (!op) return;
        op->phase = TextureMipStreamPhase::Failed;
        op->error = error;
        op->active = false;
        ++stats.strict_errors;
        if (op->task_id)
        {
            manager->CancelUpload(op->task_id);
            op->task_id = 0;
        }
        TextureAsset *asset = manager->ResolveTextureAsset(op->handle);
        const U8String path = asset ? ToU8String(asset->GetFilename()) : U8String();
        MLogErrorF(SceneModule, "[TextureMipStreaming] {} source={} detail={}",
                  GetTextureMipErrorName(error),
                  reinterpret_cast<const char *>(path.c_str()),
                  detail ? detail : "");
        if (asset)
        {
            AnsiString reason = ErrorDetail("Mip streaming strict asset error", error);
            asset->FailAsyncLoad(reason.c_str());
        }
    }

    bool TextureMipStreamer::SubmitRange(Op *op, uint64 offset, uint64 length, uint64 reserved_bytes, uint8 kind)
    {
        if (!op || !length || !manager) return false;
        LoadedFileManager *loader = manager->GetGraphicsContext()
            ? manager->GetGraphicsContext()->GetLoadedFileManager() : nullptr;
        if (!loader) return false;
        TextureAsset *asset = manager->ResolveTextureAsset(op->handle);
        if (!asset) return false;
        const OSString &filename = asset->GetFilename();
        if (filename.IsEmpty()) return false;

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
        route->id = id;
        route->op = op;
        route->kind = kind;
        route->expected = length;
        route->reserved = reserved_bytes;
        routes.Add(route);
        op->reserved_bytes += reserved_bytes;
        stats.reserved_bytes += reserved_bytes;
        ++stats.io_requests;
        return true;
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
        op->desired_dimension = op->policy.max_dimension;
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
        const uint64 reserved = route->reserved;
        for (int ri = routes.GetCount() - 1; ri >= 0; --ri) if (routes[ri] == route) { routes.Delete(ri,1); break; }
        delete route;
        if (kind == 0)
        {
            op->reserved_bytes = op->reserved_bytes > reserved ? op->reserved_bytes - reserved : 0;
            stats.reserved_bytes = stats.reserved_bytes > reserved ? stats.reserved_bytes - reserved : 0;
        }
        if (stopping) return;
        if (kind == 0) OnHeaderLoaded(op, file);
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
        if (kind == 0 || !op->sampleable)
            FailAsset(op, e, "ranged read rejected or source unsupported");
        else
        {
            op->active = false;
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
        if (kind == 0) op->phase = TextureMipStreamPhase::HeaderQueued;
        else if (!op->sampleable) op->phase = TextureMipStreamPhase::WaitingAllocation;
        else op->phase = TextureMipStreamPhase::Paused;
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
        if (!ok)
        {
            TextureMipError e = TextureMipError::InvalidChunk;
            if (!op->sampleable)
                self->FailAsset(op, e, "GPU mip upload failed/cancelled");
            else
            {
                op->active = false;
                op->phase = TextureMipStreamPhase::Paused;
                op->error = e;
                MLogWarningF(SceneModule, "[TextureMipStreaming] refinement GPU upload failed base={} keeping existing sampleable mips", base);
            }
            return;
        }
        self->stats.uploaded_bytes += bytes;
        op->uploaded_bytes += bytes;
        const bool initial = !op->sampleable;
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
        op->desired_dimension = desired_dimension ? desired_dimension : op->policy.max_dimension;
        if (op->desired_dimension > op->policy.max_dimension)
            op->desired_dimension = op->policy.max_dimension;
        op->active = active;
        return true;
    }

    bool TextureMipStreamer::ClearDemand(const hgl::TextureHandle &handle)
    {
        Op *op = EnsureOp(handle);
        if (!op) return false;
        op->active = false;
        return true;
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
        result.desired_target_mip = 0;
        result.io_bytes = op->io_bytes;
        result.uploaded_bytes = op->uploaded_bytes;
        result.active = op->active;
        return true;
    }

    void TextureMipStreamer::Schedule()
    {
        // 1. 仅对已证明上一帧 GPU 完成的视图发布描述符，不在录制中修改在飞视图。
        const uint64 serial = manager->GetRetireSubmitSerial();
        const uint64 proven = manager->GetProvenCompletedEpoch();
        for (int i = 0; i < operations.GetCount(); ++i)
        {
            Op *op = operations[i];
            if (!op->needs_refresh || !op->texture) continue;
            if (bindless && serial != 0 && proven >= serial)
            {
                bindless->RefreshRegisteredTexture(op->texture);
                op->needs_refresh = false;
            }
            else if (!bindless)
                op->needs_refresh = false;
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

        for (int i = 0; i < operations.GetCount(); ++i)
        {
            Op *op = operations[i];
            if (op->phase == TextureMipStreamPhase::Failed) continue;
            if (!manager->ResolveTextureAsset(op->handle))
            { op->lost = true; continue; }
            const bool has_io = has_route(op);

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
                    || stats.reserved_bytes + op->plan.initial_payload_bytes > budget.max_inflight_bytes)
                { FailAsset(op, TextureMipError::InvalidBudget, "initial tail exceeds configured hard byte budget"); continue; }
                if (++submitted_requests > budget.max_requests_per_frame)
                { continue; }
                if (SubmitRange(op, tail_offset, op->plan.initial_payload_bytes, op->plan.initial_payload_bytes, 1))
                    op->phase = TextureMipStreamPhase::TailReading;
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
                    if (op->resident_base == 0) { op->payload.Clear(); op->payload_ready = false; continue; }
                    base = op->resident_base - 1;
                    count = 1;
                    const uint32 src = op->plan.base_source_mip + base;
                    sw = op->layout.levels[src].width;
                    sh = op->layout.levels[src].height;
                    face_bytes = (uint32)op->layout.levels[src].face_bytes;
                }
                op->upload_base_mip = base;
                op->upload_mip_count = count;
                op->upload_bytes = bytes;
                const uint64 id = manager->UploadTextureMipRange(op->texture, op->payload.GetData(), bytes,
                    base, count, op->priority <= 0.5f ? UploadPriority::High : UploadPriority::Normal,
                    &TextureMipStreamer::OnUploadFinished, this, sw, sh, face_bytes,
                    0, op->layout.faces);
                if (!id)
                {
                    if (!op->sampleable) FailAsset(op, TextureMipError::InvalidChunk, "GPU mip upload refused");
                    else { op->phase = TextureMipStreamPhase::Paused; op->error = TextureMipError::InvalidChunk; }
                    op->payload.Clear(); op->payload_ready = false;
                    continue;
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
            const uint32 next = op->resident_base - 1;
            const uint32 src = op->plan.base_source_mip + next;
            const uint64 bytes = op->layout.levels[src].stored_bytes;
            if (bytes > budget.io_bytes_per_frame || bytes > budget.max_inflight_bytes)
            {
                op->active = false;
                op->phase = TextureMipStreamPhase::Paused;
                op->error = TextureMipError::InvalidBudget;
                MLogWarningF(SceneModule, "[TextureMipStreaming] mip {} bytes exceeds hard budget; refinement paused at base={}", next, op->resident_base);
                continue;
            }
            if (stats.frame_io_bytes + bytes > budget.io_bytes_per_frame
                || stats.reserved_bytes + bytes > budget.max_inflight_bytes
                || submitted_requests >= budget.max_requests_per_frame)
            { op->phase = TextureMipStreamPhase::Refining; continue; }
            ++submitted_requests;
            if (SubmitRange(op, op->layout.levels[src].file_offset, bytes, bytes, 2))
            {
                stats.frame_io_bytes += bytes;
                op->phase = TextureMipStreamPhase::Refining;
            }
            else
            {
                op->phase = TextureMipStreamPhase::Paused;
                op->error = TextureMipError::UnsupportedSourceRange;
                MLogWarningF(SceneModule, "[TextureMipStreaming] refinement range rejected; kept sampleable mip base={}", op->resident_base);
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
        for (int i = 0; i < operations.GetCount(); ++i)
        {
            operations[i]->payload.Clear();
            operations[i]->payload_ready = false;
            operations[i]->needs_refresh = false;
        }
        stats.reserved_bytes = 0;
    }
}

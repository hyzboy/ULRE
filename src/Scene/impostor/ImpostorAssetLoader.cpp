#include<hgl/scene/impostor/ImpostorAssetLoader.h>

#include<hgl/asset/AssetURI.h>
#include<hgl/asset/generated/TextureArraySerialize.gen.h>
#include<hgl/io/InputStream.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/scene/assets/TextureArraySpec.h>
#include<hgl/scene/assets/TextureURI.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/texture/TextureLoader.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/sync/Atomic.h>
#include<hgl/type/ValueArray.h>
#include<hgl/render/vulkan/VKTexture.h>

namespace hgl::scene::impostor
{
    namespace
    {
        hgl::atom<uint64_t> g_next_snapshot_serial{ 1u };
        hgl::atom<uint64_t> g_next_atlas_serial{ 1u };

        bool ReadAssetBytes(const AnsiString &uri, const hgl::asset::AssetType type,
                            ValueArray<uint8_t> &out,
                            ImpostorStatusReason &reason, AnsiString &error)
        {
            out.Clear();
            AnsiString io_error;
            io::InputStream *stream = OpenAssetInputStream(
                ToOSString(uri.c_str()), type, &io_error);
            if (!stream)
            {
                reason = ImpostorStatusReason::ResourceNotReady;
                error = io_error.IsEmpty() ? AnsiString("impostor asset stream unavailable") : io_error;
                return false;
            }
            const int64 known_size = stream->CanSize() ? stream->GetSize() : -1;
            bool read_ok = true;
            if (known_size > 0 && known_size <= 64ll * 1024ll * 1024ll)
            {
                out.Resize(static_cast<int>(known_size));
                read_ok = stream->Read(out.GetData(), known_size) == known_size;
            }
            else if (known_size > 64ll * 1024ll * 1024ll)
                read_ok = false;
            else
            {
                uint8_t chunk[8192];
                for (;;)
                {
                    const int64 got = stream->Read(chunk, static_cast<int64>(sizeof(chunk)));
                    if (got < 0)
                    {
                        read_ok = false;
                        break;
                    }
                    if (got == 0)
                        break;
                    out.Add(chunk, static_cast<int>(got));
                    if (out.GetCount() > 64 * 1024 * 1024)
                    {
                        read_ok = false;
                        break;
                    }
                }
            }
            delete stream;
            if (!read_ok || out.GetCount() == 0)
            {
                reason = ImpostorStatusReason::ResourceNotReady;
                error = "cannot read asset bytes";
                return false;
            }
            return true;
        }

        bool FindBakedChannel(const ImpostorBakedData &baked, const ImpostorChannel channel,
                              const ImpostorBakedChannel *&out)
        {
            out = nullptr;
            for (int i = 0; i < baked.channels.GetCount(); ++i)
            {
                const ImpostorBakedChannel *ch = baked.channels[i];
                if (ch && ch->channel == channel)
                {
                    out = ch;
                    return true;
                }
            }
            return false;
        }
    }

    const char *GetImpostorAssetLoadStateName(const ImpostorAssetLoadState state) noexcept
    {
        switch (state)
        {
        case ImpostorAssetLoadState::Idle: return "idle";
        case ImpostorAssetLoadState::Loading: return "loading";
        case ImpostorAssetLoadState::Ready: return "ready";
        case ImpostorAssetLoadState::Failed: return "failed";
        case ImpostorAssetLoadState::Cancelled: return "cancelled";
        default: return "unknown";
        }
    }

    struct ImpostorAssetLoader::Impl
    {
        GraphicsContext *gc = nullptr;
        TextureManager *tm = nullptr;
        ImpostorBakedData baked;
        SharedPtr<ImpostorSnapshot> snapshot;
        TextureHandle handles[static_cast<uint32_t>(kImpostorChannelCount)];
        ImpostorChannel required[static_cast<uint32_t>(kImpostorChannelCount)];
        uint32_t required_count = 0u;
        uint32_t ready_count = 0u;
        ImpostorAssetLoadState state = ImpostorAssetLoadState::Idle;
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        AnsiString error;
        AnsiString asset_uri;

        void ResetHandles()
        {
            for (uint32_t i = 0u; i < static_cast<uint32_t>(kImpostorChannelCount); ++i)
                handles[i] = TextureHandle();
            required_count = 0u;
            ready_count = 0u;
            for (uint32_t i = 0u; i < static_cast<uint32_t>(kImpostorChannelCount); ++i)
                required[i] = ImpostorChannel::ShadedColor;
        }

        void ResetAll()
        {
            snapshot = nullptr;
            baked = ImpostorBakedData();
            asset_uri.Clear();
            error.Clear();
            reason = ImpostorStatusReason::None;
            state = ImpostorAssetLoadState::Idle;
            ResetHandles();
        }

        bool Fail(const ImpostorStatusReason why, const AnsiString &message)
        {
            state = ImpostorAssetLoadState::Failed;
            reason = why;
            error = message;
            snapshot = nullptr;
            for (uint32_t i = 0u; i < static_cast<uint32_t>(kImpostorChannelCount); ++i)
                handles[i] = TextureHandle();
            required_count = 0u;
            ready_count = 0u;
            return false;
        }

        bool CheckChannelContract(const ImpostorBakedChannel &ch,
                                  const TextureArraySpec &spec,
                                  AnsiString &why) const
        {
            if (spec.schema != kTextureArraySpecSchema)
            {
                why = "channel array schema mismatch";
                return false;
            }
            if (spec.id != ch.array_guid)
            {
                why = "channel array id/GUID mismatch";
                return false;
            }
            if (spec.width != ch.width || spec.height != ch.height)
            {
                why = "channel array dimensions mismatch";
                return false;
            }
            if (spec.format != ch.format)
            {
                why = "channel array format mismatch";
                return false;
            }
            if (spec.mipmaps != ch.mipmaps || spec.mip_policy != ch.mip_policy)
            {
                why = "channel array mip contract mismatch";
                return false;
            }
            if (spec.layers.GetCount() != ch.layer_count
             || spec.layers.GetCount() != ch.layers.GetCount())
            {
                why = "channel array layer count/order mismatch";
                return false;
            }
            for (int l = 0; l < spec.layers.GetCount(); ++l)
            {
                const TextureArrayLayerSpec *layer = spec.layers[l];
                if (!layer || !ch.layers[l] || layer->guid != ch.layers[l]->guid)
                {
                    why = "channel array layer GUID/order mismatch";
                    return false;
                }
            }
            return true;
        }

        bool BuildSnapshotMetadata(const ImpostorBakedData &data)
        {
            ImpostorSnapshot *snap = new ImpostorSnapshot();
            snap->snapshot_id = g_next_snapshot_serial.fetch_add(1u);
            snap->job_id = snap->snapshot_id;
            snap->owner = tm;
            snap->borrowed_channels = true;

            ImpostorGenerateSpec spec;
            spec.schema = kImpostorSpecSchema;
            spec.name = data.name;
            spec.mode = data.mode;
            spec.depth = data.depth;
            spec.material_policy = data.material_policy;
            spec.views.distribution = data.view_distribution;
            spec.views.azimuth_count = data.azimuth_count;
            spec.views.elevation_count = data.elevation_count;
            spec.views.base_elevation_deg = data.base_elevation_deg;
            spec.views.min_elevation_deg = data.min_elevation_deg;
            spec.views.max_elevation_deg = data.max_elevation_deg;
            spec.width = data.width;
            spec.height = data.height;
            spec.alpha_cutoff = data.alpha_cutoff;
            spec.light_direction[0] = data.light_direction.x;
            spec.light_direction[1] = data.light_direction.y;
            spec.light_direction[2] = data.light_direction.z;
            spec.light_color[0] = data.light_color.x;
            spec.light_color[1] = data.light_color.y;
            spec.light_color[2] = data.light_color.z;
            spec.ambient_color[0] = data.ambient_color.x;
            spec.ambient_color[1] = data.ambient_color.y;
            spec.ambient_color[2] = data.ambient_color.z;

            snap->spec = spec;
            snap->unit = data.schema == kImpostorAssetLegacySchema ? AnsiString("legacy") : data.unit;
            snap->anchor = data.schema == kImpostorAssetLegacySchema
                ? glm::vec3(0.0f) : glm::vec3(data.anchor.x, data.anchor.y, data.anchor.z);
            snap->layout.spec = spec.views;
            snap->layout.ring_count = data.ring_count;
            snap->layout.views.Reserve(data.views.GetCount());
            snap->framings.Reserve(data.views.GetCount());
            for (int i = 0; i < data.views.GetCount(); ++i)
            {
                const ImpostorViewRecord &record = data.views[i];
                ImpostorCaptureView view;
                view.layer = record.layer;
                view.azimuth_index = record.azimuth_index;
                view.elevation_index = record.elevation_index;
                view.pole = record.pole;
                view.azimuth_rad = record.azimuth_rad;
                view.elevation_rad = record.elevation_rad;
                view.direction = glm::vec3(record.direction.x, record.direction.y, record.direction.z);
                view.right = glm::vec3(record.right.x, record.right.y, record.right.z);
                view.up = glm::vec3(record.up.x, record.up.y, record.up.z);
                snap->layout.views.Add(view);

                ImpostorViewFraming framing;
                framing.center = glm::vec3(record.center.x, record.center.y, record.center.z);
                framing.half_extent = record.half_extent;
                framing.depth_min = record.depth_min;
                framing.depth_max = record.depth_max;
                snap->framings.Add(framing);
                snap->view_states.Add(ImpostorViewState::Ready);
            }
            snap->bounds.min = glm::vec3(data.bounds_min.x, data.bounds_min.y, data.bounds_min.z);
            snap->bounds.max = glm::vec3(data.bounds_max.x, data.bounds_max.y, data.bounds_max.z);
            snap->resolved_model_path.Clear();
            snapshot = SharedPtr<ImpostorSnapshot>(snap);
            return true;
        }

        bool ResolveRequiredChannels()
        {
            required_count = static_cast<uint32_t>(
                GetRequiredImpostorChannels(baked.mode, baked.depth, required));
            if (required_count == 0u
             || static_cast<int>(required_count) != baked.channels.GetCount())
                return false;
            for (uint32_t r = 0u; r < required_count; ++r)
            {
                const ImpostorBakedChannel *ch = nullptr;
                if (!FindBakedChannel(baked, required[r], ch) || !ch)
                    return false;
            }
            return true;
        }

        bool BeginChannelHandles(const AnsiString &pack_name)
        {
            for (uint32_t r = 0u; r < required_count; ++r)
            {
                const ImpostorBakedChannel *ch = nullptr;
                if (!FindBakedChannel(baked, required[r], ch) || !ch)
                {
                    error = "required baked channel descriptor missing";
                    return false;
                }
                if (ch->storage == ImpostorStorageKind::Atlas2D)
                    continue;
                AnsiString uri_text = "texarray:pack(";
                uri_text += pack_name;
                uri_text += "):id:";
                uri_text += ch->array_guid;
                const TextureURI array_uri = TextureURI::Parse(ToOSString(uri_text.c_str()));
                if (!array_uri.IsValid() || !array_uri.IsTextureArray())
                {
                    error = "cannot build channel texture array URI";
                    return false;
                }
                TextureArraySpec array_spec;
                TextureArraySpecParseError parse_error;
                if (!LoadTextureArraySpec(array_uri, array_spec, &parse_error))
                {
                    state = ImpostorAssetLoadState::Failed;
                    reason = ImpostorStatusReason::ResourceNotReady;
                    error = AnsiString("channel array spec unavailable: ") + parse_error.Format();
                    return false;
                }
                AnsiString why;
                if (!CheckChannelContract(*ch, array_spec, why))
                {
                    state = ImpostorAssetLoadState::Failed;
                    reason = ImpostorStatusReason::InvalidSpec;
                    error = why;
                    return false;
                }
                TextureHandle handle = tm->GetOrCreateTextureArrayAsset(array_uri);
                if (!handle.IsValid())
                {
                    state = ImpostorAssetLoadState::Failed;
                    reason = ImpostorStatusReason::ResourceNotReady;
                    error = "channel texture array handle registration failed";
                    return false;
                }
                handles[static_cast<uint32_t>(required[r])] = handle;
            }
            return true;
        }

        bool BuildAtlasChannels(const AnsiString &pack_name)
        {
            for (uint32_t r = 0u; r < required_count; ++r)
            {
                const ImpostorChannel channel = required[r];
                const ImpostorBakedChannel *ch = nullptr;
                if (!FindBakedChannel(baked, channel, ch) || !ch)
                {
                    reason = ImpostorStatusReason::InvalidSpec;
                    error = "required baked atlas channel missing";
                    return false;
                }
                if (ch->storage != ImpostorStorageKind::Atlas2D)
                    continue;
                const uint32_t view_count = ch->layer_count;
                if (view_count == 0u || ch->atlas_columns == 0u || ch->atlas_rows == 0u
                 || static_cast<uint64_t>(ch->atlas_columns) * ch->atlas_rows < view_count
                 || ch->width == 0u || ch->height == 0u || ch->format != "RGBA8UN")
                {
                    reason = ImpostorStatusReason::InvalidSpec;
                    error = "baked atlas channel descriptor invalid";
                    return false;
                }
                AnsiString uri_text = "tex2d:pack(";
                uri_text += pack_name;
                uri_text += "):id:";
                uri_text += ch->array_guid;
                ValueArray<uint8_t> atlas_bytes;
                ImpostorStatusReason read_reason = ImpostorStatusReason::None;
                AnsiString read_error;
                if (!ReadAssetBytes(uri_text, hgl::asset::AssetType::Texture,
                                    atlas_bytes, read_reason, read_error))
                {
                    reason = read_reason;
                    error = AnsiString("atlas texture unavailable: ") + read_error;
                    return false;
                }
                TextureFileHeader header{};
                VkFormat format = VK_FORMAT_UNDEFINED;
                uint32 zero_bytes = 0u, total_bytes = 0u;
                const uint64_t full_width = static_cast<uint64_t>(ch->width) * ch->atlas_columns;
                const uint64_t full_height = static_cast<uint64_t>(ch->height) * ch->atlas_rows;
                if (!DecodeTexture2DFromFileBytes(atlas_bytes.GetData(), atlas_bytes.GetCount(),
                        header, format, zero_bytes, total_bytes)
                 || header.layers != 1u || header.mipmaps < 1u
                 || header.width != full_width || header.height != full_height
                 || format != PF_RGBA8UN)
                {
                    reason = ImpostorStatusReason::InvalidSpec;
                    error = "atlas texture dimensions/format/layers do not match baked contract";
                    return false;
                }
                const int cell_w = static_cast<int>(ch->width);
                const int cell_h = static_cast<int>(ch->height);
                const int layers = static_cast<int>(view_count);
                ValueArray<uint8_t> repacked;
                repacked.Resize(layers * cell_w * cell_h * 4);
                if (!repacked.GetData()
                 || static_cast<uint64_t>(zero_bytes) < full_width * full_height * 4u
                 || static_cast<uint64_t>(atlas_bytes.GetCount())
                    < static_cast<uint64_t>(TextureFileHeaderLength) + zero_bytes)
                {
                    reason = ImpostorStatusReason::InvalidSpec;
                    error = "atlas texture base mip is incomplete";
                    return false;
                }
                const uint8_t *src = atlas_bytes.GetData() + TextureFileHeaderLength;
                const size_t src_stride = static_cast<size_t>(full_width) * 4u;
                uint8_t *dst = repacked.GetData();
                for (int layer = 0; layer < layers; ++layer)
                {
                    const int col = layer % static_cast<int>(ch->atlas_columns);
                    const int row = layer / static_cast<int>(ch->atlas_columns);
                    for (int y = 0; y < cell_h; ++y)
                    {
                        const uint8_t *src_row = src
                            + static_cast<size_t>(row * cell_h + y) * src_stride
                            + static_cast<size_t>(col * cell_w) * 4u;
                        memcpy(dst + (static_cast<size_t>(layer) * cell_h + y) * cell_w * 4u,
                               src_row, static_cast<size_t>(cell_w) * 4u);
                    }
                }
                AnsiString array_name = "ImpostorAtlas_";
                array_name += baked.name;
                array_name += "_";
                array_name += AnsiString::numberOf(static_cast<int>(channel));
                array_name += "_";
                array_name += AnsiString::numberOf(static_cast<int>(g_next_atlas_serial.fetch_add(1u)));
                ::hgl::render::vulkan::Texture2DArray *array = tm->CreateTexture2DArray(
                    array_name, ch->width, ch->height, view_count, PF_RGBA8UN, 1u);
                if (!array)
                {
                    reason = ImpostorStatusReason::ResourceNotReady;
                    error = "cannot create repacked atlas texture array";
                    return false;
                }
                ::hgl::render::vulkan::TextureOwner *texture_owner = tm;
                ::hgl::render::vulkan::BufferAutoDelete<::hgl::render::vulkan::Buffer> staging(
                    tm->CreateTransferSourceBuffer(repacked.GetCount(), repacked.GetData()));
                RectScope2ui scope;
                scope.Width = ch->width;
                scope.Height = ch->height;
                const bool submitted = staging
                    && tm->ChangeTexture2DArray(array, staging, scope, 0u, view_count,
                        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
                const bool uploaded = submitted && tm->WaitTextureQueue();
                if (!uploaded)
                {
                    texture_owner->DestroyOwnedTexture(array);
                    reason = ImpostorStatusReason::GpuFailed;
                    error = "atlas texture array upload failed";
                    return false;
                }
                array->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                const uint32_t c = static_cast<uint32_t>(channel);
                snapshot->channels[c] = array;
                snapshot->owned_channels[c] = true;
            }
            return true;
        }

        ImpostorAssetLoadState Poll()
        {
            if (state != ImpostorAssetLoadState::Loading)
                return state;
            if (!tm || !snapshot)
            {
                Fail(ImpostorStatusReason::ResourceNotReady, "texture manager or snapshot missing");
                return state;
            }
            uint32_t ready = 0u;
            for (uint32_t r = 0u; r < required_count; ++r)
            {
                const ImpostorChannel channel = required[r];
                const uint32_t c = static_cast<uint32_t>(channel);
                if (snapshot->owned_channels[c])
                {
                    if (!snapshot->channels[c])
                    {
                        Fail(ImpostorStatusReason::ResourceNotReady, "owned atlas channel texture missing");
                        return state;
                    }
                    ++ready;
                    continue;
                }
                const TextureHandle handle = handles[c];
                if (!handle.IsValid())
                {
                    Fail(ImpostorStatusReason::ResourceNotReady, "required channel handle invalid");
                    return state;
                }
                TextureAsset *asset = tm->ResolveTextureAsset(handle);
                if (!asset)
                {
                    Fail(ImpostorStatusReason::ResourceNotReady, "required channel asset handle stale");
                    return state;
                }
                const PayloadState payload = asset->GetPayloadState();
                if (payload == PayloadState::LoadFailed || payload == PayloadState::Disposed)
                {
                    Fail(ImpostorStatusReason::ResourceNotReady,
                         "required channel texture array failed to load");
                    return state;
                }
                if (!asset->IsReady() || !asset->GetTexture())
                    continue;
                ::hgl::render::vulkan::Texture2DArray *tex = static_cast<::hgl::render::vulkan::Texture2DArray *>(asset->GetTexture());
                const ImpostorBakedChannel *ch = nullptr;
                if (!FindBakedChannel(baked, channel, ch) || !ch)
                {
                    Fail(ImpostorStatusReason::InvalidSpec, "baked channel descriptor missing");
                    return state;
                }
                if (tex->GetWidth() != ch->width || tex->GetHeight() != ch->height
                 || tex->GetLayer() != ch->layer_count
                 || tex->GetMipLevel() != ch->mipmaps
                 || tex->GetFormat() == VK_FORMAT_UNDEFINED)
                {
                    Fail(ImpostorStatusReason::InvalidSpec,
                         "loaded channel texture array metadata mismatch");
                    return state;
                }
                if (!snapshot->channel_shares[c].IsValid())
                    tm->AcquireTextureShare(handle, snapshot->channel_shares[c]);
                snapshot->channels[c] = tex;
                ++ready;
            }
            ready_count = ready;
            if (ready < required_count)
                return state;
            if (!snapshot->IsValid())
            {
                Fail(ImpostorStatusReason::InvalidSpec, "baked impostor snapshot validation failed");
                return state;
            }
            state = ImpostorAssetLoadState::Ready;
            reason = ImpostorStatusReason::None;
            error.Clear();
            return state;
        }
    };

    ImpostorAssetLoader::ImpostorAssetLoader(GraphicsContext *graphics)
        : impl_(new Impl())
    {
        impl_->gc = graphics;
        impl_->tm = graphics ? graphics->GetTextureManager() : nullptr;
        impl_->ResetHandles();
    }

    ImpostorAssetLoader::~ImpostorAssetLoader()
    {
        Shutdown();
    }

    void ImpostorAssetLoader::Cancel()
    {
        if (impl_->state != ImpostorAssetLoadState::Loading)
            return;
        impl_->state = ImpostorAssetLoadState::Cancelled;
        impl_->reason = ImpostorStatusReason::Cancelled;
        impl_->error = "impostor asset load cancelled";
        impl_->snapshot = nullptr;
        impl_->ResetHandles();
    }

    void ImpostorAssetLoader::Shutdown()
    {
        if (impl_->state == ImpostorAssetLoadState::Loading)
        {
            impl_->state = ImpostorAssetLoadState::Cancelled;
            impl_->reason = ImpostorStatusReason::Cancelled;
        }
        impl_->ResetAll();
    }

    bool ImpostorAssetLoader::Start(const AnsiString &asset_uri)
    {
        Shutdown();
        impl_->asset_uri = asset_uri;
        impl_->state = ImpostorAssetLoadState::Loading;
        impl_->reason = ImpostorStatusReason::None;
        impl_->error.Clear();

        if (!impl_->gc || !impl_->tm)
            return impl_->Fail(ImpostorStatusReason::ResourceNotReady,
                               "graphics context or texture manager unavailable");
        if (asset_uri.IsEmpty())
            return impl_->Fail(ImpostorStatusReason::InvalidSpec, "impostor asset URI is empty");

        const hgl::asset::AssetURI parsed = hgl::asset::AssetURI::Parse(
            ToOSString(asset_uri.c_str()), hgl::asset::AssetType::Impostor);
        if (!parsed.IsMounted())
            return impl_->Fail(ImpostorStatusReason::InvalidSpec,
                               "baked impostor asset URI must be pack-mounted");

        ValueArray<uint8_t> bytes;
        ImpostorStatusReason read_reason = ImpostorStatusReason::None;
        AnsiString read_error;
        if (!ReadAssetBytes(asset_uri, hgl::asset::AssetType::Impostor,
                            bytes, read_reason, read_error))
            return impl_->Fail(read_reason, read_error);

        ImpostorBakedData data;
        if (!DecodeImpostorBakedData(bytes.GetData(), static_cast<size_t>(bytes.GetCount()),
                                     data, &impl_->error))
            return impl_->Fail(ImpostorStatusReason::InvalidSpec, impl_->error);
        impl_->baked = static_cast<ImpostorBakedData &&>(data);

        if (!impl_->ResolveRequiredChannels())
            return impl_->Fail(ImpostorStatusReason::InvalidSpec,
                               "baked impostor required channel descriptors invalid");
        if (!impl_->BeginChannelHandles(parsed.pack_name))
        {
            if (impl_->state == ImpostorAssetLoadState::Failed)
                return false;
            return impl_->Fail(ImpostorStatusReason::InvalidSpec, impl_->error);
        }
        if (!impl_->BuildSnapshotMetadata(impl_->baked))
            return impl_->Fail(ImpostorStatusReason::InvalidSpec,
                               "cannot build impostor snapshot metadata");
        if (!impl_->BuildAtlasChannels(parsed.pack_name))
            return impl_->Fail(impl_->reason == ImpostorStatusReason::None
                             ? ImpostorStatusReason::ResourceNotReady : impl_->reason,
                               impl_->error);
        return true;
    }

    ImpostorAssetLoadState ImpostorAssetLoader::Update()
    {
        return impl_->Poll();
    }

    ImpostorAssetLoadState ImpostorAssetLoader::GetState() const
    {
        return impl_->state;
    }

    ImpostorStatusReason ImpostorAssetLoader::GetReason() const
    {
        return impl_->reason;
    }

    const AnsiString &ImpostorAssetLoader::GetError() const
    {
        return impl_->error;
    }

    uint32_t ImpostorAssetLoader::GetReadyChannelCount() const
    {
        return impl_->ready_count;
    }

    uint32_t ImpostorAssetLoader::GetRequiredChannelCount() const
    {
        return impl_->required_count;
    }

    const ImpostorBakedData &ImpostorAssetLoader::GetAssetData() const
    {
        return impl_->baked;
    }

    SharedPtr<ImpostorSnapshot> ImpostorAssetLoader::GetSnapshot() const
    {
        return impl_->state == ImpostorAssetLoadState::Ready ? impl_->snapshot : SharedPtr<ImpostorSnapshot>();
    }
}

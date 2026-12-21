#include<hgl/scene/impostor/ImpostorSourceRegistry.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/util/hash/FNV1a.h>

#include<cstdint>
#include<cstring>

namespace hgl::scene::impostor
{
    namespace
    {
        bool NormalizeRequest(const ImpostorSharedSourceRequest &request,
                              ImpostorSharedSourceKind &out_kind,
                              SharedPtr<ImpostorSnapshot> &out_snapshot,
                              AnsiString &out_uri,
                              ImpostorJobRequest &out_generate,
                              ImpostorSharedSourceReason &out_reason)
        {
            out_kind = request.kind;
            out_snapshot = nullptr;
            out_uri.Clear();
            out_generate = ImpostorJobRequest{};
            out_reason = ImpostorSharedSourceReason::None;
            switch (request.kind)
            {
            case ImpostorSharedSourceKind::PreResolvedSnapshot:
                if (!request.snapshot || request.snapshot->snapshot_id == 0u
                 || request.snapshot->job_id == 0u)
                {
                    out_reason = ImpostorSharedSourceReason::InvalidSnapshot;
                    return false;
                }
                out_snapshot = request.snapshot;
                return true;

            case ImpostorSharedSourceKind::BakedAssetUri:
                if (request.asset_uri.IsEmpty())
                {
                    out_reason = ImpostorSharedSourceReason::MissingAssetUri;
                    return false;
                }
                out_uri = request.asset_uri;
                return true;

            case ImpostorSharedSourceKind::AutoGenerate:
            {
                const int proxy_count = request.generate.proxies
                    ? request.generate.proxies->GetCount() : 0;
                if (request.generate.model_uri.IsEmpty() && proxy_count == 0)
                {
                    out_reason = ImpostorSharedSourceReason::InvalidGenerateRequest;
                    return false;
                }
                out_generate = request.generate;
                out_generate.spec.strategy = ImpostorGenerationStrategy::OnDemand;
                return true;
            }

            default:
                out_reason = ImpostorSharedSourceReason::UnsupportedKind;
                return false;
            }
        }

        uint64_t ComputeIndexKey(const ImpostorSharedSourceKind kind,
                                 const SharedPtr<ImpostorSnapshot> &snapshot,
                                 const AnsiString &uri,
                                 const ImpostorJobRequest &generate)
        {
            hgl::hash::FNV1aHasher64 h;
            h << static_cast<uint8_t>(kind);
            switch (kind)
            {
            case ImpostorSharedSourceKind::PreResolvedSnapshot:
                h << static_cast<uint64_t>(reinterpret_cast<uintptr_t>(snapshot.get()))
                  << snapshot->job_id << snapshot->snapshot_id;
                break;
            case ImpostorSharedSourceKind::BakedAssetUri:
                h.AppendBytes(uri.c_str(), static_cast<size_t>(uri.Length()));
                break;
            case ImpostorSharedSourceKind::AutoGenerate:
                h << ImpostorJobManager::ComputeRequestSourceIndexKey(generate);
                break;
            default:
                break;
            }
            return h.Result();
        }

        bool SameIdentity(const ImpostorSharedSourceRecord &record,
                          const ImpostorSharedSourceKind kind,
                          const SharedPtr<ImpostorSnapshot> &snapshot,
                          const AnsiString &uri,
                          const ImpostorJobRequest &generate)
        {
            if (record.kind != kind)
                return false;
            switch (kind)
            {
            case ImpostorSharedSourceKind::PreResolvedSnapshot:
                return record.snapshot.get() == snapshot.get()
                    && record.snapshot->job_id == snapshot->job_id
                    && record.snapshot->snapshot_id == snapshot->snapshot_id;
            case ImpostorSharedSourceKind::BakedAssetUri:
                return record.asset_uri == uri;
            case ImpostorSharedSourceKind::AutoGenerate:
                return ImpostorJobManager::IsSameSourceRequest(record.generate, generate);
            default:
                return false;
            }
        }
    }

    struct ImpostorSourceRegistry::Impl
    {
        const GraphicsContext *owner = nullptr;
        uint64_t next_shared_id = 1u;
        ManagedArray<ImpostorSharedSourceRecord> records;
    };

    ImpostorSourceRegistry::ImpostorSourceRegistry(const GraphicsContext *owner)
        : impl_(new Impl())
    {
        impl_->owner = owner;
    }

    ImpostorSourceRegistry::~ImpostorSourceRegistry()
    {
    }

    void ImpostorSourceRegistry::Clear()
    {
        if (!impl_)
            return;
        for (int i = 0; i < impl_->records.GetCount(); ++i)
        {
            ImpostorSharedSourceRecord *record = impl_->records[i];
            if (!record)
                continue;
            record->published_snapshot = nullptr;
            record->snapshot = nullptr;
            record->asset_uri.Clear();
            record->generate = ImpostorJobRequest{};
        }
        impl_->records.ClearAndDeallocate();
    }

    uint64_t ImpostorSourceRegistry::FindOrRegister(const ImpostorSharedSourceRequest &request,
                                                    ImpostorSharedSourceReason *out_reason)
    {
        if (out_reason)
            *out_reason = ImpostorSharedSourceReason::None;
        if (!impl_ || !impl_->owner)
        {
            if (out_reason)
                *out_reason = ImpostorSharedSourceReason::InvalidOwner;
            return 0u;
        }

        ImpostorSharedSourceKind kind = ImpostorSharedSourceKind::AutoGenerate;
        SharedPtr<ImpostorSnapshot> snapshot;
        AnsiString uri;
        ImpostorJobRequest generate;
        ImpostorSharedSourceReason reason = ImpostorSharedSourceReason::None;
        if (!NormalizeRequest(request, kind, snapshot, uri, generate, reason))
        {
            if (out_reason)
                *out_reason = reason;
            return 0u;
        }

        const uint64_t index_key = ComputeIndexKey(kind, snapshot, uri, generate);
        for (int i = 0; i < impl_->records.GetCount(); ++i)
        {
            ImpostorSharedSourceRecord *record = impl_->records[i];
            if (!record || record->index_key != index_key)
                continue;
            if (SameIdentity(*record, kind, snapshot, uri, generate))
                return record->shared_id;
        }

        ImpostorSharedSourceRecord *record = impl_->records.Create();
        record->shared_id = impl_->next_shared_id++;
        record->owner = impl_->owner;
        record->kind = kind;
        record->index_key = index_key;
        record->snapshot = snapshot;
        record->asset_uri = uri;
        record->generate = generate;
        return record->shared_id;
    }

    const ImpostorSharedSourceRecord *ImpostorSourceRegistry::Find(const uint64_t shared_id) const
    {
        if (!impl_ || shared_id == 0u)
            return nullptr;
        for (int i = 0; i < impl_->records.GetCount(); ++i)
        {
            const ImpostorSharedSourceRecord *record = impl_->records[i];
            if (record && record->shared_id == shared_id)
                return record;
        }
        return nullptr;
    }

    bool ImpostorSourceRegistry::MatchesRequest(const uint64_t shared_id,
                                                const ImpostorSharedSourceRequest &request) const
    {
        const ImpostorSharedSourceRecord *record = Find(shared_id);
        if (!record)
            return false;
        ImpostorSharedSourceKind kind = ImpostorSharedSourceKind::AutoGenerate;
        SharedPtr<ImpostorSnapshot> snapshot;
        AnsiString uri;
        ImpostorJobRequest generate;
        ImpostorSharedSourceReason reason = ImpostorSharedSourceReason::None;
        if (!NormalizeRequest(request, kind, snapshot, uri, generate, reason))
            return false;
        return SameIdentity(*record, kind, snapshot, uri, generate);
    }

    namespace
    {
        ImpostorSharedSourceRecord *FindMutable(ManagedArray<ImpostorSharedSourceRecord> &records,
                                                const uint64_t shared_id)
        {
            if (shared_id == 0u)
                return nullptr;
            for (int i = 0; i < records.GetCount(); ++i)
            {
                ImpostorSharedSourceRecord *record = records[i];
                if (record && record->shared_id == shared_id)
                    return record;
            }
            return nullptr;
        }
    }

    bool ImpostorSourceRegistry::PublishSnapshot(const uint64_t shared_id,
                                                 const SharedPtr<ImpostorSnapshot> &snapshot)
    {
        if (!impl_ || !snapshot || snapshot->snapshot_id == 0u || snapshot->job_id == 0u)
            return false;
        ImpostorSharedSourceRecord *record = FindMutable(impl_->records, shared_id);
        if (!record)
            return false;
        if (record->kind == ImpostorSharedSourceKind::PreResolvedSnapshot)
            return false;
        if (record->published_snapshot.get() == snapshot.get()
         && record->published_snapshot->snapshot_id == snapshot->snapshot_id
         && record->published_snapshot->job_id == snapshot->job_id)
            return true;
        record->published_snapshot = snapshot;
        ++record->snapshot_generation;
        return true;
    }

    SharedPtr<ImpostorSnapshot> ImpostorSourceRegistry::AcquireSnapshot(
        const uint64_t shared_id, uint64_t *out_generation) const
    {
        if (out_generation)
            *out_generation = 0u;
        if (!impl_ || shared_id == 0u)
            return SharedPtr<ImpostorSnapshot>();
        for (int i = 0; i < impl_->records.GetCount(); ++i)
        {
            const ImpostorSharedSourceRecord *record = impl_->records[i];
            if (!record || record->shared_id != shared_id)
                continue;
            if (out_generation)
                *out_generation = record->snapshot_generation;
            return record->published_snapshot;
        }
        return SharedPtr<ImpostorSnapshot>();
    }

    bool ImpostorSourceRegistry::IsSnapshotGenerationCurrent(const uint64_t shared_id,
                                                             const uint64_t generation) const
    {
        if (generation == 0u || !impl_)
            return false;
        for (int i = 0; i < impl_->records.GetCount(); ++i)
        {
            const ImpostorSharedSourceRecord *record = impl_->records[i];
            if (!record || record->shared_id != shared_id)
                continue;
            return record->snapshot_generation == generation
                && record->published_snapshot.get() != nullptr;
        }
        return false;
    }

    uint32_t ImpostorSourceRegistry::GetSourceCount() const
    {
        return impl_ ? static_cast<uint32_t>(impl_->records.GetCount()) : 0u;
    }

    const GraphicsContext *ImpostorSourceRegistry::GetOwner() const
    {
        return impl_ ? impl_->owner : nullptr;
    }
}

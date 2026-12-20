#include<hgl/scene/impostor/ImpostorSourceRegistry.h>
#include<hgl/scene/core/GraphicsContext.h>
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

    uint32_t ImpostorSourceRegistry::GetSourceCount() const
    {
        return impl_ ? static_cast<uint32_t>(impl_->records.GetCount()) : 0u;
    }

    const GraphicsContext *ImpostorSourceRegistry::GetOwner() const
    {
        return impl_ ? impl_->owner : nullptr;
    }
}

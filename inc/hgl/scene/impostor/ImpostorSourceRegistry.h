#pragma once

#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>

namespace hgl::scene { class GraphicsContext; }

namespace hgl::scene::impostor
{
    enum class ImpostorSharedSourceKind : uint8_t
    {
        PreResolvedSnapshot = 0,
        BakedAssetUri,
        AutoGenerate,
    };

    enum class ImpostorSharedSourceReason : uint8_t
    {
        None = 0,
        InvalidOwner,
        UnsupportedKind,
        InvalidSnapshot,
        MissingAssetUri,
        InvalidGenerateRequest,
    };

    struct ImpostorSharedSourceRequest
    {
        ImpostorSharedSourceKind kind = ImpostorSharedSourceKind::AutoGenerate;
        SharedPtr<ImpostorSnapshot> snapshot;
        AnsiString asset_uri;
        ImpostorJobRequest generate;
    };

    struct ImpostorSharedSourceRecord
    {
        uint64_t shared_id = 0u;
        const GraphicsContext *owner = nullptr;
        ImpostorSharedSourceKind kind = ImpostorSharedSourceKind::AutoGenerate;
        uint64_t index_key = 0u;
        SharedPtr<ImpostorSnapshot> snapshot;
        AnsiString asset_uri;
        ImpostorJobRequest generate;
    };

    /// Per-GraphicsContext shared-source identity table. The hash is only an
    /// index; every candidate is checked with the complete normalized source
    /// identity. Snapshots and baked URIs are kept distinct from generated
    /// requests even when their publication aliases match.
    class ImpostorSourceRegistry final
    {
    public:
        explicit ImpostorSourceRegistry(const GraphicsContext *owner);
        ~ImpostorSourceRegistry();

        ImpostorSourceRegistry(const ImpostorSourceRegistry &) = delete;
        ImpostorSourceRegistry &operator=(const ImpostorSourceRegistry &) = delete;

        uint64_t FindOrRegister(const ImpostorSharedSourceRequest &request,
                                ImpostorSharedSourceReason *out_reason = nullptr);
        const ImpostorSharedSourceRecord *Find(uint64_t shared_id) const;
        uint32_t GetSourceCount() const;
        const GraphicsContext *GetOwner() const;

    private:
        struct Impl;
        mutable AutoDelete<Impl> impl_;
    };
}

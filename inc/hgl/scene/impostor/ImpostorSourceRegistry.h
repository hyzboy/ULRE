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
        SubscriptionConflict,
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
        uint64_t snapshot_generation = 0u;
        SharedPtr<ImpostorSnapshot> published_snapshot;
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
        /// True when the request (after normalization) has the same source
        /// identity as the existing record; used to reject conflicting reuse of
        /// a producer's subscription ticket.
        bool MatchesRequest(uint64_t shared_id, const ImpostorSharedSourceRequest &request) const;
        /// 为烘焙 URI/自动源发布新快照版本；同一快照幂等，不改变共享源身份。
        /// 替换记录引用不会立即释放旧快照：已有消费者持有的 SharedPtr 继续保活。
        bool PublishSnapshot(uint64_t shared_id, const SharedPtr<ImpostorSnapshot> &snapshot);
        SharedPtr<ImpostorSnapshot> AcquireSnapshot(uint64_t shared_id,
                                                   uint64_t *out_generation = nullptr) const;
        bool IsSnapshotGenerationCurrent(uint64_t shared_id, uint64_t generation) const;
        uint32_t GetSourceCount() const;
        const GraphicsContext *GetOwner() const;
        /// Releases all registry-held snapshot/generate references. External
        /// SharedPtr holders keep their snapshots alive. Used during close.
        void Clear();

    private:
        struct Impl;
        mutable AutoDelete<Impl> impl_;
    };
}

#pragma once

#include <hgl/scene/assets/AssetLoadGraph.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

namespace hgl::asset
{
    enum class AssetDependencyState : uint8_t
    {
        Pending = 0,
        Ready,
        Failed,
        Blocked
    };

    enum class AssetPrimitiveState : uint8_t
    {
        Waiting = 0,
        Ready,
        Failed,
        Blocked
    };

    enum class AssetPrimitiveOutcome : uint8_t
    {
        Pending = 0,
        Succeeded,
        PartialFailure,
        Failed,
        Empty,
        Cancelled
    };

    /**
     * Device-independent readiness of one model's primitives. Dependency completion
     * events may arrive in any order. A cycle blocks only its cycle and dependants;
     * a failed dependency is retried explicitly, while already-ready primitives keep
     * their state and are never emitted twice. GPU binding and world publication are
     * performed by later layers.
     */
    class AssetPrimitiveReadiness
    {
    private:
        enum class ExplicitState : uint8_t
        {
            Pending = 0,
            Succeeded,
            Failed
        };

        struct Node
        {
            scene::AssetDepKey key;
            ExplicitState explicit_state = ExplicitState::Pending;
            AssetDependencyState state = AssetDependencyState::Pending;
            bool self_cycle = false;
            AnsiString error;
        };

        struct Primitive
        {
            AnsiString id;
            ValueArray<scene::AssetDepKey> dependencies;
            AssetPrimitiveState state = AssetPrimitiveState::Waiting;
            AnsiString error;
            bool emitted = false;
        };

        scene::AssetLoadGraph graph;
        ManagedArray<Node> nodes;
        ManagedArray<Primitive> primitives;
        bool cancelled = false;

        int FindNode(const scene::AssetDepKey &key)const;
        int FindPrimitive(const AnsiString &id)const;
        bool VisitCycle(const scene::AssetDepKey &key, ManagedArray<AnsiString> &path)const;
        bool ReachesCycle(const scene::AssetDepKey &key)const;
        void Recompute();

    public:
        AssetPrimitiveReadiness() = default;
        AssetPrimitiveReadiness(const AssetPrimitiveReadiness &) = delete;
        AssetPrimitiveReadiness &operator=(const AssetPrimitiveReadiness &) = delete;

        void Clear();

        bool AddDependency(const scene::AssetDepKey &key);
        bool SetDependencies(const scene::AssetDepKey &node,
                             const scene::AssetDepEdge *edges, int edge_count);
        bool CompleteDependency(const scene::AssetDepKey &key, bool success,
                                const AnsiString &error = AnsiString());
        bool RetryDependency(const scene::AssetDepKey &key);

        bool AddPrimitive(const AnsiString &stable_id,
                          const scene::AssetDepKey *dependencies, int count);
        int CollectReady(ManagedArray<AnsiString> &out_ids);

        bool GetDependencyState(const scene::AssetDepKey &key,
                                AssetDependencyState &out_state,
                                AnsiString *out_error = nullptr)const;
        bool GetPrimitiveState(const AnsiString &stable_id,
                               AssetPrimitiveState &out_state,
                               AnsiString *out_error = nullptr)const;
        bool IsPrimitiveEmitted(const AnsiString &stable_id)const;

        int GetDependencyCount()const { return nodes.GetCount(); }
        int GetPrimitiveCount()const { return primitives.GetCount(); }
        AssetPrimitiveOutcome GetOutcome()const;
        void Cancel();
        bool IsCancelled()const { return cancelled; }
    };
}//namespace hgl::asset

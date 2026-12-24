#include <hgl/asset/AssetPrimitiveReadiness.h>

#include <cstring>

namespace hgl::asset
{
    namespace
    {
        bool SameText(const AnsiString &a, const AnsiString &b)
        {
            return a.Length() == b.Length()
                && (a.Length() == 0
                    || memcmp(a.c_str(), b.c_str(), static_cast<size_t>(a.Length())) == 0);
        }
    }

    void AssetPrimitiveReadiness::Clear()
    {
        graph.Clear();
        nodes.Clear();
        primitives.Clear();
        cancelled = false;
    }

    int AssetPrimitiveReadiness::FindNode(const scene::AssetDepKey &key) const
    {
        const AnsiString id = key.MakeId();
        for (int i = 0; i < nodes.GetCount(); ++i)
            if (SameText(nodes[i]->key.MakeId(), id))
                return i;
        return -1;
    }

    int AssetPrimitiveReadiness::FindPrimitive(const AnsiString &id) const
    {
        for (int i = 0; i < primitives.GetCount(); ++i)
            if (SameText(primitives[i]->id, id))
                return i;
        return -1;
    }

    bool AssetPrimitiveReadiness::AddDependency(const scene::AssetDepKey &key)
    {
        if (!key.IsValid() || FindNode(key) >= 0)
            return key.IsValid();
        Node *node = nodes.Create();
        node->key = key;
        return true;
    }

    bool AssetPrimitiveReadiness::SetDependencies(const scene::AssetDepKey &node_key,
                                                   const scene::AssetDepEdge *edges,
                                                   int edge_count)
    {
        if (!node_key.IsValid() || edge_count < 0 || (edge_count > 0 && !edges))
            return false;

        AddDependency(node_key);
        for (int i = 0; i < edge_count; ++i)
            if (!edges[i].target.IsValid())
                return false;

        for (int i = 0; i < edge_count; ++i)
            AddDependency(edges[i].target);

        const int self_index = FindNode(node_key);
        if (self_index >= 0)
        {
            nodes[self_index]->self_cycle = false;
            for (int i = 0; i < edge_count; ++i)
                if (SameText(node_key.MakeId(), edges[i].target.MakeId()))
                    nodes[self_index]->self_cycle = true;
        }

        graph.SetDependencies(node_key, edges, edge_count);
        Recompute();
        return true;
    }

    bool AssetPrimitiveReadiness::AddPrimitive(const AnsiString &stable_id,
                                                const scene::AssetDepKey *dependencies,
                                                int count)
    {
        if (stable_id.Length() <= 0 || count < 0 || (count > 0 && !dependencies))
            return false;
        if (FindPrimitive(stable_id) >= 0)
            return false;

        for (int i = 0; i < count; ++i)
            if (!dependencies[i].IsValid())
                return false;

        Primitive *primitive = primitives.Create();
        primitive->id = stable_id;
        for (int i = 0; i < count; ++i)
        {
            AddDependency(dependencies[i]);
            primitive->dependencies.Add(dependencies[i]);
        }

        Recompute();
        return true;
    }

    bool AssetPrimitiveReadiness::CompleteDependency(const scene::AssetDepKey &key,
                                                      bool success, const AnsiString &error)
    {
        if (cancelled)
            return false;

        const int index = FindNode(key);
        if (index < 0 || nodes[index]->explicit_state != ExplicitState::Pending)
            return false;

        Node *node = nodes[index];
        if (success)
        {
            node->explicit_state = ExplicitState::Succeeded;
            node->error.Clear();
        }
        else
        {
            node->explicit_state = ExplicitState::Failed;
            node->error = error.IsEmpty() ? AnsiString("dependency load failed") : error;
        }

        Recompute();
        return true;
    }

    bool AssetPrimitiveReadiness::RetryDependency(const scene::AssetDepKey &key)
    {
        if (cancelled)
            return false;
        Recompute();

        const int index = FindNode(key);
        if (index < 0)
            return false;

        Node *node = nodes[index];
        if (node->state != AssetDependencyState::Failed
            || node->explicit_state != ExplicitState::Failed)
            return false;

        node->explicit_state = ExplicitState::Pending;
        node->error.Clear();
        Recompute();
        return true;
    }

    bool AssetPrimitiveReadiness::VisitCycle(const scene::AssetDepKey &key,
                                              ManagedArray<AnsiString> &path) const
    {
        const AnsiString id = key.MakeId();
        for (int i = 0; i < path.GetCount(); ++i)
            if (SameText(*path[i], id))
                return true;

        path.Create(id);

        int count = 0;
        const scene::AssetDepEdge *edges = graph.GetDependencies(key, &count);
        for (int i = 0; i < count; ++i)
            if (VisitCycle(edges[i].target, path))
            {
                path.DeleteOwnedElementAtPosition(path.GetCount() - 1);
                return true;
            }

        path.DeleteOwnedElementAtPosition(path.GetCount() - 1);
        return false;
    }

    bool AssetPrimitiveReadiness::ReachesCycle(const scene::AssetDepKey &key) const
    {
        const int index = FindNode(key);
        if (index >= 0 && nodes[index]->self_cycle)
            return true;

        ManagedArray<AnsiString> path;
        return VisitCycle(key, path);
    }

    void AssetPrimitiveReadiness::Recompute()
    {
        for (int i = 0; i < nodes.GetCount(); ++i)
        {
            Node *node = nodes[i];

            if (ReachesCycle(node->key))
            {
                node->state = AssetDependencyState::Blocked;
                node->error = AnsiString("dependency cycle");
                continue;
            }

            if (node->explicit_state == ExplicitState::Failed)
            {
                node->state = AssetDependencyState::Failed;
                continue;
            }

            node->state = AssetDependencyState::Pending;
            node->error.Clear();
        }

        const int max_iterations = nodes.GetCount() + 2;
        for (int pass = 0; pass < max_iterations; ++pass)
        {
            bool changed = false;

            for (int i = 0; i < nodes.GetCount(); ++i)
            {
                Node *node = nodes[i];
                if (node->state == AssetDependencyState::Blocked
                    && node->error == AnsiString("dependency cycle"))
                    continue;
                if (node->explicit_state == ExplicitState::Failed)
                    continue;

                AssetDependencyState next_state = AssetDependencyState::Pending;
                AnsiString next_error;
                bool all_ready = true;

                int dep_count = 0;
                const scene::AssetDepEdge *edges = graph.GetDependencies(node->key, &dep_count);
                for (int j = 0; j < dep_count; ++j)
                {
                    const int dep_index = FindNode(edges[j].target);
                    if (dep_index < 0)
                    {
                        all_ready = false;
                        continue;
                    }

                    const Node *dep = nodes[dep_index];
                    if (dep->state == AssetDependencyState::Blocked)
                    {
                        next_state = AssetDependencyState::Blocked;
                        next_error = AnsiString("blocked by ") + edges[j].target.MakeId()
                                   + AnsiString(": ") + dep->error;
                        all_ready = false;
                        break;
                    }
                    if (dep->state == AssetDependencyState::Failed)
                    {
                        next_state = AssetDependencyState::Blocked;
                        next_error = AnsiString("blocked by failed ") + edges[j].target.MakeId()
                                   + AnsiString(": ") + dep->error;
                        all_ready = false;
                        break;
                    }
                    if (dep->state != AssetDependencyState::Ready)
                        all_ready = false;
                }

                if (next_state == AssetDependencyState::Pending
                    && all_ready
                    && node->explicit_state == ExplicitState::Succeeded)
                    next_state = AssetDependencyState::Ready;

                if (node->state != next_state || node->error != next_error)
                {
                    node->state = next_state;
                    node->error = next_error;
                    changed = true;
                }
            }

            if (!changed)
                break;
        }

        for (int i = 0; i < primitives.GetCount(); ++i)
        {
            Primitive *primitive = primitives[i];
            AssetPrimitiveState next_state = AssetPrimitiveState::Ready;
            AnsiString next_error;

            for (int j = 0; j < primitive->dependencies.GetCount(); ++j)
            {
                const scene::AssetDepKey &key = primitive->dependencies[j];
                const int node_index = FindNode(key);
                if (node_index < 0)
                {
                    next_state = AssetPrimitiveState::Waiting;
                    break;
                }

                const Node *node = nodes[node_index];
                if (node->state == AssetDependencyState::Failed)
                {
                    next_state = AssetPrimitiveState::Failed;
                    next_error = AnsiString("dependency ") + key.MakeId()
                               + AnsiString(": ") + node->error;
                    break;
                }
                if (node->state == AssetDependencyState::Blocked)
                {
                    next_state = AssetPrimitiveState::Blocked;
                    next_error = AnsiString("dependency ") + key.MakeId()
                               + AnsiString(": ") + node->error;
                    break;
                }
                if (node->state != AssetDependencyState::Ready)
                {
                    next_state = AssetPrimitiveState::Waiting;
                    break;
                }
            }

            primitive->state = next_state;
            primitive->error = next_error;
        }
    }

    int AssetPrimitiveReadiness::CollectReady(ManagedArray<AnsiString> &out_ids)
    {
        if (cancelled)
            return 0;

        int emitted = 0;
        for (int i = 0; i < primitives.GetCount(); ++i)
        {
            Primitive *primitive = primitives[i];
            if (primitive->state == AssetPrimitiveState::Ready && !primitive->emitted)
            {
                primitive->emitted = true;
                out_ids.Create(primitive->id);
                ++emitted;
            }
        }
        return emitted;
    }

    bool AssetPrimitiveReadiness::GetDependencyState(const scene::AssetDepKey &key,
                                                      AssetDependencyState &out_state,
                                                      AnsiString *out_error) const
    {
        const int index = FindNode(key);
        if (index < 0)
            return false;
        out_state = nodes[index]->state;
        if (out_error)
            *out_error = nodes[index]->error;
        return true;
    }

    bool AssetPrimitiveReadiness::GetPrimitiveState(const AnsiString &stable_id,
                                                     AssetPrimitiveState &out_state,
                                                     AnsiString *out_error) const
    {
        const int index = FindPrimitive(stable_id);
        if (index < 0)
            return false;
        out_state = primitives[index]->state;
        if (out_error)
            *out_error = primitives[index]->error;
        return true;
    }

    bool AssetPrimitiveReadiness::IsPrimitiveEmitted(const AnsiString &stable_id) const
    {
        const int index = FindPrimitive(stable_id);
        return index >= 0 && primitives[index]->emitted;
    }

    AssetPrimitiveOutcome AssetPrimitiveReadiness::GetOutcome() const
    {
        if (cancelled)
            return AssetPrimitiveOutcome::Cancelled;

        if (primitives.GetCount() == 0)
        {
            if (nodes.GetCount() == 0)
                return AssetPrimitiveOutcome::Empty;

            bool all_ready = true;
            for (int i = 0; i < nodes.GetCount(); ++i)
            {
                const AssetDependencyState state = nodes[i]->state;
                if (state == AssetDependencyState::Failed || state == AssetDependencyState::Blocked)
                    return AssetPrimitiveOutcome::Failed;
                if (state != AssetDependencyState::Ready)
                    all_ready = false;
            }
            return all_ready ? AssetPrimitiveOutcome::Succeeded : AssetPrimitiveOutcome::Pending;
        }

        int ready = 0;
        int failed = 0;
        int waiting = 0;

        for (int i = 0; i < primitives.GetCount(); ++i)
        {
            switch (primitives[i]->state)
            {
                case AssetPrimitiveState::Ready: ++ready; break;
                case AssetPrimitiveState::Waiting: ++waiting; break;
                case AssetPrimitiveState::Failed:
                case AssetPrimitiveState::Blocked: ++failed; break;
            }
        }

        if (waiting > 0)
            return AssetPrimitiveOutcome::Pending;
        if (failed == 0)
            return AssetPrimitiveOutcome::Succeeded;
        if (ready > 0)
            return AssetPrimitiveOutcome::PartialFailure;
        return AssetPrimitiveOutcome::Failed;
    }

    void AssetPrimitiveReadiness::Cancel()
    {
        cancelled = true;
    }
}//namespace hgl::asset

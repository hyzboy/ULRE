#include <hgl/curve/CurveDocument.h>
#include <hgl/curve/CurvePath.h>
#include "CurveInternal.h"

#include <glm/glm.hpp>
#include <cmath>

namespace hgl::curve
{
    using namespace detail;

    namespace
    {
        math::Vector3f WorldPoint(const math::Matrix4f &m, const math::Vector3f &v)
        {
            const glm::vec4 p = m * glm::vec4(v.x, v.y, v.z, 1.0f);
            return math::Vector3f(p.x, p.y, p.z);
        }

        math::Vector3f WorldVector(const math::Matrix4f &m, const math::Vector3f &v)
        {
            const glm::vec4 p = m * glm::vec4(v.x, v.y, v.z, 0.0f);
            return math::Vector3f(p.x, p.y, p.z);
        }

        bool IsFiniteMatrix(const math::Matrix4f &m)
        {
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    if (!std::isfinite(m[c][r]))
                        return false;
            return true;
        }

        int HitPriority(const CurveHitPart part)
        {
            switch (part)
            {
                case CurveHitPart::Node: return 0;
                case CurveHitPart::HandleIn:
                case CurveHitPart::HandleOut:
                case CurveHitPart::TangentIn:
                case CurveHitPart::TangentOut: return 1;
                case CurveHitPart::Body: return 2;
                default: return 3;
            }
        }

        void SortHits(ValueArray<CurveHit> &hits)
        {
            for (int i = 1; i < hits.GetCount(); ++i)
            {
                const CurveHit key = hits[i];
                const int key_prio = HitPriority(key.part);
                int j = i - 1;
                while (j >= 0)
                {
                    const int pj = HitPriority(hits[j].part);
                    if (pj < key_prio || (pj == key_prio && hits[j].distance <= key.distance))
                        break;
                    hits[j + 1] = hits[j];
                    --j;
                }
                hits[j + 1] = key;
            }
        }

        float RayPointDistance(const math::Vector3f &origin,
                               const math::Vector3f &dir,
                               const math::Vector3f &point,
                               float *out_ray_t = nullptr)
        {
            float t = Dot(Sub(point, origin), dir);
            if (t < 0.0f) t = 0.0f;
            if (out_ray_t) *out_ray_t = t;
            return Length(Sub(point, Add(origin, Mul(dir, t))));
        }

        float RaySegmentDistance(const math::Vector3f &origin,
                                 const math::Vector3f &dir,
                                 const math::Vector3f &a,
                                 const math::Vector3f &b,
                                 float &out_u)
        {
            const math::Vector3f e = Sub(b, a);
            const math::Vector3f r = Sub(origin, a);
            const float ee = LengthSquared(e);
            if (ee <= 1e-14f)
            {
                out_u = 0.0f;
                return RayPointDistance(origin, dir, a);
            }
            const float bd = Dot(dir, e);
            const float c = Dot(dir, r);
            const float f = Dot(e, r);
            const float denom = ee - bd * bd;
            const float u_proj = f / ee;
            float u_un = u_proj;
            if (denom > 1e-10f)
            {
                const float t_un = (bd * f - c * ee) / denom;
                u_un = (f + t_un * bd) / ee;
            }
            const float candidates[4] = {
                0.0f,
                1.0f,
                u_proj < 0.0f ? 0.0f : (u_proj > 1.0f ? 1.0f : u_proj),
                u_un < 0.0f ? 0.0f : (u_un > 1.0f ? 1.0f : u_un)
            };
            float best = 1e30f;
            float best_u = 0.0f;
            for (int i = 0; i < 4; ++i)
            {
                const float u = candidates[i];
                const math::Vector3f p = Add(a, Mul(e, u));
                const float d = RayPointDistance(origin, dir, p);
                if (d < best)
                {
                    best = d;
                    best_u = u;
                }
            }
            out_u = best_u;
            return best;
        }

        float PointSegmentDistance(const math::Vector3f &point,
                                   const math::Vector3f &a,
                                   const math::Vector3f &b,
                                   float &out_u)
        {
            const math::Vector3f ab = Sub(b, a);
            const float len2 = LengthSquared(ab);
            if (len2 <= 1e-14f)
            {
                out_u = 0.0f;
                return Length(Sub(point, a));
            }
            float u = Dot(Sub(point, a), ab) / len2;
            if (u < 0.0f) u = 0.0f;
            if (u > 1.0f) u = 1.0f;
            out_u = u;
            return Length(Sub(point, Add(a, Mul(ab, u))));
        }

        void TransformCurveDataToWorld(const CurveData &local, const math::Matrix4f &world, CurveData &out)
        {
            out = local;
            for (int i = 0; i < out.nodes.GetCount(); ++i)
            {
                CurveNode &n = out.nodes[i];
                n.position = WorldPoint(world, n.position);
                n.handle_in = WorldVector(world, n.handle_in);
                n.handle_out = WorldVector(world, n.handle_out);
                n.arrive_tangent = WorldVector(world, n.arrive_tangent);
                n.leave_tangent = WorldVector(world, n.leave_tangent);
            }
        }
    }

    CurveDocument::CurveDocument() = default;
    CurveDocument::~CurveDocument() = default;

    CurveDocument::CurveEntry *CurveDocument::FindEntry(const CurveHandle handle)
    {
        if (handle.index >= static_cast<uint32_t>(entries_.GetCount()))
            return nullptr;
        CurveEntry *e = entries_[static_cast<int>(handle.index)];
        if (!e || !e->active || e->generation != handle.generation)
            return nullptr;
        return e;
    }

    const CurveDocument::CurveEntry *CurveDocument::FindEntry(const CurveHandle handle) const
    {
        if (handle.index >= static_cast<uint32_t>(entries_.GetCount()))
            return nullptr;
        const CurveEntry *e = entries_[static_cast<int>(handle.index)];
        if (!e || !e->active || e->generation != handle.generation)
            return nullptr;
        return e;
    }

    bool CurveDocument::ValidateHandle(const CurveHandle handle) const
    {
        return FindEntry(handle) != nullptr;
    }

    uint32_t CurveDocument::AssignNodeId()
    {
        while (next_node_id_ == 0)
            ++next_node_id_;
        return next_node_id_++;
    }

    bool CurveDocument::NormalizeNodeIds(CurveData &curve)
    {
        for (int i = 0; i < curve.nodes.GetCount(); ++i)
        {
            CurveNode &n = curve.nodes[i];
            bool duplicate = false;
            for (int j = 0; j < i; ++j)
                if (curve.nodes[j].id == n.id)
                    duplicate = true;
            if (n.id == 0 || n.id == UINT32_MAX || duplicate)
                n.id = AssignNodeId();
            else if (n.id >= next_node_id_)
                next_node_id_ = n.id + 1u;
        }
        return true;
    }

    void CurveDocument::TouchEntry(CurveEntry &entry)
    {
        entry.revision = ++revision_;
    }

    void CurveDocument::ApplySnapshot(const Snapshot &snapshot)
    {
        entries_.Clear();
        for (int i = 0; i < snapshot.entries.GetCount(); ++i)
        {
            CurveEntry *copy = entries_.Create(*snapshot.entries[i]);
            if (copy->active && copy->curve.nodes.GetCount() > 0)
            {
                for (int j = 0; j < copy->curve.nodes.GetCount(); ++j)
                {
                    const uint32_t id = copy->curve.nodes[j].id;
                    if (id >= next_node_id_)
                        next_node_id_ = id + 1u;
                }
                copy->revision = ++revision_;
            }
        }
        selection_ = snapshot.selection;
        if (selection_.curve.IsValid())
        {
            if (!ValidateHandle(selection_.curve))
                selection_ = CurveSelection{};
            else if (selection_.part == CurveHitPart::Node
                  || selection_.part == CurveHitPart::HandleIn
                  || selection_.part == CurveHitPart::HandleOut
                  || selection_.part == CurveHitPart::TangentIn
                  || selection_.part == CurveHitPart::TangentOut)
            {
                uint32_t idx = 0;
                const CurveData *c = GetCurve(selection_.curve);
                if (!c || !FindNode(*c, selection_.node_id, idx))
                    selection_ = CurveSelection{};
            }
        }
    }

    void CurveDocument::PushUndo()
    {
        redo_stack_.Clear();
        if (history_limit_ == 0)
            return;
        Snapshot *snap = undo_stack_.Create();
        for (int i = 0; i < entries_.GetCount(); ++i)
            snap->entries.Create(*entries_[i]);
        snap->selection = selection_;
        while (undo_stack_.GetCount() > static_cast<int>(history_limit_))
            undo_stack_.DeleteAt(0);
    }

    void CurveDocument::DiscardOldestUndo()
    {
        while (undo_stack_.GetCount() > static_cast<int>(history_limit_))
            undo_stack_.DeleteAt(0);
    }

    uint32_t CurveDocument::GetUndoCount() const
    {
        return static_cast<uint32_t>(undo_stack_.GetCount());
    }

    uint32_t CurveDocument::GetRedoCount() const
    {
        return static_cast<uint32_t>(redo_stack_.GetCount());
    }

    void CurveDocument::SetHistoryLimit(const uint32_t limit)
    {
        history_limit_ = limit;
        DiscardOldestUndo();
        while (redo_stack_.GetCount() > static_cast<int>(history_limit_))
            redo_stack_.DeleteAt(0);
    }

    bool CurveDocument::Undo()
    {
        if (undo_stack_.IsEmpty())
            return false;
        Snapshot *cur = redo_stack_.Create();
        for (int i = 0; i < entries_.GetCount(); ++i)
            cur->entries.Create(*entries_[i]);
        cur->selection = selection_;
        Snapshot *target = undo_stack_[undo_stack_.GetCount() - 1];
        ApplySnapshot(*target);
        undo_stack_.DeleteAt(undo_stack_.GetCount() - 1);
        return true;
    }

    bool CurveDocument::Redo()
    {
        if (redo_stack_.IsEmpty())
            return false;
        Snapshot *cur = undo_stack_.Create();
        for (int i = 0; i < entries_.GetCount(); ++i)
            cur->entries.Create(*entries_[i]);
        cur->selection = selection_;
        Snapshot *target = redo_stack_[redo_stack_.GetCount() - 1];
        ApplySnapshot(*target);
        redo_stack_.DeleteAt(redo_stack_.GetCount() - 1);
        DiscardOldestUndo();
        return true;
    }

    CurveHandle CurveDocument::CreateCurve(const CurveData &curve, const math::Matrix4f &world_matrix)
    {
        CurveData candidate = curve;
        NormalizeNodeIds(candidate);
        if (ValidateCurve(candidate) != CurveStatus::Ok || !IsFiniteMatrix(world_matrix))
            return CurveHandle{};

        PushUndo();

        uint32_t index = UINT32_MAX;
        for (int i = 0; i < entries_.GetCount(); ++i)
        {
            if (!entries_[i]->active)
            {
                index = static_cast<uint32_t>(i);
                break;
            }
        }
        CurveEntry *entry = nullptr;
        if (index == UINT32_MAX)
        {
            entry = entries_.Create();
            index = static_cast<uint32_t>(entries_.GetCount() - 1);
        }
        else
        {
            entry = entries_[static_cast<int>(index)];
        }
        entry->active = true;
        entry->visible = true;
        entry->generation = next_generation_++;
        if (entry->generation == 0)
            entry->generation = next_generation_++;
        entry->world_matrix = world_matrix;
        entry->curve = candidate;
        TouchEntry(*entry);

        CurveHandle h;
        h.index = index;
        h.generation = entry->generation;
        return h;
    }

    bool CurveDocument::DestroyCurve(const CurveHandle handle)
    {
        CurveEntry *entry = FindEntry(handle);
        if (!entry)
            return false;
        PushUndo();
        entry = FindEntry(handle);
        entry->active = false;
        entry->visible = false;
        TouchEntry(*entry);
        if (selection_.curve == handle)
            selection_ = CurveSelection{};
        return true;
    }

    void CurveDocument::Clear()
    {
        entries_.Clear();
        undo_stack_.Clear();
        redo_stack_.Clear();
        selection_ = CurveSelection{};
        ++revision_;
    }

    uint32_t CurveDocument::GetCurveCount() const
    {
        uint32_t count = 0;
        for (int i = 0; i < entries_.GetCount(); ++i)
            if (entries_[i]->active)
                ++count;
        return count;
    }

    void CurveDocument::GetActiveHandles(ValueArray<CurveHandle> &out) const
    {
        out.Clear();
        for (int i = 0; i < entries_.GetCount(); ++i)
        {
            const CurveEntry *e = entries_[i];
            if (!e->active)
                continue;
            CurveHandle h;
            h.index = static_cast<uint32_t>(i);
            h.generation = e->generation;
            out.Add(h);
        }
    }

    const CurveData *CurveDocument::GetCurve(const CurveHandle handle) const
    {
        const CurveEntry *e = FindEntry(handle);
        return e ? &e->curve : nullptr;
    }

    const math::Matrix4f *CurveDocument::GetWorldMatrix(const CurveHandle handle) const
    {
        const CurveEntry *e = FindEntry(handle);
        return e ? &e->world_matrix : nullptr;
    }

    bool CurveDocument::GetCurveWorld(const CurveHandle handle, CurveData &out_world_curve) const
    {
        const CurveEntry *e = FindEntry(handle);
        if (!e)
            return false;
        TransformCurveDataToWorld(e->curve, e->world_matrix, out_world_curve);
        return true;
    }

    bool CurveDocument::IsVisible(const CurveHandle handle) const
    {
        const CurveEntry *e = FindEntry(handle);
        return e ? e->visible : false;
    }

    uint64_t CurveDocument::GetCurveRevision(const CurveHandle handle) const
    {
        const CurveEntry *e = FindEntry(handle);
        return e ? e->revision : 0;
    }

    bool CurveDocument::SetWorldMatrix(const CurveHandle handle, const math::Matrix4f &world_matrix)
    {
        CurveEntry *entry = FindEntry(handle);
        if (!entry || !IsFiniteMatrix(world_matrix))
            return false;
        PushUndo();
        entry = FindEntry(handle);
        entry->world_matrix = world_matrix;
        TouchEntry(*entry);
        return true;
    }

    bool CurveDocument::SetVisible(const CurveHandle handle, const bool visible)
    {
        CurveEntry *entry = FindEntry(handle);
        if (!entry)
            return false;
        PushUndo();
        entry = FindEntry(handle);
        entry->visible = visible;
        TouchEntry(*entry);
        return true;
    }

    CurveNode *CurveDocument::FindNode(CurveData &curve, const uint32_t node_id, uint32_t &out_index)
    {
        for (int i = 0; i < curve.nodes.GetCount(); ++i)
        {
            if (curve.nodes[i].id == node_id)
            {
                out_index = static_cast<uint32_t>(i);
                return &curve.nodes[i];
            }
        }
        return nullptr;
    }

    const CurveNode *CurveDocument::FindNode(const CurveData &curve, const uint32_t node_id, uint32_t &out_index) const
    {
        for (int i = 0; i < curve.nodes.GetCount(); ++i)
        {
            if (curve.nodes[i].id == node_id)
            {
                out_index = static_cast<uint32_t>(i);
                return &curve.nodes[i];
            }
        }
        return nullptr;
    }

    void CurveDocument::UpdateBezierAutoHandles(CurveData &curve, const uint32_t node_index)
    {
        if (curve.kind != CurveKind::CubicBezier || node_index >= static_cast<uint32_t>(curve.nodes.GetCount()))
            return;
        CurveNode &node = curve.nodes[static_cast<int>(node_index)];
        if (node.handle_mode != CurveHandleMode::Auto)
            return;
        const math::Vector3f tangent = AutoTangent(curve, node_index, false);
        node.handle_out = Div(tangent, 3.0f);
        node.handle_in = Mul(node.handle_out, -1.0f);
    }

    bool CurveDocument::CommitEdit(const CurveHandle handle, CurveData &candidate, const bool record_undo)
    {
        CurveEntry *entry = FindEntry(handle);
        if (!entry)
            return false;
        bool ids_ok = true;
        for (int i = 0; i < candidate.nodes.GetCount() && ids_ok; ++i)
        {
            if (candidate.nodes[i].id == 0 || candidate.nodes[i].id == UINT32_MAX)
                ids_ok = false;
            for (int j = 0; j < i; ++j)
                if (candidate.nodes[j].id == candidate.nodes[i].id)
                    ids_ok = false;
        }
        if (!ids_ok || ValidateCurve(candidate) != CurveStatus::Ok)
            return false;
        if (record_undo)
            PushUndo();
        entry = FindEntry(handle);
        if (!entry)
            return false;
        entry->curve = candidate;
        TouchEntry(*entry);
        return true;
    }

    bool CurveDocument::SetNodePosition(const CurveHandle handle, const uint32_t node_id, const math::Vector3f &position)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry) return false;
        CurveData candidate = entry->curve;
        uint32_t idx = 0;
        if (!FindNode(candidate, node_id, idx))
            return false;
        candidate.nodes[static_cast<int>(idx)].position = position;
        if (candidate.kind == CurveKind::CubicBezier)
        {
            for (uint32_t i = 0; i < static_cast<uint32_t>(candidate.nodes.GetCount()); ++i)
                UpdateBezierAutoHandles(candidate, i);
        }
        return CommitEdit(handle, candidate, true);
    }

    bool CurveDocument::SetBezierHandle(const CurveHandle handle,
                                        const uint32_t node_id,
                                        const bool outgoing,
                                        const math::Vector3f &offset)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry || entry->curve.kind != CurveKind::CubicBezier)
            return false;
        CurveData candidate = entry->curve;
        uint32_t idx = 0;
        CurveNode *node = FindNode(candidate, node_id, idx);
        if (!node)
            return false;

        if (node->handle_mode == CurveHandleMode::Auto)
            node->handle_mode = CurveHandleMode::Free;

        if (outgoing)
        {
            node->handle_out = offset;
            if (node->handle_mode == CurveHandleMode::Aligned || node->handle_mode == CurveHandleMode::Vector)
            {
                math::Vector3f dir;
                if (Normalize(offset, dir))
                {
                    float len = Length(node->handle_in);
                    if (node->handle_mode == CurveHandleMode::Vector || len <= 1e-8f)
                        len = Length(offset);
                    node->handle_in = Mul(dir, -len);
                }
                else
                    node->handle_in = math::Vector3f(0.0f, 0.0f, 0.0f);
            }
        }
        else
        {
            node->handle_in = offset;
            if (node->handle_mode == CurveHandleMode::Aligned || node->handle_mode == CurveHandleMode::Vector)
            {
                math::Vector3f dir;
                if (Normalize(offset, dir))
                {
                    float len = Length(node->handle_out);
                    if (node->handle_mode == CurveHandleMode::Vector || len <= 1e-8f)
                        len = Length(offset);
                    node->handle_out = Mul(dir, -len);
                }
                else
                    node->handle_out = math::Vector3f(0.0f, 0.0f, 0.0f);
            }
        }
        return CommitEdit(handle, candidate, true);
    }

    bool CurveDocument::SetHandleMode(const CurveHandle handle, const uint32_t node_id, const CurveHandleMode mode)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry || entry->curve.kind != CurveKind::CubicBezier)
            return false;
        if (mode != CurveHandleMode::Free && mode != CurveHandleMode::Aligned
         && mode != CurveHandleMode::Vector && mode != CurveHandleMode::Auto)
            return false;
        CurveData candidate = entry->curve;
        uint32_t idx = 0;
        CurveNode *node = FindNode(candidate, node_id, idx);
        if (!node)
            return false;
        node->handle_mode = mode;
        if (mode == CurveHandleMode::Auto)
        {
            UpdateBezierAutoHandles(candidate, idx);
        }
        else if (mode == CurveHandleMode::Aligned || mode == CurveHandleMode::Vector)
        {
            const float in_len = Length(node->handle_in);
            const float out_len = Length(node->handle_out);
            math::Vector3f out_dir;
            math::Vector3f in_dir;
            const bool has_out = Normalize(node->handle_out, out_dir);
            const bool has_in = Normalize(node->handle_in, in_dir);
            if (mode == CurveHandleMode::Vector)
            {
                const float len = (in_len + out_len) * 0.5f;
                if (!has_out && has_in)
                    out_dir = Mul(in_dir, -1.0f);
                else if (!has_out)
                    out_dir = math::Vector3f(0.0f, 0.0f, 0.0f);
                if (has_out || has_in)
                {
                    node->handle_out = Mul(out_dir, len);
                    node->handle_in = Mul(out_dir, -len);
                }
            }
            else
            {
                if (has_out && has_in)
                {
                    node->handle_in = Mul(out_dir, -in_len);
                }
                else if (has_out)
                {
                    node->handle_in = Mul(out_dir, -1.0f);
                }
                else if (has_in)
                {
                    node->handle_out = Mul(in_dir, -out_len);
                }
            }
        }
        return CommitEdit(handle, candidate, true);
    }

    bool CurveDocument::SetHermiteTangent(const CurveHandle handle,
                                          const uint32_t node_id,
                                          const bool outgoing,
                                          const math::Vector3f &tangent)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry || entry->curve.kind != CurveKind::CubicHermite)
            return false;
        CurveData candidate = entry->curve;
        uint32_t idx = 0;
        CurveNode *node = FindNode(candidate, node_id, idx);
        if (!node)
            return false;
        if (outgoing)
            node->leave_tangent = tangent;
        else
            node->arrive_tangent = tangent;
        return CommitEdit(handle, candidate, true);
    }

    bool CurveDocument::SetNodeInterp(const CurveHandle handle, const uint32_t node_id, const CurveNodeInterp interp)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry || entry->curve.kind != CurveKind::CubicHermite)
            return false;
        if (interp != CurveNodeInterp::Linear && interp != CurveNodeInterp::Constant
         && interp != CurveNodeInterp::CurveCustom && interp != CurveNodeInterp::CurveAuto
         && interp != CurveNodeInterp::CurveClamped)
            return false;
        CurveData candidate = entry->curve;
        uint32_t idx = 0;
        CurveNode *node = FindNode(candidate, node_id, idx);
        if (!node)
            return false;
        node->interp = interp;
        return CommitEdit(handle, candidate, true);
    }

    bool CurveDocument::SetNodeAttributes(const CurveHandle handle,
                                          const uint32_t node_id,
                                          const CurveNodeAttributes &attributes)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry) return false;
        CurveData candidate = entry->curve;
        uint32_t idx = 0;
        CurveNode *node = FindNode(candidate, node_id, idx);
        if (!node)
            return false;
        node->attributes = attributes;
        return CommitEdit(handle, candidate, true);
    }

    bool CurveDocument::SetClosed(const CurveHandle handle, const bool closed)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry) return false;
        CurveData candidate = entry->curve;
        if (candidate.closed == closed)
            return true;
        candidate.closed = closed;
        if (closed)
            candidate.explicit_keys = false;
        if (candidate.kind == CurveKind::Nurbs)
        {
            const uint32_t n = static_cast<uint32_t>(candidate.nodes.GetCount());
            if (!BuildNurbsKnots(n, candidate.degree, closed, candidate.knots))
                return false;
        }
        return CommitEdit(handle, candidate, true);
    }

    bool CurveDocument::SetNurbsWeight(const CurveHandle handle, const uint32_t node_id, const float weight)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry || entry->curve.kind != CurveKind::Nurbs)
            return false;
        CurveData candidate = entry->curve;
        uint32_t idx = 0;
        if (!FindNode(candidate, node_id, idx) || idx >= static_cast<uint32_t>(candidate.weights.GetCount()))
            return false;
        candidate.weights[static_cast<int>(idx)] = weight;
        return CommitEdit(handle, candidate, true);
    }

    bool CurveDocument::SetNurbsDegree(const CurveHandle handle, const uint32_t degree)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry || entry->curve.kind != CurveKind::Nurbs)
            return false;
        CurveData candidate = entry->curve;
        const uint32_t n = static_cast<uint32_t>(candidate.nodes.GetCount());
        ValueArray<float> new_knots;
        if (!BuildNurbsKnots(n, degree, candidate.closed, new_knots))
            return false;
        candidate.degree = degree;
        candidate.knots = new_knots;
        return CommitEdit(handle, candidate, true);
    }

    bool CurveDocument::SetNurbsKnots(const CurveHandle handle, const ValueArray<float> &knots)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry || entry->curve.kind != CurveKind::Nurbs)
            return false;
        CurveData candidate = entry->curve;
        candidate.knots = knots;
        return CommitEdit(handle, candidate, true);
    }

    bool CurveDocument::InsertNodeAfter(const CurveHandle handle,
                                        const uint32_t node_id,
                                        const math::Vector3f &position,
                                        uint32_t &out_node_id)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry) return false;
        CurveData candidate = entry->curve;
        uint32_t idx = 0;
        if (!FindNode(candidate, node_id, idx))
            return false;
        const int old_count = candidate.nodes.GetCount();
        const int insert_pos = static_cast<int>(idx) + 1;
        candidate.nodes.Resize(old_count + 1);
        for (int i = old_count; i > insert_pos; --i)
            candidate.nodes[i] = candidate.nodes[i - 1];
        CurveNode new_node = MakeCurveNode(position, AssignNodeId(),
            candidate.kind == CurveKind::CubicHermite ? CurveNodeInterp::CurveAuto : CurveNodeInterp::Linear);
        candidate.nodes[insert_pos] = new_node;

        if (candidate.kind == CurveKind::Nurbs)
        {
            if (candidate.weights.GetCount() == old_count)
            {
                const int old_w = candidate.weights.GetCount();
                candidate.weights.Resize(old_w + 1);
                for (int i = old_w; i > insert_pos; --i)
                    candidate.weights[i] = candidate.weights[i - 1];
                candidate.weights[insert_pos] = 1.0f;
            }
            else
                return false;
            const uint32_t n = static_cast<uint32_t>(candidate.nodes.GetCount());
            if (!BuildNurbsKnots(n, candidate.degree, candidate.closed, candidate.knots))
                return false;
        }
        if (ValidateCurve(candidate) != CurveStatus::Ok)
            return false;
        if (!CommitEdit(handle, candidate, true))
            return false;
        out_node_id = new_node.id;
        return true;
    }

    bool CurveDocument::RemoveNode(const CurveHandle handle, const uint32_t node_id)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry) return false;
        CurveData candidate = entry->curve;
        uint32_t idx = 0;
        if (!FindNode(candidate, node_id, idx))
            return false;
        candidate.nodes.Delete(static_cast<int>(idx));
        if (candidate.kind == CurveKind::Nurbs)
        {
            if (candidate.weights.GetCount() != candidate.nodes.GetCount() + 1)
                return false;
            candidate.weights.Delete(static_cast<int>(idx));
            const uint32_t n = static_cast<uint32_t>(candidate.nodes.GetCount());
            if (n < 2 || !BuildNurbsKnots(n, candidate.degree, candidate.closed, candidate.knots))
                return false;
        }
        if (ValidateCurve(candidate) != CurveStatus::Ok)
            return false;
        if (!CommitEdit(handle, candidate, true))
            return false;
        if (selection_.curve == handle && selection_.node_id == node_id)
            selection_ = CurveSelection{};
        return true;
    }

    bool CurveDocument::SetExplicitKeys(const CurveHandle handle, const bool enabled)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry || entry->curve.kind == CurveKind::Nurbs)
            return false;
        CurveData candidate = entry->curve;
        if (enabled)
        {
            if (candidate.closed)
                return false;
            const int n = candidate.nodes.GetCount();
            for (int i = 0; i < n; ++i)
                candidate.nodes[i].key = static_cast<float>(i) / static_cast<float>(n - 1);
        }
        candidate.explicit_keys = enabled;
        return CommitEdit(handle, candidate, true);
    }

    bool CurveDocument::SetNodeKey(const CurveHandle handle, const uint32_t node_id, const float key)
    {
        const CurveEntry *entry = FindEntry(handle);
        if (!entry || !entry->curve.explicit_keys || entry->curve.kind == CurveKind::Nurbs)
            return false;
        CurveData candidate = entry->curve;
        uint32_t idx = 0;
        CurveNode *node = FindNode(candidate, node_id, idx);
        if (!node)
            return false;
        node->key = key;
        return CommitEdit(handle, candidate, true);
    }

    void CurveDocument::SetSelection(const CurveSelection &selection)
    {
        if (!selection.curve.IsValid())
        {
            selection_ = CurveSelection{};
            return;
        }
        const CurveEntry *e = FindEntry(selection.curve);
        if (!e)
        {
            selection_ = CurveSelection{};
            return;
        }
        if (selection.part != CurveHitPart::None && selection.part != CurveHitPart::Body)
        {
            uint32_t idx = 0;
            if (!FindNode(e->curve, selection.node_id, idx))
            {
                selection_ = CurveSelection{};
                return;
            }
        }
        selection_ = selection;
    }

    void CurveDocument::ClearSelection()
    {
        selection_ = CurveSelection{};
    }

    CurveStatus CurveDocument::PickPoint(const math::Vector3f &world_point,
                                         const float tolerance,
                                         ValueArray<CurveHit> &out_hits) const
    {
        out_hits.Clear();
        if (!IsFinite(world_point) || !std::isfinite(tolerance) || tolerance <= 0.0f)
            return CurveStatus::InvalidParameter;

        for (int ei = 0; ei < entries_.GetCount(); ++ei)
        {
            const CurveEntry *e = entries_[ei];
            if (!e->active || !e->visible)
                continue;
            CurveHandle handle;
            handle.index = static_cast<uint32_t>(ei);
            handle.generation = e->generation;
            const math::Matrix4f &world = e->world_matrix;

            for (int ni = 0; ni < e->curve.nodes.GetCount(); ++ni)
            {
                const CurveNode &n = e->curve.nodes[ni];
                const math::Vector3f wp = WorldPoint(world, n.position);
                const float d = Length(Sub(wp, world_point));
                if (d <= tolerance)
                {
                    CurveHit h;
                    h.curve = handle;
                    h.node_id = n.id;
                    h.part = CurveHitPart::Node;
                    h.distance = d;
                    h.point = wp;
                    out_hits.Add(h);
                }
                if (e->curve.kind == CurveKind::CubicBezier)
                {
                    for (int side = 0; side < 2; ++side)
                    {
                        const math::Vector3f local_h = side == 0 ? n.handle_in : n.handle_out;
                        if (LengthSquared(local_h) <= 1e-12f)
                            continue;
                        const math::Vector3f hp = WorldPoint(world, Add(n.position, local_h));
                        const float hd = Length(Sub(hp, world_point));
                        if (hd <= tolerance)
                        {
                            CurveHit h;
                            h.curve = handle;
                            h.node_id = n.id;
                            h.part = side == 0 ? CurveHitPart::HandleIn : CurveHitPart::HandleOut;
                            h.distance = hd;
                            h.point = hp;
                            out_hits.Add(h);
                        }
                    }
                }
                else if (e->curve.kind == CurveKind::CubicHermite)
                {
                    for (int side = 0; side < 2; ++side)
                    {
                        const math::Vector3f local_t = side == 0 ? n.arrive_tangent : n.leave_tangent;
                        if (LengthSquared(local_t) <= 1e-12f)
                            continue;
                        const math::Vector3f tp = WorldPoint(world, Add(n.position, local_t));
                        const float td = Length(Sub(tp, world_point));
                        if (td <= tolerance)
                        {
                            CurveHit h;
                            h.curve = handle;
                            h.node_id = n.id;
                            h.part = side == 0 ? CurveHitPart::TangentIn : CurveHitPart::TangentOut;
                            h.distance = td;
                            h.point = tp;
                            out_hits.Add(h);
                        }
                    }
                }
            }

            CurveBakeOptions bo;
            bo.tolerance = tolerance * 0.25f < 0.002f ? 0.002f : tolerance * 0.25f;
            bo.max_segments = 4096;
            CurvePath path;
            if (BakeCurvePath(e->curve, bo, path) != CurveStatus::Ok)
                continue;
            CurveHit best_body;
            float best_d = tolerance + 1.0f;
            bool has_best = false;
            for (int i = 0; i < path.samples.GetCount(); ++i)
            {
                if (i == 0 || path.samples[i].break_before)
                    continue;
                const CurveBakedSample &a = path.samples[i - 1];
                const CurveBakedSample &b = path.samples[i];
                const math::Vector3f wa = WorldPoint(world, a.position);
                const math::Vector3f wb = WorldPoint(world, b.position);
                float u = 0.0f;
                const float d = PointSegmentDistance(world_point, wa, wb, u);
                if (d <= tolerance && d < best_d)
                {
                    has_best = true;
                    best_d = d;
                    best_body.curve = handle;
                    best_body.node_id = 0;
                    best_body.part = CurveHitPart::Body;
                    best_body.distance = d;
                    best_body.curve_parameter = a.parameter + (b.parameter - a.parameter) * u;
                    best_body.point = Lerp(wa, wb, u);
                }
            }
            if (has_best)
                out_hits.Add(best_body);
        }
        SortHits(out_hits);
        return CurveStatus::Ok;
    }

    CurveStatus CurveDocument::PickRay(const math::Vector3f &world_ray_origin,
                                       const math::Vector3f &world_ray_direction,
                                       const float tolerance,
                                       ValueArray<CurveHit> &out_hits) const
    {
        out_hits.Clear();
        if (!IsFinite(world_ray_origin) || !IsFinite(world_ray_direction)
         || !std::isfinite(tolerance) || tolerance <= 0.0f)
            return CurveStatus::InvalidParameter;
        math::Vector3f dir;
        if (!Normalize(world_ray_direction, dir))
            return CurveStatus::Degenerate;

        for (int ei = 0; ei < entries_.GetCount(); ++ei)
        {
            const CurveEntry *e = entries_[ei];
            if (!e->active || !e->visible)
                continue;
            CurveHandle handle;
            handle.index = static_cast<uint32_t>(ei);
            handle.generation = e->generation;
            const math::Matrix4f &world = e->world_matrix;

            for (int ni = 0; ni < e->curve.nodes.GetCount(); ++ni)
            {
                const CurveNode &n = e->curve.nodes[ni];
                const math::Vector3f wp = WorldPoint(world, n.position);
                const float d = RayPointDistance(world_ray_origin, dir, wp);
                if (d <= tolerance)
                {
                    CurveHit h;
                    h.curve = handle;
                    h.node_id = n.id;
                    h.part = CurveHitPart::Node;
                    h.distance = d;
                    h.point = wp;
                    out_hits.Add(h);
                }
                if (e->curve.kind == CurveKind::CubicBezier)
                {
                    for (int side = 0; side < 2; ++side)
                    {
                        const math::Vector3f local_h = side == 0 ? n.handle_in : n.handle_out;
                        if (LengthSquared(local_h) <= 1e-12f)
                            continue;
                        const math::Vector3f hp = WorldPoint(world, Add(n.position, local_h));
                        const float hd = RayPointDistance(world_ray_origin, dir, hp);
                        if (hd <= tolerance)
                        {
                            CurveHit h;
                            h.curve = handle;
                            h.node_id = n.id;
                            h.part = side == 0 ? CurveHitPart::HandleIn : CurveHitPart::HandleOut;
                            h.distance = hd;
                            h.point = hp;
                            out_hits.Add(h);
                        }
                    }
                }
                else if (e->curve.kind == CurveKind::CubicHermite)
                {
                    for (int side = 0; side < 2; ++side)
                    {
                        const math::Vector3f local_t = side == 0 ? n.arrive_tangent : n.leave_tangent;
                        if (LengthSquared(local_t) <= 1e-12f)
                            continue;
                        const math::Vector3f tp = WorldPoint(world, Add(n.position, local_t));
                        const float td = RayPointDistance(world_ray_origin, dir, tp);
                        if (td <= tolerance)
                        {
                            CurveHit h;
                            h.curve = handle;
                            h.node_id = n.id;
                            h.part = side == 0 ? CurveHitPart::TangentIn : CurveHitPart::TangentOut;
                            h.distance = td;
                            h.point = tp;
                            out_hits.Add(h);
                        }
                    }
                }
            }

            CurveBakeOptions bo;
            bo.tolerance = tolerance * 0.25f < 0.002f ? 0.002f : tolerance * 0.25f;
            bo.max_segments = 4096;
            CurvePath path;
            if (BakeCurvePath(e->curve, bo, path) != CurveStatus::Ok)
                continue;
            CurveHit best_body;
            float best_d = tolerance + 1.0f;
            bool has_best = false;
            for (int i = 0; i < path.samples.GetCount(); ++i)
            {
                if (i == 0 || path.samples[i].break_before)
                    continue;
                const CurveBakedSample &a = path.samples[i - 1];
                const CurveBakedSample &b = path.samples[i];
                const math::Vector3f wa = WorldPoint(world, a.position);
                const math::Vector3f wb = WorldPoint(world, b.position);
                float u = 0.0f;
                const float d = RaySegmentDistance(world_ray_origin, dir, wa, wb, u);
                if (d <= tolerance && d < best_d)
                {
                    has_best = true;
                    best_d = d;
                    best_body.curve = handle;
                    best_body.node_id = 0;
                    best_body.part = CurveHitPart::Body;
                    best_body.distance = d;
                    best_body.curve_parameter = a.parameter + (b.parameter - a.parameter) * u;
                    best_body.point = Lerp(wa, wb, u);
                }
            }
            if (has_best)
                out_hits.Add(best_body);
        }
        SortHits(out_hits);
        return CurveStatus::Ok;
    }
}//namespace hgl::curve

#pragma once

#include <hgl/curve/CurveTypes.h>
#include <hgl/math/Matrix.h>
#include <hgl/type/ManagedArray.h>
#include <cstdint>

namespace hgl::curve
{
    struct CurveHandle
    {
        uint32_t index = UINT32_MAX;
        uint32_t generation = 0;

        bool IsValid() const { return index != UINT32_MAX && generation != 0; }
        bool operator==(const CurveHandle &rhs) const { return index == rhs.index && generation == rhs.generation; }
        bool operator!=(const CurveHandle &rhs) const { return !(*this == rhs); }
    };

    enum class CurveHitPart : uint8_t
    {
        None = 0,
        Node,
        HandleIn,
        HandleOut,
        TangentIn,
        TangentOut,
        Body
    };

    struct CurveSelection
    {
        CurveHandle curve;
        uint32_t node_id = 0;
        CurveHitPart part = CurveHitPart::None;
    };

    struct CurveHit
    {
        CurveHandle curve;
        uint32_t node_id = 0;
        CurveHitPart part = CurveHitPart::None;
        float distance = 0.0f;
        float curve_parameter = 0.0f;
        math::Vector3f point{0.0f, 0.0f, 0.0f};
    };

    /// 可编辑曲线文档：稳定曲线/节点 ID、revision、撤销/重做与命中测试。
    /// 纯 CPU，不依赖 ECS/GPU；每个实例带局部矩阵到世界的变换。
    class CurveDocument
    {
    public:
        static constexpr uint32_t kDefaultHistoryLimit = 64;

        struct CurveEntry
        {
            bool active = false;
            bool visible = true;
            uint32_t generation = 0;
            uint64_t revision = 0;
            math::Matrix4f world_matrix = math::Matrix4f(1.0f);
            CurveData curve;
        };

        CurveDocument();
        ~CurveDocument();
        CurveDocument(const CurveDocument &) = delete;
        CurveDocument &operator=(const CurveDocument &) = delete;

        // ---- 曲线生命周期 ----
        CurveHandle CreateCurve(const CurveData &curve, const math::Matrix4f &world_matrix = math::Matrix4f(1.0f));
        bool DestroyCurve(CurveHandle handle);
        void Clear();
        uint32_t GetCurveCount() const;
        void GetActiveHandles(ValueArray<CurveHandle> &out) const;

        bool ValidateHandle(CurveHandle handle) const;
        const CurveData *GetCurve(CurveHandle handle) const;
        const math::Matrix4f *GetWorldMatrix(CurveHandle handle) const;
        bool GetCurveWorld(CurveHandle handle, CurveData &out_world_curve) const;
        bool IsVisible(CurveHandle handle) const;
        uint64_t GetCurveRevision(CurveHandle handle) const;
        uint64_t GetDocumentRevision() const { return revision_; }

        bool SetWorldMatrix(CurveHandle handle, const math::Matrix4f &world_matrix);
        bool SetVisible(CurveHandle handle, bool visible);

        // ---- 节点与参数编辑（单次调用为一次事务）----
        bool SetNodePosition(CurveHandle handle, uint32_t node_id, const math::Vector3f &position);
        bool SetBezierHandle(CurveHandle handle, uint32_t node_id, bool outgoing, const math::Vector3f &offset);
        bool SetHandleMode(CurveHandle handle, uint32_t node_id, CurveHandleMode mode);
        bool SetHermiteTangent(CurveHandle handle, uint32_t node_id, bool outgoing, const math::Vector3f &tangent);
        bool SetNodeInterp(CurveHandle handle, uint32_t node_id, CurveNodeInterp interp);
        bool SetNodeAttributes(CurveHandle handle, uint32_t node_id, const CurveNodeAttributes &attributes);
        bool SetClosed(CurveHandle handle, bool closed);

        bool SetNurbsWeight(CurveHandle handle, uint32_t node_id, float weight);
        bool SetNurbsDegree(CurveHandle handle, uint32_t degree);
        bool SetNurbsKnots(CurveHandle handle, const ValueArray<float> &knots);

        bool InsertNodeAfter(CurveHandle handle, uint32_t node_id, const math::Vector3f &position, uint32_t &out_node_id);
        bool RemoveNode(CurveHandle handle, uint32_t node_id);

        bool SetExplicitKeys(CurveHandle handle, bool enabled);
        bool SetNodeKey(CurveHandle handle, uint32_t node_id, float key);

        // ---- 选择、撤销/重做 ----
        void SetSelection(const CurveSelection &selection);
        CurveSelection GetSelection() const { return selection_; }
        void ClearSelection();
        void SetHistoryLimit(uint32_t limit);
        uint32_t GetHistoryLimit() const { return history_limit_; }
        uint32_t GetUndoCount() const;
        uint32_t GetRedoCount() const;
        bool CanUndo() const { return GetUndoCount() > 0; }
        bool CanRedo() const { return GetRedoCount() > 0; }
        bool Undo();
        bool Redo();

        // ---- 命中测试（世界空间）----
        CurveStatus PickPoint(const math::Vector3f &world_point,
                              float tolerance,
                              ValueArray<CurveHit> &out_hits) const;
        CurveStatus PickRay(const math::Vector3f &world_ray_origin,
                            const math::Vector3f &world_ray_direction,
                            float tolerance,
                            ValueArray<CurveHit> &out_hits) const;

    private:
        struct Snapshot
        {
            ManagedArray<CurveEntry> entries;
            CurveSelection selection;
        };

        ManagedArray<CurveEntry> entries_;
        ManagedArray<Snapshot> undo_stack_;
        ManagedArray<Snapshot> redo_stack_;
        CurveSelection selection_;
        uint32_t next_generation_ = 1;
        uint32_t next_node_id_ = 1;
        uint64_t revision_ = 0;
        uint32_t history_limit_ = kDefaultHistoryLimit;

        CurveEntry *FindEntry(CurveHandle handle);
        const CurveEntry *FindEntry(CurveHandle handle) const;
        void ApplySnapshot(const Snapshot &snapshot);
        void DiscardOldestUndo();
        void PushUndo();
        uint32_t AssignNodeId();
        bool NormalizeNodeIds(CurveData &curve);
        void TouchEntry(CurveEntry &entry);
        bool CommitEdit(CurveHandle handle, CurveData &candidate, bool record_undo);
        CurveNode *FindNode(CurveData &curve, uint32_t node_id, uint32_t &out_index);
        const CurveNode *FindNode(const CurveData &curve, uint32_t node_id, uint32_t &out_index) const;
        void UpdateBezierAutoHandles(CurveData &curve, uint32_t node_index);
    };
}//namespace hgl::curve

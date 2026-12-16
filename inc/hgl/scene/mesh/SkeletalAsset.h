#pragma once

#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/io/InputStream.h>
#include <glm/glm.hpp>
#include <cstdint>

namespace hgl::scene::skeletal
{
#pragma pack(push, 1)
    struct SkeletonHeader
    {
        uint32_t magic;        // 'SKEL'
        uint32_t version;      // 1
        uint32_t joint_count;
        int32_t  skeleton_root;
    };

    struct AnimHeader
    {
        uint32_t magic;        // 'ANIM'
        uint32_t version;      // 1 or 2
        uint32_t channel_count;
        uint32_t reserved;
    };

    struct AnimChannelMeta
    {
        int32_t  node;
        uint32_t path;          // 0=T 1=R 2=S 3=weights
        uint32_t interpolation; // 0=Linear 1=Step 2=CubicSpline
        uint32_t time_count;
        uint32_t value_count;
        uint32_t stride;        // floats per keyframe
        uint32_t target_count;  // weights path target count
    };

    struct MorphMeta
    {
        uint8_t  flags;         // bit0 pos, bit1 normal, bit2 tangent
        uint32_t pos_count;
        uint32_t norm_count;
        uint32_t tan_count;
        float    default_weight;
    };
#pragma pack(pop)

    struct SkeletonAsset
    {
        int32_t skeleton_root = -1;
        ManagedArray<AnsiString> joint_names;
        ValueArray<int32_t> joint_nodes;
        ValueArray<int32_t> joint_parents;
        ValueArray<float> bind_trs;       // 10 floats/joint: t3, r4(xyzw), s3
        ValueArray<float> inverse_bind;   // 16 floats/joint, column-major

        void Clear()
        {
            skeleton_root = -1;
            joint_names.Clear(); joint_nodes.Clear(); joint_parents.Clear();
            bind_trs.Clear(); inverse_bind.Clear();
        }
        int JointCount() const { return joint_nodes.GetCount(); }
    };

    struct AnimClipAsset
    {
        uint32_t version = 0;
        ValueArray<AnimChannelMeta> metas;
        ValueArray<int32_t> time_offsets;
        ValueArray<int32_t> value_offsets;
        ValueArray<float> times;
        ValueArray<float> values;

        void Clear()
        {
            version = 0;
            metas.Clear(); time_offsets.Clear(); value_offsets.Clear();
            times.Clear(); values.Clear();
        }
        int ChannelCount() const { return metas.GetCount(); }
    };

    struct SkinGeometry
    {
        uint32_t vertex_count = 0;
        ValueArray<float> positions;       // xyz per vertex
        ValueArray<uint16_t> joints;       // 4 per vertex
        ValueArray<float> weights;         // 4 per vertex
        void Clear()
        {
            vertex_count = 0;
            positions.Clear(); joints.Clear(); weights.Clear();
        }
    };

    struct MorphAsset
    {
        uint32_t vertex_count = 0;
        ValueArray<MorphMeta> metas;
        ValueArray<int32_t> pos_offsets;
        ValueArray<int32_t> norm_offsets;
        ValueArray<float> positions;
        ValueArray<float> normals;
        void Clear()
        {
            vertex_count = 0;
            metas.Clear(); pos_offsets.Clear(); norm_offsets.Clear();
            positions.Clear(); normals.Clear();
        }
    };

    bool LoadSkeletonAsset(const OSString &path, SkeletonAsset &out, AnsiString *error = nullptr);
    bool LoadSkeletonAssetFromBytes(const void *bytes, size_t size, SkeletonAsset &out, AnsiString *error = nullptr);
    bool LoadSkeletonAssetFromStream(io::InputStream *stream, SkeletonAsset &out, AnsiString *error = nullptr);
    bool LoadAnimClipAsset(const OSString &path, AnimClipAsset &out, AnsiString *error = nullptr);
    bool LoadAnimClipAssetFromBytes(const void *bytes, size_t size, AnimClipAsset &out, AnsiString *error = nullptr);
    bool LoadAnimClipAssetFromStream(io::InputStream *stream, AnimClipAsset &out, AnsiString *error = nullptr);
    bool LoadSkinGeometry(const OSString &geometryPath, SkinGeometry &out, AnsiString *error = nullptr);
    bool LoadMorphAsset(const OSString &geometryPath, MorphAsset &out, AnsiString *error = nullptr);

    // Runtime skeletal animation state: local TRS per joint -> world -> inverse bind palette.
    class SkeletalAnimator
    {
    public:
        void Initialize(const SkeletonAsset &skeleton);
        void BindClip(const AnimClipAsset *clip);
        void Sample(float timeSeconds);
        // out_world_matrices: joint_count * 16 floats column-major model-space world matrices
        void BuildWorldMatrices(ValueArray<float> &out_world_matrices) const;
        // out_matrices: joint_count * 16 floats column-major (world * inverse_bind)
        void BuildJointMatrices(ValueArray<float> &out_matrices) const;
        void SkinPositions(const SkinGeometry &geometry, ValueArray<float> &out_positions) const;
        int JointCount() const { return joint_count_; }
        int GetJointParent(int index) const
        {
            return (index >= 0 && index < joint_parents_.GetCount()) ? joint_parents_[index] : -1;
        }
        int GetJointNode(int index) const
        {
            return (index >= 0 && index < joint_nodes_.GetCount()) ? joint_nodes_[index] : -1;
        }

    private:
        int joint_count_ = 0;
        ValueArray<int32_t> joint_nodes_;
        ValueArray<int32_t> joint_parents_;
        ValueArray<float> bind_trs_;
        ValueArray<float> inverse_bind_;
        ValueArray<float> local_trs_;  // 10 floats/joint current pose
        const AnimClipAsset *clip_ = nullptr;
    };

    // Sample morph weights channel (path==3) at time; out_weights = target_count values.
    bool SampleMorphWeights(const AnimClipAsset &anim, float timeSeconds, ValueArray<float> &out_weights);
    // Apply additive morph deltas to positions: out = base + sum(w_i * delta_i).
    void ApplyMorphDeltas(const MorphAsset &morph, const ValueArray<float> &base_positions,
                          const ValueArray<float> &weights, float scale, ValueArray<float> &out_positions);
}

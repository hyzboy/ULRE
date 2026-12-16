#include <hgl/scene/mesh/SkeletalAsset.h>
#include <hgl/io/FileInputStream.h>

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <cmath>
#include <cstring>

namespace hgl::scene::skeletal
{
    namespace
    {
        uint32_t ReadU32(const uint8_t *p)
        {
            return static_cast<uint32_t>(p[0])
                 | (static_cast<uint32_t>(p[1]) << 8)
                 | (static_cast<uint32_t>(p[2]) << 16)
                 | (static_cast<uint32_t>(p[3]) << 24);
        }

        int32_t ReadI32(const uint8_t *p) { return static_cast<int32_t>(ReadU32(p)); }

        uint16_t ReadU16(const uint8_t *p)
        {
            return static_cast<uint16_t>(p[0] | (p[1] << 8));
        }

        float ReadF32(const uint8_t *p)
        {
            union { uint32_t u; float f; } v;
            v.u = ReadU32(p);
            return v.f;
        }

        void SetError(AnsiString *error, const char *msg)
        {
            if (error) *error = msg;
        }

        struct PackView
        {
            ValueArray<uint8_t> bytes;
            uint32_t count = 0;
            ValueArray<uint32_t> offsets;
            ValueArray<uint32_t> lengths;
            ValueArray<int32_t> name_offsets;
            ValueArray<int32_t> name_lengths;
        };

        bool ParsePackView(PackView &pack, AnsiString *error)
        {
            const uint8_t *b = pack.bytes.GetData();
            const int64_t total = static_cast<int64_t>(pack.bytes.GetCount());
            if (b[0] != 'M' || b[1] != 'i' || b[2] != 'n' || b[3] != 'i'
                || b[4] != 'P' || b[5] != 'a' || b[6] != 'c' || b[7] != 'k')
            { SetError(error, "bad MiniPack magic"); return false; }
            const uint32_t info_size = ReadU32(b + 8);
            const uint32_t count = ReadU32(b + 16);
            if (count > 8192) { SetError(error, "pack entry count too large"); return false; }
            const int64_t data_start = 12 + static_cast<int64_t>(info_size);
            if (data_start > total) { SetError(error, "pack info out of range"); return false; }
            int64_t pos = 20;
            if (pos + count > total) { SetError(error, "name table truncated"); return false; }
            pack.name_lengths.Resize(static_cast<int>(count));
            pack.name_offsets.Resize(static_cast<int>(count));
            for (uint32_t i = 0; i < count; ++i)
                pack.name_lengths[static_cast<int>(i)] = static_cast<int32_t>(b[pos + i]);
            pos += count;
            for (uint32_t i = 0; i < count; ++i)
            {
                pack.name_offsets[static_cast<int>(i)] = static_cast<int32_t>(pos);
                const int64_t len = pack.name_lengths[static_cast<int>(i)];
                if (pos + len + 1 > total) { SetError(error, "names truncated"); return false; }
                pos += len + 1;
            }
            if (pos + static_cast<int64_t>(count) * 8 > total) { SetError(error, "directory truncated"); return false; }
            pack.offsets.Resize(static_cast<int>(count));
            pack.lengths.Resize(static_cast<int>(count));
            for (uint32_t i = 0; i < count; ++i)
                pack.offsets[static_cast<int>(i)] = ReadU32(b + pos + i * 4);
            pos += count * 4;
            for (uint32_t i = 0; i < count; ++i)
                pack.lengths[static_cast<int>(i)] = ReadU32(b + pos + i * 4);
            pos += count * 4;
            for (uint32_t i = 0; i < count; ++i)
            {
                const int64_t begin = data_start + pack.offsets[static_cast<int>(i)];
                const int64_t len = pack.lengths[static_cast<int>(i)];
                if (begin < 0 || begin + len > total) { SetError(error, "entry data out of range"); return false; }
                pack.offsets[static_cast<int>(i)] = static_cast<uint32_t>(begin);
            }
            pack.count = count;
            return true;
        }

        bool LoadPackFromBytes(const void *data, size_t size, PackView &pack, AnsiString *error)
        {
            pack.bytes.Clear(); pack.offsets.Clear(); pack.lengths.Clear();
            pack.name_offsets.Clear(); pack.name_lengths.Clear(); pack.count = 0;
            if (!data || size < 20 || size > static_cast<size_t>(0x7FFFFFFF))
            { SetError(error, "pack too small or too large"); return false; }
            pack.bytes.Resize(static_cast<int>(size));
            memcpy(pack.bytes.GetData(), data, size);
            return ParsePackView(pack, error);
        }

        bool LoadPackFromStream(hgl::io::InputStream *stream, PackView &pack, AnsiString *error)
        {
            pack.bytes.Clear(); pack.offsets.Clear(); pack.lengths.Clear();
            pack.name_offsets.Clear(); pack.name_lengths.Clear(); pack.count = 0;
            if (!stream) { SetError(error, "null pack stream"); return false; }
            const int64_t size = stream->GetSize();
            if (size < 20 || size > static_cast<int64_t>(0x7FFFFFFF))
            { SetError(error, "pack too small or too large"); return false; }
            pack.bytes.Resize(static_cast<int>(size));
            if (stream->Read(pack.bytes.GetData(), static_cast<int>(size)) != size)
            { SetError(error, "read pack failed"); return false; }
            return ParsePackView(pack, error);
        }

        bool LoadPack(const OSString &path, PackView &pack, AnsiString *error)
        {
            hgl::io::OpenFileInputStream in(path);
            if (!in) { SetError(error, "cannot open pack file"); return false; }
            return LoadPackFromStream(in, pack, error);
        }

        const uint8_t *FindEntry(const PackView &pack, const char *name, uint32_t &size)
        {
            const int name_len = static_cast<int>(AnsiString(name).Length());
            for (uint32_t i = 0; i < pack.count; ++i)
            {
                if (pack.name_lengths[static_cast<int>(i)] != name_len) continue;
                const char *entry_name = reinterpret_cast<const char *>(pack.bytes.GetData() + pack.name_offsets[static_cast<int>(i)]);
                bool equal = true;
                for (int k = 0; k < name_len; ++k)
                    if (entry_name[k] != name[k]) { equal = false; break; }
                if (!equal) continue;
                size = pack.lengths[static_cast<int>(i)];
                return pack.bytes.GetData() + pack.offsets[static_cast<int>(i)];
            }
            size = 0;
            return nullptr;
        }

        void Hermite(const float *v0, const float *m0, const float *v1, const float *m1,
                     float t, float dt, float *out, int comps)
        {
            const float t2 = t * t, t3 = t2 * t;
            const float h00 = 2 * t3 - 3 * t2 + 1;
            const float h10 = t3 - 2 * t2 + t;
            const float h01 = -2 * t3 + 3 * t2;
            const float h11 = t3 - t2;
            for (int c = 0; c < comps; ++c)
                out[c] = h00 * v0[c] + h10 * dt * m0[c] + h01 * v1[c] + h11 * dt * m1[c];
        }

        int FindKey(const float *times, int count, float t, float &alpha)
        {
            if (count <= 1) { alpha = 0.0f; return 0; }
            if (t <= times[0]) { alpha = 0.0f; return 0; }
            if (t >= times[count - 1]) { alpha = 0.0f; return count - 1; }
            int lo = 0, hi = count - 1;
            while (hi - lo > 1)
            {
                const int mid = (lo + hi) / 2;
                if (times[mid] <= t) lo = mid; else hi = mid;
            }
            const float dt = times[hi] - times[lo];
            alpha = dt > 1e-8f ? (t - times[lo]) / dt : 0.0f;
            return lo;
        }

        void SampleVecChannel(const AnimChannelMeta &meta, const float *times, const float *values,
                              int comps, float t, float *out)
        {
            const int tc = static_cast<int>(meta.time_count);
            const int stride = static_cast<int>(meta.stride);
            float alpha = 0.0f;
            const int i0 = FindKey(times, tc, t, alpha);
            const int i1 = (i0 + 1 < tc) ? i0 + 1 : i0;
            const float *k0 = values + static_cast<size_t>(i0) * stride;
            const float *k1 = values + static_cast<size_t>(i1) * stride;
            if (meta.interpolation == 1) // Step
            {
                for (int c = 0; c < comps; ++c) out[c] = k0[c];
                return;
            }
            if (meta.interpolation == 2 && comps != 4) // CubicSpline vec3 (in, value, out)
            {
                const float dt = times[i1] - times[i0];
                Hermite(k0 + comps, k0 + 2 * comps, k1 + comps, k1, alpha, dt, out, comps);
                return;
            }
            // Linear (or quaternion fallback): k0/k1 point at value components
            const float *v0 = (meta.interpolation == 2) ? (k0 + comps) : k0;
            const float *v1 = (meta.interpolation == 2) ? (k1 + comps) : k1;
            for (int c = 0; c < comps; ++c)
                out[c] = v0[c] + (v1[c] - v0[c]) * alpha;
        }
    }

    namespace
    {
    bool DecodeSkeleton(PackView &pack, SkeletonAsset &out, AnsiString *error)
    {
        out.Clear();
        uint32_t hs = 0, ps = 0, bs = 0, is = 0;
        const uint8_t *hdr = FindEntry(pack, "SkeletonHeader", hs);
        const uint8_t *parents = FindEntry(pack, "SkeletonParents", ps);
        const uint8_t *bind = FindEntry(pack, "SkeletonBindTRS", bs);
        const uint8_t *ibm = FindEntry(pack, "SkeletonInverseBind", is);
        if (!hdr || hs < sizeof(SkeletonHeader)) { SetError(error, "missing SkeletonHeader"); return false; }
        const uint32_t magic = ReadU32(hdr + 0);
        const uint32_t ver = ReadU32(hdr + 4);
        const uint32_t jc = ReadU32(hdr + 8);
        out.skeleton_root = ReadI32(hdr + 12);
        if (magic != 0x4C454B53u || ver != 1u || jc == 0)
        { SetError(error, "bad SkeletonHeader"); return false; }
        if (!parents || ps != jc * 4u) { SetError(error, "SkeletonParents missing/size"); return false; }
        if (!bind || bs != jc * 10u * 4u) { SetError(error, "SkeletonBindTRS missing/size"); return false; }
        if (!ibm || is != jc * 16u * 4u) { SetError(error, "SkeletonInverseBind missing/size"); return false; }
        out.joint_parents.Resize(static_cast<int>(jc));
        out.bind_trs.Resize(static_cast<int>(jc * 10u));
        out.inverse_bind.Resize(static_cast<int>(jc * 16u));
        for (uint32_t i = 0; i < jc; ++i)
        {
            out.joint_parents[static_cast<int>(i)] = ReadI32(parents + i * 4u);
            for (uint32_t k = 0; k < 10u; ++k)
                out.bind_trs[static_cast<int>(i * 10u + k)] = ReadF32(bind + (i * 10u + k) * 4u);
            for (uint32_t k = 0; k < 16u; ++k)
                out.inverse_bind[static_cast<int>(i * 16u + k)] = ReadF32(ibm + (i * 16u + k) * 4u);
        }
        // Names and node indices are optional for animation-only use.
        uint32_t ns = 0, nis = 0;
        const uint8_t *names = FindEntry(pack, "SkeletonNames", ns);
        const uint8_t *nodes = FindEntry(pack, "SkeletonNodes", nis);
        if (names)
        {
            uint32_t pos = 0;
            for (uint32_t i = 0; i < jc && pos < ns; ++i)
            {
                uint32_t begin = pos;
                while (pos < ns && names[pos] != 0) ++pos;
                AnsiString *slot = out.joint_names.Create();
                if (slot)
                    *slot = AnsiString(reinterpret_cast<const char *>(names + begin), static_cast<int>(pos - begin));
                ++pos;
            }
        }
        if (nodes && nis == jc * 4u)
        {
            out.joint_nodes.Resize(static_cast<int>(jc));
            for (uint32_t i = 0; i < jc; ++i)
                out.joint_nodes[static_cast<int>(i)] = ReadI32(nodes + i * 4u);
        }
        return true;
    }

    bool DecodeAnimClip(PackView &pack, AnimClipAsset &out, AnsiString *error)
    {
        out.Clear();
        uint32_t hs = 0;
        const uint8_t *hdr = FindEntry(pack, "AnimationHeader", hs);
        if (!hdr || hs < sizeof(AnimHeader)) { SetError(error, "missing AnimationHeader"); return false; }
        const uint32_t magic = ReadU32(hdr + 0);
        const uint32_t ver = ReadU32(hdr + 4);
        const uint32_t cc = ReadU32(hdr + 8);
        if (magic != 0x4D494E41u || (ver != 1u && ver != 2u)) { SetError(error, "bad AnimationHeader"); return false; }
        out.version = ver;
        out.metas.Resize(static_cast<int>(cc));
        out.time_offsets.Resize(static_cast<int>(cc));
        out.value_offsets.Resize(static_cast<int>(cc));
        const int meta_size = (ver >= 2) ? 28 : 20;
        for (uint32_t ci = 0; ci < cc; ++ci)
        {
            AnsiString prefix("channel_");
            prefix += AnsiString::numberOf(static_cast<uint32_t>(ci));
            AnsiString meta_name = prefix + "_meta";
            AnsiString times_name = prefix + "_times";
            AnsiString values_name = prefix + "_values";
            uint32_t ms = 0, ts = 0, vs = 0;
            const uint8_t *mp = FindEntry(pack, meta_name.c_str(), ms);
            const uint8_t *tp = FindEntry(pack, times_name.c_str(), ts);
            const uint8_t *vp = FindEntry(pack, values_name.c_str(), vs);
            if (!mp || ms < static_cast<uint32_t>(meta_size) || !tp || !vp)
            { SetError(error, "animation channel entries missing"); return false; }
            AnimChannelMeta meta{};
            meta.node = ReadI32(mp + 0);
            meta.path = ReadU32(mp + 4);
            meta.interpolation = ReadU32(mp + 8);
            meta.time_count = ReadU32(mp + 12);
            meta.value_count = ReadU32(mp + 16);
            if (ver >= 2)
            {
                meta.stride = ReadU32(mp + 20);
                meta.target_count = ReadU32(mp + 24);
            }
            else
            {
                meta.stride = meta.time_count ? (meta.value_count / meta.time_count) : 0;
                meta.target_count = 0;
            }
            if (ts != meta.time_count * 4u || vs != meta.value_count * 4u)
            { SetError(error, "animation channel data size mismatch"); return false; }
            out.metas[static_cast<int>(ci)] = meta;
            out.time_offsets[static_cast<int>(ci)] = out.times.GetCount();
            for (uint32_t k = 0; k < meta.time_count; ++k)
                out.times.Add(ReadF32(tp + k * 4u));
            out.value_offsets[static_cast<int>(ci)] = out.values.GetCount();
            for (uint32_t k = 0; k < meta.value_count; ++k)
                out.values.Add(ReadF32(vp + k * 4u));
        }
        return true;
    }
    }//anonymous namespace

    bool LoadSkeletonAsset(const OSString &path, SkeletonAsset &out, AnsiString *error)
    {
        out.Clear();
        PackView pack;
        if (!LoadPack(path, pack, error)) return false;
        return DecodeSkeleton(pack, out, error);
    }

    bool LoadSkeletonAssetFromBytes(const void *bytes, size_t size, SkeletonAsset &out, AnsiString *error)
    {
        out.Clear();
        PackView pack;
        if (!LoadPackFromBytes(bytes, size, pack, error)) return false;
        return DecodeSkeleton(pack, out, error);
    }

    bool LoadSkeletonAssetFromStream(hgl::io::InputStream *stream, SkeletonAsset &out, AnsiString *error)
    {
        out.Clear();
        PackView pack;
        if (!LoadPackFromStream(stream, pack, error)) return false;
        return DecodeSkeleton(pack, out, error);
    }

    bool LoadAnimClipAsset(const OSString &path, AnimClipAsset &out, AnsiString *error)
    {
        out.Clear();
        PackView pack;
        if (!LoadPack(path, pack, error)) return false;
        return DecodeAnimClip(pack, out, error);
    }

    bool LoadAnimClipAssetFromBytes(const void *bytes, size_t size, AnimClipAsset &out, AnsiString *error)
    {
        out.Clear();
        PackView pack;
        if (!LoadPackFromBytes(bytes, size, pack, error)) return false;
        return DecodeAnimClip(pack, out, error);
    }

    bool LoadAnimClipAssetFromStream(hgl::io::InputStream *stream, AnimClipAsset &out, AnsiString *error)
    {
        out.Clear();
        PackView pack;
        if (!LoadPackFromStream(stream, pack, error)) return false;
        return DecodeAnimClip(pack, out, error);
    }

    bool LoadSkinGeometry(const OSString &geometryPath, SkinGeometry &out, AnsiString *error)
    {
        out.Clear();
        PackView pack;
        if (!LoadPack(geometryPath, pack, error)) return false;
        uint32_t ms = 0, js = 0, ws = 0, ps = 0;
        const uint8_t *meta = FindEntry(pack, "skin_meta", ms);
        const uint8_t *joints = FindEntry(pack, "skin_joints", js);
        const uint8_t *weights = FindEntry(pack, "skin_weights", ws);
        const uint8_t *pos = FindEntry(pack, "POSITION", ps);
        if (!meta || ms < 12) { SetError(error, "skin_meta missing"); return false; }
        const uint32_t vc = ReadU32(meta + 0);
        const uint32_t jpv = ReadU32(meta + 4);
        if (jpv != 4) { SetError(error, "only 4 joints per vertex supported"); return false; }
        if (!joints || js != vc * 4u * 2u) { SetError(error, "skin_joints missing/size"); return false; }
        if (!weights || ws != vc * 4u * 4u) { SetError(error, "skin_weights missing/size"); return false; }
        if (!pos || ps < vc * 3u * 4u) { SetError(error, "POSITION missing/size"); return false; }
        out.vertex_count = vc;
        out.positions.Resize(static_cast<int>(vc * 3u));
        for (uint32_t i = 0; i < vc * 3u; ++i)
            out.positions[static_cast<int>(i)] = ReadF32(pos + i * 4u);
        out.joints.Resize(static_cast<int>(vc * 4u));
        for (uint32_t i = 0; i < vc * 4u; ++i)
            out.joints[static_cast<int>(i)] = ReadU16(joints + i * 2u);
        out.weights.Resize(static_cast<int>(vc * 4u));
        for (uint32_t i = 0; i < vc * 4u; ++i)
            out.weights[static_cast<int>(i)] = ReadF32(weights + i * 4u);
        return true;
    }

    bool LoadMorphAsset(const OSString &geometryPath, MorphAsset &out, AnsiString *error)
    {
        out.Clear();
        PackView pack;
        if (!LoadPack(geometryPath, pack, error)) return false;
        uint32_t ms = 0;
        const uint8_t *meta = FindEntry(pack, "morph_meta", ms);
        if (!meta || ms < 8) { SetError(error, "morph_meta missing"); return false; }
        const uint32_t target_count = ReadU32(meta + 0);
        out.vertex_count = ReadU32(meta + 4);
        out.metas.Resize(static_cast<int>(target_count));
        out.pos_offsets.Resize(static_cast<int>(target_count));
        out.norm_offsets.Resize(static_cast<int>(target_count));
        uint32_t pos = 8;
        for (uint32_t i = 0; i < target_count; ++i)
        {
            if (pos + 17 > ms) { SetError(error, "morph_meta truncated"); return false; }
            MorphMeta m{};
            m.flags = meta[pos]; pos += 1;
            m.pos_count = ReadU32(meta + pos); pos += 4;
            m.norm_count = ReadU32(meta + pos); pos += 4;
            m.tan_count = ReadU32(meta + pos); pos += 4;
            m.default_weight = ReadF32(meta + pos); pos += 4;
            out.metas[static_cast<int>(i)] = m;
            out.pos_offsets[static_cast<int>(i)] = out.positions.GetCount();
            out.norm_offsets[static_cast<int>(i)] = out.normals.GetCount();
            AnsiString base("morph_target_");
            base += AnsiString::numberOf(i);
            uint32_t sz = 0;
            const uint8_t *p = FindEntry(pack, (base + "_positions").c_str(), sz);
            if (p && sz == m.pos_count * 4u)
                for (uint32_t k = 0; k < m.pos_count; ++k)
                    out.positions.Add(ReadF32(p + k * 4u));
            const uint8_t *n = FindEntry(pack, (base + "_normals").c_str(), sz);
            if (n && sz == m.norm_count * 4u)
                for (uint32_t k = 0; k < m.norm_count; ++k)
                    out.normals.Add(ReadF32(n + k * 4u));
        }
        return true;
    }

    bool SampleMorphWeights(const AnimClipAsset &anim, float timeSeconds, ValueArray<float> &out_weights)
    {
        out_weights.Clear();
        for (int ci = 0; ci < anim.metas.GetCount(); ++ci)
        {
            const AnimChannelMeta &meta = anim.metas[ci];
            if (meta.path != 3 || meta.target_count == 0 || meta.time_count == 0) continue;
            const float *times = anim.times.GetData() + anim.time_offsets[ci];
            const float *values = anim.values.GetData() + anim.value_offsets[ci];
            const int tc = static_cast<int>(meta.time_count);
            const int stride = static_cast<int>(meta.stride);
            const int width = static_cast<int>(meta.target_count);
            float alpha = 0.0f;
            const int i0 = FindKey(times, tc, timeSeconds, alpha);
            const int i1 = (i0 + 1 < tc) ? i0 + 1 : i0;
            const int base0 = (meta.interpolation == 2) ? width : 0;
            const int base1 = (meta.interpolation == 2) ? width : 0;
            out_weights.Resize(width);
            for (int k = 0; k < width; ++k)
            {
                const float v0 = values[i0 * stride + base0 + k];
                const float v1 = values[i1 * stride + base1 + k];
                out_weights[k] = v0 + (v1 - v0) * alpha;
            }
            return true;
        }
        return false;
    }

    void ApplyMorphDeltas(const MorphAsset &morph, const ValueArray<float> &base_positions,
                          const ValueArray<float> &weights, float scale, ValueArray<float> &out_positions)
    {
        out_positions = base_positions;
        for (int ti = 0; ti < morph.metas.GetCount() && ti < weights.GetCount(); ++ti)
        {
            const MorphMeta &m = morph.metas[ti];
            if (!(m.flags & 1u)) continue;
            const float w = weights[ti] * scale;
            const int off = morph.pos_offsets[ti];
            for (int k = 0; k < static_cast<int>(m.pos_count) && k < out_positions.GetCount(); ++k)
                out_positions[k] += w * morph.positions[off + k];
        }
    }

    void SkeletalAnimator::Initialize(const SkeletonAsset &skeleton)
    {
        joint_count_ = skeleton.JointCount();
        joint_nodes_ = skeleton.joint_nodes;
        joint_parents_ = skeleton.joint_parents;
        bind_trs_ = skeleton.bind_trs;
        inverse_bind_ = skeleton.inverse_bind;
        local_trs_ = skeleton.bind_trs;
        clip_ = nullptr;
    }

    void SkeletalAnimator::BindClip(const AnimClipAsset *clip)
    {
        clip_ = clip;
    }

    void SkeletalAnimator::Sample(float timeSeconds)
    {
        if (joint_count_ <= 0) return;
        local_trs_ = bind_trs_;
        if (!clip_ || clip_->ChannelCount() == 0) return;
        for (int j = 0; j < joint_count_; ++j)
        {
            const int32_t node = (j < joint_nodes_.GetCount()) ? joint_nodes_[j] : -1;
            for (int ci = 0; ci < clip_->ChannelCount(); ++ci)
            {
                const AnimChannelMeta &meta = clip_->metas[ci];
                if (meta.node != node || meta.path > 2 || meta.time_count == 0) continue;
                const float *times = clip_->times.GetData() + clip_->time_offsets[ci];
                const float *values = clip_->values.GetData() + clip_->value_offsets[ci];
                float *dst = local_trs_.GetData() + j * 10;
                if (meta.path == 0)      SampleVecChannel(meta, times, values, 3, timeSeconds, dst + 0);
                else if (meta.path == 1)
                {
                    float q[4];
                    SampleVecChannel(meta, times, values, 4, timeSeconds, q);
                    dst[3] = q[0]; dst[4] = q[1]; dst[5] = q[2]; dst[6] = q[3];
                }
                else if (meta.path == 2) SampleVecChannel(meta, times, values, 3, timeSeconds, dst + 7);
            }
        }
    }

    void SkeletalAnimator::BuildWorldMatrices(ValueArray<float> &out_world_matrices) const
    {
        out_world_matrices.Clear();
        if (joint_count_ <= 0) return;
        ValueArray<glm::mat4> world;
        world.Resize(joint_count_);
        for (int j = 0; j < joint_count_; ++j)
        {
            const float *trs = local_trs_.GetData() + j * 10;
            const glm::vec3 t(trs[0], trs[1], trs[2]);
            const glm::quat r(trs[6], trs[3], trs[4], trs[5]); // w,x,y,z
            const glm::vec3 s(trs[7], trs[8], trs[9]);
            const glm::mat4 local = glm::translate(glm::mat4(1.0f), t)
                                  * glm::mat4_cast(r)
                                  * glm::scale(glm::mat4(1.0f), s);
            const int parent = (j < joint_parents_.GetCount()) ? joint_parents_[j] : -1;
            if (parent >= 0 && parent < j)
                world[j] = world[parent] * local;
            else
                world[j] = local;
        }
        out_world_matrices.Resize(joint_count_ * 16);
        for (int j = 0; j < joint_count_; ++j)
        {
            const float *p = glm::value_ptr(world[j]);
            for (int k = 0; k < 16; ++k)
                out_world_matrices[j * 16 + k] = p[k];
        }
    }

    void SkeletalAnimator::BuildJointMatrices(ValueArray<float> &out_matrices) const
    {
        out_matrices.Clear();
        if (joint_count_ <= 0) return;
        ValueArray<float> world_flat;
        BuildWorldMatrices(world_flat);
        out_matrices.Resize(joint_count_ * 16);
        for (int j = 0; j < joint_count_; ++j)
        {
            const glm::mat4 world = glm::make_mat4(world_flat.GetData() + j * 16);
            const glm::mat4 inv = glm::make_mat4(inverse_bind_.GetData() + j * 16);
            const glm::mat4 skin = world * inv;
            const float *p = glm::value_ptr(skin);
            for (int k = 0; k < 16; ++k)
                out_matrices[j * 16 + k] = p[k];
        }
    }

    void SkeletalAnimator::SkinPositions(const SkinGeometry &geometry, ValueArray<float> &out_positions) const
    {
        out_positions.Clear();
        if (joint_count_ <= 0) { out_positions = geometry.positions; return; }
        ValueArray<float> palette;
        BuildJointMatrices(palette);
        const int vc = static_cast<int>(geometry.vertex_count);
        out_positions.Resize(vc * 3);
        for (int v = 0; v < vc; ++v)
        {
            const glm::vec4 p(geometry.positions[v * 3 + 0], geometry.positions[v * 3 + 1], geometry.positions[v * 3 + 2], 1.0f);
            glm::vec4 acc(0.0f);
            float wsum = 0.0f;
            for (int k = 0; k < 4; ++k)
            {
                const float w = geometry.weights[v * 4 + k];
                if (w == 0.0f) continue;
                const int j = static_cast<int>(geometry.joints[v * 4 + k]);
                if (j < 0 || j >= joint_count_) continue;
                const float *m = palette.GetData() + j * 16;
                glm::vec4 tp;
                for (int row = 0; row < 4; ++row)
                    tp[row] = m[0 * 4 + row] * p.x + m[1 * 4 + row] * p.y + m[2 * 4 + row] * p.z + m[3 * 4 + row] * p.w;
                acc += w * tp;
                wsum += w;
            }
            if (wsum <= 1e-6f)
                acc = p;
            out_positions[v * 3 + 0] = acc.x;
            out_positions[v * 3 + 1] = acc.y;
            out_positions[v * 3 + 2] = acc.z;
        }
    }
}

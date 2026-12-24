#include<hgl/scene/impostor/ImpostorViews.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<glm/gtc/matrix_transform.hpp>
#include<cmath>

using namespace hgl;
using namespace hgl::scene::impostor;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestImpostorViews 失败: %s", what);
        }
        else
            ++g_passed;
        return ok;
    }

    bool Near(const float a, const float b, const float eps = 1.0e-4f) { return std::fabs(a - b) <= eps; }
    bool NearV3(const glm::vec3 &a, const glm::vec3 &b, const float eps = 1.0e-4f)
    {
        return Near(a.x, b.x, eps) && Near(a.y, b.y, eps) && Near(a.z, b.z, eps);
    }

    void CheckOrthonormal(const ImpostorCaptureView &v)
    {
        Check(Near(glm::length(v.direction), 1.0f), "direction unit");
        Check(Near(glm::length(v.right), 1.0f), "right unit");
        Check(Near(glm::length(v.up), 1.0f), "up unit");
        Check(Near(glm::dot(v.right, v.up), 0.0f), "right/up orthogonal");
        Check(Near(glm::dot(v.right, v.direction), 0.0f), "right/direction orthogonal");
        Check(Near(glm::dot(v.up, v.direction), 0.0f), "up/direction orthogonal");
        Check(NearV3(glm::cross(v.right, v.up), v.direction), "basis handedness");
        Check(Near(glm::determinant(glm::mat3(v.right, v.up, v.direction)), 1.0f), "camera basis determinant");
    }

    void TestDistributions()
    {
        ImpostorViewLayout layout;

        ImpostorViewDistributionSpec ring;
        ring.distribution = ImpostorViewDistribution::HorizontalRing;
        ring.azimuth_count = 4u;
        Check(BuildImpostorViewLayout(ring, layout) && layout.views.GetCount() == 4, "horizontal ring count");
        for (int i = 0; i < layout.views.GetCount(); ++i)
        {
            Check(Near(layout.views[i].direction.z, 0.0f), "ring elevation zero");
            CheckOrthonormal(layout.views[i]);
        }
        Check(NearV3(layout.views[0].direction, glm::vec3(1, 0, 0)), "azimuth 0 is +X");
        Check(NearV3(layout.views[1].direction, glm::vec3(0, 1, 0)), "azimuth 90 is +Y");

        ImpostorViewDistributionSpec band;
        band.distribution = ImpostorViewDistribution::LimitedPitchBand;
        band.azimuth_count = 4u;
        band.elevation_count = 3u;
        band.min_elevation_deg = -20.0f;
        band.max_elevation_deg = 20.0f;
        Check(BuildImpostorViewLayout(band, layout) && layout.views.GetCount() == 12, "pitch band count");
        Check(Near(ImpostorViewElevationDeg(layout.views[0]), -20.0f, 0.01f), "pitch band min");
        Check(Near(ImpostorViewElevationDeg(layout.views[8]), 20.0f, 0.01f), "pitch band max");
        for (int i = 0; i < layout.views.GetCount(); ++i)
            CheckOrthonormal(layout.views[i]);

        ImpostorViewDistributionSpec hemi;
        hemi.distribution = ImpostorViewDistribution::UpperHemisphere;
        hemi.azimuth_count = 4u;
        hemi.elevation_count = 3u;
        Check(BuildImpostorViewLayout(hemi, layout) && layout.views.GetCount() == 9, "hemisphere count");
        Check(layout.views[layout.views.GetCount() - 1].pole, "hemisphere north pole");
        Check(NearV3(layout.views[layout.views.GetCount() - 1].direction, glm::vec3(0, 0, 1)), "hemisphere pole direction");
        CheckOrthonormal(layout.views[layout.views.GetCount() - 1]);

        ImpostorViewDistributionSpec sphere;
        sphere.distribution = ImpostorViewDistribution::FullSphere;
        sphere.azimuth_count = 4u;
        sphere.elevation_count = 3u;
        Check(BuildImpostorViewLayout(sphere, layout) && layout.views.GetCount() == 6, "sphere count");
        Check(layout.views[0].pole && NearV3(layout.views[0].direction, glm::vec3(0, 0, -1)), "sphere south pole first");
        Check(layout.views[layout.views.GetCount() - 1].pole && NearV3(layout.views[layout.views.GetCount() - 1].direction, glm::vec3(0, 0, 1)), "sphere north pole last");
        for (int i = 0; i < layout.views.GetCount(); ++i)
            CheckOrthonormal(layout.views[i]);

        // I20: Octahedral full-sphere & upper-hemisphere distributions, seams, poles, and weighted blending.
        ImpostorViewDistributionSpec oct_full;
        oct_full.distribution = ImpostorViewDistribution::Octahedral;
        oct_full.azimuth_count = 8u;
        oct_full.min_elevation_deg = -90.0f;
        Check(BuildImpostorViewLayout(oct_full, layout)
           && layout.atlas_grid_size == 8u && layout.views.GetCount() == 64, "octahedral full 8x8 count");
        for (int i = 0; i < layout.views.GetCount(); ++i)
            CheckOrthonormal(layout.views[i]);
        // Round-trip encode/decode across poles and seams.
        const glm::vec3 probe_dirs[] = {
            glm::vec3(0, 0, 1), glm::vec3(0, 0, -1),
            glm::vec3(1, 0, 0), glm::vec3(-1, 0, 0),
            glm::vec3(0, 1, 0), glm::vec3(0, -1, 0),
            glm::normalize(glm::vec3(0.4f, -0.7f, -0.3f)),
        };
        for (const glm::vec3 &pd : probe_dirs)
        {
            const glm::vec3 dec = OctahedralDecodeFull(OctahedralEncodeFull(pd));
            Check(NearV3(dec, pd, 1.0e-3f), "octahedral full encode/decode round-trip");
        }

        ImpostorViewDistributionSpec oct_hemi;
        oct_hemi.distribution = ImpostorViewDistribution::Octahedral;
        oct_hemi.azimuth_count = 6u;
        oct_hemi.min_elevation_deg = 0.0f;
        Check(BuildImpostorViewLayout(oct_hemi, layout)
           && layout.atlas_grid_size == 6u && layout.views.GetCount() == 36, "octahedral hemi 6x6 count");
        for (int i = 0; i < layout.views.GetCount(); ++i)
            Check(layout.views[i].direction.z >= -1.0e-5f, "octahedral hemi z >= 0");

        ImpostorViewDistributionSpec oct_min;
        oct_min.distribution = ImpostorViewDistribution::Octahedral;
        oct_min.azimuth_count = 2u;
        oct_min.min_elevation_deg = -90.0f;
        Check(!BuildImpostorViewLayout(oct_min, layout),
              "octahedral full grid rejects degenerate 2x2 equatorial-only grid");
        oct_min.azimuth_count = 3u;
        Check(BuildImpostorViewLayout(oct_min, layout) && layout.views.GetCount() == 9,
              "octahedral minimum full grid is 3x3");
        bool has_upper = false, has_lower = false;
        for (int i = 0; i < layout.views.GetCount(); ++i)
        {
            has_upper = has_upper || layout.views[i].direction.z > 0.5f;
            has_lower = has_lower || layout.views[i].direction.z < -0.5f;
        }
        Check(has_upper && has_lower, "minimum full octahedral grid spans both hemispheres");

        ImpostorViewDistributionSpec oct_hemi_one;
        oct_hemi_one.distribution = ImpostorViewDistribution::Octahedral;
        oct_hemi_one.azimuth_count = 1u;
        oct_hemi_one.min_elevation_deg = 0.0f;
        Check(!BuildImpostorViewLayout(oct_hemi_one, layout), "octahedral hemisphere rejects 1x1");

        for (uint32_t grid = 3u; grid <= 12u; ++grid)
        {
            ImpostorViewDistributionSpec full_spec;
            full_spec.distribution = ImpostorViewDistribution::Octahedral;
            full_spec.azimuth_count = grid;
            full_spec.min_elevation_deg = -90.0f;
            if (!Check(BuildImpostorViewLayout(full_spec, layout)
                    && layout.views.GetCount() == static_cast<int>(grid * grid),
                       "octahedral full grid count"))
                break;
            bool distinct = true;
            for (int i = 0; i < layout.views.GetCount() && distinct; ++i)
                for (int j = i + 1; j < layout.views.GetCount(); ++j)
                    if (glm::dot(layout.views[i].direction, layout.views[j].direction) >= 0.9999f)
                    {
                        distinct = false;
                        break;
                    }
            if (!Check(distinct, "octahedral full cell centers have distinct directions (no boundary duplicates)"))
                break;
        }
        for (uint32_t grid = 2u; grid <= 12u; ++grid)
        {
            ImpostorViewDistributionSpec hemi_spec;
            hemi_spec.distribution = ImpostorViewDistribution::Octahedral;
            hemi_spec.azimuth_count = grid;
            hemi_spec.min_elevation_deg = 0.0f;
            if (!Check(BuildImpostorViewLayout(hemi_spec, layout)
                    && layout.views.GetCount() == static_cast<int>(grid * grid),
                       "octahedral hemisphere grid count"))
                break;
            bool distinct = true;
            for (int i = 0; i < layout.views.GetCount() && distinct; ++i)
                for (int j = i + 1; j < layout.views.GetCount(); ++j)
                    if (glm::dot(layout.views[i].direction, layout.views[j].direction) >= 0.9999f)
                    {
                        distinct = false;
                        break;
                    }
            if (!Check(distinct, "octahedral hemisphere cell centers have distinct directions"))
                break;
        }

        // Weighted view blending with partial readiness must never pick unready views.
        ValueArray<ImpostorViewState> states;
        states.Resize(layout.views.GetCount());
        for (int i = 0; i < states.GetCount(); ++i)
            states[i] = ImpostorViewState::Missing;
        states[0] = ImpostorViewState::Ready;
        states[5] = ImpostorViewState::Ready;
        ImpostorViewBlendSelection blend;
        Check(SelectImpostorViewWeighted(layout, glm::normalize(glm::vec3(0.2f, 0.3f, 0.9f)),
                                         ImpostorOutsidePolicy::NearestEdge,
                                         states.GetData(), static_cast<uint32_t>(states.GetCount()),
                                         ImpostorMissingViewPolicy::NearestReadyWithinAngle, 180.0f,
                                         blend)
           && !blend.fallback_to_model && blend.count >= 1u && blend.count <= 2u,
              "weighted blending respects partial readiness");
        float wsum = 0.0f;
        for (uint32_t bi = 0u; bi < blend.count; ++bi)
        {
            Check(states[static_cast<int>(blend.layers[bi])] == ImpostorViewState::Ready,
                  "blended layer must be Ready");
            wsum += blend.weights[bi];
        }
        Check(Near(wsum, 1.0f, 1.0e-3f), "normalized blend weights sum to 1");

        // Explicit fallback policy: an unready nearest view falls back to the model even if
        // some unrelated view is ready. Approximate policy must respect its angular budget.
        ImpostorViewLayout ring4;
        ImpostorViewDistributionSpec ring_spec;
        ring_spec.distribution = ImpostorViewDistribution::HorizontalRing;
        ring_spec.azimuth_count = 4u;
        Check(BuildImpostorViewLayout(ring_spec, ring4), "ring4 for readiness tests");
        ValueArray<ImpostorViewState> partial;
        partial.Resize(4);
        partial[0] = ImpostorViewState::Missing;
        partial[1] = ImpostorViewState::Ready;
        partial[2] = ImpostorViewState::Queued;
        partial[3] = ImpostorViewState::Failed;
        Check(SelectImpostorViewWeighted(ring4, glm::vec3(1, 0, 0),
                                         ImpostorOutsidePolicy::FallbackToModel,
                                         partial.GetData(), 4u,
                                         ImpostorMissingViewPolicy::FallbackToModel, 180.0f, blend)
           && blend.fallback_to_model && blend.count == 0u,
              "default missing policy falls back when nearest view is not ready");
        Check(SelectImpostorViewWeighted(ring4, glm::vec3(1, 0, 0),
                                         ImpostorOutsidePolicy::FallbackToModel,
                                         partial.GetData(), 4u,
                                         ImpostorMissingViewPolicy::NearestReadyWithinAngle, 30.0f, blend)
           && blend.fallback_to_model && blend.count == 0u,
              "nearest-ready policy falls back when no ready view is within angle budget");
        Check(SelectImpostorViewWeighted(ring4, glm::vec3(1, 0, 0),
                                         ImpostorOutsidePolicy::FallbackToModel,
                                         partial.GetData(), 4u,
                                         ImpostorMissingViewPolicy::NearestReadyWithinAngle, 100.0f, blend)
           && !blend.fallback_to_model && blend.count == 1u
           && blend.layers[0] == 1u && Near(blend.weights[0], 1.0f),
              "nearest-ready policy selects only ready layer within angle budget");
        partial[0] = ImpostorViewState::Ready;
        partial[1] = ImpostorViewState::Ready;
        Check(SelectImpostorViewWeighted(ring4, glm::vec3(1, 0, 0),
                                         ImpostorOutsidePolicy::FallbackToModel,
                                         partial.GetData(), 4u,
                                         ImpostorMissingViewPolicy::FallbackToModel, 180.0f, blend)
           && !blend.fallback_to_model && blend.count == 1u
           && blend.layers[0] == 0u && Near(blend.weights[0], 1.0f),
              "exact ready view does not blend unready neighbors");

        // Weights remain normalized and continuous across a Voronoi boundary.
        ValueArray<ImpostorViewState> all_ready;
        all_ready.Resize(4);
        for (int i = 0; i < 4; ++i)
            all_ready[i] = ImpostorViewState::Ready;
        ImpostorViewBlendSelection before, at, after;
        const float mid = 45.0f * 3.14159265358979323846f / 180.0f;
        Check(SelectImpostorViewWeighted(ring4, glm::vec3(std::cos(mid - 1e-3f), std::sin(mid - 1e-3f), 0), ImpostorOutsidePolicy::FallbackToModel, all_ready.GetData(), 4u, ImpostorMissingViewPolicy::FallbackToModel, 180.0f, before)
           && SelectImpostorViewWeighted(ring4, glm::vec3(std::cos(mid), std::sin(mid), 0), ImpostorOutsidePolicy::FallbackToModel, all_ready.GetData(), 4u, ImpostorMissingViewPolicy::FallbackToModel, 180.0f, at)
           && SelectImpostorViewWeighted(ring4, glm::vec3(std::cos(mid + 1e-3f), std::sin(mid + 1e-3f), 0), ImpostorOutsidePolicy::FallbackToModel, all_ready.GetData(), 4u, ImpostorMissingViewPolicy::FallbackToModel, 180.0f, after),
              "weighted boundary samples succeed");
        auto weight_for = [](const ImpostorViewBlendSelection &s, uint32_t layer) -> float
        {
            for (uint32_t i = 0u; i < s.count; ++i)
                if (s.layers[i] == layer)
                    return s.weights[i];
            return 0.0f;
        };
        Check(Near(weight_for(before, 0), 0.5f, 0.01f) && Near(weight_for(before, 1), 0.5f, 0.01f)
           && Near(weight_for(after, 0), 0.5f, 0.01f) && Near(weight_for(after, 1), 0.5f, 0.01f),
              "ring blend is symmetric and continuous at the cell boundary");

        ImpostorViewLayout ring16;
        ImpostorViewDistributionSpec ring16_spec;
        ring16_spec.distribution = ImpostorViewDistribution::HorizontalRing;
        ring16_spec.azimuth_count = 16u;
        Check(BuildImpostorViewLayout(ring16_spec, ring16), "ring16 for blend cutoff test");
        ValueArray<ImpostorViewState> ring16_ready;
        ring16_ready.Resize(16);
        for (int i = 0; i < 16; ++i)
            ring16_ready[i] = ImpostorViewState::Ready;
        const float az = -104.270774f * 3.14159265358979323846f / 180.0f;
        ImpostorViewBlendSelection ring16_blend;
        Check(SelectImpostorViewWeighted(ring16, glm::vec3(std::cos(az), std::sin(az), 0.0f),
                                         ImpostorOutsidePolicy::NearestEdge,
                                         ring16_ready.GetData(), 16u,
                                         ImpostorMissingViewPolicy::FallbackToModel, 180.0f,
                                         ring16_blend),
              "ring16 off-cell direction selects");
        Check(ring16_blend.count == 3u && ring16_blend.layers[0] == 11u
           && ring16_blend.layers[1] == 12u
           && Near(ring16_blend.weights[0], 0.557f, 0.02f)
           && Near(ring16_blend.weights[1], 0.443f, 0.02f)
           && ring16_blend.weights[2] == 0.0f,
              "blend cutoff excludes far third ring view");

        ImpostorViewDistributionSpec bad;
        bad.distribution = ImpostorViewDistribution::HorizontalRing;
        bad.azimuth_count = 0u;
        Check(!BuildImpostorViewLayout(bad, layout), "reject zero azimuth");
        bad.azimuth_count = 4u;
        bad.base_elevation_deg = 90.0f;
        Check(!BuildImpostorViewLayout(bad, layout), "reject degenerate pole ring");
        bad.azimuth_count = kImpostorViewLimit + 1u;
        Check(!BuildImpostorViewLayout(bad, layout), "reject excessive views");
        band.min_elevation_deg = 90.0f;
        band.max_elevation_deg = 80.0f;
        Check(!BuildImpostorViewLayout(band, layout), "reject inverted pitch band");
        sphere.elevation_count = 3u;
        sphere.azimuth_count = kImpostorViewLimit;
        Check(!BuildImpostorViewLayout(sphere, layout), "reject excessive sphere views");
    }

    void TestSelection()
    {
        ImpostorViewLayout ring;
        ImpostorViewDistributionSpec spec;
        spec.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.azimuth_count = 4u;
        Check(BuildImpostorViewLayout(spec, ring), "ring build");

        ImpostorViewSelection sel;
        Check(SelectImpostorView(ring, glm::vec3(1, 0, 0), ImpostorOutsidePolicy::FallbackToModel, sel), "select exact");
        Check(sel.layer == 0u && sel.in_domain && !sel.fallback_to_model, "exact layer zero");

        const float delta = 10.0f * 3.14159265358979323846f / 180.0f;
        Check(SelectImpostorView(ring, glm::vec3(std::cos(delta), std::sin(delta), 0.0f), ImpostorOutsidePolicy::FallbackToModel, sel), "select rotated");
        Check(sel.layer == 0u && sel.in_domain, "low tie picks lowest layer");

        Check(SelectImpostorView(ring, glm::vec3(1, 0, 0.5f), ImpostorOutsidePolicy::FallbackToModel, sel), "outside evaluate");
        Check(sel.fallback_to_model && !sel.in_domain, "outside defaults to fallback");
        Check(SelectImpostorView(ring, glm::vec3(1, 0, 0.5f), ImpostorOutsidePolicy::NearestEdge, sel), "outside nearest evaluate");
        Check(!sel.fallback_to_model && !sel.in_domain && sel.layer == 0u, "outside nearest picks edge");

        Check(!SelectImpostorView(ring, glm::vec3(0), ImpostorOutsidePolicy::FallbackToModel, sel), "reject zero direction");

        ImpostorViewLayout sphere;
        spec.distribution = ImpostorViewDistribution::FullSphere;
        spec.azimuth_count = 4u;
        spec.elevation_count = 3u;
        Check(BuildImpostorViewLayout(spec, sphere), "sphere build");
        Check(SelectImpostorView(sphere, glm::vec3(0, 0, -1), ImpostorOutsidePolicy::FallbackToModel, sel), "select south pole");
        Check(sel.layer == 0u && sel.in_domain, "south pole layer");
        Check(SelectImpostorView(sphere, glm::vec3(0, 0, 1), ImpostorOutsidePolicy::FallbackToModel, sel), "select north pole");
        Check(sel.layer == 5u && sel.in_domain, "north pole layer");
    }

    void TestLocalDirection()
    {
        glm::vec3 local(0.0f);
        bool in_domain = false;
        const glm::mat4 identity(1.0f);
        Check(ComputeLocalViewDirection(identity, glm::vec3(0), glm::vec3(5, 0, 0), false, glm::vec3(0), local, in_domain), "perspective local dir");
        Check(NearV3(local, glm::vec3(1, 0, 0)), "perspective direction toward camera");

        Check(ComputeLocalViewDirection(identity, glm::vec3(0), glm::vec3(0), true, glm::vec3(-1, 0, 0), local, in_domain), "orthographic local dir");
        Check(NearV3(local, glm::vec3(1, 0, 0)), "orthographic reverse view direction");

        const glm::mat4 rotate = glm::rotate(glm::mat4(1.0f), glm::radians(90.0f), glm::vec3(0, 0, 1));
        Check(ComputeLocalViewDirection(rotate, glm::vec3(0), glm::vec3(5, 0, 0), false, glm::vec3(0), local, in_domain), "rotated local dir");
        Check(NearV3(local, glm::vec3(0, -1, 0)), "world direction transformed to local");

        const glm::mat4 reflected = glm::scale(glm::mat4(1.0f), glm::vec3(-1, 1, 1));
        Check(!ComputeLocalViewDirection(reflected, glm::vec3(0), glm::vec3(5, 0, 0), false, glm::vec3(0), local, in_domain), "reject negative scale");
        Check(!ComputeLocalViewDirection(glm::mat4(0.0f), glm::vec3(0), glm::vec3(5, 0, 0), false, glm::vec3(0), local, in_domain), "reject degenerate matrix");
        Check(!ComputeLocalViewDirection(identity, glm::vec3(0), glm::vec3(0), false, glm::vec3(0), local, in_domain), "reject camera at center");
    }

    void TestFramingDepthAndMatrix()
    {
        ImpostorViewLayout layout;
        ImpostorViewDistributionSpec spec;
        spec.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.azimuth_count = 4u;
        Check(BuildImpostorViewLayout(spec, layout), "framing layout");
        const ImpostorCaptureView &view = layout.views[1]; // +Y direction

        ImpostorBounds bounds;
        bounds.min = glm::vec3(-1.0f, -1.0f, -1.0f);
        bounds.max = glm::vec3(1.0f, 1.0f, 1.0f);
        ImpostorViewFraming framing;
        Check(ComputeImpostorViewFraming(view, bounds, framing), "framing cube");
        Check(Near(framing.center.x, 0.0f) && Near(framing.half_extent, 1.02f), "framing center and extent");
        Check(framing.depth_min < -1.0f && framing.depth_max > 1.0f, "framing depth covers bounds");

        Check(Near(QuantizeImpostorDepth(framing.depth_min, framing.depth_min, framing.depth_max), 0.0f), "depth min rounds to zero");
        Check(Near(QuantizeImpostorDepth(framing.depth_max, framing.depth_min, framing.depth_max), 1.0f), "depth max rounds to one");
        Check(Near(QuantizeImpostorDepth(0.0f, -1.0f, 1.0f), 128.0f / 255.0f), "depth midpoint rounds half up");
        const float decoded = DecodeImpostorDepth(128u, -1.0f, 1.0f);
        Check(std::fabs(decoded - 0.0039215686f) <= 0.5f / 255.0f * 2.0f + 1.0e-5f, "depth decode within half step");
        const float quantized = QuantizeImpostorDepth(0.31f, framing.depth_min, framing.depth_max);
        const uint8_t qbyte = static_cast<uint8_t>(std::lround(quantized * 255.0f));
        const float quant_error = std::fabs(DecodeImpostorDepth(qbyte, framing.depth_min, framing.depth_max) - 0.31f);
        Check(quant_error <= (framing.depth_max - framing.depth_min) * 0.5f / 255.0f + 1.0e-5f, "depth quantize error <= half LSB");

        const glm::vec3 center_pos = ReconstructImpostorLocalPosition(view, 0.5f, 0.5f, DecodeImpostorDepth(128u, -1.0f, 1.0f), framing);
        Check(NearV3(center_pos, glm::vec3(0.0f, 0.0f, 0.0f), 0.01f), "reconstruct center from midpoint byte");

        const glm::mat4 clip = BuildImpostorCaptureMatrix(view, framing);
        const glm::vec4 clipped = clip * glm::vec4(glm::vec3(0.0f), 1.0f);
        const float expected_z = (glm::dot(framing.center, view.direction) - framing.depth_min) / (framing.depth_max - framing.depth_min);
        Check(Near(clipped.x, 0.0f) && Near(clipped.y, 0.0f) && Near(clipped.z, expected_z) && Near(clipped.w, 1.0f), "capture matrix maps center");

        const glm::vec3 test_point = framing.center + view.right * 0.5f + view.up * (-0.25f) + view.direction * 0.4f;
        const glm::vec4 ndc = clip * glm::vec4(test_point, 1.0f);
        const float u = (ndc.x * 0.5f + 0.5f);
        const float v = (ndc.y * 0.5f + 0.5f);
        const float depth = framing.depth_min + ndc.z * (framing.depth_max - framing.depth_min);
        const glm::vec3 roundtrip = ReconstructImpostorLocalPosition(view, u, v, depth, framing);
        Check(NearV3(roundtrip, test_point, 1.0e-4f), "capture matrix and reconstruction roundtrip");

        ImpostorViewFraming bad_framing = framing;
        ImpostorBounds flat;
        flat.min = glm::vec3(0.0f, 0.0f, 0.0f);
        flat.max = glm::vec3(0.0f, 0.0f, 0.0f);
        Check(!ComputeImpostorViewFraming(view, flat, bad_framing), "reject degenerate bounds");
        ImpostorBounds nan_bounds;
        nan_bounds.min.x = NAN;
        Check(!ValidateImpostorBounds(nan_bounds), "reject NaN bounds");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorViews"));
    TestDistributions();
    TestSelection();
    TestLocalDirection();
    TestFramingDepthAndMatrix();
    if (g_failed)
    {
        GLogError(u8"=== TestImpostorViews: %d passed, %d failed ===", g_passed, g_failed);
        return 1;
    }
    GLogInfo(u8"=== TestImpostorViews: %d checks passed ===", g_passed);
    return 0;
}

#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/impostor/ImpostorCapture.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<glm/glm.hpp>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::scene;
using namespace hgl::scene::impostor;

namespace
{
    bool Check(const bool ok, const char *what)
    {
        if (!ok) GLogError("[ImpostorFixedColorGPU] %s", what);
        return ok;
    }

    uint32_t CountCovered(const ImpostorChannelImage &img)
    {
        uint32_t count = 0u;
        for (int i = 0; i < img.rgba.GetCount(); i += 4)
            if (img.rgba[i + 3] > 0u) ++count;
        return count;
    }

    uint64_t DiffPixels(const ImpostorChannelImage &a, const ImpostorChannelImage &b)
    {
        if (a.rgba.GetCount() != b.rgba.GetCount()) return UINT64_MAX;
        uint64_t diff = 0u;
        for (int i = 0; i < a.rgba.GetCount(); ++i)
            if (a.rgba[i] != b.rgba[i]) ++diff;
        return diff;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorFixedColorGPU"));
    AppFramework app(OS_TEXT("TestImpostorFixedColorGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning("[ImpostorFixedColorGPU] no Vulkan device; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    GraphicsContext *gc = app.GetECSContext() ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    ok = Check(gc != nullptr, "graphics context") && ok;
    if (ok)
    {
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = "FlightHelmetFixed";
        spec.mode = ImpostorMaterialMode::FixedColor;
        spec.depth = ImpostorDepthEncoding::Unorm8;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = 4u;
        spec.width = 64u;
        spec.height = 64u;
        spec.light_direction[0] = 0.2f;
        spec.light_direction[1] = 0.7f;
        spec.light_direction[2] = 0.68f;
        spec.light_color[0] = 1.0f;
        spec.light_color[1] = 0.98f;
        spec.light_color[2] = 0.94f;
        spec.ambient_color[0] = 0.22f;
        spec.ambient_color[1] = 0.24f;
        spec.ambient_color[2] = 0.28f;

        AutoDelete<ImpostorCaptureRenderer> renderer(new ImpostorCaptureRenderer(gc));
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        ok = Check(renderer->Initialize(spec, "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model", &reason),
                   "initialize FlightHelmet fixed-color capture") && ok;
        ImpostorCaptureData data;
        if (ok)
        {
            ok = Check(renderer->CaptureAll(data, &reason), "capture all views") && ok;
            ok = Check(data.GetViewCount() == 4, "four ring views") && ok;
            ok = Check(data.framings.GetCount() == 4, "four framings") && ok;
            uint32_t covered_total = 0u;
            for (uint32_t l = 0u; l < 4u; ++l)
            {
                const ImpostorChannelImage *img = data.GetChannel(ImpostorChannel::ShadedColor, l);
                ok = Check(img && img->IsValid(), "shaded RGBA image") && ok;
                if (img)
                {
                    const uint32_t covered = CountCovered(*img);
                    covered_total += covered;
                    ok = Check(covered > 64u, "view contains covered pixels") && ok;
                    ok = Check(covered < 64u * 64u, "background remains transparent") && ok;
                    const ImpostorChannelImage *depth = data.GetChannel(ImpostorChannel::Depth, l);
                    ok = Check(depth && depth->IsValid(), "optional depth channel") && ok;
                    if (depth)
                    {
                        uint32_t depth_covered = 0u;
                        uint32_t background_ok = 0u;
                        uint8_t min_r = 255u;
                        uint8_t max_r = 0u;
                        for (int i = 0; i < img->rgba.GetCount(); i += 4)
                        {
                            const bool covered_px = img->rgba[i + 3] != 0u;
                            const uint8_t r = depth->rgba[i];
                            const uint8_t g = depth->rgba[i + 1];
                            const uint8_t b = depth->rgba[i + 2];
                            const uint8_t a = depth->rgba[i + 3];
                            if (a != 255u || b != 0u) { ok = Check(false, "depth channel clears B/A contract") && ok; break; }
                            if (covered_px)
                            {
                                if (g != 255u) { ok = Check(false, "covered depth pixel has G=255") && ok; break; }
                                ++depth_covered;
                                if (r < min_r) min_r = r;
                                if (r > max_r) max_r = r;
                            }
                            else
                            {
                                if (g != 0u || r != 0u) { ok = Check(false, "background has no valid depth") && ok; break; }
                                ++background_ok;
                            }
                        }
                        ok = Check(depth_covered == covered, "depth coverage matches color alpha") && ok;
                        ok = Check(background_ok > 0u, "depth background invalid") && ok;
                        ok = Check(max_r > min_r, "depth varies across visible surface") && ok;
                    }
                    if (l > 0u)
                    {
                        const ImpostorChannelImage *prev = data.GetChannel(ImpostorChannel::ShadedColor, l - 1u);
                        ok = Check(prev && DiffPixels(*prev, *img) > 16u, "distinct views differ") && ok;
                    }
                }
            }
            ok = Check(covered_total > 256u, "aggregate coverage") && ok;
            ok = Check(!data.HasChannel(ImpostorChannel::BaseColor), "fixed mode has no PBR channels") && ok;

            ImpostorCaptureData again;
            ok = Check(renderer->CaptureAll(again, &reason), "repeat capture") && ok;
            for (uint32_t l = 0u; l < 4u && ok; ++l)
            {
                const ImpostorChannelImage *a = data.GetChannel(ImpostorChannel::ShadedColor, l);
                const ImpostorChannelImage *b = again.GetChannel(ImpostorChannel::ShadedColor, l);
                ok = Check(a && b && DiffPixels(*a, *b) == 0u, "repeat capture is deterministic") && ok;
            }

            ImpostorGenerateSpec lit = spec;
            lit.depth = ImpostorDepthEncoding::None;
            lit.light_color[0] = 0.3f;
            lit.light_color[1] = 0.3f;
            lit.light_color[2] = 1.0f;
            lit.ambient_color[0] = 0.01f;
            lit.ambient_color[1] = 0.01f;
            lit.ambient_color[2] = 0.02f;
            AutoDelete<ImpostorCaptureRenderer> light_renderer(new ImpostorCaptureRenderer(gc));
            ImpostorStatusReason reason2 = ImpostorStatusReason::None;
            if (ok && Check(light_renderer->Initialize(lit, "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model", &reason2),
                            "initialize lit variant"))
            {
                ImpostorCaptureData lit_data;
                ok = Check(light_renderer->CaptureAll(lit_data, &reason2), "capture lit variant") && ok;
                ok = Check(!lit_data.HasChannel(ImpostorChannel::Depth), "depth is optional when not requested") && ok;
                const ImpostorChannelImage *a = data.GetChannel(ImpostorChannel::ShadedColor, 0u);
                const ImpostorChannelImage *b = lit_data.GetChannel(ImpostorChannel::ShadedColor, 0u);
                ok = Check(a && b && DiffPixels(*a, *b) > 16u, "relighting changes fixed-color capture") && ok;
            }
        }

        ImpostorGenerateSpec bad = spec;
        bad.mode = static_cast<ImpostorMaterialMode>(200);
        AutoDelete<ImpostorCaptureRenderer> bad_renderer(new ImpostorCaptureRenderer(gc));
        ImpostorStatusReason bad_reason = ImpostorStatusReason::None;
        ok = !bad_renderer->Initialize(bad, "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model", &bad_reason) && ok;
        ok = Check(bad_reason == ImpostorStatusReason::UnsupportedMaterial, "unsupported mode reason") && ok;

        AutoDelete<ImpostorCaptureRenderer> missing_renderer(new ImpostorCaptureRenderer(gc));
        ImpostorStatusReason missing_reason = ImpostorStatusReason::None;
        ok = !missing_renderer->Initialize(spec, "pack(res):NoSuchModel.model", &missing_reason) && ok;
        ok = Check(missing_reason == ImpostorStatusReason::IoFailed, "missing model reason") && ok;

        ImpostorGenerateSpec invalid = spec;
        invalid.width = 0u;
        AutoDelete<ImpostorCaptureRenderer> invalid_renderer(new ImpostorCaptureRenderer(gc));
        ImpostorStatusReason invalid_reason = ImpostorStatusReason::None;
        ok = !invalid_renderer->Initialize(invalid, "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model", &invalid_reason) && ok;
        ok = Check(invalid_reason == ImpostorStatusReason::InvalidSpec, "invalid spec reason") && ok;
    }

    ok = Check(app.Close().IsTerminalSuccess(), "application close") && ok;
    GLogInfo(u8"[ImpostorFixedColorGPU] %s", ok ? u8"PASSED" : u8"FAILED");
    return ok ? 0 : 1;
}

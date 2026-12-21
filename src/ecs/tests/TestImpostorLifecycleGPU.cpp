#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<hgl/type/RectScope.h>
#include<glm/gtc/matrix_transform.hpp>
#include<cmath>
#include<cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::scene::impostor;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace
{
    constexpr uint32_t kTexSize = 64u;
    constexpr uint32_t kMargin = 8u;
    constexpr float kTolerance = 14.0f;
    constexpr uint32_t kWorldSize = 128u;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
            GLogError("[ImpostorLifecycleGPU] %s", what);
        return ok;
    }

    void PatternColor(const uint32_t layer, const int quadrant, const uint32_t variant,
                      uint8_t &r, uint8_t &g, uint8_t &b)
    {
        const uint8_t id = static_cast<uint8_t>(16u + 16u * layer);
        if (variant == 0u)
        {
            switch (quadrant)
            {
            case 0: r = id;  g = 230u; b = 24u;  break;
            case 1: r = 24u; g = id;   b = 230u; break;
            case 2: r = 230u; g = 24u; b = id;   break;
            default: r = 245u; g = 245u; b = 245u; break;
            }
        }
        else
        {
            switch (quadrant)
            {
            case 0: r = 24u; g = id;   b = 230u; break;
            case 1: r = 230u; g = 24u; b = id;   break;
            case 2: r = id;  g = 230u; b = 24u;  break;
            default: r = 60u; g = 245u; b = 60u; break;
            }
        }
    }

    uint64_t g_snapshot_serial = 1u;

    SharedPtr<ImpostorSnapshot> MakeSyntheticSnapshot(TextureManager *tm,
                                                      const ImpostorGenerateSpec &input_spec,
                                                      const uint32_t variant)
    {
        ImpostorGenerateSpec spec = input_spec;
        spec.width = kTexSize;
        spec.height = kTexSize;
        spec.depth = ImpostorDepthEncoding::None;
        spec.mode = ImpostorMaterialMode::FixedColor;

        ImpostorViewLayout layout;
        if (!BuildImpostorViewLayout(spec.views, layout))
            return SharedPtr<ImpostorSnapshot>();

        ImpostorBounds bounds;
        bounds.min = glm::vec3(-1.0f, -1.0f, -1.0f);
        bounds.max = glm::vec3(1.0f, 1.0f, 1.0f);

        SharedPtr<ImpostorSnapshot> snapshot(new ImpostorSnapshot());
        snapshot->snapshot_id = g_snapshot_serial;
        snapshot->job_id = g_snapshot_serial;
        ++g_snapshot_serial;
        snapshot->spec = spec;
        snapshot->layout = layout;
        snapshot->bounds = bounds;
        snapshot->resolved_model_path = "synthetic:ImpostorLifecycle";
        snapshot->owner = tm;
        for (int i = 0; i < layout.views.GetCount(); ++i)
        {
            ImpostorViewFraming framing;
            if (!ComputeImpostorViewFraming(layout.views[i], bounds, framing))
                return SharedPtr<ImpostorSnapshot>();
            snapshot->framings.Add(framing);
        }

        const int layers = layout.views.GetCount();
        ValueArray<uint8_t> texels;
        texels.Reserve(static_cast<int>(kTexSize * kTexSize * static_cast<uint32_t>(layers) * 4u));
        for (int layer = 0; layer < layers; ++layer)
        {
            for (uint32_t y = 0u; y < kTexSize; ++y)
            {
                for (uint32_t x = 0u; x < kTexSize; ++x)
                {
                    uint8_t rgba[4] = { 0u, 0u, 0u, 0u };
                    if (x >= kMargin && x < kTexSize - kMargin
                     && y >= kMargin && y < kTexSize - kMargin)
                    {
                        const bool left = x < kTexSize / 2u;
                        const bool top = y < kTexSize / 2u;
                        const int quadrant = top ? (left ? 0 : 1) : (left ? 2 : 3);
                        PatternColor(static_cast<uint32_t>(layer), quadrant, variant, rgba[0], rgba[1], rgba[2]);
                        rgba[3] = 255u;
                    }
                    texels.Add(rgba, 4u);
                }
            }
        }

        AnsiString array_name = "ImpostorLifecycleTest_";
        array_name += AnsiString::numberOf(static_cast<int>(snapshot->snapshot_id));
        Texture2DArray *array = tm->CreateTexture2DArray(array_name, kTexSize, kTexSize,
                                                         static_cast<uint32_t>(layers), PF_RGBA8UN, 1u);
        if (!array)
            return SharedPtr<ImpostorSnapshot>();
        snapshot->channels[static_cast<uint32_t>(ImpostorChannel::ShadedColor)] = array;
        BufferAutoDelete<Buffer> staging(
            tm->CreateTransferSourceBuffer(static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData()));
        if (!staging)
            return SharedPtr<ImpostorSnapshot>();
        RectScope2ui scope;
        scope.Width = kTexSize;
        scope.Height = kTexSize;
        if (!tm->ChangeTexture2DArray(array, staging, scope, 0u, static_cast<uint32_t>(layers),
                                      VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT)
         || !tm->WaitTextureQueue())
            return SharedPtr<ImpostorSnapshot>();
        array->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if (!snapshot->IsValid())
            return SharedPtr<ImpostorSnapshot>();
        return snapshot;
    }

    struct Readback
    {
        ValueArray<uint8_t> color;
        TextureReadbackInfo info;
        bool valid = false;
    };

    bool ReadColor(IRenderTarget *target, Readback &out)
    {
        out = Readback();
        if (!ReadbackColorTarget(target, out.color, 0u, &out.info))
            return false;
        out.valid = out.info.valid && out.info.width > 0u && out.info.height > 0u
                 && out.info.pixel_size >= 3u
                 && out.color.GetCount() >= static_cast<int>(out.info.row_pitch * out.info.height);
        return out.valid;
    }

    void DecodeColor(const Readback &rb, const uint32_t x, const uint32_t y,
                     uint8_t &r, uint8_t &g, uint8_t &b)
    {
        const uint8_t *p = rb.color.GetData() + size_t(y) * rb.info.row_pitch
                         + size_t(x) * rb.info.pixel_size;
        if (rb.info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            const uint32_t packed = uint32_t(p[0]) | (uint32_t(p[1]) << 8)
                                  | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
            r = static_cast<uint8_t>(((packed & 0x3FFu) * 255u + 511u) / 1023u);
            g = static_cast<uint8_t>((((packed >> 10) & 0x3FFu) * 255u + 511u) / 1023u);
            b = static_cast<uint8_t>((((packed >> 20) & 0x3FFu) * 255u + 511u) / 1023u);
        }
        else if (rb.info.format == VK_FORMAT_B8G8R8A8_UNORM || rb.info.format == VK_FORMAT_B8G8R8A8_SRGB
              || rb.info.format == VK_FORMAT_B8G8R8_UNORM || rb.info.format == VK_FORMAT_B8G8R8_SRGB)
        {
            b = p[0]; g = p[1]; r = p[2];
        }
        else
        {
            r = p[0]; g = p[1]; b = p[2];
        }
    }

    bool ProjectUVToTargetPixel(const glm::mat4 &vp,
                                const ImpostorCaptureView &view,
                                const ImpostorViewFraming &framing,
                                const glm::mat4 &model,
                                const float u, const float v,
                                const uint32_t width, const uint32_t height,
                                uint32_t &out_x, uint32_t &out_y)
    {
        const glm::vec3 local = framing.center
            + view.right * ((u * 2.0f - 1.0f) * framing.half_extent)
            + view.up * ((1.0f - 2.0f * v) * framing.half_extent);
        const glm::vec4 clip = vp * (model * glm::vec4(local, 1.0f));
        if (!(clip.w > 1.0e-6f))
            return false;
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        const int x = static_cast<int>(std::floor((ndc.x * 0.5f + 0.5f) * static_cast<float>(width)));
        const int y = static_cast<int>(std::floor((ndc.y * 0.5f + 0.5f) * static_cast<float>(height)));
        if (x < 0 || x >= static_cast<int>(width) || y < 0 || y >= static_cast<int>(height))
            return false;
        out_x = static_cast<uint32_t>(x);
        out_y = static_cast<uint32_t>(y);
        return true;
    }

    bool CheckPatternPixel(const Readback &rb, const uint32_t layer,
                           const uint32_t variant, const int quadrant,
                           const uint32_t x, const uint32_t y, char *why, const size_t why_size)
    {
        uint8_t er = 0u, eg = 0u, eb = 0u;
        PatternColor(layer, quadrant, variant, er, eg, eb);
        uint8_t r = 0u, g = 0u, b = 0u;
        DecodeColor(rb, x, y, r, g, b);
        const bool ok = std::fabs(float(r) - float(er)) <= kTolerance
                     && std::fabs(float(g) - float(eg)) <= kTolerance
                     && std::fabs(float(b) - float(eb)) <= kTolerance;
        if (!ok)
            snprintf(why, why_size, "pixel=(%u,%u) got=(%u,%u,%u) want=(%u,%u,%u) layer=%u variant=%u quad=%d",
                     x, y, r, g, b, er, eg, eb, layer, variant, quadrant);
        return ok;
    }

    bool ValidateTargetPattern(const Readback &rb,
                               const ImpostorSnapshot &snapshot,
                               const uint32_t layer, const uint32_t variant,
                               const glm::mat4 &model, const glm::mat4 &vp,
                               const char *label)
    {
        bool ok = true;
        const ImpostorCaptureView &view = snapshot.layout.views[static_cast<int>(layer)];
        const ImpostorViewFraming &framing = snapshot.framings[static_cast<int>(layer)];
        static const float kUV[4][2] = {
            { 0.25f, 0.25f }, { 0.75f, 0.25f }, { 0.25f, 0.75f }, { 0.75f, 0.75f }
        };
        for (int q = 0; q < 4; ++q)
        {
            uint32_t x = 0u, y = 0u;
            char why[240];
            if (!ProjectUVToTargetPixel(vp, view, framing, model, kUV[q][0], kUV[q][1],
                                        rb.info.width, rb.info.height, x, y))
            {
                snprintf(why, sizeof(why), "%s q=%d projection failed", label, q);
                GLogError("[ImpostorLifecycleGPU] %s", why);
                ok = false;
                continue;
            }
            if (!CheckPatternPixel(rb, layer, variant, q, x, y, why, sizeof(why)))
            {
                GLogError("[ImpostorLifecycleGPU] %s %s", label, why);
                ok = false;
            }
        }
        return ok;
    }

    void ConfigureCamera(CameraComponent *camera, IRenderTarget *target,
                         const glm::vec3 &position, const glm::vec3 &up,
                         const glm::vec3 &forward, const glm::mat4 &projection)
    {
        const glm::vec3 right = glm::normalize(glm::cross(forward, up));
        camera->control_mode = CameraControlMode::Free;
        camera->custom_matrices = true;
        camera->position = math::Vector3f(position.x, position.y, position.z);
        camera->forward = math::Vector3f(forward.x, forward.y, forward.z);
        camera->right = math::Vector3f(right.x, right.y, right.z);
        camera->world_up = math::Vector3f(up.x, up.y, up.z);
        camera->yaw = glm::degrees(std::atan2(forward.y, forward.x));
        camera->pitch = glm::degrees(std::asin(glm::clamp(forward.z, -1.0f, 1.0f)));
        camera->is_main_camera = true;
        camera->viewport_info = target->GetViewportInfo();
        camera->custom_view = math::LookAtMatrix(camera->position, math::Vector3f(0.0f), camera->world_up);
        camera->custom_projection = projection;
        camera->matrix_dirty = true;
    }

    bool RenderToTarget(ECSContext *world, CameraComponent *camera, IRenderTarget *target,
                        const uint32_t frames, Readback &out)
    {
        TargetPassRequest req{};
        req.target = target;
        req.camera = camera;
        req.delta_time = 0.016f;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
        for (uint32_t i = 0u; i < frames; ++i)
        {
            camera->matrix_dirty = true;
            if (!Check(world->RenderTo(req), "RenderTo failed"))
                return false;
        }
        return ReadColor(target, out);
    }

    struct CameraView
    {
        CameraComponent *camera = nullptr;
        IRenderTarget *target = nullptr;
        ImpostorBillboardCamera billboard;
        glm::mat4 projection{ 1.0f };
        uint32_t width = 0u;
        uint32_t height = 0u;
    };

    bool MakeCameraView(CameraComponent *camera, IRenderTarget *target,
                        const ImpostorCaptureView &view, CameraView &out)
    {
        out.camera = camera;
        out.target = target;
        out.width = target->GetViewportInfo()->GetViewportWidth();
        out.height = target->GetViewportInfo()->GetViewportHeight();
        if (out.width == 0u || out.height == 0u)
            return false;
        out.billboard.position = view.direction * 8.0f;
        out.billboard.forward = -view.direction;
        out.billboard.orthographic = false;
        out.projection = math::PerspectiveMatrixReversedZ(
            45.0f, static_cast<float>(out.width) / static_cast<float>(out.height), 0.1f, 50.0f);
        ConfigureCamera(camera, target, out.billboard.position, view.up, out.billboard.forward, out.projection);
        return true;
    }

    bool RenderAndValidateView(ECSContext *world, ImpostorBillboardBatch &batch,
                               const CameraView &view, const ImpostorSnapshot &snapshot,
                               const uint32_t view_index, const uint32_t layer, const uint32_t variant,
                               const glm::mat4 &model, const char *label)
    {
        bool ok = Check(batch.BindView(view_index), "BindView failed");
        Readback rb;
        ok = RenderToTarget(world, view.camera, view.target, 1u, rb) && ok;
        if (!rb.valid)
            return Check(false, "readback invalid") && false;
        const ImpostorViewFraming &framing = snapshot.framings[static_cast<int>(layer)];
        const glm::vec3 cam_pos = view.billboard.position;
        const glm::mat4 vp = view.projection * math::LookAtMatrix(
            math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
            math::Vector3f(0.0f, 0.0f, 0.0f),
            math::Vector3f(0.0f, 0.0f, 1.0f));
        ok = ValidateTargetPattern(rb, snapshot, layer, variant, model, vp, label) && ok;
        return ok;
    }

    bool TestMultiViewIsolation(GraphicsContext *graphics, ECSContext *world,
                                InstanceRenderPipeline *pipeline, CameraComponent *camA,
                                CameraComponent *camB, RenderTargetManager *rtm)
    {
        bool ok = true;
        TextureManager *tm = graphics->GetTextureManager();
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = "LifecycleRing";
        spec.mode = ImpostorMaterialMode::FixedColor;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = 4u;
        ImpostorViewLayout layout;
        ok = Check(BuildImpostorViewLayout(spec.views, layout), "layout build failed") && ok;

        SharedPtr<ImpostorSnapshot> snapshot = MakeSyntheticSnapshot(tm, spec, 0u);
        ok = Check(snapshot && snapshot->IsValid(), "synthetic snapshot invalid") && ok;
        if (!ok)
            return false;

        RenderTargetDesc descA = RenderTargetDesc::OffscreenColorDepth(128u, 96u, "ImpostorLifecycle.A");
        RenderTargetDesc descB = RenderTargetDesc::OffscreenColorDepth(96u, 128u, "ImpostorLifecycle.B");
        RenderTargetOwnership rtA = rtm->Create(descA);
        RenderTargetOwnership rtB = rtm->Create(descB);
        ok = Check((bool)rtA && (bool)rtB, "extra render targets creation failed") && ok;
        if (!ok)
            return false;

        ImpostorBillboardBatch batch(graphics, pipeline, snapshot, "ImpostorLifecycleBatch", 4u);
        ok = Check(batch.IsValid(), "lifecycle batch init failed") && ok;
        const glm::mat4 model = glm::scale(glm::mat4(1.0f), glm::vec3(1.0f));
        ok = Check(batch.AddInstance(model) == 0u, "add instance failed") && ok;
        if (!ok)
            return false;

        CameraView viewA, viewB;
        ok = Check(MakeCameraView(camA, rtA.get(), layout.views[0], viewA)
                && MakeCameraView(camB, rtB.get(), layout.views[1], viewB),
                   "camera view setup failed") && ok;
        if (!ok)
            return false;

        ok = Check(batch.UpdateForCamera(viewA.billboard), "view0 update failed") && ok;
        const uint32_t viewB_index = batch.CreateView(viewB.billboard, "ImpostorLifecycleViewB");
        ok = Check(viewB_index == 1u && batch.GetViewCount() == 2u, "CreateView failed") && ok;
        if (!ok)
            return false;
        const auto *s0 = batch.GetViewInstanceState(0u, 0u);
        const auto *s1 = batch.GetViewInstanceState(1u, 0u);
        ok = Check(s0 && s1 && s0->quad.layer == 0u && s1->quad.layer == 1u,
                   "view slots selected wrong layers") && ok;

        ok = RenderAndValidateView(world, batch, viewA, *snapshot, 0u, 0u, 0u, model, "warmA") && ok;
        ok = RenderAndValidateView(world, batch, viewB, *snapshot, 1u, 1u, 0u, model, "warmB") && ok;
        if (!ok)
            return false;

        static const uint32_t sequence[] = { 0u, 1u, 0u, 1u, 1u, 0u };
        for (uint32_t frame = 0u; frame < 6u && ok; ++frame)
        {
            const uint32_t v = sequence[frame];
            const CameraView &cv = (v == 0u) ? viewA : viewB;
            const uint32_t expected_layer = (v == 0u) ? 0u : 1u;
            char label[64];
            snprintf(label, sizeof(label), "alternate frame=%u view=%u", frame, v);
            ok = RenderAndValidateView(world, batch, cv, *snapshot, v, expected_layer, 0u, model, label) && ok;
        }

        CameraView viewA_hidden = viewA;
        viewA_hidden.billboard.position = layout.views[2].direction * 8.0f;
        viewA_hidden.billboard.forward = -layout.views[2].direction;
        ConfigureCamera(camA, rtA.get(), viewA_hidden.billboard.position, layout.views[2].up,
                        viewA_hidden.billboard.forward, viewA_hidden.projection);
        ok = Check(batch.UpdateView(0u, viewA_hidden.billboard), "update view0 hidden failed") && ok;
        s0 = batch.GetViewInstanceState(0u, 0u);
        s1 = batch.GetViewInstanceState(1u, 0u);
        ok = Check(s0 && s0->quad.layer == 2u && s1 && s1->quad.layer == 1u,
                   "view independence violated after update") && ok;
        ok = RenderAndValidateView(world, batch, viewB, *snapshot, 1u, 1u, 0u, model, "view1_independent") && ok;
        ConfigureCamera(camA, rtA.get(), viewA.billboard.position, layout.views[0].up,
                        viewA.billboard.forward, viewA.projection);
        ok = Check(batch.UpdateView(0u, viewA.billboard), "restore view0 failed") && ok;

        const glm::vec3 outside_dir = glm::normalize(glm::vec3(std::cos(glm::radians(30.0f)),
                                                              std::sin(glm::radians(30.0f)),
                                                              std::sin(glm::radians(30.0f))));
        ImpostorBillboardCamera outside_cam;
        outside_cam.position = outside_dir * 8.0f;
        outside_cam.forward = -outside_dir;
        outside_cam.orthographic = false;
        ok = Check(batch.UpdateView(0u, outside_cam), "outside view update failed") && ok;
        s0 = batch.GetViewInstanceState(0u, 0u);
        ok = Check(s0 && s0->fallback_to_model && !s0->quad.draw_billboard
                && s0->quad.selection.fallback_to_model, "outside did not fallback to model") && ok;
        ok = Check(batch.SetInstancePolicy(0u, ImpostorOutsidePolicy::NearestEdge), "set nearest edge failed") && ok;
        ok = Check(batch.UpdateView(0u, outside_cam), "outside nearest update failed") && ok;
        s0 = batch.GetViewInstanceState(0u, 0u);
        ok = Check(s0 && !s0->fallback_to_model && s0->quad.draw_billboard
                && !s0->quad.selection.in_domain, "nearest edge did not draw explicit approximation") && ok;
        ok = Check(batch.SetInstancePolicy(0u, ImpostorOutsidePolicy::FallbackToModel), "restore policy failed") && ok;
        ok = Check(batch.UpdateView(0u, viewA.billboard), "restore view0 camera failed") && ok;

        ImpostorGenerateSpec spec8 = spec;
        spec8.views.azimuth_count = 8u;
        SharedPtr<ImpostorSnapshot> snapshot8 = MakeSyntheticSnapshot(tm, spec8, 1u);
        ok = Check(snapshot8 && snapshot8->IsValid(), "replacement snapshot invalid") && ok;
        if (!ok)
            return false;
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        ok = Check(batch.SetSnapshot(snapshot8, &reason) && reason == ImpostorStatusReason::None,
                   "atomic snapshot replacement failed") && ok;
        ok = Check(batch.GetSnapshot() == snapshot8, "snapshot pointer not updated") && ok;
        s0 = batch.GetViewInstanceState(0u, 0u);
        s1 = batch.GetViewInstanceState(1u, 0u);
        ok = Check(s0 && s1 && s0->quad.layer == 0u && s1->quad.layer == 2u,
                   "views were not re-selected after layout replacement") && ok;
        ok = RenderAndValidateView(world, batch, viewA, *snapshot8, 0u, 0u, 1u, model, "replacementA") && ok;
        ok = RenderAndValidateView(world, batch, viewB, *snapshot8, 1u, 2u, 1u, model, "replacementB") && ok;

        reason = ImpostorStatusReason::None;
        ok = Check(!batch.SetSnapshot(SharedPtr<ImpostorSnapshot>(), &reason)
                && reason == ImpostorStatusReason::ResourceNotReady, "null replacement was not rejected") && ok;
        SharedPtr<ImpostorSnapshot> incomplete(new ImpostorSnapshot());
        incomplete->snapshot_id = 999u;
        incomplete->job_id = 999u;
        incomplete->owner = tm;
        incomplete->spec = spec;
        incomplete->spec.mode = ImpostorMaterialMode::PBRSurface;
        reason = ImpostorStatusReason::None;
        ok = Check(!batch.SetSnapshot(incomplete, &reason)
                && reason == ImpostorStatusReason::InvalidSpec, "incomplete PBR replacement was not rejected") && ok;
        SharedPtr<ImpostorSnapshot> not_ready(new ImpostorSnapshot());
        reason = ImpostorStatusReason::None;
        ok = Check(!batch.SetSnapshot(not_ready, &reason)
                && reason == ImpostorStatusReason::ResourceNotReady, "not-ready replacement was not rejected") && ok;
        ok = Check(batch.GetSnapshot() == snapshot8 && batch.IsValid(),
                   "failed replacement disturbed old snapshot") && ok;
        ok = RenderAndValidateView(world, batch, viewA, *snapshot8, 0u, 0u, 1u, model, "after_failed_replace") && ok;

        batch.SetEnabled(false);
        return ok;
    }

    ImpostorGenerateSpec MakeFlightSpec(const ImpostorMaterialMode mode, const uint32_t views,
                                        const char *name, const float light_r)
    {
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = name;
        spec.mode = mode;
        spec.depth = ImpostorDepthEncoding::Unorm8;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = views;
        spec.width = 16u;
        spec.height = 16u;
        spec.light_direction[0] = 0.2f;
        spec.light_direction[1] = 0.7f;
        spec.light_direction[2] = 0.68f;
        spec.light_color[0] = light_r;
        spec.light_color[1] = 0.98f;
        spec.light_color[2] = 0.94f;
        spec.ambient_color[0] = 0.22f;
        spec.ambient_color[1] = 0.24f;
        spec.ambient_color[2] = 0.28f;
        return spec;
    }

    bool StepUntilTerminal(ImpostorJobManager &manager, const uint64_t job,
                           const uint32_t max_steps, ImpostorJobInfo &info)
    {
        for (uint32_t i = 0u; i < max_steps; ++i)
        {
            if (!manager.GetJob(job, info))
                return false;
            if (info.status != ImpostorStatus::Queued && info.status != ImpostorStatus::Capturing)
                return true;
            if (manager.Step() == 0u)
                return false;
        }
        return manager.GetJob(job, info);
    }

    bool TestGeneratedLifecycle(GraphicsContext *graphics, ECSContext *world,
                                InstanceRenderPipeline *pipeline, CameraComponent *camera,
                                IRenderTarget *target)
    {
        bool ok = true;
        ImpostorJobManager manager(graphics);
        manager.SetBudget(128ull * 1024ull * 1024ull, 2u);

        ImpostorJobRequest request;
        request.model_uri = "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model";
        request.views_per_step = 1u;
        request.max_bytes = 64ull * 1024ull * 1024ull;
        request.spec = MakeFlightSpec(ImpostorMaterialMode::FixedColor, 4u, "LifecycleJob", 1.0f);
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        const uint64_t first_job = manager.Submit(request, &reason);
        ok = Check(first_job != 0u && reason == ImpostorStatusReason::None, "submit first lifecycle job failed") && ok;
        ImpostorJobInfo info;
        ok = Check(StepUntilTerminal(manager, first_job, 8u, info)
                && info.status == ImpostorStatus::Ready && info.has_snapshot, "first job not ready") && ok;
        SharedPtr<ImpostorSnapshot> snap1 = manager.GetPublishedSnapshot("LifecycleJob");
        ok = Check(snap1 && snap1->IsValid(), "first published snapshot missing") && ok;
        if (!ok)
            return false;

        ImpostorBillboardBatch batch(graphics, pipeline, snap1, "GeneratedLifecycleBatch", 2u);
        ok = Check(batch.IsValid(), "generated batch init failed") && ok;
        const ImpostorViewFraming &framing0 = snap1->framings[0];
        const glm::vec3 center = (snap1->bounds.min + snap1->bounds.max) * 0.5f;
        const float scale = 1.5f / framing0.half_extent;
        const glm::mat4 model = glm::translate(glm::mat4(1.0f), -scale * center)
                              * glm::scale(glm::mat4(1.0f), glm::vec3(scale));
        ok = Check(batch.AddInstance(model) == 0u, "generated add instance failed") && ok;
        ImpostorBillboardCamera cam;
        cam.position = snap1->layout.views[0].direction * 8.0f;
        cam.forward = -snap1->layout.views[0].direction;
        cam.orthographic = false;
        ok = Check(batch.UpdateForCamera(cam), "generated view update failed") && ok;
        ImpostorBillboardCamera cam1;
        cam1.position = snap1->layout.views[1].direction * 8.0f;
        cam1.forward = -snap1->layout.views[1].direction;
        cam1.orthographic = false;
        const uint32_t view1 = batch.CreateView(cam1, "GeneratedLifecycleView1");
        ok = Check(view1 == 1u, "generated CreateView failed") && ok;
        const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);
        ConfigureCamera(camera, target, cam.position, glm::vec3(0.0f, 0.0f, 1.0f), cam.forward, projection);
        Readback first_rb;
        ok = RenderToTarget(world, camera, target, 2u, first_rb) && ok;
        ok = Check(first_rb.valid, "generated first readback invalid") && ok;

        ImpostorJobRequest replacement = request;
        replacement.spec = MakeFlightSpec(ImpostorMaterialMode::FixedColor, 8u, "LifecycleJob", 0.4f);
        const uint64_t replace_job = manager.Submit(replacement, &reason);
        ok = Check(replace_job != 0u && replace_job != first_job, "submit replacement job failed") && ok;
        ok = Check(manager.Step() == 1u, "replacement step1 failed") && ok;
        ok = Check(manager.GetJob(replace_job, info) && info.status == ImpostorStatus::Capturing
                && !info.has_snapshot, "replacement partial state unexpected") && ok;
        ok = Check(manager.GetPublishedSnapshot("LifecycleJob") == snap1
                && batch.GetSnapshot() == snap1, "in-flight replacement leaked into published/batch") && ok;
        ok = Check(manager.Cancel(replace_job), "cancel replacement failed") && ok;
        ok = Check(manager.GetJob(replace_job, info) && info.status == ImpostorStatus::Cancelled
                && !info.has_snapshot, "cancelled replacement published") && ok;
        ok = Check(manager.GetPublishedSnapshot("LifecycleJob") == snap1, "cancel changed published snapshot") && ok;

        uint64_t retry_job = 0u;
        ok = Check(manager.Retry(replace_job, &retry_job, &reason) && retry_job != 0u, "retry replacement failed") && ok;
        ok = Check(StepUntilTerminal(manager, retry_job, 12u, info)
                && info.status == ImpostorStatus::Ready && info.has_snapshot, "replacement job not ready") && ok;
        SharedPtr<ImpostorSnapshot> snap2 = manager.GetPublishedSnapshot("LifecycleJob");
        ok = Check(snap2 && snap2->IsValid() && snap2->snapshot_id != snap1->snapshot_id,
                   "replacement snapshot identity wrong") && ok;
        ok = Check(batch.SetSnapshot(snap2, &reason) && reason == ImpostorStatusReason::None,
                   "batch SetSnapshot failed for generated snapshot") && ok;
        ok = Check(snap1->IsValid() && snap1->layout.views.GetCount() == 4
                && snap2->layout.views.GetCount() == 8, "old snapshot invalidated or layout mismatch") && ok;
        const auto *s0 = batch.GetViewInstanceState(0u, 0u);
        const auto *s1 = batch.GetViewInstanceState(1u, 0u);
        ok = Check(s0 && s1 && s0->quad.layer == 0u && s1->quad.layer == 2u && batch.GetViewCount() == 2u,
                   "generated views not re-selected after replacement") && ok;

        ImpostorJobRequest pbr_request = request;
        pbr_request.spec = MakeFlightSpec(ImpostorMaterialMode::PBRSurface, 4u, "LifecycleJob", 1.0f);
        pbr_request.spec.width = 16u;
        pbr_request.spec.height = 16u;
        const uint64_t pbr_job = manager.Submit(pbr_request, &reason);
        ok = Check(pbr_job != 0u, "submit PBR lifecycle job failed") && ok;
        ok = Check(StepUntilTerminal(manager, pbr_job, 8u, info)
                && info.status == ImpostorStatus::Ready && info.has_snapshot, "PBR lifecycle job not ready") && ok;
        SharedPtr<ImpostorSnapshot> snap_pbr = manager.GetPublishedSnapshot("LifecycleJob");
        ok = Check(snap_pbr && snap_pbr->IsValid()
                && snap_pbr->HasChannel(ImpostorChannel::BaseColor)
                && snap_pbr->HasChannel(ImpostorChannel::Depth), "PBR replacement snapshot channels missing") && ok;
        ok = Check(batch.SetSnapshot(snap_pbr, &reason) && batch.IsValid(), "PBR mode replacement failed") && ok;
        s0 = batch.GetViewInstanceState(0u, 0u);
        ok = Check(s0 && s0->quad.layer == 0u && s0->quad.draw_billboard, "PBR batch view update failed") && ok;

        ok = Check(batch.BindView(0u), "bind PBR view failed") && ok;
        Readback pbr_rb;
        ok = RenderToTarget(world, camera, target, 2u, pbr_rb) && ok;
        ok = Check(pbr_rb.valid, "PBR replacement render readback failed") && ok;

        const uint64_t pending_job = manager.Submit(pbr_request, &reason);
        ok = Check(pending_job != 0u && manager.Step() == 1u, "submit pending job before Shutdown failed") && ok;
        manager.Shutdown();
        ok = Check(manager.ActiveJobCount() == 0u && manager.ActiveEstimatedBytes() == 0u,
                   "Shutdown left active jobs") && ok;
        ok = Check(!manager.GetJob(pending_job, info) && !manager.HasPublishedSnapshot("LifecycleJob"),
                   "Shutdown did not clear job/published tables") && ok;
        ok = Check(snap_pbr->IsValid() && snap2->IsValid() && snap1->IsValid(),
                   "Shutdown invalidated externally held snapshots") && ok;
        const uint64_t reuse_job = manager.Submit(request, &reason);
        ok = Check(reuse_job != 0u && reason == ImpostorStatusReason::None, "manager reuse after Shutdown failed") && ok;
        manager.Shutdown();
        ok = Check(manager.ActiveJobCount() == 0u, "reused job not cancelled by Shutdown") && ok;

        {
            ImpostorJobManager scoped(graphics);
            const uint64_t scoped_job = scoped.Submit(request, &reason);
            ok = Check(scoped_job != 0u && scoped.Step() == 1u && scoped.ActiveJobCount() == 1u,
                       "scoped job setup failed") && ok;
        }

        batch.SetEnabled(false);
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorLifecycleGPU"));
    AppFramework app(OS_TEXT("TestImpostorLifecycleGPU"));
    if (!app.Init(128, 128))
    {
        const bool env_unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning("[ImpostorLifecycleGPU] no graphics session/Vulkan device; %s",
                    env_unavailable ? "skipping" : "init failed");
        (void)app.Close();
        return env_unavailable ? 77 : 1;
    }

    bool ok = true;
    GraphicsContext *graphics = app.GetECSContext()
        ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    ok = Check(graphics != nullptr, "graphics context unavailable") && ok;
    RenderTargetManager *rtm = graphics ? graphics->GetRenderTargetManager() : nullptr;
    ok = Check(rtm != nullptr, "render target manager unavailable") && ok;

    OffscreenWorldDesc desc;
    desc.width = kWorldSize;
    desc.height = kWorldSize;
    desc.name = "ImpostorLifecycleProbe";
    desc.resource_prefix = "ImpostorLifecycleProbe";
    desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "offscreen world creation failed") && ok;

    ECSContext *world = host ? host->GetWorld() : nullptr;
    IRenderTarget *target = host ? host->GetRenderTarget() : nullptr;
    if (ok && world && target)
    {
        EnsureCoreEcsSystems(world, target);
        CameraComponent *camA = world->GetOrCreateCamera(world->CreateEntity<Entity>("LifecycleCamA"));
        CameraComponent *camB = world->GetOrCreateCamera(world->CreateEntity<Entity>("LifecycleCamB"));
        CameraComponent *camC = world->GetOrCreateCamera(world->CreateEntity<Entity>("LifecycleCamC"));
        InstanceRenderPipeline *pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        ok = Check(camA && camB && camC && pipeline, "cameras or instance pipeline missing") && ok;
        if (ok)
        {
            ok = TestMultiViewIsolation(graphics, world, pipeline, camA, camB, rtm) && ok;
            ok = TestGeneratedLifecycle(graphics, world, pipeline, camC, target) && ok;
        }
    }

    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "prepare close failed") && ok;
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError("[ImpostorLifecycleGPU] DestroyDependents failed: %s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    ok = Check(app.Close().IsTerminalSuccess(), "close failed") && ok;
    if (ok)
        GLogInfo(u8"=== TestImpostorLifecycleGPU passed ===");
    return ok ? 0 : 1;
}

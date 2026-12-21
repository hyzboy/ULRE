#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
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
    constexpr uint32_t kSize = 256u;
    constexpr uint32_t kTexSize = 64u;
    constexpr uint32_t kMargin = 8u;
    constexpr float kPatternTolerance = 12.0f;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
            GLogError("[ImpostorBillboardGPU] %s", what);
        return ok;
    }

    bool Nearf(const float a, const float b, const float eps = 1.0e-4f)
    {
        return std::fabs(a - b) <= eps;
    }

    bool NearV3(const glm::vec3 &a, const glm::vec3 &b, const float eps = 1.0e-4f)
    {
        return Nearf(a.x, b.x, eps) && Nearf(a.y, b.y, eps) && Nearf(a.z, b.z, eps);
    }

    void PatternColor(const uint32_t layer, const int quadrant, uint8_t &r, uint8_t &g, uint8_t &b)
    {
        const uint8_t id = static_cast<uint8_t>(16u + 16u * layer);
        switch (quadrant)
        {
        case 0: r = id;  g = 230u; b = 24u;  break; // top-left
        case 1: r = 24u; g = id;   b = 230u; break; // top-right
        case 2: r = 230u; g = 24u; b = id;   break; // bottom-left
        default: r = 245u; g = 245u; b = 245u; break; // bottom-right
        }
    }

    SharedPtr<ImpostorSnapshot> MakeSyntheticSnapshot(TextureManager *tm,
                                                      const ImpostorGenerateSpec &input_spec,
                                                      ImpostorViewLayout &out_layout)
    {
        ImpostorGenerateSpec spec = input_spec;
        spec.width = kTexSize;
        spec.height = kTexSize;
        spec.depth = ImpostorDepthEncoding::None;
        spec.mode = ImpostorMaterialMode::FixedColor;

        out_layout = ImpostorViewLayout();
        if (!BuildImpostorViewLayout(spec.views, out_layout))
            return SharedPtr<ImpostorSnapshot>();

        ImpostorBounds bounds;
        bounds.min = glm::vec3(-1.0f, -1.0f, -1.0f);
        bounds.max = glm::vec3(1.0f, 1.0f, 1.0f);

        SharedPtr<ImpostorSnapshot> snapshot(new ImpostorSnapshot());
        snapshot->snapshot_id = 100u;
        snapshot->job_id = 100u;
        snapshot->spec = spec;
        snapshot->layout = out_layout;
        snapshot->bounds = bounds;
        snapshot->resolved_model_path = "synthetic:ImpostorBillboard";
        snapshot->owner = tm;

        for (int i = 0; i < out_layout.views.GetCount(); ++i)
        {
            ImpostorViewFraming framing;
            if (!ComputeImpostorViewFraming(out_layout.views[i], bounds, framing))
                return SharedPtr<ImpostorSnapshot>();
            snapshot->framings.Add(framing);
        }

        const int layers = out_layout.views.GetCount();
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
                        PatternColor(static_cast<uint32_t>(layer), quadrant, rgba[0], rgba[1], rgba[2]);
                        rgba[3] = 255u;
                    }
                    texels.Add(rgba, 4u);
                }
            }
        }

        ::hgl::render::vulkan::Texture2DArray *array = tm->CreateTexture2DArray(
            "ImpostorBillboardTest", kTexSize, kTexSize,
            static_cast<uint32_t>(layers), PF_RGBA8UN, 1u);
        if (!array)
            return SharedPtr<ImpostorSnapshot>();
        snapshot->channels[static_cast<uint32_t>(ImpostorChannel::ShadedColor)] = array;

        ::hgl::render::vulkan::BufferAutoDelete<::hgl::render::vulkan::Buffer> staging(
            tm->CreateTransferSourceBuffer(static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData()));
        if (!staging)
            return SharedPtr<ImpostorSnapshot>();
        RectScope2ui scope;
        scope.Width = kTexSize;
        scope.Height = kTexSize;
        if (!tm->ChangeTexture2DArray(array, staging, scope, 0u, static_cast<uint32_t>(layers),
                                      VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT))
            return SharedPtr<ImpostorSnapshot>();
        array->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

        if (!snapshot->IsValid())
            return SharedPtr<ImpostorSnapshot>();
        return snapshot;
    }

    glm::mat4 MakeRotatedTransform(const glm::vec3 &translation, const float uniform_scale)
    {
        const glm::mat4 rotation = glm::rotate(glm::mat4(1.0f), glm::radians(37.0f), glm::vec3(0.0f, 0.0f, 1.0f))
                                 * glm::rotate(glm::mat4(1.0f), glm::radians(20.0f), glm::vec3(1.0f, 0.0f, 0.0f))
                                 * glm::rotate(glm::mat4(1.0f), glm::radians(-15.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        return glm::translate(glm::mat4(1.0f), translation)
             * rotation
             * glm::scale(glm::mat4(1.0f), glm::vec3(uniform_scale));
    }

    bool TestGeometryCase(const ImpostorSnapshot &snapshot, const char *case_name)
    {
        bool ok = true;
        const ImpostorViewLayout &layout = snapshot.layout;
        const glm::mat4 model = MakeRotatedTransform(glm::vec3(3.0f, -2.0f, 1.5f), 2.5f);
        const glm::mat3 model_linear(model);
        const glm::vec3 bounds_center = (snapshot.bounds.min + snapshot.bounds.max) * 0.5f;
        const glm::vec3 world_center = glm::vec3(model * glm::vec4(bounds_center, 1.0f));

        for (int view_index = 0; view_index < layout.views.GetCount(); ++view_index)
        {
            const ImpostorCaptureView &view = layout.views[view_index];
            const ImpostorViewFraming &framing = snapshot.framings[view_index];
            const glm::vec3 world_view_dir = glm::normalize(model_linear * view.direction);
            const glm::vec3 world_view_right = glm::normalize(model_linear * view.right);
            const glm::vec3 world_view_up = glm::normalize(model_linear * view.up);

            for (int ortho_index = 0; ortho_index < 2; ++ortho_index)
            {
                ImpostorBillboardCamera camera;
                camera.orthographic = ortho_index != 0;
                camera.position = world_center + world_view_dir * 12.0f;
                camera.forward = -world_view_dir;

                ImpostorBillboardQuad quad;
                ImpostorStatusReason reason = ImpostorStatusReason::GpuFailed;
                const bool built = BuildImpostorBillboardQuad(snapshot, model, camera,
                                                              ImpostorOutsidePolicy::FallbackToModel,
                                                              quad, &reason);
                char label[240];
                snprintf(label, sizeof(label), "%s view=%d ortho=%d build(built=%d reason=%d draw=%d fallback=%d layer=%u/%u)",
                         case_name, view_index, ortho_index, built ? 1 : 0, static_cast<int>(reason),
                         quad.draw_billboard ? 1 : 0, quad.selection.fallback_to_model ? 1 : 0,
                         quad.layer, view.layer);
                ok = Check(built && reason == ImpostorStatusReason::None && quad.draw_billboard, label) && ok;
                if (!built || !quad.draw_billboard)
                    continue;

                snprintf(label, sizeof(label), "%s view=%d ortho=%d layer", case_name, view_index, ortho_index);
                ok = Check(quad.layer == view.layer && quad.selection.in_domain
                        && !quad.selection.fallback_to_model, label) && ok;
                snprintf(label, sizeof(label), "%s view=%d ortho=%d basis", case_name, view_index, ortho_index);
                ok = Check(NearV3(quad.world_right, world_view_right)
                        && NearV3(quad.world_up, world_view_up)
                        && NearV3(quad.world_direction, world_view_dir), label) && ok;
                const float expected_half = framing.half_extent * 2.5f;
                snprintf(label, sizeof(label), "%s view=%d ortho=%d extent", case_name, view_index, ortho_index);
                ok = Check(Nearf(quad.world_half_extent, expected_half)
                        && NearV3(quad.world_center, glm::vec3(model * glm::vec4(framing.center, 1.0f))), label) && ok;

                ssbo::InstanceTransformRow row;
                snprintf(label, sizeof(label), "%s view=%d ortho=%d row", case_name, view_index, ortho_index);
                ok = Check(ApplyImpostorBillboardRow(quad, row), label) && ok;
                const glm::quat row_q(row.rotation[3], row.rotation[0], row.rotation[1], row.rotation[2]);
                const glm::mat3 row_basis = glm::mat3_cast(row_q);
                const glm::vec3 row_pos(row.position[0], row.position[1], row.position[2]);
                const glm::vec3 row_scale(row.scale[0], row.scale[1], row.scale[2]);
                snprintf(label, sizeof(label), "%s view=%d ortho=%d row_basis", case_name, view_index, ortho_index);
                ok = Check(NearV3(glm::vec3(row_basis[0]), -world_view_right)
                        && NearV3(glm::vec3(row_basis[1]), world_view_dir)
                        && NearV3(glm::vec3(row_basis[2]), world_view_up)
                        && Nearf(row_scale.x, -expected_half)
                        && Nearf(row_scale.z, expected_half)
                        && row.texture_layer == view.layer, label) && ok;

                // Row 重建的四角必须等于保存的捕获基 + framing 映射的模型局部平面点。
                for (int corner = 0; corner < 4; ++corner)
                {
                    const float x = (corner & 1) ? 1.0f : -1.0f;
                    const float z = (corner & 2) ? 1.0f : -1.0f;
                    const glm::vec3 local_plane = framing.center
                        + view.right * (x * framing.half_extent)
                        + view.up * (z * framing.half_extent);
                    const glm::vec3 expected_world = glm::vec3(model * glm::vec4(local_plane, 1.0f));
                    const glm::vec3 row_world = row_pos + row_basis * glm::vec3(x * row_scale.x, 0.0f, z * row_scale.z);
                    snprintf(label, sizeof(label), "%s view=%d corner=%d row_corner", case_name, view_index, corner);
                    ok = Check(NearV3(row_world, expected_world, 1.0e-3f), label) && ok;

                    float u = 0.0f, v = 0.0f;
                    snprintf(label, sizeof(label), "%s view=%d corner=%d uv", case_name, view_index, corner);
                    ok = Check(ProjectImpostorLocalToUV(view, framing, local_plane, u, v)
                            && Nearf(u, (x + 1.0f) * 0.5f)
                            && Nearf(v, (1.0f - z) * 0.5f), label) && ok;

                    const float local_depth = ComputeImpostorLocalDepth(view, framing, local_plane);
                    snprintf(label, sizeof(label), "%s view=%d corner=%d planar_depth", case_name, view_index, corner);
                    ok = Check(Nearf(local_depth, kImpostorPlanarLocalDepth, 1.0e-4f), label) && ok;
                }

                // 保存的捕获矩阵与 UV 公式一致（corners 映射到 NDC ±1）。
                const glm::mat4 capture = BuildImpostorCaptureMatrix(view, framing);
                const glm::vec3 test_point = framing.center + view.right * (0.25f * framing.half_extent)
                                           + view.up * (-0.4f * framing.half_extent);
                float test_u = 0.0f, test_v = 0.0f;
                const bool uv_ok = ProjectImpostorLocalToUV(view, framing, test_point, test_u, test_v);
                const glm::vec4 clip = capture * glm::vec4(test_point, 1.0f);
                snprintf(label, sizeof(label), "%s view=%d capture_uv", case_name, view_index);
                ok = Check(uv_ok && Nearf(test_u, clip.x * 0.5f + 0.5f)
                        && Nearf(test_v, clip.y * 0.5f + 0.5f), label) && ok;
            }
        }
        return ok;
    }

    bool TestGeometryPolicies(const ImpostorSnapshot &ring_snapshot)
    {
        bool ok = true;
        const glm::mat4 model(1.0f);

        ImpostorBillboardCamera outside_camera;
        const glm::vec3 outside_dir = glm::normalize(glm::vec3(std::cos(glm::radians(30.0f)), 0.0f, std::sin(glm::radians(30.0f))));
        outside_camera.position = outside_dir * 10.0f;
        outside_camera.forward = -outside_dir;
        outside_camera.orthographic = true;

        ImpostorBillboardQuad quad;
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        ok = Check(BuildImpostorBillboardQuad(ring_snapshot, model, outside_camera,
                                              ImpostorOutsidePolicy::FallbackToModel, quad, &reason)
                && quad.selection.fallback_to_model && !quad.selection.in_domain
                && !quad.draw_billboard, "outside default falls back to model") && ok;
        ssbo::InstanceTransformRow row;
        ok = Check(!ApplyImpostorBillboardRow(quad, row), "fallback quad must not produce row") && ok;

        ok = Check(BuildImpostorBillboardQuad(ring_snapshot, model, outside_camera,
                                              ImpostorOutsidePolicy::NearestEdge, quad, &reason)
                && !quad.selection.fallback_to_model && !quad.selection.in_domain
                && quad.draw_billboard && quad.layer == 0u, "outside nearest-edge uses closest sampled layer") && ok;

        // 环缝：350° 最近采样为 0°，而不是 270° 的最后一层。
        const glm::vec3 seam_dir = glm::normalize(glm::vec3(std::cos(glm::radians(350.0f)),
                                                            std::sin(glm::radians(350.0f)), 0.0f));
        ImpostorBillboardCamera seam_camera;
        seam_camera.position = seam_dir * 10.0f;
        seam_camera.forward = -seam_dir;
        ok = Check(BuildImpostorBillboardQuad(ring_snapshot, model, seam_camera,
                                              ImpostorOutsidePolicy::FallbackToModel, quad, &reason)
                && quad.draw_billboard && quad.selection.in_domain && quad.layer == 0u, "azimuth seam selects layer zero") && ok;

        // 不支持的实例变换必须显式失败，由调用方回退模型。
        ImpostorBillboardCamera front_camera;
        front_camera.position = glm::vec3(10.0f, 0.0f, 0.0f);
        front_camera.forward = glm::vec3(-1.0f, 0.0f, 0.0f);
        ImpostorStatusReason bad_reason = ImpostorStatusReason::None;
        const glm::mat4 non_uniform = glm::scale(glm::mat4(1.0f), glm::vec3(2.0f, 1.0f, 1.0f));
        ok = Check(!BuildImpostorBillboardQuad(ring_snapshot, non_uniform, front_camera,
                                               ImpostorOutsidePolicy::FallbackToModel, quad, &bad_reason)
                && bad_reason == ImpostorStatusReason::InvalidSpec, "non-uniform scale rejected") && ok;
        const glm::mat4 reflected = glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 1.0f));
        bad_reason = ImpostorStatusReason::None;
        ok = Check(!BuildImpostorBillboardQuad(ring_snapshot, reflected, front_camera,
                                               ImpostorOutsidePolicy::FallbackToModel, quad, &bad_reason)
                && bad_reason == ImpostorStatusReason::InvalidSpec, "reflection rejected") && ok;
        const glm::mat4 degenerate(0.0f);
        bad_reason = ImpostorStatusReason::None;
        ok = Check(!BuildImpostorBillboardQuad(ring_snapshot, degenerate, front_camera,
                                               ImpostorOutsidePolicy::FallbackToModel, quad, &bad_reason)
                && bad_reason == ImpostorStatusReason::InvalidSpec, "degenerate model matrix rejected") && ok;

        ImpostorSnapshot empty;
        bad_reason = ImpostorStatusReason::None;
        ok = Check(!BuildImpostorBillboardQuad(empty, model, front_camera,
                                               ImpostorOutsidePolicy::FallbackToModel, quad, &bad_reason)
                && bad_reason == ImpostorStatusReason::ResourceNotReady, "invalid snapshot reports resource not ready") && ok;
        return ok;
    }

    void ExtractRGB(const uint8_t *p, const TextureReadbackInfo &info, uint8_t &r, uint8_t &g, uint8_t &b)
    {
        if (info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            const uint32_t packed = uint32_t(p[0]) | (uint32_t(p[1]) << 8)
                                  | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
            const uint32_t r10 = packed & 0x3FFu;
            const uint32_t g10 = (packed >> 10) & 0x3FFu;
            const uint32_t b10 = (packed >> 20) & 0x3FFu;
            r = static_cast<uint8_t>((r10 * 255u + 511u) / 1023u);
            g = static_cast<uint8_t>((g10 * 255u + 511u) / 1023u);
            b = static_cast<uint8_t>((b10 * 255u + 511u) / 1023u);
        }
        else if (info.format == VK_FORMAT_B8G8R8A8_UNORM || info.format == VK_FORMAT_B8G8R8A8_SRGB
         || info.format == VK_FORMAT_B8G8R8_UNORM || info.format == VK_FORMAT_B8G8R8_SRGB)
        {
            b = p[0]; g = p[1]; r = p[2];
        }
        else
        {
            r = p[0]; g = p[1]; b = p[2];
        }
    }

    struct Readback
    {
        ValueArray<uint8_t> color;
        ValueArray<uint8_t> depth;
        TextureReadbackInfo color_info;
        TextureReadbackInfo depth_info;
        bool valid = false;
    };

    bool ReadTargets(IRenderTarget *target, Readback &out)
    {
        out = Readback();
        if (!ReadbackColorTarget(target, out.color, 0u, &out.color_info)
         || !ReadbackDepthTarget(target, out.depth, &out.depth_info))
            return false;
        out.valid = out.color_info.valid && out.depth_info.valid
                 && out.color_info.width == kSize && out.color_info.height == kSize
                 && out.depth_info.width == kSize && out.depth_info.height == kSize
                 && out.color_info.pixel_size >= 3u && out.depth_info.pixel_size >= 4u
                 && out.color.GetCount() >= out.color_info.row_pitch * kSize
                 && out.depth.GetCount() >= out.depth_info.row_pitch * kSize;
        return out.valid;
    }

    uint8_t PixelChannel(const ValueArray<uint8_t> &data, const TextureReadbackInfo &info,
                         const uint32_t x, const uint32_t y, const uint32_t c)
    {
        return data.GetData()[size_t(y) * info.row_pitch + size_t(x) * info.pixel_size + c];
    }

    float PixelDepth(const Readback &rb, const uint32_t x, const uint32_t y)
    {
        const uint8_t *src = rb.depth.GetData() + size_t(y) * rb.depth_info.row_pitch
                           + size_t(x) * rb.depth_info.pixel_size;
        float depth = 0.0f;
        std::memcpy(&depth, src, sizeof(float));
        return depth;
    }

    bool PixelIsBackground(const Readback &rb, const uint32_t x, const uint32_t y)
    {
        uint8_t r = 0u, g = 0u, b = 0u;
        const uint8_t *src = rb.color.GetData() + size_t(y) * rb.color_info.row_pitch
                           + size_t(x) * rb.color_info.pixel_size;
        ExtractRGB(src, rb.color_info, r, g, b);
        return r <= 4u && g <= 4u && b <= 4u;
    }

    bool MatchPattern(const Readback &rb, const uint32_t x, const uint32_t y,
                      const uint32_t layer, const int quadrant, char *why, const size_t why_size)
    {
        uint8_t er = 0u, eg = 0u, eb = 0u;
        PatternColor(layer, quadrant, er, eg, eb);
        uint8_t r = 0u, g = 0u, b = 0u;
        const uint8_t *src = rb.color.GetData() + size_t(y) * rb.color_info.row_pitch
                           + size_t(x) * rb.color_info.pixel_size;
        ExtractRGB(src, rb.color_info, r, g, b);
        const bool ok = std::fabs(float(r) - float(er)) <= kPatternTolerance
                     && std::fabs(float(g) - float(eg)) <= kPatternTolerance
                     && std::fabs(float(b) - float(eb)) <= kPatternTolerance;
        if (!ok)
            snprintf(why, why_size, "layer=%u quad=%d pixel=(%u,%u) got=(%u,%u,%u) expected=(%u,%u,%u) fmt=%d",
                     layer, quadrant, x, y, r, g, b, er, eg, eb, static_cast<int>(rb.color_info.format));
        return ok;
    }

    bool ProjectUVToPixel(const glm::mat4 &view_projection,
                          const ImpostorCaptureView &view,
                          const ImpostorViewFraming &framing,
                          const glm::mat4 &model_to_world,
                          const float u, const float v,
                          int &out_x, int &out_y)
    {
        const glm::vec3 local_plane = framing.center
            + view.right * ((u * 2.0f - 1.0f) * framing.half_extent)
            + view.up * ((1.0f - 2.0f * v) * framing.half_extent);
        const glm::vec4 clip = view_projection * (model_to_world * glm::vec4(local_plane, 1.0f));
        if (!(clip.w > 1.0e-6f))
            return false;
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        out_x = static_cast<int>(std::floor((ndc.x * 0.5f + 0.5f) * static_cast<float>(kSize)));
        out_y = static_cast<int>(std::floor((ndc.y * 0.5f + 0.5f) * static_cast<float>(kSize)));
        return out_x >= 0 && out_x < static_cast<int>(kSize)
            && out_y >= 0 && out_y < static_cast<int>(kSize);
    }

    void ConfigureCamera(CameraComponent *camera, IRenderTarget *target,
                         const glm::vec3 &position, const glm::vec3 &target_pos,
                         const glm::vec3 &up, const glm::vec3 &forward,
                         const glm::mat4 &projection)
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
        camera->custom_view = math::LookAtMatrix(camera->position, math::Vector3f(target_pos.x, target_pos.y, target_pos.z), camera->world_up);
        camera->custom_projection = projection;
        camera->matrix_dirty = true;
    }

    bool RenderAndRead(ECSContext *world, CameraComponent *camera, IRenderTarget *target, Readback &out)
    {
        TargetPassRequest req{};
        req.target = target;
        req.camera = camera;
        req.delta_time = 0.016f;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
        for (uint32_t frame = 0u; frame < 2u; ++frame)
        {
            camera->matrix_dirty = true;
            if (!Check(world->RenderTo(req), "RenderTo failed"))
                return false;
        }
        return Check(ReadTargets(target, out), "color/depth readback failed");
    }

    uint32_t CountNonBackground(const Readback &rb)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0u; y < kSize; ++y)
            for (uint32_t x = 0u; x < kSize; ++x)
                if (!PixelIsBackground(rb, x, y))
                    ++count;
        return count;
    }

    uint32_t CountNonZeroDepth(const Readback &rb)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0u; y < kSize; ++y)
            for (uint32_t x = 0u; x < kSize; ++x)
                if (PixelDepth(rb, x, y) > 1.0e-5f)
                    ++count;
        return count;
    }

    bool ValidateRenderedPattern(const Readback &rb,
                                 const ImpostorSnapshot &snapshot,
                                 const ImpostorViewLayout &layout,
                                 const uint32_t layer,
                                 const glm::mat4 &model,
                                 const glm::mat4 &view_projection,
                                 const char *label)
    {
        bool ok = true;
        const ImpostorCaptureView &view = layout.views[static_cast<int>(layer)];
        const ImpostorViewFraming &framing = snapshot.framings[static_cast<int>(layer)];
        static const float kQuadrantUV[4][2] = {
            { 0.25f, 0.25f }, { 0.75f, 0.25f }, { 0.25f, 0.75f }, { 0.75f, 0.75f }
        };
        char why[256];
        for (int q = 0; q < 4; ++q)
        {
            int px = 0, py = 0;
            if (!Check(ProjectUVToPixel(view_projection, view, framing, model,
                                        kQuadrantUV[q][0], kQuadrantUV[q][1], px, py),
                       "project quadrant sample failed"))
                return false;
            why[0] = '\0';
            if (!MatchPattern(rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py), layer, q, why, sizeof(why)))
            {
                GLogError("[ImpostorBillboardGPU] %s %s", label, why);
                ok = false;
            }
            if (!Check(PixelDepth(rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py)) > 1.0e-5f,
                       "opaque impostor pixel did not write depth"))
                ok = false;
        }

        // 透明边界：采样落在 UV 边距内，不得覆盖背景颜色或写深度。
        int bx = 0, by = 0;
        if (Check(ProjectUVToPixel(view_projection, view, framing, model, 0.03f, 0.5f, bx, by),
                  "project transparent border sample failed"))
        {
            const uint32_t ux = static_cast<uint32_t>(bx);
            const uint32_t uy = static_cast<uint32_t>(by);
            if (!Check(PixelIsBackground(rb, ux, uy), "transparent border wrote background color/premultiplied alpha"))
                ok = false;
            if (!Check(PixelDepth(rb, ux, uy) <= 1.0e-5f, "transparent border wrote valid depth"))
                ok = false;
        }
        if (!Check(PixelDepth(rb, 0u, 0u) <= 1.0e-5f, "off-quad background wrote depth"))
            ok = false;
        return ok;
    }

    bool TestGpuRendering(GraphicsContext *graphics, ECSContext *world, IRenderTarget *target,
                          InstanceRenderPipeline *pipeline, CameraComponent *camera)
    {
        bool ok = true;
        TextureManager *tm = graphics ? graphics->GetTextureManager() : nullptr;
        ok = Check(tm != nullptr, "texture manager missing") && ok;
        if (!tm)
            return false;

        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = "BillboardSynthetic";
        spec.mode = ImpostorMaterialMode::FixedColor;
        spec.depth = ImpostorDepthEncoding::None;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = 4u;
        ImpostorViewLayout layout;
        SharedPtr<ImpostorSnapshot> snapshot = MakeSyntheticSnapshot(tm, spec, layout);
        ok = Check(snapshot && snapshot->IsValid(), "synthetic snapshot creation failed") && ok;
        if (!snapshot)
            return false;

        ok = TestGeometryCase(*snapshot, "horizontal_ring") && ok;
        ok = TestGeometryPolicies(*snapshot) && ok;

        // 其余三种分布的逐采样方向选择检查（任意旋转模型、透视/正交交替）。
        struct DistEntry
        {
            ImpostorViewDistribution distribution;
            uint32_t az;
            uint32_t el;
            float min_el;
            float max_el;
            const char *name;
        };
        const DistEntry others[3] = {
            { ImpostorViewDistribution::LimitedPitchBand, 4u, 3u, -20.0f, 20.0f, "limited_pitch_band" },
            { ImpostorViewDistribution::UpperHemisphere, 4u, 3u, 0.0f, 90.0f, "upper_hemisphere" },
            { ImpostorViewDistribution::FullSphere, 4u, 3u, -90.0f, 90.0f, "full_sphere" },
        };
        for (int d = 0; d < 3; ++d)
        {
            ImpostorGenerateSpec dist_spec = spec;
            dist_spec.name = others[d].name;
            dist_spec.views.distribution = others[d].distribution;
            dist_spec.views.azimuth_count = others[d].az;
            dist_spec.views.elevation_count = others[d].el;
            dist_spec.views.min_elevation_deg = others[d].min_el;
            dist_spec.views.max_elevation_deg = others[d].max_el;
            ImpostorViewLayout dist_layout;
            SharedPtr<ImpostorSnapshot> dist_snapshot = MakeSyntheticSnapshot(tm, dist_spec, dist_layout);
            ok = Check(dist_snapshot && dist_snapshot->IsValid(), "distribution snapshot creation failed") && ok;
            if (dist_snapshot)
                ok = TestGeometryCase(*dist_snapshot, others[d].name) && ok;
        }

        // 真实 GPU 显示路径：世界尺寸 Billboard + 纹理数组 + alpha test coverage。
        ImpostorBillboardBatch batch(graphics, pipeline, snapshot, "ImpostorSynthetic", 4u);
        ok = Check(batch.IsValid() && batch.GetBatchIndex() != UINT32_MAX, "ImpostorBillboardBatch init failed") && ok;
        const glm::mat4 model = glm::scale(glm::mat4(1.0f), glm::vec3(1.5f));
        ok = Check(batch.AddInstance(model) == 0u && batch.GetInstanceCount() == 1u, "add billboard instance failed") && ok;
        if (!ok)
            return false;

        const glm::mat4 ident(1.0f);
        const glm::vec3 bounds_center = (snapshot->bounds.min + snapshot->bounds.max) * 0.5f;
        const glm::vec3 world_center = glm::vec3(model * glm::vec4(bounds_center, 1.0f));
        const glm::mat4 projections[2] = {
            math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f),
            math::OrthoMatrixReversedZ(-4.0f, 4.0f, -4.0f, 4.0f, 0.1f, 50.0f)
        };

        ImpostorCaptureView last_view;
        for (int proj_index = 0; proj_index < 2 && ok; ++proj_index)
        {
            for (int layer_index = 0; layer_index < 4 && ok; ++layer_index)
            {
                const ImpostorCaptureView &view = layout.views[layer_index];
                const glm::vec3 dir = view.direction;
                const glm::vec3 cam_pos = world_center + dir * 8.0f;
                const glm::vec3 cam_fwd = -dir;
                ImpostorBillboardCamera billboard_camera;
                billboard_camera.position = cam_pos;
                billboard_camera.forward = cam_fwd;
                billboard_camera.orthographic = proj_index != 0;
                ok = Check(batch.UpdateForCamera(billboard_camera), "UpdateForCamera failed") && ok;
                const ImpostorBillboardBatch::InstanceState *state = batch.GetInstanceState(0u);
                ok = Check(state && !state->fallback_to_model && state->quad.draw_billboard
                        && state->quad.layer == static_cast<uint32_t>(layer_index), "camera did not select expected layer") && ok;

                const glm::vec3 up = view.up;
                ConfigureCamera(camera, target, cam_pos, world_center, up, cam_fwd, projections[proj_index]);
                Readback rb;
                ok = RenderAndRead(world, camera, target, rb) && ok;
                if (!rb.valid)
                {
                    ok = false;
                    break;
                }
                const uint32_t non_bg = CountNonBackground(rb);
                const uint32_t non_zero_depth = CountNonZeroDepth(rb);
                ok = Check(non_bg > 500u && non_zero_depth > 500u, "billboard did not produce visible opaque pixels") && ok;
                const glm::mat4 vp = projections[proj_index] * math::LookAtMatrix(
                    math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
                    math::Vector3f(world_center.x, world_center.y, world_center.z),
                    math::Vector3f(up.x, up.y, up.z));
                char label[96];
                snprintf(label, sizeof(label), "proj=%d layer=%d", proj_index, layer_index);
                ok = ValidateRenderedPattern(rb, *snapshot, layout, static_cast<uint32_t>(layer_index),
                                             model, vp, label) && ok;
                last_view = view;
            }
        }

        // 移动相机：连续切换层后再回到首层，不得残留旧层。
        if (ok)
        {
            const int sequence[3] = { 3, 1, 0 };
            for (int s = 0; s < 3; ++s)
            {
                const int layer_index = sequence[s];
                const ImpostorCaptureView &view = layout.views[layer_index];
                const glm::vec3 cam_pos = world_center + view.direction * 8.0f;
                ImpostorBillboardCamera billboard_camera;
                billboard_camera.position = cam_pos;
                billboard_camera.forward = -view.direction;
                ok = Check(batch.UpdateForCamera(billboard_camera), "moving camera update failed") && ok;
                const ImpostorBillboardBatch::InstanceState *state = batch.GetInstanceState(0u);
                ok = Check(state && state->quad.layer == static_cast<uint32_t>(layer_index), "moving camera layer mismatch") && ok;
                ConfigureCamera(camera, target, cam_pos, world_center, view.up, -view.direction, projections[0]);
                Readback rb;
                ok = RenderAndRead(world, camera, target, rb) && ok;
                if (!rb.valid) { ok = false; break; }
                const glm::mat4 vp = projections[0] * math::LookAtMatrix(
                    math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
                    math::Vector3f(world_center.x, world_center.y, world_center.z),
                    math::Vector3f(view.up.x, view.up.y, view.up.z));
                char label[96];
                snprintf(label, sizeof(label), "moving step=%d layer=%d", s, layer_index);
                ok = ValidateRenderedPattern(rb, *snapshot, layout, static_cast<uint32_t>(layer_index),
                                             model, vp, label) && ok;
            }
        }

        // 任意旋转模型在 GPU 上的 Billboard 基与图案方向。
        if (ok)
        {
            const glm::mat4 rotated = MakeRotatedTransform(glm::vec3(1.0f, -0.5f, 0.75f), 1.5f);
            ok = Check(batch.SetInstanceTransform(0u, rotated), "set rotated instance failed") && ok;
            const glm::mat3 model_linear(rotated);
            const ImpostorCaptureView &view = layout.views[1]; // +Y
            const ImpostorViewFraming &framing = snapshot->framings[1];
            const glm::vec3 rotated_center = glm::vec3(rotated * glm::vec4(framing.center, 1.0f));
            const glm::vec3 dir_world = glm::normalize(model_linear * view.direction);
            const glm::vec3 up_world = glm::normalize(model_linear * view.up);
            const glm::vec3 cam_pos = rotated_center + dir_world * 8.0f;
            ImpostorBillboardCamera billboard_camera;
            billboard_camera.position = cam_pos;
            billboard_camera.forward = -dir_world;
            billboard_camera.orthographic = true;
            ok = Check(batch.UpdateForCamera(billboard_camera), "rotated UpdateForCamera failed") && ok;
            const ImpostorBillboardBatch::InstanceState *state = batch.GetInstanceState(0u);
            ok = Check(state && state->quad.draw_billboard && state->quad.layer == 1u
                    && NearV3(state->quad.world_right, glm::normalize(model_linear * view.right))
                    && NearV3(state->quad.world_up, up_world), "rotated billboard basis incorrect") && ok;
            ConfigureCamera(camera, target, cam_pos, rotated_center, up_world, -dir_world, projections[1]);
            Readback rb;
            ok = RenderAndRead(world, camera, target, rb) && ok;
            if (rb.valid)
            {
                const glm::mat4 vp = projections[1] * math::LookAtMatrix(
                    math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
                    math::Vector3f(rotated_center.x, rotated_center.y, rotated_center.z),
                    math::Vector3f(up_world.x, up_world.y, up_world.z));
                ok = ValidateRenderedPattern(rb, *snapshot, layout, 1u, rotated, vp, "rotated_model") && ok;
            }
            else
                ok = false;
            (void)last_view;
        }

        // 范围外默认回退模型（隐藏 Billboard），显式 NearestEdge 才显示最近层。
        if (ok)
        {
            ok = Check(batch.SetInstanceTransform(0u, model), "restore instance transform failed") && ok;
            const glm::vec3 outside_dir = glm::normalize(glm::vec3(std::cos(glm::radians(30.0f)), 0.0f, std::sin(glm::radians(30.0f))));
            const glm::vec3 cam_pos = world_center + outside_dir * 8.0f;
            ImpostorBillboardCamera billboard_camera;
            billboard_camera.position = cam_pos;
            billboard_camera.forward = -outside_dir;
            billboard_camera.orthographic = false;
            ok = Check(batch.UpdateForCamera(billboard_camera), "outside default update failed") && ok;
            const ImpostorBillboardBatch::InstanceState *state = batch.GetInstanceState(0u);
            ok = Check(state && state->fallback_to_model && !state->quad.draw_billboard
                    && state->quad.selection.fallback_to_model, "outside default did not mark model fallback") && ok;
            ConfigureCamera(camera, target, cam_pos, world_center, glm::vec3(0.0f, 0.0f, 1.0f), -outside_dir, projections[0]);
            Readback hidden;
            ok = RenderAndRead(world, camera, target, hidden) && ok;
            if (hidden.valid)
                ok = Check(CountNonBackground(hidden) == 0u && CountNonZeroDepth(hidden) == 0u,
                           "fallback billboard was not hidden") && ok;

            ok = Check(batch.SetInstancePolicy(0u, ImpostorOutsidePolicy::NearestEdge), "set nearest edge failed") && ok;
            ok = Check(batch.UpdateForCamera(billboard_camera), "nearest edge update failed") && ok;
            state = batch.GetInstanceState(0u);
            ok = Check(state && !state->fallback_to_model && state->quad.draw_billboard
                    && state->quad.layer == 0u && !state->quad.selection.in_domain,
                    "nearest edge did not select closest layer") && ok;
            ConfigureCamera(camera, target, cam_pos, world_center, glm::vec3(0.0f, 0.0f, 1.0f), -outside_dir, projections[0]);
            Readback shown;
            ok = RenderAndRead(world, camera, target, shown) && ok;
            if (shown.valid)
            {
                ok = Check(CountNonBackground(shown) > 300u && CountNonZeroDepth(shown) > 300u,
                           "nearest edge produced no pixels") && ok;
                const glm::mat4 vp = projections[0] * math::LookAtMatrix(
                    math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
                    math::Vector3f(world_center.x, world_center.y, world_center.z),
                    math::Vector3f(0.0f, 0.0f, 1.0f));
                ok = ValidateRenderedPattern(shown, *snapshot, layout, 0u, model, vp, "nearest_edge") && ok;
            }
            else
                ok = false;
        }

        batch.SetEnabled(false);
        return ok;
    }

    bool TestGeneratedSnapshot(GraphicsContext *graphics, ECSContext *world, IRenderTarget *target,
                               InstanceRenderPipeline *pipeline, CameraComponent *camera)
    {
        bool ok = true;
        ImpostorJobManager manager(graphics);
        manager.SetBudget(128ull * 1024ull * 1024ull, 1u);
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = "BillboardFlight";
        spec.mode = ImpostorMaterialMode::FixedColor;
        spec.depth = ImpostorDepthEncoding::None;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = 4u;
        spec.width = 32u;
        spec.height = 32u;
        ImpostorJobRequest request;
        request.spec = spec;
        request.model_uri = "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model";
        request.views_per_step = 2u;
        request.max_bytes = 64ull * 1024ull * 1024ull;
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        const uint64_t job = manager.Submit(request, &reason);
        ok = Check(job != 0u && reason == ImpostorStatusReason::None, "submit generated billboard job failed") && ok;
        for (int step = 0; step < 2 && ok; ++step)
            ok = Check(manager.Step() == 1u, "step generated billboard job failed") && ok;
        ImpostorJobInfo info;
        ok = Check(manager.GetJob(job, info) && info.status == ImpostorStatus::Ready && info.has_snapshot,
                   "generated billboard job not ready") && ok;
        SharedPtr<ImpostorSnapshot> snapshot = manager.GetPublishedSnapshot("BillboardFlight");
        ok = Check(snapshot && snapshot->IsValid(), "generated snapshot missing") && ok;
        if (!snapshot)
            return false;

        ImpostorBillboardBatch batch(graphics, pipeline, snapshot, "ImpostorFlight", 1u);
        ok = Check(batch.IsValid(), "generated snapshot batch init failed") && ok;
        const ImpostorViewFraming &framing0 = snapshot->framings[0];
        const glm::vec3 bounds_center = (snapshot->bounds.min + snapshot->bounds.max) * 0.5f;
        const float uniform_scale = 1.5f / framing0.half_extent;
        const glm::mat4 model = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f))
                              * glm::scale(glm::mat4(1.0f), glm::vec3(uniform_scale));
        // 将模型中心移到世界原点，方便相机围绕原点观察。
        const glm::mat4 centered = glm::translate(glm::mat4(1.0f), -uniform_scale * bounds_center) * model;
        ok = Check(batch.AddInstance(centered) == 0u, "generated billboard add instance failed") && ok;
        if (!ok || !batch.IsValid())
            return false;

        const glm::vec3 cam_pos(0.0f, 8.0f, 0.0f);
        ImpostorBillboardCamera billboard_camera;
        billboard_camera.position = cam_pos;
        billboard_camera.forward = glm::vec3(0.0f, -1.0f, 0.0f);
        billboard_camera.orthographic = false;
        ok = Check(batch.UpdateForCamera(billboard_camera), "generated billboard camera update failed") && ok;
        const ImpostorBillboardBatch::InstanceState *state = batch.GetInstanceState(0u);
        ok = Check(state && state->quad.draw_billboard && state->quad.layer == 1u,
                   "generated billboard did not select +Y layer") && ok;

        const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);
        ConfigureCamera(camera, target, cam_pos, glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 1.0f),
                        glm::vec3(0.0f, -1.0f, 0.0f), projection);
        Readback rb;
        ok = RenderAndRead(world, camera, target, rb) && ok;
        if (rb.valid)
            ok = Check(CountNonBackground(rb) > 32u && CountNonZeroDepth(rb) > 32u,
                       "generated FlightHelmet billboard was not visible") && ok;
        else
            ok = false;
        batch.SetEnabled(false);
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorBillboardGPU"));
    AppFramework app(OS_TEXT("TestImpostorBillboardGPU"));
    if (!app.Init(128, 128))
    {
        const bool env_unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning("[ImpostorBillboardGPU] no graphics session/Vulkan device; %s",
                    env_unavailable ? "skipping" : "init failed");
        (void)app.Close();
        return env_unavailable ? 77 : 1;
    }

    bool ok = true;
    GraphicsContext *graphics = app.GetECSContext()
        ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    ok = Check(graphics != nullptr, "graphics context unavailable") && ok;

    OffscreenWorldDesc desc;
    desc.width = kSize;
    desc.height = kSize;
    desc.name = "ImpostorBillboardProbe";
    desc.resource_prefix = "ImpostorBillboardProbe";
    desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "offscreen world creation failed") && ok;

    ECSContext *world = host ? host->GetWorld() : nullptr;
    IRenderTarget *target = host ? host->GetRenderTarget() : nullptr;
    if (ok && world && target)
    {
        EnsureCoreEcsSystems(world, target);
        Entity *camera_entity = world->CreateEntity<Entity>("ImpostorBillboardCamera");
        CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        InstanceRenderPipeline *pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        ok = Check(camera && pipeline, "camera or instance pipeline missing") && ok;
        if (ok)
        {
            ok = TestGpuRendering(graphics, world, target, pipeline, camera) && ok;
            ok = TestGeneratedSnapshot(graphics, world, target, pipeline, camera) && ok;
        }
    }

    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "prepare close failed") && ok;
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError("[ImpostorBillboardGPU] DestroyDependents failed: %s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    ok = Check(app.Close().IsTerminalSuccess(), "close failed") && ok;
    if (ok)
        GLogInfo(u8"=== TestImpostorBillboardGPU passed ===");
    return ok ? 0 : 1;
}

#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/instance/ModelBatchSystem.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/ecs/support/impostor/ImpostorLod.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/GPUModelRefComponent.h>
#include<hgl/ecs/components/GPUInstancedModelBatchComponent.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include<hgl/scene/render/shadow/CascadedShadowController.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/EnvironmentManager.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/scene/ssbo/InstanceCustomData.h>
#include<hgl/scene/ubo/ModelExpansionArena.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/utf.h>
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
    constexpr uint8_t kDepthQuadrantBytes[4] = { 0u, 64u, 192u, 255u };

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
            GLogError("[ImpostorPbrForwardGPU] %s", what);
        return ok;
    }

    bool Nearf(const float a, const float b, const float eps)
    {
        return std::fabs(a - b) <= eps;
    }

    Geometry *CreateModelQuadMesh(AppFramework &app, GraphicsContext *gc, const char *name)
    {
        auto *device = app.GetDevice();
        auto *buffer_manager = gc ? gc->GetBufferManager() : nullptr;
        auto *registry = gc ? gc->GetGeometryAssetRegistry() : nullptr;
        if (!device || !buffer_manager || !registry)
            return nullptr;
        // YZ quad at x=0, facing +X, matching the +X Impostor view framing.
        const float positions[18] = {
            0.0f, -1.0f, -1.0f, 0.0f,  1.0f, -1.0f, 0.0f,  1.0f,  1.0f,
            0.0f, -1.0f, -1.0f, 0.0f,  1.0f,  1.0f, 0.0f, -1.0f,  1.0f
        };
        const float normals[18] = {
            1,0,0, 1,0,0, 1,0,0, 1,0,0, 1,0,0, 1,0,0
        };
        const float uvs[12] = {
            0,1, 1,1, 1,0, 0,1, 1,0, 0,0
        };
        const GeometryVertexFormat format{
            {::hgl::render::VertexSemantic::Position, VF_V3F},
            {::hgl::render::VertexSemantic::Normal,   VF_V3F},
            {::hgl::render::VertexSemantic::TexCoord, VF_V2F},
        };
        GeometryCreater creater(device, format, buffer_manager);
        if (!creater.Init(AnsiString(name), 6u)
         || !creater.WriteVertexAttribBuffer(::hgl::render::VertexSemantic::Position, VF_V3F, positions)
         || !creater.WriteVertexAttribBuffer(::hgl::render::VertexSemantic::Normal, VF_V3F, normals)
         || !creater.WriteVertexAttribBuffer(::hgl::render::VertexSemantic::TexCoord, VF_V2F, uvs))
            return nullptr;
        Geometry *geometry = creater.Create();
        if (!geometry)
            return nullptr;
        return registry->AdoptRuntimeGeometry(
            geometry,
            ToU8String(AnsiString("runtime:PbrForward.") + AnsiString(name)),
            "[ImpostorPbrForwardGPU]");
    }

    ::hgl::render::vulkan::Texture2DArray *CreateUploadedArray(TextureManager *tm, const char *name,
                                           const uint32_t layers, const ValueArray<uint8_t> &texels)
    {
        ::hgl::render::vulkan::Texture2DArray *array = tm->CreateTexture2DArray(
            name, kTexSize, kTexSize, layers, PF_RGBA8UN, 1u);
        if (!array)
            return nullptr;
        ::hgl::render::vulkan::BufferAutoDelete<::hgl::render::vulkan::Buffer> staging(
            tm->CreateTransferSourceBuffer(static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData()));
        if (!staging)
            return nullptr;
        RectScope2ui scope;
        scope.Width = kTexSize;
        scope.Height = kTexSize;
        if (!tm->ChangeTexture2DArray(array, staging, scope, 0u, layers,
                                      VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT))
            return nullptr;
        array->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        return array;
    }

    SharedPtr<ImpostorSnapshot> MakeSyntheticPbrSnapshot(TextureManager *tm, const char *name,
                                                         const bool with_depth,
                                                         const uint8_t base_r, const uint8_t base_g,
                                                         const uint8_t base_b, const uint8_t metallic,
                                                         const uint8_t base_alpha = 255u,
                                                         const uint8_t material_alpha = 255u,
                                                         const float alpha_cutoff = 0.5f,
                                                         const uint8_t *layer_rgb = nullptr,
                                                         const bool split_neighbor_uv = false)
    {
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = name;
        spec.mode = ImpostorMaterialMode::PBRSurface;
        spec.depth = with_depth ? ImpostorDepthEncoding::Unorm8 : ImpostorDepthEncoding::None;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = 4u;
        spec.width = kTexSize;
        spec.height = kTexSize;
        spec.alpha_cutoff = alpha_cutoff;

        ImpostorViewLayout layout;
        if (!BuildImpostorViewLayout(spec.views, layout))
            return SharedPtr<ImpostorSnapshot>();

        ImpostorBounds bounds;
        bounds.min = glm::vec3(-1.0f, -1.0f, -1.0f);
        bounds.max = glm::vec3(1.0f, 1.0f, 1.0f);

        SharedPtr<ImpostorSnapshot> snapshot(new ImpostorSnapshot());
        snapshot->snapshot_id = with_depth ? 201u : 200u;
        snapshot->job_id = snapshot->snapshot_id;
        snapshot->spec = spec;
        snapshot->layout = layout;
        snapshot->bounds = bounds;
        snapshot->resolved_model_path = "synthetic:ImpostorPbrForward";
        snapshot->owner = tm;
        for (int i = 0; i < layout.views.GetCount(); ++i)
        {
            ImpostorViewFraming framing;
            if (!ComputeImpostorViewFraming(layout.views[i], bounds, framing))
                return SharedPtr<ImpostorSnapshot>();
            snapshot->framings.Add(framing);
        }

        const int layers = layout.views.GetCount();
        const size_t layer_pixels = static_cast<size_t>(kTexSize) * kTexSize;
        ValueArray<uint8_t> base_texels, normal_texels, material_texels, emissive_texels, depth_texels, shaded_texels;
        base_texels.Reserve(static_cast<int>(layer_pixels * layers * 4u));
        normal_texels.Reserve(static_cast<int>(layer_pixels * layers * 4u));
        material_texels.Reserve(static_cast<int>(layer_pixels * layers * 4u));
        emissive_texels.Reserve(static_cast<int>(layer_pixels * layers * 4u));
        depth_texels.Reserve(static_cast<int>(layer_pixels * layers * 4u));
        shaded_texels.Reserve(static_cast<int>(layer_pixels * layers * 4u));
        for (int layer = 0; layer < layers; ++layer)
        {
            const glm::vec3 normal = layout.views[layer].direction;
            const uint8_t nr = static_cast<uint8_t>(std::lround((normal.x * 0.5f + 0.5f) * 255.0f));
            const uint8_t ng = static_cast<uint8_t>(std::lround((normal.y * 0.5f + 0.5f) * 255.0f));
            const uint8_t nb = static_cast<uint8_t>(std::lround((normal.z * 0.5f + 0.5f) * 255.0f));
            for (uint32_t y = 0u; y < kTexSize; ++y)
            {
                for (uint32_t x = 0u; x < kTexSize; ++x)
                {
                    const bool inside = x >= kMargin && x < kTexSize - kMargin
                                     && y >= kMargin && y < kTexSize - kMargin;
                    uint8_t base[4] = { 0u, 0u, 0u, 0u };
                    uint8_t normal_px[4] = { 0u, 0u, 0u, 0u };
                    uint8_t material[4] = { 0u, 0u, 0u, 0u };
                    uint8_t emissive[4] = { 0u, 0u, 0u, 0u };
                    uint8_t depth[4] = { 0u, 0u, 0u, 0u };
                    uint8_t shaded[4] = { 0u, 0u, 0u, 0u };
                    if (inside)
                    {
                        base[0] = base_r; base[1] = base_g; base[2] = base_b; base[3] = base_alpha;
                        if (layer_rgb)
                        {
                            base[0] = layer_rgb[layer * 3 + 0];
                            base[1] = layer_rgb[layer * 3 + 1];
                            base[2] = layer_rgb[layer * 3 + 2];
                        }
                        if (split_neighbor_uv && layer == 1)
                        {
                            // Layer 1 colours differ by UV half so a wrong same-UV
                            // neighbour sample is distinguishable from reprojection.
                            const bool left = x < kTexSize / 2u;
                            base[0] = 30u;
                            base[1] = left ? 30u : 240u;
                            base[2] = left ? 240u : 30u;
                        }
                        normal_px[0] = nr; normal_px[1] = ng; normal_px[2] = nb; normal_px[3] = 255u;
                        material[0] = 128u; material[1] = metallic; material[2] = 255u; material[3] = material_alpha;
                        emissive[0] = 13u; emissive[1] = 6u; emissive[2] = 0u; emissive[3] = 10u;
                        const bool left = x < kTexSize / 2u;
                        const bool top = y < kTexSize / 2u;
                        const int quadrant = top ? (left ? 0 : 1) : (left ? 2 : 3);
                        depth[0] = kDepthQuadrantBytes[quadrant];
                        depth[1] = 255u;
                        depth[3] = 255u;
                        shaded[0] = base_r; shaded[1] = base_g; shaded[2] = base_b; shaded[3] = 255u;
                    }
                    base_texels.Add(base, 4u);
                    normal_texels.Add(normal_px, 4u);
                    material_texels.Add(material, 4u);
                    emissive_texels.Add(emissive, 4u);
                    depth_texels.Add(depth, 4u);
                    shaded_texels.Add(shaded, 4u);
                }
            }
        }

        snapshot->channels[static_cast<uint32_t>(ImpostorChannel::ShadedColor)] =
            CreateUploadedArray(tm, AnsiString(name) + "_Shaded", layers, shaded_texels);
        snapshot->channels[static_cast<uint32_t>(ImpostorChannel::BaseColor)] =
            CreateUploadedArray(tm, AnsiString(name) + "_Base", layers, base_texels);
        snapshot->channels[static_cast<uint32_t>(ImpostorChannel::Normal)] =
            CreateUploadedArray(tm, AnsiString(name) + "_Normal", layers, normal_texels);
        snapshot->channels[static_cast<uint32_t>(ImpostorChannel::Material)] =
            CreateUploadedArray(tm, AnsiString(name) + "_Material", layers, material_texels);
        snapshot->channels[static_cast<uint32_t>(ImpostorChannel::Emissive)] =
            CreateUploadedArray(tm, AnsiString(name) + "_Emissive", layers, emissive_texels);
        if (with_depth)
            snapshot->channels[static_cast<uint32_t>(ImpostorChannel::Depth)] =
                CreateUploadedArray(tm, AnsiString(name) + "_Depth", layers, depth_texels);
        if (!snapshot->IsValid())
            return SharedPtr<ImpostorSnapshot>();
        return snapshot;
    }

    SharedPtr<ImpostorSnapshot> MakeSolidFixedSnapshot(TextureManager *tm, const char *name,
                                                       const uint8_t r, const uint8_t g, const uint8_t b,
                                                       const bool split_neighbor_uv = false)
    {
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = name;
        spec.mode = ImpostorMaterialMode::FixedColor;
        spec.depth = ImpostorDepthEncoding::None;
        spec.views.distribution = ImpostorViewDistribution::HorizontalRing;
        spec.views.azimuth_count = 4u;
        spec.width = kTexSize;
        spec.height = kTexSize;
        ImpostorViewLayout layout;
        if (!BuildImpostorViewLayout(spec.views, layout))
            return SharedPtr<ImpostorSnapshot>();
        ImpostorBounds bounds;
        bounds.min = glm::vec3(-1.0f, -1.0f, -1.0f);
        bounds.max = glm::vec3(1.0f, 1.0f, 1.0f);

        SharedPtr<ImpostorSnapshot> snapshot(new ImpostorSnapshot());
        snapshot->snapshot_id = 300u;
        snapshot->job_id = 300u;
        snapshot->spec = spec;
        snapshot->layout = layout;
        snapshot->bounds = bounds;
        snapshot->resolved_model_path = "synthetic:ImpostorOccluder";
        snapshot->owner = tm;
        const int layers = layout.views.GetCount();
        for (int i = 0; i < layers; ++i)
        {
            ImpostorViewFraming framing;
            if (!ComputeImpostorViewFraming(layout.views[i], bounds, framing))
                return SharedPtr<ImpostorSnapshot>();
            snapshot->framings.Add(framing);
        }
        ValueArray<uint8_t> texels;
        texels.Reserve(static_cast<int>(kTexSize * kTexSize * layers * 4u));
        for (int layer = 0; layer < layers; ++layer)
        {
            for (uint32_t y = 0u; y < kTexSize; ++y)
            {
                for (uint32_t x = 0u; x < kTexSize; ++x)
                {
                    uint8_t px[4] = { 0u, 0u, 0u, 0u };
                    if (x >= 2u && x < kTexSize - 2u && y >= 2u && y < kTexSize - 2u)
                    {
                        px[0] = r; px[1] = g; px[2] = b; px[3] = 255u;
                        if (split_neighbor_uv && layer == 1)
                        {
                            const bool left = x < kTexSize / 2u;
                            px[0] = 20u;
                            px[1] = left ? 20u : 240u;
                            px[2] = left ? 240u : 20u;
                        }
                    }
                    texels.Add(px, 4u);
                }
            }
        }
        snapshot->channels[static_cast<uint32_t>(ImpostorChannel::ShadedColor)] =
            CreateUploadedArray(tm, AnsiString(name) + "_Shaded", layers, texels);
        if (!snapshot->IsValid())
            return SharedPtr<ImpostorSnapshot>();
        return snapshot;
    }

    struct Rgb
    {
        float r = 0.0f;
        float g = 0.0f;
        float b = 0.0f;
        float luma() const { return (r + g + b) / 3.0f; }
    };

    bool DecodeRgb(const TextureReadbackInfo &info, const uint8_t *p, Rgb &out)
    {
        if (info.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        {
            const uint32_t v = uint32_t(p[0]) | (uint32_t(p[1]) << 8)
                             | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
            out.r = float(v & 1023u) / 1023.0f;
            out.g = float((v >> 10u) & 1023u) / 1023.0f;
            out.b = float((v >> 20u) & 1023u) / 1023.0f;
            return true;
        }
        if (info.format == VK_FORMAT_B8G8R8A8_UNORM || info.format == VK_FORMAT_B8G8R8A8_SRGB)
        {
            out.b = float(p[0]) / 255.0f;
            out.g = float(p[1]) / 255.0f;
            out.r = float(p[2]) / 255.0f;
            return true;
        }
        if (info.format == VK_FORMAT_R8G8B8A8_UNORM || info.format == VK_FORMAT_R8G8B8A8_SRGB)
        {
            out.r = float(p[0]) / 255.0f;
            out.g = float(p[1]) / 255.0f;
            out.b = float(p[2]) / 255.0f;
            return true;
        }
        return false;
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

    Rgb PixelColor(const Readback &rb, const uint32_t x, const uint32_t y)
    {
        const uint8_t *p = rb.color.GetData() + size_t(y) * rb.color_info.row_pitch
                         + size_t(x) * rb.color_info.pixel_size;
        Rgb out;
        DecodeRgb(rb.color_info, p, out);
        return out;
    }

    float PixelDepth(const Readback &rb, const uint32_t x, const uint32_t y)
    {
        const uint8_t *p = rb.depth.GetData() + size_t(y) * rb.depth_info.row_pitch
                         + size_t(x) * rb.depth_info.pixel_size;
        float depth = 0.0f;
        std::memcpy(&depth, p, sizeof(float));
        return depth;
    }

    bool ProjectUVToPixel(const glm::mat4 &vp, const ImpostorCaptureView &view,
                          const ImpostorViewFraming &framing, const glm::mat4 &model,
                          const float u, const float v, int &out_x, int &out_y)
    {
        const glm::vec3 local = framing.center
            + view.right * ((u * 2.0f - 1.0f) * framing.half_extent)
            + view.up * ((1.0f - 2.0f * v) * framing.half_extent);
        const glm::vec4 clip = vp * (model * glm::vec4(local, 1.0f));
        if (!(clip.w > 1.0e-6f))
            return false;
        const glm::vec3 ndc = glm::vec3(clip) / clip.w;
        out_x = static_cast<int>(std::floor((ndc.x * 0.5f + 0.5f) * float(kSize)));
        out_y = static_cast<int>(std::floor((ndc.y * 0.5f + 0.5f) * float(kSize)));
        return out_x >= 0 && out_x < int(kSize) && out_y >= 0 && out_y < int(kSize);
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
        camera->custom_view = math::LookAtMatrix(camera->position,
            math::Vector3f(target_pos.x, target_pos.y, target_pos.z), camera->world_up);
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

    void SetMainLight(LightSystem *light, const glm::vec3 &to_light, const float intensity,
                      const float r, const float g, const float b)
    {
        const scene::LightRow *current = light->GetMainLight();
        scene::LightRow row = current ? *current : scene::LightRow{};
        row.flags |= scene::kLightFlagEnabled;
        row.direction_intensity = math::Vector4f(to_light.x, to_light.y, to_light.z, intensity);
        row.color_angle = math::Vector4f(r, g, b, 8.0f);
        light->SetMainLight(row);
    }

    bool TestLightingAndDepth(GraphicsContext *graphics, ECSContext *world, IRenderTarget *target,
                              InstanceRenderPipeline *pipeline, CameraComponent *camera, LightSystem *light)
    {
        bool ok = true;
        TextureManager *tm = graphics ? graphics->GetTextureManager() : nullptr;
        ok = Check(tm != nullptr && light != nullptr, "texture manager or light system missing") && ok;
        if (!ok)
            return false;

        SharedPtr<ImpostorSnapshot> planar_snapshot =
            MakeSyntheticPbrSnapshot(tm, "PbrPlanar", false, 220u, 40u, 24u, 0u);
        SharedPtr<ImpostorSnapshot> depth_snapshot =
            MakeSyntheticPbrSnapshot(tm, "PbrDepth", true, 220u, 40u, 24u, 0u);
        SharedPtr<ImpostorSnapshot> fixed_snapshot =
            MakeSolidFixedSnapshot(tm, "FixedReference", 40u, 220u, 60u);
        ok = Check(planar_snapshot && depth_snapshot && fixed_snapshot,
                   "synthetic PBR/fixed snapshots creation failed") && ok;
        if (!ok)
            return false;

        const glm::mat4 model = glm::scale(glm::mat4(1.0f), glm::vec3(1.5f));
        const glm::vec3 cam_pos(0.0f, 8.0f, 0.0f);
        const glm::vec3 cam_target(0.0f);
        const glm::vec3 cam_up(0.0f, 0.0f, 1.0f);
        const glm::vec3 cam_fwd(0.0f, -1.0f, 0.0f);
        const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);
        const glm::mat4 view = math::LookAtMatrix(
            math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
            math::Vector3f(0.0f), math::Vector3f(cam_up.x, cam_up.y, cam_up.z));
        const glm::mat4 vp = projection * view;
        const ImpostorCaptureView &view1 = planar_snapshot->layout.views[1]; // +Y
        const ImpostorViewFraming &framing1 = planar_snapshot->framings[1];
        ImpostorBillboardCamera billboard_camera;
        billboard_camera.position = cam_pos;
        billboard_camera.forward = cam_fwd;
        billboard_camera.orthographic = false;
        ConfigureCamera(camera, target, cam_pos, cam_target, cam_up, cam_fwd, projection);

        SetMainLight(light, glm::vec3(0.0f, 1.0f, 0.0f), 2.0f, 1.0f, 1.0f, 1.0f);
        if (auto *env = graphics->GetEnvironmentManager())
            env->SetAmbientProvider(::hgl::render::kEnvProfileDefault, "ambient_light_none");

        // Planar path: depth = 0 proxy plane; color follows scene light.
        ImpostorBillboardBatch planar_batch(graphics, pipeline, planar_snapshot, "PbrPlanarBatch", 1u);
        ok = Check(planar_batch.IsValid() && planar_batch.AddInstance(model) == 0u,
                   "planar PBR batch init failed") && ok;
        if (!ok)
            return false;
        ok = Check(planar_batch.UpdateForCamera(billboard_camera), "planar update failed") && ok;
        Readback planar_bright_rb;
        ok = RenderAndRead(world, camera, target, planar_bright_rb) && ok;
        if (!planar_bright_rb.valid)
            return false;
        int px = 0, py = 0;
        ok = Check(ProjectUVToPixel(vp, view1, framing1, model, 0.25f, 0.25f, px, py),
                   "planar sample projection failed") && ok;
        const Rgb planar_lit = PixelColor(planar_bright_rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py));
        const float planar_plane_depth = PixelDepth(planar_bright_rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py));
        ok = Check(planar_lit.luma() > 0.05f && planar_lit.r > planar_lit.g * 1.5f,
                   "planar PBR surface was not forward-lit") && ok;

        // CPU reference for planar plane point depth.
        const glm::vec3 plane_local = framing1.center
            + view1.right * (-0.5f * framing1.half_extent)
            + view1.up * (0.5f * framing1.half_extent);
        const glm::vec4 plane_clip = vp * (model * glm::vec4(plane_local, 1.0f));
        const float expected_plane_depth = plane_clip.z / plane_clip.w;
        ok = Check(Nearf(planar_plane_depth, expected_plane_depth, 0.01f),
                   "planar proxy depth does not match CPU projection") && ok;
        planar_batch.SetEnabled(false);

        // Depth path: each quadrant encodes a different quantized depth byte.
        ImpostorBillboardBatch depth_batch(graphics, pipeline, depth_snapshot, "PbrDepthBatch", 1u);
        ok = Check(depth_batch.IsValid() && depth_batch.AddInstance(model) == 0u,
                   "depth PBR batch init failed") && ok;
        if (!ok)
            return false;
        ok = Check(depth_batch.UpdateForCamera(billboard_camera), "depth update failed") && ok;
        Readback depth_rb;
        ok = RenderAndRead(world, camera, target, depth_rb) && ok;
        if (!depth_rb.valid)
            return false;

        static const float quadrant_uv[4][2] = {
            { 0.25f, 0.25f }, { 0.75f, 0.25f }, { 0.25f, 0.75f }, { 0.75f, 0.75f }
        };
        for (int q = 0; q < 4; ++q)
        {
            int qx = 0, qy = 0;
            if (!Check(ProjectUVToPixel(vp, view1, framing1, model,
                                        quadrant_uv[q][0], quadrant_uv[q][1], qx, qy),
                       "depth quadrant projection failed"))
                return false;
            const Rgb color = PixelColor(depth_rb, static_cast<uint32_t>(qx), static_cast<uint32_t>(qy));
            ok = Check(color.luma() > 0.05f && color.r > color.g * 1.5f,
                       "depth-path PBR surface was not lit") && ok;

            const float decoded_d = float(kDepthQuadrantBytes[q]) / 255.0f;
            const float linear_depth = framing1.depth_min
                + decoded_d * (framing1.depth_max - framing1.depth_min);
            const glm::vec3 local_sample = plane_local - view1.direction * linear_depth;
            const glm::vec4 clip = vp * (model * glm::vec4(local_sample, 1.0f));
            const float expected_depth = clip.z / clip.w;
            const float actual_depth = PixelDepth(depth_rb, static_cast<uint32_t>(qx), static_cast<uint32_t>(qy));
            ok = Check(Nearf(actual_depth, expected_depth, 0.015f),
                       "reconstructed gl_FragDepth mismatch against CPU ZO projection") && ok;
        }

        // Alpha coverage: transparent border must produce no color and no depth.
        int bx = 0, by = 0;
        if (Check(ProjectUVToPixel(vp, view1, framing1, model, 0.03f, 0.5f, bx, by),
                  "coverage border projection failed"))
        {
            const Rgb bg = PixelColor(depth_rb, static_cast<uint32_t>(bx), static_cast<uint32_t>(by));
            ok = Check(bg.luma() <= 0.01f
                    && PixelDepth(depth_rb, static_cast<uint32_t>(bx), static_cast<uint32_t>(by)) <= 1.0e-5f,
                       "transparent PBR border wrote color or depth") && ok;
        }
        else
            ok = false;
        depth_batch.SetEnabled(false);

        // FixedColor RGBA display must stay independent of scene light/environment.
        ImpostorBillboardBatch fixed_batch(graphics, pipeline, fixed_snapshot, "FixedReferenceBatch", 1u);
        ok = Check(fixed_batch.IsValid() && fixed_batch.AddInstance(model) == 0u
                && fixed_batch.UpdateForCamera(billboard_camera), "fixed reference batch init failed") && ok;
        if (!ok)
            return false;
        Readback fixed_before;
        ok = RenderAndRead(world, camera, target, fixed_before) && ok;
        if (!fixed_before.valid)
            return false;
        Rgb fixed_lit = PixelColor(fixed_before, static_cast<uint32_t>(px), static_cast<uint32_t>(py));
        ok = Check(fixed_lit.g > fixed_lit.r * 2.0f, "fixed reference color missing") && ok;
        fixed_batch.SetEnabled(false);

        // Reverse direct light: PBR darkens; FixedColor stays unchanged.
        SetMainLight(light, glm::vec3(0.0f, -1.0f, 0.0f), 2.0f, 1.0f, 1.0f, 1.0f);
        ok = Check(depth_batch.UpdateForCamera(billboard_camera), "depth update after light failed") && ok;
        depth_batch.SetEnabled(true);
        Readback depth_dark_rb;
        ok = RenderAndRead(world, camera, target, depth_dark_rb) && ok;
        depth_batch.SetEnabled(false);
        if (depth_dark_rb.valid)
        {
            const Rgb dark = PixelColor(depth_dark_rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py));
            ok = Check(dark.luma() < planar_lit.luma() * 0.45f,
                       "PBR surface did not follow main light direction") && ok;
        }
        // Re-render fixed reference alone under the changed light.
        fixed_batch.SetEnabled(true);
        Readback fixed_after;
        ok = RenderAndRead(world, camera, target, fixed_after) && ok;
        if (fixed_after.valid)
        {
            const Rgb after = PixelColor(fixed_after, static_cast<uint32_t>(px), static_cast<uint32_t>(py));
            ok = Check(Nearf(after.r, fixed_lit.r, 0.01f) && Nearf(after.g, fixed_lit.g, 0.01f)
                    && Nearf(after.b, fixed_lit.b, 0.01f),
                       "FixedColor output changed with scene light") && ok;
        }
        fixed_batch.SetEnabled(false);

        // Ambient environment change: sky ambient raises PBR, FixedColor unchanged.
        SetMainLight(light, glm::vec3(0.0f, 1.0f, 0.0f), 2.0f, 1.0f, 1.0f, 1.0f);
        if (auto *env = graphics->GetEnvironmentManager())
            env->SetAmbientProvider(::hgl::render::kEnvProfileDefault, "ambient_light_sky");
        ok = Check(depth_batch.UpdateForCamera(billboard_camera), "depth update after ambient failed") && ok;
        depth_batch.SetEnabled(true);
        Readback depth_ambient_rb;
        ok = RenderAndRead(world, camera, target, depth_ambient_rb) && ok;
        depth_batch.SetEnabled(false);
        if (depth_ambient_rb.valid)
        {
            const Rgb ambient = PixelColor(depth_ambient_rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py));
            ok = Check(ambient.luma() > planar_lit.luma() * 1.02f
                    || ambient.b > planar_lit.b + 0.01f,
                       "PBR surface did not follow ambient environment") && ok;
        }

        // Rotated model: local normal (layer direction) must rotate to world view direction.
        depth_batch.SetEnabled(false);
        planar_batch.SetEnabled(false);
        const glm::mat4 rotated = glm::rotate(glm::mat4(1.0f), glm::radians(90.0f), glm::vec3(0.0f, 0.0f, 1.0f));
        const glm::vec3 rotated_dir = glm::vec3(glm::mat3(rotated) * glm::vec3(0.0f, 1.0f, 0.0f));
        SetMainLight(light, rotated_dir, 2.0f, 1.0f, 1.0f, 1.0f);
        ImpostorBillboardBatch rotated_batch(graphics, pipeline, planar_snapshot, "PbrRotatedBatch", 1u);
        ImpostorBillboardCamera rotated_cam;
        rotated_cam.position = rotated_dir * 8.0f;
        rotated_cam.forward = -rotated_dir;
        rotated_cam.orthographic = false;
        ok = Check(rotated_batch.IsValid() && rotated_batch.AddInstance(rotated) == 0u
                && rotated_batch.UpdateForCamera(rotated_cam), "rotated PBR batch failed") && ok;
        ConfigureCamera(camera, target, rotated_cam.position, cam_target, cam_up, rotated_cam.forward, projection);
        Readback rotated_rb;
        ok = RenderAndRead(world, camera, target, rotated_rb) && ok;
        if (rotated_rb.valid)
        {
            // rotated +Y direction maps to -X; camera looks +X; rotated layer selection picks
            // the layer whose world view direction matches; sample screen center region.
            const Rgb rot = PixelColor(rotated_rb, kSize / 2u, kSize / 2u);
            ok = Check(rot.luma() > 0.05f && rot.r > rot.g * 1.5f,
                       "rotated PBR model was not correctly lit") && ok;
        }
        rotated_batch.SetEnabled(false);
        ConfigureCamera(camera, target, cam_pos, cam_target, cam_up, cam_fwd, projection);

        return ok;
    }

    bool TestOcclusion(GraphicsContext *graphics, ECSContext *world, IRenderTarget *target,
                       InstanceRenderPipeline *pipeline, CameraComponent *camera, LightSystem *light)
    {
        bool ok = true;
        TextureManager *tm = graphics->GetTextureManager();
        SharedPtr<ImpostorSnapshot> planar_snapshot =
            MakeSyntheticPbrSnapshot(tm, "OccPlanar", false, 220u, 40u, 24u, 0u);
        SharedPtr<ImpostorSnapshot> depth_snapshot =
            MakeSyntheticPbrSnapshot(tm, "OccDepth", true, 220u, 40u, 24u, 0u);
        SharedPtr<ImpostorSnapshot> occluder_snapshot =
            MakeSolidFixedSnapshot(tm, "OccGreen", 16u, 230u, 24u);
        ok = Check(planar_snapshot && depth_snapshot && occluder_snapshot,
                   "occlusion snapshots creation failed") && ok;
        if (!ok)
            return false;

        const glm::mat4 model = glm::scale(glm::mat4(1.0f), glm::vec3(1.5f));
        const glm::vec3 cam_pos(0.0f, 8.0f, 0.0f);
        const glm::vec3 cam_target(0.0f);
        const glm::vec3 cam_up(0.0f, 0.0f, 1.0f);
        const glm::vec3 cam_fwd(0.0f, -1.0f, 0.0f);
        const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);
        const glm::mat4 view = math::LookAtMatrix(math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
                                                  math::Vector3f(0.0f), math::Vector3f(cam_up.x, cam_up.y, cam_up.z));
        const glm::mat4 vp = projection * view;
        const ImpostorCaptureView &view1 = planar_snapshot->layout.views[1];
        const ImpostorViewFraming &framing1 = planar_snapshot->framings[1];
        ImpostorBillboardCamera billboard_camera;
        billboard_camera.position = cam_pos;
        billboard_camera.forward = cam_fwd;
        billboard_camera.orthographic = false;
        ConfigureCamera(camera, target, cam_pos, cam_target, cam_up, cam_fwd, projection);
        SetMainLight(light, glm::vec3(0.0f, 1.0f, 0.0f), 2.0f, 1.0f, 1.0f, 1.0f);
        if (auto *env = graphics->GetEnvironmentManager())
            env->SetAmbientProvider(::hgl::render::kEnvProfileDefault, "ambient_light_none");

        ImpostorBillboardBatch occluder(graphics, pipeline, occluder_snapshot, "OccluderBatch", 1u);
        ImpostorBillboardBatch planar(graphics, pipeline, planar_snapshot, "OccPlanarBatch", 1u);
        ImpostorBillboardBatch depth(graphics, pipeline, depth_snapshot, "OccDepthBatch", 1u);
        ok = Check(occluder.IsValid() && planar.IsValid() && depth.IsValid(),
                   "occlusion batches init failed") && ok;
        if (!ok)
            return false;

        const glm::mat4 occluder_front = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.5f, 0.0f)) * model;
        const glm::mat4 occluder_back = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, -0.5f, 0.0f)) * model;
        ok = Check(occluder.AddInstance(occluder_front) == 0u
                && planar.AddInstance(model) == 0u && depth.AddInstance(model) == 0u
                && planar.UpdateForCamera(billboard_camera),
                   "occlusion instances add failed") && ok;
        if (!ok)
            return false;

        static const float tl_uv[2] = { 0.25f, 0.25f };
        static const float br_uv[2] = { 0.75f, 0.75f };
        int tl_x = 0, tl_y = 0, br_x = 0, br_y = 0;
        ok = Check(ProjectUVToPixel(vp, view1, framing1, model, tl_uv[0], tl_uv[1], tl_x, tl_y)
                && ProjectUVToPixel(vp, view1, framing1, model, br_uv[0], br_uv[1], br_x, br_y),
                   "occlusion sample projection failed") && ok;

        // Scenario A: occluder at y=+0.5 (distance 7.5). Depth byte 0 reconstructs
        // toward camera (distance ~6.44) -> visible; planar proxy at y=0 -> hidden.
        SetMainLight(light, glm::vec3(0.0f, 1.0f, 0.0f), 2.0f, 1.0f, 1.0f, 1.0f);
        ok = Check(occluder.SetInstanceTransform(0u, occluder_front)
                && occluder.UpdateForCamera(billboard_camera)
                && depth.UpdateForCamera(billboard_camera), "scenario A update failed") && ok;
        planar.SetEnabled(false);
        Readback depth_visible;
        ok = RenderAndRead(world, camera, target, depth_visible) && ok;
        if (depth_visible.valid)
        {
            const Rgb d = PixelColor(depth_visible, static_cast<uint32_t>(tl_x), static_cast<uint32_t>(tl_y));
            ok = Check(d.r > d.g * 1.3f, "depth-reconstructed surface should occlude front occluder") && ok;
        }
        depth.SetEnabled(false);
        planar.SetEnabled(true);
        Readback planar_hidden;
        ok = RenderAndRead(world, camera, target, planar_hidden) && ok;
        if (planar_hidden.valid)
        {
            const Rgb p = PixelColor(planar_hidden, static_cast<uint32_t>(tl_x), static_cast<uint32_t>(tl_y));
            ok = Check(p.g > p.r * 1.3f, "planar proxy should be hidden behind front occluder") && ok;
        }

        // Scenario B: occluder at y=-0.5 behind plane (distance 8.5). Depth byte 255
        // reconstructs farther (~9.56) -> hidden; planar proxy at y=0 -> visible.
        planar.SetEnabled(false);
        depth.SetEnabled(true);
        ok = Check(occluder.SetInstanceTransform(0u, occluder_back)
                && occluder.UpdateForCamera(billboard_camera)
                && depth.UpdateForCamera(billboard_camera), "scenario B update failed") && ok;
        Readback depth_hidden;
        ok = RenderAndRead(world, camera, target, depth_hidden) && ok;
        if (depth_hidden.valid)
        {
            const Rgb d = PixelColor(depth_hidden, static_cast<uint32_t>(br_x), static_cast<uint32_t>(br_y));
            ok = Check(d.g > d.r * 1.3f, "far depth-reconstructed surface should be hidden behind occluder") && ok;
        }
        depth.SetEnabled(false);
        planar.SetEnabled(true);
        Readback planar_visible;
        ok = RenderAndRead(world, camera, target, planar_visible) && ok;
        if (planar_visible.valid)
        {
            const Rgb p = PixelColor(planar_visible, static_cast<uint32_t>(br_x), static_cast<uint32_t>(br_y));
            ok = Check(p.r > p.g * 1.3f, "planar proxy in front of back occluder should be visible") && ok;
        }
        occluder.SetEnabled(false);
        planar.SetEnabled(false);
        depth.SetEnabled(false);
        return ok;
    }

    bool TestAlphaCutoffAndSubsurface(GraphicsContext *graphics, ECSContext *world, IRenderTarget *target,
                                      InstanceRenderPipeline *pipeline, CameraComponent *camera, LightSystem *light)
    {
        bool ok = true;
        TextureManager *tm = graphics->GetTextureManager();
        // base_alpha=102 (~0.40): kept with cutoff=0.25, discarded with cutoff=0.75.
        SharedPtr<ImpostorSnapshot> pass_snap =
            MakeSyntheticPbrSnapshot(tm, "PbrCutoffPass", false, 200u, 220u, 180u, 0u, 102u, 255u, 0.25f);
        SharedPtr<ImpostorSnapshot> cull_snap =
            MakeSyntheticPbrSnapshot(tm, "PbrCutoffCull", false, 200u, 220u, 180u, 0u, 102u, 255u, 0.75f);
        // Subsurface foliage test: material_alpha=0 -> subsurface=1.0, backlit by main light.
        SharedPtr<ImpostorSnapshot> subsurf_snap =
            MakeSyntheticPbrSnapshot(tm, "PbrSubsurf", false, 80u, 220u, 80u, 0u, 255u, 0u, 0.5f);
        SharedPtr<ImpostorSnapshot> opaque_leaf_snap =
            MakeSyntheticPbrSnapshot(tm, "PbrOpaqueLeaf", false, 80u, 220u, 80u, 0u, 255u, 255u, 0.5f);
        ok = Check(pass_snap && cull_snap && subsurf_snap && opaque_leaf_snap, "cutoff/subsurface snapshots") && ok;
        if (!ok)
            return false;

        const glm::vec3 cam_pos(0.0f, 8.0f, 0.0f);
        const glm::vec3 cam_target(0.0f, 0.0f, 0.0f);
        const glm::vec3 cam_up(0.0f, 0.0f, 1.0f);
        const glm::mat4 proj = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);
        const glm::mat4 view = math::LookAtMatrix(
            math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
            math::Vector3f(0.0f), math::Vector3f(cam_up.x, cam_up.y, cam_up.z));
        ConfigureCamera(camera, target, cam_pos, cam_target, cam_up, glm::vec3(0.0f, -1.0f, 0.0f), proj);
        const glm::mat4 vp = proj * view;

        ImpostorBillboardCamera bb{};
        bb.position = cam_pos;
        bb.forward = glm::vec3(0.0f, -1.0f, 0.0f);
        const glm::mat4 model(1.0f);

        int px = 0, py = 0;
        ok = Check(ProjectUVToPixel(vp, pass_snap->layout.views[1], pass_snap->framings[1], model, 0.5f, 0.5f, px, py),
                   "center pixel projection") && ok;

        if (EnvironmentManager *env = graphics->GetEnvironmentManager())
            env->SetAmbientProvider(::hgl::render::kEnvProfileDefault, "ambient_light_none");
        SetMainLight(light, glm::vec3(0.0f, 1.0f, 0.0f), 2.5f, 1.0f, 1.0f, 1.0f);
        {
            ImpostorBillboardBatch pass_batch(graphics, pipeline, pass_snap, "CutoffPassBatch", 1u);
            ok = Check(pass_batch.IsValid() && pass_batch.AddInstance(model) == 0u
                    && pass_batch.UpdateForCamera(bb), "cutoff pass batch") && ok;
            Readback rb;
            ok = RenderAndRead(world, camera, target, rb) && ok;
            if (rb.valid)
            {
                const Rgb c = PixelColor(rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py));
                ok = Check(c.r > 0.1f || c.g > 0.1f, "alpha=0.40 kept when alpha_cutoff=0.25") && ok;
            }
        }
        {
            ImpostorBillboardBatch cull_batch(graphics, pipeline, cull_snap, "CutoffCullBatch", 1u);
            ok = Check(cull_batch.IsValid() && cull_batch.AddInstance(model) == 0u
                    && cull_batch.UpdateForCamera(bb), "cutoff cull batch") && ok;
            Readback rb;
            ok = RenderAndRead(world, camera, target, rb) && ok;
            if (rb.valid)
            {
                const Rgb c = PixelColor(rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py));
                ok = Check(c.r < 0.02f && c.g < 0.02f && c.b < 0.02f, "alpha=0.40 discarded when alpha_cutoff=0.75") && ok;
            }
        }

        // Backlight along -Y (light shining from behind model toward camera at +Y) with zero ambient.
        SetMainLight(light, glm::vec3(0.0f, -1.0f, 0.0f), 3.0f, 1.0f, 1.0f, 1.0f);
        float opaque_g = 0.0f;
        float subsurf_g = 0.0f;
        {
            ImpostorBillboardBatch leaf_opaque(graphics, pipeline, opaque_leaf_snap, "LeafOpaqueBatch", 1u);
            ok = Check(leaf_opaque.IsValid() && leaf_opaque.AddInstance(model) == 0u
                    && leaf_opaque.UpdateForCamera(bb), "opaque leaf batch") && ok;
            Readback rb;
            ok = RenderAndRead(world, camera, target, rb) && ok;
            if (rb.valid)
                opaque_g = PixelColor(rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py)).g;
        }
        {
            ImpostorBillboardBatch leaf_sub(graphics, pipeline, subsurf_snap, "LeafSubsurfBatch", 1u);
            ok = Check(leaf_sub.IsValid() && leaf_sub.AddInstance(model) == 0u
                    && leaf_sub.UpdateForCamera(bb), "subsurf leaf batch") && ok;
            Readback rb;
            ok = RenderAndRead(world, camera, target, rb) && ok;
            if (rb.valid)
                subsurf_g = PixelColor(rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py)).g;
        }
        ok = Check(subsurf_g > opaque_g + 0.05f, "subsurface transmits backlight through impostor foliage") && ok;
        return ok;
    }

    bool TestBlendedViews(GraphicsContext *graphics, ECSContext *world, IRenderTarget *target,
                          InstanceRenderPipeline *pipeline, CameraComponent *camera, LightSystem *light)
    {
        bool ok = true;
        TextureManager *tm = graphics ? graphics->GetTextureManager() : nullptr;
        ok = Check(tm != nullptr && light != nullptr, "texture manager or light system missing") && ok;
        if (!ok)
            return false;

        // Layer 0 red (+X normal), layer 1 green/blue split by UV half (+Y normal),
        // so same-UV sampling and primary-only normals produce distinguishable pixels.
        const uint8_t layer_rgb[12] = {
            240u, 30u, 30u,
            30u, 240u, 30u,
            30u, 30u, 240u,
            200u, 200u, 30u,
        };
        SharedPtr<ImpostorSnapshot> snapshot = MakeSyntheticPbrSnapshot(
            tm, "PbrBlend", true, 240u, 30u, 30u, 0u, 255u, 255u, 0.25f,
            layer_rgb, true);
        ok = Check(snapshot && snapshot->IsValid(), "blend snapshot creation failed") && ok;
        if (!ok)
            return false;

        const glm::mat4 model = glm::scale(glm::mat4(1.0f), glm::vec3(1.5f));
        const glm::vec3 cam_pos(6.0f, 6.0f, 0.0f);
        const glm::vec3 cam_fwd = glm::normalize(glm::vec3(-1.0f, -1.0f, 0.0f));
        const glm::vec3 cam_up(0.0f, 0.0f, 1.0f);
        const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 50.0f);
        const glm::mat4 view = math::LookAtMatrix(
            math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
            math::Vector3f(0.0f), math::Vector3f(cam_up.x, cam_up.y, cam_up.z));
        const glm::mat4 vp = projection * view;
        ImpostorBillboardCamera billboard_camera;
        billboard_camera.position = cam_pos;
        billboard_camera.forward = cam_fwd;
        billboard_camera.orthographic = false;
        ConfigureCamera(camera, target, cam_pos, glm::vec3(0.0f), cam_up, cam_fwd, projection);
        SetMainLight(light, glm::vec3(0.0f, 1.0f, 0.0f), 2.0f, 1.0f, 1.0f, 1.0f);
        if (auto *env = graphics->GetEnvironmentManager())
            env->SetAmbientProvider(::hgl::render::kEnvProfileDefault, "ambient_light_none");

        ImpostorBillboardBatch batch(graphics, pipeline, snapshot, "PbrBlendBatch", 1u);
        ok = Check(batch.IsValid() && batch.AddInstance(model) == 0u
                && batch.UpdateForCamera(billboard_camera), "blend batch init/update failed") && ok;
        if (!ok)
            return false;
        const ImpostorBillboardBatch::InstanceState *state = batch.GetInstanceState(0u);
        ok = Check(state && state->quad.draw_billboard && !state->fallback_to_model
                && state->quad.blend_count >= 2u
                && state->quad.blend_layers[0] == 0u && state->quad.blend_layers[1] == 1u
                && Nearf(state->quad.blend_weights[0], 0.5f, 0.02f)
                && Nearf(state->quad.blend_weights[1], 0.5f, 0.02f),
                   "bisector direction selects equal blend of +X and +Y views") && ok;

        Readback rb;
        ok = RenderAndRead(world, camera, target, rb) && ok;
        if (!rb.valid)
            return false;
        int px = 0, py = 0;
        const ImpostorCaptureView &view0 = snapshot->layout.views[0];
        const ImpostorViewFraming &framing0 = snapshot->framings[0];
        ok = Check(ProjectUVToPixel(vp, view0, framing0, model, 0.75f, 0.25f, px, py),
                   "blend sample projection failed") && ok;
        const Rgb blended = PixelColor(rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py));
        const float blended_depth = PixelDepth(rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py));
        // Reprojection sends neighbour layer 1 from primary-right to its left (blue)
        // texels. Same-UV blending would sample green instead. Blending the local
        // normals (+X/+Y) also makes light from +Y illuminate the pixel.
        ok = Check(blended.b > blended.g + 0.06f && blended.b > 0.10f
                && blended.luma() > 0.08f,
                   "PBR blend reprojects neighbour UV and blends normals") && ok;
        ok = Check(std::isfinite(blended_depth) && blended_depth >= 0.0f && blended_depth <= 1.0f,
                   "blended reconstructed depth finite and in ZO range") && ok;
        if (!ok)
            GLogError("[ImpostorPbrForwardGPU] blend pixel=(%.3f,%.3f,%.3f) depth=%.4f",
                      blended.r, blended.g, blended.b, blended_depth);
        batch.SetEnabled(false);

        // Unlit FixedColor receives per-view metadata through the shared batch
        // binding and blends the second ready layer instead of only primary.
        SharedPtr<ImpostorSnapshot> fixed = MakeSolidFixedSnapshot(
            tm, "FixedBlend", 230u, 30u, 30u, true);
        ok = Check(fixed && fixed->IsValid(), "fixed blend snapshot creation failed") && ok;
        if (!ok)
            return false;
        {
            ImpostorBillboardBatch fixed_batch(graphics, pipeline, fixed, "FixedBlendBatch", 1u);
            ok = Check(fixed_batch.IsValid() && fixed_batch.AddInstance(model) == 0u
                    && fixed_batch.UpdateForCamera(billboard_camera),
                       "fixed blend batch init/update failed") && ok;
            Readback fixed_rb;
            ok = RenderAndRead(world, camera, target, fixed_rb) && ok;
            if (!fixed_rb.valid)
                return false;
            const Rgb fixed_px = PixelColor(fixed_rb, static_cast<uint32_t>(px), static_cast<uint32_t>(py));
            ok = Check(fixed_px.r > 0.20f && fixed_px.g > 0.20f && fixed_px.b < 0.20f,
                       "unlit blend samples both ready neighbour layers") && ok;
            if (!ok)
                GLogError("[ImpostorPbrForwardGPU] fixed blend pixel=(%.3f,%.3f,%.3f)",
                          fixed_px.r, fixed_px.g, fixed_px.b);
        }

        // PBR without depth has no per-pixel surface to reproject neighbours
        // through; it must render the primary view only instead of a planar
        // misaligned blend.
        SharedPtr<ImpostorSnapshot> planar_blend = MakeSyntheticPbrSnapshot(
            tm, "PbrBlendPlanar", false, 240u, 30u, 30u, 0u, 255u, 255u, 0.25f,
            layer_rgb, true);
        ok = Check(planar_blend && planar_blend->IsValid(), "planar blend snapshot creation failed") && ok;
        if (!ok)
            return false;
        SetMainLight(light, glm::vec3(1.0f, 0.0f, 0.0f), 2.0f, 1.0f, 1.0f, 1.0f);
        {
            ImpostorBillboardBatch planar_batch(graphics, pipeline, planar_blend,
                                               "PbrBlendPlanarBatch", 1u);
            ok = Check(planar_batch.IsValid() && planar_batch.AddInstance(model) == 0u
                    && planar_batch.UpdateForCamera(billboard_camera),
                       "planar blend batch init/update failed") && ok;
            Readback planar_rb;
            ok = RenderAndRead(world, camera, target, planar_rb) && ok;
            if (planar_rb.valid)
            {
                const Rgb planar_px = PixelColor(planar_rb, static_cast<uint32_t>(px),
                                                 static_cast<uint32_t>(py));
                ok = Check(planar_px.r > planar_px.g + 0.08f
                        && planar_px.r > planar_px.b + 0.08f,
                           "PBR without depth falls back to primary view only") && ok;
                if (!ok)
                    GLogError("[ImpostorPbrForwardGPU] planar blend pixel=(%.3f,%.3f,%.3f)",
                              planar_px.r, planar_px.g, planar_px.b);
            }
            else
                ok = false;
        }
        return ok;
    }

    bool TestCrossfadeDither(AppFramework &app, GraphicsContext *graphics, ECSContext *world,
                             IRenderTarget *target, InstanceRenderPipeline *pipeline,
                             CameraComponent *camera, LightSystem *light)
    {
        bool ok = true;
        TextureManager *tm = graphics ? graphics->GetTextureManager() : nullptr;
        auto *ssbo_registry = graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        SharedPtr<ImpostorSnapshot> snapshot = MakeSolidFixedSnapshot(tm, "CrossfadeFixed", 230u, 40u, 20u);
        ok = Check(snapshot && snapshot->IsValid(), "crossfade snapshot creation failed") && ok;
        const ::hgl::mtl::MaterialRecipe *loaded_recipe = graphics
            ? graphics->FindOrLoadMaterialRecipe("DualWorldShadows.Lit") : nullptr;
        Geometry *model_geo = CreateModelQuadMesh(app, graphics, "CrossfadeModelQuad");
        ok = Check(loaded_recipe != nullptr && model_geo != nullptr && ssbo_registry != nullptr,
                   "crossfade model fixture creation failed") && ok;
        if (!ok) return false;
        ::hgl::mtl::MaterialRecipe std_recipe = *loaded_recipe;
        scene::GlobalSSBODataAccessor pbr_accessor = ssbo_registry->GetAccessor<scene::ssbo::PBRSurfaceRow>();
        scene::ssbo::PBRSurfaceRow pbr{};
        pbr.base_color = Color4f(1.0f, 1.0f, 1.0f, 1.0f);
        pbr.roughness = 0.85f;
        pbr.fresnel = 0.04f;
        ok = Check(pbr_accessor && pbr_accessor.Write(pbr), "crossfade model material row") && ok;

        Entity *model_entity = world->CreateEntity<Entity>("CrossfadeRealModel");
        PrimitiveAsset model_asset(model_geo, &std_recipe, ::hgl::render::PrimitiveType::Triangles);
        ecs::GeometryData *geometry_data = model_entity ? world->GetOrCreateGeometryData(model_entity) : nullptr;
        ecs::MaterialData *material_data = model_entity ? world->RenderData().GetOrCreateMaterialData(model_entity) : nullptr;
        ok = Check(model_asset.IsValid() && geometry_data && material_data,
                   "crossfade real model entity setup") && ok;
        if (!ok || !model_entity) return false;
        geometry_data->SetPrimitiveAsset(&model_asset);
        MaterialData::MaterialDataAuthoringResource row_resource{};
        row_resource = pbr_accessor.GetGlobalSSBOBinding();
        ok = Check(material_data->SetDataResource(row_resource), "crossfade model material binding") && ok;
        ok = Check(IsValidTransformID(world->Spatial().CreateTransform(model_entity->GetEntityID(), Mobility::Static)),
                   "crossfade model transform") && ok;
        if (auto *env = graphics->GetEnvironmentManager())
            env->SetAmbientProvider(::hgl::render::kEnvProfileDefault, "ambient_light_none");
        SetMainLight(light, glm::vec3(1.0f, 0.0f, 0.0f), 1.4f, 1.0f, 1.0f, 1.0f);

        const glm::mat4 model = glm::scale(glm::mat4(1.0f), glm::vec3(2.0f));
        const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 120.0f);
        const ImpostorCaptureView &view0 = snapshot->layout.views[0];
        ImpostorBillboardBatch batch(graphics, pipeline, snapshot, "CrossfadeBatch", 1u);
        ok = Check(batch.IsValid() && batch.AddInstance(model) == 0u, "crossfade batch setup failed") && ok;
        if (!ok) return false;

        ImpostorLodConfig config;
        config.enter_screen_ratio = 0.05f;
        config.exit_screen_ratio = 0.40f;
        config.enable_dither_crossfade = true;
        ImpostorLodController controller(world, &batch, 0u, model_entity->GetEntityID(), config);
        ok = Check(controller.IsValid(), "crossfade controller valid") && ok;
        if (!ok) return false;

        auto apply_distance = [&](const float distance, ImpostorBillboardCamera &out_billboard) -> bool
        {
            const glm::vec3 cam_pos = view0.direction * distance;
            const glm::vec3 cam_fwd = -view0.direction;
            out_billboard = ImpostorBillboardCamera{};
            out_billboard.position = cam_pos;
            out_billboard.forward = cam_fwd;
            ConfigureCamera(camera, target, cam_pos, glm::vec3(0.0f), view0.up, cam_fwd, projection);
            const glm::mat4 vp = projection * math::LookAtMatrix(
                math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
                math::Vector3f(0.0f), math::Vector3f(view0.up.x, view0.up.y, view0.up.z));
            return controller.Update(out_billboard, vp, kSize, kSize);
        };
        auto classify_region = [&](const Readback &rb, uint32_t &out_imp, uint32_t &out_model, uint32_t &out_empty) -> bool
        {
            out_imp = out_model = out_empty = 0u;
            if (!rb.valid) return false;
            for (uint32_t y = 124u; y < 132u; ++y)
                for (uint32_t x = 124u; x < 132u; ++x)
                {
                    const Rgb c = PixelColor(rb, x, y);
                    if (c.r > 0.08f && c.r > c.g * 2.0f && c.r > c.b * 2.0f) ++out_imp;
                    else if (c.r > 0.02f || c.g > 0.02f || c.b > 0.02f) ++out_model;
                    else ++out_empty;
                }
            return true;
        };

        ImpostorBillboardCamera billboard;
        ok = apply_distance(4.0f, billboard) && ok;
        Readback baseline_rb;
        ok = RenderAndRead(world, camera, target, baseline_rb) && ok;
        uint32_t base_imp = 0u, base_model = 0u, base_empty = 0u;
        ok = Check(baseline_rb.valid && classify_region(baseline_rb, base_imp, base_model, base_empty)
                && base_model > 54u && base_imp == 0u,
                   "real model baseline renders lit interior without impostor") && ok;
        if (!ok) { GLogError("[ImpostorPbrForwardGPU] model baseline imp=%u model=%u empty=%u", base_imp, base_model, base_empty); return false; }

        const float low_distance = 16.5f, high_distance = 32.0f;
        ok = Check(apply_distance(low_distance, billboard), "low crossfade distance updates controller") && ok;
        const float low_weight = controller.GetDecision().crossfade_alpha;
        ok = Check(controller.GetDecision().in_hysteresis_band
                && low_weight > 0.0f && low_weight < 1.0f, "low distance enters crossfade band") && ok;
        ok = Check(apply_distance(high_distance, billboard), "high crossfade distance updates controller") && ok;
        const float high_weight = controller.GetDecision().crossfade_alpha;
        ok = Check(controller.GetDecision().in_hysteresis_band
                && high_weight > low_weight && high_weight < 1.0f,
                "high distance exposes larger crossfade weight") && ok;
        if (!ok) return false;

        auto classify_full = [&](const Readback &rb, ValueArray<uint8_t> &mask,
                                 uint32_t &out_imp, uint32_t &out_model) -> bool
        {
            out_imp = out_model = 0u;
            mask.Clear();
            mask.Resize(static_cast<int>(kSize * kSize));
            if (!rb.valid || mask.GetCount() != static_cast<int>(kSize * kSize))
                return false;
            for (uint32_t y = 0u; y < kSize; ++y)
                for (uint32_t x = 0u; x < kSize; ++x)
                {
                    const Rgb c = PixelColor(rb, x, y);
                    uint8_t category = 0u;
                    if (c.r > 0.08f && c.r > c.g * 2.0f && c.r > c.b * 2.0f)
                    {
                        category = 1u;
                        ++out_imp;
                    }
                    else if (c.r > 0.02f || c.g > 0.02f || c.b > 0.02f)
                    {
                        category = 2u;
                        ++out_model;
                    }
                    mask[y * kSize + x] = category;
                }
            return true;
        };
        const EntityID model_id = model_entity->GetEntityID();
        const uint32_t model_custom_row = world->RenderData().EntityCustomDataRow(model_id);
        auto write_model_alpha = [&](const float alpha) -> bool
        {
            if (model_custom_row == 0u || !ssbo_registry)
                return false;
            const scene::ssbo::InstanceCustomData data(math::Vector4f(1.0f, 1.0f, 1.0f, alpha));
            return ssbo_registry->WriteRowRange(scene::GlobalSSBOType::InstanceCustomDataPool,
                                                model_custom_row, &data, 1u);
        };
        ok = Check(model_custom_row != 0u, "crossfade model custom data row available") && ok;

        struct StrictStats
        {
            uint32_t footprint = 0u, model_kept = 0u, impostor_kept = 0u, both_kept = 0u, holes = 0u;
            uint32_t combined_model = 0u, combined_imp = 0u, combined_empty = 0u;
            float model_fraction = 0.0f, impostor_fraction = 0.0f;
        };
        auto measure_strict = [&](const float distance, const float weight, StrictStats &out,
                                  const char *label) -> bool
        {
            bool local = apply_distance(distance, billboard);
            if (!local)
                return false;
            const uint32_t n = kSize * kSize;
            ValueArray<uint8_t> both_m, m_m, i_m, f_m;
            uint32_t bi = 0, bm = 0, mi = 0, mm = 0, ii = 0, im = 0, fi = 0, fm = 0;
            Readback rb;
            // Same-frame combined view.
            world->Spatial().SetEntityMainPassSuppressed(model_id, false);
            batch.SetEnabled(true);
            local = RenderAndRead(world, camera, target, rb) && classify_full(rb, both_m, bi, bm) && local;
            // Model alone at the same crossfade weight.
            batch.SetEnabled(false);
            local = RenderAndRead(world, camera, target, rb) && classify_full(rb, m_m, mi, mm) && local;
            // Impostor alone at the same crossfade weight (model main pass hidden).
            batch.SetEnabled(true);
            world->Spatial().SetEntityMainPassSuppressed(model_id, true);
            local = RenderAndRead(world, camera, target, rb) && classify_full(rb, i_m, ii, im) && local;
            // Full model geometric footprint (alpha 1 temporarily bypasses complementary dither).
            world->Spatial().SetEntityMainPassSuppressed(model_id, false);
            batch.SetEnabled(false);
            local = write_model_alpha(1.0f) && local;
            local = RenderAndRead(world, camera, target, rb) && classify_full(rb, f_m, fi, fm) && local;
            local = write_model_alpha(1.0f - weight) && local;
            if (!local || both_m.GetCount() != static_cast<int>(n) || m_m.GetCount() != static_cast<int>(n)
                    || i_m.GetCount() != static_cast<int>(n) || f_m.GetCount() != static_cast<int>(n))
                return false;
            out = StrictStats{};
            for (uint32_t k = 0u; k < n; ++k)
            {
                if (f_m[k] == 0u)
                    continue;
                ++out.footprint;
                const bool inM = m_m[k] == 2u;
                const bool inI = i_m[k] == 1u;
                if (inM) ++out.model_kept;
                if (inI) ++out.impostor_kept;
                if (inM && inI) ++out.both_kept;
                if (!inM && !inI) ++out.holes;
                if (both_m[k] == 2u) ++out.combined_model;
                else if (both_m[k] == 1u) ++out.combined_imp;
                else ++out.combined_empty;
            }
            out.model_fraction = static_cast<float>(out.model_kept) / static_cast<float>(out.footprint);
            out.impostor_fraction = static_cast<float>(out.impostor_kept) / static_cast<float>(out.footprint);
            GLogInfo("[ImpostorPbrForwardGPU] strict %s w=%.3f footprint=%u model=%u(%.3f) imp=%u(%.3f) holes=%u overlap=%u combined(model=%u imp=%u empty=%u)",
                     label, weight, out.footprint, out.model_kept, out.model_fraction,
                     out.impostor_kept, out.impostor_fraction, out.holes, out.both_kept,
                     out.combined_model, out.combined_imp, out.combined_empty);
            local = Check(out.footprint > 200u
                    && out.holes == 0u && out.both_kept == 0u
                    && out.combined_empty == 0u
                    && out.combined_model == out.model_kept
                    && out.combined_imp == out.impostor_kept,
                       "same-frame crossfade covers the model footprint with zero holes or double-draw") && local;
            local = Check(std::fabs(out.model_fraction - (1.0f - weight)) < 0.06f
                    && std::fabs(out.impostor_fraction - weight) < 0.06f,
                       "crossfade dither fractions follow complementary weights") && local;
            return local;
        };
        StrictStats low_stats, high_stats;
        ok = measure_strict(low_distance, low_weight, low_stats, "low") && ok;
        ok = measure_strict(high_distance, high_weight, high_stats, "high") && ok;
        ok = Check(low_stats.model_fraction > high_stats.model_fraction
                && low_stats.impostor_fraction < high_stats.impostor_fraction
                && low_stats.footprint > high_stats.footprint,
                   "higher crossfade weight shifts coverage from model to impostor") && ok;
        if (const GPUModelRefComponent *ref = model_entity->GetComponent<GPUModelRefComponent>())
            ok = Check(ref->crossfade_dither_active,
                       "controller marks the model material for complementary dither") && ok;
        controller.Reset();
        world->DestroyEntity(model_entity->GetEntityID());
        return ok;
    }

    bool TestBatchModelRendering(AppFramework &app, GraphicsContext *graphics, ECSContext *world,
                                 IRenderTarget *target, CameraComponent *camera, LightSystem *light)
    {
        bool ok = true;
        auto *ssbo_registry = graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        const ::hgl::mtl::MaterialRecipe *loaded_recipe = graphics
            ? graphics->FindOrLoadMaterialRecipe("DualWorldShadows.Lit") : nullptr;
        Geometry *model_geo = CreateModelQuadMesh(app, graphics, "BatchModelQuad");
        ok = Check(loaded_recipe && model_geo && ssbo_registry, "batch model fixture") && ok;
        if (!ok) return false;
        ::hgl::mtl::MaterialRecipe std_recipe = *loaded_recipe;
        scene::GlobalSSBODataAccessor pbr_accessor = ssbo_registry->GetAccessor<scene::ssbo::PBRSurfaceRow>();
        scene::ssbo::PBRSurfaceRow pbr{};
        pbr.base_color = Color4f(1.0f, 1.0f, 1.0f, 1.0f);
        pbr.roughness = 0.85f;
        pbr.fresnel = 0.04f;
        ok = Check(pbr_accessor && pbr_accessor.Write(pbr), "batch model material row") && ok;

        // Build the GPU template/binding through the existing single-primitive path.
        Entity *proto = world->CreateEntity<Entity>("BatchModelProto");
        PrimitiveAsset asset(model_geo, &std_recipe, ::hgl::render::PrimitiveType::Triangles);
        ecs::GeometryData *gd = proto ? world->GetOrCreateGeometryData(proto) : nullptr;
        ecs::MaterialData *md = proto ? world->RenderData().GetOrCreateMaterialData(proto) : nullptr;
        ok = Check(proto && asset.IsValid() && gd && md, "batch prototype entity") && ok;
        if (!ok) return false;
        gd->SetPrimitiveAsset(&asset);
        MaterialData::MaterialDataAuthoringResource rr{};
        rr = pbr_accessor.GetGlobalSSBOBinding();
        ok = Check(md->SetDataResource(rr), "batch prototype material") && ok;
        ok = Check(IsValidTransformID(world->Spatial().CreateTransform(proto->GetEntityID(), Mobility::Static)),
                   "batch prototype transform") && ok;
        if (auto *env = graphics->GetEnvironmentManager())
            env->SetAmbientProvider(::hgl::render::kEnvProfileDefault, "ambient_light_none");
        SetMainLight(light, glm::vec3(1.0f, 0.0f, 0.0f), 1.4f, 1.0f, 1.0f, 1.0f);

        const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.1f, 120.0f);
        const glm::vec3 cam_pos(20.0f, 0.0f, 0.0f);
        ConfigureCamera(camera, target, cam_pos, glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, 1.0f),
                        glm::vec3(-1.0f, 0.0f, 0.0f), projection);
        auto count_lit = [&](const Readback &rb) -> uint32_t
        {
            uint32_t n = 0u;
            if (!rb.valid) return n;
            for (uint32_t y = 0u; y < kSize; ++y)
                for (uint32_t x = 0u; x < kSize; ++x)
                {
                    const Rgb c = PixelColor(rb, x, y);
                    if (c.r > 0.02f || c.g > 0.02f || c.b > 0.02f)
                        ++n;
                }
            return n;
        };
        Readback single_rb;
        ok = RenderAndRead(world, camera, target, single_rb) && ok;
        const uint32_t single_pixels = count_lit(single_rb);
        GPUModelRefComponent *proto_ref = proto->GetComponent<GPUModelRefComponent>();
        ok = Check(proto_ref && proto_ref->GetTemplateID() != 0u && single_pixels > 64u,
                   "batch prototype builds template and renders") && ok;
        if (!ok || !proto_ref) return false;
        const uint32_t template_id = proto_ref->GetTemplateID();
        world->Spatial().SetEntityVisible(proto->GetEntityID(), false);

        Entity *batch_entity = world->CreateEntity<Entity>("BatchModelEntity");
        GPUInstancedModelBatchComponent *batch_comp = batch_entity
            ? batch_entity->AddComponent<GPUInstancedModelBatchComponent>() : nullptr;
        ok = Check(batch_comp != nullptr, "batch component mount") && ok;
        if (!ok || !batch_comp) return false;
        batch_comp->template_id = template_id;
        if (const MaterialRuntimeSlot *proto_slot =
                world->RenderData().GetMaterialRuntimeSlot(proto->GetEntityID()))
            batch_comp->material_runtime_row = proto_slot->row;
        batch_comp->AddMatrix(glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, -2.2f, 0.0f)));
        batch_comp->AddMatrix(glm::translate(glm::mat4(1.0f), glm::vec3(0.0f,  2.2f, 0.0f)));
        ok = Check(IsValidTransformID(world->Spatial().CreateTransform(batch_entity->GetEntityID(), Mobility::Static)),
                   "batch entity transform") && ok;

        Readback batch_rb;
        ok = RenderAndRead(world, camera, target, batch_rb) && ok;
        const uint32_t batch_pixels = count_lit(batch_rb);
        ok = Check(batch_pixels > single_pixels * 3u / 2u && batch_pixels < single_pixels * 5u / 2u,
                   "model batch renders both instances without per-instance ECS entities") && ok;
        if (!ok)
            GLogError("[ImpostorPbrForwardGPU] batch pixels single=%u batch=%u", single_pixels, batch_pixels);

        ModelBatchBuildSystem *batch_system = world->GetSystem<ModelBatchBuildSystem>().get();
        const EntityID empty_batch_id = batch_entity->GetEntityID();
        batch_comp->ClearMatrices();
        Readback empty_rb;
        ok = RenderAndRead(world, camera, target, empty_rb) && ok;
        const uint32_t empty_pixels = count_lit(empty_rb);
        ok = Check(empty_pixels == 0u && batch_system
                && batch_system->GetUploadState(empty_batch_id) == ModelBatchUploadState::Empty,
                   "empty model batch renders no root singleton and reports Empty") && ok;
        if (!ok)
            GLogError("[ImpostorPbrForwardGPU] empty batch pixels=%u", empty_pixels);
        batch_comp->AddMatrix(glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, -2.2f, 0.0f)));
        batch_comp->AddMatrix(glm::translate(glm::mat4(1.0f), glm::vec3(0.0f,  2.2f, 0.0f)));

        // Per-instance LOD hysteresis and screen-ratio classification without per-instance entities.
        TextureManager *tm = graphics->GetTextureManager();
        SharedPtr<ImpostorSnapshot> lod_snap = MakeSolidFixedSnapshot(tm, "BatchLodFixed", 230u, 40u, 20u);
        ok = Check(lod_snap && lod_snap->IsValid(), "batch LOD snapshot") && ok;
        if (ok && lod_snap)
        {
            batch_comp->impostor_snapshot = lod_snap;
            batch_comp->lod_enter_screen_ratio = 0.15f;
            batch_comp->lod_exit_screen_ratio = 0.30f;
            const EntityID be = batch_entity->GetEntityID();
            auto render_at = [&](const float distance, const uint32_t expect_imp, const uint32_t expect_model,
                                 const bool expect_red, const char *label)
            {
                ConfigureCamera(camera, target, glm::vec3(distance, 0.0f, 0.0f), glm::vec3(0.0f),
                                glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                Readback rb;
                bool local = RenderAndRead(world, camera, target, rb);
                local = Check(batch_system
                              && batch_system->GetImpostorInstanceCount(be) == expect_imp
                              && batch_system->GetModelInstanceCount(be) == expect_model
                              && batch_system->GetUploadState(be)
                                    == (expect_model == 0u ? ModelBatchUploadState::AllImpostor
                                                           : ModelBatchUploadState::StagedCpu),
                              label) && local;
                bool saw_red = false;
                if (rb.valid)
                    for (uint32_t y = 0u; y < kSize && !saw_red; ++y)
                        for (uint32_t x = 0u; x < kSize; ++x)
                        {
                            const Rgb c = PixelColor(rb, x, y);
                            if (c.r > 0.12f && c.r > c.b * 2.0f) { saw_red = true; break; }
                        }
                local = Check(saw_red == expect_red, label) && local;
                return local;
            };
            ok = render_at(35.0f, 2u, 0u, true, "batch far enters impostor") && ok;
            ok = render_at(12.0f, 2u, 0u, true, "batch middle holds impostor hysteresis") && ok;
            ok = render_at(4.0f, 0u, 2u, false, "batch near exits to real models") && ok;
            ok = render_at(12.0f, 0u, 2u, false, "batch middle holds model hysteresis") && ok;

            batch_comp->SetMatrixAt(0u, glm::translate(glm::mat4(1.0f), glm::vec3(4.0f, -1.5f, 0.0f)));
            batch_comp->SetMatrixAt(1u, glm::translate(glm::mat4(1.0f), glm::vec3(-14.0f, 1.5f, 0.0f)));
            ConfigureCamera(camera, target, glm::vec3(12.0f, 0.0f, 0.0f), glm::vec3(0.0f),
                            glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(-1.0f, 0.0f, 0.0f), projection);
            Readback mixed_rb;
            ok = RenderAndRead(world, camera, target, mixed_rb) && ok;
            uint32_t mixed_full_imp = 0u, mixed_full_model = 0u;
            if (mixed_rb.valid)
                for (uint32_t y = 0u; y < kSize; ++y)
                    for (uint32_t x = 0u; x < kSize; ++x)
                    {
                        const Rgb c = PixelColor(mixed_rb, x, y);
                        if (c.r > 0.08f && c.r > c.g * 2.0f && c.r > c.b * 2.0f) ++mixed_full_imp;
                        else if (c.r > 0.02f || c.g > 0.02f || c.b > 0.02f) ++mixed_full_model;
                    }
            ok = Check(batch_system->GetImpostorInstanceCount(be) == 1u
                    && batch_system->GetModelInstanceCount(be) == 1u
                    && batch_system->GetUploadState(be) == ModelBatchUploadState::StagedCpu
                    && mixed_full_imp > 20u && mixed_full_model > 64u,
                       "same batch shows near model and far Impostor simultaneously") && ok;
            GLogInfo("[ImpostorPbrForwardGPU] mixed batch model=%u impostor=%u", mixed_full_model, mixed_full_imp);

            const glm::mat4 spin = glm::rotate(glm::mat4(1.0f), 0.25f, glm::vec3(0.0f, 0.0f, 1.0f));
            batch_comp->SetMatrixAt(0u, glm::translate(glm::mat4(1.0f), glm::vec3(4.0f, -1.5f, 0.0f)) * spin);
            batch_comp->SetMatrixAt(1u, glm::translate(glm::mat4(1.0f), glm::vec3(-22.0f, 2.5f, 0.0f)) * spin);
            Readback rotated_rb;
            ok = RenderAndRead(world, camera, target, rotated_rb) && ok;
            uint32_t rotated_imp = 0u, rotated_model = 0u;
            if (rotated_rb.valid)
                for (uint32_t y = 0u; y < kSize; ++y)
                    for (uint32_t x = 0u; x < kSize; ++x)
                    {
                        const Rgb c = PixelColor(rotated_rb, x, y);
                        if (c.r > 0.08f && c.r > c.g * 2.0f && c.r > c.b * 2.0f) ++rotated_imp;
                        else if (c.r > 0.02f || c.g > 0.02f || c.b > 0.02f) ++rotated_model;
                    }
            GLogInfo("[ImpostorPbrForwardGPU] rotated batch model=%u impostor=%u full_model=%u full_imp=%u", batch_system->GetModelInstanceCount(be), batch_system->GetImpostorInstanceCount(be), rotated_model, rotated_imp);
            ok = Check(batch_system->GetImpostorInstanceCount(be) == 1u
                    && batch_system->GetModelInstanceCount(be) == 1u
                    && rotated_imp > 20u && rotated_model > 64u,
                       "uniformly rotated instances keep per-instance model/Impostor split") && ok;

            // Stable instance IDs: hysteresis follows identity across reorder,
            // replacement, movement and deletion; duplicate IDs degrade safely.
            const glm::mat4 id_mid = glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, 0.0f));
            auto set_camera_distance = [&](float distance)
            {
                ConfigureCamera(camera, target, glm::vec3(distance, 0.0f, 0.0f), glm::vec3(0.0f),
                                glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(-1.0f, 0.0f, 0.0f), projection);
            };
            auto render_idle = [&]() -> bool
            {
                Readback rb;
                return RenderAndRead(world, camera, target, rb);
            };
            batch_comp->ClearMatrices();
            batch_comp->AddMatrix(id_mid, 101u);
            batch_comp->AddMatrix(id_mid, 202u);
            set_camera_distance(12.0f);
            ok = render_idle() && ok;
            ok = Check(!batch_system->IsSlotImpostor(be, 0u) && !batch_system->IsSlotImpostor(be, 1u),
                       "stable id batch starts from real models") && ok;
            set_camera_distance(35.0f);
            ok = render_idle() && ok;
            ok = Check(batch_system->IsSlotImpostor(be, 0u) && batch_system->IsSlotImpostor(be, 1u),
                       "stable id batch enters impostor when far") && ok;
            set_camera_distance(12.0f);
            ok = render_idle() && ok;
            ok = Check(batch_system->IsSlotImpostor(be, 0u) && batch_system->IsSlotImpostor(be, 1u),
                       "stable ids hold impostor hysteresis in middle band") && ok;

            // Same matrix in slot 1, different ID: the new instance must start from Model.
            batch_comp->SetInstanceId(1u, 303u);
            ok = render_idle() && ok;
            ok = Check(batch_system->IsSlotImpostor(be, 0u) && !batch_system->IsSlotImpostor(be, 1u),
                       "replaced stable id starts from model while sibling keeps state") && ok;

            // Reorder slots while preserving IDs: states follow IDs, not indices.
            batch_comp->SetInstanceId(0u, 303u);
            batch_comp->SetInstanceId(1u, 101u);
            ok = render_idle() && ok;
            ok = Check(!batch_system->IsSlotImpostor(be, 0u) && batch_system->IsSlotImpostor(be, 1u),
                       "stable id hysteresis follows reordered slots") && ok;

            // Pure transform update with the same ID keeps hysteresis.
            batch_comp->SetMatrixAt(1u, glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 1.0f, 0.0f)));
            ok = render_idle() && ok;
            ok = Check(batch_system->IsSlotImpostor(be, 1u),
                       "moving instance with stable id keeps impostor hysteresis") && ok;

            // Add a third instance, reorder so the impostor is first, then delete the middle one.
            batch_comp->AddMatrix(id_mid, 404u);
            batch_comp->SetInstanceId(0u, 101u);
            batch_comp->SetInstanceId(1u, 303u);
            ok = render_idle() && ok;
            ok = Check(batch_system->IsSlotImpostor(be, 0u) && !batch_system->IsSlotImpostor(be, 1u)
                    && !batch_system->IsSlotImpostor(be, 2u),
                       "third stable id starts from model without disturbing siblings") && ok;
            batch_comp->RemoveMatrixAt(1u);
            ok = render_idle() && ok;
            ok = Check(batch_comp->GetInstanceCount() == 2u
                    && batch_system->IsSlotImpostor(be, 0u) && !batch_system->IsSlotImpostor(be, 1u),
                       "deleting a middle instance keeps surviving stable id states") && ok;

            // Duplicate IDs degrade to count-positional hysteresis (reset on count change).
            batch_comp->ClearMatrices();
            batch_comp->AddMatrix(id_mid, 505u);
            batch_comp->AddMatrix(id_mid, 505u);
            ok = render_idle() && ok;
            ok = Check(!batch_system->IsSlotImpostor(be, 0u) && !batch_system->IsSlotImpostor(be, 1u),
                       "duplicate stable ids start from real models") && ok;
            set_camera_distance(35.0f);
            ok = render_idle() && ok;
            set_camera_distance(12.0f);
            ok = render_idle() && ok;
            ok = Check(batch_system->IsSlotImpostor(be, 0u) && batch_system->IsSlotImpostor(be, 1u),
                       "duplicate stable ids fall back to slot hysteresis") && ok;

            const glm::mat4 non_uniform = glm::translate(glm::mat4(1.0f), glm::vec3(-14.0f, 0.0f, 0.0f))
                * glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 1.0f));
            auto count_model_pixels = [&](const Readback &rb) -> uint32_t
            {
                uint32_t lit = 0u;
                if (rb.valid)
                    for (uint32_t y = 0u; y < kSize; ++y)
                        for (uint32_t x = 0u; x < kSize; ++x)
                        {
                            const Rgb c = PixelColor(rb, x, y);
                            if ((c.r > 0.02f || c.g > 0.02f || c.b > 0.02f)
                             && !(c.r > 0.08f && c.r > c.g * 2.0f && c.r > c.b * 2.0f))
                                ++lit;
                        }
                return lit;
            };
            batch_comp->SetMatrixAt(0u, non_uniform);
            batch_comp->SetMatrixAt(1u, non_uniform);
            Readback fallback_rb;
            ok = RenderAndRead(world, camera, target, fallback_rb) && ok;
            ok = Check(batch_system->GetImpostorInstanceCount(be) == 0u
                    && batch_system->GetModelInstanceCount(be) == 2u
                    && batch_system->GetUploadState(be) == ModelBatchUploadState::StagedCpu
                    && count_model_pixels(fallback_rb) > 64u,
                       "unsupported non-uniform transforms draw real models") && ok;

            batch_comp->impostor_snapshot = nullptr;
            batch_comp->impostor_asset_uri = "missing://batch/impostor";
            Readback missing_rb;
            ok = RenderAndRead(world, camera, target, missing_rb) && ok;
            ok = Check(batch_system->GetModelInstanceCount(be) == 2u
                    && batch_system->GetFallbackInstanceCount(be) == 2u
                    && batch_system->GetUploadState(be) == ModelBatchUploadState::StagedCpu
                    && count_model_pixels(missing_rb) > 64u,
                       "unavailable Impostor asset keeps both real models visible") && ok;
            batch_comp->impostor_asset_uri.Clear();
            batch_comp->impostor_snapshot = lod_snap;

            // IX04: multi-camera independent hysteresis.
            {
                Entity *camera_b_entity = world->CreateEntity<Entity>("BatchSecondaryCamera");
                CameraComponent *camera_b = camera_b_entity ? world->GetOrCreateCamera(camera_b_entity) : nullptr;
                ok = Check(camera_b != nullptr, "secondary batch camera creation") && ok;
                batch_comp->ClearMatrices();
                batch_comp->AddMatrix(id_mid, 7001u);
                ConfigureCamera(camera, target, glm::vec3(12.0f, 0.0f, 0.0f), glm::vec3(0.0f),
                                glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                if (camera_b)
                {
                    ConfigureCamera(camera_b, target, glm::vec3(35.0f, 0.0f, 0.0f), glm::vec3(0.0f),
                                    glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                    camera_b->is_main_camera = false;
                    Readback cam_rb;
                    ok = RenderAndRead(world, camera, target, cam_rb) && ok;
                    ok = Check(!batch_system->IsSlotImpostor(be, 0u),
                               "camera A holds model inside hysteresis band") && ok;
                    ok = RenderAndRead(world, camera_b, target, cam_rb) && ok;
                    ok = Check(batch_system->IsSlotImpostor(be, 0u),
                               "camera B enters impostor independently of camera A") && ok;
                    ok = RenderAndRead(world, camera, target, cam_rb) && ok;
                    ok = Check(!batch_system->IsSlotImpostor(be, 0u),
                               "camera A keeps its own model hysteresis after camera B") && ok;
                    ok = RenderAndRead(world, camera_b, target, cam_rb) && ok;
                    ok = Check(batch_system->IsSlotImpostor(be, 0u),
                               "camera B keeps its own impostor hysteresis after camera A") && ok;
                }
                if (camera_b_entity)
                    world->DestroyEntity(camera_b_entity->GetEntityID());

                // A replacement camera at the same far position must not inherit the
                // destroyed camera's Impostor hysteresis through a reused address.
                Entity *camera_c_entity = world->CreateEntity<Entity>("BatchReplacementCamera");
                CameraComponent *camera_c = camera_c_entity ? world->GetOrCreateCamera(camera_c_entity) : nullptr;
                ok = Check(camera_c != nullptr, "replacement batch camera creation") && ok;
                if (camera_c)
                {
                    ConfigureCamera(camera_c, target, glm::vec3(12.0f, 0.0f, 0.0f), glm::vec3(0.0f),
                                    glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                    camera_c->is_main_camera = false;
                    Readback replacement_rb;
                    ok = RenderAndRead(world, camera_c, target, replacement_rb) && ok;
                    ok = Check(!batch_system->IsSlotImpostor(be, 0u),
                               "recreated camera starts from model instead of inheriting stale hysteresis") && ok;
                }
                if (camera_c_entity)
                    world->DestroyEntity(camera_c_entity->GetEntityID());
            }

            // IX04: non-centre anchor participates in both classification and placement.
            {
                batch_comp->ClearMatrices();
                batch_comp->AddMatrix(glm::translate(glm::mat4(1.0f), glm::vec3(4.0f, 0.0f, 0.0f)), 7101u);
                lod_snap->anchor = glm::vec3(4.0f, 0.0f, 0.0f);
                batch_comp->lod_enter_screen_ratio = 0.25f;
                batch_comp->lod_exit_screen_ratio = 0.35f;
                ConfigureCamera(camera, target, glm::vec3(12.0f, 0.0f, 0.0f), glm::vec3(0.0f),
                                glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                Readback anchor_rb;
                ok = RenderAndRead(world, camera, target, anchor_rb) && ok;
                uint32_t anchor_red = 0u;
                if (anchor_rb.valid)
                    for (uint32_t y = 0u; y < kSize; ++y)
                        for (uint32_t x = 0u; x < kSize; ++x)
                        {
                            const Rgb c = PixelColor(anchor_rb, x, y);
                            if (c.r > 0.08f && c.r > c.g * 2.0f && c.r > c.b * 2.0f) ++anchor_red;
                        }
                ok = Check(batch_system->IsSlotImpostor(be, 0u)
                        && batch_system->GetImpostorInstanceCount(be) == 1u && anchor_red > 20u,
                           "non-centre anchor is applied to batch classification and placement") && ok;
                lod_snap->anchor = glm::vec3(0.0f);
                batch_comp->lod_enter_screen_ratio = 0.15f;
                batch_comp->lod_exit_screen_ratio = 0.30f;
            }

            // IX04: over-capacity CPU batch fails safely before allocating billboards.
            {
                batch_comp->ClearMatrices();
                const uint32_t over = scene::kModelExpansionBatchMatrixCapacity + 1u;
                for (uint32_t i = 0u; i < over; ++i)
                    batch_comp->AddMatrix(glm::translate(glm::mat4(1.0f), glm::vec3(4.0f, 0.0f, 0.0f)),
                                          100000u + i);
                ConfigureCamera(camera, target, glm::vec3(12.0f, 0.0f, 0.0f), glm::vec3(0.0f),
                                glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(-1.0f, 0.0f, 0.0f), projection);
                Readback cap_rb;
                ok = RenderAndRead(world, camera, target, cap_rb) && ok;
                ok = Check(batch_system->GetUploadState(be) == ModelBatchUploadState::CapacityExceeded
                        && batch_system->GetModelInstanceCount(be) == 0u
                        && batch_system->GetImpostorInstanceCount(be) == 0u
                        && count_model_pixels(cap_rb) == 0u,
                           "over-capacity batch fails safely without drawing") && ok;
                batch_comp->ClearMatrices();
            }

            // Batch shadow sources: near real models and far light-direction Impostor
            // projections are mutually exclusive; crossfade keeps the real-model shadow.
            batch_comp->impostor_snapshot = lod_snap;
            batch_comp->enable_dither_crossfade = false;
            batch_comp->impostor_cast_shadow = true;
            MainLightShadowSystem *shadow_sys = world->GetSystem<MainLightShadowSystem>().get();
            world->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);
            scene::CascadedShadowConfig scfg;
            scfg.cascade_count = 1u;
            scfg.shadow_map_size = 256.0f;
            ok = Check(shadow_sys && shadow_sys->EnableMainLightShadow(scfg, 256u),
                       "batch shadow enable") && ok;
            IRenderTarget *cascade = shadow_sys ? shadow_sys->GetCascadeRenderTarget(0) : nullptr;
            ok = Check(cascade != nullptr, "batch shadow cascade target") && ok;
            SetMainLight(light, glm::vec3(-1.0f, 0.0f, 0.0f), 1.4f, 1.0f, 1.0f, 1.0f);
            auto count_depth_px = [&](uint32_t &out) -> bool
            {
                out = 0u;
                ValueArray<uint8_t> pixels;
                ::hgl::render::vulkan::TextureReadbackInfo info;
                if (!cascade || !ReadbackDepthTarget(cascade, pixels, &info) || !info.valid)
                    return false;
                for (uint32_t y = 0u; y < info.height; ++y)
                    for (uint32_t x = 0u; x < info.width; ++x)
                    {
                        const uint8_t *src = pixels.GetData() + size_t(y) * info.row_pitch
                                           + size_t(x) * info.pixel_size;
                        float depth = 0.0f;
                        std::memcpy(&depth, src, sizeof(float));
                        if (depth > 1.0e-5f)
                            ++out;
                    }
                return true;
            };
            auto shadow_frames = [&]()
            {
                for (uint32_t i = 0u; i < 4u; ++i)
                {
                    world->Tick(0.016f);
                    world->Render(0.016f, std::function<void(float)>());
                }
            };
            ConfigureCamera(camera, target, glm::vec3(12.0f, 0.0f, 0.0f), glm::vec3(0.0f),
                            glm::vec3(0.0f, 0.0f, 1.0f), glm::vec3(-1.0f, 0.0f, 0.0f), projection);
            batch_comp->ClearMatrices();
            batch_comp->AddMatrix(glm::translate(glm::mat4(1.0f), glm::vec3(4.0f, -1.5f, 0.0f)), 901u);
            batch_comp->AddMatrix(glm::translate(glm::mat4(1.0f), glm::vec3(-14.0f, 1.5f, 0.0f)), 902u);
            shadow_frames();
            uint32_t d_mixed = 0u;
            ok = Check(batch_system->GetModelInstanceCount(be) == 1u
                    && batch_system->GetImpostorInstanceCount(be) == 1u
                    && !batch_system->IsShadowImpostorSlot(be, 0u)
                    && batch_system->IsShadowImpostorSlot(be, 1u)
                    && count_depth_px(d_mixed) && d_mixed > 16u,
                       "mixed batch assigns near model and far light-direction impostor shadow sources") && ok;
            batch_comp->SetMatrixAt(0u, glm::translate(glm::mat4(1.0f), glm::vec3(4.0f, -1.5f, 0.0f)));
            batch_comp->SetMatrixAt(1u, glm::translate(glm::mat4(1.0f), glm::vec3(4.0f, 1.5f, 0.0f)));
            shadow_frames();
            uint32_t d_models = 0u;
            ok = Check(batch_system->GetImpostorInstanceCount(be) == 0u
                    && batch_system->GetShadowImpostorSlotCount(be) == 0u
                    && count_depth_px(d_models) && d_models > 16u,
                       "all-near batch casts real model shadows") && ok;
            batch_comp->SetMatrixAt(0u, glm::translate(glm::mat4(1.0f), glm::vec3(-14.0f, -1.5f, 0.0f)));
            batch_comp->SetMatrixAt(1u, glm::translate(glm::mat4(1.0f), glm::vec3(-14.0f, 1.5f, 0.0f)));
            shadow_frames();
            uint32_t d_impostors = 0u;
            ok = Check(batch_system->GetImpostorInstanceCount(be) == 2u
                    && batch_system->GetShadowImpostorSlotCount(be) == 2u
                    && count_depth_px(d_impostors) && d_impostors > 16u
                    && d_impostors != d_models,
                       "all-far batch projects light-direction impostor shadows instead of models") && ok;
            const uint64_t f1_advances_before = batch_system->GetLodHistoryAdvanceCount(be);
            world->Tick(0.016f);
            world->Render(0.016f, std::function<void(float)>());
            const uint64_t f1_advances_after = batch_system->GetLodHistoryAdvanceCount(be);
            ok = Check(f1_advances_after == f1_advances_before + 1u,
                       "CSM shadow-first and color reuse advance observer LOD history exactly once per frame") && ok;
            GLogInfo("[ImpostorPbrForwardGPU] batch shadow depth mixed=%u models=%u impostors=%u f1_adv=%llu->%llu",
                     d_mixed, d_models, d_impostors,
                     (unsigned long long)f1_advances_before, (unsigned long long)f1_advances_after);

            // Crossfade: impostor projection is disabled and the model alone shadows.
            batch_comp->ClearMatrices();
            batch_comp->enable_dither_crossfade = true;
            batch_comp->AddMatrix(glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, 0.0f)), 903u);
            shadow_frames();
            uint32_t d_crossfade = 0u;
            ok = Check(batch_system->GetShadowImpostorSlotCount(be) == 0u
                    && count_depth_px(d_crossfade) && d_crossfade > 16u,
                       "crossfade disables impostor shadow projection and keeps model shadow") && ok;
            batch_comp->enable_dither_crossfade = false;
            if (shadow_sys)
                shadow_sys->DisableMainLightShadow();
        }
        world->DestroyEntity(batch_entity->GetEntityID());
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorPbrForwardGPU"));
    AppFramework app(OS_TEXT("TestImpostorPbrForwardGPU"));
    if (!app.Init(128, 128))
    {
        const bool env_unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning("[ImpostorPbrForwardGPU] no graphics session/Vulkan device; %s",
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
    desc.name = "ImpostorPbrForwardProbe";
    desc.resource_prefix = "ImpostorPbrForwardProbe";
    desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "offscreen world creation failed") && ok;

    ECSContext *world = host ? host->GetWorld() : nullptr;
    IRenderTarget *target = host ? host->GetRenderTarget() : nullptr;
    if (ok && world && target)
    {
        EnsureCoreEcsSystems(world, target);
        Entity *camera_entity = world->CreateEntity<Entity>("ImpostorPbrCamera");
        CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        InstanceRenderPipeline *pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        LightSystem *light = world->GetSystem<LightSystem>().get();
        ok = Check(camera && pipeline && light, "camera, light or instance pipeline missing") && ok;
        if (ok)
        {
            ok = TestLightingAndDepth(graphics, world, target, pipeline, camera, light) && ok;
            ok = TestOcclusion(graphics, world, target, pipeline, camera, light) && ok;
            ok = TestAlphaCutoffAndSubsurface(graphics, world, target, pipeline, camera, light) && ok;
            ok = TestBlendedViews(graphics, world, target, pipeline, camera, light) && ok;
            ok = TestCrossfadeDither(app, graphics, world, target, pipeline, camera, light) && ok;
            ok = TestBatchModelRendering(app, graphics, world, target, camera, light) && ok;
        }
    }

    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "prepare close failed") && ok;
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError("[ImpostorPbrForwardGPU] DestroyDependents failed: %s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    ok = Check(app.Close().IsTerminalSuccess(), "close failed") && ok;
    if (ok)
        GLogInfo(u8"=== TestImpostorPbrForwardGPU passed ===");
    return ok ? 0 : 1;
}

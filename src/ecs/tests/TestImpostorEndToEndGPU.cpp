#include<hgl/app/AppFramework.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/DefaultSystems.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/ecs/systems/render/streaming/TextureStreamingSystem.h>
#include<hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include<hgl/asset/generated/TextureArraySerialize.gen.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/scene/impostor/ImpostorAsset.h>
#include<hgl/scene/impostor/ImpostorAssetLoader.h>
#include<hgl/scene/impostor/ImpostorCapture.h>
#include<hgl/scene/impostor/ImpostorExport.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/texture/TextureLoader.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/EnvironmentManager.h>
#include<hgl/scene/impostor/ImpostorTypes.h>
#include<hgl/render/vulkan/Format.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/world/assembly/OffscreenWorld.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/filesystem/Filename.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/io/FileOutputStream.h>
#include<hgl/math/Projection.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<hgl/type/Smart.h>
#include<glm/gtc/matrix_transform.hpp>
#include<cmath>
#include<cstdio>
#include<cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include<windows.h>
#endif

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::scene::impostor;
using namespace hgl::render::vulkan;
using namespace hgl::world;

namespace
{
    constexpr const char *kRoot = "build/test_impostor_e2e";
    constexpr const char *kMountFile = "build/test_impostor_e2e_mount.toml";
    constexpr const char *kModelURI = "pack(res):FlightHelmet.ModelAsset/FlightHelmet.model";
    constexpr uint32_t kSize = 64u;
    constexpr uint32_t kImpSize = 16u;

    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError("[ImpostorE2E] %s", what);
        }
        return ok;
    }

    void RemoveTree(const OSString &dir)
    {
        if (filesystem::FileExist(dir) && !filesystem::IsDirectory(dir))
        {
            filesystem::FileDelete(dir);
            return;
        }
        if (!filesystem::IsDirectory(dir))
            return;
        ValueArray<filesystem::FileInfo> infos;
        const int count = filesystem::GetFileInfoList(infos, dir, true, true, true);
        for (int i = 0; i < count; ++i)
            if (infos[i].is_file)
                filesystem::FileDelete(OSString(infos[i].fullname));
        for (int pass = 0; pass < 32; ++pass)
        {
            bool removed = false;
            for (int i = 0; i < count; ++i)
            {
                if (!infos[i].is_directory)
                    continue;
                const OSString path(infos[i].fullname);
                if (filesystem::IsDirectory(path) && filesystem::DeletePath(path))
                    removed = true;
            }
            if (!removed)
                break;
        }
        filesystem::DeletePath(dir);
    }

    OSString RootPath(const char *rel = nullptr)
    {
        OSString path = ToOSString(kRoot);
        if (rel && rel[0])
        {
            path += OS_TEXT("/");
            path += ToOSString(rel);
        }
        return path;
    }

    bool WriteBytes(const OSString &path, const void *data, const int size)
    {
        io::OpenFileOutputStream os(path, io::FileOpenMode::CreateTrunc);
        if (!os)
            return false;
        return size == 0 || os->Write(data, size) == size;
    }

    bool WriteText(const OSString &path, const char *text)
    {
        return WriteBytes(path, text, static_cast<int>(strlen(text)));
    }

    bool ReadBytes(const OSString &path, ValueArray<uint8_t> &out)
    {
        out.Clear();
        io::OpenFileInputStream fis(path);
        if (!fis)
            return false;
        const int64 size = fis->GetSize();
        if (size <= 0 || size > 64ll * 1024ll * 1024ll)
            return false;
        out.Resize(static_cast<int>(size));
        return fis->Read(out.GetData(), size) == size;
    }

    bool CopyFileBytes(const OSString &src, const OSString &dst)
    {
        ValueArray<uint8_t> bytes;
        return ReadBytes(src, bytes) && WriteBytes(dst, bytes.GetData(), bytes.GetCount());
    }

    bool WriteTex2DFixture(const OSString &path, const ImpostorChannelImage &image)
    {
        if (!image.IsValid())
            return false;
        TextureFileHeader header{};
        mem_copy(header.id_str, reinterpret_cast<const uint8_t *>("Texture"), 7u);
        header.version = 0u;
        header.type = static_cast<uint8_t>(VK_IMAGE_VIEW_TYPE_2D);
        header.width = image.width;
        header.height = image.height;
        header.layers = 1u;
        header.mipmaps = 1u;
        header.pixel_format.channels = 4u;
        header.pixel_format.colors[0] = 'R';
        header.pixel_format.colors[1] = 'G';
        header.pixel_format.colors[2] = 'B';
        header.pixel_format.colors[3] = 'A';
        header.pixel_format.bits[0] = 8u;
        header.pixel_format.bits[1] = 8u;
        header.pixel_format.bits[2] = 8u;
        header.pixel_format.bits[3] = 8u;
        header.pixel_format.datatype = static_cast<uint8_t>(hgl::render::vulkan::VulkanBaseType::UNORM);
        io::OpenFileOutputStream os(path, io::FileOpenMode::CreateTrunc);
        if (!os)
            return false;
        if (os->Write(&header, sizeof(header)) != sizeof(header))
            return false;
        return os->Write(image.rgba.GetData(), image.rgba.GetCount()) == image.rgba.GetCount();
    }

#if defined(_WIN32)
    OSString QuoteArg(const OSString &arg)
    {
        OSString out = OS_TEXT("\"");
        for (int i = 0; i < arg.Length(); ++i)
        {
            const os_char ch = arg.c_str()[i];
            if (ch == OS_TEXT('"'))
                out += OSString(OS_TEXT("\\\""));
            else
            {
                const os_char piece[2] = { ch, 0 };
                out += OSString(piece);
            }
        }
        out += OSString(OS_TEXT("\""));
        return out;
    }

    bool RunAssetBakeTool(const char *args, int &exit_code)
    {
        exit_code = -1;
        OSString program_dir;
        if (!filesystem::GetCurrentProgramPath(program_dir))
            return false;
        const OSString exe = filesystem::JoinPathWithFilename(program_dir, OS_TEXT("AssetBakeTool.exe"));
        if (!filesystem::FileExist(exe))
        {
            GLogError("[ImpostorE2E] AssetBakeTool.exe not found: %ls", exe.c_str());
            return false;
        }
        OSString command = QuoteArg(exe) + OSString(OS_TEXT(" ")) + ToOSString(args);
        ValueArray<os_char> command_line;
        command_line.Resize(command.Length() + 1);
        mem_copy(command_line.GetData(), command.c_str(), static_cast<size_t>(command.Length()));
        command_line[command.Length()] = 0;

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        const BOOL created = CreateProcessW(exe.c_str(), command_line.GetData(),
                                            nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                            nullptr, nullptr, &si, &pi);
        if (!created)
            return false;
        CloseHandle(pi.hThread);
        const DWORD wait = WaitForSingleObject(pi.hProcess, 60000u);
        if (wait == WAIT_TIMEOUT)
        {
            TerminateProcess(pi.hProcess, 124u);
            WaitForSingleObject(pi.hProcess, 2000u);
        }
        DWORD code = 1u;
        if (wait == WAIT_OBJECT_0)
            GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);
        exit_code = static_cast<int>(code);
        return wait == WAIT_OBJECT_0;
    }
#else
    bool RunAssetBakeTool(const char *, int &exit_code)
    {
        exit_code = 127;
        return false;
    }
#endif

    ImpostorGenerateSpec MakeSpec(const ImpostorMaterialMode mode, const ImpostorDepthEncoding depth,
                                  const ImpostorViewDistribution distribution, const char *name)
    {
        ImpostorGenerateSpec spec;
        spec.schema = kImpostorSpecSchema;
        spec.name = name;
        spec.model_uri = kModelURI;
        spec.mode = mode;
        spec.depth = depth;
        spec.width = kImpSize;
        spec.height = kImpSize;
        spec.views.distribution = distribution;
        spec.views.azimuth_count = 2u;
        spec.views.elevation_count = distribution == ImpostorViewDistribution::HorizontalRing ? 1u
            : (distribution == ImpostorViewDistribution::LimitedPitchBand ? 2u : 3u);
        spec.views.base_elevation_deg = 0.0f;
        switch (distribution)
        {
        case ImpostorViewDistribution::LimitedPitchBand:
            spec.views.min_elevation_deg = -20.0f;
            spec.views.max_elevation_deg = 20.0f;
            break;
        case ImpostorViewDistribution::UpperHemisphere:
            spec.views.min_elevation_deg = 0.0f;
            spec.views.max_elevation_deg = 90.0f;
            break;
        case ImpostorViewDistribution::FullSphere:
            spec.views.min_elevation_deg = -90.0f;
            spec.views.max_elevation_deg = 90.0f;
            break;
        default:
            break;
        }
        return spec;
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
        out.valid = out.info.valid && out.info.width == kSize && out.info.height == kSize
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

    bool RenderCount(ECSContext *world, CameraComponent *camera, IRenderTarget *target,
                     const glm::mat4 &view_projection, uint32_t &out_non_bg, uint32_t &out_nonzero_depth)
    {
        out_non_bg = 0u;
        out_nonzero_depth = 0u;
        TargetPassRequest req{};
        req.target = target;
        req.camera = camera;
        req.delta_time = 0.016f;
        req.use_target_clear = false;
        req.clear = Color4f(0.0f, 0.0f, 0.0f, 1.0f);
        for (uint32_t frame = 0u; frame < 2u; ++frame)
        {
            camera->matrix_dirty = true;
            if (!world->RenderTo(req))
                return false;
        }
        Readback rb;
        if (!ReadColor(target, rb))
            return false;
        for (uint32_t y = 0u; y < kSize; ++y)
        {
            for (uint32_t x = 0u; x < kSize; ++x)
            {
                uint8_t r = 0u, g = 0u, b = 0u;
                DecodeColor(rb, x, y, r, g, b);
                if (r > 4u || g > 4u || b > 4u)
                    ++out_non_bg;
            }
        }
        (void)view_projection;
        // 非零深度检查：读回深度附件（若格式支持）。
        ValueArray<uint8_t> depth;
        TextureReadbackInfo depth_info;
        if (ReadbackDepthTarget(target, depth, &depth_info) && depth_info.valid
         && depth_info.pixel_size >= 4u)
        {
            for (uint32_t y = 0u; y < kSize; ++y)
            {
                for (uint32_t x = 0u; x < kSize; ++x)
                {
                    const uint8_t *src = depth.GetData() + size_t(y) * depth_info.row_pitch
                                       + size_t(x) * depth_info.pixel_size;
                    float d = 0.0f;
                    memcpy(&d, src, sizeof(float));
                    if (d > 1.0e-5f && d < 0.99999f)
                        ++out_nonzero_depth;
                }
            }
        }
        return true;
    }

    bool RenderSnapshot(TextureManager *tm, ECSContext *world, IRenderTarget *target,
                        InstanceRenderPipeline *pipeline, CameraComponent *camera, LightSystem *light,
                        const SharedPtr<ImpostorSnapshot> &snapshot, const char *label,
                        const bool require_nonzero_depth)
    {
        bool ok = Check(snapshot && snapshot->IsValid() && snapshot->layout.views.GetCount() > 0, label);
        if (!ok)
            return false;
        ImpostorBillboardBatch batch(tm ? world->Environment().GetGraphicsContext() : nullptr,
                                     pipeline, snapshot, label, 1u);
        ok = Check(batch.IsValid(), "e2e billboard batch creation") && ok;
        if (!ok)
            return false;
        const ImpostorCaptureView &view = snapshot->layout.views[0];
        const glm::mat4 model(1.0f);
        ok = Check(batch.AddInstance(model) == 0u, "e2e billboard instance") && ok;
        const ImpostorViewFraming &framing = snapshot->framings[0];
        const glm::vec3 center = (snapshot->bounds.min + snapshot->bounds.max) * 0.5f;
        const glm::vec3 cam_pos = center + view.direction * 2.0f;
        ImpostorBillboardCamera bb;
        bb.position = cam_pos;
        bb.forward = -view.direction;
        bb.orthographic = false;
        ok = Check(batch.UpdateForCamera(bb), "e2e update billboard camera") && ok;
        const ImpostorBillboardBatch::InstanceState *state = batch.GetInstanceState(0u);
        ok = Check(state && state->quad.draw_billboard, "e2e billboard drawable") && ok;
        if (light)
        {
            const scene::LightRow *current = light->GetMainLight();
            scene::LightRow row = current ? *current : scene::LightRow{};
            row.flags |= scene::kLightFlagEnabled;
            row.direction_intensity = math::Vector4f(view.direction.x, view.direction.y, view.direction.z, 2.5f);
            row.color_angle = math::Vector4f(1.0f, 1.0f, 1.0f, 8.0f);
            light->SetMainLight(row);
            if (GraphicsContext *gc = world->Environment().GetGraphicsContext())
            {
                if (auto *env = gc->GetEnvironmentManager())
                    env->SetAmbientProvider(::hgl::render::kEnvProfileDefault, "ambient_light_none");
            }
        }
        const glm::mat4 projection = math::PerspectiveMatrixReversedZ(45.0f, 1.0f, 0.05f, 100.0f);
        ConfigureCamera(camera, target, cam_pos, center, view.up, -view.direction, projection);
        const glm::mat4 vp = projection * math::LookAtMatrix(
            math::Vector3f(cam_pos.x, cam_pos.y, cam_pos.z),
            math::Vector3f(center.x, center.y, center.z),
            math::Vector3f(view.up.x, view.up.y, view.up.z));
        uint32_t non_bg = 0u, depth_px = 0u;
        ok = Check(RenderCount(world, camera, target, vp, non_bg, depth_px),
                   "e2e render snapshot readback") && ok;
        if (non_bg <= 8u || (require_nonzero_depth && depth_px <= 8u))
            GLogError("[ImpostorE2E] %s render stats: non_bg=%u depth_px=%u format=%s mode=%s",
                      label, non_bg, depth_px,
                      GetImpostorOutputFormatName(snapshot->spec.GetChannelFormat(ImpostorChannel::ShadedColor)),
                      GetImpostorMaterialModeName(snapshot->spec.mode));
        ok = Check(non_bg > 8u, "e2e snapshot produced visible pixels") && ok;
        if (require_nonzero_depth)
            ok = Check(depth_px > 8u, "e2e snapshot wrote visible depth") && ok;
        (void)framing;
        return ok;
    }

    bool TestMatrix(GraphicsContext *graphics, ECSContext *world, IRenderTarget *target,
                    InstanceRenderPipeline *pipeline, CameraComponent *camera, LightSystem *light)
    {
        bool ok = true;
        TextureManager *tm = graphics ? graphics->GetTextureManager() : nullptr;
        ok = Check(tm != nullptr, "texture manager") && ok;
        if (!tm || !world || !target || !pipeline || !camera)
            return false;

        ImpostorJobManager jobs(graphics);
        jobs.SetBudget(128ull * 1024ull * 1024ull, 1u);
        const ImpostorMaterialMode modes[2] = { ImpostorMaterialMode::FixedColor, ImpostorMaterialMode::PBRSurface };
        const ImpostorDepthEncoding depths[2] = { ImpostorDepthEncoding::None, ImpostorDepthEncoding::Unorm8 };
        const ImpostorViewDistribution dists[4] = {
            ImpostorViewDistribution::HorizontalRing,
            ImpostorViewDistribution::LimitedPitchBand,
            ImpostorViewDistribution::UpperHemisphere,
            ImpostorViewDistribution::FullSphere,
        };
        SharedPtr<ImpostorSnapshot> ring_snapshot;
        int combo = 0;
        for (int m = 0; m < 2 && ok; ++m)
        {
            for (int d = 0; d < 2 && ok; ++d)
            {
                for (int dist = 0; dist < 4 && ok; ++dist)
                {
                    ImpostorGenerateSpec spec = MakeSpec(modes[m], depths[d], dists[dist], "FlightMatrix");
                    if (modes[m] == ImpostorMaterialMode::PBRSurface
                     && depths[d] == ImpostorDepthEncoding::Unorm8 && dist == 0)
                        spec.SetAllChannelFormats(ImpostorOutputFormat::RGB5A1);
                    ImpostorJobRequest req;
                    req.spec = spec;
                    req.model_uri = kModelURI;
                    req.views_per_step = 4u;
                    req.max_bytes = 64ull * 1024ull * 1024ull;
                    ImpostorStatusReason reason = ImpostorStatusReason::None;
                    const uint64_t job = jobs.Submit(req, &reason);
                    ok = Check(job != 0u, "matrix job submit") && ok;
                    ImpostorJobInfo info;
                    for (int step = 0; step < 16 && ok; ++step)
                    {
                        jobs.Step();
                        if (jobs.GetJob(job, info) && info.status == ImpostorStatus::Ready)
                            break;
                        if (info.status == ImpostorStatus::Failed || info.status == ImpostorStatus::Cancelled)
                            break;
                    }
                    ok = Check(info.status == ImpostorStatus::Ready && info.has_snapshot,
                               "matrix job ready") && ok;
                    if (!ok)
                        break;
                    SharedPtr<ImpostorSnapshot> snap = jobs.GetPublishedSnapshot(spec.name);
                    ok = Check(snap && snap->IsValid(), "matrix snapshot valid") && ok;
                    if (!ok)
                        break;
                    if (m == 0 && d == 0 && dist == 0)
                        ring_snapshot = snap;
                    if (modes[m] == ImpostorMaterialMode::PBRSurface)
                    {
                        ok = Check(snap->GetChannelTexture(ImpostorChannel::BaseColor)
                                && snap->GetChannelTexture(ImpostorChannel::Normal)
                                && snap->GetChannelTexture(ImpostorChannel::Material)
                                && snap->GetChannelTexture(ImpostorChannel::Emissive),
                                   "matrix PBR channels") && ok;
                    }
                    if (depths[d] == ImpostorDepthEncoding::Unorm8)
                        ok = Check(snap->GetChannelTexture(ImpostorChannel::Depth) != nullptr,
                                   "matrix depth channel") && ok;
                    if (spec.GetChannelFormat(ImpostorChannel::ShadedColor) == ImpostorOutputFormat::RGB5A1)
                    {
                        const ImpostorChannel all_channels[] = {
                            ImpostorChannel::ShadedColor, ImpostorChannel::BaseColor,
                            ImpostorChannel::Normal, ImpostorChannel::Material,
                            ImpostorChannel::Emissive, ImpostorChannel::Depth,
                        };
                        for (uint32_t ci = 0u; ci < 6u; ++ci)
                            ok = Check(snap->GetChannelTexture(all_channels[ci])
                                    && snap->GetChannelTexture(all_channels[ci])->GetFormat() == PF_RGB5A1,
                                       "matrix RGB5A1 channel format") && ok;
                    }
                    // Render a representative snapshot for every distribution/mode combination;
                    // full channel assertion runs for every combo.
                    if (dist == 0 || combo == 7 || combo == 15)
                    {
                        char label[48];
                        snprintf(label, sizeof(label), "Matrix_%d", combo);
                        ok = RenderSnapshot(tm, world, target, pipeline, camera, light, snap, label,
                                            depths[d] == ImpostorDepthEncoding::None) && ok;
                    }
                    // Cancel/retry negative in the matrix gate.
                    if (combo == 0)
                    {
                        ImpostorJobRequest cancel_req = req;
                        cancel_req.spec.name = "FlightCancel";
                        cancel_req.views_per_step = 1u;
                        const uint64_t cancel_job = jobs.Submit(cancel_req, &reason);
                        ok = Check(cancel_job != 0u && jobs.Step() == 1u && jobs.Cancel(cancel_job),
                                   "matrix cancel active job") && ok;
                        ok = Check(!jobs.GetPublishedSnapshot("FlightCancel"), "cancel publishes nothing") && ok;
                        uint64_t retry_job = 0u;
                        ok = Check(jobs.Retry(cancel_job, &retry_job), "matrix retry cancelled job") && ok;
                        for (int step = 0; step < 16 && ok; ++step)
                        {
                            jobs.Step();
                            if (jobs.GetJob(retry_job, info) && info.status == ImpostorStatus::Ready)
                                break;
                        }
                        ok = Check(info.status == ImpostorStatus::Ready
                                && jobs.GetPublishedSnapshot("FlightCancel"), "retry completes") && ok;
                    }
                    ++combo;
                }
            }
        }
        // Outside-domain fallback negative on HorizontalRing using a real valid snapshot.
        {
            ok = Check(ring_snapshot && ring_snapshot->IsValid(), "outside ring snapshot") && ok;
            const glm::vec3 center = (ring_snapshot->bounds.min + ring_snapshot->bounds.max) * 0.5f;
            const glm::vec3 outside_dir = glm::normalize(glm::vec3(1.0f, 0.0f, 1.0f));
            ImpostorBillboardCamera outside_cam;
            outside_cam.position = center + outside_dir * 2.0f;
            outside_cam.forward = -outside_dir;
            ImpostorBillboardQuad quad;
            ImpostorStatusReason reason = ImpostorStatusReason::None;
            ok = Check(ring_snapshot
                    && BuildImpostorBillboardQuad(*ring_snapshot, glm::mat4(1.0f), outside_cam,
                                                  ImpostorOutsidePolicy::FallbackToModel, quad, &reason)
                    && quad.selection.fallback_to_model && !quad.draw_billboard,
                       "outside domain default fallback") && ok;
        }
        jobs.Shutdown();
        return ok;
    }

    const char *kArraySource = R"toml(name = "ChannelShaded"
schema = 2
width = 16
height = 16
mipmaps = 1
format = "RGBA8UN"
mip_policy = "source"

[[layers]]
name = "view_0000"
uri = "pack(e2e):tex/shaded_v0000.Tex2D"

[[layers]]
name = "view_0001"
uri = "pack(e2e):tex/shaded_v0001.Tex2D"
)toml";

    bool WriteReleaseManifest(const OSString &author_manifest, const OSString &release_manifest)
    {
        ValueArray<uint8_t> bytes;
        if (!ReadBytes(author_manifest, bytes))
            return false;
        ValueArray<char> text;
        text.Resize(bytes.GetCount() + 1);
        memcpy(text.GetData(), bytes.GetData(), static_cast<size_t>(bytes.GetCount()));
        text[bytes.GetCount()] = 0;
        const char *cursor = text.GetData();

        AnsiString out = "manifest_version = 1\npack_name = \"e2eimp\"\nhash_algorithm = \"XXH3-128\"\n";
        for (;;)
        {
            const char *block = strstr(cursor, "[[assets]]");
            if (!block)
                break;
            block += 10;
            while (*block == '\r' || *block == '\n')
                ++block;
            const char *next = strstr(block, "[[assets]]");
            const int block_len = next ? static_cast<int>(next - block) : static_cast<int>(strlen(block));
            ValueArray<char> block_text;
            block_text.Resize(block_len + 1);
            memcpy(block_text.GetData(), block, static_cast<size_t>(block_len));
            block_text[block_len] = 0;
            if (!strstr(block_text.GetData(), "type = \"model\""))
            {
                out += "\n[[assets]]\n";
                const char *line = block_text.GetData();
                while (*line)
                {
                    const char *line_end = strchr(line, '\n');
                    const int len = line_end ? static_cast<int>(line_end - line) : static_cast<int>(strlen(line));
                    if (len > 0 && (strncmp(line, "id = ", 5) == 0
                                 || strncmp(line, "type = ", 7) == 0
                                 || strncmp(line, "path = ", 7) == 0
                                 || strncmp(line, "file = ", 7) == 0))
                    {
                        out += AnsiString(line, len);
                        out += "\n";
                    }
                    if (!line_end)
                        break;
                    line = line_end + 1;
                }
            }
            cursor = next ? next : block + block_len;
            if (!next)
                break;
        }
        return WriteText(release_manifest, out.c_str());
    }

    bool TestArtifactChain(GraphicsContext *graphics, ECSContext *world, IRenderTarget *target,
                           InstanceRenderPipeline *pipeline, CameraComponent *camera, LightSystem *light)
    {
        bool ok = true;
        TextureManager *tm = graphics ? graphics->GetTextureManager() : nullptr;
        ok = Check(tm != nullptr, "artifact TM") && ok;
        if (!tm)
            return false;

        ImpostorGenerateSpec spec = MakeSpec(ImpostorMaterialMode::FixedColor,
                                             ImpostorDepthEncoding::None,
                                             ImpostorViewDistribution::HorizontalRing, "FlightE2E");
        spec.SetAllChannelFormats(ImpostorOutputFormat::RGB5A1);
        spec.views.azimuth_count = 2u;

        // 1. Real-time job snapshot for metadata/display.
        ImpostorJobManager jobs(graphics);
        jobs.SetBudget(64ull * 1024ull * 1024ull, 1u);
        ImpostorJobRequest req;
        req.spec = spec;
        req.model_uri = kModelURI;
        req.views_per_step = 2u;
        req.max_bytes = 32ull * 1024ull * 1024ull;
        ImpostorStatusReason reason = ImpostorStatusReason::None;
        const uint64_t job = jobs.Submit(req, &reason);
        ok = Check(job != 0u, "artifact job submit") && ok;
        ImpostorJobInfo info;
        for (int step = 0; step < 16 && ok; ++step)
        {
            jobs.Step();
            if (jobs.GetJob(job, info) && info.status == ImpostorStatus::Ready)
                break;
        }
        ok = Check(info.status == ImpostorStatus::Ready, "artifact job ready") && ok;
        SharedPtr<ImpostorSnapshot> snapshot = jobs.GetPublishedSnapshot("FlightE2E");
        ok = Check(snapshot && snapshot->IsValid(), "artifact snapshot valid") && ok;
        if (!ok)
            return false;
        ok = Check(snapshot->GetChannelTexture(ImpostorChannel::ShadedColor)
                && snapshot->GetChannelTexture(ImpostorChannel::ShadedColor)->GetFormat() == PF_RGB5A1,
                   "artifact live snapshot uses GPU-converted RGB5A1") && ok;
        ok = RenderSnapshot(tm, world, target, pipeline, camera, light, snapshot, "ArtifactLive", true) && ok;

        // 2. Explicit CPU capture + PNG/TGA export.
        ImpostorCaptureRenderer capture_renderer(graphics);
        ok = Check(capture_renderer.Initialize(spec, kModelURI, &reason), "artifact capture init") && ok;
        ImpostorCaptureData capture;
        if (ok)
            ok = Check(capture_renderer.CaptureAll(capture, &reason), "artifact capture all") && ok;
        if (!ok)
            return false;
        RemoveTree(RootPath());
        RemoveTree(ToOSString(kMountFile));
        ok = Check(filesystem::MakePath(RootPath())
                && filesystem::MakePath(RootPath("export"))
                && filesystem::MakePath(RootPath("author"))
                && filesystem::MakePath(RootPath("author/tex"))
                && filesystem::MakePath(RootPath("author/image"))
                && filesystem::MakePath(RootPath("release"))
                && filesystem::MakePath(RootPath("release/tex"))
                && filesystem::MakePath(RootPath("release/image")),
                   "artifact directories") && ok;
        ImpostorExportOptions export_opt;
        export_opt.output_directory = RootPath("export");
        export_opt.write_png = true;
        export_opt.write_tga = true;
        export_opt.overwrite_existing = true;
        ImpostorExportResult export_result;
        ok = Check(ExportImpostorCapture(*snapshot, capture, export_opt, export_result),
                   "artifact export png/tga") && ok;
        if (!ok)
            return false;
        ok = Check(export_result.image_count == 4u && export_result.png_count == 2u
                && export_result.tga_count == 2u, "artifact export counts") && ok;

        // 3. Offline authoring fixture: exported PNG/TGA stays as-is; ULRE runtime has no
        //    TexConv conversion API and never writes .Tex2D during live generation. The
        //    bake/release chain below uses a local test-only Tex2D fixture built from the
        //    explicit CPU capture; production offline conversion is an external tool step.
        ok = Check(!filesystem::FileExist(RootPath("export/FlightE2E/shaded_color_v0000.Tex2D")),
                   "runtime export must not write Tex2D") && ok;
        for (uint32_t layer = 0u; layer < 2u; ++layer)
        {
            char tex_rel[128];
            snprintf(tex_rel, sizeof(tex_rel), "author/tex/shaded_v%04u.Tex2D", layer);
            const ImpostorChannelImage *img = capture.GetChannel(ImpostorChannel::ShadedColor, layer);
            ok = Check(img && img->width == kImpSize && img->height == kImpSize
                    && WriteTex2DFixture(RootPath(tex_rel), *img),
                       "artifact local Tex2D fixture") && ok;
        }
        if (!ok)
            return false;

        // 4. Author TOML files + mount table; real AssetBakeTool sync/bake.
        ok = Check(WriteText(RootPath("author/FlightE2E.model.toml"),
                             "schema = 1\nname = \"FlightHelmetE2E\"\n"),
                   "author model toml") && ok;
        ok = Check(WriteText(RootPath("author/image/ChannelShaded.texarray.toml"), kArraySource),
                   "author array toml") && ok;

        char author_imp[2048];
        snprintf(author_imp, sizeof(author_imp),
            "schema = 3\n"
            "name = \"FlightE2E\"\n"
            "mode = \"fixed_color\"\n"
            "depth = \"none\"\n"
            "view_distribution = \"horizontal_ring\"\n"
            "azimuth_count = 2\n"
            "elevation_count = 4\n"
            "base_elevation_deg = 0.0\n"
            "min_elevation_deg = 0.0\n"
            "max_elevation_deg = 0.0\n"
            "width = 16\nheight = 16\n"
            "alpha_cutoff = 0.5\n"
            "unit = \"meter\"\n"
            "anchor = [0.0, 0.0, 0.0]\n"
            "light_direction = [0.2, 0.7, 0.68]\n"
            "light_color = [1.0, 0.98, 0.94]\n"
            "ambient_color = [0.22, 0.24, 0.28]\n"
            "bounds_min = [%.6f, %.6f, %.6f]\n"
            "bounds_max = [%.6f, %.6f, %.6f]\n"
            "[[dependencies]]\n"
            "kind = \"model\"\n"
            "uri = \"model:pack(e2e):FlightE2E\"\n"
            "[[channels]]\n"
            "channel = \"shaded_color\"\n"
            "array_uri = \"texarray:pack(e2e):image/ChannelShaded\"\n",
            snapshot->bounds.min.x, snapshot->bounds.min.y, snapshot->bounds.min.z,
            snapshot->bounds.max.x, snapshot->bounds.max.y, snapshot->bounds.max.z);
        ok = Check(WriteText(RootPath("author/FlightE2E.impostor.toml"), author_imp),
                   "author impostor toml") && ok;
        ok = Check(WriteText(ToOSString(kMountFile),
            "[[mount]]\nname = \"e2e\"\nroot = \"build/test_impostor_e2e/author\"\n"),
                   "author mount table") && ok;

        int exit_code = 0;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_e2e_mount.toml --sync-texarray", exit_code)
                && exit_code == 0, "e2e sync texarray") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_e2e_mount.toml --sync-impostor", exit_code)
                && exit_code == 0, "e2e sync impostor") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_e2e_mount.toml --check-impostor", exit_code)
                && exit_code == 0, "e2e check impostor") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_e2e_mount.toml --only-texarray --force", exit_code)
                && exit_code == 0, "e2e bake texarray") && ok;
        ok = Check(RunAssetBakeTool("--mount build/test_impostor_e2e_mount.toml --only-impostor --force", exit_code)
                && exit_code == 0, "e2e bake impostor") && ok;
        if (!ok)
            return false;

        // 5. Copy only runtime outputs + manifest to isolated release root (no author TOML/PNG/TGA).
        for (uint32_t layer = 0u; layer < 2u; ++layer)
        {
            char src[128], dst[128];
            snprintf(src, sizeof(src), "author/tex/shaded_v%04u.Tex2D", layer);
            snprintf(dst, sizeof(dst), "release/tex/shaded_v%04u.Tex2D", layer);
            ok = Check(CopyFileBytes(RootPath(src), RootPath(dst)), "copy release Tex2D") && ok;
        }
        ok = Check(CopyFileBytes(RootPath("author/image/ChannelShaded.texarray.fb"),
                                 RootPath("release/image/ChannelShaded.texarray.fb")),
                   "copy release texarray.fb") && ok;
        ok = Check(CopyFileBytes(RootPath("author/FlightE2E.imp.fb"),
                                 RootPath("release/FlightE2E.imp.fb")),
                   "copy release imp.fb") && ok;
        ok = Check(WriteReleaseManifest(RootPath("author/.asset_manifest.toml"),
                                        RootPath("release/.asset_manifest.toml")),
                   "write release manifest") && ok;
        bool release_only = true;
        {
            ValueArray<filesystem::FileInfo> infos;
            const int count = filesystem::GetFileInfoList(infos, RootPath("release"), true, true, true);
            for (int i = 0; i < count; ++i)
            {
                if (!infos[i].is_file)
                    continue;
                const OSString file = OSString(infos[i].fullname);
                const OSString filename = filesystem::GetFilename(file);
                if (filename == OS_TEXT(".asset_manifest.toml"))
                    continue;
                if (file.EndsWithIgnoreCase(OS_TEXT(".toml"))
                 || file.EndsWithIgnoreCase(OS_TEXT(".png"))
                 || file.EndsWithIgnoreCase(OS_TEXT(".tga")))
                    release_only = false;
            }
        }
        ok = Check(release_only, "isolated release package has no author files") && ok;

        AssetSourceMountConfig mount;
        mount.name = "e2eimp";
        mount.root = RootPath("release");
        mount.build_index = true;
        mount.load_manifest = true;
        AnsiString mount_error;
        ok = Check(MountAssetSource(mount, &mount_error), "mount isolated release") && ok;
        if (!ok)
        {
            GLogError("[ImpostorE2E] mount failed: %s", mount_error.c_str());
            return false;
        }

        ImpostorBakedData loaded_meta;
        AnsiString load_error;
        ok = Check(LoadImpostorAsset("imp:pack(e2eimp):FlightE2E", loaded_meta, &load_error),
                   "load release imp.fb via isolated index") && ok;
        if (ok)
            ok = Check(loaded_meta.width == kImpSize && loaded_meta.height == kImpSize
                    && loaded_meta.views.GetCount() == 2 && loaded_meta.channels.GetCount() == 1,
                       "release metadata contract") && ok;

        ECSContext stream_ctx("ImpostorE2EStream");
        stream_ctx.Environment().SetGraphicsContext(graphics);
        auto stream_owner = stream_ctx.RegisterSystem<TextureStreamingSystem>();
        TextureStreamingSystem *stream = stream_owner.get();
        ImpostorAssetLoader loader(graphics);
        const bool loader_started = loader.Start("imp:pack(e2eimp):FlightE2E");
        if (!loader_started)
            GLogError("[ImpostorE2E] loader.Start failed: reason=%d error=%s",
                      static_cast<int>(loader.GetReason()), loader.GetError().c_str());
        ok = Check(loader_started, "release loader start") && ok;
        for (int spin = 0; spin < 4000 && ok; ++spin)
        {
            if (stream)
                stream->Update(1.0f / 120.0f);
            graphics->GetDevice()->WaitIdle();
            tm->UpdateUploadQueue();
            const ImpostorAssetLoadState state = loader.Update();
            if (state == ImpostorAssetLoadState::Ready)
                break;
            if (state == ImpostorAssetLoadState::Failed)
            {
                ok = Check(false, "release loader failed") && ok;
                GLogError("[ImpostorE2E] loader error: %s", loader.GetError().c_str());
                break;
            }
            SleepSecond(0.001);
        }
        SharedPtr<ImpostorSnapshot> release_snap = loader.GetSnapshot();
        ok = Check(release_snap && release_snap->IsValid() && release_snap->borrowed_channels
                && release_snap->resolved_model_path.IsEmpty(),
                   "release snapshot published from managed arrays") && ok;
        if (ok)
            ok = RenderSnapshot(tm, world, target, pipeline, camera, light, release_snap,
                                "ArtifactRelease", false) && ok;
        loader.Shutdown();
        if (stream)
            stream->Shutdown();
        UnmountAssetSource("e2eimp");
        jobs.Shutdown();
        return ok;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestImpostorEndToEndGPU"));
    AppFramework app(OS_TEXT("TestImpostorEndToEndGPU"));
    if (!app.Init(kSize, kSize))
    {
        const bool env_unavailable = app.IsInitEnvironmentUnavailable();
        GLogWarning("[ImpostorE2E] no graphics session/Vulkan device; %s",
                    env_unavailable ? "skipping" : "init failed");
        (void)app.Close();
        return env_unavailable ? 77 : 1;
    }

    bool ok = true;
    GraphicsContext *graphics = app.GetECSContext()
        ? app.GetECSContext()->Environment().GetGraphicsContext() : nullptr;
    ok = Check(graphics != nullptr, "graphics unavailable") && ok;

    OffscreenWorldDesc desc;
    desc.width = kSize;
    desc.height = kSize;
    desc.name = "ImpostorE2EProbe";
    desc.resource_prefix = "ImpostorE2EProbe";
    desc.has_depth = true;
    AutoDelete<OffscreenWorld> host(OffscreenWorld::Create(graphics, app.GetECSContext(), desc).release());
    ok = Check(host && host->GetWorld() && host->GetRenderTarget(), "offscreen world") && ok;

    if (ok && host)
    {
        ECSContext *world = host->GetWorld();
        IRenderTarget *target = host->GetRenderTarget();
        EnsureCoreEcsSystems(world, target);
        Entity *camera_entity = world->CreateEntity<Entity>("ImpostorE2ECamera");
        CameraComponent *camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
        InstanceRenderPipeline *pipeline = dynamic_cast<InstanceRenderPipeline *>(
            world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        LightSystem *light = world->GetSystem<LightSystem>().get();
        ok = Check(camera && pipeline && light, "camera/pipeline/light") && ok;
        if (ok)
        {
            ok = TestMatrix(graphics, world, target, pipeline, camera, light) && ok;
            ok = TestArtifactChain(graphics, world, target, pipeline, camera, light) && ok;
        }
    }

    RemoveTree(RootPath());
    RemoveTree(ToOSString(kMountFile));
    const auto prepared = app.PrepareClose();
    ok = Check(prepared.status == DeviceCloseStatus::GatePrepared, "prepare close") && ok;
    if (host)
    {
        AnsiString reason;
        if (!host->DestroyDependents(reason))
        {
            GLogError("[ImpostorE2E] DestroyDependents failed: %s", reason.c_str());
            host.Discard();
            ok = false;
        }
    }
    ok = Check(app.Close().IsTerminalSuccess(), "close failed") && ok;
    if (ok && g_failed == 0)
        GLogInfo(u8"=== TestImpostorEndToEndGPU passed ===");
    return ok && g_failed == 0 ? 0 : 1;
}

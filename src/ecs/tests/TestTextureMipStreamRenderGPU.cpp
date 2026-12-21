// TestTextureMipStreamRenderGPU.cpp — M4：流式最终驻留与整载参考的真实渲染像素比对
//
// 固定 256x256 离屏目标、固定相机/曝光/材质/清屏色；在同一生产渲染链上分别用
// 普通整载 TextureHandle 与 Mip streaming TextureHandle 采样最终完整纹理。
// 预先规定：比较窗口为去掉 2px 边界的整个目标，右下角 ROI 为 [160,240)x[160,240)；
// 2D/Cube/Octa/Array 最终完整驻留每通道容差 1，Auto 因需求推导的 LOD 差异容差 4。
// 容差只覆盖同场景的渲染量化，不用于掩盖流式上传的行距/方向/尾部错误。

#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <hgl/ecs/systems/render/streaming/TextureStreamingSystem.h>
#include <hgl/world/assembly/OffscreenWorld.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/module/TextureMipStreamer.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <cstdint>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::mtl;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::world;
using namespace hgl::render::vulkan;

namespace
{
    constexpr uint32 kSize = 256u;
    constexpr uint32 kMaxFrames = 1500u;
    constexpr int kExactTolerance = 1;
    constexpr int kAutoTolerance = 4;
    int g_checks = 0;
    int g_failed = 0;

    bool Check(bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[MipStreamRenderGPU] FAIL: %s", what);
        }
        return ok;
    }

    struct FramePixels
    {
        ValueArray<uint8> bytes;
        TextureReadbackInfo info{};
        bool valid = false;
    };

    void ReadFrame(IRenderTarget *target, FramePixels &out)
    {
        out.bytes.Clear();
        out.info = TextureReadbackInfo{};
        out.valid = ReadbackColorTarget(target, out.bytes, 0, &out.info)
            && out.info.valid && out.info.width == kSize && out.info.height == kSize
            && out.info.pixel_size >= 3
            && out.bytes.GetCount() >= static_cast<int>(out.info.row_pitch * out.info.height);
        Check(out.valid, "color readback");
    }

    const uint8 *PixelAt(const FramePixels &f, uint32 x, uint32 y)
    {
        return f.bytes.GetData() + static_cast<size_t>(y) * f.info.row_pitch + static_cast<size_t>(x) * f.info.pixel_size;
    }

    bool CompareFrame(const FramePixels &a, const FramePixels &b, int tolerance,
                      uint32 x0, uint32 y0, uint32 x1, uint32 y1,
                      int &max_diff, uint32 &diff_count)
    {
        max_diff = 0;
        diff_count = 0;
        if (!a.valid || !b.valid)
            return false;
        for (uint32 y = y0; y < y1; ++y)
            for (uint32 x = x0; x < x1; ++x)
            {
                const uint8 *pa = PixelAt(a, x, y);
                const uint8 *pb = PixelAt(b, x, y);
                int px_max = 0;
                for (uint32 c = 0; c < 3; ++c)
                {
                    const int d = pa[c] > pb[c] ? int(pa[c]) - int(pb[c]) : int(pb[c]) - int(pa[c]);
                    if (d > px_max) px_max = d;
                }
                if (px_max > max_diff) max_diff = px_max;
                if (px_max > tolerance) ++diff_count;
            }
        return diff_count == 0;
    }

    bool RegionHasSignal(const FramePixels &f, uint32 x0, uint32 y0, uint32 x1, uint32 y1)
    {
        uint32 min_v = 255, max_v = 0;
        for (uint32 y = y0; y < y1; ++y)
            for (uint32 x = x0; x < x1; ++x)
            {
                const uint8 *p = PixelAt(f, x, y);
                for (uint32 c = 0; c < 3; ++c)
                {
                    if (p[c] < min_v) min_v = p[c];
                    if (p[c] > max_v) max_v = p[c];
                }
            }
        return max_v > min_v;
    }

    enum class CaseGeometry { Quad, Sphere };

    struct RenderCase
    {
        const char *name = "";
        const char *texture_uri = "";
        const char *recipe_name = "";
        const char *recipe_dir = "";
        CaseGeometry geometry = CaseGeometry::Quad;
        uint32 max_dim = 256;
        uint32 initial_dim = 64;
        bool array = false;
        bool auto_demand = false;
        int tolerance = kExactTolerance;
    };

    bool PumpUntil(ECSContext *world, IRenderTarget *target, TextureManager *tm,
                   TextureHandle handle, bool streamed, const RenderCase &c)
    {
        TargetPassRequest req{};
        req.target = target;
        req.delta_time = 1.0f / 60.0f;
        req.use_target_clear = false;
        req.clear = Color4f(0.02f, 0.03f, 0.04f, 1.0f);

        TextureMipStreamer *streamer = tm->GetMipStreamer();
        for (uint32 frame = 0; frame < kMaxFrames; ++frame)
        {
            if (!Check(world->RenderTo(req), "RenderTo failed"))
                return false;
            if (streamed)
            {
                TextureMipStreamStatus st{};
                if (streamer && streamer->GetStreamStatus(handle, st))
                {
                    if (st.phase == TextureMipStreamPhase::Failed)
                    {
                        GLogError(u8"[MipStreamRenderGPU] %s stream failed err=%d", c.name, int(st.error));
                        return false;
                    }
                    if (st.phase == TextureMipStreamPhase::Complete)
                    {
                        GLogInfo(u8"[MipStreamRenderGPU] %s complete frame=%u base=%u allocated=%ux%u desired=%u",
                                 c.name, frame, st.published_base_mip, st.allocated_width, st.allocated_height, st.desired_dimension);
                        return st.published_mip_count > 0 && st.published_base_mip == 0;
                    }
                }
            }
            else
            {
                TextureAsset *asset = tm->ResolveTextureAsset(handle);
                if (asset && asset->IsReady())
                {
                    GLogInfo(u8"[MipStreamRenderGPU] %s reference ready frame=%u", c.name, frame);
                    return true;
                }
            }
        }
        GLogError(u8"[MipStreamRenderGPU] %s did not finish in %u frames", c.name, kMaxFrames);
        return false;
    }

    class Fixture
    {
    public:
        AppFramework *app = nullptr;
        GraphicsContext *gc = nullptr;
        TextureManager *tm = nullptr;
        OffscreenWorld *host = nullptr;
        ECSContext *world = nullptr;
        IRenderTarget *target = nullptr;
        Geometry *sphere = nullptr;
        Geometry *quad = nullptr;
        ValueArray<MaterialRecipe *> recipes;
        ValueArray<PrimitiveAsset *> assets;
        bool ok = false;

        bool Init(AppFramework &a)
        {
            app = &a;
            ECSContext *main = app->GetECSContext();
            gc = main ? main->Environment().GetGraphicsContext() : nullptr;
            tm = gc ? gc->GetTextureManager() : nullptr;
            if (!gc || !tm)
                return false;

            gc->LoadMaterialRecipeDirectory(OS_TEXT("res/asset/recipe/Examples/Texture"));
            gc->LoadMaterialRecipeDirectory(OS_TEXT("ShaderLibrary/asset/recipe/Examples/Environment"));

            OffscreenWorldDesc desc;
            desc.width = kSize;
            desc.height = kSize;
            desc.name = "MipStreamRenderProbe";
            desc.resource_prefix = "MipStreamRenderProbe";
            desc.clear_color = Color4f(0.02f, 0.03f, 0.04f, 1.0f);
            host = OffscreenWorld::Create(gc, main, desc).release();
            if (!host)
                return false;
            world = host->GetWorld();
            target = host->GetRenderTarget();
            if (!world || !target)
                return false;
            EnsureCoreEcsSystems(world, target);

            const GeometryVertexFormat sphere_fmt{{VertexSemantic::Position, VF_V3F}, {VertexSemantic::TexCoord, VF_V2F}};
            if (GeometryAsset *ga = gc->GetGeometryAssetRegistry()->GetOrLoadURI(OS_TEXT("geo:builtin:sphere_64"), &sphere_fmt))
                sphere = ga->GetGeometry();
            if (!sphere)
                return false;

            // 与示例相同的 Vec2Position/ZeroOneToNDC 四边形，UV 右下角对应 (1,1)。
            const float pos[12] = {0,0, 0,1, 1,0, 1,0, 0,1, 1,1};
            const float uv[12] = {0,0, 0,1, 1,0, 1,0, 0,1, 1,1};
            const GeometryVertexFormat quad_fmt{{VertexSemantic::Position, VF_V2F}, {VertexSemantic::TexCoord, VF_V2F}};
            GeometryCreater pc(gc->GetDevice(), quad_fmt, gc->GetBufferManager());
            if (!pc.Init("MipStreamRenderQuad", 6)
                || !pc.WriteVertexAttribBuffer(VAN::Position, VF_V2F, pos)
                || !pc.WriteVertexAttribBuffer(VAN::TexCoord, VF_V2F, uv))
                return false;
            quad = gc->GetGeometryAssetRegistry()->AdoptRuntimeGeometry(pc.Create(), U8String(u8"runtime:MipStreamRenderQuad"), "[MipStreamRender]");
            if (!quad)
                return false;

            ok = true;
            return true;
        }

        ~Fixture()
        {
            delete host;
            for (int i = 0; i < assets.GetCount(); ++i)
                delete assets[i];
            for (int i = 0; i < recipes.GetCount(); ++i)
                delete recipes[i];
        }

        Entity *Spawn(const RenderCase &c, TextureHandle handle, MaterialRecipe *recipe, PrimitiveAsset *asset,
                      TransformAccessor *transform_out)
        {
            Geometry *geo = c.geometry == CaseGeometry::Sphere ? sphere : quad;
            if (!geo || !recipe)
                return nullptr;
            *asset = PrimitiveAsset(geo, recipe, PrimitiveType::Triangles);
            if (!asset->GetGeometry())
                return nullptr;
            Entity *entity = world->CreateEntity<Entity>(c.name);
            if (!entity)
                return nullptr;
            const TransformID tid = world->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static);
            TransformAccessor transform = world->Spatial().GetTransform(tid);
            if (transform_out) *transform_out = transform;
            auto *gd = world->GetOrCreateGeometryData(entity);
            auto *mat = world->RenderData().GetOrCreateMaterialData(entity);
            if (!gd || !mat)
                return nullptr;
            transform.SetLocalPosition(glm::vec3(0.0f));
            transform.SetLocalRotation(glm::quat(1.0f, 0.0f, 0.0f, 0.0f));
            transform.SetLocalScale(c.geometry == CaseGeometry::Sphere ? glm::vec3(2.0f) : glm::vec3(1.0f));
            transform.SetMobility(Mobility::Movable);
            gd->SetPrimitiveAsset(asset);
            mat->SetRecipe(*recipe);
            if (c.array)
            {
                MaterialTextureAuthoringResource resource;
                resource.texture = handle;
                resource.kind = MaterialTextureResourceKind::Texture2DArray;
                resource.array_layer = 0;
                resource.required = true;
                resource.per_layer_ready = false;
                if (!mat->SetTextureResource("base_color", resource))
                    return nullptr;
            }
            else
            {
                if (!mat->SetTextureResource("base_color", handle, MaterialTextureResourceKind::Texture2D, 0, true))
                    return nullptr;
            }
            return entity;
        }

        Entity *camera_entity = nullptr;
        CameraComponent *camera = nullptr;

        bool EnsureCamera()
        {
            if (camera) return true;
            if (!world->EnsureCameraSystem()) return false;
            camera_entity = world->CreateEntity<Entity>("MipStreamRenderCamera");
            camera = camera_entity ? world->GetOrCreateCamera(camera_entity) : nullptr;
            if (!camera) return false;
            camera->control_mode = CameraControlMode::ViewModel;
            camera->target = math::Vector3f(0.0f, 0.0f, 0.0f);
            camera->distance = 4.0f;
            camera->yaw = -90.0f;
            camera->pitch = 0.0f;
            camera->is_main_camera = true;
            camera->matrix_dirty = true;
            camera->viewport_info = target->GetViewportInfo();
            return true;
        }

        bool Capture(const RenderCase &c, bool streamed, FramePixels &out)
        {
            if (!EnsureCamera()) return false;
            camera->distance = c.geometry == CaseGeometry::Sphere ? 8.0f : 0.5f;
            camera->matrix_dirty = true;
            const MaterialRecipe *loaded = gc->FindOrLoadMaterialRecipe(c.recipe_name);
            if (!loaded)
            {
                GLogError(u8"[MipStreamRenderGPU] recipe not found: %s", c.recipe_name);
                return false;
            }
            MaterialRecipe *recipe = new MaterialRecipe(*loaded);
            recipes.Add(recipe);
            TextureHandle handle;
            if (streamed)
            {
                TextureMipPolicy policy;
                policy.max_dimension = c.max_dim;
                policy.initial_mip_limit = c.initial_dim;
                handle = tm->CreateMipStreamingTextureAsset(ToOSString(c.texture_uri), policy);
                if (!handle.IsValid()) return false;
                if (!c.auto_demand)
                {
                    TextureMipStreamer *streamer = tm->GetMipStreamer();
                    if (!streamer) return false;
                    TextureMipStreamBudget budget;
                    budget.io_bytes_per_frame = 128u * 1024u;
                    budget.upload_bytes_per_frame = 128u * 1024u;
                    budget.max_inflight_bytes = 512u * 1024u;
                    budget.max_requests_per_frame = 2u;
                    budget.max_upload_tasks_per_frame = 2u;
                    streamer->SetBudget(budget);
                    streamer->SetDemand(handle, c.max_dim, true);
                }
            }
            else
            {
                handle = tm->CreateTextureAsset(ToOSString(c.texture_uri), false);
                if (!handle.IsValid()) return false;
            }

            PrimitiveAsset *asset = new PrimitiveAsset();
            assets.Add(asset);
            TransformAccessor transform;
            Entity *entity = Spawn(c, handle, recipe, asset, &transform);
            if (!entity)
                return false;
            if (!PumpUntil(world, target, tm, handle, streamed, c))
                return false;
            // 完成后再渲染一帧并读回，确保本帧已经绑定最终完整视图。
            TargetPassRequest req{};
            req.target = target;
            req.delta_time = 1.0f / 60.0f;
            req.use_target_clear = false;
            req.clear = Color4f(0.02f, 0.03f, 0.04f, 1.0f);
            if (!Check(world->RenderTo(req), "final RenderTo failed"))
                return false;
            ReadFrame(target, out);
            world->DestroyEntity(entity);
            return out.valid;
        }
    };

    void RunCase(Fixture &fx, const RenderCase &c)
    {
        FramePixels ref{}, stream{};
        const bool a = fx.Capture(c, false, ref);
        const bool b = a && fx.Capture(c, true, stream);
        Check(a && b, c.name);
        if (!a || !b)
            return;

        int max_diff = 0;
        uint32 diff = 0;
        const bool all_ok = CompareFrame(ref, stream, c.tolerance, 2, 2, kSize - 2, kSize - 2, max_diff, diff);
        Check(all_ok, c.name);
        Check(RegionHasSignal(ref, 160, 160, 240, 240), c.name);
        int rb_diff = 0;
        uint32 rb_diff_count = 0;
        const bool rb_ok = CompareFrame(ref, stream, c.tolerance, 160, 160, 240, 240, rb_diff, rb_diff_count);
        Check(rb_ok, c.name);

        GLogInfo(u8"[MipStreamRenderGPU] %s window_max_diff=%d over_tol=%u right_bottom_max_diff=%d over_tol=%u tolerance=%d",
                 c.name, max_diff, diff, rb_diff, rb_diff_count, c.tolerance);
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextureMipStreamRenderGPU"));
    AppFramework app(OS_TEXT("TestTextureMipStreamRenderGPU"));
    if (!app.Init(kSize, kSize))
    {
        GLogWarning(u8"[MipStreamRenderGPU] graphics unavailable，跳过");
        (void)app.Close();
        return 77;
    }

    Fixture fx;
    if (!Check(fx.Init(app), "fixture init"))
    {
        delete fx.host;
        fx.host = nullptr;
        (void)app.Close();
        return 1;
    }

    RenderCase cases[] = {
        { "2D", "file:example/Texture/assets/texmip_rgba8_512.Tex2D", "TextureRect.UnlitTexture", "Texture", CaseGeometry::Quad, 256, 64, false, false, kExactTolerance },
        { "Cube", "texcube:example/Texture/assets/texmip_cube_rgba8_128.TexCube", "SkyCubeSphere.Unlit", "Environment", CaseGeometry::Sphere, 128, 32, false, false, kExactTolerance },
        { "Octa", "texoct:example/Texture/assets/texmip_rgba8_512.Tex2D", "SkyCubeSphereOct.Unlit", "Environment", CaseGeometry::Sphere, 128, 32, false, false, kExactTolerance },
        { "Array", "texarray:file:example/Texture/assets/mip_stream_2x512.texarray.toml", "TextureAsyncArray.UnlitTexture", "Texture", CaseGeometry::Quad, 256, 64, true, false, kExactTolerance },
        { "Auto", "file:example/Texture/assets/texmip_rgba8_512.Tex2D", "TextureRect.UnlitTexture", "Texture", CaseGeometry::Quad, 256, 32, false, true, kAutoTolerance }
    };
    for (const RenderCase &c : cases)
        RunCase(fx, c);

    const ::hgl::render::vulkan::DeviceCloseReport prepared = app.PrepareClose();
    Check(prepared.IsTerminalSuccess() || prepared.status == ::hgl::render::vulkan::DeviceCloseStatus::GatePrepared, "PrepareClose");
    if (fx.host)
    {
        AnsiString reason;
        Check(fx.host->DestroyDependents(reason), "DestroyDependents");
        if (!reason.IsEmpty())
            GLogError(u8"[MipStreamRenderGPU] DestroyDependents: %s", reason.c_str());
        delete fx.host;
        fx.host = nullptr;
    }
    const ::hgl::render::vulkan::DeviceCloseReport report = app.Close();
    if (!Check(report.IsTerminalSuccess(), "app close terminal"))
        GLogError(u8"[MipStreamRenderGPU] close failed: %s", report.reason.c_str());
    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestTextureMipStreamRenderGPU: %d 项全部通过 ===", g_checks);
    }
    else
    {
        GLogError(u8"=== TestTextureMipStreamRenderGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    }
    return g_failed == 0 ? 0 : 1;
}

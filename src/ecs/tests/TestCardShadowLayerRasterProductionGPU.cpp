// P3B: production dedicated two-layer card shadow owner raster.
// Real GPU passes write Layer1 (nearest) and Layer2 (nearest different owner)
// into independent D32F depth + RGBA32F owner targets; compares against the
// CPU contract for alpha holes, same-owner fragments, reverse draw order,
// equal-depth owners, empty targets and alpha cutoff.
#include <hgl/app/AppFramework.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/CameraComponent.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include <hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/render/CardShadowLayerTargets.h>
#include <hgl/scene/render/CardShadowExclusionContract.h>
#include <hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cmath>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::scene::render;
using namespace hgl::render::vulkan;

namespace hgl::ecs
{
    struct InstanceRenderPipelineTestAccess
    {
        static void SetBatchEntityCardOwner(InstanceRenderPipeline *pipeline,
                                            uint32_t index,
                                            ShadowOwnerId owner)
        {
            if (!pipeline || index >= static_cast<uint32_t>(pipeline->batches_.GetCount()))
                return;
            auto &shadow = pipeline->EnsureShadowState(*pipeline->batches_[index]);
            shadow.shadow_only = true;
            shadow.entity_card_owner = owner;
        }
    };
}

namespace
{
    constexpr uint32_t kW = 64u;
    constexpr uint32_t kH = 64u;

    bool Check(bool value, const char *message)
    {
        if (!value)
            GLogError("[CardShadowLayerRasterProductionGPU] %s", message);
        return value;
    }

    struct LayerData
    {
        ValueArray<ShadowOwnerId> owners;
        ValueArray<float> depths;
    };

    bool ReadLayerPair(CardShadowLayerTargets &targets, LayerData &layer1, LayerData &layer2)
    {
        layer1.owners.Clear(); layer1.depths.Clear();
        layer2.owners.Clear(); layer2.depths.Clear();
        for (uint32_t layer = 1u; layer <= 2u; ++layer)
        {
            ::hgl::render::vulkan::IRenderTarget *rt = targets.GetTarget(layer);
            LayerData &out = layer == 1u ? layer1 : layer2;

            ValueArray<uint8_t> color;
            TextureReadbackInfo ci;
            if (!Check(ReadbackColorTarget(rt, color, 0, &ci), "owner readback failed")
             || !Check(ci.valid && ci.width == kW && ci.height == kH
                       && ci.format == VK_FORMAT_R32G32B32A32_SFLOAT
                       && ci.pixel_size == 16u
                       && color.GetCount() >= ci.row_pitch * ci.height,
                       "unexpected owner readback format"))
                return false;

            ValueArray<uint8_t> depth;
            TextureReadbackInfo di;
            if (!Check(ReadbackDepthTarget(rt, depth, &di), "depth readback failed")
             || !Check(di.valid && di.width == kW && di.height == kH
                       && di.pixel_size == 4u
                       && depth.GetCount() >= di.row_pitch * di.height,
                       "unexpected depth readback format"))
                return false;

            out.owners.Reserve(kW * kH);
            out.depths.Reserve(kW * kH);
            for (uint32_t y = 0u; y < kH; ++y)
                for (uint32_t x = 0u; x < kW; ++x)
                {
                    const float *p = reinterpret_cast<const float *>(
                        color.GetData() + y * ci.row_pitch + x * ci.pixel_size);
                    const auto chunk = [&](int i) -> uint64_t
                    {
                        const float v = p[i];
                        const uint32_t rounded = static_cast<uint32_t>(v + 0.5f);
                        return static_cast<uint64_t>(rounded);
                    };
                    const ShadowOwnerId owner = chunk(0)
                        | (chunk(1) << 16u)
                        | (chunk(2) << 32u)
                        | (chunk(3) << 48u);
                    out.owners.Add(owner);
                    float d = 0.0f;
                    memcpy(&d, depth.GetData() + y * di.row_pitch + x * di.pixel_size, sizeof(float));
                    out.depths.Add(d);
                }
        }
        return true;
    }

    uint32_t CountNonZeroOwners(const LayerData &layer)
    {
        uint32_t count = 0u;
        for (int i = 0; i < layer.owners.GetCount(); ++i)
            if (layer.owners[i] != kInvalidShadowOwnerId)
                ++count;
        return count;
    }

    bool AllNonZeroOwnersEqual(const LayerData &layer, ShadowOwnerId owner)
    {
        for (int i = 0; i < layer.owners.GetCount(); ++i)
            if (layer.owners[i] != kInvalidShadowOwnerId && layer.owners[i] != owner)
                return false;
        return true;
    }

    bool AllOwnersZero(const LayerData &layer)
    {
        for (int i = 0; i < layer.owners.GetCount(); ++i)
            if (layer.owners[i] != kInvalidShadowOwnerId)
                return false;
        return true;
    }

    bool FindOwnerBounds(const LayerData &layer, uint32_t &min_x, uint32_t &min_y,
                         uint32_t &max_x, uint32_t &max_y)
    {
        min_x = kW; min_y = kH; max_x = 0u; max_y = 0u;
        bool any = false;
        for (uint32_t y = 0u; y < kH; ++y)
            for (uint32_t x = 0u; x < kW; ++x)
                if (layer.owners[y * kW + x] != kInvalidShadowOwnerId)
                {
                    if (!any) { min_x = max_x = x; min_y = max_y = y; any = true; }
                    else
                    {
                        if (x < min_x) min_x = x;
                        if (x > max_x) max_x = x;
                        if (y < min_y) min_y = y;
                        if (y > max_y) max_y = y;
                    }
                }
        return any;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestCardShadowLayerRasterProductionGPU"));
    AppFramework app(OS_TEXT("TestCardShadowLayerRasterProductionGPU"));
    if (!app.Init(128, 128))
    {
        GLogWarning("[CardShadowLayerRasterProductionGPU] no Vulkan device; skipping");
        (void)app.Close();
        return 77;
    }

    bool ok = true;
    ECSContext *world = app.GetECSContext();
    auto *gc = world ? world->Environment().GetGraphicsContext() : nullptr;
    if (!Check(world && gc, "world/graphics context missing"))
    {
        (void)app.Close();
        return 1;
    }
    EnsureCoreEcsSystems(world, world->Environment().GetRenderTarget());

    auto *pipeline = dynamic_cast<InstanceRenderPipeline *>(
        world->PipelineRegistry().Get(InstanceRenderPipeline::kName));
    auto *light = world->GetSystem<LightSystem>().get();
    ok = Check(pipeline && light, "instance pipeline or light system missing") && ok;

    if (ok)
    {
        scene::LightRow row;
        row.flags = scene::kLightFlagEnabled;
        // Light is at +Y, card plane faces -Y; Layer depth follows world Y.
        row.direction_intensity = math::Vector4f(0.0f, 1.0f, 0.0f, 1.0f);
        row.color_angle = math::Vector4f(1.0f, 1.0f, 1.0f, 8.0f);
        light->SetMainLight(row);
    }

    CardShadowLayerTargets targets;
    ok = Check(targets.Create(gc, kW, kH, "P3BCardLayerProbe"), "layer target creation failed") && ok;

    Entity *cam_entity = world ? world->CreateEntity<Entity>("LayerRasterLightCamera") : nullptr;
    CameraComponent *light_camera = cam_entity ? world->GetOrCreateCamera(cam_entity, "LayerRasterLightCamera") : nullptr;
    ok = Check(light_camera != nullptr, "light camera creation failed") && ok;
    if (ok && light_camera)
    {
        light_camera->control_mode = CameraControlMode::Free;
        light_camera->custom_matrices = true;
        light_camera->position = math::Vector3f(0.0f, 10.0f, 0.0f);
        light_camera->forward = math::Vector3f(0.0f, -1.0f, 0.0f);
        light_camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        light_camera->custom_view = math::LookAtMatrix(light_camera->position,
                                                       math::Vector3f(0.0f, 0.0f, 0.0f),
                                                       light_camera->world_up);
        light_camera->custom_projection = math::OrthoMatrixReversedZ(-4.0f, 4.0f, -4.0f, 4.0f, 0.1f, 30.0f);
        light_camera->is_main_camera = false;
        light_camera->matrix_dirty = true;
        light_camera->viewport_info = targets.GetTarget(1)->GetViewportInfo();
    }

    auto *tex_mgr = gc->GetTextureManager();
    ::hgl::render::vulkan::Texture2DArray *array = tex_mgr
        ? tex_mgr->CreateTexture2DArray(AnsiString("CardLayerRasterArray"), 16u, 16u, 3u, PF_RGBA8UN, 1u)
        : nullptr;
    TextureHandle array_handle = array ? tex_mgr->WrapTextureAsset(array) : TextureHandle{};
    ok = Check(array && array_handle.IsValid(), "texture array creation failed") && ok;
    if (ok)
    {
        ValueArray<uint8_t> texels;
        for (uint32_t layer = 0u; layer < 3u; ++layer)
            for (uint32_t y = 0u; y < 16u; ++y)
                for (uint32_t x = 0u; x < 16u; ++x)
                {
                    uint8_t alpha = 255u;
                    if (layer == 0u && x >= 4u && x < 12u && y >= 4u && y < 12u)
                        alpha = 0u; // centered alpha hole
                    else if (layer == 2u)
                        alpha = 102u; // 0.4: passes cutoff 0.25, fails 0.5
                    const uint8_t pixel[4] = { 255u, 255u, 255u, alpha };
                    texels.Add(pixel, 4);
                }
        ::hgl::render::vulkan::Buffer *upload = app.GetDevice()->CreateSSBO(
            AnsiString("CardLayerRasterUpload"),
            static_cast<VkDeviceSize>(texels.GetCount()), texels.GetData(),
            ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive,
            ::hgl::render::vulkan::BufferUpdateClass::Default);
        RectScope2ui scope;
        scope.Width = 16u;
        scope.Height = 16u;
        ok = Check(upload && tex_mgr->ChangeTexture2DArray(array, upload, scope, 0u, 3u),
                   "texture array upload failed") && ok;
        if (upload)
            ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload);
    }

    auto create_card_batch = [&](float width, float height, float cutoff,
                                 uint32_t texture_layer, bool hole_layer) -> uint32_t
    {
        ssbo::InstanceTransformBatchConfig cfg;
        cfg.orientation = ssbo::InstanceOrientationMode::AxisLocked;
        cfg.size = ssbo::InstanceSizeMode::World;
        cfg.mobility = ssbo::InstanceBatchMobility::Static;
        const uint32_t index = pipeline->CreateBatch(cfg, 4u, "CardLayerRasterBatch", true,
                                                     InstancePrimitiveType::Square);
        if (index == UINT32_MAX)
            return UINT32_MAX;
        if (!pipeline->SetBatchTextureArray(index, array_handle))
            return UINT32_MAX;
        CardShadowProxyConfig card;
        card.selection = CardShadowSelection::SunFacingCard;
        card.exclude_self = false;
        card.width = width;
        card.height = height;
        card.alpha_cutoff = cutoff;
        card.texture = array_handle;
        card.texture_layer = texture_layer;
        if (!pipeline->SetBatchCardShadowProxy(index, card))
            return UINT32_MAX;
        return index;
    };

    auto add_instance = [&](uint32_t batch_index, float x, float y, float z, uint32_t texture_layer)
    {
        const InstanceBatch *b = pipeline->GetBatch(batch_index);
        ssbo::InstanceTransformRow row;
        row.position[0] = x;
        row.position[1] = y;
        row.position[2] = z;
        row.texture_layer = texture_layer;
        return b && pipeline->AddBatchInstance(batch_index, row) != InstanceBatch::InvalidInstanceIndex;
    };

    auto render_layers = [&]() -> bool
    {
        pipeline->SetCardShadowLayerInputOwner(targets.GetOwnerHandle(1), targets.GetOwnerTexture(1));

        TargetPassRequest req1;
        req1.target = targets.GetTarget(1);
        req1.camera = light_camera;
        req1.route = RenderPassRoute::CardShadowLayer1;
        req1.cull_mode = CullMode::None;
        req1.delta_time = 0.016f;
        if (!Check(world->RenderTo(req1), "Layer1 render failed"))
            return false;

        TargetPassRequest req2;
        req2.target = targets.GetTarget(2);
        req2.camera = light_camera;
        req2.route = RenderPassRoute::CardShadowLayer2;
        req2.cull_mode = CullMode::None;
        req2.delta_time = 0.016f;
        if (!Check(world->RenderTo(req2), "Layer2 render failed"))
            return false;
        return true;
    };

    LayerData l1, l2;

    // 1) Empty targets: both layers zero-cleared.
    if (ok)
    {
        ok = render_layers() && ReadLayerPair(targets, l1, l2) && ok;
        ok = Check(CountNonZeroOwners(l1) == 0u && CountNonZeroOwners(l2) == 0u,
                   "empty card layers wrote owners") && ok;
        for (int i = 0; i < l1.depths.GetCount(); ++i)
            if (l1.depths[i] != 0.0f || l2.depths[i] != 0.0f)
            {
                ok = Check(false, "empty card layers wrote depth");
                break;
            }
    }

    // 2) Alpha hole + same-owner multiple fragments: Layer1 keeps nearest of
    //    the same owner; Layer2 must stay empty (never repeats the same owner).
    uint32_t far_hole_batch = UINT32_MAX;
    uint32_t near_hole_batch = UINT32_MAX;
    constexpr ShadowOwnerId kSharedOwner = 0x8000000100000042ull;
    if (ok)
    {
        far_hole_batch = create_card_batch(2.0f, 2.0f, 0.5f, 0u, true);
        near_hole_batch = create_card_batch(2.0f, 2.0f, 0.5f, 0u, true);
        ok = Check(far_hole_batch != UINT32_MAX && near_hole_batch != UINT32_MAX,
                   "same-owner batches creation failed") && ok;
        if (ok)
        {
            InstanceRenderPipelineTestAccess::SetBatchEntityCardOwner(pipeline, far_hole_batch, kSharedOwner);
            InstanceRenderPipelineTestAccess::SetBatchEntityCardOwner(pipeline, near_hole_batch, kSharedOwner);
            ok = Check(add_instance(far_hole_batch, 0.0f, 0.0f, 0.0f, 0u)
                    && add_instance(near_hole_batch, 0.0f, 0.5f, 0.0f, 0u),
                       "same-owner instance setup failed") && ok;
        }
    }
    LayerData far_only, near_only, both_same;
    if (ok)
    {
        pipeline->SetBatchEnabled(far_hole_batch, true);
        pipeline->SetBatchEnabled(near_hole_batch, false);
        ok = render_layers() && ReadLayerPair(targets, far_only, l2) && ok;
        ok = Check(CountNonZeroOwners(far_only) > 0u
                && AllNonZeroOwnersEqual(far_only, kSharedOwner)
                && AllOwnersZero(l2),
                   "far same-owner layer state invalid") && ok;
        // Central hole: owner/depth zero inside the card bounding rectangle.
        uint32_t bx0, by0, bx1, by1;
        if (FindOwnerBounds(far_only, bx0, by0, bx1, by1))
        {
            const uint32_t cx = (bx0 + bx1) / 2u;
            const uint32_t cy = (by0 + by1) / 2u;
            ok = Check(far_only.owners[cy * kW + cx] == kInvalidShadowOwnerId
                    && far_only.depths[cy * kW + cx] == 0.0f,
                       "alpha hole was not preserved in Layer1") && ok;
            const uint32_t rect_area = (bx1 - bx0 + 1u) * (by1 - by0 + 1u);
            ok = Check(CountNonZeroOwners(far_only) < rect_area,
                       "alpha hole did not reduce Layer1 coverage") && ok;
        }
        else
            ok = Check(false, "far card produced no owner pixels") && ok;

        pipeline->SetBatchEnabled(far_hole_batch, false);
        pipeline->SetBatchEnabled(near_hole_batch, true);
        ok = render_layers() && ReadLayerPair(targets, near_only, l2) && ok;
        ok = Check(CountNonZeroOwners(near_only) == CountNonZeroOwners(far_only)
                && AllNonZeroOwnersEqual(near_only, kSharedOwner),
                   "near same-owner layer state invalid") && ok;

        pipeline->SetBatchEnabled(far_hole_batch, true);
        pipeline->SetBatchEnabled(near_hole_batch, true);
        ok = render_layers() && ReadLayerPair(targets, both_same, l2) && ok;
        ok = Check(CountNonZeroOwners(both_same) == CountNonZeroOwners(near_only)
                && AllNonZeroOwnersEqual(both_same, kSharedOwner)
                && AllOwnersZero(l2),
                   "same-owner overlap leaked or produced Layer2") && ok;
        bool depth_ok = true;
        for (int i = 0; i < both_same.owners.GetCount(); ++i)
        {
            const float expected = far_only.depths[i] > near_only.depths[i]
                ? far_only.depths[i] : near_only.depths[i];
            if (std::fabs(both_same.depths[i] - expected) > 1.0e-6f)
            {
                depth_ok = false;
                break;
            }
        }
        ok = Check(depth_ok, "same-owner overlap did not keep nearest depth (reversed-Z)") && ok;
        // Nearer to the +Y light must be greater depth in reversed-Z.
        uint32_t sx0, sy0, sx1, sy1;
        if (FindOwnerBounds(far_only, sx0, sy0, sx1, sy1))
        {
            const int sample = static_cast<int>((sy0 + 2u) * kW + (sx0 + 2u));
            ok = Check(near_only.depths[sample] > far_only.depths[sample],
                       "reversed-Z nearer depth ordering not observed") && ok;
        }
        pipeline->SetBatchEnabled(far_hole_batch, false);
        pipeline->SetBatchEnabled(near_hole_batch, false);
    }

    // 3) Different owners: nearest owner in Layer1, nearest distinct owner in
    //    Layer2; swap draw order by creating a second pair in reverse order.
    uint32_t order_a_far = UINT32_MAX, order_a_near = UINT32_MAX;
    uint32_t order_b_near = UINT32_MAX, order_b_far = UINT32_MAX;
    LayerData order_ab, order_ab_l2, order_ba, order_ba_l2;
    ShadowOwnerId a_far_owner = 0u, a_near_owner = 0u, b_near_owner = 0u, b_far_owner = 0u;
    if (ok)
    {
        order_a_far = create_card_batch(2.0f, 2.0f, 0.5f, 1u, false);
        order_a_near = create_card_batch(2.0f, 2.0f, 0.5f, 1u, false);
        order_b_near = create_card_batch(2.0f, 2.0f, 0.5f, 1u, false);
        order_b_far = create_card_batch(2.0f, 2.0f, 0.5f, 1u, false);
        ok = Check(order_a_far != UINT32_MAX && order_a_near != UINT32_MAX
                && order_b_near != UINT32_MAX && order_b_far != UINT32_MAX,
                   "different-owner batch creation failed") && ok;
        if (ok)
        {
            ok = Check(add_instance(order_a_far, 0.0f, 0.0f, 0.0f, 1u)
                    && add_instance(order_a_near, 0.0f, 0.5f, 0.0f, 1u)
                    && add_instance(order_b_near, 0.0f, 0.5f, 0.0f, 1u)
                    && add_instance(order_b_far, 0.0f, 0.0f, 0.0f, 1u),
                       "different-owner instance setup failed") && ok;
            a_far_owner = pipeline->GetBatch(order_a_far)->GetInstanceShadowOwner(0u);
            a_near_owner = pipeline->GetBatch(order_a_near)->GetInstanceShadowOwner(0u);
            b_near_owner = pipeline->GetBatch(order_b_near)->GetInstanceShadowOwner(0u);
            b_far_owner = pipeline->GetBatch(order_b_far)->GetInstanceShadowOwner(0u);
            ok = Check(a_far_owner && a_near_owner && b_near_owner && b_far_owner
                    && a_far_owner != a_near_owner && b_near_owner != b_far_owner,
                       "instance owners invalid") && ok;
            pipeline->SetBatchEnabled(order_a_far, false);
            pipeline->SetBatchEnabled(order_a_near, false);
            pipeline->SetBatchEnabled(order_b_near, false);
            pipeline->SetBatchEnabled(order_b_far, false);
        }
    }
    if (ok)
    {
        pipeline->SetBatchEnabled(order_a_far, true);
        pipeline->SetBatchEnabled(order_a_near, true);
        ok = render_layers() && ReadLayerPair(targets, order_ab, order_ab_l2) && ok;
        ok = Check(CountNonZeroOwners(order_ab) > 0u
                && CountNonZeroOwners(order_ab_l2) == CountNonZeroOwners(order_ab)
                && AllNonZeroOwnersEqual(order_ab, a_near_owner)
                && AllNonZeroOwnersEqual(order_ab_l2, a_far_owner),
                   "order A->B owners wrong") && ok;
        bool depths_ok = true;
        for (int i = 0; i < order_ab.owners.GetCount(); ++i)
            if (order_ab.owners[i] != kInvalidShadowOwnerId
             && !(order_ab.depths[i] > order_ab_l2.depths[i] && order_ab_l2.depths[i] > 0.0f))
            {
                depths_ok = false;
                break;
            }
        ok = Check(depths_ok, "order A->B depth layering wrong") && ok;

        pipeline->SetBatchEnabled(order_a_far, false);
        pipeline->SetBatchEnabled(order_a_near, false);
        pipeline->SetBatchEnabled(order_b_near, true);
        pipeline->SetBatchEnabled(order_b_far, true);
        ok = render_layers() && ReadLayerPair(targets, order_ba, order_ba_l2) && ok;
        ok = Check(CountNonZeroOwners(order_ba) == CountNonZeroOwners(order_ab)
                && CountNonZeroOwners(order_ba_l2) == CountNonZeroOwners(order_ba)
                && AllNonZeroOwnersEqual(order_ba, b_near_owner)
                && AllNonZeroOwnersEqual(order_ba_l2, b_far_owner),
                   "order B->A owners wrong") && ok;
        bool masks_equal = true;
        for (int i = 0; i < order_ab.owners.GetCount(); ++i)
        {
            const bool mask_a = order_ab.owners[i] != kInvalidShadowOwnerId;
            const bool mask_b = order_ba.owners[i] != kInvalidShadowOwnerId;
            if (mask_a != mask_b)
            {
                masks_equal = false;
                break;
            }
            if (mask_a && (std::fabs(order_ab.depths[i] - order_ba.depths[i]) > 1.0e-6f
                        || std::fabs(order_ab_l2.depths[i] - order_ba_l2.depths[i]) > 1.0e-6f))
            {
                masks_equal = false;
                break;
            }
        }
        ok = Check(masks_equal, "reverse draw order changed occlusion result") && ok;
        pipeline->SetBatchEnabled(order_b_near, false);
        pipeline->SetBatchEnabled(order_b_far, false);
    }

    // 4) Equal-depth different owners: both layers must hold distinct owners at
    //    equal depth regardless of draw order.
    uint32_t equal_first = UINT32_MAX, equal_second = UINT32_MAX;
    if (ok)
    {
        equal_first = create_card_batch(2.0f, 2.0f, 0.5f, 1u, false);
        equal_second = create_card_batch(2.0f, 2.0f, 0.5f, 1u, false);
        ok = Check(equal_first != UINT32_MAX && equal_second != UINT32_MAX,
                   "equal-depth batches creation failed") && ok;
        if (ok)
        {
            ok = Check(add_instance(equal_first, 0.0f, 0.25f, 0.0f, 1u)
                    && add_instance(equal_second, 0.0f, 0.25f, 0.0f, 1u),
                       "equal-depth instance setup failed") && ok;
            ShadowOwnerId e1 = pipeline->GetBatch(equal_first)->GetInstanceShadowOwner(0u);
            ShadowOwnerId e2 = pipeline->GetBatch(equal_second)->GetInstanceShadowOwner(0u);
            pipeline->SetBatchEnabled(equal_first, true);
            pipeline->SetBatchEnabled(equal_second, true);
            ok = render_layers() && ReadLayerPair(targets, l1, l2) && ok;
            ok = Check(CountNonZeroOwners(l1) > 0u
                    && CountNonZeroOwners(l2) == CountNonZeroOwners(l1),
                       "equal-depth second owner missing") && ok;
            bool equal_ok = true;
            bool owners_ok = true;
            for (int i = 0; i < l1.owners.GetCount(); ++i)
            {
                if (l1.owners[i] == kInvalidShadowOwnerId)
                    continue;
                if (!((l1.owners[i] == e1 && l2.owners[i] == e2)
                   || (l1.owners[i] == e2 && l2.owners[i] == e1)))
                    owners_ok = false;
                if (std::fabs(l1.depths[i] - l2.depths[i]) > 1.0e-6f)
                    equal_ok = false;
            }
            ok = Check(owners_ok && equal_ok,
                       "equal-depth owners/depths not preserved as two layers") && ok;
            pipeline->SetBatchEnabled(equal_first, false);
            pipeline->SetBatchEnabled(equal_second, false);
        }
    }

    // 5) Alpha cutoff: 0.4 alpha fails default 0.5, passes configured 0.25.
    uint32_t cutoff_batch = UINT32_MAX;
    if (ok)
    {
        cutoff_batch = create_card_batch(2.0f, 2.0f, 0.5f, 2u, false);
        ok = Check(cutoff_batch != UINT32_MAX
                && add_instance(cutoff_batch, 0.0f, 0.0f, 0.0f, 2u),
                   "cutoff batch setup failed") && ok;
        if (ok)
        {
            pipeline->SetBatchEnabled(cutoff_batch, true);
            ok = render_layers() && ReadLayerPair(targets, l1, l2) && ok;
            ok = Check(CountNonZeroOwners(l1) == 0u && CountNonZeroOwners(l2) == 0u,
                       "alpha 0.4 passed cutoff 0.5") && ok;

            CardShadowProxyConfig card;
            card.selection = CardShadowSelection::SunFacingCard;
            card.exclude_self = false;
            card.width = 2.0f;
            card.height = 2.0f;
            card.alpha_cutoff = 0.25f;
            card.texture = array_handle;
            card.texture_layer = 2u;
            ok = Check(pipeline->SetBatchCardShadowProxy(cutoff_batch, card),
                       "cutoff 0.25 config rejected") && ok;
            ok = render_layers() && ReadLayerPair(targets, l1, l2) && ok;
            ok = Check(CountNonZeroOwners(l1) > 0u && CountNonZeroOwners(l2) == 0u,
                       "alpha 0.4 did not pass configured cutoff 0.25") && ok;
            pipeline->SetBatchEnabled(cutoff_batch, false);
        }
    }

    targets.Reset();
    ok = Check(app.Close().IsTerminalSuccess(), "application close failed") && ok;
    if (ok)
        GLogInfo("[CardShadowLayerRasterProductionGPU] PASSED");
    return ok ? 0 : 1;
}

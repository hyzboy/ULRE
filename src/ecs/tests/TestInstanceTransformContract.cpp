#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/scene/render/InstanceVisibilityContract.h>
#include<hgl/scene/render/InstanceStaticHierarchy.h>
#include<hgl/scene/render/InstanceTransformMath.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<glm/gtc/matrix_transform.hpp>

using namespace hgl;
using namespace hgl::scene;

static int g_fail = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            GLogError(u8"判据失败：%s（%s:%d）", #cond, __FILE__, __LINE__);      \
            ++g_fail;                                                             \
        }                                                                         \
    } while (0)

static void TestABI()
{
    using namespace hgl::scene::ssbo;

    CHECK(sizeof(InstanceTransformRow) == 64u);
    CHECK(alignof(InstanceTransformRow) == 16u);
    CHECK(offsetof(InstanceTransformRow, position) == 0u);
    CHECK(offsetof(InstanceTransformRow, rotation) == 16u);
    CHECK(offsetof(InstanceTransformRow, scale) == 32u);
    CHECK(offsetof(InstanceTransformRow, pixel_size) == 48u);
    CHECK(offsetof(InstanceTransformRow, texture_layer) == 56u);
    CHECK(offsetof(InstanceTransformRow, flags) == 60u);

    const InstanceTransformRow row;
    CHECK(row.position[0] == 0.0f && row.position[1] == 0.0f && row.position[2] == 0.0f);
    CHECK(row.rotation[0] == 0.0f && row.rotation[1] == 0.0f &&
          row.rotation[2] == 0.0f && row.rotation[3] == 1.0f);
    CHECK(row.scale[0] == 1.0f && row.scale[1] == 1.0f && row.scale[2] == 1.0f);
    CHECK(row.pixel_size[0] == 32.0f && row.pixel_size[1] == 32.0f);
    CHECK(row.texture_layer == 0u && row.flags == 0u);
}

static void TestBatchModeContract()
{
    using namespace hgl::scene::ssbo;

    InstanceTransformBatchConfig cfg;

    // World + World and the two independent features are all supported.
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);

    cfg.orientation = InstanceOrientationMode::FaceCameraLocalY;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);

    cfg = InstanceTransformBatchConfig{};
    cfg.size = InstanceSizeMode::FixedPixelSize;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);

    // Orientation and size are orthogonal: facing + fixed pixel and every new
    // orientation combine with both sizes.
    cfg.orientation = InstanceOrientationMode::FaceCameraLocalY;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);
    cfg.orientation = InstanceOrientationMode::ScreenParallel;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);
    cfg.orientation = InstanceOrientationMode::AxisLocked;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);
    cfg.orientation = InstanceOrientationMode::VelocityAligned;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);

    // Reference extent validation is independent of orientation.
    cfg.orientation = InstanceOrientationMode::World;
    cfg.reference_extent[0] = 0.0f;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::InvalidReferenceExtent);

    cfg.reference_extent[0] = 1.0f;
    cfg.reference_extent[1] = -1.0f;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::InvalidReferenceExtent);
}

static void TestStagingAndCapacity()
{
    using namespace hgl::scene::ssbo;

    InstanceBatch batch;
    InstanceTransformBatchConfig cfg;
    cfg.size = InstanceSizeMode::FixedPixelSize;

    CHECK(!batch.Configure(cfg, 0u));

    const uint64_t generation_before_configure = batch.GetGeneration();
    CHECK(batch.Configure(cfg, 2u));
    CHECK(batch.GetGeneration() == generation_before_configure + 1u);
    CHECK(cfg.mobility == InstanceBatchMobility::Static);
    CHECK(batch.GetCapacity() == 2u);
    CHECK(batch.GetInstanceCount() == 0u);
    CHECK(batch.IsEmpty());
    CHECK(batch.NeedsGPUUpload());

    InstanceTransformRow row;
    row.position[0] = 1.0f;
    row.position[1] = 2.0f;
    row.position[2] = 3.0f;
    row.pixel_size[0] = 64.0f;
    row.pixel_size[1] = 32.0f;
    row.texture_layer = 3u;

    const uint32_t i0 = batch.AddInstance(row);
    CHECK(i0 == 0u);
    CHECK(batch.GetInstanceCount() == 1u);
    CHECK(batch.GetInstance(0)->position[0] == 1.0f);
    CHECK(batch.GetInstance(0)->texture_layer == 3u);

    row.pixel_size[0] = 0.0f; // Invalid in FixedPixelSize mode.
    CHECK(batch.AddInstance(row) == InstanceBatch::InvalidInstanceIndex);
    CHECK(batch.GetInstanceCount() == 1u);

    row.pixel_size[0] = 16.0f;
    row.flags = 1u; // Reserved flags must be zero.
    CHECK(batch.AddInstance(row) == InstanceBatch::InvalidInstanceIndex);

    row.flags = 0u;
    const uint32_t i1 = batch.AddInstance(row);
    CHECK(i1 == 1u);
    CHECK(batch.GetInstanceCount() == 2u);

    // Out of capacity.
    CHECK(batch.AddInstance(row) == InstanceBatch::InvalidInstanceIndex);
    CHECK(batch.GetInstanceCount() == 2u);

    const uint64_t rev0 = batch.GetDataRevision();
    CHECK(batch.SetInstance(1u, row));
    CHECK(batch.GetDataRevision() == rev0 + 1u);
    CHECK(!batch.SetInstance(9u, row));
    CHECK(batch.GetDataRevision() == rev0 + 1u);

    CHECK(batch.NeedsGPUUpload(0u));
    CHECK(batch.NeedsGPUUpload(InstanceBatch::kGPURingSlotCount - 1u));
    CHECK(!batch.NeedsGPUUpload(InstanceBatch::kGPURingSlotCount));
    CHECK(batch.GetUploadedCount(InstanceBatch::kGPURingSlotCount) == 0u);
    CHECK(!batch.GetGPUBufferHandle(InstanceBatch::kGPURingSlotCount).IsValid());
    CHECK(batch.GetUploadedRevision(InstanceBatch::kGPURingSlotCount) == 0u);

    const uint64_t generation_before_clear = batch.GetGeneration();
    const uint64_t revision_before_clear = batch.GetDataRevision();
    batch.Clear();
    CHECK(batch.GetInstanceCount() == 0u);
    CHECK(batch.GetGeneration() == generation_before_clear + 1u);
    CHECK(batch.GetDataRevision() == revision_before_clear + 1u);
    CHECK(batch.GetCapacity() == 2u);
    CHECK(batch.NeedsGPUUpload());
    CHECK(batch.NeedsGPUUpload(InstanceBatch::kGPURingSlotCount - 1u));
}

static void TestTextureLayerValidation()
{
    using namespace hgl::scene;
    using namespace hgl::scene::ssbo;

    InstanceBatch batch;
    InstanceTransformBatchConfig cfg;
    CHECK(batch.Configure(cfg, 3u));

    for (uint32_t layer : { 0u, 2u, 1u })
    {
        InstanceTransformRow row;
        row.texture_layer = layer;
        CHECK(batch.AddInstance(row) != InstanceBatch::InvalidInstanceIndex);
    }

    CHECK(batch.FindInvalidTextureLayer(3u) == InstanceBatch::InvalidInstanceIndex);
    CHECK(batch.FindInvalidTextureLayer(2u) == 1u);
    CHECK(batch.FindInvalidTextureLayer(0u) == 0u);

    batch.Clear();
    CHECK(batch.FindInvalidTextureLayer(0u) == InstanceBatch::InvalidInstanceIndex);
}

static bool NearV3(const glm::vec3 &a, const glm::vec3 &b, float eps);
static bool Near(float a, float b, float eps);

static void TestVisibilityContract()
{
    using namespace hgl::scene::render;
    using namespace hgl::scene::ssbo;

    InstanceTransformRow row;
    row.position[0] = 10.0f;
    row.position[1] = -2.0f;
    row.position[2] = 3.0f;
    row.scale[0] = -2.0f;
    row.scale[1] = 3.0f;
    row.scale[2] = 1.0f;
    const glm::mat3 basis = InstanceQuatToBasis(row.rotation);
    const InstanceWorldBounds b = ComputeWorldBounds(
        glm::vec3(-1.0f, -2.0f, -0.5f), glm::vec3(2.0f, 1.0f, 4.0f), row);
    CHECK(b.valid);
    const glm::vec3 center = glm::vec3(10.0f, -2.0f, 3.0f)
                           + basis * (glm::vec3(-2.0f, 3.0f, 1.0f) * glm::vec3(0.5f, -0.5f, 1.75f));
    const glm::vec3 half = glm::abs(basis[0] * -2.0f) * 1.5f
                         + glm::abs(basis[1] * 3.0f) * 1.5f
                         + glm::abs(basis[2] * 1.0f) * 2.25f;
    CHECK(NearV3(b.min, center - half, 1e-4f));
    CHECK(NearV3(b.max, center + half, 1e-4f));

    InstanceTransformRow invalid;
    invalid.position[0] = NAN;
    CHECK(!ComputeWorldBounds(glm::vec3(0.0f), glm::vec3(1.0f), invalid).valid);
    CHECK(!ComputeWorldBounds(glm::vec3(2.0f), glm::vec3(1.0f), row).valid);
    InstanceTransformRow infinite;
    infinite.scale[1] = INFINITY;
    CHECK(!ComputeWorldBounds(glm::vec3(0.0f), glm::vec3(1.0f), infinite).valid);
    InstanceTransformRow huge;
    huge.scale[0] = FLT_MAX;
    huge.scale[1] = FLT_MAX;
    huge.scale[2] = FLT_MAX;
    CHECK(!ComputeWorldBounds(glm::vec3(-1.0f), glm::vec3(2.0f), huge).valid);

    const uint32_t sparse[] = { 0u, 3u, 7u };
    CHECK(ValidateInstanceIdMap(nullptr, 0u, 0u) == InstanceIdMapStatus::Ok);
    CHECK(ValidateInstanceIdMap(sparse, 3u, 8u) == InstanceIdMapStatus::Ok);
    const uint32_t duplicate[] = { 0u, 3u, 3u };
    CHECK(ValidateInstanceIdMap(duplicate, 3u, 8u) == InstanceIdMapStatus::DuplicateSource);
    const uint32_t out_of_range[] = { 0u, 8u };
    CHECK(ValidateInstanceIdMap(out_of_range, 2u, 8u) == InstanceIdMapStatus::SourceOutOfRange);
    CHECK(ValidateInstanceIdMap(sparse, 1u, 0u) == InstanceIdMapStatus::InvalidSourceCount);

    const InstanceWorldBounds cube = ComputeWorldBounds(
        glm::vec3(-1.0f), glm::vec3(1.0f), InstanceTransformRow{});
    const glm::mat4 ortho = glm::orthoRH_ZO(-5.0f, 5.0f, -5.0f, 5.0f, 0.1f, 100.0f);
    const glm::mat4 ortho_view = glm::lookAt(glm::vec3(0.0f, 0.0f, 10.0f),
                                             glm::vec3(0.0f, 0.0f, 0.0f),
                                             glm::vec3(0.0f, 1.0f, 0.0f));
    const glm::mat4 ortho_vp = ortho * ortho_view;
    float ortho_px = 0.0f;
    CHECK(ComputeConservativeProjectedPixelSize(cube, ortho_vp, ortho, 100.0f, 80.0f, ortho_px));
    CHECK(Near(ortho_px, 20.0f, 1e-3f));
    const glm::mat4 view = glm::lookAt(glm::vec3(0.0f, -10.0f, 0.0f),
                                       glm::vec3(0.0f, 0.0f, 0.0f),
                                       glm::vec3(0.0f, 0.0f, 1.0f));
    const glm::mat4 persp = glm::perspectiveRH_ZO(glm::radians(60.0f), 1.0f, 0.1f, 100.0f);
    float near_px = 0.0f;
    float far_px = 0.0f;
    CHECK(ComputeConservativeProjectedPixelSize(cube, persp * view, persp, 100.0f, 100.0f, near_px));
    CHECK(near_px > 4.0f);
    InstanceWorldBounds far_bounds = cube;
    far_bounds.min.y += 10.0f;
    far_bounds.max.y += 10.0f;
    CHECK(ComputeConservativeProjectedPixelSize(far_bounds, persp * view, persp, 100.0f, 100.0f, far_px));
    CHECK(far_px > 0.0f && far_px < near_px);
    InstanceWorldBounds behind = cube;
    behind.min.y = -30.0f;
    behind.max.y = -20.0f;
    CHECK(!ComputeConservativeProjectedPixelSize(behind, persp * view, persp, 100.0f, 100.0f, far_px));
    CHECK(!ComputeConservativeProjectedPixelSize(cube, ortho_vp, ortho, 0.0f, 80.0f, ortho_px));

    InstanceWorldBounds crossing_near = cube;
    crossing_near.min.y = -11.0f;
    crossing_near.max.y = -9.0f;
    CHECK(!ComputeConservativeProjectedPixelSize(crossing_near, persp * view, persp, 100.0f, 100.0f, near_px));
    InstanceWorldBounds ortho_crossing_near = cube;
    ortho_crossing_near.min.z = 9.0f;
    ortho_crossing_near.max.z = 12.0f;
    CHECK(!ComputeConservativeProjectedPixelSize(ortho_crossing_near, ortho_vp, ortho, 100.0f, 80.0f, ortho_px));
    glm::mat4 nonfinite_vp = persp * view;
    nonfinite_vp[1][1] = NAN;
    CHECK(!ComputeConservativeProjectedPixelSize(cube, nonfinite_vp, persp, 100.0f, 100.0f, near_px));
    CHECK(!ComputeConservativeProjectedPixelSize(cube, persp * view, glm::mat4(NAN), 100.0f, 100.0f, near_px));
    InstanceWorldBounds invalid_bounds = cube;
    invalid_bounds.valid = false;
    CHECK(!ComputeConservativeProjectedPixelSize(invalid_bounds, persp * view, persp, 100.0f, 100.0f, near_px));

    ValueArray<InstanceTransformRow> rows;
    for (uint32_t i = 0u; i < 9u; ++i)
    {
        InstanceTransformRow r;
        r.position[0] = static_cast<float>(i) * 10.0f;
        r.position[1] = static_cast<float>(i % 3u) * 2.0f;
        r.scale[0] = r.scale[1] = r.scale[2] = 1.0f;
        rows.Add(r);
    }
    InstanceStaticHierarchy hierarchy;
    CHECK(!hierarchy.Build(nullptr, 0u, glm::vec3(-1.0f), glm::vec3(1.0f)));
    CHECK(hierarchy.Build(rows.GetData(), rows.GetCount(), glm::vec3(-1.0f), glm::vec3(1.0f)));
    CHECK(hierarchy.IsBuilt() && hierarchy.GetItemCount() == 9u);
    CHECK(hierarchy.GetIndices().GetCount() == 9);
    bool seen[9] = {};
    for (int i = 0; i < hierarchy.GetIndices().GetCount(); ++i)
    {
        const uint32_t id = hierarchy.GetIndices()[i];
        CHECK(id < 9u && !seen[id]);
        if (id < 9u)
            seen[id] = true;
    }
    CHECK(hierarchy.GetNodes().GetCount() >= 3);
    const auto &root = hierarchy.GetNodes()[0];
    CHECK(!root.leaf && root.subtree_count == 9u);
    for (int i = 0; i < hierarchy.GetNodes().GetCount(); ++i)
    {
        const auto &node = hierarchy.GetNodes()[i];
        if (!node.leaf)
        {
            const auto &l = hierarchy.GetNodes()[node.left];
            const auto &r = hierarchy.GetNodes()[node.right];
            CHECK(l.bounds.min.x >= node.bounds.min.x && l.bounds.max.x <= node.bounds.max.x);
            CHECK(r.bounds.min.x >= node.bounds.min.x && r.bounds.max.x <= node.bounds.max.x);
            CHECK(l.subtree_count + r.subtree_count == node.subtree_count);
        }
    }
    ValueArray<InstanceTransformRow> identical_rows;
    for (uint32_t i = 0u; i < 4097u; ++i)
    {
        InstanceTransformRow r;
        r.position[0] = 12.0f;
        r.position[1] = -4.0f;
        r.position[2] = 3.0f;
        r.rotation[0] = 0.5f;
        r.rotation[1] = 0.5f;
        r.rotation[2] = 0.5f;
        r.rotation[3] = 0.5f;
        r.scale[0] = -2.0f;
        r.scale[1] = 3.0f;
        r.scale[2] = 0.25f;
        identical_rows.Add(r);
    }
    CHECK(hierarchy.Build(identical_rows.GetData(), static_cast<uint32_t>(identical_rows.GetCount()),
                          glm::vec3(-1.0f), glm::vec3(1.0f)));
    CHECK(hierarchy.IsBuilt() && hierarchy.GetItemCount() == 4097u
          && hierarchy.GetIndices().GetCount() == 4097
          && hierarchy.GetNodes().GetCount() >= 2 && hierarchy.GetNodes().GetCount() <= 4097 * 2 - 1);
    ValueArray<uint8_t> identical_seen;
    for (uint32_t i = 0u; i < 4097u; ++i)
        identical_seen.Add(0u);
    bool all_original_ids_once = true;
    for (int i = 0; i < hierarchy.GetIndices().GetCount(); ++i)
    {
        const uint32_t id = hierarchy.GetIndices()[i];
        if (id >= 4097u || identical_seen[id] != 0u)
            all_original_ids_once = false;
        else
            identical_seen[id] = 1u;
    }
    CHECK(all_original_ids_once);
    for (int i = 0; i < hierarchy.GetNodes().GetCount(); ++i)
    {
        const auto &node = hierarchy.GetNodes()[i];
        if (node.leaf)
            for (uint32_t k = 0u; k < node.count; ++k)
                CHECK(node.bounds.Contains(hierarchy.GetItemBounds()[hierarchy.GetIndices()[node.first + k]]));
        else
            CHECK(node.bounds.Contains(hierarchy.GetNodes()[node.left].bounds)
                  && node.bounds.Contains(hierarchy.GetNodes()[node.right].bounds)
                  && hierarchy.GetNodes()[node.left].subtree_count
                   + hierarchy.GetNodes()[node.right].subtree_count == node.subtree_count);
    }
    identical_rows[2048].position[0] = NAN;
    CHECK(!hierarchy.Build(identical_rows.GetData(), static_cast<uint32_t>(identical_rows.GetCount()),
                           glm::vec3(-1.0f), glm::vec3(1.0f)));
    CHECK(!hierarchy.IsBuilt() && hierarchy.GetNodes().GetCount() == 0
          && hierarchy.GetIndices().GetCount() == 0 && hierarchy.GetItemCount() == 0u);
    CHECK(hierarchy.Build(rows.GetData(), rows.GetCount(), glm::vec3(-1.0f), glm::vec3(1.0f)));
    hierarchy.Clear();
    CHECK(!hierarchy.IsBuilt() && hierarchy.GetNodes().GetCount() == 0);

    InstanceVisibilityKey color;
    color.kind = InstanceVisibilityKind::Color;
    color.batch_slot = 2u;
    color.view_slot = 1u;
    color.frame_slot = 3u;
    InstanceVisibilityKey shadow = color;
    shadow.kind = InstanceVisibilityKind::ShadowCascade;
    shadow.cascade_index = 1u;
    CHECK(color != shadow);
    InstanceVisibilityKey other_pass = color;
    other_pass.pass_serial = 1u;
    CHECK(color != other_pass);
}

static bool Near(float a, float b, float eps = 1e-4f)
{
    return (a > b ? a - b : b - a) <= eps;
}

static bool NearV3(const glm::vec3 &a, const glm::vec3 &b, float eps = 1e-4f)
{
    return Near(a.x, b.x, eps) && Near(a.y, b.y, eps) && Near(a.z, b.z, eps);
}

static void TestFacingBasisIndependentOfScale()
{
    using namespace hgl::scene::ssbo;

    InstanceTransformRow row;
    row.position[0] = 0.0f; row.position[1] = 0.0f; row.position[2] = 0.0f;
    row.scale[0] = 2.0f; row.scale[1] = 3.0f; row.scale[2] = 4.0f;

    const glm::vec3 center(0.0f);
    const glm::vec3 camera_pos(0.0f, 10.0f, 0.0f);

    // Camera looks from +Y toward origin; up is +Z. Local +Y must face camera (+Y),
    // local +Z must map to screen up (+Z), and +X is +Y x +Z.
    const glm::mat3 basis = ComputeInstanceFacingBasis(
        center, camera_pos, glm::vec3(0, 0, 1), glm::vec3(1, 0, 0), glm::vec3(0, 0, 1));

    CHECK(NearV3(basis * glm::vec3(0, 1, 0), glm::vec3(0, 1, 0))); // local +Y -> camera
    CHECK(NearV3(basis * glm::vec3(0, 0, 1), glm::vec3(0, 0, 1))); // local +Z -> up
    CHECK(NearV3(basis * glm::vec3(1, 0, 0), glm::vec3(1, 0, 0))); // right-handed, +X
    CHECK(Near(glm::determinant(basis), 1.0f));

    // FaceCameraLocalY alone does not change world size/scale: verify clip span
    // corresponds to `scale`, not pixel_size.
    InstanceTransformBatchConfig cfg;
    cfg.orientation = InstanceOrientationMode::FaceCameraLocalY;
    cfg.size = InstanceSizeMode::World; // independent from facing
    row.pixel_size[0] = 999.0f;
    row.pixel_size[1] = 1.0f;

    const glm::mat4 proj = glm::ortho(-10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 100.0f);
    const glm::mat4 vp = proj * glm::lookAt(camera_pos, center, glm::vec3(0, 0, 1));
    const glm::vec3 fallback(0, 0, 1);

    // Local +Z is screen-up in the facing basis; local Z=2 * scale.z(4) = 8
    // world units. Ortho height 20 maps to NDC height 2 -> delta 0.8.
    const glm::vec4 c0 = ComputeInstanceClipPosition(
        glm::vec4(0, 0, 0, 1), row, cfg, camera_pos, glm::vec3(0, 0, 1),
        glm::vec3(1, 0, 0), fallback, vp, proj, glm::vec2(800, 600), glm::vec3(0, -1, 0));
    const glm::vec4 c1 = ComputeInstanceClipPosition(
        glm::vec4(0, 0, 2, 1), row, cfg, camera_pos, glm::vec3(0, 0, 1),
        glm::vec3(1, 0, 0), fallback, vp, proj, glm::vec2(800, 600), glm::vec3(0, -1, 0));

    CHECK(Near(c1.y - c0.y, 0.8f));
    CHECK(!Near(c1.y - c0.y, 1.0f)); // not driven by pixel_size
}

static void TestFacingDegenerateFallback()
{
    using namespace hgl::scene::ssbo;
    const glm::vec3 center(0.0f);
    const glm::vec3 camera_pos(0.0f); // coincident: fallback used
    const glm::mat3 basis = ComputeInstanceFacingBasis(
        center, camera_pos, glm::vec3(0, 0, 1), glm::vec3(1, 0, 0), glm::vec3(0, 1, 0));

    CHECK(NearV3(basis * glm::vec3(0, 1, 0), glm::vec3(0, 1, 0)));
    CHECK(Near(glm::determinant(basis), 1.0f));

    // Camera up parallel to facing direction: right/world fallback must still yield orthonormal basis.
    const glm::mat3 b2 = ComputeInstanceFacingBasis(
        center, glm::vec3(0, 10, 0), glm::vec3(0, 1, 0), glm::vec3(1, 0, 0), glm::vec3(0, 1, 0));
    CHECK(Near(glm::determinant(b2), 1.0f));
    CHECK(NearV3(b2 * glm::vec3(0, 1, 0), glm::vec3(0, 1, 0)));
}

static bool NearMat3(const glm::mat3 &a, const glm::mat3 &b, float eps = 1e-4f)
{
    for (int c = 0; c < 3; ++c)
        if (!NearV3(a[c], b[c], eps))
            return false;
    return true;
}

static void TestFacingBasisOrthographicParallel()
{
    using namespace hgl::scene::ssbo;

    const glm::vec3 cam(0.0f, -12.0f, 0.0f);
    const glm::vec3 up(0.0f, 0.0f, 1.0f);
    const glm::vec3 right(1.0f, 0.0f, 0.0f);
    const glm::vec3 view_line(0.0f, 1.0f, 0.0f);
    const glm::vec3 expected_forward(0.0f, -1.0f, 0.0f);

    const glm::mat3 b1 = ComputeInstanceFacingBasis(
        glm::vec3(-4.0f, 0.0f, -2.0f), cam, up, right, view_line, true, view_line);
    const glm::mat3 b2 = ComputeInstanceFacingBasis(
        glm::vec3( 4.0f, 0.0f,  2.0f), cam, up, right, view_line, true, view_line);

    CHECK(NearV3(b1 * glm::vec3(0, 1, 0), expected_forward));
    CHECK(NearV3(b2 * glm::vec3(0, 1, 0), expected_forward));
    CHECK(NearV3(b1 * glm::vec3(0, 0, 1), glm::vec3(0, 0, 1)));
    CHECK(NearMat3(b1, b2));
    CHECK(Near(glm::determinant(b1), 1.0f));

    // Orthographic path auto-detection from projection[3][3] == 1.
    InstanceTransformBatchConfig cfg;
    cfg.orientation = InstanceOrientationMode::FaceCameraLocalY;
    InstanceTransformRow row;
    row.position[0] = 4.0f; row.position[2] = 2.0f;
    row.scale[0] = 1.0f; row.scale[1] = 1.0f; row.scale[2] = 1.0f;
    const glm::mat4 proj = glm::ortho(-10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 100.0f);
    const glm::mat3 clip_basis = ComputeInstanceBasis(
        row, cfg, cam, up, right, view_line, proj[3][3] > 0.5f, view_line);
    CHECK(NearMat3(clip_basis, b2));
}

static void TestFixedPixelSizeIndependentOfOrientation()
{
    using namespace hgl::scene::ssbo;

    InstanceTransformBatchConfig cfg;
    cfg.size = InstanceSizeMode::FixedPixelSize;
    cfg.reference_extent[0] = 1.0f;
    cfg.reference_extent[1] = 1.0f;

    InstanceTransformRow row;
    row.position[0] = 0.0f; row.position[1] = 0.0f; row.position[2] = 0.0f;
    row.pixel_size[0] = 64.0f;
    row.pixel_size[1] = 32.0f;
    row.scale[0] = 100.0f; // must not affect fixed pixel size
    row.scale[1] = 100.0f;

    // Standard camera at +Z looking at origin with +Y up: local X/Y lie in the screen plane.
    const glm::mat4 proj = glm::ortho(-10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 100.0f);
    const glm::mat4 vp = proj * glm::lookAt(glm::vec3(0, 0, 10), glm::vec3(0, 0, 0),
                                            glm::vec3(0, 1, 0));
    const glm::vec2 viewport(800.0f, 600.0f);
    const glm::vec3 cam(0, 0, 10);
    const glm::vec3 up(0, 1, 0);
    const glm::vec3 right(1, 0, 0);
    const glm::vec3 fallback(0, 0, 1);

    // World-orientation + FixedPixelSize must be accepted without enabling facing.
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);

    // -1..+1 local reference box maps to 64x32 pixels.
    const glm::vec4 a = ComputeInstanceClipPosition(
        glm::vec4(-1, -1, 0, 1), row, cfg, cam, up, right, fallback, vp, proj, viewport);
    const glm::vec4 b = ComputeInstanceClipPosition(
        glm::vec4( 1,  1, 0, 1), row, cfg, cam, up, right, fallback, vp, proj, viewport);

    // Convert NDC delta to pixels: (b-a)/2*viewport. Ortho w=1.
    const float px_w = (b.x - a.x) * 0.5f * viewport.x / b.w;
    const float px_h = (b.y - a.y) * 0.5f * viewport.y / b.w;

    // Note: +Y in local maps to +Y in NDC under this projection; abs checks size.
    CHECK(Near(px_w, 64.0f, 1e-3f));
    CHECK(Near(px_h, 32.0f, 1e-3f));

    // Changing world scale must not change fixed pixel size.
    row.scale[0] = 0.01f; row.scale[1] = 0.5f;
    const glm::vec4 a2 = ComputeInstanceClipPosition(
        glm::vec4(-1, -1, 0, 1), row, cfg, cam, up, right, fallback, vp, proj, viewport);
    const glm::vec4 b2 = ComputeInstanceClipPosition(
        glm::vec4( 1,  1, 0, 1), row, cfg, cam, up, right, fallback, vp, proj, viewport);
    CHECK(Near((b2.x - a2.x) * 0.5f * viewport.x / b2.w, 64.0f, 1e-3f));
    CHECK(Near((b2.y - a2.y) * 0.5f * viewport.y / b2.w, 32.0f, 1e-3f));

    // Ortho projection range change must not change fixed pixel size.
    const glm::mat4 proj2 = glm::ortho(-40.0f, 40.0f, -30.0f, 30.0f, 0.1f, 100.0f); // aspect test: ortho uses same viewport
    const glm::mat4 vp2 = proj2 * glm::lookAt(cam, glm::vec3(0, 0, 0), up);
    const glm::vec4 a3 = ComputeInstanceClipPosition(
        glm::vec4(-1, -1, 0, 1), row, cfg, cam, up, right, fallback, vp2, proj2, viewport);
    const glm::vec4 b3 = ComputeInstanceClipPosition(
        glm::vec4( 1,  1, 0, 1), row, cfg, cam, up, right, fallback, vp2, proj2, viewport);
    CHECK(Near((b3.x - a3.x) * 0.5f * viewport.x / b3.w, 64.0f, 1e-3f));
    CHECK(Near((b3.y - a3.y) * 0.5f * viewport.y / b3.w, 32.0f, 1e-3f));

    // Viewport resize must preserve pixel size, not NDC size.
    const glm::vec2 viewport2(1600.0f, 1200.0f);
    const glm::vec4 a4 = ComputeInstanceClipPosition(
        glm::vec4(-1, -1, 0, 1), row, cfg, cam, up, right, fallback, vp2, proj2, viewport2);
    const glm::vec4 b4 = ComputeInstanceClipPosition(
        glm::vec4( 1,  1, 0, 1), row, cfg, cam, up, right, fallback, vp2, proj2, viewport2);
    CHECK(Near((b4.x - a4.x) * 0.5f * viewport2.x / b4.w, 64.0f, 1e-3f));
    CHECK(Near((b4.y - a4.y) * 0.5f * viewport2.y / b4.w, 32.0f, 1e-3f));

    // Negative scale.x mirrors local X without changing the fixed pixel size.
    row.scale[0] = -0.01f;
    const glm::vec4 a5 = ComputeInstanceClipPosition(
        glm::vec4(-1, -1, 0, 1), row, cfg, cam, up, right, fallback, vp, proj, viewport);
    const glm::vec4 b5 = ComputeInstanceClipPosition(
        glm::vec4( 1,  1, 0, 1), row, cfg, cam, up, right, fallback, vp, proj, viewport);
    CHECK(Near((b5.x - a5.x) * 0.5f * viewport.x / b5.w, -64.0f, 1e-3f));
    CHECK(Near((b5.y - a5.y) * 0.5f * viewport.y / b5.w, 32.0f, 1e-3f));
}

static void TestFixedPixelPerspectiveDepth()
{
    using namespace hgl::scene::ssbo;

    InstanceTransformBatchConfig cfg;
    cfg.size = InstanceSizeMode::FixedPixelSize;
    cfg.reference_extent[0] = 1.0f;
    cfg.reference_extent[1] = 1.0f;

    InstanceTransformRow row;
    row.position[0] = 0.0f; row.position[1] = 0.0f; row.position[2] = 5.0f;
    row.pixel_size[0] = 100.0f; row.pixel_size[1] = 50.0f;

    const glm::mat4 proj = glm::perspective(glm::radians(60.0f), 800.0f / 600.0f, 0.1f, 100.0f);
    // Camera on +Z axis looking toward -Z at origin; row at z=5 (distance 15).
    const glm::vec3 cam(0, 0, 20);
    const glm::mat4 vp = proj * glm::lookAt(cam, glm::vec3(0, 0, 0), glm::vec3(0, 1, 0));
    const glm::vec2 viewport(800.0f, 600.0f);
    const glm::vec3 up(0, 1, 0), right(1, 0, 0), fallback(0, 0, 1);

    const glm::vec4 a = ComputeInstanceClipPosition(
        glm::vec4(-1, -1, 0, 1), row, cfg, cam, up, right, fallback, vp, proj, viewport);
    const glm::vec4 b = ComputeInstanceClipPosition(
        glm::vec4( 1,  1, 0, 1), row, cfg, cam, up, right, fallback, vp, proj, viewport);

    const float px_w = (b.x - a.x) * 0.5f * viewport.x / b.w;
    const float px_h = (b.y - a.y) * 0.5f * viewport.y / b.w;
    CHECK(Near(px_w, 100.0f, 2.0f));
    CHECK(Near(px_h, 50.0f, 2.0f));
}

static void TestExtendedOrientationModes()
{
    using namespace hgl::scene::ssbo;
    using namespace hgl::scene;

    const glm::vec3 cam(0, 10, 0);
    const glm::vec3 up(0, 0, 1);
    const glm::vec3 right(1, 0, 0);
    const glm::vec3 view_line(0, -1, 0); // camera looks -Y; toward-camera is +Y

    InstanceTransformRow row;
    row.position[0] = 4.0f;
    row.position[1] = 0.0f;
    row.position[2] = 0.0f;

    // ScreenParallel: all instances share the same camera basis even in perspective.
    InstanceTransformBatchConfig sp;
    sp.orientation = InstanceOrientationMode::ScreenParallel;
    const glm::mat3 sp_basis = ComputeInstanceBasis(row, sp, cam, up, right, view_line,
                                                     false, view_line);
    CHECK(NearV3(sp_basis * glm::vec3(0, 1, 0), glm::vec3(0, 1, 0)));
    CHECK(NearV3(sp_basis * glm::vec3(0, 0, 1), glm::vec3(0, 0, 1)));
    CHECK(Near(glm::determinant(sp_basis), 1.0f));
    const glm::vec3 sp_center = glm::vec3(0, 0, 0);
    CHECK(NearV3(ComputeInstanceScreenParallelBasis(up, right, view_line, view_line)
                 * glm::vec3(0, 1, 0), glm::vec3(0, 1, 0)));
    (void)sp_center;

    // AxisLocked: +Y horizontal toward camera, +Z stays world up.
    InstanceTransformBatchConfig al;
    al.orientation = InstanceOrientationMode::AxisLocked;
    const glm::mat3 al_basis = ComputeInstanceBasis(row, al, cam, up, right, view_line,
                                                     false, view_line);
    CHECK(NearV3(al_basis * glm::vec3(0, 0, 1), glm::vec3(0, 0, 1)));
    const glm::vec3 toward_cam = glm::normalize(cam - glm::vec3(4, 0, 0));
    const glm::vec3 horizontal = glm::normalize(glm::vec3(toward_cam.x, toward_cam.y, 0));
    CHECK(NearV3(al_basis * glm::vec3(0, 1, 0), horizontal));
    CHECK(Near(glm::determinant(al_basis), 1.0f));

    // Top-down axis locked uses fallback and never produces NaN.
    const glm::mat3 top = ComputeInstanceAxisLockedBasis(glm::vec3(0), glm::vec3(0, 0, 10),
                                                          right, glm::vec3(0, 0, -1),
                                                          true, glm::vec3(0, 0, -1));
    CHECK(Near(glm::determinant(top), 1.0f));
    CHECK(NearV3(top * glm::vec3(0, 0, 1), glm::vec3(0, 0, 1)));

    // VelocityAligned: +Y follows direction; zero direction falls back to facing.
    InstanceTransformBatchConfig va;
    va.orientation = InstanceOrientationMode::VelocityAligned;
    SetInstanceVelocityDirection(row, glm::vec3(1, 0, 0));
    row.position[0] = 0.0f;
    const glm::mat3 va_basis = ComputeInstanceBasis(row, va, cam, up, right, view_line,
                                                     false, view_line);
    CHECK(NearV3(va_basis * glm::vec3(0, 1, 0), glm::vec3(1, 0, 0)));
    CHECK(Near(glm::determinant(va_basis), 1.0f));

    SetInstanceVelocityDirection(row, glm::vec3(0, 0, 0));
    const glm::mat3 va_fallback = ComputeInstanceBasis(row, va, cam, up, right, view_line,
                                                        false, view_line);
    CHECK(NearV3(va_fallback * glm::vec3(0, 1, 0), glm::vec3(0, 1, 0)));
    CHECK(Near(glm::determinant(va_fallback), 1.0f));
}

static void TestAxisLockedHorizontalDegeneracy()
{
    using namespace hgl::scene;
    using namespace hgl::scene::ssbo;

    const glm::vec3 right(1, 0, 0);
    const glm::vec3 no_horizontal_fallback(0, 0, -1);

    // h2 = 8.1e-7 is above the first fallback guard (1e-12) but below the
    // final 1e-6 threshold; CPU and GPU must both choose +Y.
    const glm::mat3 below = ComputeInstanceAxisLockedBasis(
        glm::vec3(0), glm::vec3(0.0009f, 0, 10), right, no_horizontal_fallback);
    CHECK(NearMat3(below, glm::mat3(1.0f)));

    // h2 = 1.21e-6 is above the threshold and remains the normalized direction.
    const glm::mat3 above = ComputeInstanceAxisLockedBasis(
        glm::vec3(0), glm::vec3(0.0011f, 0, 10), right, no_horizontal_fallback);
    CHECK(NearV3(above * glm::vec3(0, 1, 0), glm::vec3(1, 0, 0)));
    CHECK(NearV3(above * glm::vec3(0, 0, 1), glm::vec3(0, 0, 1)));
    CHECK(Near(glm::determinant(above), 1.0f));
}

static void TestFixedPixelDegenerateInputs()
{
    using namespace hgl::scene;
    using namespace hgl::scene::ssbo;

    InstanceTransformBatchConfig cfg;
    cfg.size = InstanceSizeMode::FixedPixelSize;

    InstanceTransformRow row;
    row.position[2] = 5.0f;
    row.pixel_size[0] = 64.0f;
    row.pixel_size[1] = 32.0f;

    const glm::vec3 cam(0, 0, 20);
    const glm::vec3 up(0, 1, 0), right(1, 0, 0), fallback(0, 0, 1);
    const glm::vec2 viewport(800.0f, 600.0f);
    const glm::mat4 proj = glm::perspective(glm::radians(60.0f), 800.0f / 600.0f, 0.1f, 100.0f);
    const glm::mat4 vp = proj * glm::lookAt(cam, glm::vec3(0), up);
    const glm::vec4 local(-1, 0, -1, 1);
    const auto all_finite = [](const glm::vec4 &v)
    {
        return std::isfinite(v.x) && std::isfinite(v.y) &&
               std::isfinite(v.z) && std::isfinite(v.w);
    };
    const glm::vec4 center_clip = vp * glm::vec4(0, 0, 5, 1);

    const glm::vec4 bad_viewport = ComputeInstanceClipPosition(
        local, row, cfg, cam, up, right, fallback, vp, proj, glm::vec2(0, 600));
    CHECK(NearV3(glm::vec3(bad_viewport), glm::vec3(center_clip), 1e-6f));
    CHECK(Near(bad_viewport.w, center_clip.w, 1e-6f));

    const glm::mat4 zero_projection(0.0f);
    const glm::vec4 bad_projection = ComputeInstanceClipPosition(
        local, row, cfg, cam, up, right, fallback, zero_projection, zero_projection, viewport);
    CHECK(bad_projection == glm::vec4(0, 0, 0, 0));

    row.position[2] = 30.0f; // Behind the perspective camera: must not scale unboundedly.
    const glm::vec4 behind = ComputeInstanceClipPosition(
        local, row, cfg, cam, up, right, fallback, vp, proj, viewport);
    const glm::vec4 behind_center = vp * glm::vec4(0, 0, 30, 1);
    CHECK(!(behind.w > 1e-6f));
    CHECK(NearV3(glm::vec3(behind), glm::vec3(behind_center), 1e-6f));
    CHECK(Near(behind.w, behind_center.w, 1e-6f));
    CHECK(all_finite(behind));
}

static void TestFacingWithFixedPixelSize()
{
    using namespace hgl::scene::ssbo;
    using namespace hgl::scene;

    InstanceTransformBatchConfig cfg;
    cfg.orientation = InstanceOrientationMode::FaceCameraLocalY;
    cfg.size = InstanceSizeMode::FixedPixelSize;
    cfg.reference_extent[0] = 1.0f;
    cfg.reference_extent[1] = 1.0f;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);

    InstanceTransformRow row;
    row.position[0] = 0.0f; row.position[1] = 0.0f; row.position[2] = 0.0f;
    row.pixel_size[0] = 64.0f; row.pixel_size[1] = 32.0f;
    row.scale[0] = 50.0f; row.scale[1] = 50.0f; row.scale[2] = 50.0f;

    const glm::vec3 cam(0, 10, 0);
    const glm::vec3 up(0, 0, 1);
    const glm::vec3 right(1, 0, 0);
    const glm::vec2 viewport(800.0f, 600.0f);
    const glm::mat4 proj = glm::ortho(-10.0f, 10.0f, -10.0f, 10.0f, 0.1f, 100.0f);
    const glm::mat4 vp = proj * glm::lookAt(cam, glm::vec3(0), up);

    // Quad lies in local XZ, facing +Y; facing basis maps X->right, Z->up.
    const glm::vec4 a = ComputeInstanceClipPosition(
        glm::vec4(-1, 0, -1, 1), row, cfg, cam, up, right, glm::vec3(0, -1, 0),
        vp, proj, viewport, glm::vec3(0, -1, 0));
    const glm::vec4 b = ComputeInstanceClipPosition(
        glm::vec4( 1, 0,  1, 1), row, cfg, cam, up, right, glm::vec3(0, -1, 0),
        vp, proj, viewport, glm::vec3(0, -1, 0));
    // Camera at +Y looking -Y maps world +X to screen left; compare span magnitude.
    CHECK(Near(std::abs((b.x - a.x) * 0.5f * viewport.x / b.w), 64.0f, 1e-2f));
    CHECK(Near((b.y - a.y) * 0.5f * viewport.y / b.w, 32.0f, 1e-2f));
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    logger::InitLogger(OS_TEXT("TestInstanceTransformContract"));

    TestABI();
    TestBatchModeContract();
    TestStagingAndCapacity();
    TestTextureLayerValidation();
    TestVisibilityContract();
    TestFacingBasisIndependentOfScale();
    TestFacingDegenerateFallback();
    TestFacingBasisOrthographicParallel();
    TestFixedPixelSizeIndependentOfOrientation();
    TestFixedPixelPerspectiveDepth();
    TestExtendedOrientationModes();
    TestAxisLockedHorizontalDegeneracy();
    TestFixedPixelDegenerateInputs();
    TestFacingWithFixedPixelSize();

    if (g_fail > 0)
    {
        GLogError(u8"=== TestInstanceTransformContract: %d 项判据失败 ===", g_fail);
        return 1;
    }

    GLogInfo(u8"=== TestInstanceTransformContract: 全部测试通过 ===");
    return 0;
}
